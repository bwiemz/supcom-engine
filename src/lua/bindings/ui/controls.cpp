// UI controls: control, frame, bitmap, border, dragger, cursor, movie and
// histogram.
// Split out of moho_bindings.cpp by class (M191 step 2); what the files
// share is declared in lua/moho_bindings_internal.hpp.

#include "lua/moho_bindings.hpp"
#include "lua/moho_bindings_internal.hpp"
#include "ui/keyboard_focus.hpp"
#include "lua/lua_stubs.hpp"
#include "lua/arg_count.hpp"
#include "core/dmath.hpp"
#include "sim/blueprint_categories.hpp"
#include "lua/category_utils.hpp"
#include "video/movie_player.hpp"
#include "map/scmap_parser.hpp"
#include "lua/factory_queue.hpp"
#include "lua/order_helpers.hpp"
#include "lua/lua_state.hpp"
#include "ui/lazyvar.hpp"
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

/// Destroy `ctrl` as Moho's Control:Destroy does: its children first, then
/// itself. Each runs its OnDestroy (a class method, so looked up through
/// the class), loses its _c_object, leaves the tree and is marked destroyed.
static void destroy_control_tree(lua_State* L, ui::UIControlRegistry* reg,
                                 ui::UIControl* ctrl) {
    // Scripts destroy things from OnDestroy (themselves, their parent);
    // marking the teardown first makes those calls no-ops rather than a
    // second OnDestroy and a registry ref freed twice.
    ctrl->set_destroying();
    const std::vector<ui::UIControl*> children = ctrl->children();
    for (auto* child : children)
        if (child && !child->destroyed() && !child->destroying())
            destroy_control_tree(L, reg, child);

    const int ref = ctrl->lua_table_ref();
    if (ref >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
        const int tbl = lua_gettop(L);
        lua_pushstring(L, "OnDestroy");
        lua_gettable(L, tbl);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, tbl);
            if (lua_pcall(L, 1, 0, 0) != 0) {
                spdlog::warn("OnDestroy error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        // Null out _c_object to prevent use-after-destroy
        lua_pushstring(L, "_c_object");
        lua_pushlightuserdata(L, nullptr);
        lua_rawset(L, tbl);
        lua_pop(L, 1);
    }

    // The main world view is published for GetMouseWorldPos / GetCamera.
    lua_pushstring(L, "__osc_world_view");
    lua_rawget(L, LUA_REGISTRYINDEX);
    const bool was_world_view = lua_touserdata(L, -1) == ctrl;
    lua_pop(L, 1);
    if (was_world_view) {
        lua_pushstring(L, "__osc_world_view");
        lua_pushnil(L);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }

    ctrl->set_parent(nullptr);
    ctrl->clear_children();
    if (ctrl->scrollable_ref() >= 0) {
        luaL_unref(L, LUA_REGISTRYINDEX, ctrl->scrollable_ref());
        ctrl->set_scrollable_ref(LUA_NOREF);
    }
    if (ref >= 0) {
        ctrl->set_lua_table_ref(LUA_NOREF);
        luaL_unref(L, LUA_REGISTRYINDEX, ref);
    }
    reg->destroy(ctrl->control_id());
}

/// The root frame (GetFrame(0)), or null.
static ui::UIControl* root_frame(lua_State* L) {
    lua_pushstring(L, "__osc_root_frame");
    lua_rawget(L, LUA_REGISTRYINDEX);
    ui::UIControl* root = nullptr;
    if (lua_istable(L, -1)) {
        lua_pushstring(L, "_c_object");
        lua_rawget(L, -2);
        root = static_cast<ui::UIControl*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return root;
}

/// Destroy each of `ctrl`'s children, as Moho's CMauiControl::ClearChildren
/// does: every one, each with its OnDestroy.
static void destroy_children(lua_State* L, ui::UIControlRegistry* reg, ui::UIControl* ctrl) {
    // A snapshot: each child leaves ctrl's list as it is destroyed.
    const auto& live = ctrl->children();
    const std::vector<ui::UIControl*> children(live.begin(), live.end());
    for (auto* child : children)
        if (child && !child->destroyed() && !child->destroying())
            destroy_control_tree(L, reg, child);
}

static int control_Destroy(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl || ctrl->destroyed() || ctrl->destroying()) return 0;
    auto* reg = get_ui_registry(L);
    if (!reg) return 0;
    // The root frame outlives every game: retail's Load and replay dialogs
    // destroy the control they were opened over as they leave for the next
    // game, and in a game that is GetFrame(0). What it holds goes.
    if (ctrl == root_frame(L)) {
        destroy_children(L, reg, ctrl);
        return 0;
    }
    destroy_control_tree(L, reg, ctrl);
    return 0;
}

// Moho's ClearFrame(head) (faf-re cfunc_ClearFrameL; CUIManager::
// ClearChildren): every control in the head's root frame is destroyed, or in
// every head's for nil. A head that isn't one does nothing; the engine draws
// head 0 alone (retail's multihead.lua clears head 1).
int l_ClearFrame(lua_State* L) {
    const int n = lua_gettop(L);
    if (n >= 2) {
        return arg_range_error(
            L,
            "ClearFrame(int head) - destroy all controls in frame, nil head will clear all frames",
            0, 1, n);
    }
    lua_settop(L, 1);
    auto* reg = get_ui_registry(L);
    ui::UIControl* root = reg ? root_frame(L) : nullptr;
    if (!root) {
        return luaL_error(L, "UI layer has not been initialized.");
    }
    const int head = lua_isnil(L, 1) ? -1 : static_cast<int>(lua_tonumber(L, 1));
    if (head == -1 || head == 0) {
        destroy_children(L, reg, root);
    }
    return 0;
}

static int control_GetParent(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl || !ctrl->parent()) {
        lua_pushnil(L);
        return 1;
    }
    auto* parent = ctrl->parent();
    if (parent->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, parent->lua_table_ref());
    } else {
        lua_pushnil(L);
    }
    return 1;
}

static int control_SetParent(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    auto* new_parent = check_control(L, 2);
    ctrl->set_parent(new_parent);
    return 0;
}

static int control_ClearChildren(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl || ctrl->destroyed()) return 0;
    if (auto* reg = get_ui_registry(L)) {
        destroy_children(L, reg, ctrl);
    } else {
        ctrl->clear_children();
    }
    return 0;
}

/// Moho's CMauiControl::OnHide: the control's OnHide(self, hidden); true
/// when it keeps the control as it is.
static bool call_on_hide(lua_State* L, ui::UIControl& ctrl, bool hidden) {
    const int ref = ctrl.lua_table_ref();
    if (ref < 0) return false;
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return false;
    }
    lua_pushstring(L, "OnHide");
    lua_gettable(L, -2);
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 2);
        return false;
    }
    lua_pushvalue(L, -2); // self
    lua_pushboolean(L, hidden ? 1 : 0);
    bool kept = false;
    if (lua_pcall(L, 2, 1, 0) == 0) {
        kept = lua_toboolean(L, -1) != 0;
    } else {
        const char* err = lua_tostring(L, -1);
        spdlog::warn("OnHide: {}", err ? err : "(error)");
    }
    lua_pop(L, 2); // its result (or error), the control's table
    return kept;
}

/// Moho's CMauiControl::SetHidden, which Hide and Show call too: OnHide
/// first -- true leaves the control and its children as they are (FAF's
/// combo keeps a closed list hidden as its row is shown) -- else the
/// control's flag, then each child the same way. (A Window keeps its border
/// in a group beside it, which its OnHide hides with it. A Grid's OnHide
/// keeps its cells as they are; it is drawn and hit-tested by each
/// control's own flag, so they show.)
static void set_hidden(lua_State* L, ui::UIControl& ctrl, bool hidden) {
    if (call_on_hide(L, ctrl, hidden)) {
        return;
    }
    ctrl.set_hidden(hidden);
    const std::vector<ui::UIControl*> children = ctrl.children(); // a callback may change them
    for (ui::UIControl* child : children) {
        if (child && !child->destroyed()) set_hidden(L, *child, hidden);
    }
}

void attach_to_parent(lua_State* L, ui::UIControl& ctrl, ui::UIControl& parent) {
    ctrl.set_parent(&parent);
    set_hidden(L, ctrl, parent.hidden());
}

static int control_Show(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) set_hidden(L, *ctrl, false);
    return 0;
}

static int control_Hide(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) set_hidden(L, *ctrl, true);
    return 0;
}

static int control_SetHidden(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) set_hidden(L, *ctrl, lua_toboolean(L, 2) != 0);
    return 0;
}

static int control_IsHidden(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushboolean(L, ctrl && ctrl->hidden());
    return 1;
}

static void disable_hit_test(ui::UIControl* ctrl, bool recursive) {
    ctrl->set_hit_test_disabled(true);
    if (recursive) {
        for (auto* child : ctrl->children()) {
            disable_hit_test(child, true);
        }
    }
}

static int control_DisableHitTest(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) {
        disable_hit_test(ctrl, lua_toboolean(L, 2) != 0);
    }
    return 0;
}

static int control_EnableHitTest(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_hit_test_disabled(false);
    return 0;
}

static int control_IsHitTestDisabled(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushboolean(L, ctrl && ctrl->hit_test_disabled());
    return 1;
}

static void set_alpha_recursive(ui::UIControl* ctrl, f32 a) {
    ctrl->set_alpha(a);
    for (auto* child : ctrl->children())
        set_alpha_recursive(child, a);
}

static int control_SetAlpha(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    f32 a = static_cast<f32>(luaL_checknumber(L, 2));
    bool apply_children = lua_toboolean(L, 3) != 0;
    ctrl->set_alpha(a);
    if (apply_children) {
        for (auto* child : ctrl->children())
            set_alpha_recursive(child, a);
    }
    return 0;
}

static int control_GetAlpha(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushnumber(L, ctrl ? ctrl->alpha() : 1.0);
    return 1;
}

static int control_SetRenderPass(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_render_pass(static_cast<i32>(luaL_checknumber(L, 2)));
    return 0;
}

static int control_GetRenderPass(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushnumber(L, ctrl ? ctrl->render_pass() : 0);
    return 1;
}

static int control_AcquireKeyboardFocus(lua_State* L) {
    auto* ctrl = check_control(L);
    auto* reg = get_ui_registry(L);
    if (!ctrl || !reg) return 0;

    // The control that had it hears OnKeyboardFocusChange (Moho's
    // MAUI_SetKeyboardFocus); OnLoseKeyboardFocus is a press elsewhere's.
    ui::set_keyboard_focus(L, *reg, ctrl, lua_toboolean(L, 2) != 0);
    return 0;
}

static int control_AbandonKeyboardFocus(lua_State* L) {
    auto* ctrl = check_control(L);
    auto* reg = get_ui_registry(L);
    if (!ctrl || !reg) return 0;

    ui::abandon_keyboard_focus(L, *reg, ctrl);
    return 0;
}

static int control_NeedsFrameUpdate(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushboolean(L, ctrl && ctrl->needs_frame_update());
    return 1;
}

static int control_SetNeedsFrameUpdate(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_needs_frame_update(lua_toboolean(L, 2) != 0);
    return 0;
}

static int control_SetName(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    const char* n = luaL_checkstring(L, 2);
    ctrl->set_name(n ? n : "");
    return 0;
}

static int control_GetName(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) {
        lua_pushstring(L, ctrl->name().c_str());
    } else {
        lua_pushstring(L, "");
    }
    return 1;
}

static int control_Dump(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) {
        spdlog::info("UIControl#{} '{}' hidden={} alpha={:.2f} hit_test_disabled={} "
                     "needs_update={} children={}",
                     ctrl->control_id(), ctrl->name(), ctrl->hidden(),
                     ctrl->alpha(), ctrl->hit_test_disabled(),
                     ctrl->needs_frame_update(),
                     ctrl->children().size());
    }
    return 0;
}

static int control_GetRootFrame(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) { lua_pushnil(L); return 1; }
    // Walk up parent chain to root
    auto* root = ctrl;
    while (root->parent()) root = root->parent();
    if (root->lua_table_ref() >= 0) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, root->lua_table_ref());
    } else {
        lua_pushnil(L);
    }
    return 1;
}

/// HitTest(x, y): whether the point is within the control's bounds, Left
/// and Top in, Right and Bottom out (Moho's CMauiControl::HitTest; FAF finds
/// the world view under the mouse so).
static int control_HitTest(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl || !lua_istable(L, 1)) {
        lua_pushboolean(L, 0);
        return 1;
    }
    const f32 x = static_cast<f32>(luaL_checknumber(L, 2));
    const f32 y = static_cast<f32>(luaL_checknumber(L, 3));
    const bool inside = x >= ui::read_lazyvar(L, 1, "Left") &&
                        ui::read_lazyvar(L, 1, "Right") > x && y >= ui::read_lazyvar(L, 1, "Top") &&
                        ui::read_lazyvar(L, 1, "Bottom") > y;
    lua_pushboolean(L, inside ? 1 : 0);
    return 1;
}

static int control_Disable(lua_State* L) {
    if (!lua_istable(L, 1)) return 0;
    lua_pushstring(L, "_isDisabled");
    lua_pushboolean(L, 1);
    lua_rawset(L, 1);
    return 0;
}

static int control_Enable(lua_State* L) {
    if (!lua_istable(L, 1)) return 0;
    lua_pushstring(L, "_isDisabled");
    lua_pushboolean(L, 0);
    lua_rawset(L, 1);
    return 0;
}

/// ApplyFunction(func): func(self), then func(child) for each of its
/// children -- not theirs, as Moho's CMauiControl::ApplyFunction (FAF's
/// ACUButton hides its parts so in its OnHide). An error is the caller's.
static int control_ApplyFunction(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_pushvalue(L, 2);
    lua_pushvalue(L, 1);
    lua_call(L, 1, 0);
    const std::vector<ui::UIControl*> children = ctrl->children(); // func may change them
    for (ui::UIControl* child : children) {
        if (!child || child->destroyed() || child->lua_table_ref() < 0) continue;
        lua_pushvalue(L, 2);
        lua_rawgeti(L, LUA_REGISTRYINDEX, child->lua_table_ref());
        lua_call(L, 1, 0);
    }
    return 0;
}

static int control_IsDisabled(lua_State* L) {
    if (!lua_istable(L, 1)) { lua_pushboolean(L, 0); return 1; }
    lua_pushstring(L, "_isDisabled");
    lua_rawget(L, 1);
    lua_pushboolean(L, lua_toboolean(L, -1));
    lua_replace(L, -2);
    return 1;
}

// clang-format off
const MethodEntry ui_control_methods[] = {
    {"ApplyFunction",           control_ApplyFunction},
    {"Destroy",                 control_Destroy},
    {"GetParent",               control_GetParent},
    {"SetParent",               control_SetParent},
    {"ClearChildren",           control_ClearChildren},
    {"Show",                    control_Show},
    {"Hide",                    control_Hide},
    {"SetHidden",               control_SetHidden},
    {"IsHidden",                control_IsHidden},
    {"DisableHitTest",          control_DisableHitTest},
    {"EnableHitTest",           control_EnableHitTest},
    {"IsHitTestDisabled",       control_IsHitTestDisabled},
    {"SetAlpha",                control_SetAlpha},
    {"GetAlpha",                control_GetAlpha},
    {"SetRenderPass",           control_SetRenderPass},
    {"GetRenderPass",           control_GetRenderPass},
    {"AcquireKeyboardFocus",    control_AcquireKeyboardFocus},
    {"AbandonKeyboardFocus",    control_AbandonKeyboardFocus},
    {"NeedsFrameUpdate",        control_NeedsFrameUpdate},
    {"SetNeedsFrameUpdate",     control_SetNeedsFrameUpdate},
    {"SetName",                 control_SetName},
    {"GetName",                 control_GetName},
    {"Dump",                    control_Dump},
    {"GetRootFrame",            control_GetRootFrame},
    {"HitTest",                 control_HitTest},
    {"Disable",                 control_Disable},
    {"Enable",                  control_Enable},
    {"IsDisabled",              control_IsDisabled},
    {nullptr, nullptr},
};
// clang-format on

static f32 topmost_depth(lua_State* L, const ui::UIControl& ctrl) {
    f32 top = 0.0f;
    for (const auto* child : ctrl.children()) {
        if (!child || child->destroyed() || child->destroying()) {
            continue;
        }
        if (child->lua_table_ref() >= 0) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, child->lua_table_ref());
            top = std::max(top, ui::read_lazyvar(L, -1, "Depth"));
            lua_pop(L, 1);
        }
        top = std::max(top, topmost_depth(L, *child));
    }
    return top;
}

// The deepest of the frame's controls, hidden ones and theirs too, as Moho's
static int frame_GetTopmostDepth(lua_State* L) {
    auto* frame = check_control(L);
    lua_pushnumber(L, frame ? topmost_depth(L, *frame) : 0.0f);
    return 1;
}

// The head the frame stands for (faf-re cfunc_CMauiFrameGetTargetHeadL)
static int frame_GetTargetHead(lua_State* L) {
    if (lua_gettop(L) != 1) {
        return arg_count_error(L, "int GetTargetHead()", 1, lua_gettop(L));
    }
    auto* frame = check_control(L);
    lua_pushnumber(L, frame ? static_cast<lua_Number>(frame->target_head()) : 0);
    return 1;
}

// Moho's CMauiFrame:SetTargetHead (faf-re cfunc_CMauiFrameSetTargetHeadL,
// 0x00796C10): a number, truncated, stored for GetTargetHead; the frame is
// returned. Scripts read it as GetFrame(GetRootFrame():GetTargetHead()).
static int frame_SetTargetHead(lua_State* L) {
    if (lua_gettop(L) != 2) {
        return arg_count_error(L, "CMauiFrame:SetTargetHead(targetHead)", 2, lua_gettop(L));
    }
    auto* frame = check_control(L);
    if (lua_type(L, 2) != LUA_TNUMBER) {
        return arg_type_error(L, 2, "number");
    }
    if (frame) {
        frame->set_target_head(static_cast<i32>(lua_tonumber(L, 2)));
    }
    lua_settop(L, 1);
    return 1;
}

// clang-format off
const MethodEntry ui_frame_methods[] = {
    {"GetTopmostDepth",         frame_GetTopmostDepth},
    {"GetTargetHead",           frame_GetTargetHead},
    {"SetTargetHead",           frame_SetTargetHead},
    {nullptr, nullptr},
};
// clang-format on

/// Set a bitmap's BitmapWidth/BitmapHeight LazyVars (self at `self_idx`).
static void set_bitmap_size(lua_State* L, int self_idx, i32 width, i32 height) {
    if (!lua_istable(L, self_idx)) return;
    for (const auto& [name, value] :
         {std::pair{"BitmapWidth", width}, std::pair{"BitmapHeight", height}}) {
        lua_pushstring(L, name);
        lua_rawget(L, self_idx);
        if (lua_istable(L, -1)) {
            lua_pushstring(L, "Set");
            lua_gettable(L, -2);
            if (lua_isfunction(L, -1)) {
                lua_pushvalue(L, -2); // the LazyVar
                lua_pushnumber(L, static_cast<lua_Number>(value));
                if (lua_pcall(L, 2, 0, 0) != 0) lua_pop(L, 1); // (its error)
            } else {
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1); // the LazyVar
    }
}

/// Moho's CMauiBitmap::SetForwardPattern: each of `textures` in turn.
static std::vector<i32> forward_pattern(i32 textures) {
    std::vector<i32> pattern;
    pattern.reserve(textures > 0 ? static_cast<size_t>(textures) : 0);
    for (i32 i = 0; i < textures; ++i) pattern.push_back(i);
    return pattern;
}

static int bitmap_SetNewTexture(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    i32 border = 1;
    if (lua_type(L, 3) == LUA_TNUMBER) border = static_cast<i32>(lua_tonumber(L, 3));
    ctrl->set_texture_border(border);

    if (lua_type(L, 2) == LUA_TTABLE) {
        // Array of filenames
        std::vector<std::string> textures;
        int n = luaL_getn(L, 2);
        for (int i = 1; i <= n; i++) {
            lua_rawgeti(L, 2, i);
            if (lua_type(L, -1) == LUA_TSTRING)
                textures.emplace_back(lua_tostring(L, -1));
            lua_pop(L, 1);
        }
        ctrl->set_textures(std::move(textures));
        if (!ctrl->textures().empty()) {
            ctrl->set_texture_path(ctrl->textures()[0]);
            auto [w, h] = ui_texture_dimensions(L, ctrl->texture_path());
            ctrl->set_bitmap_width(w);
            ctrl->set_bitmap_height(h);
        }
        ctrl->set_has_solid_color(false);
    } else if (lua_type(L, 2) == LUA_TSTRING) {
        std::string path = lua_tostring(L, 2);
        ctrl->set_texture_path(path);
        ctrl->set_textures({path});
        auto [w, h] = ui_texture_dimensions(L, path);
        ctrl->set_bitmap_width(w);
        ctrl->set_bitmap_height(h);
        ctrl->set_has_solid_color(false);
    }
    // From the first frame, through the textures in turn (Moho's
    // SetNewTexture: SetFrame(0), then SetForwardPattern). Whether it plays,
    // and its frame's time, are left as they were.
    ctrl->set_current_frame(0);
    ctrl->set_frame_pattern(forward_pattern(ctrl->num_frames()));

    // The texture's size into its BitmapWidth/BitmapHeight LazyVars, as
    // CMauiBitmap::SetTexture sets them; Width and Height follow them
    // through retail's ResetLayout, unless a script set them itself (the
    // campaign's half-size faction icons, then given their disabled
    // texture).
    if (ctrl->bitmap_width() > 0 && ctrl->bitmap_height() > 0)
        set_bitmap_size(L, 1, ctrl->bitmap_width(), ctrl->bitmap_height());

    return 0;
}

/// Bitmap:InternalSetSolidColor(color): the colour in place of its textures
/// (Moho's clears the bitmap's texture batches and frame first). FAF's
/// construction panel clears a reused button's unit icon so; kept, the
/// icon showed over an enhancement's button.
static int bitmap_InternalSetSolidColor(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    if (lua_type(L, 2) == LUA_TSTRING) {
        u32 color = check_color(L, 2);
        ctrl->set_texture_path("");
        ctrl->set_textures({});
        ctrl->set_current_frame(0);
        ctrl->set_frame_pattern({0}); // the colour's one texture, in Moho
        ctrl->set_solid_color(color);
        ctrl->set_has_solid_color(true);
    }
    return 0;
}

static int bitmap_SetColorMask(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    if (lua_type(L, 2) == LUA_TSTRING) {
        u32 color = check_color(L, 2);
        ctrl->set_color_mask(color);
    }
    return 0;
}

static int bitmap_SetUV(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    f32 u0 = static_cast<f32>(lua_tonumber(L, 2));
    f32 v0 = static_cast<f32>(lua_tonumber(L, 3));
    f32 u1 = static_cast<f32>(lua_tonumber(L, 4));
    f32 v1 = static_cast<f32>(lua_tonumber(L, 5));
    ctrl->set_uv(u0, v0, u1, v1);
    return 0;
}

static int bitmap_SetTiled(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_tiled(lua_toboolean(L, 2) != 0);
    return 0;
}

static int bitmap_UseAlphaHitTest(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_alpha_hit_test(lua_toboolean(L, 2) != 0);
    return 0;
}

static int bitmap_BitmapWidth(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushnumber(L, ctrl ? ctrl->bitmap_width() : 0);
    return 1;
}

static int bitmap_BitmapHeight(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushnumber(L, ctrl ? ctrl->bitmap_height() : 0);
    return 1;
}

/// SetFrame(int): Moho's CMauiBitmap::SetFrame, the frame of its pattern
/// shown (0-based), clamped into the pattern. No callback runs, and the
/// frame's clock runs on.
static int bitmap_SetFrame(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) {
        const i32 last = std::max(static_cast<i32>(ctrl->frame_pattern().size()) - 1, 0);
        ctrl->set_current_frame(std::clamp(static_cast<i32>(lua_tonumber(L, 2)), 0, last));
    }
    return 0;
}

static int bitmap_GetFrame(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushnumber(L, ctrl ? ctrl->current_frame() : 0);
    return 1;
}

static int bitmap_GetNumFrames(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushnumber(L, ctrl ? ctrl->num_frames() : 0);
    return 1;
}

/// SetFrameRate(fps): a frame shows 1/fps seconds (Moho's
/// mFrameDurationSeconds, 1/12 until set).
static int bitmap_SetFrameRate(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_frame_rate(static_cast<f32>(lua_tonumber(L, 2)));
    return 0;
}

/// SetFramePattern({texture, ...}): Moho's CMauiBitmap::SetFramePattern
/// clamps each texture index into its textures, warning of one outside.
static int bitmap_SetFramePattern(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    if (!lua_istable(L, 2)) {
        spdlog::warn("Bitmap:SetFramePattern requires an array of integers!");
        return 0;
    }
    const i32 textures = ctrl->num_frames();
    std::vector<i32> pattern;
    int n = luaL_getn(L, 2);
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, 2, i);
        const i32 frame = static_cast<i32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        if (frame < 0)
            spdlog::warn("Bitmap:SetFramePattern - Negative frame index {} found in frame pattern.",
                         frame);
        else if (frame > textures - 1)
            spdlog::warn("Bitmap:SetFramePattern - Frame index {} found in frame pattern which is "
                         "larger than number of textures({}).",
                         frame, textures);
        pattern.push_back(std::max(std::min(frame, textures - 1), 0));
    }
    ctrl->set_frame_pattern(std::move(pattern));
    return 0;
}

static int bitmap_SetForwardPattern(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_frame_pattern(forward_pattern(ctrl->num_frames()));
    return 0;
}

static int bitmap_SetBackwardPattern(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    std::vector<i32> pattern;
    for (i32 i = ctrl->num_frames() - 1; i >= 0; i--) pattern.push_back(i);
    ctrl->set_frame_pattern(std::move(pattern));
    return 0;
}

/// SetPingPongPattern(): forward, then back to the first (0..n-1, n-2..0).
static int bitmap_SetPingPongPattern(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    const i32 n = ctrl->num_frames();
    std::vector<i32> pattern = forward_pattern(n);
    for (i32 i = n - 2; i >= 0; i--) pattern.push_back(i);
    ctrl->set_frame_pattern(std::move(pattern));
    return 0;
}

/// SetLoopPingPongPattern(): forward, then back short of the first, so
/// that looping repeats neither end (0..n-1, n-2..1). It sets no looping:
/// retail's Button calls Loop(true) after it.
static int bitmap_SetLoopPingPongPattern(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    const i32 n = ctrl->num_frames();
    std::vector<i32> pattern = forward_pattern(n);
    for (i32 i = n - 2; i > 0; i--) pattern.push_back(i);
    ctrl->set_frame_pattern(std::move(pattern));
    return 0;
}

/// Play(): Moho's plays only a bitmap of more than one texture (retail's
/// Button plays each texture it is given), and wants frame updates, where
/// UIDispatch runs its animation (CMauiBitmap::Frame).
static int bitmap_Play(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl && ctrl->textures().size() > 1) {
        ctrl->set_anim_playing(true);
        ctrl->set_needs_frame_update(true);
    }
    return 0;
}

/// Stop(): of more than one texture, Moho's stops playing and wanting
/// frame updates, then runs OnAnimationStopped.
static int bitmap_Stop(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl && ctrl->textures().size() > 1) {
        ctrl->set_anim_playing(false);
        ctrl->set_needs_frame_update(false);
        // Call OnAnimationStopped callback
        lua_pushstring(L, "OnAnimationStopped");
        lua_gettable(L, 1);
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, 1);
            if (lua_pcall(L, 1, 0, 0) != 0) {
                spdlog::warn("OnAnimationStopped error: {}", lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
    }
    return 0;
}

static int bitmap_Loop(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_anim_looping(lua_toboolean(L, 2) != 0);
    return 0;
}

static int bitmap_ShareTextures(lua_State* L) {
    auto* ctrl = check_control(L);
    auto* other = check_control(L, 2);
    if (ctrl && other) {
        ctrl->set_textures(std::vector<std::string>(other->textures()));
        ctrl->set_texture_path(other->texture_path());
        ctrl->set_bitmap_width(other->bitmap_width());
        ctrl->set_bitmap_height(other->bitmap_height());
        ctrl->set_texture_border(other->texture_border());
        if (ctrl->bitmap_width() > 0 && ctrl->bitmap_height() > 0)
            set_bitmap_size(L, 1, ctrl->bitmap_width(), ctrl->bitmap_height());
    }
    return 0;
}

// clang-format off
const MethodEntry ui_bitmap_methods[] = {
    {"SetNewTexture",           bitmap_SetNewTexture},
    {"InternalSetSolidColor",   bitmap_InternalSetSolidColor},
    {"SetColorMask",            bitmap_SetColorMask},
    {"SetUV",                   bitmap_SetUV},
    {"SetTiled",                bitmap_SetTiled},
    {"UseAlphaHitTest",         bitmap_UseAlphaHitTest},
    {"BitmapWidth",             bitmap_BitmapWidth},
    {"BitmapHeight",            bitmap_BitmapHeight},
    {"SetFrame",                bitmap_SetFrame},
    {"GetFrame",                bitmap_GetFrame},
    {"GetNumFrames",            bitmap_GetNumFrames},
    {"SetFrameRate",            bitmap_SetFrameRate},
    {"SetFramePattern",         bitmap_SetFramePattern},
    {"SetForwardPattern",       bitmap_SetForwardPattern},
    {"SetBackwardPattern",      bitmap_SetBackwardPattern},
    {"SetPingPongPattern",      bitmap_SetPingPongPattern},
    {"SetLoopPingPongPattern",  bitmap_SetLoopPingPongPattern},
    {"Play",                    bitmap_Play},
    {"Stop",                    bitmap_Stop},
    {"Loop",                    bitmap_Loop},
    {"ShareTextures",           bitmap_ShareTextures},
    {nullptr, nullptr},
};
// clang-format on

// ====================================================================
// M75: Border
// ====================================================================

static int border_SetNewTextures(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    if (lua_type(L, 2) == LUA_TSTRING)
        ctrl->set_border_tex_vert(lua_tostring(L, 2));
    if (lua_type(L, 3) == LUA_TSTRING)
        ctrl->set_border_tex_horiz(lua_tostring(L, 3));
    if (lua_type(L, 4) == LUA_TSTRING)
        ctrl->set_border_tex_ul(lua_tostring(L, 4));
    if (lua_type(L, 5) == LUA_TSTRING)
        ctrl->set_border_tex_ur(lua_tostring(L, 5));
    if (lua_type(L, 6) == LUA_TSTRING)
        ctrl->set_border_tex_ll(lua_tostring(L, 6));
    if (lua_type(L, 7) == LUA_TSTRING)
        ctrl->set_border_tex_lr(lua_tostring(L, 7));

    // Set BorderWidth/BorderHeight from UL corner texture dimensions
    if (!ctrl->border_tex_ul().empty()) {
        auto [w, h] = read_dds_dimensions(L, ctrl->border_tex_ul());
        if (w > 0 && h > 0 && lua_istable(L, 1)) {
            // Set BorderWidth LazyVar via lua_gettable (finds Set on metatable)
            lua_pushstring(L, "BorderWidth");
            lua_gettable(L, 1);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "Set");
                lua_gettable(L, -2);
                if (lua_isfunction(L, -1)) {
                    lua_pushvalue(L, -2); // LazyVar table as self
                    lua_pushnumber(L, static_cast<f64>(w));
                    lua_pcall(L, 2, 0, 0);
                } else {
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
            // Set BorderHeight LazyVar
            lua_pushstring(L, "BorderHeight");
            lua_gettable(L, 1);
            if (lua_istable(L, -1)) {
                lua_pushstring(L, "Set");
                lua_gettable(L, -2);
                if (lua_isfunction(L, -1)) {
                    lua_pushvalue(L, -2);
                    lua_pushnumber(L, static_cast<f64>(h));
                    lua_pcall(L, 2, 0, 0);
                } else {
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
        }
    }
    return 0;
}

static int border_SetSolidColor(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    if (lua_type(L, 2) == LUA_TSTRING) {
        u32 color = check_color(L, 2);
        ctrl->set_border_solid_color(color);
        ctrl->set_has_border_solid_color(true);
    }
    return 0;
}

// clang-format off
const MethodEntry ui_border_methods[] = {
    {"SetNewTextures", border_SetNewTextures},
    {"SetSolidColor",  border_SetSolidColor},
    {nullptr, nullptr},
};
// clang-format on

// ====================================================================
// M75: Dragger
// ====================================================================

static int dragger_Destroy(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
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
    return 0;
}

// clang-format off
const MethodEntry ui_dragger_methods[] = {
    {"Destroy", dragger_Destroy},
    {nullptr, nullptr},
};
// clang-format on

// ====================================================================
// M75: Cursor
// ====================================================================

static int cursor_SetNewTexture(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    if (lua_type(L, 2) == LUA_TSTRING) {
        std::string path = lua_tostring(L, 2);
        ctrl->set_cursor_texture(path);
        auto [w, h] = read_dds_dimensions(L, path);
        ctrl->set_bitmap_width(w);
        ctrl->set_bitmap_height(h);
    }
    f32 hx = lua_isnumber(L, 3) ? static_cast<f32>(lua_tonumber(L, 3)) : 0.0f;
    f32 hy = lua_isnumber(L, 4) ? static_cast<f32>(lua_tonumber(L, 4)) : 0.0f;
    ctrl->set_cursor_hotspot(hx, hy);
    return 0;
}

static int cursor_SetDefaultTexture(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    if (lua_type(L, 2) == LUA_TSTRING)
        ctrl->set_cursor_default_texture(lua_tostring(L, 2));
    f32 hx = lua_isnumber(L, 3) ? static_cast<f32>(lua_tonumber(L, 3)) : 0.0f;
    f32 hy = lua_isnumber(L, 4) ? static_cast<f32>(lua_tonumber(L, 4)) : 0.0f;
    ctrl->set_cursor_default_hotspot(hx, hy);
    return 0;
}

static int cursor_ResetToDefault(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    ctrl->set_cursor_texture(ctrl->cursor_default_texture());
    ctrl->set_cursor_hotspot(ctrl->cursor_default_hotspot_x(),
                              ctrl->cursor_default_hotspot_y());
    return 0;
}

static int cursor_Show(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    ctrl->set_cursor_visible(true);
    return 0;
}

static int cursor_Hide(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    ctrl->set_cursor_visible(false);
    return 0;
}

// clang-format off
const MethodEntry ui_cursor_methods[] = {
    {"SetNewTexture",     cursor_SetNewTexture},
    {"SetDefaultTexture", cursor_SetDefaultTexture},
    {"ResetToDefault",    cursor_ResetToDefault},
    {"Show",              cursor_Show},
    {"Hide",              cursor_Hide},
    {nullptr, nullptr},
};
// clang-format on

// ====================================================================
// Movie (M216a): Moho's CMauiMovie. The movie plays on its own clock
// (video::MoviePlayer); UIDispatch runs its Frame, the renderer draws it.
// ====================================================================

/// InternalSet(self, filename) -> ok: CMauiMovie::LoadFile. Replaces the
/// movie and publishes its size to MovieWidth/MovieHeight. On failure the
/// movie is gone and the control no longer plays.
static int movie_InternalSet(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    const char* path = lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : "";
    ctrl->set_movie_filename(path);
    ctrl->set_movie_player(nullptr);

    auto* vfs = lua::LuaState::get_vfs(L);
    auto file = vfs ? vfs->read_file(path) : std::nullopt;
    auto movie = std::make_unique<osc::video::MoviePlayer>();
    if (!file || !movie->open(std::move(*file))) {
        spdlog::warn("Error opening movie {}", path);
        ctrl->set_movie_playing(false);
        lua_pushboolean(L, 0);
        return 1;
    }
    set_lazyvar_value(L, 1, "MovieWidth", static_cast<f32>(movie->width()));
    set_lazyvar_value(L, 1, "MovieHeight", static_cast<f32>(movie->height()));
    ctrl->set_movie_player(std::move(movie));
    lua_pushboolean(L, 1);
    return 1;
}

static int movie_IsLoaded(lua_State* L) {
    auto* ctrl = check_control(L);
    lua_pushboolean(L, ctrl && ctrl->movie_player() && ctrl->movie_player()->loaded() ? 1 : 0);
    return 1;
}

/// Play(): playing, and wanting frame updates; without a movie the next
/// frame finishes it (Moho sets playing only when it has one).
static int movie_Play(lua_State* L) {
    auto* ctrl = check_control(L);
    if (!ctrl) return 0;
    ctrl->set_movie_playing(false);
    ctrl->set_needs_frame_update(true);
    if (auto* movie = ctrl->movie_player()) {
        movie->play();
        ctrl->set_movie_playing(true);
        ctrl->set_movie_stopped(false);
    }
    return 0;
}

/// Stop(): the movie pauses; the next frame runs OnStopped.
static int movie_Stop(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl && ctrl->movie_player()) {
        ctrl->set_movie_stopped(true);
        ctrl->movie_player()->pause();
    }
    return 0;
}

static int movie_Loop(lua_State* L) {
    auto* ctrl = check_control(L);
    if (ctrl) ctrl->set_movie_looping(lua_toboolean(L, 2) != 0);
    return 0;
}

/// GetFrameRate() / GetNumFrames(): the movie's (0 without one, where
/// Moho would fault).
static int movie_GetFrameRate(lua_State* L) {
    auto* ctrl = check_control(L);
    const auto* movie = ctrl ? ctrl->movie_player() : nullptr;
    lua_pushnumber(L, movie ? movie->frame_rate() : 0.0);
    return 1;
}

static int movie_GetNumFrames(lua_State* L) {
    auto* ctrl = check_control(L);
    const auto* movie = ctrl ? ctrl->movie_player() : nullptr;
    lua_pushnumber(L, movie ? movie->frame_count() : 0);
    return 1;
}

// clang-format off
const MethodEntry ui_movie_methods[] = {
    {"InternalSet",  movie_InternalSet},
    {"IsLoaded",     movie_IsLoaded},
    {"Play",         movie_Play},
    {"Stop",         movie_Stop},
    {"Loop",         movie_Loop},
    {"GetFrameRate", movie_GetFrameRate},
    {"GetNumFrames", movie_GetNumFrames},
    {nullptr, nullptr},
};
// clang-format on

// ====================================================================
// M75: Histogram (deprecated stub)
// ====================================================================

static int histogram_SetData(lua_State* L) {
    (void)L;
    return 0; // no-op
}

static int histogram_SetXIncrement(lua_State* L) {
    (void)L;
    return 0;
}

static int histogram_SetYIncrement(lua_State* L) {
    (void)L;
    return 0;
}

// clang-format off
const MethodEntry ui_histogram_methods[] = {
    {"SetData",       histogram_SetData},
    {"SetXIncrement", histogram_SetXIncrement},
    {"SetYIncrement", histogram_SetYIncrement},
    {nullptr, nullptr},
};
// clang-format on

} // namespace osc::lua
