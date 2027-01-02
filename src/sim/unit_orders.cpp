// A unit's orders (M193): one handler per kind, run from the head of the
// queue each tick (Unit::tick_orders). A handler says whether its order goes
// on (OrderStep).

#include "sim/unit.hpp"
#include "blueprints/blueprint_store.hpp"
#include "core/dmath.hpp"
#include "sim/air_combat.hpp"
#include "sim/attach_transform.hpp"
#include "sim/bone_data.hpp"
#include "core/test_status.hpp"
#include "sim/blueprint_categories.hpp"
#include "sim/build_placement.hpp"
#include "sim/build_site_props.hpp"
#include "sim/build_site_units.hpp"
#include "sim/entity_registry.hpp"
#include "sim/sim_state.hpp"
#include "sim/prepare_move.hpp"
#include "sim/script_class.hpp"
#include "sim/sim_random.hpp"
#include "sim/steering.hpp"
#include "sim/work_range.hpp"
#include "map/terrain.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>
#include <spdlog/spdlog.h>

extern "C" {
#include <lua.h>
}

namespace osc::sim {

namespace {

Unit* live_unit(EntityRegistry& registry, EntityId id) {
    Entity* e = id ? registry.find(id) : nullptr;
    if (!e || e->destroyed() || !e->is_unit()) {
        return nullptr;
    }
    return static_cast<Unit*>(e);
}

bool carries_live_cargo(const Unit& transport, EntityRegistry& registry) {
    const auto& cargo = transport.cargo_ids();
    return std::any_of(cargo.begin(), cargo.end(),
                       [&](EntityId id) { return live_unit(registry, id) != nullptr; });
}

/// A number in unit blueprint `bp_id`'s Economy table, or `fallback`.
f32 blueprint_economy_number(lua_State* L, const std::string& bp_id, const char* field,
                             f32 fallback) {
    if (!L || bp_id.empty()) return fallback;
    f32 value = fallback;
    const int top = lua_gettop(L);
    if (blueprints::push_blueprint(L, bp_id)) {
        lua_pushstring(L, "Economy");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, field);
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TNUMBER) value = static_cast<f32>(lua_tonumber(L, -1));
        }
    }
    lua_settop(L, top);
    return value;
}

/// Moho's CUnitMobileBuildTask aims at mSizeY * 0.5 + mCollisionOffsetY over the
/// site's COORDS_ToWorldPos.
Vector3 build_aim_point(lua_State* L, const map::Terrain* terrain, const std::string& bp_id,
                        const Vector3& site) {
    f32 size_y = 1.0f;
    f32 offset_y = 0.0f;
    bool seabed = false;
    if (L) {
        const int top = lua_gettop(L);
        if (blueprints::push_blueprint(L, bp_id)) {
            const int bp = lua_gettop(L);
            const auto number = [L](int table, const char* key, f32 fallback) {
                lua_pushstring(L, key);
                lua_rawget(L, table);
                const f32 v = lua_type(L, -1) == LUA_TNUMBER ? static_cast<f32>(lua_tonumber(L, -1))
                                                             : fallback;
                lua_pop(L, 1);
                return v;
            };
            size_y = number(bp, "SizeY", size_y);
            offset_y = number(bp, "CollisionOffsetY", offset_y);
            lua_pushstring(L, "Footprint");
            lua_rawget(L, bp);
            if (lua_istable(L, -1)) {
                const auto caps = static_cast<u8>(number(lua_gettop(L), "OccupancyCaps", 0.0f));
                seabed = (caps & blueprints::occupancy::kSeabed) != 0;
            }
        }
        lua_settop(L, top);
    }
    f32 y = site.y;
    if (terrain) {
        y = seabed || !terrain->has_water() ? terrain->get_terrain_height(site.x, site.z)
                                            : terrain->get_surface_height(site.x, site.z);
    }
    return {site.x, y + size_y * 0.5f + offset_y, site.z};
}

/// Moho's CheckBuildRestriction (CBuildTaskHelper).
bool meets_build_restriction(lua_State* L, const SimState* sim, const std::string& bp_id,
                             const Vector3& site) {
    if (!L || !sim) {
        return true;
    }
    std::string restriction;
    const int top = lua_gettop(L);
    if (blueprints::push_blueprint(L, bp_id)) {
        lua_pushstring(L, "Physics");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "BuildRestriction");
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) {
                restriction = lua_tostring(L, -1);
            }
        }
    }
    lua_settop(L, top);
    ResourceDeposit::Type type = ResourceDeposit::Mass;
    if (restriction == "RULEUBR_OnHydrocarbonDeposit") {
        type = ResourceDeposit::Hydrocarbon;
    } else if (restriction != "RULEUBR_OnMassDeposit") {
        return true;
    }
    const auto [size_x, size_z] = blueprint_footprint_cells(L, bp_id);
    const auto x0 = static_cast<i32>(std::lrint(site.x - size_x * 0.5f));
    const auto z0 = static_cast<i32>(std::lrint(site.z - size_z * 0.5f));
    const DepositRect cells{x0, z0, x0 + static_cast<i32>(size_x), z0 + static_cast<i32>(size_z)};
    return deposit_in_area(sim->resource_deposits(), type, cells);
}

/// Ticks a build or repair waits at its army's unit cap, or paused, before
/// trying again: Moho's tasks return 10 there, which runs them again 9 ticks
/// on, the brain hearing OnUnitCapLimitReached at each try at the cap.
constexpr i32 kTaskRetryTicks = 9;

/// Moho's CUnitGuardTask::Execute returns 7: it, or a task it has put above itself, runs 6 ticks
/// on.
constexpr i32 kGuardRunTicks = 6;

/// FAF's StopReclaimWhenPaused: on FAF's data a paused unit's reclaim of a
/// prop holds. Retail's paused reclaimer goes on, and a unit target (a wreck
/// to be, or a unit being built) is reclaimed either way.
bool reclaim_held_by_pause(const Unit& unit, const Entity* target, const SimContext& ctx) {
    return unit.is_paused() && target && target->is_prop() && ctx.sim && ctx.sim->faf_exe();
}

bool build_blocked_by_lobby_rules(const Unit& builder, const UnitCommand& cmd,
                                  const SimContext& ctx) {
    if (!ctx.sim) return false;

    auto* brain = ctx.sim->get_army(builder.army());
    if (!brain) return false;

    // (The unit cap is no rule of the order's: the unit's making checks it,
    // and the builder waits it out -- start_build, kTaskRetryTicks.)
    if (brain->is_build_restricted(cmd.blueprint_id)) {
        spdlog::debug("Build blocked: army {} restricted blueprint {}", builder.army(),
                      cmd.blueprint_id);
        return true;
    }

    return false;
}

} // namespace

bool unit_can_build(lua_State* L, const Unit& builder, const UnitCommand& cmd,
                    const SimContext& ctx) {
    if (!blueprint_can_build(L, builder.blueprint_id(), cmd.blueprint_id) ||
        build_blocked_by_lobby_rules(builder, cmd, ctx)) {
        return false;
    }
    if (builder.build_restriction().empty()) {
        return true;
    }
    std::unordered_set<std::string> categories;
    const int top = lua_gettop(L);
    if (blueprints::push_blueprint(L, cmd.blueprint_id)) {
        collect_blueprint_categories(L, lua_gettop(L), categories);
    }
    lua_settop(L, top);
    return !builder.build_restriction().matches(categories);
}

namespace {

/// Moho's IAiCommandDispatchImpl::DispatchTask for a build.
bool dispatch_makes_build_task(lua_State* L, const Unit& builder, const UnitCommand& cmd,
                               const SimContext& ctx) {
    if (!L) {
        return true;
    }
    const int top = lua_gettop(L);
    if (!blueprints::push_blueprint(L, cmd.blueprint_id)) {
        return false;
    }
    lua_settop(L, top);
    if ((cmd.type == CommandType::BuildMobile && !unit_can_build(L, builder, cmd, ctx)) ||
        builder.lua_table_ref() < 0) {
        return false;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, builder.lua_table_ref());
    const int self = lua_gettop(L);
    lua_pushstring(L, "CheckBuildRestriction");
    lua_gettable(L, self);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    lua_pushvalue(L, self);
    blueprints::push_blueprint(L, cmd.blueprint_id);
    bool allowed = false;
    if (lua_pcall(L, 2, 1, 0) == 0) {
        allowed = lua_toboolean(L, -1) != 0;
    } else {
        spdlog::warn("Error running CheckBuildRestriction script in {}: {}", builder.blueprint_id(),
                     lua_isstring(L, -1) ? lua_tostring(L, -1) : "?");
    }
    lua_settop(L, top);
    return allowed;
}

/// What reclaiming `target` takes and yields, as Moho asks the reclaimer's
/// script: GetReclaimCosts(target) -> seconds, energy, mass (retail's Unit
/// answers from a unit's build costs and asks a prop, whose Prop.lua answers
/// from its blueprint's reclaim values and time multipliers). None when the
/// call fails or doesn't answer three values. A reclaimer without the method:
/// the values set on the target's table (MaxMassReclaim, MaxEnergyReclaim,
/// TimeReclaim), with the time scaled as before.

struct ReclaimCosts {
    f64 time = 0;
    f64 energy = 0;
    f64 mass = 0;
};

std::optional<ReclaimCosts> reclaim_costs(lua_State* L, const Unit& reclaimer, const Entity& target,
                                          f64 build_rate) {
    ReclaimCosts costs;
    if (!L || target.lua_table_ref() < 0) return costs;
    const int top = lua_gettop(L);
    if (reclaimer.lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, reclaimer.lua_table_ref());
        const int self = lua_gettop(L);
        lua_pushstring(L, "GetReclaimCosts");
        lua_gettable(L, self);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self);
            lua_rawgeti(L, LUA_REGISTRYINDEX, target.lua_table_ref());
            if (lua_pcall(L, 2, LUA_MULTRET, 0) != 0) {
                if (lua_isstring(L, -1)) {
                    spdlog::warn("GetReclaimCosts error: {}", lua_tostring(L, -1));
                }
                lua_settop(L, top);
                return std::nullopt;
            }
            if (lua_gettop(L) - self != 3) {
                lua_settop(L, top);
                return std::nullopt;
            }
            costs.time = lua_tonumber(L, -3);
            costs.energy = lua_tonumber(L, -2);
            costs.mass = lua_tonumber(L, -1);
            lua_settop(L, top);
            return costs;
        }
        lua_settop(L, top);
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, target.lua_table_ref());
    const int tbl = lua_gettop(L);
    f64 time_mult = 1;
    const auto number = [&](const char* key, f64& out) {
        lua_pushstring(L, key);
        lua_rawget(L, tbl);
        if (lua_isnumber(L, -1)) out = lua_tonumber(L, -1);
        lua_pop(L, 1);
    };
    number("MaxMassReclaim", costs.mass);
    number("MaxEnergyReclaim", costs.energy);
    number("TimeReclaim", time_mult);
    lua_settop(L, top);
    if (build_rate > 0) {
        costs.time = time_mult * std::max(costs.mass, costs.energy) / build_rate / 10.0;
    }
    return costs;
}

/// Moho's QueryReclaimCosts: the time in ticks, at least one.
f32 reclaim_ticks(f64 seconds) {
    return std::max(1.0f, static_cast<f32>(seconds * 10.0));
}

/// The weapon `unit` attacks `target` with: the first of its weapons, in
/// blueprint order, that can attack it (Moho's CAiAttackerImpl::
/// GetTargetWeapon: UnitWeapon::CanAttackTarget, switched off or not, of any
/// army), or null.
const Weapon* target_weapon(const Unit& unit, const Entity& target, const SimState* sim,
                            SimRandom* rng = nullptr) {
    for (const auto& w : unit.weapons()) {
        if (!w->dummy && w->can_attack(target, sim, rng)) {
            return w.get();
        }
    }
    return nullptr;
}

} // namespace

EntityId Unit::ferry_beacon(SimContext& ctx, UnitCommand& head) {
    auto& registry = ctx.registry;
    if (head.beacon_id) {
        const Entity* beacon = registry.find(head.beacon_id);
        if (beacon && !beacon->destroyed()) return head.beacon_id;
        head.beacon_id = EntityId();
    }
    const u32 order_id = head.command_id;
    // A transport of the army ferrying from here keeps one already: an order
    // given to several shares its beacon, as Moho's shared command does.
    EntityId shared{};
    registry.for_each_army_unit(army(), [&](Unit& u) {
        if (shared || u.destroyed() || u.entity_id() == entity_id()) {
            return;
        }
        for (const UnitCommand& c : u.command_queue()) {
            if (c.type != CommandType::Ferry || !c.beacon_id) {
                continue;
            }
            const Entity* beacon = registry.find(c.beacon_id);
            const f32 dx = c.target_pos.x - head.target_pos.x;
            const f32 dz = c.target_pos.z - head.target_pos.z;
            if (beacon && !beacon->destroyed() && dx * dx + dz * dz <= 1.0f) {
                shared = c.beacon_id;
                return;
            }
        }
    });
    if (shared) {
        head.beacon_id = shared;
        return shared;
    }
    // Else a new one, of its blueprint's AI.BeaconName.
    lua_State* L = ctx.L;
    if (!L || !ctx.sim) {
        return {};
    }
    std::string beacon_bp;
    const int top = lua_gettop(L);
    if (blueprints::push_blueprint(L, blueprint_id())) {
        lua_pushstring(L, "AI");
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "BeaconName");
            lua_rawget(L, -2);
            if (lua_type(L, -1) == LUA_TSTRING) beacon_bp = lua_tostring(L, -1);
        }
    }
    lua_settop(L, top);
    if (beacon_bp.empty()) {
        return {};
    }
    lua_pushstring(L, "CreateUnitHPR");
    lua_rawget(L, LUA_GLOBALSINDEX);
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return {};
    }
    const f32 y = ctx.terrain
                      ? ctx.terrain->get_terrain_height(head.target_pos.x, head.target_pos.z)
                      : head.target_pos.y;
    lua_pushstring(L, beacon_bp.c_str());
    lua_pushnumber(L, army() + 1);
    lua_pushnumber(L, head.target_pos.x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, head.target_pos.z);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    EntityId made{};
    if (lua_pcall(L, 8, 1, 0) == 0) {
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "EntityId");
            lua_rawget(L, -2);
            made = to_entity_id(L, -1, registry);
        }
    } else {
        const char* err = lua_tostring(L, -1);
        const std::string message =
            std::string("ferry beacon ") + beacon_bp + ": " + (err ? err : "(unknown)");
        spdlog::warn("{}", message);
        if (test_status::count_lua_failures()) test_status::record_failure(message);
    }
    lua_settop(L, top);
    if (!made) {
        return {};
    }
    if (still_heads(head, order_id)) { // (the beacon's scripts ran)
        head.beacon_id = made;
    }
    ctx.sim->track_ferry_beacon(made);
    // Its script hears the route set (no retail script listens).
    call_lua_method(L, "OnFerryPointSet");
    return made;
}

Vector3 Unit::air_target(const Vector3& goal, const map::Terrain* terrain) const {
    const blueprints::Footprint& fp = footprint();
    if (fp.size_x == 0 || fp.size_z == 0) {
        return goal;
    }
    const OccupancyRect cell = footprint_rect(fp, goal.x, goal.z);
    Vector3 at{static_cast<f32>(cell.x0 + cell.x1) * 0.5f, goal.y,
               static_cast<f32>(cell.z0 + cell.z1) * 0.5f};
    if (terrain) {
        at.y = terrain->has_water() ? terrain->get_surface_height(at.x, at.z)
                                    : terrain->get_terrain_height(at.x, at.z);
    }
    return at;
}

// faf-re CAiPathNavigator's UpdateWaterFavorAltFootprintMode: the alt
// footprint while it, and every FAVORSWATER unit given its order, are on
// water and bound for water.
void Unit::choose_alt_footprint(const Vector3& goal, const SimContext& ctx, bool by_cells) {
    static const CategoryName kFavorsWater{"FAVORSWATER"};
    if (has_category(kFavorsWater) && ctx.terrain) {
        const map::Terrain& t = *ctx.terrain;
        const f32 water = t.has_water() ? t.water_elevation() : -10000.0f;
        const auto on_water = [&](const Vector3& p) {
            return !(t.get_terrain_height(p.x, p.z) > water);
        };
        // IsUnderwaterRouteCellForUnit: the centre of the cell u's footprint takes at p
        const auto place_on_water = [&](const Unit& u, const Vector3& p) {
            if (!by_cells) {
                return on_water(p);
            }
            const blueprints::Footprint& fp = u.footprint();
            const OccupancyRect at = footprint_rect(fp, p.x, p.z);
            return on_water({static_cast<f32>(at.x0) + static_cast<f32>(fp.size_x) * 0.5f, p.y,
                             static_cast<f32>(at.z0) + static_cast<f32>(fp.size_z) * 0.5f});
        };
        const auto destination = [&](const UnitCommand& c) {
            const Entity* target = c.target_id ? ctx.registry.find(c.target_id) : nullptr;
            return target ? target->position() : order_position(c);
        };
        set_alt_footprint(false);
        if (command_queue_.empty()) {
            set_alt_footprint(on_water(position()) && on_water(goal));
        } else {
            const UnitCommand& order = command_queue_.front();
            const auto keeps_to_water = [&](const Unit& u) {
                const UnitCommand* own = nullptr;
                for (const UnitCommand& c : u.command_queue_) {
                    if (c.command_id == order.command_id) {
                        own = &c;
                        break;
                    }
                }
                if (!own) {
                    return true;
                }
                const UnitCommand& current = u.command_queue_.front();
                return on_water(u.position()) && place_on_water(u, destination(*own)) &&
                       (current.command_id == order.command_id ||
                        place_on_water(u, destination(current)));
            };
            bool all = keeps_to_water(*this);
            if (all && order.command_id != 0) {
                if (const auto* set = ctx.registry.command_holders(order.command_id)) {
                    const u64 fw_epoch = ctx.registry.favors_water_epoch();
                    const size_t flattenings = t.flattenings().size();
                    const u32 resets = t.flattenings_resets();
                    const bool has_w = t.has_water();
                    if (set->cached_version == set->version && set->cached_fw_epoch == fw_epoch &&
                        set->cached_terrain == &t && set->cached_flattenings == flattenings &&
                        set->cached_flattening_resets == resets && set->cached_has_water == has_w &&
                        set->cached_water_elev == water) {
                        all = set->cached_all_water;
                    } else {
                        bool group_all = true;
                        for (const auto& entry : set->entries) {
                            const Unit& u = *entry.unit;
                            if (!u.dying_ && !u.destroyed() && u.has_category(kFavorsWater) &&
                                !keeps_to_water(u)) {
                                group_all = false;
                                break;
                            }
                        }
                        set->cached_version = set->version;
                        set->cached_fw_epoch = fw_epoch;
                        set->cached_terrain = &t;
                        set->cached_flattenings = flattenings;
                        set->cached_flattening_resets = resets;
                        set->cached_has_water = has_w;
                        set->cached_water_elev = water;
                        set->cached_all_water = group_all;
                        all = group_all;
                    }
                }
            }
            set_alt_footprint(all);
        }
    }
}

void Unit::set_alt_footprint(bool on) {
    if (using_alt_footprint_ == on) {
        return;
    }
    using_alt_footprint_ = on;
    if (const EntityRegistry* reg = registry()) {
        reg->note_favors_water_changed();
    }
}

void Unit::set_path_goal(const Vector3& goal, const SimContext& ctx, bool chase,
                         const OccupancyRect* square, bool anew) {
    // CUnitMoveTask's constructor
    if (!is_air_unit()) {
        update_speed_through();
    }
    if (!navigator_.takes_moho_goals()) {
        choose_alt_footprint(goal, ctx, false);
    }
    if (!uses_alt_footprint()) {
        navigator_.set_goal(goal, ctx.pathfinder, position(), layer_, naval_draft_,
                            is_amphibious() || is_hover(), square, anew);
        if (is_air_unit() && !chase) {
            navigator_.set_air_target(air_target(goal, ctx.terrain));
        }
        return;
    }
    const blueprints::Footprint& fp = footprint();
    const bool afloat =
        (fp.caps & (blueprints::occupancy::kLand | blueprints::occupancy::kSeabed)) == 0;
    navigator_.set_goal(goal, ctx.pathfinder, position(), afloat ? std::string("Water") : layer_,
                        std::max(naval_draft_, fp.min_water_depth), false, square, anew);
}

bool Unit::ferry_fly(SimContext& ctx, const Vector3& to, bool through) {
    navigator_.set_speed_through_goal(through);
    const Vector3 heading = navigator_.goal();
    if (!ferry_leg_set_ || std::abs(heading.x - to.x) > 1.0f || std::abs(heading.z - to.z) > 1.0f ||
        navigator_.status() == Navigator::Status::WaitingForPath) {
        set_path_goal(to, ctx);
        stage_orders();
        ferry_leg_set_ = true;
    }
    const bool going = nav_update();
    if (!going) ferry_leg_set_ = false;
    return going;
}

bool Unit::approach_update(SimContext& ctx, f32 speed_cap) {
    if (navigator_.status() == Navigator::Status::WaitingForPath) {
        const Vector3 goal = navigator_.goal();
        set_path_goal(goal, ctx, false, navigator_.square());
    }
    return nav_update(speed_cap);
}

Vector3 Unit::build_place(const Vector3& site, f32 skirt_x, f32 skirt_z, SimContext& ctx) const {
    return build_place(site,
                       StructureSite{site.x - skirt_x * 0.5f, site.z - skirt_z * 0.5f,
                                     site.x + skirt_x * 0.5f, site.z + skirt_z * 0.5f},
                       ctx);
}

Vector3 Unit::build_place(const Vector3& site, const StructureSite& skirt, SimContext& ctx) const {
    // Moho's mobile build task and its repair task for a factory's build: the
    // place nearest the site, looked for a cell at a time, clear of the site's
    // skirt grown by a cell all round (Unit::PrepareMove(1, site, skirt), faf-re
    // CUnitMobileBuildTask.cpp): stopped anywhere in that cell, the builder is
    // off the site, though another skirt hem it in.
    const MoveExclusion grown{skirt.x0 - 1, skirt.z0 - 1, skirt.x1 + 1, skirt.z1 + 1};
    Vector3 goal = approach_point(*this, site, (skirt.x1 - skirt.x0) * 0.5f + 1,
                                  (skirt.z1 - skirt.z0) * 0.5f + 1);
    if (ctx.sim && ctx.terrain) {
        Vector3 place = site;
        if (prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()),
                         place, 1, &grown, {true, ctx.sim})) {
            goal = place;
        }
    }
    return goal;
}

Vector3 Unit::reclaim_place(const Entity& target, SimContext& ctx) const {
    return reclaim_place(target.position(), target.footprint_size_x(), target.footprint_size_z(),
                         ctx);
}

Vector3 Unit::reclaim_place(const Vector3& at, f32 footprint_x, f32 footprint_z,
                            SimContext& ctx) const {
    if (!ctx.sim || !ctx.terrain) {
        return approach_point(*this, at, footprint_x * 0.5f, footprint_z * 0.5f);
    }
    // Its footprint's cells (COORDS_ToGridRect)
    const f32 size_x = std::floor(footprint_x);
    const f32 size_z = std::floor(footprint_z);
    Vector3 place = at;
    const auto x0 = static_cast<f32>(std::lrint(place.x - size_x * 0.5f));
    const auto z0 = static_cast<f32>(std::lrint(place.z - size_z * 0.5f));
    const MoveExclusion cells{x0, z0, x0 + size_x, z0 + size_z};
    prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()), place, 1,
                 &cells, {true, ctx.sim});
    return place;
}

namespace {
// RUnitBlueprint::GetSkirtRect
MoveExclusion skirt_rect(const Unit& u) {
    const auto x0 = static_cast<f32>(std::lrint(u.position().x - u.footprint_size_x() * 0.5f)) +
                    u.skirt_offset_x();
    const auto z0 = static_cast<f32>(std::lrint(u.position().z - u.footprint_size_z() * 0.5f)) +
                    u.skirt_offset_z();
    return {x0, z0, x0 + u.skirt_size_x(), z0 + u.skirt_size_z()};
}
} // namespace

Vector3 Unit::repair_place(const Unit& target, SimContext& ctx) const {
    if (!ctx.sim || !ctx.terrain) {
        return approach_point(*this, target.position(), target.skirt_size_x() * 0.5f + 1,
                              target.skirt_size_z() * 0.5f + 1);
    }
    MoveExclusion skirt = skirt_rect(target);
    skirt.x0 -= 1;
    skirt.z0 -= 1;
    skirt.x1 += 1;
    skirt.z1 += 1;
    Vector3 place = target.position();
    prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()), place, 1,
                 &skirt, {true, ctx.sim});
    return place;
}

Vector3 Unit::capture_place(const Unit& target, SimContext& ctx) const {
    static const CategoryName kAir{"AIR"};
    if (has_category(kAir)) {
        return target.position();
    }
    if (!ctx.sim || !ctx.terrain) {
        return approach_point(*this, target.position(), target.skirt_size_x() * 0.5f,
                              target.skirt_size_z() * 0.5f);
    }
    const MoveExclusion skirt = skirt_rect(target);
    Vector3 place = target.position();
    prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()), place, 1,
                 &skirt, {true, ctx.sim});
    return place;
}

Vector3 Unit::guard_anchor_place(const Unit* ward, SimContext& ctx) const {
    MoveExclusion skirt;
    Vector3 place = position();
    if (ward) {
        place = ward->position();
        skirt = skirt_rect(*ward);
    } else {
        f32 nearest = std::numeric_limits<f32>::infinity();
        for (const UnitCommand& order : command_queue_) {
            if (order.type != CommandType::Guard) {
                continue;
            }
            const Entity* target = order.target_id ? ctx.registry.find(order.target_id) : nullptr;
            const Vector3 at =
                target && !target->destroyed() ? target->position() : order.target_pos;
            const f32 dx = at.x - position().x;
            const f32 dz = at.z - position().z;
            if (dx * dx + dz * dz < nearest) {
                nearest = dx * dx + dz * dz;
                place = at;
            }
        }
    }
    if (ctx.sim && ctx.terrain) {
        prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()), place,
                     0, &skirt, {true, ctx.sim});
    }
    return place;
}

bool Unit::guard_takes_place(const Unit* guarded) const {
    static const CategoryName kEngineer{"ENGINEER"};
    static const CategoryName kRebuilder{"REBUILDER"};
    return has_category(bound_ward(guarded) ? kEngineer : kRebuilder);
}

const Vector3& Unit::guard_place(UnitCommand& cmd, const Unit* guarded, SimContext& ctx) {
    if (!cmd.goal_prepared) {
        cmd.prepared_goal = guard_anchor_place(bound_ward(guarded), ctx);
        cmd.goal_prepared = true;
        reserve_for_order(cmd.command_id, cmd.prepared_goal, ctx.sim);
    }
    return cmd.prepared_goal;
}

void Unit::leave_guard_place(UnitCommand& cmd, SimState* sim) {
    if (cmd.goal_prepared) {
        cmd.goal_prepared = false;
        free_order_reservation(sim);
    }
}

void Unit::set_guard_goal(UnitCommand& cmd, const Unit* guarded, SimContext& ctx) {
    if (effective_speed() <= 0) {
        return;
    }
    const Unit* ward = bound_ward(guarded);
    if (ward) {
        const bool from_place = cmd.goal_prepared && ward->moved_last_tick();
        const Vector3& from = from_place ? cmd.prepared_goal : position();
        const f32 dx = from.x - ward->position().x;
        const f32 dz = from.z - ward->position().z;
        if (std::sqrt(dx * dx + dz * dz) < 2 * max_build_distance_) {
            return;
        }
        leave_guard_place(cmd, ctx.sim);
    }
    Vector3 goal =
        guard_takes_place(guarded) ? guard_place(cmd, guarded, ctx) : guard_point_place(cmd, ctx);
    bool clamped = false;
    if (ctx.sim && ctx.terrain) {
        const MoveExclusion skirt = ward ? skirt_rect(*ward) : MoveExclusion{};
        if (!prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()),
                          goal, 0, &skirt, {true, ctx.sim})) {
            const OccupancyRect in = ctx.sim->move_bounds(army(), false);
            goal.x = std::clamp(goal.x, static_cast<f32>(in.x0), static_cast<f32>(in.x1));
            goal.z = std::clamp(goal.z, static_cast<f32>(in.z0), static_cast<f32>(in.z1));
            clamped = true;
        }
    }
    const OccupancyRect at = footprint_rect(footprint(), goal.x, goal.z);
    const OccupancyRect own = footprint_rect(footprint(), position().x, position().z);
    if (own.x0 >= at.x0 && own.x0 <= at.x0 + 1 && own.z0 >= at.z0 && own.z0 <= at.z0 + 1) {
        return;
    }
    if (navigator_.busy()) {
        const Vector3& heading = navigator_.goal();
        const OccupancyRect to = footprint_rect(footprint(), heading.x, heading.z);
        const bool thinking =
            navigator_.moho_active() ? navigator_.moho_thinking() : !navigator_.is_moving();
        if (thinking || !ward || !ward->is_mobile() ||
            (to.x0 == at.x0 && to.z0 == at.z0 && !clamped)) {
            return;
        }
    }
    set_task_goal(goal, ctx);
}

void Unit::follow_goal_set(const Vector3& goal) {
    const OccupancyRect at = footprint_rect(footprint(), goal.x, goal.z);
    const OccupancyRect own = footprint_rect(footprint(), position().x, position().z);
    if (own.x0 < at.x0 || own.x0 > at.x0 + 1 || own.z0 < at.z0 || own.z0 > at.z0 + 1) {
        air_move_task_made();
    }
}

void Unit::walk_to_guard_place(UnitCommand& cmd, const Unit* guarded, SimContext& ctx) {
    const bool going = navigator_.busy();
    const Vector3 heading = navigator_.goal();
    set_guard_goal(cmd, guarded, ctx);
    if (navigator_.busy()) {
        if (!going || navigator_.goal().x != heading.x || navigator_.goal().z != heading.z) {
            air_move_task_made();
        }
        approach_update(ctx, cmd.speed_cap);
    }
}

namespace {
/// The orders a unit runs in one tick at most: a script that gives a new one each time an order
/// starts or ends would otherwise keep the tick from ending.
constexpr int kMaxOrderSteps = 1000;
} // namespace

bool Unit::tick_orders(f64 dt, SimContext& ctx, f32 econ_eff) {
    if (command_queue_.empty() && (!structure_cold_ || !structure_cold_->order_reservation.held) &&
        !has_builder_arm() &&
        (!air_flight_ || (!air_flight_->air_combat.flying && air_flight_->air_combat.state == 0)) &&
        !attack_task_) {
        arm_awaited_ = false;
        // Moho's navigator goes on to its goal with no task over it.
        if (!is_air_unit() && navigator_.busy()) {
            nav_update();
        }
        return true;
    }
    if (structure_cold_ && structure_cold_->order_reservation.held &&
        (command_queue_.empty() ||
         command_queue_.front().command_id != structure_cold_->order_reservation.order)) {
        free_order_reservation(ctx.sim);
    }
    const bool awaited = std::exchange(arm_awaited_, false);
    // Moho's CUnitMobileBuildTask aims the arm at Waiting and zeroes it as the task ends
    if (has_builder_arm() && !awaited && !is_reclaiming() && !is_repairing() && !is_capturing() &&
        !is_building() && !silo_assist_id_ &&
        (command_queue_.empty() || (command_queue_.front().type == CommandType::BuildMobile
                                        ? !command_queue_.front().reached
                                        : command_queue_.front().task_wait <= 0))) {
        aim_builder_arms(nullptr, ctx.L);
    }
    // An attack run ends with its order: Moho's flight resets the combat
    // state once the aircraft has no target to attack.
    // So does a hovering aircraft's circling, which goes on while it works
    // (Moho's hover orientation zeroes the circling's timeout).
    if (air_flight_ && (air_flight_->air_combat.flying || air_flight_->air_combat.state != 0)) {
        const bool running =
            (!command_queue_.empty() && command_queue_.front().type == CommandType::Attack &&
             command_queue_.front().engaged) ||
            circles_its_work() || flies_winged_on_guard(*this);
        if (!running) end_attack_run(*this);
    }
    int steps = 0;
    while (!command_queue_.empty()) {
        // An attack order that ended (done or taken away) ends its task first; its weapons'
        // scripts may change the queue.
        end_gone_fire_at();
        if (!end_gone_attack(ctx.L)) return false;
        if (command_queue_.empty()) break;
        note_queue_head();
        // Orders run script callbacks, which may destroy this unit (it stays
        // allocated until the beat ends, see EntityRegistry::collect_garbage).
        if (order_step_ended()) {
            return false;
        }
        if (!command_queue_.front().begun) {
            // Moho's IAiCommandDispatchImpl::Execute, on UNITSTATE_Attached or
            // UNITSTATE_BlockCommandQueue.
            if ((parent_entity_id() && is_mobile()) || block_command_queue_) {
                return true;
            }
            // Moho's dispatch makes no task for a build the unit may not make: the order goes.
            if ((command_queue_.front().type == CommandType::BuildMobile ||
                 command_queue_.front().type == CommandType::BuildFactory) &&
                !command_queue_.front().from_guard) {
                const u32 order = command_queue_.front().command_id;
                const bool makes =
                    dispatch_makes_build_task(ctx.L, *this, command_queue_.front(), ctx);
                if (order_step_ended()) {
                    return false;
                }
                if (command_queue_.empty() || command_queue_.front().command_id != order) {
                    continue;
                }
                if (!makes) {
                    command_queue_.pop_front();
                    continue;
                }
            }
            if (command_queue_.front().type == CommandType::TransportReverseLoad &&
                !reverse_load_makes_task(command_queue_.front(), ctx.registry)) {
                command_queue_.pop_front();
                continue;
            }
            if (command_queue_.front().type == CommandType::TransportUnload &&
                !unload_makes_task(command_queue_.front(), ctx.registry)) {
                command_queue_.pop_front();
                continue;
            }
            // Its scripts may change the queue, or kill the unit: look again.
            begin_order(command_queue_.front(), ctx);
            continue;
        }
        UnitCommand& front = command_queue_.front();
        if ((front.from_patrol || front.from_guard) && front.patrol_scan > 0) {
            --front.patrol_scan;
            // An aircraft flies its patrol's leg on meanwhile
            if (front.from_patrol && is_air_unit()) {
                nav_update(command_queue_.size() > 1 ? command_queue_[1].speed_cap : 0.0f);
            }
            return true;
        }
        const CommandType type = front.type;
        const bool builds = type == CommandType::BuildMobile;
        const bool aims_arm = builds || type == CommandType::Repair || type == CommandType::Capture;
        const bool for_guard = front.from_guard;
        const u32 order = front.command_id;
        // Its task's OnEvent wakes it, and the move task on top ends (CUnitMoveTask::Execute).
        if (std::exchange(front.end_walk, false)) {
            abort_move();
        }
        if (++steps > kMaxOrderSteps) {
            spdlog::warn("unit #{}: {} orders ended in one tick; the rest wait for the next",
                         entity_id(), kMaxOrderSteps);
            return true;
        }
        const OrderStep step = run_order(front, dt, ctx, econ_eff);
        if (step == OrderStep::Gone) return false;
        if (aims_arm && (command_queue_.empty() || command_queue_.front().command_id != order ||
                         command_queue_.front().type != type)) {
            aim_builder_arms(nullptr, ctx.L);
        }
        // ~CUnitMobileBuildTask
        if (builds && for_guard && !command_queue_.empty() &&
            command_queue_.front().type == CommandType::Guard) {
            free_order_reservation(ctx.sim);
        }
        if (step == OrderStep::Hold) return true;
    }
    end_gone_fire_at();
    return end_gone_attack(ctx.L);
}

namespace {

/// UNITCOMMAND_OverCharge's dispatch makes its attack task for a target entity (a blip's unit)
/// that isn't its unit's ally.
bool overcharge_task_made(const Unit& unit, const UnitCommand& cmd, const SimContext& ctx) {
    const Entity* target = cmd.target_id ? ctx.registry.find(cmd.target_id) : nullptr;
    if (!target || target->destroyed()) {
        return false;
    }
    return target->army() < 0 || (target->army() != unit.army() &&
                                  !(ctx.sim && ctx.sim->is_ally(unit.army(), target->army())));
}

} // namespace

void Unit::begin_order(UnitCommand& cmd, SimContext& ctx) {
    lua_State* L = ctx.L;
    cmd.begun = true;
    if (takes_formation(cmd) && ctx.sim) {
        const u32 order = cmd.command_id;
        ctx.sim->join_formation(*this, cmd);
        if (order_step_ended() || command_queue_.empty() ||
            command_queue_.front().command_id != order) {
            return;
        }
        // A REBUILDER guards from its own place (guard_place); CUnitWaitForFerryTask walks to its
        // place by the beacon, its move hearing a drag.
        if ((cmd.type != CommandType::Guard || !guard_takes_place(nullptr)) &&
            cmd.type != CommandType::WaitForFerry) {
            take_formation_place(cmd, ctx, false);
        }
    }
    mobile_build_ended_ = false;
    // A move task hears only aborts made while it lives (~CUnitMoveTask unlinks its listener).
    aborted_command_ = 0;
    // CUnitReclaimTask's constructor (CUnitReclaimTask.cpp:254-256)
    if (cmd.type == CommandType::Reclaim && !cmd.from_patrol) {
        abort_move();
    }
    // CUnitTeleportTask's constructor, and CUnitUnloadUnits', which the dispatch makes for a
    // transport with cargo that is no carrier.
    if (cmd.type == CommandType::Teleport ||
        (cmd.type == CommandType::TransportUnload && is_mobile() && !cargo_ids().empty() &&
         !launches_on_unload())) {
        abort_move();
    }
    // Moho's CUnitMoveTask constructor (ShouldUseCurrentCommandTargetPosition):
    // a factory-issued move that is the unit's last order settles its goal.
    if (cmd.type == CommandType::Move && cmd.from_factory && command_queue_.size() == 1 &&
        !has_unit_state(UnitState::TransportLoading) && !has_unit_state(UnitState::Teleporting) &&
        !has_unit_state(UnitState::Guarding)) {
        const Vector3 dest{static_cast<f32>(std::lrint(cmd.target_pos.x)), cmd.target_pos.y,
                           static_cast<f32>(std::lrint(cmd.target_pos.z))};
        if (dest.x != 0 || dest.y != 0 || dest.z != 0) {
            settle_factory_move(cmd, dest, ctx);
        }
    }
    // The dispatch's NewMoveTask hands the move's goal to the navigator as the order comes up.
    if (cmd.type == CommandType::Move && ctx.sim && ctx.sim->moho_pathing() &&
        ctx.sim->path_tables() && !is_air_unit()) {
        set_task_goal(move_goal(cmd, ctx), ctx);
    }
    // Moho's command dispatch makes an attack order's task as the order comes up
    // (CUnitAttackTargetTask); its end stops the attacker (end_gone_attack).
    if (cmd.type == CommandType::Overcharge && overcharge_task_made(*this, cmd, ctx)) {
        cmd.started = true;
    }
    if (cmd.attack_task()) {
        attack_task_ = true;
        attack_task_order_ = cmd.command_id;
        if (const auto aim = attack_aim(cmd, ctx)) {
            cmd.goal_aim = *aim;
        }
    }
    if (cmd.type == CommandType::Overcharge && cmd.started) {
        overcharge_armed_ = true;
        if (Weapon* oc = overcharge_weapon()) {
            oc->call_script(L, "OnEnableWeapon");
            if (order_step_ended()) {
                return;
            }
        }
    }
    if (cmd.type == CommandType::Patrol || cmd.type == CommandType::AggressiveMove) {
        cmd.patrol_from = position();
    }
    if (cmd.type == CommandType::Guard) {
        cmd.guard_ward_unfinished = guard_ward_unfinished(cmd, ctx.registry);
    }
    // A transport's load and a call for one (CUnitLoadUnits, CUnitCallTransport) keep the transport
    // they are made with
    if (cmd.type == CommandType::TransportLoad) {
        static const CategoryName kCarrier{"CARRIER"};
        const Entity* e = cmd.target_id ? ctx.registry.find(cmd.target_id) : nullptr;
        const auto* to = e && e->is_unit() ? static_cast<const Unit*>(e) : nullptr;
        if (to && !to->has_category(kCarrier) && !to->is_staging_platform()) {
            cmd.assigned_id = cmd.target_id;
        }
    }
    // Moho's capture task, and its wait at a ferry beacon, make the order's
    // target their unit's focus as they are made (CUnitCaptureTask's and
    // CUnitWaitForFerryTask's constructors), so its script hears
    // OnAssignedFocusEntity as the order comes up, before the task's first
    // step (a capture's OnStartCapture). Any target still in the sim counts
    // (a weak pointer resolves until the deletion queue drains). The script
    // may change the queue: `cmd` is not touched after it. A capture picks a
    // target point on its target first (CAiTarget::UpdateTarget); a guard's
    // is made as the guard hands it out (guard_dispatch).
    if (cmd.type == CommandType::Capture && cmd.from_guard) {
        return;
    }
    if (cmd.type == CommandType::Repair) {
        Entity* target = cmd.target_id ? ctx.registry.find(cmd.target_id) : nullptr;
        if (!cmd.from_guard && !cmd.from_patrol && target && target->is_unit()) {
            inherit_work(static_cast<Unit&>(*target), L);
        }
        return;
    }
    if (cmd.type == CommandType::Capture || cmd.type == CommandType::WaitForFerry) {
        const Entity* target = cmd.target_id ? ctx.registry.find(cmd.target_id) : nullptr;
        if (cmd.type == CommandType::WaitForFerry) {
            cmd.beacon_id = cmd.target_id;
            set_unit_state(UnitState::WaitForFerry, true);
            set_focus_entity_id(target ? cmd.target_id : EntityId());
        }
        if (target) {
            if (cmd.type == CommandType::Capture && target->is_unit()) {
                (void)static_cast<const Unit*>(target)->pick_target_point(
                    ctx.registry.sim_random());
            }
            notify_focus_assigned(L);
        }
        return;
    }
    // Moho's move, patrol, guard and attack tasks, as they are made: an
    // Immobile NeedUnpack unit's attacker drops its desired target, and with
    // it every weapon's (CAiAttackerImpl::SetDesiredTarget). Retail's
    // DefaultProjectileWeapon packs up on OnLostTarget and, packed, calls
    // SetImmobile(false).
    if (!immobile_ || !need_unpack_) return;
    switch (cmd.type) {
    case CommandType::Move:
    case CommandType::AssistMove: // a land unit's move task, a transport's at its end
    case CommandType::Patrol:
    case CommandType::AggressiveMove:
    case CommandType::Guard:
    case CommandType::Attack: break;
    case CommandType::Overcharge:
        if (!cmd.started) {
            return;
        }
        break;
    default: return;
    }
    for (size_t i = 0; i < weapons_.size(); ++i) {
        // A script may kill the unit, and with it its weapons.
        if (order_step_ended() || is_dying()) {
            return;
        }
        weapons_[i]->drop_target(L);
    }
}

bool Unit::engage(UnitCommand& cmd, lua_State* L) {
    cmd.engaged = true;
    const UnitCommand* const order = &cmd;
    for (size_t i = 0; i < weapons_.size(); ++i) {
        if (order_step_ended() || is_dying()) {
            return false;
        }
        weapons_[i]->drop_target(L);
        weapons_[i]->target_check_clock = 0;
        // A weapon that needs readying hears of the order's target at once
        // (UnitWeapon::NotifyOnGotTarget), before it takes it
        if (weapons_[i]->need_prep && !order_step_ended() && !is_dying()) {
            weapons_[i]->call_script(L, "OnGotTarget");
        }
    }
    return !order_step_ended() && !is_dying() && !command_queue_.empty() &&
           &command_queue_.front() == order;
}

OrderStep Unit::run_order(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff) {
    switch (cmd.type) {
    case CommandType::Stop: return order_stop(ctx.L);
    case CommandType::Move: return order_move(cmd, ctx);
    case CommandType::Attack: return order_attack(cmd, ctx);
    case CommandType::BuildMobile: return order_build_mobile(cmd, dt, ctx, econ_eff);
    case CommandType::BuildFactory:
    case CommandType::Upgrade: return order_build_in_place(cmd, dt, ctx, econ_eff);
    case CommandType::Patrol:
    case CommandType::AggressiveMove: return order_patrol(cmd, ctx);
    case CommandType::Reclaim: return order_reclaim(cmd, dt, ctx);
    case CommandType::Repair: return order_repair(cmd, dt, ctx, econ_eff);
    case CommandType::Capture: return order_capture(cmd, dt, ctx);
    case CommandType::Guard: return order_guard(cmd, dt, ctx, econ_eff);
    case CommandType::Dive: return order_dive(ctx.L);
    case CommandType::Enhance: return order_enhance(cmd, dt, ctx, econ_eff);
    case CommandType::Script: return order_script(cmd, ctx);
    case CommandType::TransportLoad:
    case CommandType::Dock: return order_transport_load(cmd, ctx);
    case CommandType::TransportUnload: return order_transport_unload(cmd, ctx);
    case CommandType::TransportReverseLoad: return order_reverse_load(cmd, ctx);
    case CommandType::Nuke:
    case CommandType::Tactical: return order_fire_at(cmd, ctx);
    case CommandType::Overcharge:
        if (!cmd.started) {
            command_queue_.pop_front();
            return OrderStep::Next;
        }
        return order_attack(cmd, ctx);
    case CommandType::Sacrifice: return order_sacrifice(cmd, ctx);
    case CommandType::Teleport: return order_teleport(cmd, ctx.L);
    case CommandType::Ferry: return order_ferry(cmd, ctx);
    case CommandType::WaitForFerry: return order_wait_for_ferry(cmd, ctx);
    case CommandType::DestroySelf: return order_destroy_self(ctx);
    case CommandType::KillSelf: return order_kill_self(cmd, ctx);
    case CommandType::SpecialAction: return order_special_action(cmd, ctx);
    case CommandType::Pause: return order_pause(ctx.L);
    case CommandType::AssistMove: return order_assist_move(cmd, ctx);
    default: // an order no handler runs: dropped
        command_queue_.pop_front();
        return OrderStep::Next;
    }
}

namespace {

/// `v` as a script's vector, as Moho's SCR_ToLua<Vector3f> makes one: {x, y,
/// z}, with the vector metatable every engine vector carries (v.x), once
/// the Lua side has made it.
void push_script_vector(lua_State* L, const Vector3& v) {
    lua_newtable(L);
    lua_pushnumber(L, v.x);
    lua_rawseti(L, -2, 1);
    lua_pushnumber(L, v.y);
    lua_rawseti(L, -2, 2);
    lua_pushnumber(L, v.z);
    lua_rawseti(L, -2, 3);
    lua_pushstring(L, "__osc_vector_mt");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1)) {
        lua_setmetatable(L, -2);
    } else {
        lua_pop(L, 1);
    }
}

} // namespace

OrderStep Unit::order_special_action(UnitCommand& cmd, SimContext& ctx) {
    // IAiCommandDispatchImpl's UNITCOMMAND_SpecialAction (faf-re
    // DispatchQueuedCommand, 0x00608EF0): as the order comes up, the unit's
    // script hears OnSpecialAction(location), `location` where the order
    // aims as CAiTarget::GetTargetPosGun(false) gives it: a unit's target
    // point, another entity's place, the ground's point; NaNs for a target
    // gone from the sim. No task follows, so the dispatch takes the order
    // off and runs the next one in the same tick.
    Vector3 location = cmd.target_pos;
    if (cmd.target_id) {
        const Entity* target = ctx.registry.find(cmd.target_id);
        if (!target) {
            const f32 nan = std::numeric_limits<f32>::quiet_NaN();
            location = {nan, nan, nan};
        } else if (target->is_unit()) {
            location = static_cast<const Unit*>(target)->target_point(cmd.target_point);
        } else {
            location = target->position();
        }
    }
    const u32 order_id = cmd.command_id;
    lua_State* L = ctx.L;
    if (L && lua_table_ref() >= 0) {
        const int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, lua_table_ref());
        const int self = lua_gettop(L);
        lua_pushstring(L, "OnSpecialAction");
        lua_gettable(L, self);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, self);
            push_script_vector(L, location);
            if (lua_pcall(L, 2, 0, 0) != 0) {
                spdlog::warn("OnSpecialAction error: {}", lua_tostring(L, -1));
            }
        }
        lua_settop(L, top);
    }
    if (order_step_ended()) {
        return OrderStep::Gone;
    }
    // The script may have changed the queue (Moho's dispatch then starts
    // over at its new head); otherwise the order is done.
    if (!command_queue_.empty() && &command_queue_.front() == &cmd &&
        command_queue_.front().command_id == order_id) {
        command_queue_.pop_front();
    }
    return OrderStep::Next;
}

OrderStep Unit::order_destroy_self(SimContext& ctx) {
    // IAiCommandDispatchImpl's UNITCOMMAND_DestroySelf: unit->Destroy(), as a
    // script's Destroy does it
    command_queue_.pop_front();
    if (ctx.L && lua_table_ref() >= 0) {
        const int top = lua_gettop(ctx.L);
        lua_rawgeti(ctx.L, LUA_REGISTRYINDEX, lua_table_ref());
        lua_pushstring(ctx.L, "Destroy");
        lua_gettable(ctx.L, -2);
        if (lua_isfunction(ctx.L, -1)) {
            lua_pushvalue(ctx.L, top + 1);
            if (lua_pcall(ctx.L, 1, 0, 0) != 0) {
                spdlog::warn("Destroy error: {}", lua_tostring(ctx.L, -1));
            }
        }
        lua_settop(ctx.L, top);
    }
    if (!destroyed()) {
        ctx.registry.destroy(*this);
    }
    return OrderStep::Gone;
}

OrderStep Unit::order_kill_self(UnitCommand& cmd, SimContext& ctx) {
    // IAiCommandDispatchImpl::KillSelf: Unit::Kill clears the queue itself before OnKilled; an
    // order whose kill the script refused goes with the next dispatch.
    const u32 order_id = cmd.command_id;
    if (ctx.sim) {
        ctx.sim->kill_unit(*this, "Damage", this);
    }
    if (order_step_ended() || dead()) {
        return OrderStep::Gone;
    }
    if (still_heads(cmd, order_id)) {
        command_queue_.pop_front();
    }
    return OrderStep::Next;
}

OrderStep Unit::order_pause(lua_State* L) {
    // IAiCommandDispatchImpl's UNITCOMMAND_Pause: SetPaused(!IsPaused()) as
    // the order comes up. It makes no task, so the order is done and the next
    // one starts in the same tick. A unit without RULEUCC_Pause or
    // RULEUTC_GenericToggle takes the order but stays as it is (SetPaused's
    // check). Its script hears OnPaused or OnUnpaused, and may change the
    // queue: the order goes only if it is still the head.
    const UnitCommand* head = &command_queue_.front();
    const u32 order_id = head->command_id;
    pause(L, !paused_);
    if (order_step_ended()) {
        return OrderStep::Gone;
    }
    if (!command_queue_.empty() && &command_queue_.front() == head &&
        command_queue_.front().command_id == order_id)
        command_queue_.pop_front();
    return OrderStep::Next;
}

OrderStep Unit::order_stop(lua_State* L) {
    abort_move();
    command_queue_.pop_front();
    run_stop(L);
    return OrderStep::Next;
}

void Unit::settle_factory_move(UnitCommand& cmd, Vector3 dest, SimContext& ctx) {
    if (!ctx.sim || !ctx.terrain) {
        return;
    }
    prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()), dest, 0,
                 nullptr, {true, ctx.sim});
    cmd.goal_prepared = true;
    cmd.prepared_goal = dest;
    cmd.prepared_for = cmd.target_pos;
    reserve_for_order(cmd.command_id, dest, ctx.sim);
}

namespace {

/// CAiFormationInstance::CalcFormationSpeed for a guard's group: 0.85 of the group's speed, itself
/// 0.85 of the least MaxSpeed of its surface units
f32 guard_pace(const Unit& unit, const Formation* formation, const EntityRegistry& registry) {
    f32 slowest = unit.max_speed();
    if (formation) {
        for (const EntityId id : formation->units) {
            const Entity* e = registry.find(id);
            if (!e || e->destroyed() || !e->is_unit()) {
                continue;
            }
            const auto& u = static_cast<const Unit&>(*e);
            if (!u.can_fly() && !u.is_dying()) {
                slowest = std::min(slowest, u.max_speed());
            }
        }
    }
    return 0.85f * std::min(0.85f * slowest, unit.effective_speed());
}

} // namespace

void Unit::take_formation_place(UnitCommand& cmd, SimContext& ctx, bool under_way) {
    const Formation* formation = ctx.sim->formation_of(cmd);
    if (cmd.type == CommandType::Attack) {
        cmd.has_slot = formation && formation->offsets.contains(entity_id());
        return;
    }
    const bool placed = cmd.goal_prepared;
    const auto place = ctx.sim->formation_place(*this, cmd, under_way);
    cmd.goal_prepared = place.has_value();
    cmd.prepared_goal = place.value_or(cmd.target_pos);
    cmd.prepared_for = cmd.target_pos;
    if (cmd.type != CommandType::Guard) {
        cmd.speed_cap = formation && cmd.form_move ? formation->pace : 0;
    } else if (can_fly()) {
        cmd.speed_cap = 0;
    } else if (formation || placed) {
        cmd.speed_cap = guard_pace(*this, formation, ctx.registry);
    }
    ctx.registry.bump_command_version(cmd.command_id);
}

Vector3 Unit::land_goal(const Vector3& goal, SimContext& ctx) {
    if (command_queue_.empty()) {
        return goal;
    }
    const u32 order = command_queue_.front().command_id;
    if (structure_cold_ && structure_cold_->land_goal.held &&
        structure_cold_->land_goal.order == order && structure_cold_->land_goal.asked.x == goal.x &&
        structure_cold_->land_goal.asked.z == goal.z) {
        return structure_cold_->land_goal.at;
    }
    Vector3 at = air_target(goal, ctx.terrain);
    if (ctx.sim && ctx.terrain) {
        prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()), at, 0,
                     nullptr, {true, ctx.sim});
        reserve_for_order(order, at, ctx.sim);
    }
    ensure_structure_cold().land_goal = {true, order, goal, at, false};
    return at;
}

void Unit::end_land_goal(SimState* sim, bool forget) {
    if (structure_cold_ && structure_cold_->land_goal.held &&
        structure_cold_->order_reservation.held &&
        structure_cold_->order_reservation.order == structure_cold_->land_goal.order) {
        free_order_reservation(sim);
    }
    if (forget) {
        if (structure_cold_) structure_cold_->land_goal = {};
    } else {
        ensure_structure_cold().land_goal.arrived = true;
    }
}

bool Unit::reach_land_goal(const Vector3& goal, SimContext& ctx) {
    const Vector3 at = land_goal(goal, ctx);
    if (structure_cold_ && structure_cold_->land_goal.arrived) {
        return true;
    }
    const Vector3 heading = navigator_.goal();
    if ((!navigator_.is_moving() && !navigator_.ended()) || heading.x != at.x ||
        heading.z != at.z) {
        set_path_goal(at, ctx);
        air_move_task_made();
        stage_orders();
    }
    if (nav_update()) {
        return false;
    }
    end_land_goal(ctx.sim, false);
    abort_move();
    return true;
}

void Unit::drop_landing_for_goal(SimState* sim) {
    // One taking off this tick is MovingUp again from CalcMoveAir
    if (current_altitude_ > 0.0f) {
        set_unit_state(UnitState::MovingUp, false);
    }
    set_unit_state(UnitState::MovingDown, false);
    if (air_flight_ && air_flight_->idle_landing.descending) {
        air_flight_->idle_landing.descending = false;
        if (sim) {
            free_landing_reservation(*sim);
        }
    }
}

OrderStep Unit::order_move(UnitCommand& cmd, SimContext& ctx) {
    return order_move_to(cmd, move_goal(cmd, ctx), ctx);
}

OrderStep Unit::order_move_to(UnitCommand& cmd, const Vector3& goal, SimContext& ctx) {
    // Moho's move task hears AINAVEVENT_Aborted as a failure: the order ends.
    if (aborted_command_ != 0 && cmd.command_id == aborted_command_) {
        aborted_command_ = 0;
        if (cmd.goal_prepared) {
            free_order_reservation(ctx.sim);
        }
        command_queue_.pop_front();
        abort_move();
        return OrderStep::Next;
    }
    const bool task_made = is_air_unit() && !std::exchange(cmd.approached, true);
    if (task_made) {
        drop_landing_for_goal(ctx.sim);
        air_move_task_made();
    }
    if (task_made || (!navigator_.is_moving() && !navigator_.ended()) ||
        navigator_.goal().x != goal.x || navigator_.goal().z != goal.z) {
        set_path_goal(goal, ctx);
        stage_orders();
    }
    if (!nav_update(cmd.speed_cap)) {
        if (cmd.goal_prepared) {
            free_order_reservation(ctx.sim);
        }
        command_queue_.pop_front();
        // ~CUnitMoveTask: with no order being issued, ComputeNextCommandIsInstant holds.
        abort_move();
        return OrderStep::Next;
    }
    return OrderStep::Hold; // Still moving
}

Vector3 Unit::move_goal(UnitCommand& cmd, SimContext& ctx) {
    // An order moved (Moho's move task hears the command's event): its place in the formation
    // there, or for a settled goal its new cell's centre, settled again.
    const bool moved =
        cmd.target_pos.x != cmd.prepared_for.x || cmd.target_pos.z != cmd.prepared_for.z;
    if (cmd.goal_prepared && moved && !cmd.formation.empty() && ctx.sim) {
        take_formation_place(cmd, ctx, true);
    } else if (cmd.goal_prepared && moved) {
        const OccupancyRect cell = footprint_rect(footprint(), cmd.target_pos.x, cmd.target_pos.z);
        Vector3 centre{static_cast<f32>(cell.x0 + cell.x1) * 0.5f, cmd.target_pos.y,
                       static_cast<f32>(cell.z0 + cell.z1) * 0.5f};
        if (ctx.terrain) {
            centre.y = ctx.terrain->get_terrain_height(centre.x, centre.z);
        }
        settle_factory_move(cmd, centre, ctx);
    }
    return cmd.goal_prepared ? cmd.prepared_goal : cmd.target_pos;
}

bool Unit::runs_move_task() const {
    if (!navigator_.busy() || command_queue_.empty() || !command_queue_.front().begun) {
        return false;
    }
    const UnitCommand& head = command_queue_.front();
    switch (head.type) {
    case CommandType::Move:
    case CommandType::AssistMove:
    case CommandType::TransportLoad:
    case CommandType::TransportReverseLoad:
    case CommandType::TransportUnload:
    case CommandType::Dock:
    case CommandType::Ferry:
    case CommandType::WaitForFerry: return true;
    case CommandType::BuildMobile:
        return head.clearing_prop_id
                   ? head.clearing_approached && reclaim_target_id_ != head.clearing_prop_id
                   : head.approached && !head.reached;
    case CommandType::Repair: return head.approached && !head.reached;
    case CommandType::Reclaim: return head.approached && reclaim_target_id_ != head.target_id;
    case CommandType::Capture: return head.approached && capture_target_id_ != head.target_id;
    case CommandType::Sacrifice: return head.approached && !head.started;
    // An engineer's walk up to its factory (TASKSTATE_Preparing).
    case CommandType::Guard: return head.prepared;
    default: return false;
    }
}

bool Unit::walks_for(const UnitCommand& cmd, const EntityRegistry& registry) const {
    if (command_queue_.empty() || &command_queue_.front() != &cmd || !cmd.begun || !is_mobile()) {
        return false;
    }
    // CUnitCallTransport's walk is a move task under the unit's command
    if (runs_call(cmd)) {
        return cmd.reached && beam_up_ticks_ == 0 && navigator_.busy();
    }
    switch (cmd.type) {
    case CommandType::Move: return true;
    case CommandType::Patrol:
    case CommandType::AggressiveMove: return cmd.patrol_moving;
    case CommandType::Sacrifice: return cmd.approached && !cmd.started && navigator_.busy();
    case CommandType::AssistMove:
        return cmd.assist_phase == AssistPhase::Walking && !cmd.assigned_id;
    case CommandType::WaitForFerry:
        return cmd.goal_prepared && !cmd.approached && navigator_.busy();
    case CommandType::Guard: {
        const Entity* ward = cmd.target_id ? registry.find(cmd.target_id) : nullptr;
        return ward && !ward->destroyed() && ward->is_unit() && cmd.goal_prepared &&
               navigator_.busy() && guard_walks_up(cmd, static_cast<const Unit&>(*ward));
    }
    default: return walks_to_work(cmd);
    }
}

void Unit::walk_to_moved(UnitCommand& cmd, SimContext& ctx) {
    if (cmd.type == CommandType::Move || cmd.type == CommandType::Patrol ||
        cmd.type == CommandType::AggressiveMove || cmd.type == CommandType::AssistMove) {
        set_task_goal(move_goal(cmd, ctx), ctx);
        return;
    }
    if (cmd.type == CommandType::WaitForFerry && ctx.sim) {
        if (const auto place = ctx.sim->formation_place(*this, cmd, true)) {
            set_task_goal(*place, ctx);
            return;
        }
    }
    Vector3 to = cmd.target_pos;
    if (const Entity* target = cmd.target_id ? ctx.registry.find(cmd.target_id) : nullptr) {
        to = target->is_unit() ? static_cast<const Unit*>(target)->target_point(cmd.target_point)
                               : target->position();
    }
    set_task_goal(to, ctx);
}

namespace {

/// CAiAttackerImpl::GetDesiredTarget()->HasTarget()
bool has_desired_target(const EntityRegistry& registry, EntityId id) {
    const Entity* e = id ? registry.find(id) : nullptr;
    if (!e || e->destroyed() || !e->is_unit()) {
        return false;
    }
    const auto& queue = static_cast<const Unit*>(e)->command_queue();
    if (queue.empty() || queue.front().type != CommandType::Attack || !queue.front().engaged) {
        return false;
    }
    const EntityId target = queue.front().target_id;
    const Entity* t = target ? registry.find(target) : nullptr;
    return !target ||
           (t && !t->destroyed() && !(t->is_unit() && static_cast<const Unit*>(t)->is_dying()));
}

bool sub_under_water(const Unit& unit) {
    return unit.motion_type_enum() == MotionType::SurfacingSub &&
           unit.layer_enum() == UnitLayer::Sub;
}

/// An attack order its unit keeps with no weapon that can hit its target
/// (CUnitAttackTargetTask::TaskTick's first test, which ends the task
/// otherwise): a FormAttack's, whose task the dispatch makes with byte +0x8D
/// set (0x5F92A0; UNITCOMMAND_Attack's, 0x5F9220, clears it), a DIRECTFIRE
/// unit's, or a surfacing sub's under water, which surfaces to attack.
/// Moho's sub test reads AI.AutoSurfaceToAttack too, true unless a blueprint
/// says otherwise; no retail or FAF blueprint does, so it is not read here.
bool keeps_attack_without_weapon(const Unit& unit, const UnitCommand& cmd) {
    static const CategoryName kDirectFire{"DIRECTFIRE"};
    return (cmd.form_attack && !cmd.formation_dropped) || unit.has_category(kDirectFire) ||
           sub_under_water(unit);
}

/// Moho's CAiAttackerImpl::IsTooClose: no weapon that can hit the target has a solution for it,
/// and one has it inside its minimum range
bool too_close_to(const Unit& unit, const Entity& target, f32 dist2, const SimState* sim,
                  SimRandom* rng) {
    bool inside = false;
    for (const auto& w : unit.weapons()) {
        if (w->dummy || !w->can_attack(target, sim, rng)) {
            continue;
        }
        const Weapon::Solution status = w->solution_status(unit, target.position(), dist2);
        if (status == Weapon::Solution::Available && w->enabled) {
            return false;
        }
        if (status == Weapon::Solution::InsideMinRange) {
            inside = true;
        }
    }
    return inside;
}

/// CFormationInstance::GetAdjustedFormationPosition
Vector3 adjusted_formation_cell(SimState& sim, const Unit& unit, const UnitCommand& cmd,
                                const Vector3& aim) {
    const std::array<f32, 2> at = sim.formation_spot(unit, cmd, aim.x, aim.z, false)
                                      .value_or(std::array<f32, 2>{aim.x, aim.z});
    const OccupancyRect cell = footprint_rect(unit.footprint(), at[0], at[1]);
    return Vector3{static_cast<f32>(cell.x0 + cell.x1) * 0.5f, aim.y,
                   static_cast<f32>(cell.z0 + cell.z1) * 0.5f};
}

/// CAiAttackerImpl::VectorIsWithinAttackRange
bool within_attack_range(const Unit& unit, const Vector3& at) {
    const f32 dx = unit.position().x - at.x;
    const f32 dz = unit.position().z - at.z;
    const f32 dist2 = dz * dz + dx * dx;
    return std::any_of(unit.weapons().begin(), unit.weapons().end(), [&](const auto& w) {
        return w->enabled && w->max_range * w->max_range > dist2;
    });
}

} // namespace

OrderStep Unit::order_attack(UnitCommand& cmd, SimContext& ctx) {
    static const CategoryName kTargetChaser{"TARGETCHASER"};
    auto& registry = ctx.registry;
    // A structure or a TARGETCHASER keeps no slot in its formation (Moho's
    // attack task drops the formation as it starts for them).
    if (cmd.has_slot && (!is_mobile() || has_category(kTargetChaser) || !ctx.sim)) {
        cmd.has_slot = false;
    }
    // Attack: move toward target if out of weapon range, else stop
    if (!cmd.target_id) {
        // A patrol's or a guard's fight, its order moved to a place
        // (CUnitAttackTargetTask::HandleCommandEvent)
        if (cmd.from_patrol || cmd.from_guard) {
            if (cmd.engaged) {
                end_attack_run(*this);
            }
            release_navigator();
            command_queue_.pop_front();
            return OrderStep::Next;
        }
        return order_attack_ground(cmd, ctx);
    }
    auto* target = registry.find(cmd.target_id);
    const auto reach2 = [&] {
        f32 best_range = 0.0f;
        for (const auto& w : weapons_) {
            if (w->enabled && !w->fire_on_death && !w->manual_fire) {
                best_range = std::max(best_range, w->max_range);
            }
        }
        return best_range * best_range;
    };
    const auto task_ends = [&] {
        end_attack_task();
        command_queue_.pop_front();
        return OrderStep::Next;
    };
    // CUnitAttackTargetTask's mWeapon, an OverCharge's: TASKSTATE_5 after its Fire, 10 frames on
    const Weapon* const task_weapon =
        cmd.type == CommandType::Overcharge ? overcharge_weapon() : nullptr;
    if (task_weapon && cmd.launched) {
        if (cmd.task_wait == 0) {
            cmd.task_wait = 9;
        }
        if (--cmd.task_wait > 0) {
            return OrderStep::Hold;
        }
        end_attack_task();
        return task_ends();
    }
    const auto go_to_place = [&](const Vector3& at) {
        const f32 px = at.x - position().x;
        const f32 pz = at.z - position().z;
        if (px * px + pz * pz <= reach2()) {
            return task_ends();
        }
        if (!navigator_.is_moving() || navigator_.goal().x != at.x || navigator_.goal().z != at.z) {
            set_path_goal(at, ctx);
        }
        nav_update();
        return OrderStep::Hold;
    };
    static const CategoryName kMobile{"MOBILE"};
    const bool mobile_target =
        target && target->is_unit() && static_cast<const Unit*>(target)->has_category(kMobile);
    const auto target_aim = [&] {
        return target->is_unit() ? static_cast<const Unit*>(target)->target_point(cmd.target_point)
                                 : target->position();
    };
    const auto formation_cell = [&](const Vector3& aim) {
        return adjusted_formation_cell(*ctx.sim, *this, cmd, aim);
    };
    // faf-re CUnitAttackTargetTask::TaskTick, CAiTarget::HasTarget: a dying unit is no target.
    const bool dead = target && target->is_unit() && static_cast<const Unit*>(target)->is_dying();
    const bool gone = !target || target->destroyed();
    if (gone || dead) {
        // A blip is the target until it is gone, its unit dead or not.
        const ReconBlip* blip = cmd.blip && ctx.sim ? ctx.sim->find_blip(cmd.blip) : nullptr;
        if (blip) {
            cmd.target_pos = blip->position;
        }
        // Moho's guard and patrol tasks run their fights with no command of their own
        const auto commands = static_cast<size_t>(
            std::count_if(command_queue_.begin(), command_queue_.end(),
                          [](const UnitCommand& c) { return !c.from_guard && !c.from_patrol; }));
        if (!blip && (cmd.engaged ? command_queue_.size() : commands) >= 2) {
            if (cmd.engaged) {
                end_attack_run(*this);
            }
            return task_ends();
        }
        if (!cmd.engaged && is_mobile()) {
            const bool behind = !gone && target->is_unit() && (blip || !cmd.blip);
            return order_attack_lost(cmd, behind ? static_cast<const Unit*>(target) : nullptr, blip,
                                     mobile_target, task_weapon, ctx);
        }
        if (cmd.engaged) {
            end_attack_run(*this);
            cmd.engaged = false;
        }
        if (cmd.blip) {
            return go_to_place(cmd.target_pos);
        }
        if (gone) {
            return task_ends();
        }
        return go_to_place(cmd.has_slot && !mobile_target ? formation_cell(target_aim())
                                                          : target->position());
    }
    if (cmd.blip) {
        if (const ReconBlip* blip = ctx.sim ? ctx.sim->find_blip(cmd.blip) : nullptr) {
            cmd.target_pos = blip->position;
        }
    }
    // Check distance to target
    f32 dx = target->position().x - position().x;
    f32 dz = target->position().z - position().z;
    f32 dist2 = dx * dx + dz * dz;
    // Its longest weapon's range: only needed for un-armed guard/patrol leashes.
    f32 range2 = 0.0f;
    if ((cmd.from_guard || cmd.from_patrol) && !cmd.leash_armed && !cmd.engaged) {
        range2 = reach2();
    }
    // A guard's or patrol's fight goes only so far (Moho's acquire task,
    // CheckTargetGuardExempt): once the unit has come within reach of its
    // target, it gives up beyond GuardReturnRadius of what it guards, or of
    // where its patrol broke off, and the guard or patrol carries on.
    if (cmd.from_guard || cmd.from_patrol) {
        if (dist2 <= range2 || cmd.engaged) cmd.leash_armed = true;
        if (cmd.leash_armed) {
            const Entity* by = cmd.leash_anchor_id ? registry.find(cmd.leash_anchor_id) : nullptr;
            const Vector3 anchor = by && !by->destroyed() ? by->position() : cmd.leash_anchor_pos;
            const f32 ax = position().x - anchor.x;
            const f32 ay = position().y - anchor.y;
            const f32 az = position().z - anchor.z;
            if (ax * ax + ay * ay + az * az > guard_return_radius_ * guard_return_radius_) {
                if (cmd.engaged) end_attack_run(*this);
                abort_move();
                command_queue_.pop_front();
                return OrderStep::Next;
            }
        }
    }
    // Moho's attack task asks UnitWeapon::CanAttackTarget as it ticks, till its attacker has the
    // target; each ask of a target on the seabed draws for a target point
    SimRandom* const rng =
        cmd.engaged || (is_mobile() && cmd.backoff_wait > 1) ? nullptr : &registry.sim_random();
    const auto ask_attacker = [&] {
        for (const auto& w : weapons_) {
            if (!w->dummy && w->can_attack(*target, ctx.sim, rng)) {
                return;
            }
        }
    };
    // In reach once its target weapon has a firing solution for the target, heading arc and
    // minimum range included (CUnitAttackTargetTask::TaskTick, Processing:
    // TargetIsWithinWeaponAttackRange); with no target weapon, never.
    const Weapon* const weapon =
        task_weapon ? task_weapon : target_weapon(*this, *target, ctx.sim, rng);
    if (rng && !cmd.prepared && (weapon || keeps_attack_without_weapon(*this, cmd))) {
        // Preparing, then Waiting, Update's first look on the ground and Processing (or an
        // immobile unit's Complete), each returning 0
        cmd.prepared = true;
        if (!task_weapon && !target_weapon(*this, *target, ctx.sim, rng) &&
            sub_under_water(*this)) {
            if (!auto_surface_mode()) {
                return task_ends();
            }
            if (!surfacing()) {
                const u32 order = cmd.command_id;
                start_surfacing(ctx.L);
                if (order_step_ended()) {
                    return OrderStep::Gone;
                }
                if (is_dying() || !still_heads(cmd, order)) {
                    return OrderStep::Hold;
                }
            }
        }
        if (is_mobile() && !can_fly() && target_weapon(*this, *target, ctx.sim, rng)) {
            target_weapon(*this, *target, ctx.sim, rng);
        }
        if (!task_weapon) {
            target_weapon(*this, *target, ctx.sim, rng);
        }
    }
    // Update's goals go by the attacker's target weapon, not the task's own
    const Weapon* const goal_weapon = task_weapon ? target_weapon(*this, *target, ctx.sim) : weapon;
    const bool in_reach =
        weapon && weapon->enabled &&
        weapon->solution_status(*this, target->position(), dist2) == Weapon::Solution::Available;
    // A plain attack's unit with no weapon that can hit its target gives the
    // order up, unless it is DIRECTFIRE or a sub under water
    // (CUnitAttackTargetTask::TaskTick's first test, every tick: its
    // attacker's target weapon is gone). A FormAttack's carries on. A weapon
    // can hit it if its layers and categories take it, switched off or not:
    // Moho's UnitWeapon::CanAttackTarget asks nothing of alliance, cloak or
    // DoNotTarget, and passes over a disabled weapon only with
    // IgnoreIfDisabled (Weapon::can_attack).
    if (!weapon && !keeps_attack_without_weapon(*this, cmd)) {
        return task_ends();
    }
    // An immobile unit's attacker has the target from the start, and the attack fails once its
    // target weapon has no solution for it (CUnitAttackTargetTask::HandleAiAttackerEvent).
    if (!is_mobile() && cmd.engaged && weapon && weapon->enabled && !in_reach) {
        command_queue_.pop_front();
        return OrderStep::Next;
    }
    const auto weapon_goal = [&](f32 x, f32 z, f32 y) {
        set_weapon_goal(*goal_weapon, x, z, y, ctx);
    };
    // CUnitAttackTargetTask::Update's formation branch
    const auto formation_look = [&] {
        const Vector3 aim = target_aim();
        cmd.goal_aim = aim;
        if (mobile_target) {
            ctx.sim->centre_formation(cmd, aim.x, aim.z);
        } else {
            cmd.goal_aim = formation_cell(aim);
        }
        const bool grounded = !cmd.approached && !can_fly();
        cmd.approached = true;
        if (!grounded) {
            set_task_goal(aim, ctx);
        } else if (!goal_weapon) {
            set_task_goal(formation_cell(aim), ctx);
        } else {
            const std::array<f32, 2> at = ctx.sim->formation_spot(*this, cmd, aim.x, aim.z, false)
                                              .value_or(std::array<f32, 2>{aim.x, aim.z});
            weapon_goal(at[0], at[1], aim.y);
        }
    };
    // in the task's Waiting state, before Processing
    const bool looked = cmd.has_slot && !cmd.approached;
    if (looked) {
        formation_look();
    }
    const auto close_in = [&](bool look_again) {
        const Vector3 aim = target_aim();
        // Moho's TaskTick, Processing: the goal stays while the navigator is busy, till a mobile
        // target is more than 10 (an aircraft's, 2) off where it was when the goal was set
        const auto stays = [&] {
            const f32 ax = cmd.goal_aim.x - aim.x;
            const f32 ay = cmd.goal_aim.y - aim.y;
            const f32 az = cmd.goal_aim.z - aim.z;
            const f32 apart = can_fly() ? 2.0f : 10.0f;
            const bool moved = mobile_target && std::sqrt(az * az + ay * ay + ax * ax) > apart;
            return !moved || (ctx.sim && ctx.sim->unit_wont_fit_at(*this, aim.x, aim.z));
        };
        if (cmd.has_slot) {
            if (looked) {
                nav_update();
            } else if (!look_again && navigator_.busy() && stays()) {
                approach_update(ctx);
            } else if (!look_again && navigator_.busy()) {
                set_task_goal(formation_cell(aim), ctx); // RefreshNavigationGoal
                cmd.goal_aim = aim;
                nav_update();
            } else {
                formation_look();
                nav_update();
            }
            return;
        }
        const Vector3 goal = target->position();
        if (can_fly()) {
            if (!navigator_.busy() || !stays()) {
                cmd.goal_aim = aim;
            }
            if (!navigator_.is_moving() || navigator_.goal().x != goal.x ||
                navigator_.goal().z != goal.z) {
                set_path_goal(goal, ctx, mobile_target);
            }
            nav_update();
            return;
        }
        if (cmd.approached && !look_again && navigator_.busy() && stays()) {
            approach_update(ctx);
            return;
        }
        cmd.goal_aim = aim;
        // Moho's Update: the task's first look sends its unit to its target weapon's square about
        // the target (SetWeaponGoal, while mIsGrounded)
        if (!cmd.approached && goal_weapon) {
            cmd.approached = true;
            weapon_goal(aim.x, aim.z, goal.y);
            nav_update();
            return;
        }
        cmd.approached = true;
        if (!navigator_.is_moving() || navigator_.goal().x != goal.x ||
            navigator_.goal().z != goal.z) {
            set_path_goal(goal, ctx, mobile_target);
        }
        nav_update();
    };
    // TaskTick's Processing while mIgnoreFormationUpdates
    if (cmd.form_attack && cmd.has_slot) {
        const EntityId leader = ctx.sim->formation_leader(*this, cmd);
        if (leader != entity_id()) {
            if (!has_desired_target(registry, leader)) {
                if (looked) {
                    nav_update();
                } else {
                    approach_update(ctx);
                }
                return OrderStep::Hold;
            }
            cmd.has_slot = false;
            cmd.formation_dropped = true;
            close_in(true);
            return OrderStep::Hold;
        }
    }
    const auto too_close = [&] { return too_close_to(*this, *target, dist2, ctx.sim, rng); };
    // The task's Starting state: too close, the unit backs off GuardScanRadius from the target and
    // looks again 9 ticks on (return 10)
    if (is_mobile() && cmd.backoff_wait > 1) {
        --cmd.backoff_wait;
        nav_update();
        return OrderStep::Hold;
    }
    const bool looked_again = is_mobile() && cmd.backoff_wait == 1;
    if (looked_again) {
        cmd.backoff_wait = 0;
        if (too_close() && dist2 > 0) {
            back_off(cmd, *target, ctx);
            return OrderStep::Hold;
        }
        if (!task_weapon) {
            target_weapon(*this, *target, ctx.sim, rng);
        }
    }
    // Processing's TargetIsWithinWeaponAttackRange
    if (rng && is_mobile() && weapon && weapon->enabled) {
        weapon->can_attack(*target, ctx.sim, rng);
    }
    // A winged aircraft flies at its target and, once within a weapon's
    // reach or its EngageDistance, makes its runs: Moho's attack task hands
    // the target to the attacker and CalcMoveAir flies the combat tactics
    // from then on. It never parks at range.
    if (air_combat_rules().winged && layer_enum() == UnitLayer::Air && ctx.sim) {
        const f32 engage_distance = air_combat_rules().engage_distance;
        if (!cmd.engaged && (in_reach || dist2 < engage_distance * engage_distance)) {
            cmd.has_slot = false;
            cmd.formation_dropped = true;
            ask_attacker();
            if (!engage(cmd, ctx.L)) {
                return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
            }
        }
        if (cmd.engaged) {
            navigator_.abort_move();
            set_course({.kind = AirCourse::Kind::Run, .target_id = target->entity_id()});
            return OrderStep::Hold;
        }
    }
    // A hovering aircraft is handed its target alike, and from then on
    // circles its target point (Moho's CalcCirclingOrientation, at
    // GetTargetPosGun) at its target weapon's reach, facing it.
    if (circles(*this) && ctx.sim) {
        const f32 engage_distance = air_combat_rules().engage_distance;
        if (!cmd.engaged && (in_reach || dist2 < engage_distance * engage_distance)) {
            cmd.has_slot = false;
            cmd.formation_dropped = true;
            ask_attacker();
            if (!engage(cmd, ctx.L)) {
                return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
            }
        }
        if (cmd.engaged) {
            navigator_.abort_move();
            CircleAround around;
            around.center = target->is_unit()
                                ? static_cast<const Unit*>(target)->target_point(cmd.target_point)
                                : target->position();
            around.move_goal = ctx.sim->keep_motion_target(target->position(), army());
            around.top_speed = navigator_.speed_through_goal();
            // (asked again: engage's scripts may have switched a weapon off)
            const Weapon* const circling = target_weapon(*this, *target, ctx.sim);
            around.weapon_radius = circling ? circling->max_range : 0.0f;
            around.target_in_air = target->is_unit() &&
                                   static_cast<const Unit*>(target)->layer_enum() == UnitLayer::Air;
            set_course({.kind = AirCourse::Kind::Circle, .around = around});
            return OrderStep::Hold;
        }
    }
    if (!in_reach && is_mobile()) {
        cmd.facing_clock = 0;
        if (too_close()) {
            cmd.backoff_wait = 1;
            nav_update();
        } else {
            close_in(looked_again);
        }
    } else {
        // In reach, the formation is dropped: from now on the unit attacks
        // as a plain attack does (TaskTick's Processing: mFormation = null).
        cmd.has_slot = false;
        cmd.formation_dropped = cmd.formation_dropped || is_mobile();
        cmd.approached = true;
        // ...and its attacker is handed the target (UpdateAttacker's
        // SetDesiredTarget)
        const bool taken = !cmd.engaged;
        if (taken) {
            if (is_mobile()) {
                ask_attacker();
            }
            if (!engage(cmd, ctx.L)) {
                return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
            }
        }
        // Moho's AAS_6: while its target weapon passes over the target (ReTargetOnMiss), the
        // attack task sends it at the target
        const auto passed_over = [&] {
            const Weapon* const w = target_weapon(*this, *target, ctx.sim);
            return w && w->retarget_cooldown != 0;
        };
        if (is_mobile() && !can_fly() && passed_over()) {
            cmd.facing_clock = 0;
            close_in(true);
            return OrderStep::Hold;
        }
        if (can_fly()) {
            close_in(false);
        }
        if (attack_completes(cmd, taken, ctx) && attack_angle_ > 0.0f) {
            face_attacked(cmd, target_aim());
        }
    }
    return OrderStep::Hold; // Stay on this command
}

// CUnitAttackTargetTask::TaskTick, its target lost: the first tests, then Processing's
// VectorIsWithinAttackRange(mTargetPosition), an idle navigator's Update.
OrderStep Unit::order_attack_lost(UnitCommand& cmd, const Unit* behind, const ReconBlip* blip,
                                  bool mobile_target, const Weapon* task_weapon, SimContext& ctx) {
    if (cmd.backoff_wait > 1) {
        --cmd.backoff_wait;
        nav_update();
        return OrderStep::Hold;
    }
    const bool looks_again = cmd.backoff_wait == 1;
    cmd.backoff_wait = 0;
    SimRandom* const rng = &ctx.registry.sim_random();
    const Weapon* const weapon =
        task_weapon ? task_weapon
                    : (behind ? target_weapon(*this, *behind, ctx.sim, rng) : nullptr);
    const Weapon* const goal_weapon =
        task_weapon ? (behind ? target_weapon(*this, *behind, ctx.sim) : nullptr) : weapon;
    const auto task_ends = [&] {
        end_attack_task();
        command_queue_.pop_front();
        return OrderStep::Next;
    };
    if (!weapon && !keeps_attack_without_weapon(*this, cmd)) {
        return task_ends();
    }
    if (looks_again && behind) {
        const f32 dx = behind->position().x - position().x;
        const f32 dz = behind->position().z - position().z;
        const f32 dist2 = dx * dx + dz * dz;
        if (too_close_to(*this, *behind, dist2, ctx.sim, rng) && dist2 > 0) {
            back_off(cmd, *behind, ctx);
            return OrderStep::Hold;
        }
    }
    const bool first = !cmd.prepared;
    cmd.prepared = true;
    if (first && behind) {
        if (!task_weapon) {
            target_weapon(*this, *behind, ctx.sim, rng);
        }
        if (!can_fly() && target_weapon(*this, *behind, ctx.sim, rng)) {
            target_weapon(*this, *behind, ctx.sim, rng);
        }
        if (!task_weapon) {
            target_weapon(*this, *behind, ctx.sim, rng);
        }
    }
    // CAiNavigatorLand::SetGoal passes over a goal at cell (0, 0)
    const auto pos_goal = [&](const Vector3& at) {
        const OccupancyRect cell = footprint_rect(footprint(), at.x, at.z);
        if (can_fly() || cell.x0 != 0 || cell.z0 != 0) {
            set_task_goal(at, ctx);
        }
    };
    const auto look = [&] {
        const Vector3 aim = behind ? behind->target_point(cmd.target_point)
                                   : (blip ? blip->position : cmd.target_pos);
        if (blip) {
            cmd.goal_aim = aim;
        }
        const bool grounded = !cmd.approached && !can_fly();
        cmd.approached = true;
        if (cmd.has_slot && ctx.sim) {
            if (mobile_target) {
                ctx.sim->centre_formation(cmd, cmd.goal_aim.x, cmd.goal_aim.z);
            } else {
                cmd.goal_aim = adjusted_formation_cell(*ctx.sim, *this, cmd, aim);
            }
            if (!grounded) {
                pos_goal(blip ? aim : cmd.goal_aim);
            } else if (goal_weapon && behind) {
                const std::array<f32, 2> at =
                    ctx.sim->formation_spot(*this, cmd, aim.x, aim.z, false)
                        .value_or(std::array<f32, 2>{aim.x, aim.z});
                set_weapon_goal(*goal_weapon, at[0], at[1], aim.y, ctx);
            } else {
                pos_goal(adjusted_formation_cell(*ctx.sim, *this, cmd, aim));
            }
            return;
        }
        if (grounded && goal_weapon && behind) {
            set_weapon_goal(*goal_weapon, aim.x, aim.z, aim.y, ctx);
        } else if (blip && mobile_target) {
            set_path_goal(behind ? behind->position() : blip->position, ctx, true);
        } else {
            pos_goal(blip ? aim : cmd.goal_aim);
        }
    };
    bool looked = first || looks_again;
    if (looked) {
        look();
    }
    if (looks_again && behind && !task_weapon) {
        target_weapon(*this, *behind, ctx.sim, rng);
    }
    const auto drive = [&] {
        if (looked) {
            nav_update();
        } else {
            approach_update(ctx);
        }
        return OrderStep::Hold;
    };
    if (cmd.form_attack && cmd.has_slot && ctx.sim) {
        const EntityId leader = ctx.sim->formation_leader(*this, cmd);
        if (leader != entity_id()) {
            if (has_desired_target(ctx.registry, leader)) {
                cmd.has_slot = false;
                cmd.formation_dropped = true;
                look();
                looked = true;
            }
            return drive();
        }
    }
    if (within_attack_range(*this, cmd.goal_aim)) {
        return task_ends();
    }
    if (!navigator_.busy()) {
        look();
        looked = true;
    }
    return drive();
}

std::optional<Vector3> Unit::attack_aim(const UnitCommand& cmd, const SimContext& ctx) const {
    const Entity* target = cmd.target_id ? ctx.registry.find(cmd.target_id) : nullptr;
    if (target && target->destroyed()) {
        target = nullptr;
    }
    const Unit* unit = target && target->is_unit() ? static_cast<const Unit*>(target) : nullptr;
    const ReconBlip* blip = cmd.blip && ctx.sim ? ctx.sim->find_blip(cmd.blip) : nullptr;
    if (!blip && (!target || (unit && unit->is_dying()))) {
        return std::nullopt;
    }
    if (!target) {
        return blip->position;
    }
    return unit ? unit->target_point(cmd.target_point) : target->position();
}

void Unit::back_off(UnitCommand& cmd, const Entity& target, SimContext& ctx) {
    const f32 dx = target.position().x - position().x;
    const f32 dz = target.position().z - position().z;
    const f32 dist = std::sqrt(dx * dx + dz * dz);
    const Vector3 at = target.position();
    set_task_goal(
        {at.x - dx / dist * guard_scan_radius_, at.y, at.z - dz / dist * guard_scan_radius_}, ctx);
    nav_update();
    cmd.backoff_wait = 9;
}

void Unit::set_weapon_goal(const Weapon& weapon, f32 x, f32 z, f32 y, SimContext& ctx) {
    const i32 side = static_cast<i32>(weapon.max_range);
    const auto x0 = static_cast<i32>(std::lrint(x - static_cast<f32>(side) * 0.5f));
    const auto z0 = static_cast<i32>(std::lrint(z - static_cast<f32>(side) * 0.5f));
    const OccupancyRect square{x0, z0, x0 + side, z0 + side};
    set_task_goal({std::clamp(position().x, static_cast<f32>(x0), static_cast<f32>(x0 + side)), y,
                   std::clamp(position().z, static_cast<f32>(z0), static_cast<f32>(z0 + side))},
                  ctx, &square);
}

// CUnitAttackTargetTask's Complete, the tick after its weapon's acquire task reports the target
// (AAS_CanTarget): AbortNavigation unless Air.CanFly.
bool Unit::attack_completes(UnitCommand& cmd, bool taken, SimContext& ctx) {
    const bool drives = is_mobile() && !can_fly();
    if (taken || (drives && navigator_.busy() && cmd.facing_clock == 0)) {
        cmd.facing_clock = 1;
        if (drives) {
            approach_update(ctx);
        }
        return false;
    }
    if (cmd.facing_clock == 0) {
        return false;
    }
    --cmd.facing_clock;
    if (cmd.facing_clock > 0) {
        return false;
    }
    if (drives) {
        abort_move();
    }
    return true;
}

// With an AttackAngle, Complete then asks for that facing off the target (SetFacing), returning 10.
void Unit::face_attacked(UnitCommand& cmd, const Vector3& at) {
    constexpr f32 kDegToRad = 3.14159265358979f / 180.0f;
    const f32 bearing = osc::dmath::atan2(at.x - position().x, at.z - position().z);
    const f32 heading =
        attack_angle_heading(bearing, quat_yaw(orientation()), attack_angle_ * kDegToRad);
    attack_facing_ = {osc::dmath::sin(heading), 0.0f, osc::dmath::cos(heading)};
    cmd.facing_clock = 9;
}

OrderStep Unit::order_attack_ground(UnitCommand& cmd, SimContext& ctx) {
    // Moho's CUnitAttackTargetTask on a ground target (faf-re). The first
    // weapon that can hit the ground there (CAiAttackerImpl::GetTargetWeapon;
    // here the first enabled one) brings its unit within its range, and the
    // attacker's desired target is the point from then on (cmd.engaged:
    // Weapon::update_targeting hands it to every weapon that can hit it).
    // While a weapon can hit the point, the order never ends by itself. Only
    // when another order follows, and that weapon has fired AttackGroundTries
    // shots at the point, does it go to the back of the queue: Moho's command
    // dispatch sends a ground attack round as it does a patrol.
    const Vector3 at = cmd.target_pos;
    const Weapon* weapon = nullptr;
    for (const auto& w : weapons_) {
        if (w->enabled && w->max_range > 0 && w->attacks_on_order() &&
            w->can_attack_ground(at, ctx.terrain)) {
            weapon = w.get();
            break;
        }
    }
    // A plain attack with no weapon that can hit the point, switched off or
    // not, ends at once, unless its unit is DIRECTFIRE or a sub under water
    // (TaskTick's first test), going round like the rest when another order
    // follows; a FormAttack's unit goes to the point and stays.
    const bool spent = weapon && cmd.engaged && weapon->ground_from_order &&
                       weapon->has_ground_target && weapon->ground_target.x == at.x &&
                       weapon->ground_target.z == at.z &&
                       static_cast<i64>(weapon->shots_at_target) >= weapon->attack_ground_tries;
    const bool unarmed = !keeps_attack_without_weapon(*this, cmd) &&
                         std::none_of(weapons_.begin(), weapons_.end(), [&](const auto& w) {
                             return w->attacks_on_order() && w->can_attack_ground(at, ctx.terrain);
                         });
    if (unarmed && command_queue_.size() < 2) {
        abort_move();
        command_queue_.pop_front();
        return OrderStep::Next;
    }
    if (command_queue_.size() >= 2 && (spent || unarmed)) {
        abort_move();
        auto finished = std::move(cmd); // cmd is the element pop_front destroys
        finished.begun = false;
        finished.engaged = false;
        finished.approached = false;
        finished.formation_dropped = false;
        command_queue_.pop_front();
        command_queue_.push_back(std::move(finished));
        return OrderStep::Hold; // the next order starts next tick
    }

    const f32 dx = at.x - position().x;
    const f32 dz = at.z - position().z;
    const f32 dist2 = dx * dx + dz * dz;
    // CUnitAttackTargetTask::Update's formation branch, in the task's Waiting state
    const bool looked = cmd.has_slot && !cmd.approached && ctx.sim;
    if (looked) {
        cmd.approached = true;
        const std::array<f32, 2> spot = ctx.sim->formation_spot(*this, cmd, at.x, at.z, false)
                                            .value_or(std::array<f32, 2>{at.x, at.z});
        const i32 side = weapon ? static_cast<i32>(weapon->max_range) : 0;
        const auto x0 = static_cast<i32>(std::lrint(spot[0] - static_cast<f32>(side) * 0.5f));
        const auto z0 = static_cast<i32>(std::lrint(spot[1] - static_cast<f32>(side) * 0.5f));
        const OccupancyRect square{x0, z0, x0 + side, z0 + side};
        const OccupancyRect cell = footprint_rect(footprint(), spot[0], spot[1]);
        if (can_fly()) {
            set_task_goal(at, ctx);
        } else if (weapon) {
            set_task_goal(
                {std::clamp(position().x, static_cast<f32>(x0), static_cast<f32>(x0 + side)), at.y,
                 std::clamp(position().z, static_cast<f32>(z0), static_cast<f32>(z0 + side))},
                ctx, &square);
        } else {
            set_task_goal({static_cast<f32>(cell.x0 + cell.x1) * 0.5f, at.y,
                           static_cast<f32>(cell.z0 + cell.z1) * 0.5f},
                          ctx);
        }
    }
    if (cmd.form_attack && cmd.has_slot && ctx.sim) {
        const EntityId leader = ctx.sim->formation_leader(*this, cmd);
        if (leader != entity_id()) {
            if (!has_desired_target(ctx.registry, leader)) {
                nav_update();
                return OrderStep::Hold;
            }
            cmd.has_slot = false;
            cmd.formation_dropped = true;
            set_task_goal(at, ctx);
            nav_update();
            return OrderStep::Hold;
        }
    }
    // A winged aircraft flies at the point and, within its weapon's reach or
    // its EngageDistance, makes its runs over it. With no weapon that can
    // hit it, the order ends there (the attacker can't attack it).
    if (air_combat_rules().winged && layer_enum() == UnitLayer::Air && ctx.sim) {
        const f32 engage_distance = air_combat_rules().engage_distance;
        const bool reached = (weapon && weapon->in_firing_range(*this, at)) ||
                             dist2 < engage_distance * engage_distance;
        if (!cmd.engaged && reached) {
            if (!weapon) {
                command_queue_.pop_front();
                return OrderStep::Next;
            }
            if (!engage(cmd, ctx.L)) {
                return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
            }
        }
        if (cmd.engaged) {
            navigator_.abort_move();
            set_course({.kind = AirCourse::Kind::Run, .at = at});
            return OrderStep::Hold;
        }
    }
    // A hovering aircraft, handed the point alike, circles it at its
    // weapon's reach (with none, StartTurnDistance's circle).
    if (circles(*this) && ctx.sim) {
        const f32 engage_distance = air_combat_rules().engage_distance;
        if (!cmd.engaged &&
            ((weapon && weapon->in_firing_range(*this, at)) ||
             dist2 < engage_distance * engage_distance) &&
            !engage(cmd, ctx.L)) {
            return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
        }
        if (cmd.engaged) {
            navigator_.abort_move();
            CircleAround around;
            around.center = at;
            around.move_goal = ctx.sim->keep_motion_target(at, army());
            around.top_speed = navigator_.speed_through_goal();
            around.weapon_radius = weapon ? weapon->max_range : 0.0f;
            set_course({.kind = AirCourse::Kind::Circle, .around = around});
            return OrderStep::Hold;
        }
    }
    // A structure's attacker takes the point at once, and gives the attack up as an attack on a
    // unit, once its weapon has no solution for the point.
    if (!is_mobile()) {
        if (cmd.engaged && weapon &&
            weapon->solution_status(*this, at, dist2) != Weapon::Solution::Available) {
            command_queue_.pop_front();
            return OrderStep::Next;
        }
        if (!cmd.engaged && !engage(cmd, ctx.L)) {
            return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
        }
        return OrderStep::Hold;
    }
    if (weapon && weapon->in_firing_range(*this, at)) {
        const bool taken = !cmd.engaged;
        if (taken && !engage(cmd, ctx.L)) {
            return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
        }
        cmd.has_slot = false;
        cmd.formation_dropped = true;
        if (!can_fly()) {
            if (attack_completes(cmd, taken, ctx) && attack_angle_ > 0.0f) {
                face_attacked(cmd, at);
            }
            return OrderStep::Hold;
        }
    }
    cmd.facing_clock = 0;
    // Out of range, or in range if it can fly, it goes toward the point;
    // inside its weapon's minimum range it backs off GuardScanRadius from
    // the point (the task's Starting state). With no weapon that can hit
    // the point it goes there and stays.
    Vector3 goal = at;
    const bool backs_off = weapon && dist2 < weapon->min_range * weapon->min_range && dist2 > 0;
    if (backs_off) {
        const f32 dist = std::sqrt(dist2);
        goal = {at.x - dx / dist * guard_scan_radius_, at.y, at.z - dz / dist * guard_scan_radius_};
    }
    if (cmd.has_slot && !backs_off && ctx.sim) {
        const f32 gx = at.x - position().x;
        const f32 gz = at.z - position().z;
        if (!looked && !navigator_.busy() && (weapon || gx * gx + gz * gz > 1.0f)) {
            set_task_goal(at, ctx);
        }
        nav_update();
        return OrderStep::Hold;
    }
    // A unit on the ground with a weapon for the point is given the square of
    // side its weapon's MaxRadius about the point (Moho's SetWeaponGoal, set
    // as the task starts): it makes for the square's nearest part and stops
    // once in range, so a group keeps its breadth. In retail FA six Strikers
    // attacking one point stopped 11 apart, having driven straight on. An
    // aircraft is given the point.
    if (weapon && !backs_off && !can_fly()) {
        const i32 side = static_cast<i32>(weapon->max_range);
        const f32 x0 = static_cast<f32>(std::lrint(goal.x - static_cast<f32>(side) * 0.5f));
        const f32 z0 = static_cast<f32>(std::lrint(goal.z - static_cast<f32>(side) * 0.5f));
        const f32 x1 = x0 + static_cast<f32>(side);
        const f32 z1 = z0 + static_cast<f32>(side);
        const Vector3 heading = navigator_.goal();
        if (!navigator_.under_way() || heading.x < x0 || heading.x > x1 || heading.z < z0 ||
            heading.z > z1) {
            set_path_goal(
                {std::clamp(position().x, x0, x1), at.y, std::clamp(position().z, z0, z1)}, ctx);
        }
        nav_update();
        return OrderStep::Hold;
    }
    const f32 gx = goal.x - position().x;
    const f32 gz = goal.z - position().z;
    if (!weapon && gx * gx + gz * gz <= 1.0f) {
        navigator_.abort_move();
        return OrderStep::Hold;
    }
    if (!navigator_.is_moving() || navigator_.goal().x != goal.x || navigator_.goal().z != goal.z) {
        set_path_goal(goal, ctx);
    }
    nav_update();
    return OrderStep::Hold;
}

OrderStep Unit::order_build_mobile(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    const u32 order_id = cmd.command_id;
    if (!build_target_id_) {
        if (cmd.clearing_prop_id) {
            UnitCommand reclaim;
            reclaim.type = CommandType::Reclaim;
            reclaim.target_id = cmd.clearing_prop_id;
            reclaim.approached = cmd.clearing_approached;
            const OrderStep step = reclaim_work(reclaim, ctx);
            if (step == OrderStep::Gone) {
                return OrderStep::Gone;
            }
            if (!still_heads(cmd, order_id)) {
                return OrderStep::Next;
            }
            const bool done = step == OrderStep::Next;
            cmd.clearing_prop_id = done ? EntityId() : reclaim.target_id;
            cmd.clearing_approached = !done && reclaim.approached;
            if (!done) {
                return OrderStep::Hold;
            }
        }
        if (!cmd.site_cleared) {
            // The site, as the task takes it: snapped to the footprint's
            // cells (Moho's CUnitMobileBuildTask, as made). An order from
            // the UI comes snapped already; a script's may not.
            const auto [fx, fz] = blueprint_footprint_cells(L, cmd.blueprint_id);
            snap_structure_center(cmd.target_pos.x, cmd.target_pos.z, fx, fz);
            // Moho's Waiting and Processing ask it again; a deposit, once made, stays.
            if (!meets_build_restriction(L, ctx.sim, cmd.blueprint_id, cmd.target_pos)) {
                command_queue_.pop_front();
                call_lua_method(L, "OnFailedToBuild");
                return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
            }
            const BuildSiteProp site =
                find_build_site_prop(L, registry, *this, cmd.blueprint_id, cmd.target_pos);
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            if (!still_heads(cmd, order_id)) {
                return OrderStep::Next;
            }
            if (site.reclaim_id) {
                cmd.clearing_prop_id = site.reclaim_id;
                cmd.clearing_approached = false;
                abort_move();
                return OrderStep::Hold;
            }
            cmd.site_cleared = true;
            if (site.rebuild) {
                cmd.rebuild_wreck_id = site.wreck_id;
                cmd.rebuild_bonus = site.bonus;
            }
        }
        // Phase 1: reach the site. The builder stays where it is when it
        // fits there, the gap to the site's skirt is within MaxBuildDistance
        // and its own skirt doesn't touch the site's (Moho's
        // CUnitMobileBuildTask); else it walks just clear of the skirt, one
        // cell out, and builds from there if in range, or gives up. Range is
        // looked at once (Moho's TASKSTATE_Waiting).
        if (!cmd.reached) {
            if (cmd.site_skirt_x <= 0) {
                const auto [sx, sz] = blueprint_skirt(L, cmd.blueprint_id);
                cmd.site_skirt_x = sx;
                cmd.site_skirt_z = sz;
            }
            const f32 skirt = std::max(cmd.site_skirt_x, cmd.site_skirt_z);
            const auto in_range = [&] {
                return work_gap(*this, cmd.target_pos, skirt) <= max_build_distance_;
            };
            if (!cmd.prepared && effective_speed() > 0) {
                const Vector3& at = cmd.target_pos;
                const StructureSite site = blueprint_skirt_rect(L, cmd.blueprint_id, at.x, at.z);
                const StructureSite own = StructureSite::of(
                    position().x, position().z, footprint_size_x(), footprint_size_z(),
                    skirt_size_x(), skirt_size_z(), skirt_offset_x(), skirt_offset_z());
                const bool on_site = own.x0 <= site.x1 && site.x0 <= own.x1 && own.z0 <= site.z1 &&
                                     site.z0 <= own.z1;
                const bool fits =
                    !ctx.sim || !ctx.terrain ||
                    ctx.sim->footprint_fits_at(footprint(), position().x, position().z) != 0;
                if (!fits || !in_range() || on_site) {
                    cmd.approached = true;
                    const Vector3 place = build_place(at, site, ctx);
                    reserve_for_order(cmd.command_id, place, ctx.sim);
                    set_task_goal(place, ctx);
                    air_move_task_made();
                    stage_orders();
                }
            }
            // The task's first tick checks the site and sends the builder; it
            // aims from the next (Moho's TASKSTATE_Preparing returns 1).
            if (!cmd.prepared) {
                cmd.prepared = true;
                return OrderStep::Hold;
            }
            if (cmd.approached && approach_update(ctx)) {
                return OrderStep::Hold;
            }
            if (!in_range()) {
                command_queue_.pop_front();
                call_lua_method(L, "OnFailedToBuild");
                return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
            }
            end_approach(cmd);
            cmd.reached = true;
            cmd.building = true;
        }
        {
            const Vector3 site = build_aim_point(L, ctx.terrain, cmd.blueprint_id, cmd.target_pos);
            aim_builder_arms(&site, L);
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            if (!still_heads(cmd, order_id)) {
                return OrderStep::Next;
            }
        }
        // Moho's TASKSTATE_Starting turns it to the site once.
        if (!cmd.faced) {
            if (turns_to_face(cmd.target_pos)) {
                return OrderStep::Hold;
            }
            cmd.faced = true;
        }

        // Phase 2: Spawn skeleton unit
        if (waits_out_task(cmd)) {
            return OrderStep::Hold;
        }
        // Moho's TASKSTATE_Processing gives up once it has found units on
        // its site more than kSiteTries times.
        if (cmd.site_tries > kSiteTries) {
            command_queue_.pop_front();
            call_lua_method(L, "OnFailedToBuild");
            return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
        }
        // Moho's TASKSTATE_Processing
        if (!find_build_site_frame(registry, cmd.blueprint_id, cmd.target_pos)) {
            if (build_site_taken(L, *ctx.sim, army(), cmd.blueprint_id, cmd.target_pos)) {
                command_queue_.pop_front();
                call_lua_method(L, "OnFailedToBuild");
                return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
            }
            if (units_on_site(cmd, ctx)) {
                return OrderStep::Hold;
            }
            if (awaits_arm() || waits_paused(cmd)) {
                return OrderStep::Hold;
            }
        }
        const u32 building = cmd.command_id; // cmd may go with the scripts' changes
        const EntityId wreck_id = cmd.rebuild_wreck_id;
        const f32 bonus = cmd.rebuild_bonus;
        switch (start_build(cmd, registry, L)) {
        case BuildStart::Started: break;
        case BuildStart::AtCap:
        case BuildStart::Failed: return hold_for_unit_cap(building);
        }
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (command_queue_.empty() || &command_queue_.front() != &cmd ||
            command_queue_.front().command_id != order_id)
            return OrderStep::Next;
        if (Entity* wreck = wreck_id ? registry.find(wreck_id) : nullptr;
            wreck && !wreck->destroyed()) {
            registry.destroy(*wreck);
        }
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (command_queue_.empty() || &command_queue_.front() != &cmd ||
            command_queue_.front().command_id != order_id)
            return OrderStep::Next;
        auto* built = registry.find(build_target_id_);
        if (bonus > 0.0f && built && !built->destroyed() && built->is_unit()) {
            static_cast<Unit*>(built)->materialize(bonus);
        }
    }
    // Phase 3: Progress the build
    if (waits_out_task(cmd)) {
        return OrderStep::Hold;
    }
    if (build_target_good(registry) && waits_paused(cmd)) {
        return OrderStep::Hold;
    }
    if (!progress_build(dt, registry, L, ctx.pathfinding_grid, econ_eff)) {
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        // Completion scripts may clear or replace the command referenced by cmd.
        if (!command_queue_.empty() && &command_queue_.front() == &cmd &&
            command_queue_.front().command_id == order_id)
            command_queue_.pop_front();
        return OrderStep::Next;
    }
    return OrderStep::Hold;
}

OrderStep Unit::retry_build(u32 order_id, EntityRegistry& registry, lua_State* L) {
    const f32 progress = work_progress_;
    fail_build(registry, L);
    if (order_step_ended()) {
        return OrderStep::Gone;
    }
    if (command_queue_.empty() || command_queue_.front().command_id != order_id) {
        return OrderStep::Next;
    }
    command_queue_.front().task_wait = kTaskRetryTicks;
    build_command_id_ = order_id;
    work_progress_ = progress;
    return OrderStep::Hold;
}

OrderStep Unit::order_build_in_place(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    if (cmd.type == CommandType::BuildFactory && lost_work(cmd, ctx)) {
        if (cmd.from_guard) {
            command_queue_.pop_front();
            cancel_factory_build(registry, L);
        } else {
            remove_command(cmd.command_id, ctx);
        }
        return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
    }
    // A factory whose unit is done keeps the order while it rolls the unit
    // off (holds_for_rolloff), and only then goes on to its next.
    if (cmd.rolloff_wait > 0) {
        if (holds_for_rolloff(cmd.rolloff_wait)) return OrderStep::Hold;
        return end_factory_build_order(cmd);
    }
    if (!build_target_id_) {
        // Factory: spawn immediately at own position
        if (waits_out_task(cmd)) {
            return OrderStep::Hold;
        }
        if (cmd.type == CommandType::BuildFactory ? L && !unit_can_build(L, *this, cmd, ctx)
                                                  : build_blocked_by_lobby_rules(*this, cmd, ctx)) {
            command_queue_.pop_front();
            return OrderStep::Next;
        }
        if (waits_paused(cmd)) {
            return OrderStep::Hold;
        }
        if (cmd.type == CommandType::BuildFactory && units_on_pad(cmd, ctx)) {
            return OrderStep::Hold;
        }
        const u32 building = cmd.command_id; // cmd may go with the scripts' changes
        switch (start_build(cmd, registry, L)) {
        case BuildStart::Started: break;
        case BuildStart::AtCap: return hold_for_unit_cap(building);
        case BuildStart::Failed:
            if (!command_queue_.empty() && command_queue_.front().command_id == building)
                command_queue_.pop_front();
            return OrderStep::Next;
        }
        // OnAssignedFocusEntity and OnStartBuild may have taken the order
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (command_queue_.empty() || &command_queue_.front() != &cmd ||
            command_queue_.front().command_id != building)
            return OrderStep::Next;
    }
    bool built = false;
    const u32 order_id = cmd.command_id;
    if (!build_target_good(registry)) {
        return retry_build(order_id, registry, L);
    }
    const EntityId target = build_target_id_;
    const bool factory_build = cmd.type == CommandType::BuildFactory; // not an upgrade
    if (!progress_build(dt, registry, L, ctx.pathfinding_grid, econ_eff, &built)) {
        if (built && factory_build) hand_over_rally_orders(target, entity_id(), ctx);
        // Finishing ran scripts, which may have cleared the queue (and cmd
        // with it) or replaced it.
        if (command_queue_.empty() || &command_queue_.front() != &cmd ||
            command_queue_.front().command_id != order_id)
            return OrderStep::Next;
        if (built && factory_build) {
            cmd.rolloff_wait = 1; // the roll-off, above
            return OrderStep::Hold;
        }
        // A failed build (or a finished upgrade) goes at once.
        const u32 own = built && cmd.from_guard ? cmd.work_order : 0;
        command_queue_.pop_front();
        if (own) {
            const auto it = std::find_if(
                command_queue_.begin(), command_queue_.end(),
                [&](const UnitCommand& c) { return c.command_id == own && !c.from_guard; });
            if (it != command_queue_.end()) {
                command_queue_.erase(it);
            }
        }
        return OrderStep::Next;
    }
    return OrderStep::Hold;
}

bool Unit::lost_work(const UnitCommand& cmd, const SimContext& ctx) {
    if (cmd.work_order == 0 || !ctx.sim) {
        return false;
    }
    const bool executes = cmd.rolloff_wait > 0 ? cmd.rolloff_wait == 1 : cmd.task_wait <= 1;
    return executes && !ctx.sim->command_alive(cmd.work_order);
}

bool Unit::waits_out_task(UnitCommand& cmd) {
    if (cmd.task_wait <= 0) {
        return false;
    }
    --cmd.task_wait;
    return cmd.task_wait > 0;
}

bool Unit::waits_paused(UnitCommand& cmd) const {
    if (!paused_) {
        return false;
    }
    cmd.task_wait = kTaskRetryTicks;
    return true;
}

OrderStep Unit::hold_for_unit_cap(u32 command_id) {
    if (!command_queue_.empty() && command_queue_.front().command_id == command_id)
        command_queue_.front().task_wait = kTaskRetryTicks;
    return OrderStep::Hold;
}

bool Unit::holds_for_rolloff(i32& wait) const {
    // Moho's CFactoryBuildTask, its unit built: Starting at once, Processing
    // the next tick, then again every kTaskRetryTicks while the factory is
    // busy -- its FinishBuildThread and RolloffBody keep it so until the new
    // unit's roll-off move is done.
    if (wait <= 0) return false;
    if (--wait > 0) return true;
    if (busy_) {
        wait = kTaskRetryTicks;
        return true;
    }
    return false;
}

OrderStep Unit::end_factory_build_order(UnitCommand& cmd) {
    // A guard's build ends, and the guard looks for the next at once, its order counted down,
    // sent round or gone (CUnitGuardTask::Execute).
    if (cmd.from_guard) {
        const u32 order = cmd.work_order;
        command_queue_.pop_front();
        const auto it =
            std::find_if(command_queue_.begin(), command_queue_.end(), [&](const UnitCommand& c) {
                return c.command_id == order && !c.from_guard;
            });
        if (it == command_queue_.end()) {
            return OrderStep::Next;
        }
        if (it->count > 1) {
            --it->count;
        } else if (repeat_queue_) {
            UnitCommand round = std::move(*it);
            command_queue_.erase(it);
            round.count = std::max(round.max_count, 1);
            command_queue_.push_back(std::move(round));
        } else {
            command_queue_.erase(it);
        }
        return OrderStep::Next;
    }
    // Moho's command dispatch, a unit built: an order with more to make
    // counts down and builds the next at once; one done goes, or, on a
    // repeating factory, to the back with its count back at its most, the
    // next order starting next tick.
    if (cmd.count > 1) {
        --cmd.count;
        cmd.rolloff_wait = 0;
        cmd.task_wait = 0;
        cmd.begun = false;
        cmd.work_order = 0;
        return OrderStep::Next;
    }
    if (repeat_queue_) {
        auto finished = std::move(cmd); // cmd is the element pop_front destroys
        finished.rolloff_wait = 0;
        finished.work_order = 0;
        finished.count = std::max(finished.max_count, 1);
        command_queue_.pop_front();
        command_queue_.push_back(std::move(finished));
        return OrderStep::Hold;
    }
    command_queue_.pop_front();
    return OrderStep::Next;
}

OrderStep Unit::order_patrol(UnitCommand& cmd, SimContext& ctx) {
    const auto drive = [&] {
        if (navigator_.status() == Navigator::Status::WaitingForPath) {
            set_path_goal(move_goal(cmd, ctx), ctx);
        }
        nav_update(cmd.speed_cap);
        return OrderStep::Hold;
    };
    // Moho's CUnitPatrolTask::Execute, every 6 ticks (it returns 7).
    if (cmd.patrol_scan > 0) {
        --cmd.patrol_scan;
        return drive();
    }
    cmd.patrol_scan = 5;
    ++cmd.patrol_runs;
    // Moho's patrol task returns 7 with its new task above it, which so
    // starts 6 ticks on; done, it hands straight back to the patrol's Execute.
    const auto break_off = [&](UnitCommand order) {
        order.command_id = cmd.command_id;
        order.from_patrol = true;
        order.patrol_scan = 5;
        cmd.patrol_scan = 0;
        cmd.patrol_moving = false;
        // Of the tasks a patrol hands its unit to, the reclaim task alone aborts the move.
        if (order.type == CommandType::Reclaim) {
            abort_move();
        }
        command_queue_.push_front(std::move(order)); // cmd stays valid: a deque keeps references
        return OrderStep::Hold;
    };
    if (Unit* pad = find_platform(ctx)) {
        // As Moho's patrol task does (TransportResetReservation): a
        // carrier's landing points go round again from the first, so two
        // patrols breaking off to one carrier moments apart can share a
        // point.
        pad->reset_storage_reservation();
        UnitCommand refuel;
        refuel.type = CommandType::Dock;
        refuel.target_id = pad->entity_id();
        refuel.target_pos = pad->position();
        return break_off(std::move(refuel));
    }
    if (Entity* enemy = find_patrol_target(cmd, ctx)) {
        UnitCommand attack;
        attack.type = CommandType::Attack;
        attack.target_id = enemy->entity_id();
        attack.target_pos = enemy->position();
        ctx.sim->pick_target_point(attack);
        // Moho's patrol task keeps where it broke off (GuardedPos): the
        // fight's leash runs from there.
        attack.leash_anchor_pos = position();
        return break_off(std::move(attack));
    }
    if (Entity* work = find_patrol_work(cmd, ctx)) {
        UnitCommand order;
        order.target_id = work->entity_id();
        order.target_pos = work->position();
        const bool repairs = work->is_unit() && ctx.sim->is_ally(army(), work->army());
        if (repairs) {
            order.type = CommandType::Repair;
        } else {
            order.type = CommandType::Reclaim;
            cmd.patrol_claimed.push_back(work->entity_id());
            ctx.sim->pick_target_point(order);
        }
        const OrderStep step = break_off(std::move(order));
        if (repairs) {
            inherit_work(static_cast<Unit&>(*work), ctx.L);
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
        }
        return step;
    }
    if (cmd.patrol_moving && cmd.patrol_runs > 3 && patrol_leg_reached(cmd, ctx.registry)) {
        // ~CUnitPatrolTask aborts the move of a unit that moved this tick (AbortMove).
        const Vector3& now = position();
        const Vector3& before = last_position();
        if (now.x != before.x || now.y != before.y || now.z != before.z) {
            abort_move();
        }
        // Moho's dispatch removes an attack-move whose patrol task is done.
        if (cmd.type == CommandType::AggressiveMove) {
            command_queue_.pop_front();
            return OrderStep::Next;
        }
        // A patrol's leg goes to the back while another order follows it, else
        // the patrol ends; either way the next order starts next tick.
        auto finished = std::move(cmd); // cmd is the element pop_front destroys
        finished.patrol_claimed.clear();
        finished.begun = false; // Moho makes each leg a new patrol task
        finished.patrol_scan = 0;
        finished.patrol_runs = 0;
        finished.patrol_moving = false;
        command_queue_.pop_front();
        if (!command_queue_.empty()) {
            command_queue_.push_back(std::move(finished));
        }
        return OrderStep::Hold;
    }
    if (navigator_.busy() && cmd.patrol_moving) {
        return drive();
    }
    update_speed_through();
    set_task_goal(move_goal(cmd, ctx), ctx);
    cmd.patrol_moving = true;
    nav_update(cmd.speed_cap);
    return OrderStep::Hold;
}

bool Unit::patrol_leg_reached(const UnitCommand& cmd, const EntityRegistry& registry) const {
    // Moho's PatrolGoalCoversUnitOrigin (faf-re CUnitPatrolTask.cpp).
    const blueprints::Footprint& fp = footprint();
    const auto cell = [](f32 at, u8 size) {
        return static_cast<i32>(std::lrint(at - static_cast<f32>(size) * 0.5f));
    };
    // Moho's mFormationTopSpeed: a flier's air speed over its load.
    const f32 top =
        can_fly() ? max_airspeed() * speed_mult() / transport_load_factor(registry) : nav_speed();
    const i32 grow = static_cast<i32>(std::ceil(top));
    const Vector3& goal = order_position(cmd);
    const i32 goal_x = cell(goal.x, fp.size_x);
    const i32 goal_z = cell(goal.z, fp.size_z);
    const i32 x = cell(position().x, fp.size_x);
    const i32 z = cell(position().z, fp.size_z);
    return goal_x - grow <= x && x <= goal_x + 1 + grow && goal_z - grow <= z &&
           z <= goal_z + 1 + grow;
}

OrderStep Unit::order_reclaim(UnitCommand& cmd, f64 /*dt*/, SimContext& ctx) {
    const u32 order_id = cmd.command_id;
    const OrderStep step = reclaim_work(cmd, ctx);
    if (step == OrderStep::Next) {
        finish_order(cmd, order_id);
    }
    return step;
}

bool Unit::price_reclaim(Entity& target, lua_State* L) {
    const auto costs = reclaim_costs(L, *this, target, static_cast<f64>(build_rate_));
    if (!costs) {
        spdlog::warn("Failed to get valid reclaim costs from the target");
        run_on_reclaimed(target, L);
        return false;
    }
    reclaim_time_ = reclaim_ticks(costs->time);
    const f32 energy = static_cast<f32>(costs->energy);
    const f32 mass = static_cast<f32>(costs->mass);
    if (!(energy >= 0.0f && mass >= 0.0f)) {
        spdlog::warn("Invalid reclaim costs from the target");
        run_on_reclaimed(target, L);
        return false;
    }
    const f32 rate = 1.0f / reclaim_time_;
    auto& ec = economy();
    ec.reclaim_mass = mass * rate;
    ec.reclaim_energy = energy * rate;
    return true;
}

bool Unit::time_reclaim(const Entity& target, lua_State* L) {
    const auto costs = reclaim_costs(L, *this, target, static_cast<f64>(build_rate_));
    if (!costs) {
        spdlog::warn("Failed to get valid reclaim costs from the target");
        return false;
    }
    reclaim_time_ = reclaim_ticks(costs->time);
    return true;
}

OrderStep Unit::reclaim_work(UnitCommand& cmd, SimContext& ctx) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    // `cmd` is the head order, or a build's own clearing of its site. The
    // scripts this runs may take the head order away: then it is not touched.
    const bool queued = !command_queue_.empty() && &command_queue_.front() == &cmd;
    const u32 order_id = cmd.command_id;
    const EntityId target_id = cmd.target_id;
    const auto lost = [&] { return queued && !still_heads(cmd, order_id); };
    const auto give_up = [&] {
        if (is_reclaiming()) stop_reclaiming(L, &registry);
        if (!lost()) end_approach(cmd);
        return OrderStep::Next;
    };
    // Moho's CUnitReclaimTask waits out the move task it sent before it
    // looks at its target again.
    if (cmd.approached && reclaim_target_id_ != cmd.target_id && approach_update(ctx)) {
        return OrderStep::Hold;
    }
    if (!cmd.target_id) {
        if (!cmd.from_patrol) {
            return give_up();
        }
        // CUnitReclaimTask with no target (a moved patrol's): done once the point is in sight, else
        // after a walk up to its fallback 2x2 footprint there
        if (cmd.approached) {
            return approach_update(ctx) ? OrderStep::Hold : give_up();
        }
        if (!ctx.sim || (ctx.sim->recon_at(cmd.target_pos, static_cast<u32>(army())) &
                         SimState::kReconLOS) != 0) {
            return give_up();
        }
        cmd.approached = true;
        const f32 dx = cmd.target_pos.x - position().x;
        const f32 dz = cmd.target_pos.z - position().z;
        if (effective_speed() > 0 && (work_gap(*this, cmd.target_pos, 2.0f) > max_build_distance_ ||
                                      dx * dx + dz * dz < 1.0f)) {
            set_task_goal(reclaim_place(cmd.target_pos, 2.0f, 2.0f, ctx), ctx);
            air_move_task_made();
            stage_orders();
        }
        return OrderStep::Hold;
    }
    auto* target = registry.find(cmd.target_id);
    // (Moho's Preparing state refuses the reclaimer itself, which its ward may be reclaiming.)
    if (!target || target->destroyed() || !target->reclaimable() ||
        (cmd.from_guard && target == this) ||
        (reclaim_target_id_ != cmd.target_id && !reclaim_target_valid(*target))) {
        return give_up();
    }

    // Reach: the gap to its footprint within MaxBuildDistance (Moho's
    // CUnitReclaimTask). Out of reach, or standing on it, the unit
    // walks up to it, and reclaims from there or gives up.
    {
        const f32 extent = footprint_extent(*target);
        const f32 gap = work_gap(*this, target->position(), extent);
        const f32 rdx = target->position().x - position().x;
        const f32 rdz = target->position().z - position().z;
        const bool on_top = rdx * rdx + rdz * rdz < 1.0f;
        if (reclaim_target_id_ != cmd.target_id) {
            if (!cmd.approached && (gap > max_build_distance_ || on_top)) {
                if (effective_speed() <= 0) {
                    return OrderStep::Next;
                }
                cmd.approached = true;
                set_task_goal(reclaim_place(*target, ctx), ctx);
                air_move_task_made();
                stage_orders();
            }
            if (cmd.approached && approach_update(ctx)) {
                return OrderStep::Hold;
            }
            if (gap > max_build_distance_) {
                if (is_reclaiming()) stop_reclaiming(ctx.L, &ctx.registry);
                return OrderStep::Next;
            }
        } else if (gap > max_build_distance_) {
            stop_reclaiming(ctx.L, &ctx.registry);
            return OrderStep::Next;
        }
    }

    // Start reclaim if not already reclaiming this target
    if (reclaim_target_id_ != cmd.target_id) {
        end_approach(cmd);
        if (is_reclaiming()) stop_reclaiming(ctx.L, &ctx.registry);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }

        if (build_rate_ <= 0 || lost()) {
            return OrderStep::Next;
        }
        begin_reclaim(target_id, ctx.L, ctx.registry);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (lost()) {
            return OrderStep::Next;
        }

        if (economy_) {
            economy_->reclaim_mass = 0;
            economy_->reclaim_energy = 0;
        }

        spdlog::debug("Reclaim start: entity #{} reclaiming #{}", entity_id(), target_id);
    }

    // FAF's patched exe holds a paused unit's reclaim of a prop: nothing
    // banked, the order kept (FA-Binary-Patches
    // section/StopReclaimWhenPaused.cpp, in CUnitReclaimTask::TaskTick).
    const bool held = reclaim_held_by_pause(*this, registry.find(cmd.target_id), ctx);
    if (reclaim_wait_ > 0) {
        auto* reclaimed = registry.find(cmd.target_id);
        if (reclaim_wait_ == 2) {
            if (reclaimed && !reclaim_arm_ready(*reclaimed)) {
                return OrderStep::Hold;
            }
            if (reclaimed && !price_reclaim(*reclaimed, L)) {
                if (order_step_ended()) {
                    return OrderStep::Gone;
                }
                stop_reclaiming(L, &registry);
                return OrderStep::Next;
            }
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            if (lost()) {
                return OrderStep::Next;
            }
            set_unit_state(UnitState::Reclaiming, true);
            // (after its script's GetReclaimCosts, as the task's Processing state)
            reclaimed = registry.find(cmd.target_id);
            if (reclaimed && !reclaimed->destroyed()) {
                reclaim_from_health(*reclaimed);
            }
        }
        if (--reclaim_wait_ > 0) {
            return OrderStep::Hold;
        }
    }

    // Moho's CUnitReclaimTask: a finished unit loses health for nothing, then
    // the task goes on to the wreck its CreateWreckageProp(0) returns.
    auto* reclaimed = registry.find(cmd.target_id);
    if (reclaimed && reclaim_wears_down(*reclaimed)) {
        if (!reclaim_arm_ready(*reclaimed)) {
            return OrderStep::Hold;
        }
        if (!time_reclaim(*reclaimed, L)) {
            stop_reclaiming(L, &registry);
            return OrderStep::Next;
        }
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (lost()) {
            return OrderStep::Next;
        }
        set_unit_state(UnitState::Reclaiming, true);
        // Each tick it wears the unit down, the task makes it its focus
        // (Unit::SetFocusEntity in CUnitReclaimTask's Starting state):
        // OnAssignedFocusEntity, before the unit loses its health.
        focus_entity_id_ = target_id;
        notify_focus_assigned(L);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        // The script may have changed the queue, or ended the target.
        if (lost()) {
            return OrderStep::Hold;
        }
        if (cmd.target_id != target_id) {
            return OrderStep::Hold;
        }
        reclaimed = registry.find(target_id);
        if (!reclaimed || reclaimed->destroyed() || !reclaim_wears_down(*reclaimed)) {
            return OrderStep::Hold;
        }
        // Guarding, it leaves the kill to its ward (CUnitReclaimTask's Starting state).
        if (wear_down(static_cast<Unit&>(*reclaimed)) || cmd.from_guard) {
            return OrderStep::Hold;
        }
        const EntityId wreck_id = reclaim_into_wreck(target_id, registry, L);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (lost()) {
            return OrderStep::Next;
        }
        auto* wreck = wreck_id ? registry.find(wreck_id) : nullptr;
        if (!wreck) {
            stop_reclaiming(L, &registry);
            return OrderStep::Next;
        }
        cmd.target_id = wreck_id;
        reclaim_target_id_ = wreck_id;
        reclaim_wait_ = 2;
        // The wreck is its focus now (SetFocusEntity on what
        // CreateWreckageProp returned).
        focus_entity_id_ = wreck_id;
        notify_focus_assigned(L);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        return OrderStep::Hold;
    }

    // Progress reclaim
    if (!progress_reclaim(held, ctx.sim ? ctx.sim->get_army(army()) : nullptr, registry, L)) {
        return OrderStep::Next;
    }
    return OrderStep::Hold;
}

OrderStep Unit::order_repair(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    const u32 order_id = cmd.command_id;
    const EntityId target_id = cmd.target_id;
    // The scripts it runs may end the unit, or take its order away.
    const auto done = [&] {
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        clear_inherited_work(L);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        set_unit_state(UnitState::Repairing, false);
        finish_order(cmd, order_id);
        return OrderStep::Next;
    };
    // Whatever work this order started on its target ends with it: a repair,
    // or the build of one under construction.
    const auto let_go = [&] {
        if (is_repairing()) stop_repairing(L, registry);
        if (build_target_id_ && build_target_id_ == target_id) {
            stop_assisting(L, &registry);
        }
        if (silo_assist_id_ && silo_assist_id_ == target_id) {
            end_silo_assist(L, registry);
        }
        if (still_heads(cmd, order_id)) end_approach(cmd);
        free_order_reservation(ctx.sim);
        return done();
    };
    if (!cmd.target_id) {
        return let_go();
    }
    const bool working = repair_target_id_ == cmd.target_id || build_target_id_ == cmd.target_id ||
                         silo_assist_id_ == cmd.target_id;
    if (cmd.approached && !cmd.reached && !working && approach_update(ctx)) {
        return OrderStep::Hold;
    }
    auto* rtarget = registry.find(cmd.target_id);
    if (!rtarget || rtarget->destroyed() || !rtarget->is_unit()) {
        return let_go();
    }
    // Already at full health? Done. (One under construction is built first.)
    const bool under_construction = static_cast<const Unit&>(*rtarget).is_being_built();
    if ((!under_construction && !cmd.silo_assist && rtarget->health() >= rtarget->max_health() &&
         !static_cast<Unit*>(rtarget)->shield_needs_repair(registry, L) &&
         !static_cast<const Unit&>(*rtarget).enhances() &&
         !static_cast<const Unit&>(*rtarget).short_of_fuel()) ||
        !static_cast<const Unit&>(*rtarget).holds_for_repair()) {
        return let_go();
    }
    if (order_step_ended() || !still_heads(cmd, order_id)) {
        return done(); // (its shield's script was asked)
    }

    // Reach: the gap to its skirt within MaxBuildDistance to begin, a guard's or
    // after any walk to the factory building it; twice that to go on, unless it
    // is Attached (Moho's CUnitRepairTask). Out of reach, or where it doesn't
    // fit, the unit walks to its place, and repairs from there or gives up.
    {
        const auto& runit = static_cast<const Unit&>(*rtarget);
        const auto gap_to = [&](const Unit& u) {
            return work_gap(*this, u.position(), skirt_extent(u));
        };
        if (!working && !cmd.reached) {
            const Unit& reach = cmd.from_guard ? *building_factory(runit, registry) : runit;
            if (!cmd.approached &&
                (gap_to(reach) > max_build_distance_ ||
                 (ctx.sim && ctx.terrain &&
                  ctx.sim->footprint_fits_at(footprint(), position().x, position().z) == 0))) {
                if (effective_speed() <= 0) {
                    return done();
                }
                cmd.approached = true;
                const Vector3 place = repair_place(reach, ctx);
                reserve_for_order(cmd.command_id, place, ctx.sim);
                set_task_goal(place, ctx);
                air_move_task_made();
                stage_orders();
                if (approach_update(ctx)) {
                    return OrderStep::Hold;
                }
            }
            free_order_reservation(ctx.sim);
            if (cmd.approached &&
                gap_to(*building_factory(runit, registry)) > max_build_distance_) {
                return let_go();
            }
        } else if (working && gap_to(runit) > 2 * max_build_distance_ &&
                   !runit.has_unit_state(UnitState::Attached)) {
            return let_go();
        }
    }
    // CUnitRepairTask::Execute, Waiting to Starting
    const bool arrives = !cmd.reached;
    if (arrives) {
        cmd.reached = true;
        abort_move();
    }

    if (under_construction) {
        if (is_repairing()) stop_repairing(L, registry);
        if (order_step_ended() || !still_heads(cmd, order_id)) {
            return done();
        }
        return order_repair_construction(cmd, dt, ctx, econ_eff, *static_cast<Unit*>(rtarget),
                                         arrives);
    }
    if (cmd.silo_assist) {
        return order_silo_assist(cmd, dt, ctx, econ_eff, *static_cast<Unit*>(rtarget), arrives);
    }

    if (build_target_id_ == cmd.target_id) {
        retire_build();
        repair_goes_on(static_cast<Unit&>(*rtarget), registry, L);
    }
    // Start repair if not already repairing this target
    if (repair_target_id_ != target_id) {
        if (is_repairing()) stop_repairing(L, registry);
        const Vector3 at = rtarget->position();
        aim_at_repair(static_cast<const Unit&>(*rtarget), arrives, L);
        if (order_step_ended() || !still_heads(cmd, order_id)) {
            return done();
        }
        if (turns_to_face(at) || awaits_arm() || waits_out_task(cmd) || waits_paused(cmd)) {
            return OrderStep::Hold;
        }
        if (!start_repair(cmd, registry, L)) {
            return done();
        }
    }

    // Progress repair
    if (!progress_repair(dt, registry, L, econ_eff)) {
        return done();
    }
    return OrderStep::Hold;
}

void Unit::aim_at_repair(const Unit& target, bool arrives, lua_State* L) {
    // CUnitRepairTask aims once, leaving Waiting; without an arm each aim runs OnPrepareArmToBuild
    if (arrives || has_builder_arm()) {
        aim_builder_arms_at(target, L);
    }
}

OrderStep Unit::order_silo_assist(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff,
                                  Unit& silo, bool arrives) {
    const u32 order_id = cmd.command_id;
    const EntityId target_id = cmd.target_id;
    // The scripts it runs may end the unit, or take its order away.
    const auto done = [&] {
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        finish_order(cmd, order_id);
        return OrderStep::Next;
    };
    if (silo_assist_id_ != target_id) {
        if (is_repairing()) {
            stop_repairing(ctx.L, ctx.registry);
        }
        const Vector3 at = silo.position();
        aim_at_repair(silo, arrives, ctx.L);
        if (order_step_ended() || !still_heads(cmd, order_id)) {
            return done();
        }
        if (turns_to_face(at) || awaits_arm() || waits_out_task(cmd) || waits_paused(cmd)) {
            return OrderStep::Hold;
        }
        if (silo_assist_id_) {
            end_silo_assist(ctx.L, ctx.registry);
            if (order_step_ended() || !still_heads(cmd, order_id)) {
                return done();
            }
        }
        silo_assist_id_ = target_id;
        notify_focus_assigned(ctx.L);
        call_build_callback(ctx.L, "OnStartBuild", &silo, "Repair");
        if (order_step_ended() || silo_assist_id_ != target_id) {
            return done();
        }
        set_unit_state(UnitState::Repairing, true);
    }
    if (!paused_ && (silo.destroyed() || !silo.silo_building())) {
        end_silo_assist(ctx.L, ctx.registry);
        return done();
    }
    silo_assist_renewed_ = true;
    if (paused_) {
        if (ctx.registry.faf_exe()) {
            work_progress_ = silo.fraction_complete();
        }
        return OrderStep::Hold;
    }
    const SiloBuild& missile = silo.silo_build();
    const f64 per_second = static_cast<f64>(build_rate_) / missile.build_time;
    {
        auto& ec = economy();
        ec.consumption_energy = missile.energy * per_second;
        ec.consumption_mass = missile.mass * per_second;
        ec.consumption_active = true;
    }
    silo.assist_silo_build(build_rate_, dt, econ_eff);
    work_progress_ = silo.work_progress();
    return OrderStep::Hold;
}

OrderStep Unit::order_repair_construction(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff,
                                          Unit& target, bool arrives) {
    auto& registry = ctx.registry;
    const u32 order_id = cmd.command_id;
    const EntityId tid = target.entity_id();
    const auto done = [&] {
        set_unit_state(UnitState::Repairing, false);
        finish_order(cmd, order_id);
        return OrderStep::Next;
    };
    if (build_target_id_ != tid) {
        // Its blueprint's build time and costs set the pace and the bill.
        if (is_building()) {
            stop_assisting(ctx.L, &registry);
        }
        const BuildEconomy costs = blueprint_build_economy(ctx.L, target.unit_id());
        if (costs.time <= 0) return done();
        // CUnitRepairTask's Waiting leaves its first look at the target's factory
        const Vector3 at = (arrives ? *building_factory(target, registry) : target).position();
        aim_at_repair(target, arrives, ctx.L);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (!still_heads(cmd, order_id)) {
            return OrderStep::Next;
        }
        if (!cmd.faced && turns_to_face(at)) {
            return OrderStep::Hold;
        }
        cmd.faced = true;
        if (awaits_arm() || waits_out_task(cmd) || waits_paused(cmd)) {
            return OrderStep::Hold;
        }
        build_target_id_ = tid;
        build_command_id_ = cmd.command_id;
        build_released_with_order_ = true;
        build_repairs_ = true;
        auto& sc = ensure_structure_cold();
        sc.build_order = "Repair";
        sc.build_time = costs.time;
        sc.build_cost_mass = costs.mass;
        sc.build_cost_energy = costs.energy;
        build_progress_seen_ = 0.0f;
        {
            auto& ec = economy();
            ec.consumption_mass = costs.mass * static_cast<f64>(build_rate_) / costs.time;
            ec.consumption_energy = costs.energy * static_cast<f64>(build_rate_) / costs.time;
            ec.consumption_active = true;
        }
        // CBuildTaskHelper::SetFocus: the focus, OnAssignedFocusEntity, then
        // OnStartBuild
        notify_focus_assigned(ctx.L);
        call_build_callback(ctx.L, "OnStartBuild", registry.find(tid), "Repair");
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (build_repairs_ && build_target_id_ == tid) {
            set_unit_state(UnitState::Repairing, true);
        }
    }
    // It builds alongside any builder; whoever completes it finishes it
    // (OnStopBeingBuilt, once).
    if (progress_build(dt, registry, ctx.L, ctx.pathfinding_grid, econ_eff)) return OrderStep::Hold;
    if (order_step_ended()) {
        return OrderStep::Gone;
    }
    return repair_target_id_ == tid ? OrderStep::Hold : done();
}

OrderStep Unit::order_capture(UnitCommand& cmd, f64 /*dt*/, SimContext& ctx) {
    // Moho's CUnitCaptureTask::TaskTick (faf-re 0x006043E0; the Steam exe's
    // 0x0060AEB0 is the same code).
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    const u32 order_id = cmd.command_id;
    // Whether `cmd` is still this unit's head order: the scripts the task
    // runs may change the queue, or end the unit.
    const auto still_head = [&] {
        return !order_step_ended() && !command_queue_.empty() && &command_queue_.front() == &cmd &&
               command_queue_.front().command_id == order_id;
    };
    // The task ends (TaskTick returns -1), and its order with it.
    const auto end = [&] {
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (still_head()) {
            end_approach(cmd);
            free_order_reservation(ctx.sim);
            command_queue_.pop_front();
        }
        return OrderStep::Next;
    };
    // It fails (dispatch result 2): the capture it began, if any, ends.
    const auto fail = [&] {
        stop_capturing(L, registry);
        return end();
    };
    // Its target gone, or not to be captured: its unit hears OnStopCapture,
    // itself for the target (Moho passes the captor, its weak target being
    // null by then), and the task ends.
    const auto give_up = [&] {
        call_lua_method_with_entity(L, "OnStopCapture", this);
        return fail();
    };
    if (!cmd.target_id) return fail();
    const bool begun = capture_target_id_ == cmd.target_id;
    // Its walk in runs under the task, which waits for it.
    if (!begun && cmd.approached && approach_update(ctx)) return OrderStep::Hold;
    Entity* const target = registry.find(cmd.target_id);
    if (!target) {
        // None as the order came up: Moho's CUnitCaptureTask::Create made no
        // task, and its order fails with nothing heard.
        return begun || cmd.approached ? give_up() : fail();
    }
    if (!target->is_unit()) return fail();
    auto& tunit = static_cast<Unit&>(*target);
    // Each tick it runs, before anything else: a target no longer to be
    // captured ...
    if (!tunit.capturable()) return give_up();
    // ... or of no army, in the air, or allied (its own army's too) fails it
    if (tunit.army() < 0 || tunit.layer() == "Air" || tunit.army() == army() ||
        (ctx.sim && ctx.sim->is_ally(tunit.army(), army()))) {
        return fail();
    }
    // ... as does one being captured more than 10 off: another's capture
    // isn't joined from there, nor is one's own held.
    const f32 gap = work_gap(*this, target->position(), footprint_extent(*target));
    if (tunit.is_being_captured() && gap > kCaptureHold) return fail();
    if (!begun) {
        // TASKSTATE_Preparing: a gap over 5 sends the unit to its place,
        // once. TASKSTATE_Waiting: it captures from there within 10, a target
        // still alive.
        if (!cmd.approached && gap > kCaptureReach) {
            if (effective_speed() <= 0) return end();
            cmd.approached = true;
            const Vector3 place = capture_place(tunit, ctx);
            static const CategoryName kAir{"AIR"};
            if (!has_category(kAir)) {
                reserve_for_order(cmd.command_id, place, ctx.sim);
            }
            set_task_goal(place, ctx);
            air_move_task_made();
            stage_orders();
            if (approach_update(ctx)) return OrderStep::Hold;
        }
        if (gap > kCaptureHold) return fail();
        if (target->destroyed() || tunit.is_dying()) return end();
        end_approach(cmd);
        if (is_capturing()) {
            stop_capturing(L, registry);
            if (!still_head()) {
                return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
            }
        }
        // TASKSTATE_Starting
        if (!start_capture(cmd, registry, L)) return end();
        // Its scripts may have taken the order away: the task goes with it
        if (!still_head()) {
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            stop_capturing(L, registry);
            return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
        }
    }
    // TASKSTATE_Processing, and _Complete once its progress is done
    if (!progress_capture(registry, L, take_grant(economy().capture_request, ctx))) return end();
    return OrderStep::Hold;
}

void Unit::end_guard_build(EntityRegistry& registry, lua_State* L) {
    if (structure_cold_) structure_cold_->assist_pending_bp.clear();
    if (factory_assist_build_) {
        factory_assist_build_ = false;
        assist_rolloff_wait_ = 0;
        cancel_factory_build(registry, L);
    } else if (is_building()) {
        // Its script hears the stop (OnStopBuild ends retail's build effects
        // and the commander's build pose): a structure upgrading destroys
        // itself once the new one stands, and its helpers had gone on in the
        // pose until some later build order.
        stop_assisting(L, &registry);
    }
}

namespace {
/// A factory's initial rally point: its blueprint's Economy.InitialRallyX/Z
/// (Moho's defaults 0 and 5), turned with the factory.
Vector3 initial_rally_point(const Unit& u, lua_State* L) {
    const Vector3 local{blueprint_economy_number(L, u.blueprint_id(), "InitialRallyX", 0.0f), 0.0f,
                        blueprint_economy_number(L, u.blueprint_id(), "InitialRallyZ", 5.0f)};
    const Vector3 offset = quat_rotate(u.orientation(), local);
    return {u.position().x + offset.x, u.position().y + offset.y, u.position().z + offset.z};
}
} // namespace

void Unit::set_up_initial_rally(lua_State* L, SimState* sim) {
    if ((structure_cold_ && !structure_cold_->rally_orders.empty()) || !keeps_rally_orders()) {
        return;
    }
    UnitCommand rally;
    rally.type = CommandType::Move;
    rally.target_pos = initial_rally_point(*this, L);
    if (sim) {
        if (sim->outside_no_rush(army(), rally.target_pos)) {
            return;
        }
        sim->number_command(rally);
    }
    add_rally_order(rally);
}

void Unit::validate_rally_orders_impl(SimContext& ctx) {
    if (structure_cold_) {
        std::erase_if(structure_cold_->rally_orders, [&](const UnitCommand& order) {
            if (order.type != CommandType::TransportLoad &&
                order.type != CommandType::WaitForFerry) {
                return false;
            }
            const Entity* e = ctx.registry.find(order.target_id);
            const auto* target =
                e && e->is_unit() && !e->destroyed() ? static_cast<const Unit*>(e) : nullptr;
            static const CategoryName kFerryBeacon{"FERRYBEACON"};
            static const CategoryName kTransportation{"TRANSPORTATION"};
            static const CategoryName kAirStaging{"AIRSTAGINGPLATFORM"};
            return !target ||
                   !(target->has_category(kFerryBeacon) || target->has_category(kTransportation) ||
                     target->has_category(kAirStaging));
        });
    }
    set_up_initial_rally(ctx.L, ctx.sim);
}

bool Unit::rally_point(lua_State* L, Vector3& out) const {
    if (structure_cold_ && !structure_cold_->rally_orders.empty()) {
        out = structure_cold_->rally_orders.front().target_pos;
        return true;
    }
    if (!keeps_rally_orders()) return false;
    out = initial_rally_point(*this, L);
    return true;
}

void Unit::hand_over_rally_orders(EntityId built_id, EntityId rally_id, SimContext& ctx) {
    if (is_mobile()) return; // a mobile factory's units take none (Moho)
    auto* built_entity = ctx.registry.find(built_id);
    auto* rally_entity = ctx.registry.find(rally_id);
    if (!built_entity || built_entity->destroyed() || !built_entity->is_unit()) return;
    if (!rally_entity || rally_entity->destroyed() || !rally_entity->is_unit()) return;
    auto& built = static_cast<Unit&>(*built_entity);
    auto& rally = static_cast<Unit&>(*rally_entity);
    // Aircraft and ships don't take a rally order to board a transport.
    static const CategoryName kAir{"AIR"};
    static const CategoryName kNaval{"NAVAL"};
    const bool air_or_naval = built.has_category(kAir) || built.has_category(kNaval);
    for (const UnitCommand& order : rally.rally_orders()) {
        if (order.type == CommandType::TransportLoad && air_or_naval) continue;
        built.command_queue_.push_back(order);
        built.command_queue_.back().from_factory = true;
    }
}

bool Unit::guard_binds(const Unit& ward) const {
    static const CategoryName kRebuilder{"REBUILDER"};
    return ward.is_mobile() || !has_category(kRebuilder);
}

bool Unit::guard_ends_with(const Unit& ward) const {
    return guard_binds(ward) &&
           (ward.dead() || (ward.has_unit_state(UnitState::Attached) && !ward.is_being_built()));
}

bool Unit::guard_build_out() const {
    return factory_assist_build_ ||
           (structure_cold_ && !structure_cold_->assist_pending_bp.empty());
}

const Unit* Unit::bound_ward(const Unit* guarded) const {
    return guarded && guard_binds(*guarded) ? guarded : nullptr;
}

bool Unit::guard_sleeps(const Unit* guarded) const {
    static const CategoryName kEngineer{"ENGINEER"};
    static const CategoryName kFactory{"FACTORY"};
    static const CategoryName kNoFormation{"NOFORMATION"};
    if (!guarded || has_category(kNoFormation) || !has_category(kEngineer) ||
        !guard_binds(*guarded)) {
        return true;
    }
    return !guarded->has_category(kEngineer) && !guarded->has_category(kFactory);
}

bool Unit::guard_walks_up(const UnitCommand& cmd, const Unit& ward) const {
    static const CategoryName kEngineer{"ENGINEER"};
    static const CategoryName kFactory{"FACTORY"};
    return !cmd.guard_prepared && !guard_sleeps(&ward) && ward.has_category(kFactory) &&
           !ward.has_category(kEngineer);
}

bool Unit::guard_reacts(const Unit* guarded) const {
    // A factory guarding a factory assists before it would ever look.
    return guard_sleeps(guarded) && scan_weapon() != nullptr;
}

void Unit::walk_to(const Vector3& goal, SimContext& ctx) {
    const Vector3 heading = navigator_.goal();
    if (!navigator_.is_moving() || std::abs(heading.x - goal.x) > 1.0f ||
        std::abs(heading.z - goal.z) > 1.0f) {
        set_path_goal(goal, ctx);
        air_move_task_made();
    }
    nav_update();
}

Vector3 Unit::guard_point_place(UnitCommand& cmd, SimContext& ctx) {
    if (takes_formation(cmd) && ctx.sim && !guard_takes_place(nullptr)) {
        const auto place = ctx.sim->formation_place(*this, cmd, true);
        if (place.has_value() != cmd.goal_prepared ||
            (place && (place->x != cmd.prepared_goal.x || place->z != cmd.prepared_goal.z))) {
            take_formation_place(cmd, ctx, true);
        }
        if (cmd.goal_prepared) {
            return cmd.prepared_goal;
        }
    }
    const OccupancyRect cell = footprint_rect(footprint(), cmd.target_pos.x, cmd.target_pos.z);
    Vector3 at{static_cast<f32>(cell.x0 + cell.x1) * 0.5f, cmd.target_pos.y,
               static_cast<f32>(cell.z0 + cell.z1) * 0.5f};
    if (ctx.terrain) {
        at.y = ctx.terrain->get_surface_height(at.x, at.z);
    }
    return at;
}

std::optional<OrderStep> Unit::guard_engage(UnitCommand& cmd, const Unit* guarded,
                                            const Vector3& ref, SimContext& ctx, bool& looks,
                                            bool task_out) {
    looks = !guard_sleeps(guarded);
    if (looks) {
        return std::nullopt;
    }
    // Back from a fight, it goes home before it looks about again (Moho's
    // Starting state: within its guarded unit's footprint and half its
    // GuardScanRadius of it, or of the point).
    if (cmd.guard_returning) {
        if (cmd.patrol_scan > 0) {
            --cmd.patrol_scan;
            if (navigator_.busy()) {
                approach_update(ctx, cmd.speed_cap);
            }
            return OrderStep::Hold;
        }
        cmd.patrol_scan = 5;
        const bool takes_place = guard_takes_place(guarded);
        const Vector3 from = takes_place ? guard_place(cmd, guarded, ctx)
                             : guarded   ? ref
                                         : guard_point_place(cmd, ctx);
        const Unit* ward = bound_ward(guarded);
        const f32 size = ward ? std::max(ward->footprint_size_x(), ward->footprint_size_z()) : 1.0f;
        const f32 home = size + 0.5f * guard_scan_radius_;
        const f32 dx = position().x - from.x;
        const f32 dy = position().y - from.y;
        const f32 dz = position().z - from.z;
        if (dx * dx + dy * dy + dz * dz > home * home) {
            if (takes_place || !guarded) {
                walk_to_guard_place(cmd, guarded, ctx);
            } else {
                walk_to(from, ctx);
            }
            return OrderStep::Hold;
        }
        cmd.guard_returning = false;
        return std::nullopt;
    }
    // It looks every 6 ticks (Moho's Execute returns 7), and not while it
    // helps: Moho's help is a task of its own above the guard's.
    if (task_out || is_building() || is_reclaiming() || is_repairing()) {
        cmd.patrol_scan = 0;
        return std::nullopt;
    }
    if (cmd.patrol_scan > 0) {
        --cmd.patrol_scan;
        return std::nullopt;
    }
    cmd.patrol_scan = 5;
    looks = true;
    return guard_look(cmd, guarded, ref, ctx);
}

std::optional<OrderStep> Unit::guard_look(UnitCommand& cmd, const Unit* guarded, const Vector3& ref,
                                          SimContext& ctx) {
    if (!guard_reacts(guarded)) {
        return std::nullopt;
    }
    if (!ctx.sim || is_being_built()) return std::nullopt;
    const Weapon* weapon = scan_weapon();
    if (!weapon) return std::nullopt;
    const i32 own_army = army();
    if (own_army < 0 || static_cast<size_t>(own_army) >= ctx.sim->army_count() ||
        (weapon->ignore_if_disabled && !weapon->enabled)) {
        return std::nullopt;
    }
    Entity* enemy = nullptr;
    if (const SpeculativeOrderPlan* plan = speculative_order_plan();
        plan && plan->entry && plan->world_epoch &&
        *plan->world_epoch == plan->snapshot_world_epoch && plan->entry->unit == this &&
        plan->entry->has_enemy_scan && !plan->entry->is_patrol &&
        plan->entry->command_id == cmd.command_id &&
        owner_weapon_epoch() == plan->entry->owner_epoch &&
        weapon->target_entity_id == plan->entry->assumed_current_target &&
        weapon->query_digest() == plan->entry->weapon_digest) {
        enemy = plan->entry->best_id ? ctx.registry.find(plan->entry->best_id) : nullptr;
    } else {
        const u32 enemy_mask = ctx.sim->enemy_army_mask(own_army);
        const auto keep = [&](const Entity& e) {
            return weapon->passes_enemy_filters(*this, static_cast<const Unit&>(e), ctx.sim,
                                                ctx.registry);
        };
        thread_local std::vector<Entity*> candidates;
        ctx.registry.units_in_radius_for_armies_into(position().x, position().z, guard_scan_radius_,
                                                     enemy_mask, /*include_overflow=*/true,
                                                     candidates, keep);
        enemy = weapon->find_best_enemy_filtered(*this, candidates, guard_scan_radius_, false,
                                                 ctx.sim, ctx.registry);
    }
    if (!enemy) return std::nullopt;
    if (guard_takes_place(guarded)) {
        leave_guard_place(cmd, ctx.sim);
    }
    // Moho's SetEnemy: its attack task above the guard's, the fight
    // leashed to what it guards.
    UnitCommand attack;
    attack.type = CommandType::Attack;
    attack.target_id = enemy->entity_id();
    attack.target_pos = enemy->position();
    ctx.sim->pick_target_point(attack);
    attack.leash_anchor_id = guarded ? guarded->entity_id() : EntityId();
    attack.leash_anchor_pos = ref;
    cmd.guard_returning = true;
    hand_out_guard_task(cmd, guarded, std::move(attack));
    // An aircraft goes at once, as a patrol's does.
    if (is_air_unit()) {
        command_queue_.front().patrol_scan = 0;
        return OrderStep::Next;
    }
    return OrderStep::Hold;
}

OrderStep Unit::order_guard_point(UnitCommand& cmd, SimContext& ctx) {
    // A place to guard (IssueGuard at a position): Moho's guard task with
    // no guarded unit; it fights and finds work about the order's point (GuardedPos).
    bool looks = false;
    if (const auto step = guard_engage(cmd, nullptr, cmd.target_pos, ctx, looks)) {
        return *step;
    }
    if (looks) {
        if (const auto step = take_up_guard_build(cmd, nullptr, ctx)) {
            return *step;
        }
    }
    static const CategoryName kRepair{"REPAIR"};
    if (looks && has_category(kRepair)) {
        if (Unit* help = guard_point_candidate(cmd.target_pos, ctx)) {
            abort_move();
            guard_dispatch(cmd, nullptr, *help, ctx);
            return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
        }
    }
    if (looks && guard_ends_for_builder(cmd, nullptr, ctx)) {
        return end_guard();
    }
    // A hovering aircraft with nothing to do flies as a winged one, hunting
    // round its point rather than hanging still (flies_winged_on_guard).
    if (flies_winged_on_guard(*this) && ctx.sim) {
        const Vector3 place = guard_point_place(cmd, ctx);
        follow_goal_set(place);
        navigator_.abort_move();
        set_course(
            {.kind = AirCourse::Kind::Winged, .at = ctx.sim->keep_motion_target(place, army())});
        return OrderStep::Hold;
    }
    if (looks) {
        walk_to_guard_place(cmd, nullptr, ctx);
    } else if (navigator_.busy()) {
        nav_update(cmd.speed_cap);
    }
    return OrderStep::Hold;
}

OrderStep Unit::order_guard(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    const u32 order_id = cmd.command_id;
    // After its scripts, which may end the unit or take its order away: the
    // step to end on, if so.
    const auto lost = [&]() -> std::optional<OrderStep> {
        if (order_step_ended()) return OrderStep::Gone;
        if (!still_heads(cmd, order_id)) return OrderStep::Next;
        return std::nullopt;
    };
    const bool walked_up = cmd.prepared;
    cmd.prepared = false;
    // Its help is a task of its own above the guard: one under way here is an order's gone.
    if (is_reclaiming()) {
        stop_reclaiming(L, &registry);
        if (const auto step = lost()) {
            return *step;
        }
    }
    if (!cmd.target_id) {
        end_guard_build(registry, L);
        if (const auto step = lost()) {
            return *step;
        }
        return order_guard_point(cmd, ctx);
    }
    // A REBUILDER (the support commanders) guards a place more than a unit
    // (faf-re CUnitGuardTask): its order outlives what it guards, and it
    // keeps to where that stood (the original game, probed 2026-10-13:
    // tools/moho_probes `rebuild`).
    static const CategoryName kRebuilder{"REBUILDER"};
    static const CategoryName kFactory{"FACTORY"};
    const bool rebuilder = has_category(kRebuilder);
    auto* target = registry.find(cmd.target_id);
    if (!target || target->destroyed() || !target->is_unit()) {
        if (!rebuilder || cmd.guard_bound) {
            return guard_outlives_ward(cmd, walked_up, dt, ctx, econ_eff);
        }
        end_guard_build(registry, L); // scripts may run: `cmd` may be gone
        if (const auto step = lost()) {
            return *step;
        }
        return order_guard_point(cmd, ctx);
    }
    auto* target_unit = static_cast<Unit*>(target);
    if (rebuilder) cmd.target_pos = target_unit->position(); // where it stood, should it go
    cmd.guard_bound = guard_binds(*target_unit);

    const bool walking_up = cmd.goal_prepared && guard_walks_up(cmd, *target_unit);
    const bool runs = !guard_sleeps(target_unit) || cmd.patrol_scan <= 0;
    if (runs && !walking_up && !guard_build_out() && guard_ends_with(*target_unit)) {
        return end_guard();
    }

    // A factory guarding a factory takes work from its queue.
    if (!is_mobile() && has_category(kFactory) && target_unit->has_category(kFactory))
        return guard_factory_queue(cmd, *target_unit, dt, ctx, econ_eff);

    const bool task_waits = waits_out_task(cmd);
    // Enemies near it come before helping (Moho's guard task looks for one
    // after factory assist, before build, reclaim and repair help).
    bool looks = false;
    if (const auto step = guard_engage(cmd, target_unit, target_unit->position(), ctx, looks)) {
        return *step;
    }

    // Moho's guard task of an engineer guarding a factory starts Preparing:
    // it walks up to the factory, then waits a tick before it hands out.
    if (guard_walks_up(cmd, *target_unit)) {
        if (effective_speed() <= 0 || (flies_winged_on_guard(*this) && ctx.sim)) {
            cmd.guard_prepared = true;
        } else {
            if (!cmd.goal_prepared) {
                set_task_goal(guard_place(cmd, target_unit, ctx), ctx);
                stage_orders();
            }
            cmd.prepared = approach_update(ctx);
            if (cmd.prepared) {
                return OrderStep::Hold;
            }
            free_order_reservation(ctx.sim);
            if (guard_ends_with(*target_unit)) {
                return end_guard();
            }
            cmd.guard_prepared = true;
            return OrderStep::Hold;
        }
    }

    if (looks && !task_waits) {
        if (const auto step = guard_runs(cmd, *target_unit, ctx)) {
            return *step;
        }
    }
    if (!looks && !(flies_winged_on_guard(*this) && ctx.sim)) {
        if (navigator_.busy()) {
            nav_update();
        }
        return OrderStep::Hold;
    }
    return guard_follow(cmd, *target_unit, false, std::nullopt, ctx);
}

std::optional<OrderStep> Unit::guard_runs(UnitCommand& cmd, Unit& ward, SimContext& ctx) {
    if (const auto step = take_up_guard_build(cmd, &ward, ctx)) {
        return step;
    }
    if (const Entity* work = guard_reclaim_target(ward, ctx)) {
        UnitCommand task;
        task.type = CommandType::Reclaim;
        task.target_id = work->entity_id();
        task.target_pos = work->position();
        hand_out_guard_task(cmd, &ward, std::move(task));
        // CUnitGuardTask::IssueReclaimTaskForEntity
        if (work->is_unit()) {
            (void)static_cast<const Unit&>(*work).pick_target_point(ctx.registry.sim_random());
        }
        return OrderStep::Hold;
    }
    static const CategoryName kRepair{"REPAIR"};
    if (Unit* help = has_category(kRepair) ? guard_assist_candidate(ward, ctx) : nullptr) {
        abort_move();
        guard_dispatch(cmd, &ward, *help, ctx);
        return order_step_ended() ? OrderStep::Gone : OrderStep::Hold;
    }
    if (guard_ends_for_builder(cmd, &ward, ctx)) {
        return end_guard();
    }
    return std::nullopt;
}

bool Unit::guard_ward_unfinished(const UnitCommand& cmd, EntityRegistry& registry) const {
    static const CategoryName kFactory{"FACTORY"};
    static const CategoryName kShield{"SHIELD"};
    static const CategoryName kSilo{"SILO"};
    const Entity* target = cmd.target_id ? registry.find(cmd.target_id) : nullptr;
    if (!target || target->destroyed() || !target->is_unit()) {
        return false;
    }
    const auto& ward = static_cast<const Unit&>(*target);
    if (!guard_binds(ward)) {
        return false;
    }
    return (ward.is_being_built() || ward.upgrades()) && !ward.has_category(kFactory) &&
           !ward.has_category(kShield) && !ward.has_category(kSilo) && !ward.is_mobile();
}

bool Unit::guard_ends_for_builder(const UnitCommand& cmd, Unit* ward, SimContext& ctx) {
    static const CategoryName kEngineer{"ENGINEER"};
    static const CategoryName kPod{"POD"};
    static const CategoryName kRebuilder{"REBUILDER"};
    if ((!has_category(kEngineer) && !has_category(kPod)) || has_category(kRebuilder)) {
        return false;
    }
    if (command_queue_.size() < 2 &&
        !(cmd.guard_ward_unfinished && ward && ward->command_queue().empty())) {
        return false;
    }
    return !guard_finds_work(ward, cmd.target_pos, ctx);
}

bool Unit::guard_finds_work(Unit* ward, const Vector3& point, SimContext& ctx) {
    static const CategoryName kRepair{"REPAIR"};
    if (!ward) {
        return has_category(kRepair) && guard_point_candidate(point, ctx);
    }
    return guard_reclaim_target(*ward, ctx) ||
           (has_category(kRepair) && guard_assist_candidate(*ward, ctx));
}

Entity* Unit::guard_reclaim_target(const Unit& ward, const SimContext& ctx) const {
    static const CategoryName kReclaim{"RECLAIM"};
    static const CategoryName kRebuilder{"REBUILDER"};
    if (!has_category(kReclaim) || !guard_binds(ward) ||
        !ward.has_unit_state(UnitState::Reclaiming)) {
        return nullptr;
    }
    // Moho's Unit::Unit makes an AiBuilder for BuildableCategories or REBUILDER
    if (!has_category(kRebuilder) && !(ctx.L && blueprint_builds(ctx.L, blueprint_id()))) {
        return nullptr;
    }
    Entity* focus = ctx.registry.find(ward.focus_entity_id());
    return focus && !focus->destroyed() ? focus : nullptr;
}

const UnitCommand* Unit::guard_build_to_take_up(const Unit& ward, SimContext& ctx) const {
    static const CategoryName kRebuilder{"REBUILDER"};
    // It takes up rebuilds instead (next_rebuild).
    if (has_category(kRebuilder)) {
        return nullptr;
    }
    std::vector<EntityId> seen;
    const Unit* at = &ward;
    while (std::find(seen.begin(), seen.end(), at->entity_id()) == seen.end()) {
        const EntityId next_id = at->guarded_unit_id();
        const Entity* next = next_id ? ctx.registry.find(next_id) : nullptr;
        if (next && !next->destroyed() && next->is_unit()) {
            seen.push_back(at->entity_id());
            at = static_cast<const Unit*>(next);
            continue;
        }
        const auto& queue = at->command_queue();
        if (queue.empty() || queue.front().type != CommandType::BuildMobile || !ctx.L ||
            !unit_can_build(ctx.L, *this, queue.front(), ctx) ||
            blueprint_is_mobile(ctx.L, queue.front().blueprint_id)) {
            return nullptr;
        }
        return &queue.front();
    }
    return nullptr;
}

std::optional<OrderStep> Unit::take_up_guard_build(UnitCommand& cmd, const Unit* ward,
                                                   SimContext& ctx) {
    UnitCommand own;
    own.type = CommandType::BuildMobile;
    if (auto rebuild = next_rebuild(ctx.registry)) {
        own.blueprint_id = std::move(rebuild->blueprint_id);
        own.target_pos = rebuild->at;
    } else if (const UnitCommand* build = ward ? guard_build_to_take_up(*ward, ctx) : nullptr) {
        own.blueprint_id = build->blueprint_id;
        own.target_pos = build->target_pos;
    } else {
        return std::nullopt;
    }
    cmd.goal_prepared = false;
    hand_out_guard_task(cmd, ward, std::move(own));
    return OrderStep::Hold;
}

void Unit::guard_structure(UnitCommand& guard, const Unit* ward) {
    guard.blueprint_id.clear();
    if (ward && !ward->is_mobile()) {
        guard.blueprint_id = ward->blueprint_id();
        guard.target_pos = ward->position();
    }
}

void Unit::retarget_guard(EntityId from, const Unit& to) {
    bool carried_out = true;
    for (UnitCommand& cmd : command_queue_) {
        if (cmd.from_guard) {
            if (cmd.leash_anchor_id == from) {
                cmd.leash_anchor_id = to.entity_id();
            }
            continue;
        }
        if (cmd.type == CommandType::Guard && cmd.target_id == from &&
            (carried_out || !cmd.blueprint_id.empty())) {
            cmd.target_id = to.entity_id();
            if (const EntityRegistry* reg = registry()) {
                reg->note_guard_order(*this, to.entity_id());
            }
            if (!cmd.blueprint_id.empty()) {
                guard_structure(cmd, &to);
            }
        }
        carried_out = false;
    }
}

bool Unit::guards_structure(const std::string& blueprint_id, const Vector3& at) const {
    return std::any_of(command_queue_.begin(), command_queue_.end(), [&](const UnitCommand& c) {
        // A script may stand a structure off its cells, and its rebuild goes on them.
        return c.type == CommandType::Guard && !c.blueprint_id.empty() &&
               c.blueprint_id == blueprint_id && std::abs(c.target_pos.x - at.x) < 1.0f &&
               std::abs(c.target_pos.z - at.z) < 1.0f;
    });
}

void Unit::queue_rebuild(const Unit& fallen) {
    if (guards_structure(fallen.blueprint_id(), fallen.position())) {
        ensure_structure_cold().rebuilds.push_back(
            {fallen.blueprint_id(), fallen.position(), fallen.entity_id()});
    }
}

std::optional<Unit::Rebuild> Unit::next_rebuild(const EntityRegistry& registry) {
    if (rebuilds().empty()) {
        return std::nullopt;
    }
    std::vector<Rebuild>& queue = structure_cold_->rebuilds;
    std::erase_if(queue, [&](const Rebuild& r) { return !guards_structure(r.blueprint_id, r.at); });
    const auto next = std::find_if(queue.begin(), queue.end(), [&](const Rebuild& r) {
        // Its death plays on, on the site, until its script destroys it.
        const Entity* fallen = registry.find(r.fallen);
        return !fallen || fallen->destroyed() || !fallen->is_unit() ||
               !static_cast<const Unit*>(fallen)->is_dying();
    });
    if (next == queue.end()) {
        return std::nullopt;
    }
    Rebuild taken = std::move(*next);
    queue.erase(next);
    return taken;
}

void Unit::hand_out_guard_task(UnitCommand& cmd, const Unit* ward, UnitCommand task) {
    task.command_id = cmd.command_id;
    task.from_guard = true;
    task.patrol_scan = guard_sleeps(ward) ? 5 : 0;
    cmd.patrol_scan = 0;
    cmd.handout_wait = -1;
    abort_move();
    command_queue_.push_front(std::move(task));
}

const Unit* Unit::building_factory(const Unit& target, EntityRegistry& registry) {
    if (!target.is_being_built() || !target.creator_id()) {
        return &target;
    }
    const Entity* creator = registry.find(target.creator_id());
    static const CategoryName kFactory{"FACTORY"};
    if (!creator || creator->destroyed() || !creator->is_unit() ||
        !static_cast<const Unit*>(creator)->has_category(kFactory)) {
        return &target;
    }
    return static_cast<const Unit*>(creator);
}

Unit* Unit::guard_repair_target(Unit& target, EntityRegistry& registry) {
    // Moho's CUnitRepairTask, mGuardAssistMode
    if (!target.upgrades()) {
        return &target;
    }
    const EntityId focus_id = target.focus_id() ? target.focus_id() : target.focus_entity_id();
    Entity* focus = focus_id ? registry.find(focus_id) : nullptr;
    return focus && !focus->destroyed() && focus->is_unit() ? static_cast<Unit*>(focus) : &target;
}

Unit* Unit::guard_assist_candidate(Unit& ward, SimContext& ctx) const {
    if (ward.moved_last_tick()) {
        return nullptr;
    }
    if (ward.health() < ward.max_health() ||
        (ward.fuel_use_time() > 1.0f && ward.fuel_ratio() < 1.0f) ||
        ward.shield_needs_repair(ctx.registry, ctx.L) || (!ward.is_paused() && ward.enhances())) {
        return &ward;
    }
    Unit* silo = &ward;
    const EntityId focus_id = ward.focus_id() ? ward.focus_id() : ward.focus_entity_id();
    Entity* focus = focus_id ? ctx.registry.find(focus_id) : nullptr;
    if (focus && !focus->destroyed() && !ward.is_reclaiming()) {
        if (!focus->is_unit()) {
            return nullptr;
        }
        auto& work = static_cast<Unit&>(*focus);
        if (work.army() != army() || work.health() < work.max_health()) {
            return &work;
        }
        if (work.is_paused()) {
            return nullptr;
        }
        if (work.enhances()) {
            return &work;
        }
        silo = &work;
    }
    return !silo->is_paused() && silo->silo_building() ? silo : nullptr;
}

Unit* Unit::guard_point_candidate(const Vector3& point, SimContext& ctx) const {
    if (!ctx.sim) {
        return nullptr;
    }
    const ArmyBrain* brain = ctx.sim->get_army(army());
    const bool whole_map = brain && brain->use_whole_map();
    Unit* best = nullptr;
    f32 best_d2 = std::numeric_limits<f32>::infinity();
    for (Entity* e : units_meeting_sphere(*ctx.sim, point, guard_scan_radius_)) {
        auto& other = static_cast<Unit&>(*e);
        if (&other == this || other.destroyed() || other.is_dying() ||
            !within_map(*ctx.sim, other.position().x, other.position().z, 1.0f, whole_map) ||
            other.moved_last_tick() || other.layer() == "Air" ||
            (other.army() != army() && !ctx.sim->is_ally(army(), other.army()))) {
            continue;
        }
        Unit* target = &other;
        if (!other.is_being_built() && other.health() >= other.max_health()) {
            const EntityId focus_id = other.focus_id() ? other.focus_id() : other.focus_entity_id();
            Entity* focus = focus_id ? ctx.registry.find(focus_id) : nullptr;
            if (focus && !focus->destroyed() && focus->is_unit()) {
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
    return best;
}

bool Unit::guard_dispatch(UnitCommand& cmd, const Unit* ward, Unit& help, SimContext& ctx) {
    const bool allied = help.army() == army() || (ctx.sim && ctx.sim->is_ally(army(), help.army()));
    UnitCommand task;
    Unit* target = &help;
    if (allied) {
        const bool unbound = ward && !guard_binds(*ward);
        if (unbound && &help != ward && ward->is_building() &&
            ward->build_target_id() == help.entity_id()) {
            return false;
        }
        task.type = CommandType::Repair;
        if (help.health() >= help.max_health() && !help.enhances() &&
            !help.shield_needs_repair(ctx.registry, ctx.L)) {
            if (help.is_paused() || !help.silo_building() || (unbound && &help == ward)) {
                return false;
            }
            task.silo_assist = true;
        }
        if (!task.silo_assist) {
            target = guard_repair_target(help, ctx.registry);
        }
    } else {
        task.type = CommandType::Capture;
    }
    task.target_id = target->entity_id();
    task.target_pos = target->position();
    hand_out_guard_task(cmd, ward, std::move(task));
    if (allied) {
        inherit_work(help, ctx.L);
    } else {
        // CUnitGuardTask::DispatchAssistOrCaptureTask picks a target point on it, then
        // CUnitCaptureTask's constructor another before the script hears its focus.
        (void)help.pick_target_point(ctx.registry.sim_random());
        (void)help.pick_target_point(ctx.registry.sim_random());
        notify_focus_assigned(ctx.L);
    }
    return true;
}

OrderStep Unit::end_guard() {
    // Moho's ~CUnitGuardTask
    if (is_mobile()) {
        if (moved_last_tick()) {
            abort_move();
        }
        update_speed_through();
    }
    command_queue_.pop_front();
    return OrderStep::Next;
}

Unit* Unit::guard_work_source(Unit& ward, const EntityRegistry& registry) const {
    std::vector<EntityId> seen{entity_id()};
    Unit* at = &ward;
    while (std::find(seen.begin(), seen.end(), at->entity_id()) == seen.end()) {
        i32 orders = 0;
        i32 units = 0;
        for (const UnitCommand& c : at->command_queue_) {
            if (c.type == CommandType::BuildFactory && !c.from_guard) {
                ++orders;
                units += c.count;
            }
        }
        if (orders > 1 || units > 1 || (orders > 0 && at->repeat_queue_)) {
            return at;
        }
        seen.push_back(at->entity_id());
        const UnitCommand* guard = at->guard_order();
        // Moho's Unit::GetGuardedUnit: set as the guard's task begins.
        if (!guard || !guard->begun) {
            break;
        }
        Entity* next = registry.find(guard->target_id);
        if (!next || next->destroyed() || !next->is_unit()) {
            break;
        }
        at = static_cast<Unit*>(next);
    }
    return nullptr;
}

OrderStep Unit::start_assist_build(UnitCommand& cmd, SimContext& ctx) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    if (waits_out_task(cmd) || waits_paused(cmd)) {
        return OrderStep::Hold;
    }
    UnitCommand build;
    build.type = CommandType::BuildFactory;
    build.blueprint_id = structure_cold_->assist_pending_bp;
    if (!unit_can_build(L, *this, build, ctx)) {
        structure_cold_->assist_pending_bp.clear();
        drop_rebuild();
        return OrderStep::Hold;
    }
    const u32 guard_id = cmd.command_id; // cmd may go with the scripts' changes
    const BuildStart started = start_build(build, registry, L);
    if (started == BuildStart::AtCap) {
        return hold_for_unit_cap(guard_id);
    }
    factory_assist_build_ = started == BuildStart::Started;
    if (factory_assist_build_) {
        build_command_id_ = guard_id;
    } else if (structure_cold_) {
        structure_cold_->assist_pending_bp.clear();
    }
    return OrderStep::Hold;
}

OrderStep Unit::guard_outlives_ward(UnitCommand& cmd, bool walked_up, f64 dt, SimContext& ctx,
                                    f32 econ_eff) {
    if (walked_up) {
        cmd.prepared = approach_update(ctx);
        if (cmd.prepared) {
            return OrderStep::Hold;
        }
        free_order_reservation(ctx.sim);
    } else if (const auto step = guard_factory_build(cmd, dt, ctx, econ_eff)) {
        return *step;
    } else if (cmd.patrol_scan > 0) {
        --cmd.patrol_scan;
        if (navigator_.busy()) {
            nav_update();
        }
        return OrderStep::Hold;
    }
    const u32 order_id = cmd.command_id;
    end_guard_build(ctx.registry, ctx.L);
    if (order_step_ended()) {
        return OrderStep::Gone;
    }
    if (!still_heads(cmd, order_id)) {
        return OrderStep::Next;
    }
    return end_guard();
}

std::optional<OrderStep> Unit::guard_factory_build(UnitCommand& cmd, f64 dt, SimContext& ctx,
                                                   f32 econ_eff) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    if (factory_assist_build_ && assist_rolloff_wait_ > 0) {
        if (holds_for_rolloff(assist_rolloff_wait_)) {
            return OrderStep::Hold;
        }
        factory_assist_build_ = false;
    }
    if (factory_assist_build_) {
        if (!build_target_good(registry)) {
            factory_assist_build_ = false;
            return retry_build(cmd.command_id, registry, L);
        }
        const EntityId built_id = build_target_id_;
        const EntityId source_id = cmd.assigned_id; // cmd may go with the scripts' changes
        bool built = false;
        if (!progress_build(dt, registry, L, ctx.pathfinding_grid, econ_eff, &built)) {
            if (built) {
                // CFactoryBuildTask::InheritQueuedCommandsTo: its own, if that factory is gone.
                const Entity* source = registry.find(source_id);
                const bool lives = source && !source->destroyed();
                hand_over_rally_orders(built_id, lives ? source_id : entity_id(), ctx);
                assist_rolloff_wait_ = 1;
            } else {
                factory_assist_build_ = false; // failed: free again
            }
            if (structure_cold_) {
                structure_cold_->assist_pending_bp.clear();
            }
        }
        return OrderStep::Hold;
    }
    if (structure_cold_ && !structure_cold_->assist_pending_bp.empty()) {
        return start_assist_build(cmd, ctx);
    }
    return std::nullopt;
}

OrderStep Unit::guard_factory_queue(UnitCommand& cmd, Unit& target_unit, f64 dt, SimContext& ctx,
                                    f32 econ_eff) {
    if (const auto step = guard_factory_build(cmd, dt, ctx, econ_eff)) {
        return *step;
    }
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    if (waits_out_task(cmd)) {
        return OrderStep::Hold;
    }
    if (cmd.patrol_scan > 0) {
        --cmd.patrol_scan;
        return OrderStep::Hold;
    }
    cmd.patrol_scan = kGuardRunTicks - 1;
    // Its own builds and upgrades come first, each a task of the guard's, the order left behind
    // it (CUnitGuardTask's mPrimaryCommandRef).
    for (size_t i = 1; i < command_queue_.size(); ++i) {
        const CommandType own = command_queue_[i].type;
        if (own != CommandType::BuildFactory && own != CommandType::Upgrade) continue;
        cmd.patrol_scan = 0;
        UnitCommand task = command_queue_[i];
        task.work_order = task.command_id;
        task.command_id = cmd.command_id;
        task.from_guard = true;
        task.begun = false;
        task.task_wait = kGuardRunTicks;
        command_queue_.push_front(std::move(task));
        return OrderStep::Hold;
    }
    Unit* const source = guard_work_source(target_unit, registry);
    if (!source) {
        return OrderStep::Hold;
    }
    auto& queue = source->command_queue_;
    const bool repeats = source->repeat_queue_;
    const auto real = [](const UnitCommand& c) { return !c.from_guard; };
    const bool lone = std::count_if(queue.begin(), queue.end(), real) <= 1;
    size_t at = 0;
    for (size_t i = 0; i < queue.size() && L; ++i) {
        if (!real(queue[i])) {
            continue;
        }
        const bool first = at++ == 0;
        if (queue[i].type != CommandType::BuildFactory) continue;
        // Not that factory's own build, unless it has more to make than the
        // one under way, or is all there is and the factory repeats (Moho's
        // CUnitGuardTask).
        const bool spare = queue[i].count > 1;
        if (first && !spare && !(lone && repeats)) {
            continue;
        }
        UnitCommand build;
        build.type = CommandType::BuildFactory;
        build.blueprint_id = queue[i].blueprint_id;
        if (!unit_can_build(L, *this, build, ctx)) {
            continue;
        }
        // One of an order with more is counted off it; else the order
        // is taken.
        if (spare) {
            --queue[i].count;
        } else if (first) {
            // Its build is under way: it goes round to where it is.
            queue[i].count = std::max(queue[i].max_count, 1);
        } else {
            UnitCommand taken = std::move(queue[i]);
            queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(i));
            // A repeating factory has the order sent round, its count
            // back at its most (Moho's MoveCommandToBackOfQueue)
            if (repeats) {
                taken.count = std::max(taken.max_count, 1);
                queue.push_back(std::move(taken));
            }
        }
        cmd.patrol_scan = 0;
        cmd.assigned_id = source->entity_id();
        ensure_structure_cold().assist_pending_bp = std::move(build.blueprint_id);
        cmd.task_wait = kGuardRunTicks;
        break;
    }
    return OrderStep::Hold;
}

OrderStep Unit::guard_follow(UnitCommand& cmd, const Unit& target, bool working,
                             const std::optional<Vector3>& winged_goal, SimContext& ctx) {
    auto& registry = ctx.registry;
    if (flies_winged_on_guard(*this) && ctx.sim && !order_step_ended()) {
        const Entity* focus = is_reclaiming()  ? registry.find(reclaim_target_id_)
                              : is_capturing() ? registry.find(capture_target_id_)
                                               : nullptr;
        const bool at_focus = focus && !focus->destroyed();
        // faf-re CUnitGuardTask::Execute: once it hands out help it no longer follows.
        if (working && !winged_goal && !at_focus) {
            return OrderStep::Hold;
        }
        const Vector3 goal =
            winged_goal ? *winged_goal
            : at_focus  ? focus->position()
                        : approach_point(*this, target.position(), target.skirt_size_x() * 0.5f,
                                         target.skirt_size_z() * 0.5f);
        if (!at_focus) {
            follow_goal_set(goal);
        }
        navigator_.abort_move();
        set_course(
            {.kind = AirCourse::Kind::Winged, .at = ctx.sim->keep_motion_target(goal, army())});
        return OrderStep::Hold;
    }
    if (!working && !order_step_ended()) {
        if (guard_takes_place(&target)) {
            walk_to_guard_place(cmd, &target, ctx);
            return OrderStep::Hold;
        }
        constexpr f32 kFollow = 10.0f;
        const f32 gdx = target.position().x - position().x;
        const f32 gdz = target.position().z - position().z;
        const Vector3 goal = approach_point(*this, target.position(), target.skirt_size_x() * 0.5f,
                                            target.skirt_size_z() * 0.5f);
        if (gdx * gdx + gdz * gdz > kFollow * kFollow) {
            const Vector3 heading = navigator_.goal();
            if (!navigator_.is_moving() || std::abs(heading.x - goal.x) > 1.0f ||
                std::abs(heading.z - goal.z) > 1.0f) {
                set_path_goal(goal, ctx);
                air_move_task_made();
            }
            nav_update();
        } else {
            follow_goal_set(goal);
            if (navigator_.is_moving()) {
                navigator_.abort_move();
            }
        }
    }

    return OrderStep::Hold; // Guard is persistent
}

OrderStep Unit::order_dive(lua_State* L) {
    // Moho's SetNewTargetLayer (M206o): a sub at or making for the surface
    // dives, one under or making for it surfaces; its layer changes when it
    // gets there (tick_dive). Scripts hear it (OnMotionVertEventChange), and
    // may clear or replace the queue: the order goes only if still the head.
    // Only a submarine dives: any other unit ignores the order (Moho's UI
    // offers it to units with RULEUCC_Dive, but a script may give it to any).
    const UnitCommand* head = &command_queue_.front();
    const u32 order_id = head->command_id;
    const bool under = layer_ == "Sub" || layer_ == "Seabed";
    if (motion_type_ == "RULEUMT_SurfacingSub") {
        if (vert_motion_ == VertMotion::Down || (vert_motion_ == VertMotion::None && under))
            start_surfacing(L);
        else if (vert_motion_ == VertMotion::Up || layer_ == "Water") start_dive(L);
    }
    if (order_step_ended()) {
        return OrderStep::Gone;
    }
    if (!command_queue_.empty() && &command_queue_.front() == head &&
        command_queue_.front().command_id == order_id)
        command_queue_.pop_front();
    return OrderStep::Next;
}

OrderStep Unit::order_enhance(UnitCommand& cmd, f64 dt, SimContext& ctx, f32 econ_eff) {
    auto* L = ctx.L;
    const u32 order_id = cmd.command_id;
    // The scripts it runs may end the unit, or take its order away.
    const auto done = [&] {
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        finish_order(cmd, order_id);
        return OrderStep::Next;
    };
    if (!enhancing_) {
        auto* store = ctx.sim ? ctx.sim->blueprint_store() : nullptr;
        if (!start_enhance(cmd, L, store)) {
            return done();
        }
        if (order_step_ended() || !still_heads(cmd, order_id)) {
            // Cleared as it began: the enhancement ends as any cleared one does
            if (!order_step_ended()) {
                cancel_enhance(L);
            }
            return done();
        }
    }
    if (!progress_enhance(dt, L, econ_eff)) {
        return done();
    }
    return OrderStep::Hold;
}

namespace {

/// How long a transport waits at the pickup for its units (Moho's
/// CUnitLoadUnits).
constexpr i32 kPickupTimeoutTicks = 300;
/// A beam up's ticks (CUnitCallTransport).
constexpr i32 kBeamUpTicks = 10;

/// self:method(entity, number), for OnStartTransportBeamUp(transport, bone).
void call_with_entity_and_number(lua_State* L, const Unit& self, const char* method,
                                 const Entity& entity, f64 number) {
    if (!L || self.lua_table_ref() < 0) return;
    lua_rawgeti(L, LUA_REGISTRYINDEX, self.lua_table_ref());
    const int tbl = lua_gettop(L);
    lua_pushstring(L, method);
    lua_gettable(L, tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, tbl);
        if (entity.lua_table_ref() >= 0) lua_rawgeti(L, LUA_REGISTRYINDEX, entity.lua_table_ref());
        else lua_pushnil(L);
        lua_pushnumber(L, number);
        if (lua_pcall(L, 3, 0, 0) != 0) {
            spdlog::warn("{} error: {}", method, lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

/// The shorter-way blend of two orientations, `t` of the way from a to b.
Quaternion blend_orientation(const Quaternion& a, Quaternion b, f32 t) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) b = {-b.x, -b.y, -b.z, -b.w};
    Quaternion q{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t,
                 a.w + (b.w - a.w) * t};
    const f32 len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len > 0) q = {q.x / len, q.y / len, q.z / len, q.w / len};
    return q;
}

bool loads_itself(const UnitCommand& cmd, EntityId id) {
    return cmd.type == CommandType::TransportLoad && load_transport(cmd) == id;
}

} // namespace

bool Unit::calls_transport(EntityId transport_id) const {
    return transport_id && transport_id != entity_id() && awaited_transport() == transport_id;
}

EntityId Unit::awaited_transport() const {
    if (command_queue_.empty()) return {};
    const UnitCommand& head = command_queue_.front();
    if (head.type == CommandType::TransportLoad) return load_transport(head);
    if (head.type == CommandType::TransportReverseLoad && head.target_id == entity_id()) {
        return head.assigned_id;
    }
    if (head.type == CommandType::WaitForFerry && head.engaged) {
        return head.assigned_id;
    }
    return head.type == CommandType::AssistMove ? head.assigned_id : EntityId{};
}

bool Unit::runs_call(const UnitCommand& head) const {
    switch (head.type) {
    case CommandType::TransportLoad: return load_transport(head) != entity_id();
    case CommandType::TransportReverseLoad: return head.target_id == entity_id();
    case CommandType::AssistMove: return static_cast<bool>(head.assigned_id);
    case CommandType::WaitForFerry: return head.engaged && head.assigned_id;
    default: return false;
    }
}

bool Unit::unload_makes_task(UnitCommand& cmd, EntityRegistry& registry) {
    if (cmd.launch_wait >= 0 || launches_on_unload()) {
        return true;
    }
    if (!carries_live_cargo(*this, registry)) {
        return false;
    }
    if (cmd.unload_ids.empty()) {
        return true;
    }
    std::vector<EntityId> own;
    bool carried = false;
    for (const EntityId id : cmd.unload_ids) {
        const Unit* u = live_unit(registry, id);
        if (!u || u->is_dying() || !u->transport_id()) {
            continue;
        }
        carried = true;
        if (u->transport_id() == entity_id()) {
            own.push_back(id);
        }
    }
    if (!carried) {
        cmd.unload_ids.clear();
        return true;
    }
    cmd.unload_ids = std::move(own);
    if (cmd.unload_ids.empty() && is_mobile()) {
        abort_move();
    }
    return !cmd.unload_ids.empty();
}

bool Unit::reverse_load_makes_task(const UnitCommand& cmd, EntityRegistry& registry) const {
    static const CategoryName kCarrier{"CARRIER"};
    if (cmd.target_id != entity_id()) {
        return has_transport_ai() && live_unit(registry, cmd.target_id);
    }
    const Unit* transport = live_unit(registry, cmd.assigned_id);
    if (!transport ||
        std::none_of(transport->command_queue_.begin(), transport->command_queue_.end(),
                     [&](const UnitCommand& c) { return c.command_id == cmd.command_id; })) {
        return false;
    }
    if (transport->has_category(kCarrier) || transport->is_staging_platform()) {
        return true;
    }
    static const CategoryName kTeleportation{"TELEPORTATION"};
    return !transport->has_category(kTeleportation) && transport->can_fly();
}

OrderStep Unit::order_reverse_load(UnitCommand& cmd, SimContext& ctx) {
    static const CategoryName kCarrier{"CARRIER"};
    if (cmd.target_id != entity_id()) {
        if (has_category(kCarrier)) {
            return order_carrier_retrieve(cmd, ctx);
        }
        return is_staging_platform() ? order_staging_load(cmd, ctx)
                                     : order_transport_pickup(cmd, ctx);
    }
    const Unit* transport = live_unit(ctx.registry, cmd.assigned_id);
    if (transport && transport->has_category(kCarrier)) {
        return order_carrier_landing(cmd, ctx);
    }
    if (transport && transport->is_staging_platform()) {
        return order_call_staging(cmd, ctx);
    }
    return order_call_transport(cmd, ctx);
}

OrderStep Unit::order_transport_load(UnitCommand& cmd, SimContext& ctx) {
    // Moho dispatches Dock and TransportLoadUnits alike. At an air staging
    // platform the unit refuels (M206r); a carrier takes a load order's
    // units in to store them (M206s), and a Dock there refuels too. A Dock
    // at anything else ends.
    if (cmd.type == CommandType::TransportLoad && cmd.assigned_id) {
        return cmd.assigned_id == entity_id() ? order_transport_pickup(cmd, ctx)
                                              : order_call_transport(cmd, ctx);
    }
    static const CategoryName kCarrier{"CARRIER"};
    if (cmd.target_id != entity_id()) {
        const Entity* e = ctx.registry.find(cmd.target_id);
        const auto* target =
            e && !e->destroyed() && e->is_unit() ? static_cast<const Unit*>(e) : nullptr;
        if (target && target->has_category(kCarrier))
            return cmd.type == CommandType::Dock ? order_refuel(cmd, ctx)
                                                 : order_carrier_landing(cmd, ctx);
        if (target && target->is_staging_platform()) {
            return order_refuel(cmd, ctx);
        }
        if (cmd.type == CommandType::Dock) {
            set_unit_state(UnitState::Refueling, false);
            command_queue_.pop_front();
            return OrderStep::Next;
        }
    }
    if (cmd.target_id && cmd.target_id == entity_id()) {
        if (cmd.type == CommandType::Dock) { // at itself: nothing to do
            command_queue_.pop_front();
            return OrderStep::Next;
        }
        return has_category(kCarrier) ? order_carrier_retrieve(cmd, ctx)
                                      : order_transport_pickup(cmd, ctx);
    }
    return order_call_transport(cmd, ctx);
}

OrderStep Unit::order_transport_pickup(UnitCommand& cmd, SimContext& ctx) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    const EntityId me = entity_id();
    // Ending ran scripts, which may have cleared the queue (and cmd with it)
    // or replaced it: the order goes only if it is still the head.
    const u32 order_id = cmd.command_id;
    const auto finish_order = [&] {
        if (!command_queue_.empty() && &command_queue_.front() == &cmd &&
            command_queue_.front().command_id == order_id)
            command_queue_.pop_front();
        return OrderStep::Next;
    };
    if (pickup_phase_ == PickupPhase::None) {
        set_unit_state(UnitState::TransportLoading, true);
        pickup_phase_ = PickupPhase::Holding;
        pickup_ticks_ = 0;
        call_lua_method(L, "OnStartTransportLoading");
        if (order_step_ended() || dying_) {
            return OrderStep::Gone;
        }
        if (!still_heads(cmd, order_id)) {
            return OrderStep::Next;
        }
    }
    if (pickup_phase_ == PickupPhase::Holding && cmd.type == CommandType::TransportReverseLoad) {
        std::vector<Unit*> wanted;
        if (Unit* target = live_unit(registry, cmd.target_id);
            target && !target->is_dying() && !target->is_being_built() && !target->transport_id()) {
            if (target->command_queue_.empty() ||
                target->command_queue_.front().command_id != cmd.command_id) {
                return OrderStep::Hold;
            }
            wanted.push_back(target);
        }
        if (!begin_pickup(wanted, true, L)) {
            return OrderStep::Gone;
        }
        if (pickup_phase_ == PickupPhase::None) {
            return finish_order();
        }
        if (!transport_cold_ || transport_cold_->pickup_ids.empty()) {
            finish_pickup(false, L);
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            return finish_order();
        }
    }
    if (pickup_phase_ == PickupPhase::Holding) {
        // The units ordered aboard: the army's with a load order onto us in
        // their queue. Moho holds until each has it at its head.
        std::vector<Unit*> wanted;
        bool holding = false;
        registry.for_each_army_unit(army(), [&](Unit& u) {
            if (u.destroyed() || u.entity_id() == me || u.is_dying() || u.transport_id()) {
                return;
            }
            const bool ordered =
                std::any_of(u.command_queue_.begin(), u.command_queue_.end(),
                            [&](const UnitCommand& c) { return loads_itself(c, me); });
            if (!ordered) return;
            if (!u.calls_transport(me)) {
                holding = true;
                return;
            }
            wanted.push_back(&u);
        });
        if (holding) return OrderStep::Hold;
        if (!begin_pickup(wanted, true, L)) return OrderStep::Gone;
        if (pickup_phase_ == PickupPhase::None) {
            return finish_order();
        }
        if (!transport_cold_ || transport_cold_->pickup_ids.empty()) {
            finish_pickup(false, L);
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            return finish_order();
        }
    }
    switch (pickup_step(ctx)) {
    case PickupStep::Running: return OrderStep::Hold;
    case PickupStep::Gone: return OrderStep::Gone;
    case PickupStep::Done: break;
    }
    return finish_order();
}

bool Unit::begin_pickup(const std::vector<Unit*>& wanted, bool announce_full, lua_State* L) {
    struct Candidate {
        Unit* unit;
        f32 metric;
        f32 d2;
    };
    const PickupPhase phase = pickup_phase_; // a script that takes the order away ends the pickup
    std::vector<Candidate> candidates;
    candidates.reserve(wanted.size());
    for (Unit* u : wanted) {
        const f32 dx = position().x - u->position().x;
        const f32 dy = position().y - u->position().y;
        const f32 dz = position().z - u->position().z;
        candidates.push_back({u, u->load_metric(), dx * dx + dy * dy + dz * dz});
    }
    // The largest first, the nearer on ties (then the older, so it is
    // the same everywhere).
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.metric != b.metric) return a.metric > b.metric;
        if (a.d2 != b.d2) return a.d2 < b.d2;
        return a.unit->entity_id() < b.unit->entity_id();
    });
    TransportSlots* slots = transport_slots();
    const bool slotted = slots && slots->has_points();
    i32 room = transport_capacity_ > 0 ? transport_capacity_ - static_cast<i32>(cargo_ids().size())
                                       : std::numeric_limits<i32>::max();
    Vector3 centre{0.0f, 0.0f, 0.0f};
    bool full = false;
    // DoTask: a ferry's or an AssistMove's load forgets the units it calls.
    const bool forgets =
        has_unit_state(UnitState::AssistMoving) || has_unit_state(UnitState::Ferrying);
    for (const Candidate& c : candidates) {
        const bool fits = slotted ? slots
                                        ->assign(c.unit->entity_id(), c.unit->transport_class(),
                                                 c.unit->transport_attach_bone())
                                        .has_value()
                                  : room-- > 0;
        if (!fits) {
            full = true;
            continue;
        }
        auto& tc = ensure_transport_cold();
        tc.pickup_ids.push_back(c.unit->entity_id());
        if (!forgets) {
            tc.pickup_slotted.push_back(c.unit->entity_id());
        }
        centre = {centre.x + c.unit->position().x, centre.y + c.unit->position().y,
                  centre.z + c.unit->position().z};
    }
    if (full && announce_full) {
        if (SimState* sim = sim_state()) {
            sim->brain_hears(army(), "OnTransportFull");
        }
        if (order_step_ended() || dying_) {
            return false;
        }
        if (pickup_phase_ != phase) {
            return true;
        }
    }
    if (!transport_cold_ || transport_cold_->pickup_ids.empty()) {
        return true;
    }
    auto& tc = *transport_cold_;
    const f32 inv = 1.0f / static_cast<f32>(tc.pickup_ids.size());
    tc.pickup_center = {centre.x * inv, centre.y * inv, centre.z * inv};
    // It faces from where it is toward the centre (TransportAddPickupUnits).
    const f32 fx = tc.pickup_center.x - position().x;
    const f32 fz = tc.pickup_center.z - position().z;
    tc.pickup_facing =
        fx * fx + fz * fz > 1e-6f ? euler_to_quat(dmath::atan2(fx, fz), 0, 0) : orientation();
    if (is_air_unit()) {
        call_lua_method(L, "OnTransportOrdered");
        if (order_step_ended() || dying_) {
            return false;
        }
        if (pickup_phase_ != phase) {
            return true;
        }
        pickup_phase_ = PickupPhase::Flying;
    } else {
        abort_move();
        tc.pickup_center = position();
        pickup_phase_ = PickupPhase::Waiting;
    }
    return true;
}

Unit::PickupStep Unit::pickup_step(SimContext& ctx) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    const EntityId me = entity_id();
    auto& tc = ensure_transport_cold();
    if (pickup_phase_ == PickupPhase::Flying) {
        if (!reach_land_goal(tc.pickup_center, ctx)) {
            return PickupStep::Running;
        }
        end_land_goal(ctx.sim, true);
        pickup_phase_ = PickupPhase::Landing;
    }
    // Over the centre, it comes down to its hover height; only then is it at
    // the pickup (Moho's move there is onto the land layer).
    const auto hover = [&] {
        if (is_air_unit()) {
            set_course({.kind = AirCourse::Kind::HoverLow});
        }
        return PickupStep::Running;
    };
    if (pickup_phase_ == PickupPhase::Landing) {
        if (is_air_unit() && current_altitude_ != transport_hover_height_) {
            return hover();
        }
        pickup_phase_ = PickupPhase::Waiting;
    }
    // At the pickup: hover while the units come aboard, as long as the wait
    // allows.
    ++pickup_ticks_;
    // TransportRemovePickupUnit: on boarding or ~CUnitCallTransport; one that
    // never called stays till the 300-tick wait runs out.
    std::erase_if(tc.pickup_ids, [&](EntityId id) {
        const Entity* e = registry.find(id);
        // (one destroyed calls on until it is purged)
        const auto* u = e && e->is_unit() ? static_cast<const Unit*>(e) : nullptr;
        if (u && u->transport_id() == me) {
            return true;
        }
        const bool called = std::find(tc.pickup_called.begin(), tc.pickup_called.end(), id) !=
                            tc.pickup_called.end();
        if (u && !u->is_dying()) {
            if (u->calls_transport(me)) {
                if (!called) {
                    tc.pickup_called.push_back(id);
                }
                return false;
            }
            if (!called) {
                return false;
            }
        }
        if (tc.transport_slots) tc.transport_slots->release(id);
        return true;
    });
    if (!tc.pickup_ids.empty() && pickup_ticks_ <= kPickupTimeoutTicks) {
        return hover();
    }
    finish_pickup(pickup_ticks_ <= kPickupTimeoutTicks, L);
    if (order_step_ended()) {
        return PickupStep::Gone;
    }
    return PickupStep::Done;
}

void Unit::finish_pickup(bool completed, lua_State* L) {
    // Units that never came give their slots up (Moho removes them at the
    // timeout).
    std::vector<EntityId> slotted;
    if (transport_cold_) {
        if (transport_cold_->transport_slots) {
            for (const EntityId id : transport_cold_->pickup_ids) {
                transport_cold_->transport_slots->release(id);
            }
        }
        transport_cold_->pickup_ids.clear();
        transport_cold_->pickup_called.clear();
        slotted = std::exchange(transport_cold_->pickup_slotted, {});
    }
    pickup_phase_ = PickupPhase::None;
    pickup_ticks_ = 0;
    call_lua_method(L, "OnStopTransportLoading");
    set_unit_state(UnitState::TransportLoading, false);
    if (!completed && !order_step_ended()) {
        call_lua_method(L, "OnTransportAborted");
    }
    if (completed || !registry()) {
        return;
    }
    for (const EntityId id : slotted) {
        Unit* u = live_unit(*registry(), id);
        if (u && !u->is_dying() && u->transport_id() != entity_id()) {
            u->abort_move();
        }
    }
}

bool Unit::holds_call_states() const {
    return has_unit_state(UnitState::WaitingForTransport) ||
           (has_unit_state(UnitState::TransportLoading) && pickup_phase_ == PickupPhase::None &&
            !has_transport_ai());
}

void Unit::end_call_states() {
    if (holds_call_states()) {
        set_unit_state(UnitState::TransportLoading, false);
        set_unit_state(UnitState::WaitingForTransport, false);
    }
}

void Unit::abandon_beam_up(const map::Terrain* terrain, lua_State* L) {
    const bool risen = beam_up_ticks_ < kBeamUpTicks;
    beam_up_ticks_ = 0;
    call_lua_method(L, "OnStopTransportBeamUp");
    set_unit_state(UnitState::Teleporting, false);
    if (risen) {
        let_go(orientation(), false, terrain, L);
    }
}

void Unit::hold_altitude(f64 dt, const map::Terrain* terrain, f32 altitude) {
    if (!is_air_unit() || !terrain) return;
    const f32 climb = climb_rate_ * static_cast<f32>(dt);
    f32 alt = current_altitude_;
    if (alt < altitude) alt = std::min(alt + climb, altitude);
    else if (alt > altitude) alt = std::max(alt - climb, altitude);
    current_altitude_ = alt;
    current_airspeed_ = 0.0f;
    rest_air_body();
    Vector3 at = pending_position();
    at.y = air_floor(terrain, at.x, at.z) + alt;
    set_position(at);
}

bool Unit::hover_low(f64 dt, SimContext& ctx) {
    if (!is_air_unit()) {
        return true;
    }
    if (current_altitude_ > transport_hover_height_) {
        set_unit_state(UnitState::MovingDown, true);
        set_vert_event("Down", ctx.L);
        if (order_step_ended()) {
            return false;
        }
    }
    hold_altitude(dt, ctx.terrain, transport_hover_height_);
    if (current_altitude_ != transport_hover_height_) {
        return false;
    }
    set_unit_state(UnitState::MovingDown, false);
    set_vert_event("Hover", ctx.L);
    return !order_step_ended();
}

OrderStep Unit::order_call_transport(UnitCommand& cmd, SimContext& ctx) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    const EntityId me = entity_id();
    // Scripts run on the way (the beam, the attach) may clear the queue (and
    // cmd with it) or replace it: the order goes only if it is still the head.
    const u32 order_id = cmd.command_id;
    const bool ferried = cmd.type == CommandType::WaitForFerry;
    const auto finish_order = [&] {
        end_call_states();
        if (command_queue_.empty() || &command_queue_.front() != &cmd ||
            command_queue_.front().command_id != order_id) {
            return OrderStep::Next;
        }
        if (ferried) {
            cmd.assigned_id = EntityId();
            cmd.task_wait = kTaskRetryTicks;
            if (transport_id_) {
                return OrderStep::Hold;
            }
            end_ferry_wait();
            return OrderStep::Next;
        }
        command_queue_.pop_front();
        return OrderStep::Next;
    };
    const auto end = [&] {
        if (beam_up_ticks_ > 0) {
            abandon_beam_up(ctx.terrain, L);
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
        }
        return finish_order();
    };
    // CUnitCallTransport's constructor (CallTransportPending is UNITSTATE_TransportLoading).
    set_unit_state(UnitState::TransportLoading, true);
    // Its walk is a move task over it: the call looks again once the walk is over.
    if (cmd.reached && beam_up_ticks_ == 0 && navigator_.busy()) {
        nav_update();
        return OrderStep::Hold;
    }
    if (cmd.task_wait > 0) {
        --cmd.task_wait;
        if (cmd.task_wait > 0) {
            if (navigator_.busy()) {
                nav_update();
            }
            return OrderStep::Hold;
        }
    }
    const bool assist = cmd.type == CommandType::AssistMove;
    const bool reverse = cmd.type == CommandType::TransportReverseLoad;
    const EntityId called = assist || reverse || ferried ? cmd.assigned_id : load_transport(cmd);
    if (!called || transport_id_ || dying_) {
        return end();
    }
    Entity* target = registry.find(called);
    if (!target || !target->is_unit()) return end();
    auto* transport = static_cast<Unit*>(target);
    if (transport->dead()) return end();
    const EntityId tid = transport->entity_id();

    if (!cmd.prepared) {
        // TASKSTATE_Preparing: the transport runs the pickup once its head is
        // the load order, or under its AssistMove (CUnitCallTransport takes an
        // AssistMoving transport's whatever its order); one without the load
        // order queued is given it (Moho's command is the transport's too).
        const bool running =
            !transport->command_queue_.empty() &&
            (loads_itself(transport->command_queue_.front(), tid) ||
             transport->command_queue_.front().type == CommandType::AssistMove ||
             (reverse && transport->command_queue_.front().command_id == cmd.command_id)) &&
            transport->pickup_phase_ != PickupPhase::None &&
            transport->pickup_phase_ != PickupPhase::Holding;
        if (!running && assist) return end();
        if (!running && !reverse &&
            std::none_of(transport->command_queue_.begin(), transport->command_queue_.end(),
                         [&](const UnitCommand& c) { return loads_itself(c, tid); })) {
            UnitCommand load;
            load.type = CommandType::TransportLoad;
            load.target_id = tid;
            load.target_pos = transport->position();
            load.command_id = cmd.command_id;
            transport->command_queue_.push_back(load);
        }
        if (navigator_.busy()) {
            nav_update();
        }
        cmd.task_wait = running ? 2 : kTaskRetryTicks;
        cmd.prepared = running;
        return OrderStep::Hold;
    }
    if (!transport->has_unit_state(UnitState::TransportLoading)) return end();
    // A unit the transport gave no slot is left behind (TransportIsUnitAssignedForPickup).
    const auto& assigned = transport->pickup_ids();
    const bool slotted = std::find(assigned.begin(), assigned.end(), me) != assigned.end();

    const TransportSlots* slots = transport->built_transport_slots();
    const TransportSlots::Slot* slot = slots ? slots->slot_of(me) : nullptr;
    const Vector3 bone_at =
        slot ? transport->bone_world_position(slot->bone) : transport->position();

    if (beam_up_ticks_ > 0) {
        if (beam_up_ticks_ <= 1) {
            beam_up_ticks_ = 0;
            call_lua_method(L, "OnStopTransportBeamUp");
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            set_unit_state(UnitState::Teleporting, false);
            if (dying_ || transport->dead() || !transport->in_registry()) {
                let_go(orientation(), false, ctx.terrain, L);
                return order_step_ended() ? OrderStep::Gone : finish_order();
            }
            attach_to_transport(transport, registry, L);
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            return finish_order();
        }
        // From where it stood to the bone, less its own height, easing in
        // and out (cos(t pi / 10) / 2 + 1/2 as t runs 10 to 2).
        const f32 blend =
            dmath::cos(static_cast<f32>(beam_up_ticks_) * 3.14159265f * 0.1f) * 0.5f + 0.5f;
        const Quaternion bone_facing =
            slot ? transport->bone_world_rotation(slot->bone) : transport->orientation();
        const Vector3 to{bone_at.x, bone_at.y - size_y_, bone_at.z};
        const auto& tc = ensure_transport_cold();
        set_position({tc.beam_from.x + (to.x - tc.beam_from.x) * blend,
                      tc.beam_from.y + (to.y - tc.beam_from.y) * blend,
                      tc.beam_from.z + (to.z - tc.beam_from.z) * blend});
        set_orientation(blend_orientation(tc.beam_from_orientation, bone_facing, blend));
        // CUnitCallTransport::TaskTick: SetPendingTransform, then AdvanceCoords.
        advance_coords();
        --beam_up_ticks_;
        return OrderStep::Hold;
    }

    if (cmd.reached) {
        // TASKSTATE_Starting, its walk over.
        if (!slotted || !transport->pickup_ready()) {
            return OrderStep::Hold;
        }
        const f32 reach =
            2.0f * std::max(transport->footprint_size_x(), transport->footprint_size_z());
        const f32 dx = bone_at.x - position().x;
        const f32 dz = bone_at.z - position().z;
        if (dx * dx + dz * dz <= reach * reach) {
            abort_move();
            ground_speed_ = 0;
            {
                auto& tc = ensure_transport_cold();
                tc.beam_from = position();
                tc.beam_from_orientation = orientation();
            }
            beam_up_ticks_ = kBeamUpTicks;
            call_with_entity_and_number(L, *this, "OnStartTransportBeamUp", *transport,
                                        slot ? static_cast<f64>(slot->bone) : -1.0);
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            set_unit_state(UnitState::Teleporting, true);
            return OrderStep::Hold;
        }
        if (++cmd.site_tries > 5) {
            return end();
        }
        cmd.reached = false;
    }

    // TASKSTATE_Waiting: one walk, to its place by the bone once the transport
    // is ready, else to where it waits for it (TransportGetPickupUnitPos).
    if (!slotted) return end();
    cmd.started = true;
    set_unit_state(UnitState::WaitingForTransport, true);
    Vector3 at = bone_at;
    if (!transport->pickup_ready()) {
        at = transport->transport_cold_ ? transport->transport_cold_->pickup_center : Vector3{};
        if (slot && transport->bone_data()) {
            const Quaternion pf = transport->transport_cold_
                                      ? transport->transport_cold_->pickup_facing
                                      : Quaternion{};
            at = pickup_wait_point(*transport, slot->bone, at, pf);
        }
    }
    const blueprints::Footprint& fp = footprint();
    const OccupancyRect rect = footprint_rect(fp, at.x, at.z);
    const OccupancyRect cell{rect.x0, rect.z0, rect.x0 + 1, rect.z0 + 1};
    set_path_goal({static_cast<f32>(rect.x0) + static_cast<f32>(fp.size_x) * 0.5f, at.y,
                   static_cast<f32>(rect.z0) + static_cast<f32>(fp.size_z) * 0.5f},
                  ctx, false, &cell);
    stage_orders();
    nav_update();
    cmd.reached = true;
    return OrderStep::Hold;
}

OrderStep Unit::order_transport_unload(UnitCommand& cmd, SimContext& ctx) {
    // A carrier launches what it keeps in storage instead (M206q).
    if (cmd.launch_wait >= 0 || launches_on_unload()) return order_carrier_launch(cmd, ctx);
    if (is_staging_platform()) {
        return order_staging_release(cmd, ctx);
    }
    // Transport drops its cargo at target position: the order's
    // (IssueTransportUnloadSpecific) or all of it. Scripts ran, which may have
    // cleared the queue (and cmd with it): the order goes only if it is still
    // the head.
    const u32 order_id = cmd.command_id;
    const std::vector<EntityId> ids = cmd.unload_ids;
    switch (unload_at(cmd.target_pos, ids, ctx)) {
    case UnloadStep::Holding: return OrderStep::Hold;
    case UnloadStep::Gone: return OrderStep::Gone;
    case UnloadStep::Done: break;
    }
    if (!command_queue_.empty() && &command_queue_.front() == &cmd &&
        command_queue_.front().command_id == order_id)
        command_queue_.pop_front();
    return OrderStep::Next;
}

Unit::UnloadStep Unit::unload_at(Vector3 at, const std::vector<EntityId>& ids, SimContext& ctx) {
    set_unit_state(UnitState::TransportUnloading, true);
    if (is_air_unit()) {
        if (!reach_land_goal(at, ctx)) {
            return UnloadStep::Holding;
        }
    } else {
        constexpr f32 unload_range = 5.0f;
        const f32 udx = at.x - position().x;
        const f32 udz = at.z - position().z;
        if (udx * udx + udz * udz > unload_range * unload_range) {
            if (!navigator_.is_moving() || navigator_.goal().x != at.x ||
                navigator_.goal().z != at.z) {
                set_path_goal(at, ctx);
                stage_orders();
            }
            nav_update();
            return UnloadStep::Holding;
        }
        abort_move();
    }

    // Over the drop: down to its hover height, then its cargo is set down
    // where it fits.
    if (!unload_step(ctx, ids)) {
        return UnloadStep::Holding;
    }
    if (order_step_ended()) {
        return UnloadStep::Gone;
    }
    end_land_goal(ctx.sim, true);
    set_unit_state(UnitState::TransportUnloading, false);
    return UnloadStep::Done;
}

OrderStep Unit::order_staging_release(UnitCommand& cmd, SimContext& ctx) {
    // A staging platform stays put (Moho's CUnitUnloadUnits for one): it lets
    // its aircraft go where they sit, and sends them to the drop point,
    // their queues cleared. Scripts ran: the order goes only if it is still
    // the head.
    const u32 order_id = cmd.command_id;
    std::vector<EntityId> released;
    const auto& cargo = cargo_ids();
    for (const EntityId id : cmd.unload_ids.empty() ? cargo : cmd.unload_ids) {
        if (std::find(cargo.begin(), cargo.end(), id) != cargo.end()) released.push_back(id);
    }
    UnitCommand move;
    move.type = CommandType::Move;
    move.target_pos = cmd.target_pos;
    detach_cargo(released, ctx.registry, ctx.L, ctx.terrain);
    if (order_step_ended()) {
        return OrderStep::Gone;
    }
    for (const EntityId id : released) {
        Entity* e = ctx.registry.find(id);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        auto* unit = static_cast<Unit*>(e);
        if (!unit->transport_id()) {
            if (move.serial == 0 && ctx.sim) {
                ctx.sim->number_command(move);
            }
            unit->push_command(move, true);
        }
    }
    set_unit_state(UnitState::TransportUnloading, false);
    if (!command_queue_.empty() && &command_queue_.front() == &cmd &&
        command_queue_.front().command_id == order_id)
        command_queue_.pop_front();
    return OrderStep::Next;
}

bool Unit::unload_step(SimContext& ctx, const std::vector<EntityId>& ids) {
    if (is_air_unit() && vert_event_ != VertEvent::Hover) {
        set_course({.kind = AirCourse::Kind::HoverLow});
        return false;
    }
    // Those whose footprint fits the ground where they hang; the rest stay
    // aboard (Moho's TransportDetachUnit asks FitsAt of an aircraft's cargo).
    std::vector<EntityId> down;
    const auto& cargo = cargo_ids();
    for (const EntityId id : ids.empty() ? cargo : ids) {
        if (std::find(cargo.begin(), cargo.end(), id) == cargo.end()) continue;
        const Entity* e = ctx.registry.find(id);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        const auto& cargo = static_cast<const Unit&>(*e);
        if (is_air_unit() && ctx.pathfinding_grid && !cargo.footprint_fits(*ctx.pathfinding_grid))
            continue;
        down.push_back(id);
    }
    detach_cargo(down, ctx.registry, ctx.L, ctx.terrain);
    return true;
}

namespace {

/// ReconBlip::GetTargetPoint.
Vector3 blip_target_point(const ReconBlip& blip, i32 target_point, const SimContext& ctx) {
    if (const Unit* unit = live_unit(ctx.registry, blip.source)) {
        const Vector3 at = unit->target_point(target_point);
        return {at.x + blip.jam_offset.x, at.y + blip.jam_offset.y, at.z + blip.jam_offset.z};
    }
    Vector3 anchor;
    f32 lift = 0.0f;
    if (lua_State* L = ctx.L) {
        const int top = lua_gettop(L);
        if (blueprints::push_blueprint(L, blip.blueprint_id)) {
            const int bp = lua_gettop(L);
            const auto number = [L, bp](const char* key, f32 fallback) {
                lua_pushstring(L, key);
                lua_rawget(L, bp);
                const f32 v = lua_type(L, -1) == LUA_TNUMBER ? static_cast<f32>(lua_tonumber(L, -1))
                                                             : fallback;
                lua_pop(L, 1);
                return v;
            };
            lift = number("CollisionOffsetY", 0.0f) + number("SizeY", 1.0f) * 0.5f;
            anchor = quat_rotate(blip.orientation, {number("CollisionOffsetX", 0.0f), lift,
                                                    number("CollisionOffsetZ", 0.0f)});
        }
        lua_settop(L, top);
    }
    // Its root, Entity::GetBoneWorldTransform(-1), is lifted already: the lift counts twice
    return {blip.position.x + anchor.x, blip.position.y + anchor.y + lift,
            blip.position.z + anchor.z};
}

/// CAiTarget::GetTargetPosGun(false) of a fire-at task's target.
Vector3 fire_at_point(const FireAtTask& task, const SimContext& ctx) {
    const f32 nan = std::numeric_limits<f32>::quiet_NaN();
    if (task.blip) {
        const ReconBlip* blip = ctx.sim ? ctx.sim->find_blip(task.blip) : nullptr;
        return blip ? blip_target_point(*blip, task.target_point, ctx) : Vector3{nan, nan, nan};
    }
    if (!task.target_id) {
        return task.target_pos;
    }
    const Entity* target = ctx.registry.find(task.target_id);
    if (!target || target->destroyed()) {
        return {nan, nan, nan};
    }
    return target->is_unit() ? static_cast<const Unit*>(target)->target_point(task.target_point)
                             : target->position();
}

} // namespace

void Unit::walk_to_fire(const Vector3& goal, SimContext& ctx) {
    if (!navigator_.busy()) {
        Vector3 place = goal;
        if (ctx.sim && ctx.terrain) {
            prepare_move(*this, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(army()),
                         place, 0, nullptr, {true, ctx.sim});
        }
        set_task_goal(place, ctx);
    }
    approach_update(ctx);
}

OrderStep Unit::order_fire_at(UnitCommand& cmd, SimContext& ctx) {
    const bool nuke = cmd.type == CommandType::Nuke;
    FireAtTask& task = cmd.fire_at;
    if (!fire_at_order_) {
        fire_at_order_ = cmd.command_id;
        task = {
            FireAtPhase::Preparing, launch_weapon(nuke), cmd.target_pos, cmd.target_id, cmd.blip,
            cmd.target_point};
        cmd.task_wait = 0;
    }
    if (waits_out_task(cmd)) {
        return OrderStep::Hold;
    }
    const auto end = [&] {
        command_queue_.pop_front();
        return OrderStep::Next;
    };
    // Moho's task returning n runs again n - 1 ticks on.
    const auto wait = [&](i32 returned) {
        cmd.task_wait = returned - 1;
        return OrderStep::Hold;
    };
    const auto index = static_cast<size_t>(task.weapon);
    Weapon* weapon = task.weapon >= 0 && index < weapons_.size() ? weapons_[index].get() : nullptr;
    if (!weapon || !weapon->enabled) {
        return end();
    }
    const auto holds_round = [&] {
        return !weapon->counted_projectile || silo_ammo(weapon->nuke_weapon) != 0;
    };

    if (task.phase == FireAtPhase::Preparing) {
        const Vector3 at = fire_at_point(task, ctx);
        const Vector3 off{position().x - at.x, position().y - at.y, position().z - at.z};
        const f32 dist = std::sqrt(off.x * off.x + off.z * off.z);
        if (weapon->min_range > dist) {
            if (!has_motion()) {
                return end();
            }
            const f32 length2 = off.x * off.x + off.y * off.y + off.z * off.z;
            const f32 scale = length2 > 0.0f ? weapon->min_range * 1.1f / std::sqrt(length2) : 1.0f;
            walk_to_fire({at.x + off.x * scale, at.y + off.y * scale, at.z + off.z * scale}, ctx);
            return OrderStep::Hold;
        }
        // A NaN distance is in the band
        if (dist > weapon->max_range) {
            if (!has_motion()) {
                return end();
            }
            walk_to_fire(at, ctx);
            return OrderStep::Hold;
        }
        if (has_motion()) {
            abort_move();
        }
        if (!holds_round()) {
            const bool building =
                silo_ && !silo_->silo_orders.empty() && silo_->silo_orders.front() == nuke;
            const bool full = silo_ammo(nuke) + silo_build_count(nuke) >= silo_max_storage(nuke);
            if (building || !full) {
                if (!building && !order_silo_build(nuke)) {
                    return end();
                }
                task.phase = FireAtPhase::Waiting;
                return OrderStep::Hold;
            }
        }
        task.phase = FireAtPhase::Starting;
    }

    switch (task.phase) {
    case FireAtPhase::Preparing: break;
    case FireAtPhase::Waiting:
        if (holds_round()) {
            task.phase = FireAtPhase::Starting;
        }
        return wait(10);
    case FireAtPhase::Starting: {
        if (busy()) {
            return wait(3);
        }
        const u32 order = cmd.command_id;
        if (nuke) {
            call_lua_method(ctx.L, "OnNukeLaunched");
            if (order_step_ended()) {
                return OrderStep::Gone;
            }
            if (!still_heads(cmd, order)) {
                return OrderStep::Next;
            }
        }
        // UnitWeapon::SetTarget: a jammer's fake, or a blip whose unit is gone, where it is
        EntityId target = task.target_id;
        EntityId target_blip;
        std::optional<Vector3> ground;
        if (task.blip) {
            const ReconBlip* blip = ctx.sim ? ctx.sim->find_blip(task.blip) : nullptr;
            const bool behind = blip && !blip->fake && live_unit(ctx.registry, blip->source);
            target = behind ? blip->source : EntityId();
            target_blip = behind ? task.blip : EntityId();
            if (blip && !behind) {
                ground = fire_at_point(task, ctx);
            }
        } else if (!task.target_id) {
            ground = task.target_pos;
        }
        weapon->fire_launch(*this, target, target_blip, ground, ctx.registry, ctx.L, ctx.sim);
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        if (!still_heads(cmd, order)) {
            return OrderStep::Next;
        }
        // With no script nothing sets Busy
        task.phase =
            weapon->fires_through_script() ? FireAtPhase::Processing : FireAtPhase::Complete;
        return wait(3);
    }
    case FireAtPhase::Processing:
        if (busy()) {
            task.phase = FireAtPhase::Complete;
        }
        return wait(3);
    case FireAtPhase::Complete: return busy() ? wait(3) : end();
    }
    return OrderStep::Hold;
}

namespace {

/// What a script set on unit `u`'s table as `key` (a number), or 0.
f32 unit_lua_number(lua_State* L, const Unit& u, const char* key) {
    if (!L || u.lua_table_ref() < 0) return 0.0f;
    lua_rawgeti(L, LUA_REGISTRYINDEX, u.lua_table_ref());
    lua_pushstring(L, key);
    lua_gettable(L, -2);
    const f32 v = lua_type(L, -1) == LUA_TNUMBER ? static_cast<f32>(lua_tonumber(L, -1)) : 0.0f;
    lua_pop(L, 2);
    return v;
}

/// Moho's CostFraction: what share of `cost` a donation of `value` pays; a
/// half when the cost is unknown (the binary's fixed step).
f32 cost_fraction(f32 value, f32 cost) {
    return cost > 0.0f ? value / cost : 0.5f;
}

} // namespace

void Unit::donate_sacrifice(Unit& target, lua_State* L) {
    // Moho's CUnitSacrificeTask: this unit's own build cost times its
    // blueprint's SacrificeMassMult and SacrificeEnergyMult (both 0 by
    // default), and whichever resource buys less decides the step.
    const f32 mass = blueprint_economy_number(L, blueprint_id(), "BuildCostMass", 0.0f) *
                     blueprint_economy_number(L, blueprint_id(), "SacrificeMassMult", 0.0f);
    const f32 energy = blueprint_economy_number(L, blueprint_id(), "BuildCostEnergy", 0.0f) *
                       blueprint_economy_number(L, blueprint_id(), "SacrificeEnergyMult", 0.0f);
    if (target.is_enhancing()) {
        // An enhancing unit banks it in its script's work item.
        const f32 step =
            std::min(cost_fraction(mass, unit_lua_number(L, target, "WorkItemBuildCostMass")),
                     cost_fraction(energy, unit_lua_number(L, target, "WorkItemBuildCostEnergy")));
        if (L && target.lua_table_ref() >= 0) {
            const f32 banked = std::min(1.0f, unit_lua_number(L, target, "WorkProgress") + step);
            lua_rawgeti(L, LUA_REGISTRYINDEX, target.lua_table_ref());
            lua_pushstring(L, "WorkProgress");
            lua_pushnumber(L, banked);
            lua_rawset(L, -3);
            lua_pop(L, 1);
        }
        return;
    }
    const f32 step = std::min(
        cost_fraction(mass,
                      blueprint_economy_number(L, target.blueprint_id(), "BuildCostMass", 0.0f)),
        cost_fraction(energy,
                      blueprint_economy_number(L, target.blueprint_id(), "BuildCostEnergy", 0.0f)));
    target.materialize(step);
}

namespace {

bool sacrifice_upgrading(const Unit& u) {
    return u.has_unit_state(UnitState::Upgrading) || u.is_enhancing() ||
           (!u.command_queue().empty() && u.command_queue().front().type == CommandType::Upgrade);
}

/// Unit::PrepareMove(step) from `of`'s position, clear of its skirt.
Vector3 place_beside(const Unit& unit, const Unit& of, i32 step, SimContext& ctx) {
    Vector3 place = of.position();
    const StructureSite site = StructureSite::of(
        place.x, place.z, of.footprint_size_x(), of.footprint_size_z(), of.skirt_size_x(),
        of.skirt_size_z(), of.skirt_offset_x(), of.skirt_offset_z());
    const MoveExclusion skirt{site.x0, site.z0, site.x1, site.z1};
    prepare_move(unit, *ctx.terrain, ctx.sim->occupancy(), ctx.sim->move_bounds(unit.army()), place,
                 step, &skirt, {true, ctx.sim});
    return place;
}

} // namespace

void Unit::destroy_through_script(EntityRegistry& registry, lua_State* L) {
    const EntityId id = entity_id();
    call_lua_method(L, "Destroy");
    Entity* self = registry.find(id);
    if (self && !self->destroyed()) {
        registry.destroy(*this);
    }
}

// Moho's IAiCommandDispatchImpl hands the order to a CUnitSacrificeTask only
// for these targets; faf-re CUnitSacrificeTask.cpp for the task.
OrderStep Unit::order_sacrifice(UnitCommand& cmd, SimContext& ctx) {
    auto& registry = ctx.registry;
    auto* L = ctx.L;
    const auto give_up = [&] {
        end_approach(cmd);
        free_order_reservation(ctx.sim);
        command_queue_.pop_front();
        return OrderStep::Next;
    };
    if (!cmd.approached) {
        Unit* target = live_unit(registry, cmd.target_id);
        if (!target) {
            return give_up();
        }
        if (!target->is_being_built() && !sacrifice_upgrading(*target) &&
            target->health() >= target->max_health()) {
            Unit* focus =
                target->is_building() ? live_unit(registry, target->build_target_id()) : nullptr;
            if (!focus) {
                return give_up();
            }
            cmd.target_id = focus->entity_id();
        }
    }
    if (cmd.approached && !cmd.started && approach_update(ctx)) {
        return OrderStep::Hold;
    }
    Unit* target = live_unit(registry, cmd.target_id);
    if (!target || target->layer() == "Air" || target->is_dying()) {
        if (cmd.started) {
            sacrifice_order_ = 0;
            destroy_through_script(registry, L);
            return OrderStep::Gone;
        }
        return give_up();
    }
    if (!cmd.approached) {
        Unit* go_to = target;
        Unit* creator =
            target->is_being_built() ? live_unit(registry, target->creator_id()) : nullptr;
        static const CategoryName kFactory{"FACTORY"};
        if (creator && creator->has_category(kFactory)) {
            go_to = creator;
        } else if (sacrifice_upgrading(*target)) {
            if (Unit* next = live_unit(registry, target->build_target_id())) {
                cmd.target_id = next->entity_id();
                go_to = next;
            }
        }
        if (effective_speed() <= 0) {
            return give_up();
        }
        cmd.approached = true;
        Vector3 goal = approach_point(*this, go_to->position(), go_to->skirt_size_x() * 0.5f,
                                      go_to->skirt_size_z() * 0.5f);
        // CUnitSacrificeTask::Execute, whatever PrepareMove answers
        if (ctx.sim && ctx.terrain) {
            goal = place_beside(*this, *go_to, 1, ctx);
            reserve_for_order(cmd.command_id, goal, ctx.sim);
        }
        set_task_goal(goal, ctx);
        stage_orders();
        return OrderStep::Hold;
    }
    if (!cmd.started) {
        if (work_gap(*this, target->position(), footprint_extent(*target)) > max_build_distance_) {
            return give_up();
        }
        if (target->is_enhancing()) {
            const EconValue& asked = target->economy_ro().consumption_request.requested;
            if (target->is_paused() || std::max(asked.mass, asked.energy) <= 0.0f) {
                return give_up();
            }
        }
        cmd.started = true;
        cmd.sacrifice_wait = 9;
        sacrifice_order_ = cmd.command_id;
        call_lua_method_with_entity(L, "OnStartSacrifice", target);
        return OrderStep::Hold;
    }
    if (--cmd.sacrifice_wait > 0) {
        return OrderStep::Hold;
    }
    sacrifice_order_ = 0;
    donate_sacrifice(*target, L);
    call_lua_method_with_entity(L, "OnStopSacrifice", target);
    if (!order_step_ended()) {
        destroy_through_script(registry, L);
    }
    return OrderStep::Gone;
}

OrderStep Unit::order_teleport(UnitCommand& cmd, lua_State* L) {
    // Moho hands the teleport to the script: OnTeleportUnit(teleporter,
    // location, orientation) charges it (an economy event sized from
    // the blueprint's cost) and Warp()s the unit when it completes.
    // The order waits for the warp, so what is queued behind it waits
    // too; removed before, the script hears OnFailedTeleport. Only a
    // unit without the handler moves at once.
    if (!cmd.started) {
        cmd.started = true;
        const Vector3 to = cmd.target_pos;
        teleport_snap_ = snap_serial();
        teleporting_ = true;
        if (!call_on_teleport_unit(L, to)) {
            teleporting_ = false;
            set_position(to);
            note_snap();
            place_now();
            ground_speed_ = 0; // a warp leaves nothing to coast on (Unit::warp)
            command_queue_.pop_front();
            return OrderStep::Next;
        }
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        return OrderStep::Hold;
    }
    if (snap_serial() != teleport_snap_) {
        teleporting_ = false; // warped
        surface_collision_ = true;
        command_queue_.pop_front();
        return OrderStep::Next;
    }
    return OrderStep::Hold;
}

OrderStep Unit::order_ferry(UnitCommand& cmd, SimContext& ctx) {
    auto& registry = ctx.registry;
    // A ferry route (Moho's CUnitFerryTask): the leading Ferry orders,
    // which stay queued. The first is where it loads, at a beacon;
    // the last where it unloads; those between are waypoints, flown
    // out and back.
    const u32 order_id = cmd.command_id;
    const EntityId beacon_id = ferry_beacon(ctx, cmd);
    if (order_step_ended()) {
        return OrderStep::Gone;
    }
    if (!beacon_id || !still_heads(cmd, order_id)) {
        finish_order(cmd, order_id);
        abort_move(); // ~CUnitFerryTask
        return OrderStep::Next;
    }
    // CUnitFerryTask::CUnitFerryTask.
    if (beacon_id != ferry_for_) {
        ferry_phase_ = carries_live_cargo(*this, registry) ? FerryPhase::Out : FerryPhase::Load;
        ferry_index_ = 0;
        ferry_leg_set_ = false;
        ferry_for_ = beacon_id;
    }
    set_unit_state(UnitState::Ferrying, true);
    const Vector3 home = registry.find(beacon_id)->position();
    i32 route = 0;
    while (route < static_cast<i32>(command_queue_.size()) &&
           command_queue_[static_cast<size_t>(route)].type == CommandType::Ferry)
        ++route;
    const auto point = [&](i32 i) {
        return command_queue_[static_cast<size_t>(std::clamp(i, 0, route - 1))].target_pos;
    };
    // Its stop at the beacon is a move onto the land layer (Preparing,
    // ResumeFerryRoute).
    const auto to_beacon = [&] {
        return is_air_unit() ? !reach_land_goal(home, ctx) : ferry_fly(ctx, home);
    };

    if (ferry_phase_ == FerryPhase::Home) {
        if (ferry_fly(ctx, home)) {
            return OrderStep::Hold;
        }
        ferry_phase_ = FerryPhase::Load;
        cmd.task_wait = 0;
    }
    if (ferry_phase_ == FerryPhase::Loading) {
        // Its CUnitLoadUnits for the units waiting for it
        if (pickup_phase_ == PickupPhase::None) {
            // DoTask, on the load's first tick
            std::vector<Unit*> pickups;
            const std::vector<EntityId> requested =
                transport_cold_ ? std::exchange(transport_cold_->load_requested, {})
                                : std::vector<EntityId>{};
            for (const EntityId id : requested) {
                Unit* u = live_unit(registry, id);
                if (u && !u->is_dying() && !u->transport_id() && !u->parent_entity_id() &&
                    !u->has_unit_state(UnitState::WaitingForTransport) &&
                    !live_unit(registry, u->assigned_ferry())) {
                    pickups.push_back(u);
                }
            }
            if (!begin_pickup(pickups, false, ctx.L)) {
                return OrderStep::Gone;
            }
            if (!still_heads(cmd, order_id)) {
                finish_pickup(false, ctx.L);
                return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
            }
            for (const EntityId id : pickup_ids()) {
                Unit* u = live_unit(registry, id);
                if (!u || u->command_queue_.empty() ||
                    u->command_queue_.front().type != CommandType::WaitForFerry) {
                    continue;
                }
                u->command_queue_.front().assigned_id = entity_id();
                if (u->has_unit_state(UnitState::WaitForFerry) &&
                    !u->has_unit_state(UnitState::TransportLoading)) {
                    u->abort_move();
                }
            }
            if (pickup_ids().empty()) {
                finish_pickup(false, ctx.L);
                if (order_step_ended()) {
                    return OrderStep::Gone;
                }
                ferry_phase_ = FerryPhase::Load;
                return OrderStep::Hold;
            }
        }
        switch (pickup_step(ctx)) {
        case PickupStep::Running: return OrderStep::Hold;
        case PickupStep::Gone: return OrderStep::Gone;
        case PickupStep::Done: break;
        }
        if (!still_heads(cmd, order_id)) {
            return OrderStep::Next;
        }
        ferry_phase_ = FerryPhase::Load;
        cmd.task_wait = 0;
    }
    if (ferry_phase_ == FerryPhase::Load) {
        // CUnitFerryTask's Preparing; its move to the beacon runs over it
        const bool going = ferry_leg_set_ && to_beacon();
        if (!going) {
            ferry_leg_set_ = false;
        }
        if (cmd.task_wait > 0) {
            --cmd.task_wait;
        }
        if (going || cmd.task_wait > 0) {
            return OrderStep::Hold;
        }
        const std::vector<EntityId> waiting = ferry_waiting(beacon_id, ctx);
        if (!waiting.empty()) {
            // CUnitLoadUnits' constructor
            set_unit_state(UnitState::TransportLoading, true);
            call_lua_method(ctx.L, "OnStartTransportLoading");
            if (order_step_ended() || dying_) {
                return OrderStep::Gone;
            }
            if (!still_heads(cmd, order_id)) {
                finish_pickup(false, ctx.L);
                return order_step_ended() ? OrderStep::Gone : OrderStep::Next;
            }
            ensure_transport_cold().load_requested = waiting;
            ferry_phase_ = FerryPhase::Loading;
            return OrderStep::Hold;
        }
        if (!carries_live_cargo(*this, registry)) {
            if (is_air_unit() && layer_enum() == UnitLayer::Air) {
                ferry_leg_set_ = true;
                to_beacon();
            }
            cmd.task_wait = kTaskRetryTicks;
            return OrderStep::Hold;
        }
        end_land_goal(ctx.sim, true);
        ferry_phase_ = FerryPhase::Out;
        ferry_index_ = 1;
        ferry_leg_set_ = false;
        return OrderStep::Hold;
    }
    if (ferry_phase_ == FerryPhase::Out) {
        // Out along the waypoints, then to the drop-off.
        if (ferry_index_ < route - 1) {
            if (!ferry_fly(ctx, point(ferry_index_), true)) {
                ++ferry_index_;
            }
            return OrderStep::Hold;
        }
        ferry_phase_ = carries_live_cargo(*this, registry) ? FerryPhase::Unload : FerryPhase::Back;
    }
    if (ferry_phase_ == FerryPhase::Unload) {
        const Vector3 drop = point(route - 1);
        if (is_air_unit()) {
            // Its unload (IssueUnloadAtRoutePoint) is a CUnitUnloadUnits.
            if (!reach_land_goal(drop, ctx)) {
                return OrderStep::Hold;
            }
        } else {
            constexpr f32 unload_range = 5.0f;
            const f32 udx = drop.x - position().x;
            const f32 udz = drop.z - position().z;
            if (udx * udx + udz * udz > unload_range * unload_range) {
                ferry_fly(ctx, drop);
                return OrderStep::Hold;
            }
            abort_move();
        }
        ferry_leg_set_ = false;
        if (!unload_step(ctx, {})) {
            return OrderStep::Hold;
        }
        if (order_step_ended()) {
            return OrderStep::Gone;
        }
        end_land_goal(ctx.sim, true);
        ferry_phase_ = FerryPhase::Back;
        ferry_index_ = route - 1;
        return OrderStep::Hold;
    }
    // Back along the waypoints, then to the beacon to load again.
    if (ferry_index_ > 1) {
        if (!ferry_fly(ctx, point(ferry_index_ - 1), true)) {
            --ferry_index_;
        }
        return OrderStep::Hold;
    }
    // ResumeFerryRoute
    ferry_phase_ = FerryPhase::Load;
    ferry_index_ = 0;
    cmd.task_wait = 0;
    const f32 hx = position().x - home.x;
    const f32 hz = position().z - home.z;
    if (layer_enum() == UnitLayer::Land &&
        !(std::sqrt(hx * hx + hz * hz) > start_turn_distance())) {
        return OrderStep::Hold;
    }
    if (ferry_waiting(beacon_id, ctx).empty()) {
        ferry_leg_set_ = true;
        to_beacon();
    } else {
        ferry_phase_ = FerryPhase::Home;
        ferry_leg_set_ = false;
        ferry_fly(ctx, home);
    }
    return OrderStep::Hold;
}

std::vector<EntityId> Unit::ferry_waiting(EntityId beacon_id, SimContext& ctx) {
    // CUnitFerryTask::FilterTransportableUnits
    static const CategoryName kLand{"LAND"};
    static const CategoryName kCommand{"COMMAND"};
    static const CategoryName kCanTransportCommander{"CANTRANSPORTCOMMANDER"};
    std::vector<EntityId> waiting;
    ctx.registry.for_each_army_unit(army(), [&](Unit& u) {
        if (u.destroyed() || u.is_dying() || u.is_being_built() || !u.has_category(kLand) ||
            !u.has_unit_state(UnitState::WaitForFerry) ||
            live_unit(ctx.registry, u.assigned_ferry()) ||
            u.has_unit_state(UnitState::WaitingForTransport) || u.transport_id()) {
            return;
        }
        if (u.has_category(kCommand) && !has_category(kCanTransportCommander)) {
            return;
        }
        if (!transport_can_carry(u) || !transport_has_space_for(u)) {
            return;
        }
        if (u.command_queue_.empty() || u.command_queue_.front().beacon_id != beacon_id) {
            return;
        }
        waiting.push_back(u.entity_id());
    });
    return waiting;
}

OrderStep Unit::order_wait_for_ferry(UnitCommand& cmd, SimContext& ctx) {
    // CUnitWaitForFerryTask runs once the move or the call over it is over, and at its looks
    if (cmd.goal_prepared && !cmd.approached) {
        approach_update(ctx);
        if (navigator_.busy()) {
            return OrderStep::Hold;
        }
    } else if (cmd.engaged && cmd.assigned_id) {
        return order_call_transport(cmd, ctx);
    } else if (cmd.task_wait > 0) {
        --cmd.task_wait;
        if (cmd.task_wait > 0) {
            return OrderStep::Hold;
        }
    }
    // The beacon it was given, whatever its order is dragged to (mFerryUnit)
    const Entity* beacon = ctx.registry.find(cmd.beacon_id);
    if (!beacon || beacon->destroyed()) {
        end_ferry_wait();
        return OrderStep::Next;
    }
    if (!cmd.goal_prepared) {
        // Preparing
        cmd.goal_prepared = true;
        cmd.prepared_goal = beacon->position();
        if (ctx.sim && ctx.terrain && beacon->is_unit()) {
            cmd.prepared_goal = place_beside(*this, static_cast<const Unit&>(*beacon), 0, ctx);
            reserve_for_order(cmd.command_id, cmd.prepared_goal, ctx.sim);
        }
        set_task_goal(cmd.prepared_goal, ctx);
        stage_orders();
        approach_update(ctx);
        return OrderStep::Hold;
    }
    if (!cmd.approached) {
        // Waiting
        free_order_reservation(ctx.sim);
        cmd.approached = true;
    }
    if (!cmd.engaged) {
        // Starting
        static const CategoryName kTransportation{"TRANSPORTATION"};
        const Unit* ferry = live_unit(ctx.registry, cmd.assigned_id);
        if (!ferry || !ferry->has_category(kTransportation) || transport_id_) {
            cmd.task_wait = kTaskRetryTicks;
            return OrderStep::Hold;
        }
        // NewCallTransportCommand: CUnitCallTransport's constructor starts a waiting unit's call
        // at its Waiting state
        cmd.engaged = true;
        cmd.prepared = true;
        cmd.task_wait = 0;
        set_unit_state(UnitState::TransportLoading, true);
        return OrderStep::Hold;
    }
    // Processing
    if (transport_id_) {
        cmd.task_wait = kTaskRetryTicks;
        return OrderStep::Hold;
    }
    end_ferry_wait();
    return OrderStep::Next;
}

void Unit::tick_carried_wait(EntityRegistry& registry) {
    if (command_queue_.empty() || command_queue_.front().type != CommandType::WaitForFerry) {
        return;
    }
    UnitCommand& wait = command_queue_.front();
    if (!wait.engaged || wait.assigned_id) {
        return;
    }
    --wait.task_wait;
    if (wait.task_wait > 0) {
        return;
    }
    wait.task_wait = kTaskRetryTicks;
    const Entity* beacon = registry.find(wait.beacon_id);
    if (!beacon || beacon->destroyed()) {
        end_ferry_wait();
    }
}

void Unit::end_ferry_wait() {
    // ~CUnitWaitForFerryTask
    set_unit_state(UnitState::WaitForFerry, false);
    set_focus_entity_id(EntityId());
    command_queue_.pop_front();
}

} // namespace osc::sim
