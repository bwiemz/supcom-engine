// UI world views and meshes, map previews, and the camera class's stubs.
// Split out of moho_bindings.cpp by class (M191 step 2); what the files
// share is declared in lua/moho_bindings_internal.hpp.

#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "lua/arg_count.hpp"
#include "core/color.hpp"
#include "renderer/camera.hpp"
#include "renderer/input_handler.hpp"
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
#include "ui/lazyvar.hpp"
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
#include <array>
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

ui::WorldView* check_world_view(lua_State* L, int idx) {
    auto* ctrl = check_control(L, idx);
    if (!ctrl) return nullptr;
    return dynamic_cast<ui::WorldView*>(ctrl);
}

// ====================================================================
// M169: MapPreview control
// ====================================================================

static int mappreview_SetTexture(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) { lua_pushboolean(L, 0); return 1; }
    const char* path = luaL_checkstring(L, 2);

    auto* vfs = lua::LuaState::get_vfs(L);
    if (!vfs) { lua_pushboolean(L, 0); return 1; }

    // Try to load the DDS file from VFS (synchronous/blocking)
    auto data = vfs->read_file(path);
    if (!data || data->empty()) {
        lua_pushboolean(L, 0);
        return 1;
    }

    // Set the texture path — TextureCache will resolve it on next render
    ctrl->set_texture_path(path);
    ctrl->set_has_solid_color(false);
    lua_pushboolean(L, 1);
    return 1;
}


static int mappreview_ClearTexture(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_texture_path("");
    return 0;
}

// clang-format off
const MethodEntry ui_map_preview_methods[] = {
    {"SetTexture", mappreview_SetTexture},
    {"ClearTexture", mappreview_ClearTexture},
    {nullptr, nullptr},
};
// clang-format on

// ====================================================================
// WorldMesh (faf-re CUIWorldMesh)
// ====================================================================

static int worldmesh_Destroy(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) {
        ctrl->clear_world_mesh();
        const int ref = ctrl->lua_table_ref();
        if (ref >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            lua_pushstring(L, "_c_object");
            lua_pushlightuserdata(L, nullptr);
            lua_rawset(L, -3);
            lua_pop(L, 1);
            ctrl->set_lua_table_ref(LUA_NOREF);
            luaL_unref(L, LUA_REGISTRYINDEX, ref);
        }
        ctrl->mark_destroyed();
    }
    return 0;
}

static std::optional<std::string> worldmesh_field(lua_State* L, const char* name) {
    lua_pushstring(L, name);
    lua_gettable(L, 2);
    std::optional<std::string> value;
    if (lua_type(L, -1) == LUA_TSTRING) {
        value = lua_tostring(L, -1);
    }
    lua_pop(L, 1);
    return value;
}

static std::optional<f32> worldmesh_number(lua_State* L, const char* name) {
    lua_pushstring(L, name);
    lua_gettable(L, 2);
    std::optional<f32> value;
    if (lua_isnumber(L, -1)) {
        value = static_cast<f32>(lua_tonumber(L, -1));
    }
    lua_pop(L, 1);
    return value;
}

static int worldmesh_SetMesh(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl || !lua_istable(L, 2)) {
        return 0;
    }
    ui::UIControl::WorldMesh mesh;
    if (const auto scale = worldmesh_number(L, "UniformScale")) {
        mesh.uniform_scale = *scale;
    }
    if (const auto cutoff = worldmesh_number(L, "LODCutoff")) {
        mesh.lod_cutoff = *cutoff;
    }
    if (const auto color = worldmesh_field(L, "Color")) {
        mesh.color = decode_color(*color).value_or(0xFFFFFFFFu);
    }
    if (const auto name = worldmesh_field(L, "MeshName")) {
        const auto shader = worldmesh_field(L, "ShaderName");
        const auto texture = worldmesh_field(L, "TextureName");
        if (!shader || !texture) {
            spdlog::warn("WorldMesh:SetMesh - MeshName specified, but ShaderName or TextureName "
                         "were not specified");
            return 0;
        }
        mesh.mesh_name = *name;
        mesh.shader_name = *shader;
        mesh.texture_name = *texture;
    } else if (const auto blueprint = worldmesh_field(L, "BlueprintID")) {
        mesh.blueprint_id = *blueprint;
    } else {
        spdlog::warn("WorldMesh:SetMesh - no mesh specified");
        return 0;
    }
    const sim::SimState* sim = get_sim(L);
    mesh.created_tick = sim ? static_cast<f32>(sim->tick_count() % 36000) : 0.0f;
    ctrl->set_world_mesh(std::move(mesh));
    return 0;
}

static int worldmesh_SetStance(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl || !ctrl->world_mesh() || !lua_istable(L, 2)) {
        return 0;
    }
    for (int i = 0; i < 3; ++i) {
        lua_rawgeti(L, 2, i + 1);
        ctrl->world_mesh()->position[static_cast<size_t>(i)] =
            static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    return 0;
}

static int worldmesh_SetHidden(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl && ctrl->world_mesh()) {
        ctrl->world_mesh()->hidden = lua_toboolean(L, 2) != 0;
    }
    return 0;
}

static int worldmesh_IsHidden(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushboolean(L, ctrl && ctrl->world_mesh() && ctrl->world_mesh()->hidden);
    return 1;
}

// SetColor, SetScale and the parameter setters write the WorldMesh's mesh
// instance, as Moho's (faf-re UiRuntimeTypes.cpp, cfunc_CUIWorldMesh*L):
// two arguments, the second a colour, a vector or a number.

static int worldmesh_SetColor(lua_State* L) {
    if (const int n = lua_gettop(L); n != 2)
        return arg_count_error(L, "WorldMesh:SetColor(bool hidden)", 2, n);
    auto* ctrl = check_control(L);
    const u32 color = check_color(L, 2);
    if (ctrl && ctrl->world_mesh()) ctrl->world_mesh()->color = color;
    return 0;
}

static int worldmesh_SetScale(lua_State* L) {
    if (const int n = lua_gettop(L); n != 2)
        return arg_count_error(L, "WorldMesh:SetScale(vector scale)", 2, n);
    auto* ctrl = check_control(L);
    if (!lua_istable(L, 2)) return luaL_typerror(L, 2, "vector");
    std::array<f32, 3> scale{};
    for (int i = 0; i < 3; ++i) {
        lua_rawgeti(L, 2, i + 1);
        scale[static_cast<size_t>(i)] = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    if (ctrl && ctrl->world_mesh()) ctrl->world_mesh()->scale = scale;
    return 0;
}

static int worldmesh_set_parameter(lua_State* L, const char* help,
                                   f32 ui::UIControl::WorldMesh::* parameter) {
    if (const int n = lua_gettop(L); n != 2) return arg_count_error(L, help, 2, n);
    auto* ctrl = check_control(L);
    if (lua_type(L, 2) != LUA_TNUMBER) return luaL_typerror(L, 2, "number");
    if (ctrl && ctrl->world_mesh())
        (*ctrl->world_mesh()).*parameter = static_cast<f32>(lua_tonumber(L, 2));
    return 0;
}

static int worldmesh_SetAuxiliaryParameter(lua_State* L) {
    return worldmesh_set_parameter(L, "WorldMesh:SetAuxiliaryParameter(float param)",
                                   &ui::UIControl::WorldMesh::auxiliary);
}

static int worldmesh_SetFractionCompleteParameter(lua_State* L) {
    return worldmesh_set_parameter(L, "WorldMesh:SetFractionCompleteParameter(float param)",
                                   &ui::UIControl::WorldMesh::fraction_complete);
}

static int worldmesh_SetFractionHealthParameter(lua_State* L) {
    return worldmesh_set_parameter(L, "WorldMesh:SetFractionHealthParameter(float param)",
                                   &ui::UIControl::WorldMesh::fraction_health);
}

static int worldmesh_SetLifetimeParameter(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl && ctrl->world_mesh()) {
        ctrl->world_mesh()->lifetime = static_cast<f32>(lua_tonumber(L, 2));
    }
    return 0;
}

static int worldmesh_GetInterpolatedPosition(lua_State* L) {
    lua_newtable(L);
    lua_pushnumber(L, 0); lua_rawseti(L, -2, 1);
    lua_pushnumber(L, 0); lua_rawseti(L, -2, 2);
    lua_pushnumber(L, 0); lua_rawseti(L, -2, 3);
    return 1;
}

static int worldmesh_GetInterpolatedAlignedBox(lua_State* L) {
    return worldmesh_GetInterpolatedPosition(L);
}

static int worldmesh_GetInterpolatedOrientedBox(lua_State* L) {
    return worldmesh_GetInterpolatedPosition(L);
}

static int worldmesh_GetInterpolatedScroll(lua_State* L) {
    return worldmesh_GetInterpolatedPosition(L);
}

static int worldmesh_GetInterpolatedSphere(lua_State* L) {
    return worldmesh_GetInterpolatedPosition(L);
}

// clang-format off
const MethodEntry ui_world_mesh_methods[] = {
    {"Destroy",                       worldmesh_Destroy},
    {"SetMesh",                       worldmesh_SetMesh},
    {"SetStance",                     worldmesh_SetStance},
    {"SetHidden",                     worldmesh_SetHidden},
    {"IsHidden",                      worldmesh_IsHidden},
    {"SetColor",                      worldmesh_SetColor},
    {"SetScale",                      worldmesh_SetScale},
    {"SetAuxiliaryParameter",         worldmesh_SetAuxiliaryParameter},
    {"SetFractionCompleteParameter",  worldmesh_SetFractionCompleteParameter},
    {"SetFractionHealthParameter",    worldmesh_SetFractionHealthParameter},
    {"SetLifetimeParameter",          worldmesh_SetLifetimeParameter},
    {"GetInterpolatedPosition",       worldmesh_GetInterpolatedPosition},
    {"GetInterpolatedAlignedBox",     worldmesh_GetInterpolatedAlignedBox},
    {"GetInterpolatedOrientedBox",    worldmesh_GetInterpolatedOrientedBox},
    {"GetInterpolatedScroll",         worldmesh_GetInterpolatedScroll},
    {"GetInterpolatedSphere",         worldmesh_GetInterpolatedSphere},
    {nullptr, nullptr},
};
// clang-format on


// --- UIWorldView methods (M76) ---


/// CameraReset(): its own camera, the one of its name, goes back to the
/// whole map from above, and it answers itself (CUIWorldView:CameraReset
/// calls CameraImpl::CameraReset on its mCamera). A minimap's is its own,
/// not the WorldCamera it tracks: minimap.lua resets it on its first frame.
static int worldview_CameraReset(lua_State* L) {
    auto* wv = check_world_view(L);
    if (wv && wv->own_camera()) wv->own_camera()->reset();
    lua_settop(L, 1);
    return 1;
}

static int worldview_EnableResourceRendering(lua_State* L) {
    auto* wv = check_world_view(L);
    if (wv) {
        wv->set_resource_rendering(lua_toboolean(L, 2) != 0);
    }
    return 0;
}

/// The order the right button would give at the cursor, by its cursor name
/// in the skin (skins.lua's cursors); nil for none
static int worldview_GetRightMouseButtonOrder(lua_State* L) {
    lua_pushstring(L, "__osc_input_handler");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const auto* input = static_cast<const renderer::InputHandler*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    auto* sim = get_sim(L);
    const auto at = input ? input->cursor_world() : std::nullopt;
    const std::optional<sim::CommandType> order =
        at && sim ? input->right_button_order(*sim, (*at)[0], (*at)[1]) : std::nullopt;
    const char* name = nullptr;
    switch (order.value_or(sim::CommandType::Stop)) {
    case sim::CommandType::Move: name = "RULEUCC_Move"; break;
    case sim::CommandType::Attack: name = "RULEUCC_Attack"; break;
    case sim::CommandType::Capture: name = "RULEUCC_Capture"; break;
    case sim::CommandType::Guard: name = "RULEUCC_Guard"; break;
    case sim::CommandType::Repair: name = "RULEUCC_Repair"; break;
    case sim::CommandType::Reclaim: name = "RULEUCC_Reclaim"; break;
    case sim::CommandType::TransportLoad:
    case sim::CommandType::WaitForFerry: name = "RULEUCC_CallTransport"; break;
    case sim::CommandType::TransportReverseLoad: name = "RULEUCC_Transport"; break;
    default: break;
    }
    if (!order && at && sim && input->right_click_invalid(*sim, (*at)[0], (*at)[1])) {
        name = "RULEUCC_Invalid";
    }
    if (name) {
        lua_pushstring(L, name);
    } else {
        lua_pushnil(L);
    }
    return 1;
}

static int worldview_GetsGlobalCameraCommands(lua_State* L) {
    if (auto* wv = check_world_view(L)) {
        wv->set_global_camera_commands(lua_toboolean(L, 2) != 0);
    }
    lua_settop(L, 1);
    return 1;
}

static int worldview_HasHighlightCommand(lua_State* L) {
    auto* wv = check_world_view(L);
    lua_pushstring(L, "__osc_input_handler");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const auto* input = static_cast<const renderer::InputHandler*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    lua_pushboolean(L, wv && input && !wv->is_minimap() && wv->highlight_enabled() &&
                           input->hovered_command() != 0);
    return 1;
}

static int worldview_IsCartographic(lua_State* L) {
    auto* wv = check_world_view(L);
    lua_pushboolean(L, (wv && wv->is_cartographic()) ? 1 : 0);
    return 1;
}

static int worldview_IsInputLocked(lua_State* L) {
    auto* wv = check_world_view(L);
    lua_pushboolean(L, (wv && wv->is_input_locked()) ? 1 : 0);
    return 1;
}

static int worldview_IsResourceRenderingEnabled(lua_State* L) {
    auto* wv = check_world_view(L);
    lua_pushboolean(L, (wv && wv->resource_rendering()) ? 1 : 0);
    return 1;
}

static int worldview_LockInput(lua_State* L) {
    auto* wv = check_world_view(L);
    if (wv) wv->set_input_locked(true);
    return 0;
}


static int worldview_SetCartographic(lua_State* L) {
    auto* wv = check_world_view(L);
    if (wv && lua_isboolean(L, 2)) {
        const bool on = lua_toboolean(L, 2) != 0;
        wv->set_cartographic(on);
        // CUIWorldView::SetOrthographic: the view's camera goes orthographic
        // and stops shaking. The minimap draws its own frame
        // (cartographic_minimap) and holds the WorldCamera, so only a main
        // view's turns it.
        if (!wv->is_minimap() && wv->camera()) wv->camera()->set_ortho(on);
    }
    return 0;
}
// worldview:SetCustomRender(bool): FAF's patched game's (WorldView.cpp,
// DrawFunc.cpp): on, the view's OnRenderWorld(self, delta) runs each frame
// as the world is drawn, and may draw with UI_DrawLine and its kin.
static int worldview_SetCustomRender(lua_State* L) {
    auto* wv = check_world_view(L);
    if (wv) wv->set_custom_render(lua_toboolean(L, 2) != 0);
    return 0;
}

static int worldview_SetHighlightEnabled(lua_State* L) {
    auto* wv = check_world_view(L);
    if (wv && lua_isboolean(L, 2))
        wv->set_highlight_enabled(lua_toboolean(L, 2) != 0);
    return 0;
}

static int worldview_ShowConvertToPatrolCursor(lua_State* L) {
    auto* wv = check_world_view(L);
    lua_pushstring(L, "__osc_input_handler");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const auto* input = static_cast<const renderer::InputHandler*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    lua_pushboolean(L, wv && input && !wv->is_minimap() && wv->highlight_enabled() &&
                           input->hovered_command() != 0 && input->converts_to_patrol());
    return 1;
}

static int worldview_UnlockInput(lua_State* L) {
    auto* wv = check_world_view(L);
    if (wv) wv->set_input_locked(false);
    return 0;
}

static int worldview_ZoomScale(lua_State* L) {
    auto* wv = check_world_view(L);
    if (!wv) return 0;
    // Args: self, x, y, wheelRotation, wheelDelta
    f32 x = static_cast<f32>(luaL_optnumber(L, 2, 0));
    f32 y = static_cast<f32>(luaL_optnumber(L, 3, 0));
    f32 rotation = static_cast<f32>(luaL_optnumber(L, 4, 0));
    f32 delta = static_cast<f32>(luaL_optnumber(L, 5, 0));
    const ui::UILayout layout = ui::read_ui_rect_layout(L, 1);
    wv->zoom_scale(ui::control_rect(layout.left, layout.top, layout.right, layout.bottom,
                                    layout.width, layout.height),
                   x, y, rotation, delta);
    return 0;
}


// worldview:SetBuildGhost(bp_id) — show placement preview for blueprint
static int worldview_SetBuildGhost(lua_State* L) {
    auto* sim = get_sim(L);
    if (!sim || !lua_isstring(L, 2)) return 0;

    std::string bp_id = lua_tostring(L, 2);
    f32 size_x = 1.0f, size_z = 1.0f;

    // Read footprint from blueprint table
    if (blueprints::push_blueprint(L, bp_id)) {
        int bp = lua_gettop(L);
        lua_pushstring(L, "Footprint");
        lua_rawget(L, bp);
        if (lua_istable(L, -1)) {
            int fp = lua_gettop(L);
            lua_pushstring(L, "SizeX");
            lua_rawget(L, fp);
            if (lua_isnumber(L, -1)) size_x = static_cast<f32>(lua_tonumber(L, -1));
            lua_pop(L, 1);
            lua_pushstring(L, "SizeZ");
            lua_rawget(L, fp);
            if (lua_isnumber(L, -1)) size_z = static_cast<f32>(lua_tonumber(L, -1));
            lua_pop(L, 1);
        }
        lua_pop(L, 2); // Footprint, bp table
    }

    sim->set_build_ghost(bp_id, size_x, size_z);
    return 0;
}

// worldview:ClearBuildGhost() — hide placement preview
static int worldview_ClearBuildGhost(lua_State* L) {
    auto* sim = get_sim(L);
    if (sim) sim->clear_build_ghost();
    return 0;
}

// clang-format off
const MethodEntry ui_worldview_methods[] = {
    {"CameraReset", worldview_CameraReset},
    {"EnableResourceRendering", worldview_EnableResourceRendering},
    {"GetRightMouseButtonOrder", worldview_GetRightMouseButtonOrder},
    {"GetsGlobalCameraCommands", worldview_GetsGlobalCameraCommands},
    {"HasHighlightCommand", worldview_HasHighlightCommand},
    {"IsCartographic", worldview_IsCartographic},
    {"IsInputLocked", worldview_IsInputLocked},
    {"IsResourceRenderingEnabled", worldview_IsResourceRenderingEnabled},
    {"LockInput", worldview_LockInput},
    {"SetCartographic", worldview_SetCartographic},
    {"SetCustomRender", worldview_SetCustomRender},
    {"SetHighlightEnabled", worldview_SetHighlightEnabled},
    {"ShowConvertToPatrolCursor", worldview_ShowConvertToPatrolCursor},
    {"UnlockInput", worldview_UnlockInput},
    {"ZoomScale", worldview_ZoomScale},
    {"SetBuildGhost", worldview_SetBuildGhost},
    {"ClearBuildGhost", worldview_ClearBuildGhost},
    {nullptr, nullptr},
};
// clang-format on

// --- Camera methods (M136a) ---


// The camera's methods are the UI bindings' (M217f/g), added to this class.
// clang-format off
const MethodEntry camera_methods[] = {
    {nullptr, nullptr},
};
// clang-format on

} // namespace osc::lua
