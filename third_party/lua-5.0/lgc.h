/*
** $Id: lgc.h,v 1.19a 2003/02/28 19:45:15 roberto Exp $
** Garbage Collector
** See Copyright Notice in lua.h
*/

#ifndef lgc_h
#define lgc_h


#include "lobject.h"


#define luaC_checkGC(L) { lua_assert(!(L->ci->state & CI_CALLING)); \
	if (G(L)->nblocks >= G(L)->GCthreshold) luaC_collectgarbage(L); }


/*
** OpenSupCom (M224g): frozen objects (lua_freeze). A frozen table, Proto, or
** 0-upvalue CClosure is fixed (never collected, and not traversed by the mark),
** and lives off the chains (not swept). A frozen table that holds anything else
** -- an LClosure, a CClosure with upvalues, a userdata, a table that can't
** freeze -- or is written after it froze is a frozen root: the mark traverses
** it every collection, so what it holds lives.
*/
#define FROZENBIT	5u  /* a frozen table, Proto, or 0-upvalue CClosure */
#define FROZENROOTBIT	6u  /* in `frozenroots' */
#define isfrozen(o)	((cast(unsigned int, (o)->marked)) & (1u << FROZENBIT))
#define luaC_frozenbarrier(L,t)	{ if (isfrozen(t)) luaC_frozenwrite(L,t); }

/*
** OpenSupCom: 2-white string marking for lazy sweepstrings. Non-fixed strings
** alternate between STR_WHITE0 and STR_WHITE1 across collections; fixed strings
** carry STR_FIXED (bit 4) and are never collected until lua_close.
*/
#define STR_WHITE0	(1u << 0u)
#define STR_WHITE1	(1u << 1u)
#define STR_WHITES	(STR_WHITE0 | STR_WHITE1)
#define STR_FIXED	(1u << 4u)
#define otherwhite(g)	cast(lu_byte, cast(unsigned int, (g)->currentwhite) ^ STR_WHITES)


size_t luaC_separateudata (lua_State *L);
void luaC_callGCTM (lua_State *L);
void luaC_sweep (lua_State *L, int all);
void luaC_collectgarbage (lua_State *L);
int luaC_sweepstep (lua_State *L, int work);
void luaC_endsweep (lua_State *L);
void luaC_relink (lua_State *L, GCObject *o);
void luaC_movefrozen (lua_State *L);
void luaC_link (lua_State *L, GCObject *o, lu_byte tt);
void luaC_freeze (lua_State *L, Table *t);
void luaC_freeze_static_tree (lua_State *L, Table *t);
void luaC_freezeclosure (lua_State *L, Closure *cl);
void luaC_freezecode (lua_State *L);
void luaC_frozenroot (lua_State *L, Table *t);
void luaC_frozenwrite (lua_State *L, Table *t);
struct global_State;
void luaC_freeparscratch (struct global_State *g);


#endif
