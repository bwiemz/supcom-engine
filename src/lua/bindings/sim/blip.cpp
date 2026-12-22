// Intel blips: moho.blip_methods.
// Split out of moho_bindings.cpp by class (M191 step 2); what the files
// share is declared in lua/moho_bindings_internal.hpp.

#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/lua_stubs.hpp"
#include "core/dmath.hpp"
#include "sim/script_class.hpp"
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

static const sim::ReconBlip* check_blip(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim || !lua_istable(L, 1)) {
        return nullptr;
    }
    lua_pushstring(L, "_c_blip");
    lua_rawget(L, 1);
    const sim::EntityId id = sim::to_entity_key(L, -1);
    lua_pop(L, 1);
    return id ? sim->find_blip(id) : nullptr;
}

static bool blip_flag(lua_State* L, u8 flag) {
    const sim::ReconBlip* blip = check_blip(L);
    const i32 army = lua_isnumber(L, 2) ? static_cast<i32>(lua_tonumber(L, 2)) - 1 : -1;
    if (!blip || army < 0 || static_cast<u32>(army) >= sim::ReconBlip::kArmies) {
        return false;
    }
    return (blip->flags[static_cast<size_t>(army)] & flag) != 0;
}

static int blip_GetPosition(lua_State* L) {
    const sim::ReconBlip* blip = check_blip(L);
    push_vector3(L, blip ? blip->position : sim::Vector3{});
    return 1;
}

static int blip_IsSeenNow(lua_State* L) {
    lua_pushboolean(L, blip_flag(L, sim::SimState::kReconLOS) ? 1 : 0);
    return 1;
}

static int blip_IsOnRadar(lua_State* L) {
    lua_pushboolean(L, blip_flag(L, sim::SimState::kReconRadar) ? 1 : 0);
    return 1;
}

static int blip_IsOnSonar(lua_State* L) {
    lua_pushboolean(L, blip_flag(L, sim::SimState::kReconSonar) ? 1 : 0);
    return 1;
}

static int blip_IsOnOmni(lua_State* L) {
    lua_pushboolean(L, blip_flag(L, sim::SimState::kReconOmni) ? 1 : 0);
    return 1;
}

static int blip_IsSeenEver(lua_State* L) {
    lua_pushboolean(L, blip_flag(L, sim::SimState::kReconLOSEver) ? 1 : 0);
    return 1;
}

static int blip_IsMaybeDead(lua_State* L) {
    lua_pushboolean(L, blip_flag(L, sim::SimState::kReconMaybeDead) ? 1 : 0);
    return 1;
}

static int blip_IsKnownFake(lua_State* L) {
    lua_pushboolean(L, blip_flag(L, sim::SimState::kReconKnownFake) ? 1 : 0);
    return 1;
}

static int blip_GetSource(lua_State* L) {
    const sim::ReconBlip* blip = check_blip(L);
    auto* sim = get_sim(L);
    const sim::Entity* e = blip && sim ? sim->entity_registry().find(blip->source) : nullptr;
    if (!e || e->lua_table_ref() < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, e->lua_table_ref());
    return 1;
}

static int blip_GetEntityId(lua_State* L) {
    lua_pushstring(L, "_c_blip");
    lua_rawget(L, 1);
    const sim::EntityId id = sim::to_entity_key(L, -1);
    lua_pop(L, 1);
    sim::push_entity_id(L, id);
    return 1;
}

static int blip_GetBlueprint(lua_State* L) {
    const sim::ReconBlip* blip = check_blip(L);
    if (!blip || !blueprints::push_blueprint(L, blip->blueprint_id)) {
        lua_pushnil(L);
    }
    return 1;
}

static int blip_GetArmy(lua_State* L) {
    const sim::ReconBlip* blip = check_blip(L);
    lua_pushnumber(L, blip && blip->army >= 0 ? blip->army + 1 : -1);
    return 1;
}

static int blip_GetAIBrain(lua_State* L) {
    const sim::ReconBlip* blip = check_blip(L);
    auto* sim = get_sim(L);
    auto* brain = blip && sim && blip->army >= 0 ? sim->get_army(blip->army) : nullptr;
    if (!brain || brain->lua_table_ref() < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, brain->lua_table_ref());
    return 1;
}

static int blip_BeenDestroyed(lua_State* L) {
    const sim::ReconBlip* blip = check_blip(L);
    lua_pushboolean(L, !blip || blip->destroyed ? 1 : 0);
    return 1;
}

// clang-format off
const MethodEntry blip_methods[] = {
    {"GetSource",        blip_GetSource},
    {"GetEntityId",      blip_GetEntityId},
    {"IsOnRadar",        blip_IsOnRadar},
    {"IsOnSonar",        blip_IsOnSonar},
    {"IsOnOmni",         blip_IsOnOmni},
    {"IsSeenEver",       blip_IsSeenEver},
    {"IsSeenNow",        blip_IsSeenNow},
    {"GetBlueprint",     blip_GetBlueprint},
    {"GetPosition",      blip_GetPosition},
    {"GetArmy",          blip_GetArmy},
    {"GetAIBrain",       blip_GetAIBrain},
    {"BeenDestroyed",    blip_BeenDestroyed},
    {"IsKnownFake",      blip_IsKnownFake},
    {"IsMaybeDead",      blip_IsMaybeDead},
    {nullptr, nullptr},
};
// clang-format on

} // namespace osc::lua
