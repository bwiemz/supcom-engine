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
   ThreadManager keys _c_ref/_c_serial/__osc_thread_mt, UI layout keys
   Left..Depth, and hot sim/unit/weapon/effect/damage/sound/layer keys). */
#define LUA_HOSTKEYS	64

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

/* Hostkey slots 18..32 for hot sim/VFX/damage/sound/layer bindings. */
#define LUA_HOSTKEY_EFFECT_ID              18
#define LUA_HOSTKEY_EFFECT_MT              19
#define LUA_HOSTKEY_DESTROYED              20
#define LUA_HOSTKEY_ONDAMAGE               21
#define LUA_HOSTKEY_ONDAMAGEBY             22
#define LUA_HOSTKEY_ONGETDAMAGEABSORPTION  23
#define LUA_HOSTKEY_SOUND_BANK             24
#define LUA_HOSTKEY_SOUND_CUE              25
#define LUA_HOSTKEY_SOUND_LOD              26
#define LUA_HOSTKEY_LAYER_LAND             27
#define LUA_HOSTKEY_LAYER_AIR              28
#define LUA_HOSTKEY_LAYER_WATER            29
#define LUA_HOSTKEY_LAYER_SEABED           30
#define LUA_HOSTKEY_LAYER_SUB              31
#define LUA_HOSTKEY_LAYER_ORBIT            32
#define LUA_HOSTKEY_ONCREATE               33
#define LUA_HOSTKEY_DESTROY                34
#define LUA_HOSTKEY_ENTITYID               35
#define LUA_HOSTKEY_ARMY                   36
#define LUA_HOSTKEY_VETINSTIGATORS         37
#define LUA_HOSTKEY_VETDAMAGE              38
#define LUA_HOSTKEY_VETDAMAGETAKEN         39
#define LUA_HOSTKEY_LAYER                  40
#define LUA_HOSTKEY_UNITID                 41
#define LUA_HOSTKEY_OWNER                  42
#define LUA_HOSTKEY_ENTITY_ID_FIELD        43
#define LUA_HOSTKEY_LABEL                  44
#define LUA_HOSTKEY_UNIT_FIELD             45
#define LUA_HOSTKEY_GETWEAPONCLASS         46
#define LUA_HOSTKEY_GETWEAPONCOUNT         47
#define LUA_HOSTKEY_GETWEAPON              48
#define LUA_HOSTKEY_ONPRECREATE            49
#define LUA_HOSTKEY_ONSTOPBEINGBUILT       50
#define LUA_HOSTKEY_ONSTARTBEINGBUILT      51
#define LUA_HOSTKEY_AUDIO                  52
#define LUA_HOSTKEY_OSC_WEAPON_MT          53
#define LUA_HOSTKEY_CALL                   54

/* Direct Table* read of numeric `_c_effect_id` on table at `idx` (0 stack ops).
   Returns 1 and writes `*out_id` when present and numeric, else 0. */
LUA_API int lua_get_effect_id (lua_State *L, int idx, uint32_t *out_id);

/* Direct Table* creation of an IEffect Lua handle `{ _c_effect_id = id }` when
   `__osc_ieffect_mt` is already cached in the registry. Pushes the new table
   and returns 1 on fast path; returns 0 (pushing nothing) if `__osc_ieffect_mt`
   has not been initialized yet so the caller builds it lazily. */
LUA_API int lua_push_ieffect_fast (lua_State *L, uint32_t id);

/* Direct registry[ref] fetch + in-place update of array[0..2] = (x, y, z) for
   Entity:GetPosition's cached vector table. Pushes the table and returns 1 on
   fast path; returns 0 (pushing nothing) if ref is not a >=3-element table. */
LUA_API int lua_push_update_vec3_ref (lua_State *L, int ref,
                                      double x, double y, double z);

/* Direct Table* read of numeric array elements [1..3] into out[0..2] with 0
   stack ops. Returns 1 when `idx` is a table whose raw array[0..2] are all
   numbers, else 0 so callers can fall back to general indexing. */
LUA_API int lua_read_vec3 (lua_State *L, int idx, float out[3]);

/* Direct Table* read of Sound{Bank, Cue, LodCutoff} fields via hostkeys with
   zero stack ops and zero string hashing. Returned string pointers point into
   interned Lua TStrings valid while the table remains alive on the stack.
   Returns 1 when `idx` is a table with string Bank and Cue, else 0. */
LUA_API int lua_read_sound_table (lua_State *L, int idx,
                                  const char **out_bank, size_t *out_bank_len,
                                  const char **out_cue, size_t *out_cue_len,
                                  const char **out_lod, size_t *out_lod_len);

/* Direct Table* creation of an IEffect Lua handle `{ _c_effect_id = id }` AND
   inline FREELIST_REF registry ref allocation (100% compatible with luaL_ref /
   luaL_unref). Pushes the new table, writes `*out_ref`, and returns 1 on fast
   path; returns 0 (pushing nothing) if `__osc_ieffect_mt` is not cached yet. */
LUA_API int lua_push_ieffect_fast_ref (lua_State *L, uint32_t id, int *out_ref);

/* Fused IEffect:Destroy fast path: reads numeric `_c_effect_id` into `*out_id`
   and sets `_destroyed = true` on table `idx` in one call. Returns 1 if `idx`
   was a table with numeric `_c_effect_id`, else 0 (still sets `_destroyed` if
   `idx` is a table). */
LUA_API int lua_destroy_ieffect_fast (lua_State *L, int idx, uint32_t *out_id);

/* Return the interned TString* identity of a Lua string at `idx` (0 stack ops)
   plus its data pointer and length, or NULL if `idx` is not a string. Valid
   only while osc_lua_gc_epoch(L) has not advanced (or while the string stays
   pinned). */
LUA_API const void *lua_string_identity (lua_State *L, int idx,
                                         const char **out_str, size_t *out_len);

/* Fused projectile Lua handle creation: allocates a 4-hash-slot table (0
   rehashes), attaches registry[class_ref] as metatable, sets `_c_object` and
   `_c_sim_gen`, allocates a FREELIST_REF registry ref into `*out_ref`, and
   pushes the handle onto the stack. Returns 1 on success, 0 if class_ref does
   not resolve to a table (pushing nothing). */
LUA_API int lua_create_projectile_handle_fast (lua_State *L, void *proj_ptr,
                                               uint32_t sim_gen, int class_ref,
                                               int *out_ref);

/* Fused ThreadManager::fork_thread fast path: creates a new coroutine, moves
   fn + `nargs` args from `L` (consuming them), allocates a FREELIST_REF
   registry ref for the coroutine into `*out_co_ref`, and reads the caller's
   exact fork site (Proto::source TString* + lineinfo) directly without
   lua_getinfo("S") / luaO_chunkid. Returns 1 on success, 0 if caller has no
   Lua frame (still succeeds creating coroutine; `*out_src_ts` is NULL). */
LUA_API int lua_fork_thread_fast (lua_State *L, int nargs,
                                  lua_State **out_co, int *out_co_ref,
                                  const void **out_src_ts,
                                  const char **out_src_str, size_t *out_src_len,
                                  int *out_line);

/* What a coroutine did when it was last resumed, by the first value it
   yielded: */
#define LUA_THREAD_DEAD        0
#define LUA_THREAD_YIELD_NUM   1
#define LUA_THREAD_YIELD_PTR   2
#define LUA_THREAD_YIELD_NONE  3
#define LUA_THREAD_YIELD_OTHER 4

/* Which of these `co` did, with its number (truncated) or lightuserdata;
   clears its stack. */
LUA_API int lua_read_thread_yield (lua_State *co, int *out_ticks,
                                   void **out_waitable);

/* Fused ThreadManager::resume_all fast path: computes nargs, runs lua_resume
   and, unless it failed, lua_read_thread_yield.
   Returns 0 on normal yield/completion (with *out_kind set), or non-zero Lua
   error status (leaving error message on top of `co`'s stack). */
LUA_API int lua_resume_thread_fast (lua_State *co, int *out_kind,
                                    int *out_ticks, void **out_waitable);

/* The host is done with `co', and nothing else can reach it: give back its
   stack and call records now, not at the collection that finds it dead. (It
   stays a finished coroutine: closures keep the locals they share.) */
LUA_API void lua_retirethread (lua_State *co);

/* Fast category-table check: returns `(const void *)hvalue(o)` if `idx` is a
   table whose metatable equals the registered category metatable, else NULL. */
LUA_API const void *lua_category_table_ptr (lua_State *L, int idx);

/* Fast registry ref allocation (100% compatible with luaL_ref(L, LUA_REGISTRYINDEX)):
   pops the top stack value and returns its integer ref (or LUA_REFNIL if nil). */
LUA_API int lua_ref_fast (lua_State *L);

/* Fast registry[ref] table lookup: pushes registry[ref] and returns 1 when it
   is a table; pushes nothing and returns 0 otherwise. */
LUA_API int lua_push_reg_table_fast (lua_State *L, int ref);

#ifdef __cplusplus
}
#endif

#endif
