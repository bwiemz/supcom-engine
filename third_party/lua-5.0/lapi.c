/*
** $Id: lapi.c,v 1.235a 2003/04/07 14:36:08 roberto Exp $
** Lua API
** See Copyright Notice in lua.h
*/


#include <assert.h>
#include <string.h>

#define lapi_c

#include "lua.h"

#include "lapi.h"
#include "lhost.h"
#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "lgc.h"
#include "lmem.h"
#include "lobject.h"
#include "lstate.h"
#include "lstring.h"
#include "ltable.h"
#include "ltm.h"
#include "lundump.h"
#include "lvm.h"


/* OpenSupCom (OE-134): see lstate.h's lua_lock */
void (*osc_lua_lock_check)(lua_State *L) = 0;

/* The global state `L` belongs to: one per lua_open, shared by its threads. */
void *osc_lua_global (lua_State *L) {
  return G(L);
}


const char lua_ident[] =
  "$Lua: " LUA_VERSION " " LUA_COPYRIGHT " $\n"
  "$Authors: " LUA_AUTHORS " $\n"
  "$URL: www.lua.org $\n";



#ifndef api_check
#define api_check(L, o)		/*{ assert(o); }*/
#endif

#define api_checknelems(L, n)	api_check(L, (n) <= (L->top - L->base))

#define api_incr_top(L)   {api_check(L, L->top < L->ci->top); L->top++;}




static TObject *negindex (lua_State *L, int idx) {
  if (idx > LUA_REGISTRYINDEX) {
    api_check(L, idx != 0 && -idx <= L->top - L->base);
    return L->top+idx;
  }
  else switch (idx) {  /* pseudo-indices */
    case LUA_REGISTRYINDEX: return registry(L);
    case LUA_GLOBALSINDEX: return gt(L);
    default: {
      TObject *func = (L->base - 1);
      idx = LUA_GLOBALSINDEX - idx;
      lua_assert(iscfunction(func));
      return (idx <= clvalue(func)->c.nupvalues)
                ? &clvalue(func)->c.upvalue[idx-1]
                : NULL;
    }
  }
}


static TObject *luaA_index (lua_State *L, int idx) {
  if (idx > 0) {
    api_check(L, idx <= L->top - L->base);
    return L->base + idx - 1;
  }
  else {
    TObject *o = negindex(L, idx);
    api_check(L, o != NULL);
    return o;
  }
}


static TObject *luaA_indexAcceptable (lua_State *L, int idx) {
  if (idx > 0) {
    TObject *o = L->base+(idx-1);
    api_check(L, idx <= L->stack_last - L->base);
    if (o >= L->top) return NULL;
    else return o;
  }
  else
    return negindex(L, idx);
}


void luaA_pushobject (lua_State *L, const TObject *o) {
  setobj2s(L->top, o);
  incr_top(L);
}


LUA_API int lua_checkstack (lua_State *L, int size) {
  int res;
  lua_lock(L);
  if ((L->top - L->base + size) > LUA_MAXCSTACK)
    res = 0;  /* stack overflow */
  else {
    luaD_checkstack(L, size);
    if (L->ci->top < L->top + size)
      L->ci->top = L->top + size;
    res = 1;
  }
  lua_unlock(L);
  return res;
}


LUA_API void lua_xmove (lua_State *from, lua_State *to, int n) {
  int i;
  lua_lock(to);
  api_checknelems(from, n);
  from->top -= n;
  for (i = 0; i < n; i++) {
    setobj2s(to->top, from->top + i);
    api_incr_top(to);
  }
  lua_unlock(to);
}


LUA_API lua_CFunction lua_atpanic (lua_State *L, lua_CFunction panicf) {
  lua_CFunction old;
  lua_lock(L);
  old = G(L)->panic;
  G(L)->panic = panicf;
  lua_unlock(L);
  return old;
}


LUA_API lua_State *lua_newthread (lua_State *L) {
  lua_State *L1;
  lua_lock(L);
  luaC_checkGC(L);
  L1 = luaE_newthread(L);
  setthvalue(L->top, L1);
  api_incr_top(L);
  lua_unlock(L);
  lua_userstateopen(L1);
  return L1;
}



/*
** basic stack manipulation
*/


LUA_API int lua_gettop (lua_State *L) {
  return (L->top - L->base);
}


LUA_API void lua_settop (lua_State *L, int idx) {
  lua_lock(L);
  if (idx >= 0) {
    api_check(L, idx <= L->stack_last - L->base);
    while (L->top < L->base + idx)
      setnilvalue(L->top++);
    L->top = L->base + idx;
  }
  else {
    api_check(L, -(idx+1) <= (L->top - L->base));
    L->top += idx+1;  /* `subtract' index (index is negative) */
  }
  lua_unlock(L);
}


LUA_API void lua_remove (lua_State *L, int idx) {
  StkId p;
  lua_lock(L);
  p = luaA_index(L, idx);
  while (++p < L->top) setobjs2s(p-1, p);
  L->top--;
  lua_unlock(L);
}


LUA_API void lua_insert (lua_State *L, int idx) {
  StkId p;
  StkId q;
  lua_lock(L);
  p = luaA_index(L, idx);
  for (q = L->top; q>p; q--) setobjs2s(q, q-1);
  setobjs2s(p, L->top);
  lua_unlock(L);
}


LUA_API void lua_replace (lua_State *L, int idx) {
  lua_lock(L);
  api_checknelems(L, 1);
  setobj(luaA_index(L, idx), L->top - 1);  /* write barrier */
  L->top--;
  lua_unlock(L);
}


LUA_API void lua_pushvalue (lua_State *L, int idx) {
  lua_lock(L);
  setobj2s(L->top, luaA_index(L, idx));
  api_incr_top(L);
  lua_unlock(L);
}



/*
** access functions (stack -> C)
*/


LUA_API int lua_type (lua_State *L, int idx) {
  StkId o = luaA_indexAcceptable(L, idx);
  return (o == NULL) ? LUA_TNONE : ttype(o);
}


LUA_API const char *lua_typename (lua_State *L, int t) {
  UNUSED(L);
  return (t == LUA_TNONE) ? "no value" : luaT_typenames[t];
}


LUA_API int lua_iscfunction (lua_State *L, int idx) {
  StkId o = luaA_indexAcceptable(L, idx);
  return (o == NULL) ? 0 : iscfunction(o);
}


LUA_API int lua_isnumber (lua_State *L, int idx) {
  TObject n;
  const TObject *o = luaA_indexAcceptable(L, idx);
  return (o != NULL && tonumber(o, &n));
}


LUA_API int lua_isstring (lua_State *L, int idx) {
  int t = lua_type(L, idx);
  return (t == LUA_TSTRING || t == LUA_TNUMBER);
}


LUA_API int lua_isuserdata (lua_State *L, int idx) {
  const TObject *o = luaA_indexAcceptable(L, idx);
  return (o != NULL && (ttisuserdata(o) || ttislightuserdata(o)));
}


LUA_API int lua_rawequal (lua_State *L, int index1, int index2) {
  StkId o1 = luaA_indexAcceptable(L, index1);
  StkId o2 = luaA_indexAcceptable(L, index2);
  return (o1 == NULL || o2 == NULL) ? 0  /* index out of range */
                                    : luaO_rawequalObj(o1, o2);
}


LUA_API int lua_equal (lua_State *L, int index1, int index2) {
  StkId o1, o2;
  int i;
  lua_lock(L);  /* may call tag method */
  o1 = luaA_indexAcceptable(L, index1);
  o2 = luaA_indexAcceptable(L, index2);
  i = (o1 == NULL || o2 == NULL) ? 0  /* index out of range */
                                 : equalobj(L, o1, o2);
  lua_unlock(L);
  return i;
}


LUA_API int lua_lessthan (lua_State *L, int index1, int index2) {
  StkId o1, o2;
  int i;
  lua_lock(L);  /* may call tag method */
  o1 = luaA_indexAcceptable(L, index1);
  o2 = luaA_indexAcceptable(L, index2);
  i = (o1 == NULL || o2 == NULL) ? 0  /* index out-of-range */
                                 : luaV_lessthan(L, o1, o2);
  lua_unlock(L);
  return i;
}



LUA_API lua_Number lua_tonumber (lua_State *L, int idx) {
  TObject n;
  const TObject *o = luaA_indexAcceptable(L, idx);
  if (o != NULL && tonumber(o, &n))
    return nvalue(o);
  else
    return 0;
}


LUA_API int lua_toboolean (lua_State *L, int idx) {
  const TObject *o = luaA_indexAcceptable(L, idx);
  return (o != NULL) && !l_isfalse(o);
}


LUA_API const char *lua_tostring (lua_State *L, int idx) {
  StkId o = luaA_indexAcceptable(L, idx);
  if (o == NULL)
    return NULL;
  else if (ttisstring(o))
    return svalue(o);
  else {
    const char *s;
    lua_lock(L);  /* `luaV_tostring' may create a new string */
    s = (luaV_tostring(L, o) ? svalue(o) : NULL);
    luaC_checkGC(L);
    lua_unlock(L);
    return s;
  }
}


LUA_API size_t lua_strlen (lua_State *L, int idx) {
  StkId o = luaA_indexAcceptable(L, idx);
  if (o == NULL)
    return 0;
  else if (ttisstring(o))
    return tsvalue(o)->tsv.len;
  else {
    size_t l;
    lua_lock(L);  /* `luaV_tostring' may create a new string */
    l = (luaV_tostring(L, o) ? tsvalue(o)->tsv.len : 0);
    lua_unlock(L);
    return l;
  }
}


LUA_API lua_CFunction lua_tocfunction (lua_State *L, int idx) {
  StkId o = luaA_indexAcceptable(L, idx);
  return (o == NULL || !iscfunction(o)) ? NULL : clvalue(o)->c.f;
}


LUA_API void *lua_touserdata (lua_State *L, int idx) {
  StkId o = luaA_indexAcceptable(L, idx);
  if (o == NULL) return NULL;
  switch (ttype(o)) {
    case LUA_TUSERDATA: return (uvalue(o) + 1);
    case LUA_TLIGHTUSERDATA: return pvalue(o);
    default: return NULL;
  }
}


LUA_API lua_State *lua_tothread (lua_State *L, int idx) {
  StkId o = luaA_indexAcceptable(L, idx);
  return (o == NULL || !ttisthread(o)) ? NULL : thvalue(o);
}


LUA_API const void *lua_topointer (lua_State *L, int idx) {
  StkId o = luaA_indexAcceptable(L, idx);
  if (o == NULL) return NULL;
  else {
    switch (ttype(o)) {
      case LUA_TTABLE: return hvalue(o);
      case LUA_TFUNCTION: return clvalue(o);
      case LUA_TTHREAD: return thvalue(o);
      case LUA_TUSERDATA:
      case LUA_TLIGHTUSERDATA:
        return lua_touserdata(L, idx);
      default: return NULL;
    }
  }
}



/*
** push functions (C -> stack)
*/


LUA_API void lua_pushnil (lua_State *L) {
  lua_lock(L);
  setnilvalue(L->top);
  api_incr_top(L);
  lua_unlock(L);
}


LUA_API void lua_pushnumber (lua_State *L, lua_Number n) {
  lua_lock(L);
  setnvalue(L->top, lua_numfloat(n));
  api_incr_top(L);
  lua_unlock(L);
}


/* the engine's own handles, which Moho never gives Lua as numbers */
LUA_API void lua_pushdouble (lua_State *L, lua_Number n) {
  lua_lock(L);
  setnvalue(L->top, n);
  api_incr_top(L);
  lua_unlock(L);
}


LUA_API void lua_pushlstring (lua_State *L, const char *s, size_t len) {
  lua_lock(L);
  luaC_checkGC(L);
  setsvalue2s(L->top, luaS_newlstr(L, s, len));
  api_incr_top(L);
  lua_unlock(L);
}


LUA_API void lua_pushstring (lua_State *L, const char *s) {
  if (s == NULL)
    lua_pushnil(L);
  else
    lua_pushlstring(L, s, strlen(s));
}


LUA_API const char *lua_pushvfstring (lua_State *L, const char *fmt,
                                      va_list argp) {
  const char *ret;
  lua_lock(L);
  luaC_checkGC(L);
  ret = luaO_pushvfstring(L, fmt, argp);
  lua_unlock(L);
  return ret;
}


LUA_API const char *lua_pushfstring (lua_State *L, const char *fmt, ...) {
  const char *ret;
  va_list argp;
  lua_lock(L);
  luaC_checkGC(L);
  va_start(argp, fmt);
  ret = luaO_pushvfstring(L, fmt, argp);
  va_end(argp);
  lua_unlock(L);
  return ret;
}


LUA_API void lua_pushcclosure (lua_State *L, lua_CFunction fn, int n) {
  Closure *cl;
  lua_lock(L);
  luaC_checkGC(L);
  api_checknelems(L, n);
  cl = luaF_newCclosure(L, n);
  cl->c.f = fn;
  L->top -= n;
  while (n--)
    setobj2n(&cl->c.upvalue[n], L->top+n);
  setclvalue(L->top, cl);
  api_incr_top(L);
  lua_unlock(L);
}


LUA_API void lua_pushboolean (lua_State *L, int b) {
  lua_lock(L);
  setbvalue(L->top, (b != 0));  /* ensure that true is 1 */
  api_incr_top(L);
  lua_unlock(L);
}


LUA_API void lua_pushlightuserdata (lua_State *L, void *p) {
  lua_lock(L);
  setpvalue(L->top, p);
  api_incr_top(L);
  lua_unlock(L);
}



/*
** get functions (Lua -> stack)
*/


LUA_API void lua_gettable (lua_State *L, int idx) {
  StkId t;
  lua_lock(L);
  t = luaA_index(L, idx);
  setobj2s(L->top - 1, luaV_gettable(L, t, L->top - 1, 0));
  lua_unlock(L);
}


LUA_API void lua_rawget (lua_State *L, int idx) {
  StkId t;
  lua_lock(L);
  t = luaA_index(L, idx);
  api_check(L, ttistable(t));
  setobj2s(L->top - 1, luaH_get(hvalue(t), L->top - 1));
  lua_unlock(L);
}


LUA_API void lua_rawgeti (lua_State *L, int idx, int n) {
  StkId o;
  lua_lock(L);
  o = luaA_index(L, idx);
  api_check(L, ttistable(o));
  setobj2s(L->top, luaH_getnum(hvalue(o), n));
  api_incr_top(L);
  lua_unlock(L);
}


LUA_API void lua_newtable (lua_State *L) {
  lua_lock(L);
  luaC_checkGC(L);
  sethvalue(L->top, luaH_new(L, 0, 0));
  api_incr_top(L);
  lua_unlock(L);
}


LUA_API void lua_createtable (lua_State *L, int narr, int nrec) {
  int lnhash;
  lua_lock(L);
  luaC_checkGC(L);
  if (narr < 0) narr = 0;
  lnhash = (nrec <= 0) ? 0 : (luaO_log2(cast(unsigned int, nrec)) + 1);
  sethvalue(L->top, luaH_new(L, narr, lnhash));
  api_incr_top(L);
  lua_unlock(L);
}


LUA_API void lua_sharefrozen (lua_State *L) {
  lua_lock(L);
  luaH_share(L, G(L)->frozengc);
  /* (no cache may keep a place in the parts given up) */
  G(L)->index_cache_epoch++;
  G(L)->gc_epoch++;
  lua_unlock(L);
}


LUA_API int lua_getmetatable (lua_State *L, int objindex) {
  const TObject *obj;
  Table *mt = NULL;
  int res;
  lua_lock(L);
  obj = luaA_indexAcceptable(L, objindex);
  if (obj != NULL) {
    switch (ttype(obj)) {
      case LUA_TTABLE:
        mt = hvalue(obj)->metatable;
        break;
      case LUA_TUSERDATA:
        mt = uvalue(obj)->uv.metatable;
        break;
      default:
        /* LuaPlus: per-type metatables for primitive types */
        mt = G(L)->mt[ttype(obj)];
        break;
    }
  }
  if (mt == NULL || mt == hvalue(defaultmeta(L)))
    res = 0;
  else {
    sethvalue(L->top, mt);
    api_incr_top(L);
    res = 1;
  }
  lua_unlock(L);
  return res;
}


LUA_API void lua_getfenv (lua_State *L, int idx) {
  StkId o;
  lua_lock(L);
  o = luaA_index(L, idx);
  setobj2s(L->top, isLfunction(o) ? &clvalue(o)->l.g : gt(L));
  api_incr_top(L);
  lua_unlock(L);
}


/*
** set functions (stack -> Lua)
*/


LUA_API void lua_settable (lua_State *L, int idx) {
  StkId t;
  lua_lock(L);
  api_checknelems(L, 2);
  t = luaA_index(L, idx);
  luaV_settable(L, t, L->top - 2, L->top - 1);
  L->top -= 2;  /* pop index and value */
  lua_unlock(L);
}


LUA_API void lua_rawset (lua_State *L, int idx) {
  StkId t;
  lua_lock(L);
  api_checknelems(L, 2);
  t = luaA_index(L, idx);
  api_check(L, ttistable(t));
  setobj2t(luaH_set(L, hvalue(t), L->top-2), L->top-1);  /* write barrier */
  luaH_note_cobj_val(L, hvalue(t), L->top-2, L->top-1);
  L->top -= 2;
  lua_unlock(L);
}


LUA_API void lua_rawseti (lua_State *L, int idx, int n) {
  StkId o;
  lua_lock(L);
  api_checknelems(L, 1);
  o = luaA_index(L, idx);
  api_check(L, ttistable(o));
  setobj2t(luaH_setnum(L, hvalue(o), n), L->top-1);  /* write barrier */
  L->top--;
  lua_unlock(L);
}


LUA_API int lua_setmetatable (lua_State *L, int objindex) {
  TObject *obj, *mt;
  int res = 1;
  lua_lock(L);
  api_checknelems(L, 1);
  obj = luaA_index(L, objindex);
  mt = (!ttisnil(L->top - 1)) ? L->top - 1 : defaultmeta(L);
  api_check(L, ttistable(mt));
  switch (ttype(obj)) {
    case LUA_TTABLE: {
      Table *h = hvalue(obj);
      Table *newmt = hvalue(mt);
      luaC_frozenbarrier(L, h);  /* OpenSupCom (M224g) */
      if (G(L)->category_mt != NULL &&
          (h->metatable == G(L)->category_mt || newmt == G(L)->category_mt))
        G(L)->category_write_epoch++;
      if (h->extra_flags & TABLE_IS_INDEX_TARGET)
        G(L)->index_cache_epoch++;
      h->metatable = newmt;  /* write barrier */
      break;
    }
    case LUA_TUSERDATA: {
      uvalue(obj)->uv.metatable = hvalue(mt);  /* write barrier */
      break;
    }
    default: {
      /* LuaPlus: per-type metatables for primitive types */
      G(L)->mt[ttype(obj)] = hvalue(mt);
      break;
    }
  }
  L->top--;
  lua_unlock(L);
  return res;
}


LUA_API int lua_setfenv (lua_State *L, int idx) {
  StkId o;
  int res = 0;
  lua_lock(L);
  api_checknelems(L, 1);
  o = luaA_index(L, idx);
  L->top--;
  api_check(L, ttistable(L->top));
  if (isLfunction(o)) {
    res = 1;
    clvalue(o)->l.g = *(L->top);
  }
  lua_unlock(L);
  return res;
}


/*
** `load' and `call' functions (run Lua code)
*/

LUA_API void lua_call (lua_State *L, int nargs, int nresults) {
  StkId func;
  lua_lock(L);
  api_checknelems(L, nargs+1);
  func = L->top - (nargs+1);
  luaD_call(L, func, nresults);
  lua_unlock(L);
}



/*
** Execute a protected call.
*/
struct CallS {  /* data to `f_call' */
  StkId func;
  int nresults;
};


static void f_call (lua_State *L, void *ud) {
  struct CallS *c = cast(struct CallS *, ud);
  luaD_call(L, c->func, c->nresults);
}



LUA_API int lua_pcall (lua_State *L, int nargs, int nresults, int errfunc) {
  struct CallS c;
  int status;
  ptrdiff_t func;
  lua_lock(L);
  func = (errfunc == 0) ? 0 : savestack(L, luaA_index(L, errfunc));
  c.func = L->top - (nargs+1);  /* function to be called */
  c.nresults = nresults;
  status = luaD_pcall(L, f_call, &c, savestack(L, c.func), func);
  lua_unlock(L);
  return status;
}


/*
** Execute a protected C call.
*/
struct CCallS {  /* data to `f_Ccall' */
  lua_CFunction func;
  void *ud;
};


static void f_Ccall (lua_State *L, void *ud) {
  struct CCallS *c = cast(struct CCallS *, ud);
  Closure *cl;
  cl = luaF_newCclosure(L, 0);
  cl->c.f = c->func;
  setclvalue(L->top, cl);  /* push function */
  incr_top(L);
  setpvalue(L->top, c->ud);  /* push only argument */
  incr_top(L);
  luaD_call(L, L->top - 2, 0);
}


LUA_API int lua_cpcall (lua_State *L, lua_CFunction func, void *ud) {
  struct CCallS c;
  int status;
  lua_lock(L);
  c.func = func;
  c.ud = ud;
  status = luaD_pcall(L, f_Ccall, &c, savestack(L, L->top), 0);
  lua_unlock(L);
  return status;
}


LUA_API int lua_load (lua_State *L, lua_Chunkreader reader, void *data,
                      const char *chunkname) {
  ZIO z;
  int status;
  int c;
  lua_lock(L);
  if (!chunkname) chunkname = "?";
  luaZ_init(&z, reader, data, chunkname);
  c = luaZ_lookahead(&z);
  if (c == LUA_SIGNATURE[0]) {
    lua_pushliteral(L, "cannot load binary chunk");
    status = LUA_ERRSYNTAX;
  } else {
    status = luaD_protectedparser(L, &z, 0);
  }
  lua_unlock(L);
  return status;
}


LUA_API int lua_dump (lua_State *L, lua_Chunkwriter writer, void *data) {
  int status;
  TObject *o;
  lua_lock(L);
  api_checknelems(L, 1);
  o = L->top - 1;
  if (isLfunction(o) && clvalue(o)->l.nupvalues == 0) {
    luaU_dump(L, clvalue(o)->l.p, writer, data);
    status = 1;
  }
  else
    status = 0;
  lua_unlock(L);
  return status;
}


/*
** Garbage-collection functions
*/

/* GC values are expressed in Kbytes: #bytes/2^10 */
#define GCscalel(x)		((x)>>10)
#define GCscale(x)		(cast(int, GCscalel(x)))
#define GCunscale(x)		(cast(lu_mem, x)<<10)

LUA_API int lua_getgcthreshold (lua_State *L) {
  int threshold;
  lua_lock(L);
  threshold = GCscale(G(L)->GCthreshold);
  lua_unlock(L);
  return threshold;
}

LUA_API int lua_getgccount (lua_State *L) {
  int count;
  lua_lock(L);
  count = GCscale(G(L)->nblocks);
  lua_unlock(L);
  return count;
}

LUA_API void lua_setgcthreshold (lua_State *L, int newthreshold) {
  lua_lock(L);
  if (cast(lu_mem, newthreshold) > GCscalel(MAX_LUMEM))
    G(L)->GCthreshold = MAX_LUMEM;
  else
    G(L)->GCthreshold = GCunscale(newthreshold);
  luaC_checkGC(L);
  lua_unlock(L);
}


LUA_API void lua_setlazysweep (lua_State *L, int on) {
  lua_lock(L);
  if (!on) luaC_endsweep(L);
  G(L)->lazysweep = cast(lu_byte, on != 0);
  lua_unlock(L);
}

LUA_API void lua_setmanualgc (lua_State *L, int on) {
  global_State *g;
  lua_lock(L);
  g = G(L);
  g->manualgc = cast(lu_byte, on != 0);
  if (!g->sweepgc_active && !g->sweepstr_active)  /* (a sweep under way sets it as it ends) */
    g->GCthreshold = on ? MAX_LUMEM : 2*g->nblocks;
  lua_unlock(L);
}

LUA_API void lua_freeze (lua_State *L, int idx) {
  StkId o;
  lua_lock(L);
  o = luaA_index(L, idx);
  if (ttistable(o)) {
    luaC_freeze(L, hvalue(o));
  }
  else if (ttisfunction(o)) {
    luaC_freezeclosure(L, clvalue(o));
  }
  lua_unlock(L);
}


LUA_API void lua_freeze_code (lua_State *L) {
  lua_lock(L);
  luaC_freezecode(L);
  lua_unlock(L);
}

LUA_API void lua_freeze_static_tree (lua_State *L, int idx) {
  StkId o;
  lua_lock(L);
  o = luaA_index(L, idx);
  if (ttistable(o)) {
    luaC_freeze_static_tree(L, hvalue(o));
  }
  else if (ttisfunction(o)) {
    luaC_freezeclosure(L, clvalue(o));
  }
  lua_unlock(L);
}

LUA_API int lua_isfrozen (lua_State *L, int idx) {
  const TObject *o;
  int res = 0;
  lua_lock(L);
  o = luaA_indexAcceptable(L, idx);
  if (o != NULL && iscollectable(o)) {
    res = isfrozen(&gcvalue(o)->gch) != 0 ? 1 : 0;
  }
  lua_unlock(L);
  return res;
}

LUA_API unsigned long long lua_frozenwriteepoch (lua_State *L) {
  unsigned long long ep;
  lua_lock(L);
  ep = cast(unsigned long long, G(L)->frozen_write_epoch);
  lua_unlock(L);
  return ep;
}

LUA_API void lua_setparallelfor (lua_State *L, lua_ParallelForFn fn,
                                 void *pool_ud, int workers) {
  global_State *g;
  lua_lock(L);
  g = G(L);
  g->parallel_for = fn;
  g->parallel_ud = pool_ud;
  g->parallel_workers = (fn != NULL && workers > 1) ? workers : 0;
  lua_unlock(L);
}

LUA_API int lua_sweepstep (lua_State *L, int work) {
  int ended;
  lua_lock(L);
  ended = luaC_sweepstep(L, work);
  lua_unlock(L);
  return ended;
}


/*
** OpenSupCom: the host's pointer, keys, cached metatables, and epochs (lhost.h)
*/

LUA_API void lua_sethostdata (lua_State *L, void *p) {
  lua_lock(L);
  G(L)->hostdata = p;
  lua_unlock(L);
}

LUA_API void *lua_gethostdata (lua_State *L) {
  void *p;
  lua_lock(L);
  p = G(L)->hostdata;
  lua_unlock(L);
  return p;
}

LUA_API void lua_pushhostkey (lua_State *L, int k, const char *s) {
  TString *ts;
  lua_lock(L);
  api_check(L, 0 <= k && k < LUA_HOSTKEYS);
  luaC_checkGC(L);  /* as lua_pushstring's */
  ts = G(L)->hostkey[k];
  if (ts == NULL)
    ts = G(L)->hostkey[k] = luaS_new(L, s);
  api_check(L, strcmp(getstr(ts), s) == 0);
  setsvalue2s(L->top, ts);
  api_incr_top(L);
  lua_unlock(L);
}

LUA_API void lua_set_vector_mt (lua_State *L, int idx) {
  const TObject *o;
  lua_lock(L);
  if (idx == 0) {
    G(L)->vector_mt = NULL;
  }
  else {
    o = luaA_indexAcceptable(L, idx);
    if (o == NULL || ttisnil(o))
      G(L)->vector_mt = NULL;
    else {
      api_check(L, ttistable(o));
      G(L)->vector_mt = hvalue(o);
    }
  }
  lua_unlock(L);
}

LUA_API void lua_pushvec3 (lua_State *L, double x, double y, double z) {
  Table *t;
  lua_lock(L);
  luaC_checkGC(L);
  t = luaH_new(L, 3, 0);
  setnvalue(&t->array[0], lua_numfloat(x));
  setnvalue(&t->array[1], lua_numfloat(y));
  setnvalue(&t->array[2], lua_numfloat(z));
  if (G(L)->vector_mt != NULL)
    t->metatable = G(L)->vector_mt;
  sethvalue(L->top, t);
  api_incr_top(L);
  lua_unlock(L);
}

static void *to_userdata_ptr (const TObject *o) {
  if (ttislightuserdata(o)) return pvalue(o);
  if (ttisuserdata(o)) return uvalue(o) + 1;
  return NULL;
}

static inline const TObject *fast_getstr (const Table *t, const TString *key) {
  const TObject *v = luaH_findstr(t, key);
  return (v != NULL) ? v : &luaO_nilobject;
}

static inline const TObject *fast_index_acceptable (lua_State *L, int idx) {
  if (idx == 1)
    return (L->base < L->top) ? L->base : NULL;
  if (idx > 0) {
    StkId p = L->base + (idx - 1);
    return (p < L->top) ? p : NULL;
  }
  return luaA_indexAcceptable(L, idx);
}

LUA_API unsigned int lua_get_cobject (lua_State *L, int idx, void **out_obj,
                                      uint64_t *out_sim_gen, void **out_cunit) {
  const TObject *o;
  Table *t;
  global_State *g;
  unsigned int flags = 0;
  if (out_obj) *out_obj = NULL;
  if (out_sim_gen) *out_sim_gen = 0;
  if (out_cunit) *out_cunit = NULL;
  lua_lock(L);
  o = fast_index_acceptable(L, idx);
  if (o == NULL || !ttistable(o)) {
    lua_unlock(L);
    return 0;
  }
  t = hvalue(o);
  g = G(L);
  flags = LUA_COBJECT_TABLE;
  if (t->lsizenode == 0) {
    lua_unlock(L);
    return flags;
  }
  if (g->cobj_key[0] == NULL) {
    g->cobj_key[0] = luaS_newliteral(L, "_c_object");
    g->cobj_key[1] = luaS_newliteral(L, "_c_unit");
    g->cobj_key[2] = luaS_newliteral(L, "_c_sim_gen");
  }
  if (out_obj != NULL) {
    const TObject *v = fast_getstr(t, g->cobj_key[0]);
    if (ttislightuserdata(v) || ttisuserdata(v)) {
      *out_obj = to_userdata_ptr(v);
      flags |= LUA_COBJECT_OBJ;
    }
  }
  if (out_cunit != NULL && (t->extra_flags & TABLE_HAS_CUNIT)) {
    const TObject *v = fast_getstr(t, g->cobj_key[1]);
    if (ttislightuserdata(v) || ttisuserdata(v)) {
      *out_cunit = to_userdata_ptr(v);
      flags |= LUA_COBJECT_CUNIT;
    }
  }
  if (out_sim_gen != NULL && (t->extra_flags & TABLE_HAS_SIMGEN)) {
    if (g->single_sim_gen != 0u && g->single_sim_gen != 0xFFFFFFFFu) {
      *out_sim_gen = cast(uint64_t, g->single_sim_gen);
      flags |= LUA_COBJECT_SIMGEN;
    }
    else {
      const TObject *v = fast_getstr(t, g->cobj_key[2]);
      TObject n;
      if (ttisnumber(v)) {
        *out_sim_gen = cast(uint64_t, nvalue(v));
        flags |= LUA_COBJECT_SIMGEN;
      }
      else if ((v = luaV_tonumber(v, &n)) != NULL) {
        *out_sim_gen = cast(uint64_t, nvalue(v));
        flags |= LUA_COBJECT_SIMGEN;
      }
    }
  }
  lua_unlock(L);
  return flags;
}

LUA_API uint64_t osc_lua_gc_epoch (lua_State *L) {
  uint64_t epoch;
  lua_lock(L);
  epoch = G(L)->gc_epoch;
  lua_unlock(L);
  return epoch;
}

LUA_API void osc_lua_set_category_mt (lua_State *L, int idx) {
  const TObject *o;
  global_State *g;
  Table *next_mt = NULL;
  lua_lock(L);
  g = G(L);
  if (idx != 0) {
    o = luaA_indexAcceptable(L, idx);
    if (o != NULL && !ttisnil(o)) {
      api_check(L, ttistable(o));
      next_mt = hvalue(o);
    }
  }
  if (g->category_mt != next_mt) {
    g->category_mt = next_mt;
    g->category_write_epoch++;
  }
  lua_unlock(L);
}

LUA_API uint64_t osc_lua_category_write_epoch (lua_State *L) {
  uint64_t epoch;
  lua_lock(L);
  epoch = G(L)->category_write_epoch;
  lua_unlock(L);
  return epoch;
}

static const char *const kUiLayoutKeys[7] = {
  "Left", "Top", "Right", "Bottom", "Width", "Height", "Depth"
};

LUA_API unsigned int lua_read_ui_layout (lua_State *L, int idx,
                                         unsigned int want_mask,
                                         float out[7]) {
  const TObject *o;
  Table *t;
  global_State *g;
  unsigned int dirty_mask = 0u;
  unsigned int i;
  lua_lock(L);
  o = luaA_indexAcceptable(L, idx);
  if (o == NULL || !ttistable(o)) {
    for (i = 0u; i < 7u; i++) {
      if (want_mask & (1u << i)) out[i] = 0.0f;
    }
    lua_unlock(L);
    return 0u;
  }
  t = hvalue(o);
  g = G(L);
  for (i = 0u; i < 7u; i++) {
    TString *key;
    const TObject *v;
    TObject tmp;
    if (!(want_mask & (1u << i))) continue;
    key = g->hostkey[LUA_HOSTKEY_UI_LEFT + cast(int, i)];
    if (key == NULL)
      key = g->hostkey[LUA_HOSTKEY_UI_LEFT + cast(int, i)] =
          luaS_new(L, kUiLayoutKeys[i]);
    api_check(L, strcmp(getstr(key), kUiLayoutKeys[i]) == 0);
    v = luaH_getstr(t, key);
    if (ttisnumber(v)) {
      out[i] = cast(float, nvalue(v));
    }
    else if (ttistable(v)) {
      const TObject *v1 = luaH_getnum(hvalue(v), 1);
      if (!ttisnil(v1)) {
        if (ttisnumber(v1))
          out[i] = cast(float, nvalue(v1));
        else if (luaV_tonumber(v1, &tmp) != NULL)
          out[i] = cast(float, nvalue(&tmp));
        else
          out[i] = 0.0f;
      }
      else {
        out[i] = 0.0f;
        dirty_mask |= (1u << i);
      }
    }
    else if (luaV_tonumber(v, &tmp) != NULL) {
      out[i] = cast(float, nvalue(&tmp));
    }
    else {
      out[i] = 0.0f;
    }
  }
  lua_unlock(L);
  return dirty_mask;
}


LUA_API int lua_get_effect_id (lua_State *L, int idx, uint32_t *out_id) {
  const TObject *o;
  global_State *g;
  TString *key;
  const TObject *v;
  TObject tmp;
  lua_lock(L);
  o = fast_index_acceptable(L, idx);
  if (o == NULL || !ttistable(o)) {
    lua_unlock(L);
    return 0;
  }
  g = G(L);
  key = g->hostkey[LUA_HOSTKEY_EFFECT_ID];
  if (key == NULL)
    key = g->hostkey[LUA_HOSTKEY_EFFECT_ID] = luaS_newliteral(L, "_c_effect_id");
  v = fast_getstr(hvalue(o), key);
  if (ttisnumber(v)) {
    *out_id = cast(uint32_t, nvalue(v));
    lua_unlock(L);
    return 1;
  }
  if ((v = luaV_tonumber(v, &tmp)) != NULL) {
    *out_id = cast(uint32_t, nvalue(v));
    lua_unlock(L);
    return 1;
  }
  lua_unlock(L);
  return 0;
}


LUA_API int lua_push_ieffect_fast (lua_State *L, uint32_t id) {
  global_State *g;
  TString *mt_key;
  TString *id_key;
  const TObject *mt_val;
  Table *t;
  TObject kobj;
  TObject *slot;
  lua_lock(L);
  luaC_checkGC(L);
  g = G(L);
  mt_key = g->hostkey[LUA_HOSTKEY_EFFECT_MT];
  if (mt_key == NULL)
    mt_key = g->hostkey[LUA_HOSTKEY_EFFECT_MT] = luaS_newliteral(L, "__osc_ieffect_mt");
  mt_val = fast_getstr(hvalue(registry(L)), mt_key);
  if (!ttistable(mt_val)) {
    lua_unlock(L);
    return 0;
  }
  id_key = g->hostkey[LUA_HOSTKEY_EFFECT_ID];
  if (id_key == NULL)
    id_key = g->hostkey[LUA_HOSTKEY_EFFECT_ID] = luaS_newliteral(L, "_c_effect_id");
  t = luaH_new(L, 0, 1);  /* 2 hash slots: fits _c_effect_id with 0 rehashes */
  t->metatable = hvalue(mt_val);
  setsvalue(&kobj, id_key);
  slot = luaH_set(L, t, &kobj);
  setnvalue(slot, cast(lua_Number, id));
  sethvalue(L->top, t);
  api_incr_top(L);
  lua_unlock(L);
  return 1;
}


LUA_API int lua_push_update_vec3_ref (lua_State *L, int ref,
                                      double x, double y, double z) {
  const TObject *v;
  Table *t;
  lua_lock(L);
  v = luaH_getnum(hvalue(registry(L)), ref);
  if (!ttistable(v)) {
    lua_unlock(L);
    return 0;
  }
  t = hvalue(v);
  if (sizearray(t) < 3 || isfrozen(t)) {
    lua_unlock(L);
    return 0;
  }
  setnvalue(&t->array[0], lua_numfloat(x));
  setnvalue(&t->array[1], lua_numfloat(y));
  setnvalue(&t->array[2], lua_numfloat(z));
  sethvalue(L->top, t);
  api_incr_top(L);
  lua_unlock(L);
  return 1;
}


LUA_API int lua_read_vec3 (lua_State *L, int idx, float out[3]) {
  const TObject *o;
  const Table *t;
  lua_lock(L);
  o = fast_index_acceptable(L, idx);
  if (o != NULL && ttistable(o)) {
    t = hvalue(o);
    if (sizearray(t) >= 3 &&
        ttisnumber(&t->array[0]) &&
        ttisnumber(&t->array[1]) &&
        ttisnumber(&t->array[2])) {
      out[0] = cast(float, nvalue(&t->array[0]));
      out[1] = cast(float, nvalue(&t->array[1]));
      out[2] = cast(float, nvalue(&t->array[2]));
      lua_unlock(L);
      return 1;
    }
  }
  lua_unlock(L);
  return 0;
}


LUA_API int lua_read_sound_table (lua_State *L, int idx,
                                  const char **out_bank, size_t *out_bank_len,
                                  const char **out_cue, size_t *out_cue_len,
                                  const char **out_lod, size_t *out_lod_len) {
  const TObject *o;
  const Table *t;
  global_State *g;
  const TObject *v_bank;
  const TObject *v_cue;
  lua_lock(L);
  o = fast_index_acceptable(L, idx);
  if (o == NULL || !ttistable(o)) {
    lua_unlock(L);
    return 0;
  }
  t = hvalue(o);
  if (t->lsizenode == 0) {
    lua_unlock(L);
    return 0;
  }
  g = G(L);
  if (g->hostkey[LUA_HOSTKEY_SOUND_BANK] == NULL) {
    g->hostkey[LUA_HOSTKEY_SOUND_BANK] = luaS_newliteral(L, "Bank");
    g->hostkey[LUA_HOSTKEY_SOUND_CUE] = luaS_newliteral(L, "Cue");
    g->hostkey[LUA_HOSTKEY_SOUND_LOD] = luaS_newliteral(L, "LodCutoff");
  }
  v_bank = fast_getstr(t, g->hostkey[LUA_HOSTKEY_SOUND_BANK]);
  if (!ttisstring(v_bank)) {
    lua_unlock(L);
    return 0;
  }
  v_cue = fast_getstr(t, g->hostkey[LUA_HOSTKEY_SOUND_CUE]);
  if (!ttisstring(v_cue)) {
    lua_unlock(L);
    return 0;
  }
  *out_bank = svalue(v_bank);
  *out_bank_len = tsvalue(v_bank)->tsv.len;
  *out_cue = svalue(v_cue);
  *out_cue_len = tsvalue(v_cue)->tsv.len;
  if (out_lod != NULL) {
    const TObject *v_lod = fast_getstr(t, g->hostkey[LUA_HOSTKEY_SOUND_LOD]);
    if (ttisstring(v_lod)) {
      *out_lod = svalue(v_lod);
      if (out_lod_len) *out_lod_len = tsvalue(v_lod)->tsv.len;
    }
    else {
      *out_lod = "";
      if (out_lod_len) *out_lod_len = 0;
    }
  }
  lua_unlock(L);
  return 1;
}


/* Inline FREELIST_REF (1) / Table::array_n allocation matching lauxlib.c's
   luaL_ref(L, LUA_REGISTRYINDEX). Always returns a valid ref >= 3. */
static int fast_registry_ref (lua_State *L, const TObject *val) {
  Table *reg = hvalue(registry(L));
  const TObject *fv = luaH_getnum(reg, 1 /* FREELIST_REF */);
  int ref = ttisnumber(fv) ? cast(int, nvalue(fv)) : 0;
  if (ref != 0) {
    const TObject *next = luaH_getnum(reg, ref);
    setobj2t(luaH_setnum(L, reg, 1), next);
    setobj2t(luaH_setnum(L, reg, ref), val);
    return ref;
  }
  {
    int n = arraycount(reg);
    if (n < 0) {
      n = 0;
      while (n < sizearray(reg) && !ttisnil(&reg->array[n])) n++;
      if (n == sizearray(reg) && reg->lsizenode > 0) {
        while (!ttisnil(luaH_getnum(reg, n + 1))) n++;
      }
    }
    if (n < 2) n = 2;  /* RESERVED_REFS */
    ref = n + 1;
    luaH_setcount(L, reg, ref);
    setobj2t(luaH_setnum(L, reg, ref), val);
    return ref;
  }
}


LUA_API int lua_push_ieffect_fast_ref (lua_State *L, uint32_t id, int *out_ref) {
  global_State *g;
  TString *mt_key;
  TString *id_key;
  const TObject *mt_val;
  Table *t;
  TObject kobj;
  TObject *slot;
  lua_lock(L);
  luaC_checkGC(L);
  g = G(L);
  mt_key = g->hostkey[LUA_HOSTKEY_EFFECT_MT];
  if (mt_key == NULL)
    mt_key = g->hostkey[LUA_HOSTKEY_EFFECT_MT] = luaS_newliteral(L, "__osc_ieffect_mt");
  mt_val = fast_getstr(hvalue(registry(L)), mt_key);
  if (!ttistable(mt_val)) {
    lua_unlock(L);
    return 0;
  }
  id_key = g->hostkey[LUA_HOSTKEY_EFFECT_ID];
  if (id_key == NULL)
    id_key = g->hostkey[LUA_HOSTKEY_EFFECT_ID] = luaS_newliteral(L, "_c_effect_id");
  t = luaH_new(L, 0, 1);  /* 2 hash slots: fits _c_effect_id + _destroyed with 0 rehashes */
  t->metatable = hvalue(mt_val);
  setsvalue(&kobj, id_key);
  slot = luaH_set(L, t, &kobj);
  setnvalue(slot, cast(lua_Number, id));
  sethvalue(L->top, t);
  if (out_ref != NULL) {
    *out_ref = fast_registry_ref(L, L->top);
  }
  api_incr_top(L);
  lua_unlock(L);
  return 1;
}


LUA_API int lua_destroy_ieffect_fast (lua_State *L, int idx, uint32_t *out_id) {
  const TObject *o;
  Table *t;
  global_State *g;
  TString *id_key;
  TString *dest_key;
  const TObject *v;
  TObject tmp;
  TObject kobj;
  TObject *slot;
  int found = 0;
  lua_lock(L);
  o = fast_index_acceptable(L, idx);
  if (o == NULL || !ttistable(o)) {
    lua_unlock(L);
    return 0;
  }
  t = hvalue(o);
  g = G(L);
  id_key = g->hostkey[LUA_HOSTKEY_EFFECT_ID];
  if (id_key == NULL)
    id_key = g->hostkey[LUA_HOSTKEY_EFFECT_ID] = luaS_newliteral(L, "_c_effect_id");
  v = fast_getstr(t, id_key);
  if (ttisnumber(v)) {
    if (out_id) *out_id = cast(uint32_t, nvalue(v));
    found = 1;
  }
  else if ((v = luaV_tonumber(v, &tmp)) != NULL) {
    if (out_id) *out_id = cast(uint32_t, nvalue(v));
    found = 1;
  }
  dest_key = g->hostkey[LUA_HOSTKEY_DESTROYED];
  if (dest_key == NULL)
    dest_key = g->hostkey[LUA_HOSTKEY_DESTROYED] = luaS_newliteral(L, "_destroyed");
  setsvalue(&kobj, dest_key);
  slot = luaH_set(L, t, &kobj);
  setbvalue(slot, 1);
  lua_unlock(L);
  return found;
}


LUA_API const void *lua_string_identity (lua_State *L, int idx,
                                         const char **out_str, size_t *out_len) {
  const TObject *o;
  const TString *ts;
  lua_lock(L);
  o = fast_index_acceptable(L, idx);
  if (o == NULL || !ttisstring(o)) {
    lua_unlock(L);
    return NULL;
  }
  ts = tsvalue(o);
  if (out_str) *out_str = getstr(ts);
  if (out_len) *out_len = ts->tsv.len;
  lua_unlock(L);
  return cast(const void *, ts);
}


LUA_API int lua_create_projectile_handle_fast (lua_State *L, void *proj_ptr,
                                               uint32_t sim_gen, int class_ref,
                                               int *out_ref) {
  global_State *g;
  const TObject *mt_val;
  Table *t;
  TObject kobj;
  TObject vobj;
  lua_lock(L);
  luaC_checkGC(L);
  mt_val = luaH_getnum(hvalue(registry(L)), class_ref);
  if (!ttistable(mt_val)) {
    lua_unlock(L);
    return 0;
  }
  g = G(L);
  if (g->cobj_key[0] == NULL) {
    g->cobj_key[0] = luaS_newliteral(L, "_c_object");
    g->cobj_key[1] = luaS_newliteral(L, "_c_unit");
    g->cobj_key[2] = luaS_newliteral(L, "_c_sim_gen");
  }
  t = luaH_new(L, 0, 2);  /* 4 hash slots: fits _c_object, _c_sim_gen, DamageData, Trash */
  t->metatable = hvalue(mt_val);
  setsvalue(&kobj, g->cobj_key[0]);
  setpvalue(luaH_set(L, t, &kobj), proj_ptr);
  setsvalue(&kobj, g->cobj_key[2]);
  setnvalue(&vobj, cast(lua_Number, sim_gen));
  setobj2t(luaH_set(L, t, &kobj), &vobj);
  luaH_note_cobj_val(L, t, &kobj, &vobj);
  sethvalue(L->top, t);
  if (out_ref != NULL) {
    *out_ref = fast_registry_ref(L, L->top);
  }
  api_incr_top(L);
  lua_unlock(L);
  return 1;
}


static int find_fork_site_at_level (lua_State *L, int level,
                                    const void **out_src_ts,
                                    const char **out_src_str, size_t *out_src_len,
                                    int *out_line) {
  CallInfo *ci;
  for (ci = L->ci; level > 0 && ci > L->base_ci; ci--) {
    level--;
    if (!(ci->state & CI_C))
      level -= ci->u.l.tailcalls;
  }
  if (level != 0 || ci == L->base_ci || (ci->state & CI_C)) return 0;
  {
    Proto *p = ci_func(ci)->l.p;
    const Instruction *pc_ptr = (ci->state & CI_HASFRAME) ? *ci->u.l.pc : ci->u.l.savedpc;
    int pc_rel = pcRel(pc_ptr, p);
    int line = (pc_rel >= 0) ? getline(p, pc_rel) : -1;
    if (line > 0 && p->source != NULL) {
      if (out_src_ts) *out_src_ts = cast(const void *, p->source);
      if (out_src_str) *out_src_str = getstr(p->source);
      if (out_src_len) *out_src_len = p->source->tsv.len;
      if (out_line) *out_line = line;
      return 1;
    }
  }
  return 0;
}


LUA_API int lua_fork_thread_fast (lua_State *L, int nargs,
                                  lua_State **out_co, int *out_co_ref,
                                  const void **out_src_ts,
                                  const char **out_src_str, size_t *out_src_len,
                                  int *out_line) {
  lua_State *co;
  TObject thobj;
  int i;
  int found_site;
  if (out_src_ts) *out_src_ts = NULL;
  if (out_src_str) *out_src_str = NULL;
  if (out_src_len) *out_src_len = 0;
  if (out_line) *out_line = 0;
  lua_lock(L);
  luaC_checkGC(L);
  co = luaE_newthread(L);
  luaD_checkstack(co, nargs + 1);
  for (i = 0; i <= nargs; i++) {
    setobj2s(co->top++, L->base + i);
  }
  setthvalue(&thobj, co);
  if (out_co) *out_co = co;
  if (out_co_ref) {
    int ref = fast_registry_ref(L, &thobj);
    *out_co_ref = ref;
    if (ref == -2) {
      /* Caller will fall back once to luaL_ref using pushed thread. */
      setobj2s(L->top, &thobj);
      api_incr_top(L);
    }
  }
  /* Exact match for ThreadManager::fork_thread: try level 2 first, then level 1. */
  found_site = find_fork_site_at_level(L, 2, out_src_ts, out_src_str, out_src_len, out_line);
  if (!found_site) {
    found_site = find_fork_site_at_level(L, 1, out_src_ts, out_src_str, out_src_len, out_line);
  }
  lua_unlock(L);
  return found_site;
}


LUA_API int lua_read_thread_yield (lua_State *co, int *out_ticks,
                                   void **out_waitable) {
  int kind = LUA_THREAD_YIELD_NONE;
  lua_lock(co);
  /* Equivalent to lua_getstack(co, 0, &ar) == 0 (ldebug.c:103). */
  if (co->ci == co->base_ci) {
    kind = LUA_THREAD_DEAD;
  }
  else if (co->top > co->base) {
    const TObject *first = co->base;
    if (ttisnumber(first)) {
      lua_Number n = nvalue(first);
      /* x86's conversion of what no int holds, on every platform */
      *out_ticks = (n > -2147483649.0 && n < 2147483648.0) ? cast(int, n)
                                                           : INT_MIN;
      kind = LUA_THREAD_YIELD_NUM;
    }
    else if (ttislightuserdata(first)) {
      *out_waitable = pvalue(first);
      kind = LUA_THREAD_YIELD_PTR;
    }
    else {
      kind = LUA_THREAD_YIELD_OTHER;
    }
  }
  co->top = co->base;
  lua_unlock(co);
  return kind;
}


LUA_API int lua_resume_thread_fast (lua_State *co, int *out_kind,
                                    int *out_ticks, void **out_waitable) {
  int top = cast(int, co->top - co->base);
  int nargs = top > 1 ? top - 1 : 0;
  int status = lua_resume(co, nargs);
  *out_kind = status == 0 ? lua_read_thread_yield(co, out_ticks, out_waitable)
                          : -1;
  return status;
}


LUA_API void lua_retirethread (lua_State *co) {
  /* the function's entry, two free slots, and what an error may need */
  const int stacksize = 1 + 2 + EXTRA_STACK;
  lua_lock(co);
  luaF_close(co, co->stack);
  co->ci = co->base_ci;
  co->ci->state = CI_C;
  co->base = co->top = co->ci->base = co->stack + 1;
  co->ci->top = co->top + 1;
  luaD_reallocCI(co, 1);
  luaD_reallocstack(co, stacksize);
  lua_unlock(co);
}


LUA_API const void *lua_category_table_ptr (lua_State *L, int idx) {
  const TObject *o;
  const Table *t;
  global_State *g;
  lua_lock(L);
  o = fast_index_acceptable(L, idx);
  if (o == NULL || !ttistable(o)) {
    lua_unlock(L);
    return NULL;
  }
  t = hvalue(o);
  g = G(L);
  if (g->category_mt == NULL || t->metatable != g->category_mt) {
    lua_unlock(L);
    return NULL;
  }
  lua_unlock(L);
  return cast(const void *, t);
}


LUA_API int lua_ref_fast (lua_State *L) {
  int ref;
  lua_lock(L);
  api_checknelems(L, 1);
  if (ttisnil(L->top - 1)) {
    L->top--;
    lua_unlock(L);
    return -1;  /* LUA_REFNIL */
  }
  ref = fast_registry_ref(L, L->top - 1);
  L->top--;
  lua_unlock(L);
  return ref;
}


LUA_API int lua_push_reg_table_fast (lua_State *L, int ref) {
  const TObject *v;
  lua_lock(L);
  v = luaH_getnum(hvalue(registry(L)), ref);
  if (!ttistable(v)) {
    lua_unlock(L);
    return 0;
  }
  setobj2s(L->top, v);
  api_incr_top(L);
  lua_unlock(L);
  return 1;
}


/*
** miscellaneous functions
*/


LUA_API const char *lua_version (void) {
  return LUA_VERSION;
}


LUA_API int lua_error (lua_State *L) {
  lua_lock(L);
  api_checknelems(L, 1);
  luaG_errormsg(L);
  lua_unlock(L);
  return 0;  /* to avoid warnings */
}


LUA_API int lua_next (lua_State *L, int idx) {
  StkId t;
  int more;
  lua_lock(L);
  t = luaA_index(L, idx);
  api_check(L, ttistable(t));
  more = luaH_next(L, hvalue(t), L->top - 1);
  if (more) {
    api_incr_top(L);
  }
  else  /* no more elements */
    L->top -= 1;  /* remove key */
  lua_unlock(L);
  return more;
}


LUA_API void lua_concat (lua_State *L, int n) {
  lua_lock(L);
  luaC_checkGC(L);
  api_checknelems(L, n);
  if (n >= 2) {
    luaV_concat(L, n, L->top - L->base - 1);
    L->top -= (n-1);
  }
  else if (n == 0) {  /* push empty string */
    /* OSC: "" not NULL -- newlstr memcpy()s from it, and memcpy from a null
       pointer is undefined even for 0 bytes (as Lua 5.1 fixed it) */
    setsvalue2s(L->top, luaS_newlstr(L, "", 0));
    api_incr_top(L);
  }
  /* else n == 1; nothing to do */
  lua_unlock(L);
}


LUA_API void *lua_newuserdata (lua_State *L, size_t size) {
  Udata *u;
  lua_lock(L);
  luaC_checkGC(L);
  u = luaS_newudata(L, size);
  setuvalue(L->top, u);
  api_incr_top(L);
  lua_unlock(L);
  return u + 1;
}


LUA_API int lua_pushupvalues (lua_State *L) {
  Closure *func;
  int n, i;
  lua_lock(L);
  api_check(L, iscfunction(L->base - 1));
  func = clvalue(L->base - 1);
  n = func->c.nupvalues;
  luaD_checkstack(L, n + LUA_MINSTACK);
  for (i=0; i<n; i++) {
    setobj2s(L->top, &func->c.upvalue[i]);
    L->top++;
  }
  lua_unlock(L);
  return n;
}


static const char *aux_upvalue (lua_State *L, int funcindex, int n,
                                TObject **val) {
  Closure *f;
  StkId fi = luaA_index(L, funcindex);
  if (!ttisfunction(fi)) return NULL;
  f = clvalue(fi);
  if (f->c.isC) {
    if (!(1 <= n && n <= f->c.nupvalues)) return NULL;
    *val = &f->c.upvalue[n-1];
    return "";
  }
  else {
    Proto *p = f->l.p;
    if (!(1 <= n && n <= p->sizeupvalues)) return NULL;
    *val = f->l.upvals[n-1]->v;
    return getstr(p->upvalues[n-1]);
  }
}


LUA_API const char *lua_getupvalue (lua_State *L, int funcindex, int n) {
  const char *name;
  TObject *val;
  lua_lock(L);
  name = aux_upvalue(L, funcindex, n, &val);
  if (name) {
    setobj2s(L->top, val);
    api_incr_top(L);
  }
  lua_unlock(L);
  return name;
}


LUA_API const char *lua_setupvalue (lua_State *L, int funcindex, int n) {
  const char *name;
  TObject *val;
  lua_lock(L);
  api_checknelems(L, 1);
  name = aux_upvalue(L, funcindex, n, &val);
  if (name) {
    L->top--;
    setobj(val, L->top);  /* write barrier */
  }
  lua_unlock(L);
  return name;
}

