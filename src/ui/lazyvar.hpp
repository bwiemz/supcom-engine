#pragma once

#include "core/types.hpp"

struct lua_State;

namespace osc::ui {

/// Evaluated layout fields for a UI control.
struct UILayout {
    f32 left = 0.0f;
    f32 top = 0.0f;
    f32 right = 0.0f;
    f32 bottom = 0.0f;
    f32 width = 0.0f;
    f32 height = 0.0f;
    f32 depth = 0.0f;
};

/// A control's LazyVar (Left, Depth, ...) from its Lua table at `table_idx`:
/// the var's value, a plain number as it is, else 0.
f32 read_lazyvar(lua_State* L, int table_idx, const char* field);

/// Read all 7 layout LazyVars (Left..Depth) from `table_idx` in one fast pass
/// using pre-interned host keys. Clean LazyVars read lv[1] directly without
/// Lua calls; dirty ones fall back to Lua __call in exact Left..Depth order
/// (100% coherent with pure-Lua SetDirty()).
UILayout read_ui_layout(lua_State* L, int table_idx);

/// Same as read_ui_layout, reading only the 6 rect fields (Left..Height)
/// without evaluating Depth.
UILayout read_ui_rect_layout(lua_State* L, int table_idx);

} // namespace osc::ui
