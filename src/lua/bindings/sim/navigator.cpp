// A unit's navigator: moho.navigator_methods.
// Split out of moho_bindings.cpp by class (M191 step 2); what the files
// share is declared in lua/moho_bindings_internal.hpp.

#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/lua_stubs.hpp"
#include "core/dmath.hpp"
#include "sim/blueprint_categories.hpp"
#include "lua/category_utils.hpp"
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
#include <map>
#include <chrono>
#include <cmath>
#include <cstring>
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
// Navigator methods
// ====================================================================

// A navigator handle's unit, while it is in the sim. Nothing detaches the
// handle when its unit goes (a script may keep it, or take one from a unit
// already destroyed this tick), so its pointer is checked against the
// registry before it is read.
static sim::Unit* check_nav_unit(lua_State* L, int idx = 1) {
    if (!lua_istable(L, idx)) return nullptr;
    lua_pushstring(L, "_c_unit");
    lua_rawget(L, idx);
    void* const object = lua_isuserdata(L, -1) ? lua_touserdata(L, -1) : nullptr;
    lua_pop(L, 1);
    auto* unit = static_cast<sim::Unit*>(object);
    auto* sim = get_sim(L);
    // The cast only adjusts the address; holds() compares it unread.
    if (!unit || !sim || !sim->entity_registry().holds(static_cast<sim::Entity*>(unit)))
        return nullptr;
    return unit;
}

static sim::Navigator* check_navigator(lua_State* L, int idx = 1) {
    auto* unit = check_nav_unit(L, idx);
    return unit ? &unit->navigator() : nullptr;
}

// navigator:SetGoal(position) — position is {x, y, z} table
static int nav_SetGoal(lua_State* L) {
    auto* unit = check_nav_unit(L);
    if (!unit || unit->destroyed()) return 0;
    auto* nav = check_navigator(L);
    if (!nav) return 0;
    if (!lua_istable(L, 2)) return 0;
    sim::Vector3 pos;
    lua_pushnumber(L, 1);
    lua_gettable(L, 2);
    pos.x = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    lua_pushnumber(L, 2);
    lua_gettable(L, 2);
    pos.y = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    lua_pushnumber(L, 3);
    lua_gettable(L, 2);
    pos.z = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    nav->set_goal(pos);
    if (unit->is_air_unit()) {
        nav->set_air_target(unit->air_target(pos, get_sim(L)->terrain()));
        unit->restart_idle_clock(get_sim(L)->tick_count());
    }
    return 0;
}

// navigator:AbortMove()
static int nav_AbortMove(lua_State* L) {
    auto* unit = check_nav_unit(L);
    if (!unit || unit->destroyed()) return 0;
    if (check_navigator(L)) {
        unit->abort_move();
    }
    return 0;
}

// navigator:GetGoal() — returns position table or nil
static int nav_GetGoal(lua_State* L) {
    auto* unit = check_nav_unit(L);
    if (!unit || unit->destroyed()) { lua_pushnil(L); return 1; }
    auto* nav = check_navigator(L);
    if (!nav || !nav->busy()) { // a goal awaiting its path is still the goal
        lua_pushnil(L);
        return 1;
    }
    push_vector3(L, nav->goal());
    return 1;
}

// CAiNavigatorImpl::GetGoalPos
static int nav_GetGoalPos(lua_State* L) {
    auto* unit = check_nav_unit(L);
    if (!unit || unit->destroyed()) {
        lua_pushnil(L);
        return 1;
    }
    auto* nav = check_navigator(L);
    if (!nav) {
        lua_pushnil(L);
        return 1;
    }
    push_vector3(L, nav->goal_pos(*unit));
    return 1;
}

// navigator:GetCurrentTargetPos() — where it heads now: with Moho's pathing
// its path navigator's target cell's centre, at the unit's height (Moho's
// CAiNavigatorLand::GetCurrentTargetPos, CAiPathNavigator::GetTargetPos;
// once there, the cell it last stood on); else its current waypoint, or
// where it stands once there.
static int nav_GetCurrentTargetPos(lua_State* L) {
    auto* unit = check_nav_unit(L);
    if (!unit || unit->destroyed()) {
        lua_pushnil(L);
        return 1;
    }
    auto* nav = check_navigator(L);
    if (!nav) {
        lua_pushnil(L);
        return 1;
    }
    const sim::Vector3& at = unit->position();
    const auto* sim = get_sim(L);
    // (Before its first update Moho's answers cell (0, 0)'s centre.)
    if (nav->moho_active() || (sim && sim->moho_pathing() && !unit->is_air_unit())) {
        push_vector3(L, {nav->moho_path().target_x(), at.y, nav->moho_path().target_z()});
        return 1;
    }
    const sim::Vector3* waypoint = nav->waypoint();
    push_vector3(L, waypoint ? *waypoint : at);
    return 1;
}

// navigator:GetCurrentTargetSpeed() — returns speed if moving, 0 otherwise
static int nav_GetCurrentTargetSpeed(lua_State* L) {
    auto* unit = check_nav_unit(L);
    if (!unit || unit->destroyed()) { lua_pushnumber(L, 0); return 1; }
    auto* nav = check_navigator(L);
    if (nav && nav->is_moving()) {
        lua_pushnumber(L, unit->max_speed());
    } else {
        lua_pushnumber(L, 0);
    }
    return 1;
}

static int nav_SetSpeedThroughGoal(lua_State* L) {
    auto* nav = check_navigator(L);
    if (nav) nav->set_speed_through_goal(lua_toboolean(L, 2) != 0);
    return 0;
}

// navigator
// clang-format off
const MethodEntry navigator_methods[] = {
    {"GetCurrentTargetPos",     nav_GetCurrentTargetPos},
    {"GetCurrentTargetSpeed",   nav_GetCurrentTargetSpeed},
    {"SetSpeedThroughGoal",     nav_SetSpeedThroughGoal},
    {"SetGoal",                 nav_SetGoal},
    {"GetGoal",                 nav_GetGoal},
    {"GetGoalPos",              nav_GetGoalPos},
    {"AbortMove",               nav_AbortMove},
    {nullptr, nullptr},
};
// clang-format on

} // namespace osc::lua
