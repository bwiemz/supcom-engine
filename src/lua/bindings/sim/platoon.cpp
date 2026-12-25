// Platoons: moho.platoon_methods (orders, targeting and threat).
// Split out of moho_bindings.cpp by class (M191 step 2); what the files
// share is declared in lua/moho_bindings_internal.hpp.

#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/arg_count.hpp"
#include "lua/lua_stubs.hpp"
#include "core/dmath.hpp"
#include "sim/blueprint_categories.hpp"
#include "lua/category_utils.hpp"
#include "lua/enum_args.hpp"
#include "video/video_decoder.hpp"
#include "map/scmap_parser.hpp"
#include "lua/factory_queue.hpp"
#include "lua/order_helpers.hpp"
#include "lua/lua_state.hpp"
#include "lua/sim_bindings.hpp"
#include "sim/army_brain.hpp"
#include "sim/build_placement.hpp"
#include "sim/bone_data.hpp"
#include "sim/collision.hpp"
#include "sim/entity.hpp"
#include "sim/entity_registry.hpp"
#include "sim/ieffect.hpp"
#include "sim/manipulator.hpp"
#include "core/test_status.hpp"
#include "sim/category_expr.hpp"
#include "sim/prop.hpp"
#include "sim/prop_script.hpp"
#include "sim/sim_state.hpp"
#include "sim/collision_beam.hpp"
#include "sim/projectile_script.hpp"
#include "sim/thread_manager.hpp"
#include "sim/unit.hpp"
#include "sim/navigator.hpp"
#include "sim/platoon.hpp"
#include "sim/projectile.hpp"
#include "sim/shield.hpp"
#include "sim/unit_command.hpp"
#include "map/pathfinder.hpp"
#include "map/pathfinding_grid.hpp"
#include "sim/weapon.hpp"
#include "blueprints/blueprint_store.hpp"
#include "audio/sound_manager.hpp"
#include "ui/ui_control.hpp"
#include "ui/world_view.hpp"
#include "ui/font_metrics_provider.hpp"
#include "ui/keymap.hpp"
#include "ui/wld_ui_provider.hpp"
#include "sim/sim_callback_queue.hpp"
#include "map/terrain.hpp"
#include "vfs/virtual_file_system.hpp"
#include "core/front_end_data.hpp"
#include "core/game_state.hpp"
#include "core/localization.hpp"
#include "core/preferences.hpp"
#include "lua/beat_system.hpp"
#include "lua/mp_net_state.hpp"
#include "lua/sim_sync.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <vector>
#include <spdlog/spdlog.h>
#include <lua.h>
#include <lauxlib.h>

#include <utility>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace osc::lua {

// ====================================================================
// Platoon instance methods
// ====================================================================

static int platoon_GetPlatoonUnits(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    lua_newtable(L);
    if (!platoon || !sim) return 1;

    int result = lua_gettop(L);
    int idx = 1;
    for (sim::EntityId id : platoon->unit_ids()) {
        auto* e = sim->entity_registry().find(id);
        if (e && !e->destroyed() && e->lua_table_ref() >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, e->lua_table_ref());
            lua_rawseti(L, result, idx++);
        }
    }
    return 1;
}

/// platoon:GetFactionIndex() — the owning army's faction index, as the
/// brain reports it (retail platoon.lua AI threads call it).
static int platoon_GetFactionIndex(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    auto* brain = (platoon && sim) ? sim->get_army(platoon->army_index()) : nullptr;
    lua_pushnumber(L, brain ? brain->faction() : 1);
    return 1;
}

/// Count live platoon units matching the category at stack index 2; with
/// `around`, only those within radius (index 4) of position (index 3).
static int platoon_count_matching(lua_State* L, bool around) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim || !is_category_arg(L, 2)) {
        lua_pushnumber(L, 0);
        return 1;
    }
    f32 cx = 0, cz = 0, radius_sq = 0;
    if (around) {
        if (!lua_istable(L, 3)) { lua_pushnumber(L, 0); return 1; }
        lua_rawgeti(L, 3, 1);
        cx = static_cast<f32>(lua_tonumber(L, -1));
        lua_rawgeti(L, 3, 3);
        cz = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 2);
        const f32 r = static_cast<f32>(luaL_optnumber(L, 4, 0));
        radius_sq = r * r;
    }
    int count = 0;
    const CategoryMatcher category(L, 2);
    for (sim::EntityId id : platoon->unit_ids()) {
        auto* e = sim->entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit()) continue;
        auto* unit = static_cast<sim::Unit*>(e);
        if (!category.matches(unit->category_bits())) continue;
        if (around) {
            const f32 dx = unit->position().x - cx;
            const f32 dz = unit->position().z - cz;
            if (dx * dx + dz * dz > radius_sq) continue;
        }
        ++count;
    }
    lua_pushnumber(L, count);
    return 1;
}

/// platoon:GetSquadPosition(squad) — mean position of the squad's live units
/// (nil if it has none).
static int platoon_GetSquadPosition(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    const std::string_view squad =
        lua_type(L, 2) == LUA_TSTRING ? std::string_view(lua_tostring(L, 2)) : std::string_view{};
    const int target_class = squad.empty() ? -2 : sim::Platoon::squad_class(squad);
    sim::Vector3 sum{0, 0, 0};
    int n = 0;
    if (platoon && sim) {
        for (sim::EntityId id : platoon->unit_ids()) {
            if (!squad.empty() && !platoon->in_squad_precomputed(id, target_class, squad)) continue;
            auto* e = sim->entity_registry().find(id);
            if (!e || e->destroyed()) continue;
            sum.x += e->position().x;
            sum.y += e->position().y;
            sum.z += e->position().z;
            ++n;
        }
    }
    if (n == 0) {
        lua_pushnil(L);
        return 1;
    }
    push_vector3(L, {sum.x / n, sum.y / n, sum.z / n});
    return 1;
}

/// platoon:CanAttackTarget(squad, target) — can any unit of the squad (all
/// squads if squad is nil) fire on the target's layer?
static int platoon_CanAttackTarget(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    auto* target = check_entity(L, 3);
    bool can = false;
    if (platoon && sim && target && !target->destroyed() && target->is_unit()) {
        const std::string_view squad = lua_type(L, 2) == LUA_TSTRING
                                           ? std::string_view(lua_tostring(L, 2))
                                           : std::string_view{};
        const int target_class = squad.empty() ? -2 : sim::Platoon::squad_class(squad);
        const u8 target_bit =
            sim::layer_to_bit(static_cast<sim::Unit*>(target)->layer());
        for (sim::EntityId id : platoon->unit_ids()) {
            if (!squad.empty() && !platoon->in_squad_precomputed(id, target_class, squad)) continue;
            auto* e = sim->entity_registry().find(id);
            if (!e || e->destroyed() || !e->is_unit()) continue;
            for (const auto& w : static_cast<sim::Unit*>(e)->weapons()) {
                if (w->enabled && !w->fire_on_death &&
                    (w->fire_target_layer_caps & target_bit) != 0) {
                    can = true;
                    break;
                }
            }
            if (can) break;
        }
    }
    lua_pushboolean(L, can ? 1 : 0);
    return 1;
}

/// platoon:PlatoonCategoryCount(category)
static int platoon_PlatoonCategoryCount(lua_State* L) {
    return platoon_count_matching(L, /*around=*/false);
}

/// platoon:PlatoonCategoryCountAroundPosition(category, position, radius)
static int platoon_PlatoonCategoryCountAroundPosition(lua_State* L) {
    return platoon_count_matching(L, /*around=*/true);
}

static int platoon_GetSquadUnits(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    lua_newtable(L);
    if (!platoon || !sim) return 1;

    const std::string_view squad =
        lua_isstring(L, 2) ? std::string_view(lua_tostring(L, 2)) : std::string_view{};
    const int target_class = squad.empty() ? -2 : sim::Platoon::squad_class(squad);
    int result = lua_gettop(L);
    int idx = 1;
    for (sim::EntityId id : platoon->unit_ids()) {
        if (!squad.empty() && !platoon->in_squad_precomputed(id, target_class, squad)) continue;
        auto* e = sim->entity_registry().find(id);
        if (!e || e->destroyed() || e->lua_table_ref() < 0) continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX, e->lua_table_ref());
        lua_rawseti(L, result, idx++);
    }
    return 1;
}

static int platoon_GetPlatoonPosition(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) { lua_pushnil(L); return 1; }

    const auto pos = platoon->try_get_position(sim->entity_registry());
    if (!pos) {
        lua_pushnil(L);
        return 1;
    }

    push_vector3(L, *pos);
    return 1;
}

static int platoon_GetBrain(lua_State* L) {
    // A platoon being destroyed still has its brain: its OnDestroy hands
    // it to the destroy callbacks (platoon.lua's DoDestroyCallbacks), as
    // Moho's does. Afterwards the handle holds no object.
    void* raw = osc_rawget_cobject(L, 1);
    auto* platoon = sim::Platoon::is_live_instance(raw) ? static_cast<sim::Platoon*>(raw) : nullptr;
    auto* sim = get_sim(L);
    if (!platoon || !sim) { lua_pushnil(L); return 1; }

    auto* brain = sim->get_army(platoon->army_index());
    if (!brain || brain->lua_table_ref() < 0) { lua_pushnil(L); return 1; }

    lua_rawgeti(L, LUA_REGISTRYINDEX, brain->lua_table_ref());
    return 1;
}

static int platoon_UniquelyNamePlatoon(lua_State* L) {
    auto* platoon = check_platoon(L);
    if (platoon && lua_isstring(L, 2)) platoon->set_unique_name(lua_tostring(L, 2));
    return 0;
}

// platoon:DisbandOnIdle(): the army destroys it once its squads are idle,
// its units back in the pool (Moho's CleanUpPlatoons).
static int platoon_DisbandOnIdle(lua_State* L) {
    if (auto* platoon = check_platoon(L)) platoon->set_disband_on_idle();
    return 0;
}

/// The platoon's units an order goes to, as Moho's CPlatoon orders pick
/// them (faf-re CPlatoon::MoveToLocation, AttackTarget, Stop).
static std::vector<sim::EntityId> order_units(lua_State* L, const sim::SimState& sim,
                                              const sim::Platoon& platoon, int squad_arg, int first,
                                              int last, bool whole_in_formation) {
    int only = -1;
    if (lua_gettop(L) >= squad_arg) {
        const char* name = lua_tostring(L, squad_arg);
        if (!name) {
            luaL_typerror(L, squad_arg, "string");
            return {};
        }
        only = sim::Platoon::squad_class(name);
        if (only < 0) {
            luaL_error(L, "Invalid enum value %s", name);
        }
    }
    const bool whole = whole_in_formation && !platoon.formation_override().empty();
    std::vector<sim::EntityId> ids;
    for (sim::EntityId id : platoon.unit_ids()) {
        const auto* e = sim.entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        const int c = platoon.unit_squad_class(id);
        const bool taken = only < 0 ? c >= 1 && c <= last : c == only && c >= first && c <= last;
        if (whole || taken) {
            ids.push_back(id);
        }
    }
    return ids;
}

static int platoon_Stop(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) return 0;

    const std::vector<sim::EntityId> ids = order_units(L, *sim, *platoon, 2, 0, 5, false);
    sim::SimContext ctx = sim->sim_context();
    ctx.L = L;
    for (sim::EntityId id : ids) {
        auto* e = sim->entity_registry().find(id);
        if (e && !e->destroyed() && e->is_unit()) {
            // CSquad::Stop clears the queue as IssueClearCommands does
            static_cast<sim::Unit*>(e)->clear_commands(ctx, sim::CommandType::Stop);
        }
    }
    return 0;
}

/// Whether `name` asks for no formation (retail passes these for a squad
/// that moves loose).
static bool no_formation(const std::string& name) {
    return name.empty() || name == "NoFormation" || name == "None" || name == "none";
}

// platoon:MoveToLocation(position, useTransports[, squad]),
// AggressiveMoveToLocation(position[, squad]), Patrol(position[, squad]) and
// MoveToTarget(unit, useTransports[, squad]): an order for each squad in the
// formation it was assigned, or one for the whole platoon in its override (M204),
// queued after the units' own (retail's AI queues one per waypoint of the route
// it chose, after a Stop). Returns the list of them.
static int platoon_order_to(lua_State* L, sim::CommandType type, int squad_arg) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim || !lua_istable(L, 2)) {
        lua_pushnil(L);
        return 1;
    }

    sim::Vector3 pos{};
    if (const auto* target = check_entity(L, 2)) {
        pos = target->position(); // MoveToTarget(unit)
    } else {
        for (int i = 1; i <= 3; ++i) {
            lua_rawgeti(L, 2, i);
            const auto v = lua_isnumber(L, -1) ? static_cast<f32>(lua_tonumber(L, -1)) : 0.0f;
            lua_pop(L, 1);
            (i == 1 ? pos.x : i == 2 ? pos.y : pos.z) = v;
        }
    }

    sim::UnitCommand cmd;
    cmd.type = type;
    cmd.target_pos = pos;

    const bool whole = !platoon->formation_override().empty();
    std::map<int, std::vector<sim::EntityId>> groups;
    for (const sim::EntityId id : order_units(L, *sim, *platoon, squad_arg, 1, 5, true)) {
        groups[whole ? 0 : platoon->unit_squad_class(id)].push_back(id);
    }
    lua_newtable(L);
    int issued = 0;
    for (const auto& [squad, ids] : groups) {
        sim::UnitCommand order = cmd;
        order.formation = platoon->unit_formation(ids.front());
        if (no_formation(order.formation)) {
            order.formation.clear();
        }
        if (const u32 id = sim->route_command(ids, order, false)) {
            lua_pushdouble(L, id);
            lua_rawseti(L, -2, ++issued);
        }
    }
    return 1;
}

static int platoon_MoveToLocation(lua_State* L) {
    return platoon_order_to(L, sim::CommandType::Move, 4);
}
static int platoon_AggressiveMoveToLocation(lua_State* L) {
    return platoon_order_to(L, sim::CommandType::AggressiveMove, 3);
}

static int platoon_Patrol(lua_State* L) {
    return platoon_order_to(L, sim::CommandType::Patrol, 3);
}

static int platoon_AttackTarget(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) { lua_pushnil(L); return 1; }

    // Extract target entity from arg 2
    auto* target = check_entity(L, 2);
    if (!target || target->destroyed()) { lua_pushnil(L); return 1; }

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Attack;
    cmd.target_id = target->entity_id();
    cmd.target_pos = target->position();
    sim->pick_target_point(cmd);

    for (sim::EntityId id : order_units(L, *sim, *platoon, 3, 1, 2, true)) {
        if (cmd.serial == 0) {
            sim->number_command(cmd);
        }
        static_cast<sim::Unit*>(sim->entity_registry().find(id))->push_command(cmd, false);
    }
    lua_pushdouble(L, cmd.command_id);
    return 1;
}

static int platoon_GuardTarget(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) { lua_pushnil(L); return 1; }

    auto* target = check_entity(L, 2);
    if (!target || target->destroyed()) { lua_pushnil(L); return 1; }

    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::Guard;
    cmd.target_id = target->entity_id();
    sim->pick_target_point(cmd);

    bool queued = false;
    for (sim::EntityId id : order_units(L, *sim, *platoon, 3, 1, 2, true)) {
        auto* u = static_cast<sim::Unit*>(sim->entity_registry().find(id));
        if (!sim->takes_command(*u, cmd)) continue;
        if (cmd.serial == 0) {
            sim->number_command(cmd);
        }
        u->push_command(cmd, false);
        queued = true;
    }
    // The command, or nil when none of its units took it (as Issue*).
    if (queued) {
        lua_pushdouble(L, cmd.command_id);
    } else {
        lua_pushnil(L);
    }
    return 1;
}

static int platoon_ForkThread(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim) { lua_pushnil(L); return 1; }
    // Stack: [1]=self, [2]=fn, [3..n]=extra args
    // fork_thread expects: [1]=fn, [2..n]=args
    // Swap: move fn to pos 1, self becomes first arg
    if (lua_gettop(L) < 2 || !lua_isfunction(L, 2)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushvalue(L, 2); // copy fn to top
    lua_remove(L, 2);    // remove fn from pos 2
    lua_insert(L, 1);    // move fn from top to pos 1
    // Stack is now: [1]=fn, [2]=self, [3..n]=extra args
    return sim->thread_manager().fork_thread(L);
}

// platoon:SetAIPlan(planName)
static int platoon_SetAIPlan(lua_State* L) {
    auto* platoon = check_platoon(L);
    if (!platoon) return 0;

    const char* plan = lua_isstring(L, 2) ? lua_tostring(L, 2) : "";
    platoon->set_plan_name(plan);

    // Also set PlanName on the Lua table for FA compatibility
    if (lua_istable(L, 1)) {
        lua_pushstring(L, "PlanName");
        lua_pushstring(L, plan);
        lua_rawset(L, 1);
    }
    return 0;
}

// platoon:GetPlan() → plan name string or nil
static int platoon_GetPlan(lua_State* L) {
    auto* platoon = check_platoon(L);
    if (!platoon) {
        lua_pushnil(L);
        return 1;
    }

    // Try C++ first
    if (!platoon->plan_name().empty()) {
        lua_pushstring(L, platoon->plan_name().c_str());
        return 1;
    }

    // Fallback: check Lua table PlanName field
    if (lua_istable(L, 1)) {
        lua_pushstring(L, "PlanName");
        lua_rawget(L, 1);
        if (lua_isstring(L, -1)) return 1;
        lua_pop(L, 1);
    }

    lua_pushnil(L);
    return 1;
}

static int platoon_Destroy(lua_State* L) {
    auto* platoon = check_platoon(L);
    if (!platoon) return 0;

    auto* sim = get_sim(L);

    // Clear PlatoonHandle on all member units (same as DisbandPlatoon)
    if (sim) {
        for (sim::EntityId id : platoon->unit_ids()) {
            auto* e = sim->entity_registry().find(id);
            if (e && !e->destroyed() && e->lua_table_ref() >= 0) {
                lua_rawgeti(L, LUA_REGISTRYINDEX, e->lua_table_ref());
                lua_pushstring(L, "PlatoonHandle");
                lua_pushnil(L);
                lua_rawset(L, -3);
                lua_pop(L, 1);
            }
        }
    }

    // Call OnDestroy if exists
    if (platoon->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, platoon->lua_table_ref());
        int ptbl = lua_gettop(L);
        lua_pushstring(L, "OnDestroy");
        lua_gettable(L, ptbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, ptbl);
            if (lua_pcall(L, 1, 0, 0) != 0) {
                spdlog::warn("Platoon OnDestroy error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }

    // Null out _c_object
    if (lua_istable(L, 1)) {
        lua_pushstring(L, "_c_object");
        lua_pushnil(L);
        lua_rawset(L, 1);
    }

    // Unref
    if (platoon->lua_table_ref() >= 0) {
        luaL_unref(L, LUA_REGISTRYINDEX, platoon->lua_table_ref());
        platoon->set_lua_table_ref(-2);
    }

    platoon->mark_destroyed();
    return 0;
}

// ====================================================================
// Platoon targeting / threat methods
// ====================================================================

/// How `army` stands to `other`, as Moho's EAlliance numbers it: its own and
/// its allies' Ally (1), an enemy's Enemy (2), anyone else's Neutral (0).
static int alliance_with(const sim::SimState& sim, i32 army, i32 other) {
    if (other == army || sim.is_ally(army, other)) return 1;
    return sim.is_enemy(army, other) ? 2 : 0;
}

// platoon:FindClosestUnit(squad, allyStatus, isUnit, category)
// Returns closest matching unit Lua table, or nil.
static int platoon_FindClosestUnit(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) { lua_pushnil(L); return 1; }

    // arg 2 = squad (string, currently unused for position — we use platoon center)
    // arg 3 = allyStatus ("Enemy", "Ally", etc.)
    // The alliance asked for, as SCR_GetEnum reads it: any case, its prefix
    // optional (retail's AI asks for 'enemy').
    const char* ally_status = lua_isstring(L, 3) ? lua_tostring(L, 3) : "Enemy";
    const int alliance = parse_enum(ally_status, "ALLIANCE_", kAllianceNames);
    if (alliance < 0) return luaL_error(L, "Invalid enum value %s", ally_status);
    // arg 4 = isUnit (boolean, ignored — we only have units)
    // arg 5 = category (Lua table)
    int cat_idx = is_category_arg(L, 5) ? 5 : 0;
    const std::optional<osc::lua::CategoryMatcher> category =
        cat_idx > 0 ? std::optional<osc::lua::CategoryMatcher>(std::in_place, L, cat_idx)
                    : std::nullopt;

    // Get platoon center
    auto center = platoon->get_position(sim->entity_registry());

    // Find the brain for this platoon's army
    auto* brain = sim->get_army(platoon->army_index());
    if (!brain) { lua_pushnil(L); return 1; }
    i32 my_army = brain->index();

    // Precompute matching army bitmask once (and whether armies >= kTargetArmySlots can match).
    u32 army_mask = 0;
    const size_t army_count = sim->army_count();
    const size_t indexed_n = std::min<size_t>(army_count, sim::EntityRegistry::kTargetArmySlots);
    for (size_t a = 0; a < indexed_n; ++a) {
        if (alliance_with(*sim, my_army, static_cast<i32>(a)) == alliance) {
            army_mask |= u32{1} << static_cast<u32>(a);
        }
    }
    if (alliance == 0 && indexed_n < sim::EntityRegistry::kTargetArmySlots) {
        for (size_t a = indexed_n; a < sim::EntityRegistry::kTargetArmySlots; ++a) {
            if (static_cast<i32>(a) != my_army) {
                army_mask |= u32{1} << static_cast<u32>(a);
            }
        }
    }
    bool include_overflow = (army_count > sim::EntityRegistry::kTargetArmySlots) || (alliance == 0);

    f32 best_dist = 1e30f;
    u64 best_seq = ~u64{0};
    sim::Entity* best = nullptr;

    f32 prev_r2 = -1.0f;
    const auto consider = [&](const sim::Unit& unit) -> bool {
        if (unit.destroyed()) return true;
        const f32 dx = unit.position().x - center.x;
        const f32 dz = unit.position().z - center.z;
        const f32 dist = dx * dx + dz * dz;
        if (dist <= prev_r2 || dist > best_dist) return true;
        if (static_cast<size_t>(unit.army()) >= sim::EntityRegistry::kTargetArmySlots &&
            alliance_with(*sim, my_army, unit.army()) != alliance) {
            return true;
        }
        if (category && !category->matches(unit.category_bits())) return true;
        if (dist < best_dist || unit.registry_seq() < best_seq) {
            best_dist = dist;
            best_seq = unit.registry_seq();
            best = const_cast<sim::Unit*>(&unit);
        }
        return true;
    };

    // Expanding-radius search on the per-army spatial target grid; guaranteed exact because
    // once best_dist <= r*r (and exact ties break by registration seq), no unit outside r can win.
    const f32 radii[] = {64.0f, 256.0f, 1e6f};
    for (const f32 r : radii) {
        sim->entity_registry().for_each_unit_in_radius_for_armies(center.x, center.z, r, army_mask,
                                                                  include_overflow, consider);
        if (best && best_dist <= r * r) break;
        prev_r2 = r * r;
    }

    if (best && best->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, best->lua_table_ref());
    } else {
        lua_pushnil(L);
    }
    return 1;
}

// platoon:FindPrioritizedUnit(squad, allyStatus, isUnit, pos, radius)
// Like FindClosestUnit but centered on given position within radius.
static int platoon_FindPrioritizedUnit(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) { lua_pushnil(L); return 1; }

    // The alliance asked for, as SCR_GetEnum reads it: any case, its prefix
    // optional (retail's AI asks for 'enemy').
    const char* ally_status = lua_isstring(L, 3) ? lua_tostring(L, 3) : "Enemy";
    const int alliance = parse_enum(ally_status, "ALLIANCE_", kAllianceNames);
    if (alliance < 0) return luaL_error(L, "Invalid enum value %s", ally_status);
    // arg 4 = isUnit (ignored)

    // arg 5 = position table
    f32 px = 0, pz = 0;
    if (lua_istable(L, 5)) {
        lua_rawgeti(L, 5, 1);
        px = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 5, 3);
        pz = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }

    // arg 6 = radius
    f32 radius = lua_isnumber(L, 6) ? static_cast<f32>(lua_tonumber(L, 6)) : 512.0f;

    auto* brain = sim->get_army(platoon->army_index());
    if (!brain) { lua_pushnil(L); return 1; }
    i32 my_army = brain->index();

    u32 army_mask = 0;
    const size_t army_count = sim->army_count();
    const size_t indexed_n = std::min<size_t>(army_count, sim::EntityRegistry::kTargetArmySlots);
    for (size_t a = 0; a < indexed_n; ++a) {
        if (alliance_with(*sim, my_army, static_cast<i32>(a)) == alliance) {
            army_mask |= u32{1} << static_cast<u32>(a);
        }
    }
    if (alliance == 0 && indexed_n < sim::EntityRegistry::kTargetArmySlots) {
        for (size_t a = indexed_n; a < sim::EntityRegistry::kTargetArmySlots; ++a) {
            if (static_cast<i32>(a) != my_army) {
                army_mask |= u32{1} << static_cast<u32>(a);
            }
        }
    }
    const bool include_overflow =
        (army_count > sim::EntityRegistry::kTargetArmySlots) || (alliance == 0);

    // arg 2 = squad name (used to pick its prioritized target list)
    const int squad_cls = lua_isstring(L, 2) ? sim::Platoon::squad_class(lua_tostring(L, 2)) : 0;
    int prio_ref = platoon->priority_targets_ref(squad_cls);
    if (prio_ref < 0 && squad_cls != 0) {
        prio_ref = platoon->priority_targets_ref(0);
    }

    std::vector<osc::lua::CategoryMatcher> priorities;
    if (prio_ref >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, prio_ref);
        if (lua_istable(L, -1)) {
            const int tbl_idx = lua_gettop(L);
            const int n = luaL_getn(L, tbl_idx);
            priorities.reserve(static_cast<size_t>(std::max(0, n)));
            for (int k = 1; k <= n; ++k) {
                lua_rawgeti(L, tbl_idx, k);
                if (is_category_arg(L, -1)) {
                    priorities.emplace_back(L, lua_gettop(L));
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }

    size_t best_prio = priorities.size();
    f32 best_dist = 1e30f;
    sim::Entity* best = nullptr;

    if (radius >= 0.0f) {
        sim->entity_registry().for_each_unit_in_radius_for_armies(
            px, pz, radius, army_mask, include_overflow, [&](const sim::Unit& unit) {
                if (unit.destroyed()) return true;
                if (static_cast<size_t>(unit.army()) >= sim::EntityRegistry::kTargetArmySlots &&
                    alliance_with(*sim, my_army, unit.army()) != alliance) {
                    return true;
                }
                size_t prio = 0;
                if (!priorities.empty()) {
                    const size_t limit = std::min(priorities.size(), best_prio + 1);
                    size_t matched = priorities.size();
                    for (size_t k = 0; k < limit; ++k) {
                        if (priorities[k].matches(unit.category_bits())) {
                            matched = k;
                            break;
                        }
                    }
                    if (matched >= priorities.size() || matched > best_prio) return true;
                    prio = matched;
                }
                const f32 dx = unit.position().x - px;
                const f32 dz = unit.position().z - pz;
                const f32 dist = dx * dx + dz * dz;
                if (prio < best_prio || !best || dist < best_dist ||
                    (dist == best_dist && unit.entity_id() < best->entity_id())) {
                    best_prio = prio;
                    best_dist = dist;
                    best = const_cast<sim::Unit*>(&unit);
                }
                return true;
            });
    }

    if (best && best->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, best->lua_table_ref());
    } else {
        lua_pushnil(L);
    }
    return 1;
}

// platoon:IsCommandsActive(commands): whether any of the commands, a list or
// one, still exists, as Moho's cfunc_CPlatoonIsCommandsActiveL asks of each.
static int platoon_IsCommandsActive(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 2) {
        return arg_count_error(L, "CPlatoon:IsCommandsActive()", 2, n);
    }
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) {
        lua_pushboolean(L, 0);
        return 1;
    }
    const auto alive = [&](int index) {
        if (lua_type(L, index) != LUA_TNUMBER) {
            return false;
        }
        const lua_Number id = lua_tonumber(L, index);
        return id >= 1 && id <= 4294967295.0 && sim->command_alive(static_cast<u32>(id));
    };
    bool active = alive(2);
    if (lua_istable(L, 2)) {
        const int count = luaL_getn(L, 2);
        for (int i = 1; i <= count && !active; ++i) {
            lua_rawgeti(L, 2, i);
            active = alive(lua_gettop(L));
            lua_pop(L, 1);
        }
    }
    lua_pushboolean(L, active ? 1 : 0);
    return 1;
}

/// The platoon's live, finished units of squads Attack to Scout, squad by
/// squad, that `keep` accepts. Moho's platoon transport orders take these:
/// the Unassigned squad is left out.
template <typename Keep>
static std::vector<sim::EntityId> squad_units_for_order(const sim::SimState& sim,
                                                        const sim::Platoon& platoon, Keep keep) {
    std::vector<sim::EntityId> ids;
    for (int squad = 1; squad <= 5; ++squad) {
        for (sim::EntityId id : platoon.unit_ids()) {
            if (platoon.unit_squad_class(id) != squad) continue;
            const auto* e = sim.entity_registry().find(id);
            if (!e || e->destroyed() || !e->is_unit()) continue;
            const auto& u = static_cast<const sim::Unit&>(*e);
            if (!u.is_dying() && !u.is_being_built() && keep(u)) ids.push_back(id);
        }
    }
    return ids;
}

// platoon:UnloadAllAtLocation(position) -> command: the platoon's transports
// and carriers unload everything aboard at the position -- one order, as
// Moho's CPlatoon::UnloadAllAtLocation gives (faf-re). Retail's landing
// assaults wait on it with IsCommandsActive. Nil when there is none to go.
static int platoon_UnloadAllAtLocation(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 2) return arg_count_error(L, "CPlatoon:UnloadAllAtLocation(location)", 2, n);
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    sim::Vector3 pos{};
    bool valid = lua_istable(L, 2);
    for (int i = 1; valid && i <= 3; ++i) {
        lua_rawgeti(L, 2, i);
        const lua_Number v = lua_tonumber(L, -1);
        valid = lua_isnumber(L, -1) && std::isfinite(v);
        lua_pop(L, 1);
        (i == 1 ? pos.x : i == 2 ? pos.y : pos.z) = static_cast<f32>(v);
    }
    if (!valid)
        return luaL_error(L, "Platoon:UnloadAllAtLocation Passed in an invalid target point");
    if (!platoon || !sim) return 0;
    const auto carriers = squad_units_for_order(*sim, *platoon, [](const sim::Unit& u) {
        return u.has_category("TRANSPORTATION") || u.has_category("CARRIER");
    });
    if (carriers.empty()) return 0;
    sim::UnitCommand cmd;
    cmd.type = sim::CommandType::TransportUnload;
    cmd.target_pos = pos;
    const u32 id = sim->route_command(carriers, cmd, false);
    if (id == 0) return 0;
    lua_pushdouble(L, id);
    return 1;
}

// platoon:UseFerryBeacon(category, beacon) -> command: the platoon's mobile
// units in the category go to the beacon to be ferried -- one load order at
// it, as Moho's CPlatoon::UseFerryBeacon gives (faf-re), which at a
// FERRYBEACON waits for a ferry (IssueTransportLoad's rule). Nil when there
// is none to go.
static int platoon_UseFerryBeacon(lua_State* L) {
    const int n = lua_gettop(L);
    if (n != 3) return arg_count_error(L, "CPlatoon:UseFerryBeacon(category, beacon)", 3, n);
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    auto* beacon = check_entity(L, 3);
    if (!platoon || !sim || !is_category_arg(L, 2) || !beacon || beacon->destroyed() ||
        !beacon->is_unit())
        return 0;
    const CategoryMatcher category(L, 2);
    const auto riders = squad_units_for_order(*sim, *platoon, [&](const sim::Unit& u) {
        return u.is_mobile() && category.matches(u.category_bits());
    });
    if (riders.empty()) return 0;
    const auto& target = static_cast<const sim::Unit&>(*beacon);
    sim::UnitCommand cmd;
    cmd.type = target.has_category("FERRYBEACON") ? sim::CommandType::WaitForFerry
                                                  : sim::CommandType::TransportLoad;
    cmd.target_id = target.entity_id();
    cmd.target_pos = target.position();
    const u32 id = sim->route_command(riders, cmd, false);
    if (id == 0) return 0;
    lua_pushdouble(L, id);
    return 1;
}

// platoon:CalculatePlatoonThreat(threatType, category)
// Sum threat of all platoon units matching category for given threat type.
static int platoon_CalculatePlatoonThreat(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) {
        lua_pushnumber(L, 0);
        return 1;
    }

    const char* threat_type = lua_isstring(L, 2) ? lua_tostring(L, 2) : "Overall";
    int cat_idx = is_category_arg(L, 3) ? 3 : 0;
    const std::optional<osc::lua::CategoryMatcher> category =
        cat_idx > 0 ? std::optional<osc::lua::CategoryMatcher>(std::in_place, L, cat_idx)
                    : std::nullopt;

    f32 total = 0;
    for (sim::EntityId id : platoon->unit_ids()) {
        auto* e = sim->entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        auto* unit = static_cast<sim::Unit*>(e);
        if (unit->dead() || (category && !category->matches(unit->category_bits()))) {
            continue;
        }
        total += get_unit_threat_for_type(unit, threat_type);
    }

    lua_pushnumber(L, total);
    return 1;
}

// platoon:CalculatePlatoonThreatAroundPosition(threatType, category, position, radius)
// Same as CalculatePlatoonThreat but filters units to within radius of position.
static int platoon_CalculatePlatoonThreatAroundPosition(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim) {
        lua_pushnumber(L, 0);
        return 1;
    }

    const char* threat_type = lua_isstring(L, 2) ? lua_tostring(L, 2) : "Overall";
    int cat_idx = is_category_arg(L, 3) ? 3 : 0;
    const std::optional<osc::lua::CategoryMatcher> category =
        cat_idx > 0 ? std::optional<osc::lua::CategoryMatcher>(std::in_place, L, cat_idx)
                    : std::nullopt;

    // Extract position from arg 4 ({x, y, z} table)
    f32 px = 0, pz = 0;
    if (lua_istable(L, 4)) {
        lua_rawgeti(L, 4, 1);
        px = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 4, 3);
        pz = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }

    f32 radius = lua_isnumber(L, 5) ? static_cast<f32>(lua_tonumber(L, 5)) : 0;
    f32 radius_sq = radius * radius;

    f32 total = 0;
    for (sim::EntityId id : platoon->unit_ids()) {
        auto* e = sim->entity_registry().find(id);
        if (!e || e->destroyed() || !e->is_unit()) {
            continue;
        }
        auto* unit = static_cast<sim::Unit*>(e);
        if (unit->dead() || (category && !category->matches(unit->category_bits()))) {
            continue;
        }
        const f32 dx = unit->position().x - px;
        const f32 dz = unit->position().z - pz;
        if (dx * dx + dz * dz > radius_sq) {
            continue;
        }
        total += get_unit_threat_for_type(unit, threat_type);
    }

    lua_pushnumber(L, total);
    return 1;
}

namespace {

/// A platoon template squad's unit filter, as Moho's CanFormPlatoon and
/// FormPlatoon read it: a blueprint id (any case; campaign templates name
/// their units so) or a category. They take only live, finished units.
class SquadFilter {
public:
    SquadFilter(lua_State* L, int idx) {
        if (lua_type(L, idx) == LUA_TSTRING) bp_id_ = lua_tostring(L, idx);
        else if (is_category_arg(L, idx)) category_.emplace(L, idx);
    }

    /// A blueprint id or a category (other squads are skipped).
    bool valid() const { return bp_id_.has_value() || category_.has_value(); }

    const sim::Unit* take(const sim::Entity* e) const {
        if (!e || e->destroyed() || !e->is_unit()) return nullptr;
        const auto* unit = static_cast<const sim::Unit*>(e);
        if (unit->is_dying() || unit->is_being_built()) return nullptr;
        if (bp_id_) {
            const std::string& id = unit->blueprint_id();
            const auto lower = [](char c) {
                return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            };
            const bool same = id.size() == bp_id_->size() &&
                              std::equal(id.begin(), id.end(), bp_id_->begin(),
                                         [&](char a, char b) { return lower(a) == lower(b); });
            return same ? unit : nullptr;
        }
        return category_->matches(unit->category_bits()) ? unit : nullptr;
    }

private:
    std::optional<std::string> bp_id_;
    std::optional<osc::lua::CategoryMatcher> category_;
};

} // namespace

// platoon:CanFormPlatoon(template, count, location, radius)
// template = {name, plan, {filter, min, max, squad, formation}, ...}, a
// squad's filter a blueprint id or a category
// count = multiplier for min/max counts
// location = optional {x, y, z} position
// radius = optional search radius
// Returns: boolean
static int platoon_CanFormPlatoon(lua_State* L) {
    auto* platoon = check_platoon(L);
    auto* sim = get_sim(L);
    if (!platoon || !sim || !lua_istable(L, 2)) {
        lua_pushboolean(L, 0);
        return 1;
    }

    int tmpl = 2;
    int multiplier = lua_isnumber(L, 3)
                         ? static_cast<int>(lua_tonumber(L, 3))
                         : 1;
    if (multiplier < 1) multiplier = 1;

    // Optional location + radius filter
    bool has_location = lua_istable(L, 4) && lua_isnumber(L, 5);
    f32 loc_x = 0, loc_z = 0, radius_sq = 0;
    if (has_location) {
        lua_rawgeti(L, 4, 1);
        loc_x = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 4, 3);
        loc_z = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        f32 r = static_cast<f32>(lua_tonumber(L, 5));
        radius_sq = r * r;
    }

    // Iterate template sub-tables starting at index 3
    int total = 0;
    for (int i = 3; ; i++) {
        lua_rawgeti(L, tmpl, i);
        if (lua_isnil(L, -1)) { lua_pop(L, 1); break; }
        if (!lua_istable(L, -1)) { lua_pop(L, 1); continue; }
        int sub = lua_gettop(L);

        // sub[1] = the unit filter
        lua_rawgeti(L, sub, 1);
        const SquadFilter filter(L, lua_gettop(L));
        lua_pop(L, 1);
        if (!filter.valid()) {
            lua_pop(L, 1); // sub
            continue;
        }

        // sub[2] = min count
        lua_rawgeti(L, sub, 2);
        int min_count = lua_isnumber(L, -1)
                            ? static_cast<int>(lua_tonumber(L, -1)) * multiplier
                            : multiplier;
        lua_pop(L, 1);

        // Count matching units in pool (early-out once sub-table's min_count is
        // satisfied and the non-empty platoon requirement is already met).
        int matched = 0;
        const int need = (min_count > 0) ? min_count : (total == 0 ? 1 : 0);
        if (need > 0) {
            for (sim::EntityId id : platoon->unit_ids()) {
                const sim::Unit* unit = filter.take(sim->entity_registry().find(id));
                if (!unit) continue;

                if (has_location) {
                    auto pos = unit->position();
                    f32 dx = pos.x - loc_x;
                    f32 dz = pos.z - loc_z;
                    if (dx * dx + dz * dz > radius_sq) continue;
                }

                matched++;
                if (matched >= need) break;
            }
        }
        total += matched;

        lua_pop(L, 1); // sub

        if (matched < min_count) {
            lua_pushboolean(L, 0);
            return 1;
        }
    }

    // As Moho's: a platoon that would take no unit at all can't be formed.
    lua_pushboolean(L, total > 0 ? 1 : 0);
    return 1;
}

// platoon:FormPlatoon(template, count, location, radius)
// Same args as CanFormPlatoon. Extracts matching units from pool
// into a new platoon and returns it.
// Returns: new platoon Lua table
static int platoon_FormPlatoon(lua_State* L) {
    auto* pool = check_platoon(L);
    auto* sim = get_sim(L);
    if (!pool || !sim || !lua_istable(L, 2)) {
        lua_pushnil(L);
        return 1;
    }

    int tmpl = 2;
    int multiplier = lua_isnumber(L, 3)
                         ? static_cast<int>(lua_tonumber(L, 3))
                         : 1;
    if (multiplier < 1) multiplier = 1;

    // Optional location + radius filter
    bool has_location = lua_istable(L, 4) && lua_isnumber(L, 5);
    f32 loc_x = 0, loc_z = 0, radius_sq = 0;
    if (has_location) {
        lua_rawgeti(L, 4, 1);
        loc_x = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        lua_rawgeti(L, 4, 3);
        loc_z = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        f32 r = static_cast<f32>(lua_tonumber(L, 5));
        radius_sq = r * r;
    }

    // Get brain to create new platoon
    auto* brain = sim->get_army(pool->army_index());
    if (!brain) { lua_pushnil(L); return 1; }

    // Get plan name from template[2]
    lua_rawgeti(L, tmpl, 2);
    std::string plan = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);

    auto* new_platoon = brain->create_platoon("");
    new_platoon->set_plan_name(plan);

    // Pool is mutated only after the template loop via batch remove_units().
    const auto& pool_ids = pool->unit_ids();

    // Track which IDs we've transferred (to remove from pool in one pass after)
    std::vector<sim::EntityId> transferred;

    // Iterate template sub-tables starting at index 3
    for (int i = 3; ; i++) {
        lua_rawgeti(L, tmpl, i);
        if (lua_isnil(L, -1)) { lua_pop(L, 1); break; }
        if (!lua_istable(L, -1)) { lua_pop(L, 1); continue; }
        int sub = lua_gettop(L);

        // sub[1] = the unit filter
        lua_rawgeti(L, sub, 1);
        const SquadFilter filter(L, lua_gettop(L));
        lua_pop(L, 1);
        if (!filter.valid()) {
            lua_pop(L, 1); // sub
            continue;
        }

        // sub[2] = min, sub[3] = max
        lua_rawgeti(L, sub, 2);
        int min_count = lua_isnumber(L, -1)
                            ? static_cast<int>(lua_tonumber(L, -1)) * multiplier
                            : multiplier;
        lua_pop(L, 1);
        // As Moho's (cfunc_CPlatoonFormPlatoonL), a squad takes what matches,
        // up to its count, and the platoon is returned even short of a
        // squad's minimum: retail's managers check CanFormPlatoon first. Nor
        // does Moho call OnUnitsAddedToPlatoon or set PlatoonHandle here, as
        // AssignUnitsToPlatoon does; retail's managers don't expect it.
        static_cast<void>(min_count);

        lua_rawgeti(L, sub, 3);
        int max_count = lua_isnumber(L, -1)
                            ? static_cast<int>(lua_tonumber(L, -1)) * multiplier
                            : multiplier;
        lua_pop(L, 1);

        // sub[4] = squad name, sub[5] = its formation
        lua_rawgeti(L, sub, 4);
        std::string squad = lua_isstring(L, -1) ? lua_tostring(L, -1) : "Unassigned";
        lua_pop(L, 1);
        lua_rawgeti(L, sub, 5);
        const std::string formation = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
        lua_pop(L, 1);

        // Find matching units and transfer
        int taken = 0;
        for (sim::EntityId id : pool_ids) {
            if (taken >= max_count) break;

            // Skip if already transferred in a previous sub-table (O(1) via new_platoon)
            if (new_platoon->has_unit(id)) continue;

            const sim::Unit* unit = filter.take(sim->entity_registry().find(id));
            if (!unit) continue;

            if (has_location) {
                auto pos = unit->position();
                f32 dx = pos.x - loc_x;
                f32 dz = pos.z - loc_z;
                if (dx * dx + dz * dz > radius_sq) continue;
            }

            new_platoon->add_unit(id);
            new_platoon->set_unit_squad(id, squad);
            new_platoon->set_unit_formation(id, formation);
            transferred.push_back(id);
            taken++;
        }

        lua_pop(L, 1); // sub
    }

    // Remove transferred units from pool in a single order-preserving pass
    pool->remove_units(transferred);

    // Build Lua table for new platoon (same pattern as brain_MakePlatoon)
    lua_newtable(L);
    int plat_tbl = lua_gettop(L);

    lua_pushstring(L, "_c_object");
    lua_pushlightuserdata(L, new_platoon);
    lua_rawset(L, plat_tbl);

    lua_pushstring(L, "PlanName");
    lua_pushstring(L, plan.c_str());
    lua_rawset(L, plat_tbl);

    // Set metatable (cached __osc_platoon_mt or __platoon_class)
    lua_pushstring(L, "__platoon_class");
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_pushstring(L, "__osc_platoon_mt");
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            // Create cached metatable
            lua_newtable(L);
            lua_pushstring(L, "__index");
            lua_pushstring(L, "moho");
            lua_rawget(L, LUA_GLOBALSINDEX);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "platoon_methods");
                lua_rawget(L, -2);
                lua_remove(L, -2);
            } else {
                lua_pop(L, 1);
                lua_pushnil(L);
            }
            lua_settable(L, -3);
            lua_pushstring(L, "__osc_platoon_mt");
            lua_pushvalue(L, -2);
            lua_rawset(L, LUA_REGISTRYINDEX);
        }
    }
    lua_setmetatable(L, plat_tbl);

    // Store lua_table_ref on platoon
    lua_pushvalue(L, plat_tbl);
    new_platoon->set_lua_table_ref(luaL_ref(L, LUA_REGISTRYINDEX));

    // Call OnCreate if available
    lua_pushstring(L, "OnCreate");
    lua_gettable(L, plat_tbl);
    if (lua_isfunction(L, -1)) {
        lua_pushvalue(L, plat_tbl);
        lua_pushstring(L, plan.c_str());
        if (lua_pcall(L, 2, 0, 0) != 0) {
            spdlog::warn("FormPlatoon OnCreate error: {}", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    } else {
        lua_pop(L, 1);
    }

    spdlog::debug("FormPlatoon: id={} army={} plan='{}' units={}", new_platoon->platoon_id(),
                  brain->index(), plan, new_platoon->unit_ids().size());

    // Return the platoon table (defensive push matching brain_MakePlatoon pattern)
    lua_pushvalue(L, plat_tbl);
    return 1;
}

// ---- M51: platoon bindings ----

// platoon:SetPlatoonFormationOverride(formation)
static int platoon_SetPlatoonFormationOverride(lua_State* L) {
    auto* p = check_platoon(L);
    if (!p) return 0;
    const char* f = (lua_type(L, 2) == LUA_TSTRING) ? lua_tostring(L, 2) : "";
    p->set_formation_override(f);
    return 0;
}

// platoon:IsOpponentAIRunning(): Moho's cfunc_CPlatoonIsOpponentAIRunningL
// (0x0072B890) answers the AI_RunOpponentAI sim variable alone (not /noai,
// unlike the brain's).
static int platoon_IsOpponentAIRunning(lua_State* L) {
    auto* p = check_platoon(L);
    auto* sim = get_sim(L);
    lua_pushboolean(L, p && sim && sim->con_vars().run_opponent_ai ? 1 : 0);
    return 1;
}

// platoon:SetPrioritizedTargetList(category, table)
static int platoon_SetPrioritizedTargetList(lua_State* L) {
    auto* p = check_platoon(L);
    if (!p) return 0;
    // arg2 = squad name (e.g. "Attack"), arg3 = table of categories
    // Some FA code passes (self, string, table), some (self, table)
    const int squad_cls = lua_isstring(L, 2) ? sim::Platoon::squad_class(lua_tostring(L, 2)) : 0;
    // Free old ref for this squad if any
    if (p->priority_targets_ref(squad_cls) >= 0) {
        luaL_unref(L, LUA_REGISTRYINDEX, p->priority_targets_ref(squad_cls));
    }
    const int tbl_idx = lua_istable(L, 3) ? 3 : (lua_istable(L, 2) ? 2 : 0);
    if (tbl_idx > 0) {
        lua_pushvalue(L, tbl_idx);
        p->set_priority_targets_ref(squad_cls, luaL_ref(L, LUA_REGISTRYINDEX));
    } else {
        p->set_priority_targets_ref(squad_cls, -2);
    }
    return 0;
}

// clang-format off
const MethodEntry platoon_methods[] = {
    {"Destroy",                     platoon_Destroy},
    {"GetPlatoonUnits",             platoon_GetPlatoonUnits},
    {"GetFactionIndex",             platoon_GetFactionIndex},
    {"GetSquadPosition",            platoon_GetSquadPosition},
    {"CanAttackTarget",             platoon_CanAttackTarget},
    {"PlatoonCategoryCount",        platoon_PlatoonCategoryCount},
    {"PlatoonCategoryCountAroundPosition", platoon_PlatoonCategoryCountAroundPosition},
    {"GetSquadUnits",               platoon_GetSquadUnits},
    {"GetBrain",                    platoon_GetBrain},
    {"UniquelyNamePlatoon",         platoon_UniquelyNamePlatoon},
    {"DisbandOnIdle",               platoon_DisbandOnIdle},
    {"GetPlatoonPosition",          platoon_GetPlatoonPosition},
    {"ForkThread",                  platoon_ForkThread},
    {"SetAIPlan",                   platoon_SetAIPlan},
    {"GetPlan",                     platoon_GetPlan},
    {"SetPlatoonFormationOverride", platoon_SetPlatoonFormationOverride},
    {"Stop",                        platoon_Stop},
    {"MoveToLocation",              platoon_MoveToLocation},
    {"MoveToTarget",                platoon_MoveToLocation},
    {"Patrol",                      platoon_Patrol},
    {"AggressiveMoveToLocation",    platoon_AggressiveMoveToLocation},
    {"AttackTarget",                platoon_AttackTarget},
    {"GuardTarget",                 platoon_GuardTarget},
    {"IsOpponentAIRunning",         platoon_IsOpponentAIRunning},
    {"FindClosestUnit",             platoon_FindClosestUnit},
    {"FindPrioritizedUnit",         platoon_FindPrioritizedUnit},
    {"SetPrioritizedTargetList",    platoon_SetPrioritizedTargetList},
    {"IsCommandsActive",            platoon_IsCommandsActive},
    {"UnloadAllAtLocation",         platoon_UnloadAllAtLocation},
    {"UseFerryBeacon",              platoon_UseFerryBeacon},
    {"CalculatePlatoonThreat",      platoon_CalculatePlatoonThreat},
    {"GetPlatoonThreat",                        platoon_CalculatePlatoonThreat},
    {"CalculatePlatoonThreatAroundPosition",    platoon_CalculatePlatoonThreatAroundPosition},
    {"TurnOffPoolAI",               [](lua_State*) -> int { return 0; }},
    {"CanFormPlatoon",          platoon_CanFormPlatoon},
    {"FormPlatoon",             platoon_FormPlatoon},
    {nullptr, nullptr},
};
// clang-format on

} // namespace osc::lua
