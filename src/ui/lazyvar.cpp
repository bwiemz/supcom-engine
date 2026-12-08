#include "ui/lazyvar.hpp"

#include <array>
#include <cstring>

extern "C" {
#include <lhost.h>
#include <lua.h>
}

namespace osc::ui {

namespace {

constexpr std::array<const char*, 7> kUiLayoutFieldNames = {
    "Left", "Top", "Right", "Bottom", "Width", "Height", "Depth",
};

/// Map a standard layout field name to its index 0..6, or -1 if other.
int ui_layout_field_index(const char* field) {
    if (!field) return -1;
    switch (field[0]) {
    case 'L': return std::strcmp(field, "Left") == 0 ? 0 : -1;
    case 'T': return std::strcmp(field, "Top") == 0 ? 1 : -1;
    case 'R': return std::strcmp(field, "Right") == 0 ? 2 : -1;
    case 'B': return std::strcmp(field, "Bottom") == 0 ? 3 : -1;
    case 'W': return std::strcmp(field, "Width") == 0 ? 4 : -1;
    case 'H': return std::strcmp(field, "Height") == 0 ? 5 : -1;
    case 'D': return std::strcmp(field, "Depth") == 0 ? 6 : -1;
    default: return -1;
    }
}

/// Evaluate a LazyVar or number already pushed on top of L's stack (pops it).
f32 eval_lazyvar_top(lua_State* L) {
    if (lua_isnumber(L, -1)) {
        const f32 val = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return val;
    }
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return 0.0f;
    }
    // Moho's CScriptLazyVar_float::GetValue: its value, [1], while it is
    // clean; called (__call) only when dirty, to compute it.
    lua_rawgeti(L, -1, 1);
    if (!lua_isnil(L, -1)) {
        const f32 val = static_cast<f32>(lua_tonumber(L, -1));
        lua_pop(L, 2);
        return val;
    }
    lua_pop(L, 1);
    if (lua_pcall(L, 0, 1, 0) != 0) {
        lua_pop(L, 1);
        return 0.0f;
    }
    const f32 val = static_cast<f32>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return val;
}

f32 eval_ui_layout_field(lua_State* L, int abs_idx, unsigned int bit) {
    lua_pushhostkey(L, LUA_HOSTKEY_UI_LEFT + static_cast<int>(bit), kUiLayoutFieldNames[bit]);
    lua_rawget(L, abs_idx);
    return eval_lazyvar_top(L);
}

UILayout read_ui_layout_masked(lua_State* L, int table_idx, unsigned int want_mask) {
    if (table_idx < 0) {
        table_idx = lua_gettop(L) + table_idx + 1;
    }

    float vals[7] = {};
    const unsigned int dirty = lua_read_ui_layout(L, table_idx, want_mask, vals);
    if (dirty != 0u) {
        // Re-read from the first dirty field onward in exact Left..Depth order
        // so any SetDirty() side effect from a Lua __call stays 100% coherent.
        bool seen_dirty = false;
        for (unsigned int i = 0u; i < 7u; ++i) {
            const unsigned int bit = 1u << i;
            if ((want_mask & bit) == 0u) continue;
            if ((dirty & bit) != 0u) seen_dirty = true;
            if (seen_dirty) {
                vals[i] = eval_ui_layout_field(L, table_idx, i);
            }
        }
    }

    return {vals[0], vals[1], vals[2], vals[3], vals[4], vals[5], vals[6]};
}

} // namespace

f32 read_lazyvar(lua_State* L, int table_idx, const char* field) {
    if (table_idx < 0) {
        table_idx = lua_gettop(L) + table_idx + 1;
    }

    const int slot = ui_layout_field_index(field);
    if (slot >= 0) {
        float vals[7] = {};
        const unsigned int u_slot = static_cast<unsigned int>(slot);
        const unsigned int dirty = lua_read_ui_layout(L, table_idx, 1u << u_slot, vals);
        if (dirty == 0u) return vals[u_slot];
        return eval_ui_layout_field(L, table_idx, u_slot);
    }

    lua_pushstring(L, field);
    lua_rawget(L, table_idx);
    return eval_lazyvar_top(L);
}

UILayout read_ui_layout(lua_State* L, int table_idx) {
    return read_ui_layout_masked(L, table_idx, LUA_UILAYOUT_ALL);
}

UILayout read_ui_rect_layout(lua_State* L, int table_idx) {
    return read_ui_layout_masked(L, table_idx, LUA_UILAYOUT_RECT);
}

} // namespace osc::ui
