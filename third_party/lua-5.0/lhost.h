/*
** OpenSupCom: what the host keeps with a Lua state, shared by all its
** threads (lstate.h's global_State):
** - one pointer of its own (lua_sethostdata), as the engine keeps the sim a
**   state belongs to;
** - the keys its bindings read on nearly every call ("_c_object"...), each
**   interned once and kept (lua_pushhostkey), so a push hashes nothing.
**
** Apart from lua.h, so that a change here rebuilds only what uses it.
*/

#ifndef lhost_h
#define lhost_h

#include <stdint.h>

#include "lua.h"

#ifdef __cplusplus
extern "C" {
#endif

/* How many keys a state keeps (covers core sim/entity/category keys,
   ThreadManager keys _c_ref/_c_serial/__osc_thread_mt, and UI layout keys
   Left/Top/Right/Bottom/Width/Height/Depth with room to grow). */
#define LUA_HOSTKEYS	32

LUA_API void  lua_sethostdata (lua_State *L, void *p);
LUA_API void *lua_gethostdata (lua_State *L);

/* Push the string `s' as key `k' (0 <= k < LUA_HOSTKEYS): the state interns
   it on its first push and keeps it for its life (the collector marks it as
   a root), and later pushes reuse it. A key is always the same string. The
   value is the one lua_pushstring(L, s) pushes, and the push may collect as
   that one may. */
LUA_API void  lua_pushhostkey (lua_State *L, int k, const char *s);

/* Cache the Vector metatable (at stack index `idx', or nil / 0 to clear) in
   global_State so lua_pushvec3 attaches it without a registry lookup. */
LUA_API void  lua_set_vector_mt (lua_State *L, int idx);

/* Allocate a 3-element array table directly (1 allocation, 0 rehashes),
   populate array[0..2] with (x, y, z), attach the cached vector metatable if
   set, and push it onto the stack. */
LUA_API void  lua_pushvec3 (lua_State *L, double x, double y, double z);

/* Return bitmask flags for lua_get_cobject. */
#define LUA_COBJECT_TABLE   (1u << 0u)  /* stack slot is a table */
#define LUA_COBJECT_OBJ     (1u << 1u)  /* _c_object userdata found */
#define LUA_COBJECT_SIMGEN  (1u << 2u)  /* _c_sim_gen number found */
#define LUA_COBJECT_CUNIT   (1u << 3u)  /* _c_unit userdata found */

/* Fused direct Table* lookup of _c_object, _c_sim_gen, and _c_unit with zero
   stack pushes/pops and zero luaC_checkGC. Any output pointer may be NULL to
   skip probing that field. Returns 0 if `idx' is not a table, otherwise a
   bitmask of LUA_COBJECT_* flags indicating which requested fields were found. */
LUA_API unsigned int lua_get_cobject (lua_State *L, int idx, void **out_obj,
                                      uint64_t *out_sim_gen, void **out_cunit);

/* Monotonic epoch bumped at the very start of every luaC_collectgarbage (before
   mark/sweep) and on snapshot unpersist: prevents const Table* ABA reuse across
   collections and lazy sweeps. */
LUA_API uint64_t osc_lua_gc_epoch (lua_State *L);

/* Register the category metatable (at stack index `idx', or nil / 0 to clear)
   whose instances bump osc_lua_category_write_epoch on table mutation. */
LUA_API void     osc_lua_set_category_mt (lua_State *L, int idx);

/* Monotonic epoch bumped whenever luaH_set / luaH_setnum / lua_setmetatable
   mutates a table carrying the registered category metatable, or when the
   category metatable itself is registered/changed or a snapshot loads. */
LUA_API uint64_t osc_lua_category_write_epoch (lua_State *L);

/* Hostkey slot indices matching osc::sim::LuaKey::UiLeft..UiDepth (11..17). */
#define LUA_HOSTKEY_UI_LEFT    11
#define LUA_HOSTKEY_UI_TOP     12
#define LUA_HOSTKEY_UI_RIGHT   13
#define LUA_HOSTKEY_UI_BOTTOM  14
#define LUA_HOSTKEY_UI_WIDTH   15
#define LUA_HOSTKEY_UI_HEIGHT  16
#define LUA_HOSTKEY_UI_DEPTH   17

/* Bitmask of which UI layout fields (Left..Depth) to read / which were dirty. */
#define LUA_UILAYOUT_LEFT      (1u << 0u)
#define LUA_UILAYOUT_TOP       (1u << 1u)
#define LUA_UILAYOUT_RIGHT     (1u << 2u)
#define LUA_UILAYOUT_BOTTOM    (1u << 3u)
#define LUA_UILAYOUT_WIDTH     (1u << 4u)
#define LUA_UILAYOUT_HEIGHT    (1u << 5u)
#define LUA_UILAYOUT_DEPTH     (1u << 6u)
#define LUA_UILAYOUT_RECT      (LUA_UILAYOUT_LEFT | LUA_UILAYOUT_TOP | \
                                LUA_UILAYOUT_RIGHT | LUA_UILAYOUT_BOTTOM | \
                                LUA_UILAYOUT_WIDTH | LUA_UILAYOUT_HEIGHT)
#define LUA_UILAYOUT_ALL       (LUA_UILAYOUT_RECT | LUA_UILAYOUT_DEPTH)

/* Fused direct Table* reader for UI layout LazyVars ("Left".."Depth" in
   hostkey slots 11..17) with zero stack push/pop and zero string hashing.
   For each bit i set in `want_mask` (0..6): writes the clean value (plain
   number, numeric string, or LazyVar table's clean lv[1]) into `out[i]`, or
   sets bit i in the returned dirty mask when lv[1] is nil so the caller can
   invoke the LazyVar's __call in Lua. */
LUA_API unsigned int lua_read_ui_layout (lua_State *L, int idx,
                                         unsigned int want_mask,
                                         float out[7]);

#ifdef __cplusplus
}
#endif

#endif
