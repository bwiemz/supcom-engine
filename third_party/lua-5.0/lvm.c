/*
** $Id: lvm.c,v 1.284c 2003/04/03 13:35:34 roberto Exp $
** Lua virtual machine
** See Copyright Notice in lua.h
*/


#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* needed only when `lua_number2str' uses `sprintf' */
#include <stdio.h>

#define lvm_c

#include "lua.h"

#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "lgc.h"
#include "lobject.h"
#include "lopcodes.h"
#include "lstate.h"
#include "lstring.h"
#include "ltable.h"
#include "ltm.h"
#include "lvm.h"



/* function to convert a lua_Number to a string */
/* OpenSupCom: numbers become strings through std::to_chars, which the C++
** standard defines exactly (as printf's "%.14g" in the "C" locale). sprintf
** follows the process locale (a script may call os.setlocale) and the C
** runtime (glibc and MSVC spell NaN differently), and tostring() results
** become table keys and messages that lockstep peers must agree on. */
#include <charconv>

static void osc_number2str (char *s, lua_Number n) {
  /* a NaN's sign depends on the CPU that made it */
  if (n != n) {
    strcpy(s, "nan");
    return;
  }
  /* 32 bytes: "%.14g" of a double needs at most 22 */
  std::to_chars_result r = std::to_chars(s, s + 31, n, std::chars_format::general, 14);
  *r.ptr = '\0';
}

#ifndef lua_number2str
#define lua_number2str(s,n)     osc_number2str((s), (n))
#endif


/* limit for table tag-method chains (to avoid loops) */
#define MAXTAGLOOP	100


const TObject *luaV_tonumber (const TObject *obj, TObject *n) {
  lua_Number num;
  if (ttisnumber(obj)) return obj;
  if (ttisstring(obj) && luaO_str2d(svalue(obj), &num)) {
    setnvalue(n, num);
    return n;
  }
  else
    return NULL;
}


int luaV_tostring (lua_State *L, StkId obj) {
  if (!ttisnumber(obj))
    return 0;
  else {
    char s[32];  /* 16 digits, sign, point and \0  (+ some extra...) */
    lua_number2str(s, nvalue(obj));
    setsvalue2s(obj, luaS_new(L, s));
    return 1;
  }
}


static void traceexec (lua_State *L) {
  lu_byte mask = L->hookmask;
  if (mask & LUA_MASKCOUNT) {  /* instruction-hook set? */
    if (L->hookcount == 0) {
      resethookcount(L);
      luaD_callhook(L, LUA_HOOKCOUNT, -1);
      return;
    }
  }
  if (mask & LUA_MASKLINE) {
    CallInfo *ci = L->ci;
    Proto *p = ci_func(ci)->l.p;
    int newline = getline(p, pcRel(*ci->u.l.pc, p));
    if (!L->hookinit) {
      luaG_inithooks(L);
      return;
    }
    lua_assert(ci->state & CI_HASFRAME);
    if (pcRel(*ci->u.l.pc, p) == 0)  /* tracing may be starting now? */
      ci->u.l.savedpc = *ci->u.l.pc;  /* initialize `savedpc' */
    /* calls linehook when enters a new line or jumps back (loop) */
    if (*ci->u.l.pc <= ci->u.l.savedpc ||
        newline != getline(p, pcRel(ci->u.l.savedpc, p))) {
      luaD_callhook(L, LUA_HOOKLINE, newline);
      ci = L->ci;  /* previous call may reallocate `ci' */
    }
    ci->u.l.savedpc = *ci->u.l.pc;
  }
}


static void callTMres (lua_State *L, const TObject *f,
                       const TObject *p1, const TObject *p2) {
  setobj2s(L->top, f);  /* push function */
  setobj2s(L->top+1, p1);  /* 1st argument */
  setobj2s(L->top+2, p2);  /* 2nd argument */
  luaD_checkstack(L, 3);  /* cannot check before (could invalidate p1, p2) */
  L->top += 3;
  luaD_call(L, L->top - 3, 1);
  L->top--;  /* result will be in L->top */
}



static void callTM (lua_State *L, const TObject *f,
                    const TObject *p1, const TObject *p2, const TObject *p3) {
  setobj2s(L->top, f);  /* push function */
  setobj2s(L->top+1, p1);  /* 1st argument */
  setobj2s(L->top+2, p2);  /* 2nd argument */
  setobj2s(L->top+3, p3);  /* 3th argument */
  luaD_checkstack(L, 4);  /* cannot check before (could invalidate p1...p3) */
  L->top += 4;
  luaD_call(L, L->top - 4, 0);
}


static const TObject *luaV_getnotable (lua_State *L, const TObject *t,
                                       TObject *key, int loop);

static inline const TObject *fast_getstr (const Table *t, const TString *key) {
  const TObject *v = luaH_findstr(t, key);
  return (v != NULL) ? v : &luaO_nilobject;
}

static inline TObject *fast_getstr_mut (Table *t, const TString *key) {
  return luaH_findstr(t, key);
}

static inline unsigned int index_cache_slot (const Table *mt, const TString *key) {
  uint64_t h = cast(uint64_t, cast(uintptr_t, mt)) + 3 * cast(uint64_t, cast(uintptr_t, key));
  h *= UINT64_C(0x9E3779B97F4A7C15);
  return cast(unsigned int, h >> 40) & INDEX_CACHE_MASK;
}

static inline void index_cache_store (global_State *g, const Table *mt,
                                      const TString *key, const TObject *val) {
  if (g->index_cache == NULL) {
    g->index_cache = cast(IndexCacheEntry *,
                          calloc(INDEX_CACHE_SIZE, sizeof(IndexCacheEntry)));
    if (g->index_cache == NULL) return;
  }
  {
    IndexCacheEntry *e = &g->index_cache[index_cache_slot(mt, key)];
    e->epoch = g->index_cache_epoch;
    e->mt = mt;
    e->key = key;
    setobj(&e->val, val);
  }
}

/* OpenSupCom L2: iterative string-key metatable-index resolver with
   direct-mapped (start_mt, ts) -> TObject cache. Every traversed mt / __index
   table gets TABLE_IS_INDEX_TARGET stamped in its free padding byte so any
   subsequent table write or setmetatable bumps g->index_cache_epoch. */
static const TObject *luaV_index_str (lua_State *L, const TObject *t, TObject *key) {
  Table *start_mt = hvalue(t)->metatable;
  Table *cur_mt = start_mt;
  Table *def_mt = hvalue(defaultmeta(L));
  TString *ts = tsvalue(key);
  global_State *g = G(L);
  int loop = 0;
  for (;;) {
    const TObject *tm;
    if (cur_mt == def_mt) {
      if (start_mt != def_mt) {
        start_mt->extra_flags |= TABLE_IS_INDEX_TARGET;
        index_cache_store(g, start_mt, ts, &luaO_nilobject);
      }
      return &luaO_nilobject;
    }
    cur_mt->extra_flags |= TABLE_IS_INDEX_TARGET;
    tm = fasttm(L, cur_mt, TM_INDEX);
    if (tm == NULL) {
      index_cache_store(g, start_mt, ts, &luaO_nilobject);
      return &luaO_nilobject;
    }
    if (ttisfunction(tm)) {
      callTMres(L, tm, t, key);
      return L->top;
    }
    if (!ttistable(tm)) {
      return luaV_getnotable(L, tm, key, loop + 1);
    }
    {
      Table *idx_tbl = hvalue(tm);
      const TObject *v;
      idx_tbl->extra_flags |= TABLE_IS_INDEX_TARGET;
      v = fast_getstr(idx_tbl, ts);
      if (!ttisnil(v)) {
        index_cache_store(g, start_mt, ts, v);
        return v;
      }
      t = tm;
      cur_mt = idx_tbl->metatable;
      if (++loop > MAXTAGLOOP)
        luaG_runerror(L, "loop in gettable");
    }
  }
}

static const TObject *luaV_index (lua_State *L, const TObject *t,
                                  TObject *key, int loop) {
  const TObject *tm = fasttm(L, hvalue(t)->metatable, TM_INDEX);
  if (tm == NULL) return &luaO_nilobject;  /* no TM */
  if (ttisfunction(tm)) {
    callTMres(L, tm, t, key);
    return L->top;
  }
  else return luaV_gettable(L, tm, key, loop);
}

/*
** Moho's (LuaPlus's) rule for a value that is no table: with no __index tag
** method, the value's own metatable stands in -- the per-type one for nil,
** booleans, numbers, strings, functions and threads, a userdata's own -- and
** is indexed in turn (faf-re luaT_gettmbyobj returns the per-type metatable
** itself; luaV_getnotable then indexes it). So `(5).x` reads the number
** metatable's x, nil unless a script put one there, and never errors. FAF's
** LazyVar.Destroy reads `val.Destroy` of a number value; retail's
** ScenarioFramework.PlayDialogue reads v.vid of a function; Unit.lua's
** UnitData marks a dead unit `false`.
*/
static Table *luaV_ownmetatable (lua_State *L, const TObject *t) {
  if (ttisuserdata(t)) return uvalue(t)->uv.metatable;
  if (ttistable(t)) return hvalue(t)->metatable;
  return G(L)->mt[ttype(t)];
}

static const TObject *luaV_getnotable (lua_State *L, const TObject *t,
                                       TObject *key, int loop) {
  const TObject *tm = luaT_gettmbyobj(L, t, TM_INDEX);
  if (ttisnil(tm)) {
    Table *mt = luaV_ownmetatable(L, t);
    TObject h;
    if (mt == NULL) return &luaO_nilobject;
    sethvalue(&h, mt);
    return luaV_gettable(L, &h, key, loop);
  }
  if (ttisfunction(tm)) {
    callTMres(L, tm, t, key);
    return L->top;
  }
  else return luaV_gettable(L, tm, key, loop);
}


/*
** Function to index a table.
** Receives the table at `t' and the key at `key'.
** leaves the result at `res'.
*/
const TObject *luaV_gettable (lua_State *L, const TObject *t, TObject *key,
                              int loop) {
  if (loop > MAXTAGLOOP)
    luaG_runerror(L, "loop in gettable");
  if (ttistable(t)) {  /* `t' is a table? */
    Table *h = hvalue(t);
    if (ttisstring(key)) {
      TString *ts = tsvalue(key);
      const TObject *v = fast_getstr(h, ts);
      if (!ttisnil(v)) return v;
      if (loop == 0) {
        Table *mt = h->metatable;
        if (mt == hvalue(defaultmeta(L)) || (mt->flags & (1u << TM_INDEX)))
          return &luaO_nilobject;
        {
          global_State *g = G(L);
          if (g->index_cache != NULL) {
            IndexCacheEntry *e = &g->index_cache[index_cache_slot(mt, ts)];
            if (e->epoch == g->index_cache_epoch && e->mt == mt && e->key == ts)
              return &e->val;
          }
        }
        return luaV_index_str(L, t, key);
      }
      return luaV_index(L, t, key, loop+1);
    }
    {
      const TObject *v = luaH_get(h, key);  /* do a primitive get */
      if (!ttisnil(v)) return v;
      else return luaV_index(L, t, key, loop+1);
    }
  }
  else return luaV_getnotable(L, t, key, loop+1);
}


/*
** Receives table at `t', key at `key' and value at `val'.
*/
void luaV_settable (lua_State *L, const TObject *t, TObject *key, StkId val) {
  const TObject *tm;
  TObject mtobj;  /* a value's per-type metatable, stood in for it */
  int loop = 0;
  do {
    if (ttistable(t)) {  /* `t' is a table? */
      Table *h = hvalue(t);
      TObject *oldval = luaH_set(L, h, key); /* do a primitive set */
      if (!ttisnil(oldval) ||  /* result is no nil? */
          (tm = fasttm(L, h->metatable, TM_NEWINDEX)) == NULL) { /* or no TM? */
        setobj2t(oldval, val);  /* write barrier */
        luaH_note_cobj_val(L, h, key, val);
        return;
      }
      /* else will try the tag method */
    }
    else if (ttisnil(tm = luaT_gettmbyobj(L, t, TM_NEWINDEX))) {
      /* Moho: with no __newindex, a value that is no table (nor userdata)
         takes the field into its per-type metatable -- "the LuaPlus bit
         where you can add attributes to nil, booleans, numbers, and
         strings", which config.lua locks by giving those metatables a
         __newindex that errors. Retail's leaves booleans unlocked, and its
         diplomacy.lua opens with `local parent = false; parent.Items = {}`:
         every boolean then reads that Items. */
      Table *mt = ttisuserdata(t) ? NULL : luaV_ownmetatable(L, t);
      if (mt == NULL) luaG_typeerror(L, t, "index");
      sethvalue(&mtobj, mt);
      t = &mtobj;
      continue;
    }
    if (ttisfunction(tm)) {
      callTM(L, tm, t, key, val);
      return;
    }
    t = tm;  /* else repeat with `tm' */ 
  } while (++loop <= MAXTAGLOOP);
  luaG_runerror(L, "loop in settable");
}


static int call_binTM (lua_State *L, const TObject *p1, const TObject *p2,
                       StkId res, TMS event) {
  ptrdiff_t result = savestack(L, res);
  const TObject *tm = luaT_gettmbyobj(L, p1, event);  /* try first operand */
  if (ttisnil(tm))
    tm = luaT_gettmbyobj(L, p2, event);  /* try second operand */
  if (!ttisfunction(tm)) return 0;
  callTMres(L, tm, p1, p2);
  res = restorestack(L, result);  /* previous call may change stack */
  setobjs2s(res, L->top);
  return 1;
}


static const TObject *get_compTM (lua_State *L, Table *mt1, Table *mt2,
                                  TMS event) {
  const TObject *tm1 = fasttm(L, mt1, event);
  const TObject *tm2;
  if (tm1 == NULL) return NULL;  /* no metamethod */
  if (mt1 == mt2) return tm1;  /* same metatables => same metamethods */
  tm2 = fasttm(L, mt2, event);
  if (tm2 == NULL) return NULL;  /* no metamethod */
  if (luaO_rawequalObj(tm1, tm2))  /* same metamethods? */
    return tm1;
  return NULL;
}


static int call_orderTM (lua_State *L, const TObject *p1, const TObject *p2,
                         TMS event) {
  const TObject *tm1 = luaT_gettmbyobj(L, p1, event);
  const TObject *tm2;
  if (ttisnil(tm1)) return -1;  /* no metamethod? */
  tm2 = luaT_gettmbyobj(L, p2, event);
  if (!luaO_rawequalObj(tm1, tm2))  /* different metamethods? */
    return -1;
  callTMres(L, tm1, p1, p2);
  return !l_isfalse(L->top);
}


static int luaV_strcmp (const TString *ls, const TString *rs) {
  const char *l = getstr(ls);
  size_t ll = ls->tsv.len;
  const char *r = getstr(rs);
  size_t lr = rs->tsv.len;
  for (;;) {
    int temp = strcoll(l, r);
    if (temp != 0) return temp;
    else {  /* strings are equal up to a `\0' */
      size_t len = strlen(l);  /* index of first `\0' in both strings */
      if (len == lr)  /* r is finished? */
        return (len == ll) ? 0 : 1;
      else if (len == ll)  /* l is finished? */
        return -1;  /* l is smaller than r (because r is not finished) */
      /* both strings longer than `len'; go on comparing (after the `\0') */
      len++;
      l += len; ll -= len; r += len; lr -= len;
    }
  }
}


/* Moho's order of the types (its luaV_lessthan): the tags', where a C
** function's comes before a Lua function's. */
static int typeorder (const TObject *o) {
  return 2 * ttype(o) + (ttisfunction(o) && !iscfunction(o));
}


int luaV_lessthan (lua_State *L, const TObject *l, const TObject *r) {
  int res;
  if (ttisnumber(l) && ttisnumber(r)) {
    /* (first: most comparisons are) */
    return nvalue(l) < nvalue(r);
  }
  if (typeorder(l) != typeorder(r)) {
    return typeorder(l) < typeorder(r);
  }
  else if (ttisstring(l))
    return luaV_strcmp(tsvalue(l), tsvalue(r)) < 0;
  else if ((res = call_orderTM(L, l, r, TM_LT)) != -1)
    return res;
  return luaG_ordererror(L, l, r);
}


static int luaV_lessequal (lua_State *L, const TObject *l, const TObject *r) {
  int res;
  if (ttisnumber(l) && ttisnumber(r)) {
    /* (first: most comparisons are) */
    return nvalue(l) <= nvalue(r);
  }
  if (typeorder(l) != typeorder(r)) {
    return typeorder(l) < typeorder(r);
  }
  else if (ttisstring(l))
    return luaV_strcmp(tsvalue(l), tsvalue(r)) <= 0;
  else if ((res = call_orderTM(L, l, r, TM_LE)) != -1)  /* first try `le' */
    return res;
  else if ((res = call_orderTM(L, r, l, TM_LT)) != -1)  /* else try `lt' */
    return !res;
  return luaG_ordererror(L, l, r);
}


int luaV_equalval (lua_State *L, const TObject *t1, const TObject *t2) {
  const TObject *tm;
  lua_assert(ttype(t1) == ttype(t2));
  switch (ttype(t1)) {
    case LUA_TNIL: return 1;
    case LUA_TNUMBER: return nvalue(t1) == nvalue(t2);
    case LUA_TBOOLEAN: return bvalue(t1) == bvalue(t2);  /* true must be 1 !! */
    case LUA_TLIGHTUSERDATA: return pvalue(t1) == pvalue(t2);
    case LUA_TUSERDATA: {
      if (uvalue(t1) == uvalue(t2)) return 1;
      tm = get_compTM(L, uvalue(t1)->uv.metatable, uvalue(t2)->uv.metatable,
                         TM_EQ);
      break;  /* will try TM */
    }
    case LUA_TTABLE: {
      if (hvalue(t1) == hvalue(t2)) return 1;
      tm = get_compTM(L, hvalue(t1)->metatable, hvalue(t2)->metatable, TM_EQ);
      break;  /* will try TM */
    }
    default: return gcvalue(t1) == gcvalue(t2);
  }
  if (tm == NULL) return 0;  /* no TM? */
  callTMres(L, tm, t1, t2);  /* call TM */
  return !l_isfalse(L->top);
}


void luaV_concat (lua_State *L, int total, int last) {
  do {
    StkId top = L->base + last + 1;
    int n = 2;  /* number of elements handled in this pass (at least 2) */
    if (!tostring(L, top-2) || !tostring(L, top-1)) {
      if (!call_binTM(L, top-2, top-1, top-2, TM_CONCAT))
        luaG_concaterror(L, top-2, top-1);
    } else if (tsvalue(top-1)->tsv.len > 0) {  /* if len=0, do nothing */
      /* at least two string values; get as many as possible */
      size_t tl = tsvalue(top-1)->tsv.len;
      char *buffer;
      int i;
      /* collect total length */
      for (n = 1; n < total && tostring(L, top-n-1); n++) {
        size_t l = tsvalue(top-n-1)->tsv.len;
        if (l >= MAX_SIZET - tl) luaG_runerror(L, "string length overflow");
        tl += l;
      }
      buffer = luaZ_openspace(L, &G(L)->buff, tl);
      tl = 0;
      for (i=n; i>0; i--) {  /* concat all strings */
        size_t l = tsvalue(top-i)->tsv.len;
        memcpy(buffer+tl, svalue(top-i), l);
        tl += l;
      }
      setsvalue2s(top-n, luaS_newlstr(L, buffer, tl));
    }
    total -= n-1;  /* got `n' strings to create 1 new */
    last -= n-1;
  } while (total > 1);  /* repeat until only 1 result left */
}


/* LuaPlus bitwise operators on 32-bit unsigned integers (numeric strings
** convert as in arithmetic; anything else is an arithmetic error). */
static uint32_t tobits (lua_Number n) {
  /* out-of-range (and NaN) doubles convert to 0 rather than being UB */
  if (!(n > -9.0e18 && n < 9.0e18)) return 0;
  return cast(uint32_t, cast(long long, n));
}

static void Bitwise (lua_State *L, StkId ra,
                     const TObject *rb, const TObject *rc, OpCode op) {
  TObject tempb, tempc;
  const TObject *b, *c;
  uint32_t x, y, r;
  if ((b = luaV_tonumber(rb, &tempb)) == NULL ||
      (c = luaV_tonumber(rc, &tempc)) == NULL)
    luaG_aritherror(L, rb, rc);
  x = tobits(nvalue(b));
  y = tobits(nvalue(c));
  switch (op) {
    case OP_BOR: r = x | y; break;
    case OP_BAND: r = x & y; break;
    case OP_SHL: r = x << (y & 31); break;
    default: r = x >> (y & 31); break;  /* OP_SHR */
  }
  setnvalue(ra, lua_numfloat(r));
}


static void Arith (lua_State *L, StkId ra,
                   const TObject *rb, const TObject *rc, TMS op) {
  TObject tempb, tempc;
  const TObject *b, *c;
  if ((b = luaV_tonumber(rb, &tempb)) != NULL &&
      (c = luaV_tonumber(rc, &tempc)) != NULL) {
    switch (op) {
      case TM_ADD: setnvalue(ra, lua_numfloat(nvalue(b) + nvalue(c))); break;
      case TM_SUB: setnvalue(ra, lua_numfloat(nvalue(b) - nvalue(c))); break;
      case TM_MUL: setnvalue(ra, lua_numfloat(nvalue(b) * nvalue(c))); break;
      case TM_DIV: setnvalue(ra, lua_numfloat(nvalue(b) / nvalue(c))); break;
      case TM_POW: {
        const TObject *f = luaH_getstr(hvalue(gt(L)), G(L)->tmname[TM_POW]);
        ptrdiff_t res = savestack(L, ra);
        if (!ttisfunction(f))
          luaG_runerror(L, "`__pow' (`^' operator) is not a function");
        callTMres(L, f, b, c);
        ra = restorestack(L, res);  /* previous call may change stack */
        setobjs2s(ra, L->top);
        break;
      }
      default: lua_assert(0); break;
    }
  }
  else if (!call_binTM(L, rb, rc, ra, op))
    luaG_aritherror(L, rb, rc);
}



/*
** some macros for common tasks in `luaV_execute'
*/

#define runtime_check(L, c)	{ if (!(c)) return 0; }

#define RA(i)	(base+GETARG_A(i))
/* to be used after possible stack reallocation */
#define XRA(i)	(L->base+GETARG_A(i))
#define RB(i)	(base+GETARG_B(i))
#define RKB(i)	((GETARG_B(i) < MAXSTACK) ? RB(i) : k+GETARG_B(i)-MAXSTACK)
#define RC(i)	(base+GETARG_C(i))
#define RKC(i)	((GETARG_C(i) < MAXSTACK) ? RC(i) : k+GETARG_C(i)-MAXSTACK)
#define KBx(i)	(k+GETARG_Bx(i))


#define dojump(pc, i)	((pc) += (i))


#define OSC_VM_OPCODES(VMCASE, VMNEXT, VMSYNC) \
      VMCASE(OP_MOVE) { \
        setobjs2s(ra, RB(i)); \
        VMNEXT(); \
      } \
      VMCASE(OP_LOADK) { \
        setobj2s(ra, KBx(i)); \
        VMNEXT(); \
      } \
      VMCASE(OP_LOADBOOL) { \
        setbvalue(ra, GETARG_B(i)); \
        if (GETARG_C(i)) pc++;  /* skip next instruction (if C) */ \
        VMNEXT(); \
      } \
      VMCASE(OP_LOADNIL) { \
        TObject *rb = RB(i); \
        do { \
          setnilvalue(rb--); \
        } while (rb >= ra); \
        VMNEXT(); \
      } \
      VMCASE(OP_GETUPVAL) { \
        int b = GETARG_B(i); \
        setobj2s(ra, cl->upvals[b]->v); \
        VMNEXT(); \
      } \
      VMCASE(OP_GETGLOBAL) { \
        TObject *rb = KBx(i); \
        const TObject *v; \
        lua_assert(ttisstring(rb) && ttistable(&cl->g)); \
        v = fast_getstr(hvalue(&cl->g), tsvalue(rb)); \
        if (!ttisnil(v)) { setobj2s(ra, v); } \
        else { \
          setobj2s(XRA(i), luaV_index(L, &cl->g, rb, 0)); \
          VMSYNC(); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_GETTABLE) { \
        StkId rb = RB(i); \
        TObject *rc = RKC(i); \
        if (ttistable(rb)) { \
          Table *_h = hvalue(rb); \
          if (ttisstring(rc)) { \
            TString *_ts = tsvalue(rc); \
            const TObject *_v = fast_getstr(_h, _ts); \
            if (!ttisnil(_v)) { setobj2s(ra, _v); } \
            else { \
              Table *_mt = _h->metatable; \
              if (_mt == hvalue(defaultmeta(L)) || (_mt->flags & (1u << TM_INDEX))) { \
                setnilvalue(ra); \
              } \
              else { \
                global_State *_g = G(L); \
                if (_g->index_cache != NULL) { \
                  IndexCacheEntry *_e = &_g->index_cache[index_cache_slot(_mt, _ts)]; \
                  if (_e->epoch == _g->index_cache_epoch && _e->mt == _mt && _e->key == _ts) { \
                    setobj2s(ra, &_e->val); \
                    VMNEXT(); \
                  } \
                } \
                setobj2s(XRA(i), luaV_index_str(L, rb, rc)); \
                VMSYNC(); \
              } \
            } \
          } \
          else if (ttisnumber(rc)) { \
            lua_Number _n = nvalue(rc); \
            if (_n >= 1.0 && _n <= cast(lua_Number, sizearray(_h))) { \
              int _k = cast(int, _n); \
              if (cast(lua_Number, _k) == _n) { \
                const TObject *_v = &_h->array[_k - 1]; \
                if (!ttisnil(_v)) { setobj2s(ra, _v); VMNEXT(); } \
                setobj2s(XRA(i), luaV_index(L, rb, rc, 0)); \
                VMSYNC(); \
                VMNEXT(); \
              } \
            } \
            { \
              const TObject *_v = luaH_get(_h, rc); \
              if (!ttisnil(_v)) { setobj2s(ra, _v); VMNEXT(); } \
            } \
            setobj2s(XRA(i), luaV_index(L, rb, rc, 0)); \
            VMSYNC(); \
          } \
          else { \
            const TObject *_v = luaH_get(_h, rc); \
            if (!ttisnil(_v)) { setobj2s(ra, _v); } \
            else { \
              setobj2s(XRA(i), luaV_index(L, rb, rc, 0)); \
              VMSYNC(); \
            } \
          } \
        } \
        else { \
          setobj2s(XRA(i), luaV_getnotable(L, rb, rc, 0)); \
          VMSYNC(); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_SETGLOBAL) { \
        TObject *_kb = KBx(i); \
        Table *_h = hvalue(&cl->g); \
        global_State *_g = G(L); \
        lua_assert(ttisstring(_kb) && ttistable(&cl->g)); \
        if (!isfrozen(_h) && !(_h->extra_flags & TABLE_IS_INDEX_TARGET) && \
            _h->metatable != _g->category_mt) { \
          TString *_ts = tsvalue(_kb); \
          TObject *_slot = fast_getstr_mut(_h, _ts); \
          if (_slot != NULL && !ttisnil(_slot) && \
              _g->cobj_key[1] != NULL && _ts != _g->cobj_key[1] && _ts != _g->cobj_key[2]) { \
            _h->flags = 0; \
            _h->extra_flags &= cast(lu_byte, ~TABLE_NO_METATABLE_FIELD); \
            setobj2t(_slot, ra); \
            VMNEXT(); \
          } \
        } \
        luaV_settable(L, &cl->g, _kb, ra); \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_SETUPVAL) { \
        int b = GETARG_B(i); \
        setobj(cl->upvals[b]->v, ra);  /* write barrier */ \
        VMNEXT(); \
      } \
      VMCASE(OP_SETTABLE) { \
        TObject *_kb = RKB(i); \
        TObject *_kc = RKC(i); \
        if (ttistable(ra)) { \
          Table *_h = hvalue(ra); \
          global_State *_g = G(L); \
          if (!isfrozen(_h) && !(_h->extra_flags & TABLE_IS_INDEX_TARGET) && \
              _h->metatable != _g->category_mt) { \
            if (ttisstring(_kb)) { \
              TString *_ts = tsvalue(_kb); \
              TObject *_slot = fast_getstr_mut(_h, _ts); \
              if (_slot != NULL && !ttisnil(_slot) && \
                  _g->cobj_key[1] != NULL && _ts != _g->cobj_key[1] && _ts != _g->cobj_key[2]) { \
                _h->flags = 0; \
                _h->extra_flags &= cast(lu_byte, ~TABLE_NO_METATABLE_FIELD); \
                setobj2t(_slot, _kc); \
                VMNEXT(); \
              } \
            } \
            else if (ttisnumber(_kb)) { \
              lua_Number _n = nvalue(_kb); \
              if (_n >= 1.0 && _n <= cast(lua_Number, sizearray(_h))) { \
                int _k = cast(int, _n); \
                if (cast(lua_Number, _k) == _n) { \
                  TObject *_slot = &_h->array[_k - 1]; \
                  if (!ttisnil(_slot)) { \
                    setobj2t(_slot, _kc); \
                    VMNEXT(); \
                  } \
                } \
              } \
            } \
          } \
        } \
        luaV_settable(L, ra, _kb, _kc); \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_NEWTABLE) { \
        int b = GETARG_B(i); \
        b = fb2int(b); \
        sethvalue(ra, luaH_new(L, b, GETARG_C(i))); \
        luaC_checkGC(L); \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_SELF) { \
        StkId rb = RB(i); \
        TObject *rc = RKC(i); \
        runtime_check(L, ttisstring(rc)); \
        setobjs2s(ra+1, rb); \
        if (ttistable(rb)) { \
          Table *_h = hvalue(rb); \
          TString *_ts = tsvalue(rc); \
          const TObject *_v = fast_getstr(_h, _ts); \
          if (!ttisnil(_v)) { setobj2s(ra, _v); } \
          else { \
            Table *_mt = _h->metatable; \
            if (_mt == hvalue(defaultmeta(L)) || (_mt->flags & (1u << TM_INDEX))) { \
              setnilvalue(ra); \
            } \
            else { \
              global_State *_g = G(L); \
              if (_g->index_cache != NULL) { \
                IndexCacheEntry *_e = &_g->index_cache[index_cache_slot(_mt, _ts)]; \
                if (_e->epoch == _g->index_cache_epoch && _e->mt == _mt && _e->key == _ts) { \
                  setobj2s(ra, &_e->val); \
                  VMNEXT(); \
                } \
              } \
              setobj2s(XRA(i), luaV_index_str(L, rb, rc)); \
              VMSYNC(); \
            } \
          } \
        } \
        else { \
          setobj2s(XRA(i), luaV_getnotable(L, rb, rc, 0)); \
          VMSYNC(); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_ADD) { \
        TObject *rb = RKB(i); \
        TObject *rc = RKC(i); \
        if (ttisnumber(rb) && ttisnumber(rc)) { \
          setarithvalue(ra, lua_numfloat(nvalue(rb) + nvalue(rc))); \
        } \
        else { \
          Arith(L, ra, rb, rc, TM_ADD); \
          VMSYNC(); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_SUB) { \
        TObject *rb = RKB(i); \
        TObject *rc = RKC(i); \
        if (ttisnumber(rb) && ttisnumber(rc)) { \
          setarithvalue(ra, lua_numfloat(nvalue(rb) - nvalue(rc))); \
        } \
        else { \
          Arith(L, ra, rb, rc, TM_SUB); \
          VMSYNC(); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_MUL) { \
        TObject *rb = RKB(i); \
        TObject *rc = RKC(i); \
        if (ttisnumber(rb) && ttisnumber(rc)) { \
          setarithvalue(ra, lua_numfloat(nvalue(rb) * nvalue(rc))); \
        } \
        else { \
          Arith(L, ra, rb, rc, TM_MUL); \
          VMSYNC(); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_DIV) { \
        TObject *rb = RKB(i); \
        TObject *rc = RKC(i); \
        if (ttisnumber(rb) && ttisnumber(rc)) { \
          setarithvalue(ra, lua_numfloat(nvalue(rb) / nvalue(rc))); \
        } \
        else { \
          Arith(L, ra, rb, rc, TM_DIV); \
          VMSYNC(); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_POW) { \
        Arith(L, ra, RKB(i), RKC(i), TM_POW); \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_BOR) \
      VMCASE(OP_BAND) \
      VMCASE(OP_SHL) \
      VMCASE(OP_SHR) { \
        Bitwise(L, ra, RKB(i), RKC(i), GET_OPCODE(i)); \
        VMNEXT(); \
      } \
      VMCASE(OP_UNM) { \
        const TObject *rb = RB(i); \
        TObject temp; \
        if (tonumber(rb, &temp)) { \
          setnvalue(ra, -nvalue(rb)); \
        } \
        else { \
          setnilvalue(&temp); \
          if (!call_binTM(L, RB(i), &temp, ra, TM_UNM)) \
            luaG_aritherror(L, RB(i), &temp); \
          VMSYNC(); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_NOT) { \
        int res = l_isfalse(RB(i));  /* next assignment may change this value */ \
        setbvalue(ra, res); \
        VMNEXT(); \
      } \
      VMCASE(OP_LEN) {  /* LuaPlus: # length operator */ \
        const TObject *rb = RB(i); \
        if (ttistable(rb)) { \
          Table *h = hvalue(rb); \
          int j = sizearray(h); \
          while (j > 0 && ttisnil(&h->array[j - 1])) j--; \
          setnvalue(ra, (lua_Number)j); \
        } \
        else if (ttisstring(rb)) { \
          setnvalue(ra, (lua_Number)tsvalue(rb)->tsv.len); \
        } \
        else { \
          luaG_typeerror(L, rb, "get length of"); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_CONCAT) { \
        int b = GETARG_B(i); \
        int c = GETARG_C(i); \
        luaV_concat(L, c-b+1, c);  /* may change `base' (and `ra') */ \
        base = L->base; \
        setobjs2s(RA(i), base+b); \
        luaC_checkGC(L); \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_JMP) { \
        dojump(pc, GETARG_sBx(i)); \
        VMNEXT(); \
      } \
      VMCASE(OP_EQ) { \
        if (equalobj(L, RKB(i), RKC(i)) != GETARG_A(i)) pc++; \
        else dojump(pc, GETARG_sBx(*pc) + 1); \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_LT) { \
        if (luaV_lessthan(L, RKB(i), RKC(i)) != GETARG_A(i)) pc++; \
        else dojump(pc, GETARG_sBx(*pc) + 1); \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_LE) { \
        if (luaV_lessequal(L, RKB(i), RKC(i)) != GETARG_A(i)) pc++; \
        else dojump(pc, GETARG_sBx(*pc) + 1); \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_TEST) { \
        TObject *rb = RB(i); \
        if (l_isfalse(rb) == GETARG_C(i)) pc++; \
        else { \
          setobjs2s(ra, rb); \
          dojump(pc, GETARG_sBx(*pc) + 1); \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_CALL) \
      VMCASE(OP_TAILCALL) { \
        StkId firstResult; \
        int b = GETARG_B(i); \
        int nresults; \
        if (b != 0) L->top = ra+b;  /* else previous instruction set top */ \
        nresults = GETARG_C(i) - 1; \
        if (iscfunction(ra) && \
            L->ci + 1 < L->end_ci && \
            (L->stack_last - L->top) >= LUA_MINSTACK && \
            !(L->hookmask & LUA_MASKCALL)) { \
          CallInfo *_ci; \
          int _n; \
          StkId _fr; \
          L->ci->u.l.savedpc = pc; \
          _ci = ++L->ci; \
          L->base = _ci->base = ra + 1; \
          _ci->top = L->top + LUA_MINSTACK; \
          _ci->state = CI_C; \
          lua_unlock(L); \
          _n = (*clvalue(ra)->c.f)(L); \
          lua_lock(L); \
          if (_n < 0) {  /* yield? */ \
            lua_assert(L->ci->state == (CI_C | CI_YIELD)); \
            (L->ci - 1)->u.l.savedpc = pc; \
            (L->ci - 1)->state = CI_SAVEDPC; \
            return NULL; \
          } \
          _fr = L->top - _n; \
          if (L->hookmask & LUA_MASKRET) { \
            luaD_poscall(L, nresults, _fr); \
            if (nresults >= 0) L->top = L->ci->top; \
            VMSYNC(); \
            VMNEXT(); \
          } \
          { \
            StkId _res = L->base - 1; \
            L->ci--; \
            base = L->base = L->ci->base; \
            if (nresults == 1) { \
              if (_fr < L->top) { setobjs2s(_res, _fr); } \
              else { setnilvalue(_res); } \
              L->top = L->ci->top; \
            } \
            else if (nresults == 0) { \
              L->top = L->ci->top; \
            } \
            else { \
              int _wanted = nresults; \
              while (_wanted != 0 && _fr < L->top) { \
                setobjs2s(_res++, _fr++); \
                _wanted--; \
              } \
              while (_wanted-- > 0) setnilvalue(_res++); \
              L->top = (nresults >= 0) ? L->ci->top : _res; \
            } \
          } \
          if (L->hookmask & (LUA_MASKLINE | LUA_MASKCOUNT)) { VMSYNC(); } \
          VMNEXT(); \
        } \
        else if (GET_OPCODE(i) == OP_CALL && isLfunction(ra) && L->hookmask == 0) { \
          LClosure *_ncl = &clvalue(ra)->l; \
          Proto *_p = _ncl->p; \
          if (!_p->is_vararg && L->ci + 1 < L->end_ci && \
              (L->stack_last - (ra + 1)) >= _p->maxstacksize) { \
            CallInfo *_caller = L->ci; \
            CallInfo *_ci = _caller + 1; \
            StkId _nbase = ra + 1; \
            StkId _ntop = _nbase + _p->maxstacksize; \
            _caller->u.l.savedpc = pc; \
            _caller->state = (CI_SAVEDPC | CI_CALLING); \
            L->ci = _ci; \
            _ci->base = _nbase; \
            _ci->top = _ntop; \
            _ci->u.l.savedpc = _p->code; \
            _ci->u.l.pc = &pc; \
            _ci->u.l.tailcalls = 0; \
            _ci->state = CI_HASFRAME; \
            while (L->top < _ntop) setnilvalue(L->top++); \
            L->top = _ntop; \
            cl = _ncl; \
            k = _p->k; \
            base = L->base = _nbase; \
            pc = _p->code; \
            VMNEXT(); \
          } \
        } \
        firstResult = luaD_precall(L, ra); \
        if (firstResult) { \
          if (firstResult > L->top) {  /* yield? */ \
            lua_assert(L->ci->state == (CI_C | CI_YIELD)); \
            (L->ci - 1)->u.l.savedpc = pc; \
            (L->ci - 1)->state = CI_SAVEDPC; \
            return NULL; \
          } \
          /* it was a C function (`precall' called it); adjust results */ \
          luaD_poscall(L, nresults, firstResult); \
          if (nresults >= 0) L->top = L->ci->top; \
          VMSYNC(); \
          VMNEXT(); \
        } \
        else {  /* it is a Lua function */ \
          if (GET_OPCODE(i) == OP_CALL) {  /* regular call? */ \
            (L->ci-1)->u.l.savedpc = pc;  /* save `pc' to return later */ \
            (L->ci-1)->state = (CI_SAVEDPC | CI_CALLING); \
          } \
          else {  /* tail call: put new frame in place of previous one */ \
            int aux; \
            base = (L->ci - 1)->base;  /* `luaD_precall' may change the stack */ \
            ra = RA(i); \
            if (L->openupval) luaF_close(L, base); \
            for (aux = 0; ra+aux < L->top; aux++)  /* move frame down */ \
              setobjs2s(base+aux-1, ra+aux); \
            (L->ci - 1)->top = L->top = base+aux;  /* correct top */ \
            lua_assert(L->ci->state & CI_SAVEDPC); \
            (L->ci - 1)->u.l.savedpc = L->ci->u.l.savedpc; \
            (L->ci - 1)->u.l.tailcalls++;  /* one more call lost */ \
            (L->ci - 1)->state = CI_SAVEDPC; \
            L->ci--;  /* remove new frame */ \
            L->base = L->ci->base; \
          } \
          goto callentry; \
        } \
      } \
      VMCASE(OP_RETURN) { \
        CallInfo *ci = L->ci - 1;  /* previous function frame */ \
        int b = GETARG_B(i); \
        if (b != 0) L->top = ra+b-1; \
        lua_assert(L->ci->state & CI_HASFRAME); \
        if (L->openupval) luaF_close(L, base); \
        L->ci->state = CI_SAVEDPC;  /* deactivate current function */ \
        L->ci->u.l.savedpc = pc; \
        /* previous function was running `here'? */ \
        if (!(ci->state & CI_CALLING)) { \
          lua_assert((ci->state & CI_C) || ci->u.l.pc != &pc); \
          return ra;  /* no: return */ \
        } \
        else {  /* yes: continue its execution */ \
          int nresults; \
          lua_assert(ttisfunction(ci->base - 1) && (ci->state & CI_SAVEDPC)); \
          lua_assert(GET_OPCODE(*(ci->u.l.savedpc - 1)) == OP_CALL); \
          nresults = GETARG_C(*(ci->u.l.savedpc - 1)) - 1; \
          if (L->hookmask == 0) { \
            StkId _res = L->base - 1; \
            StkId _fr = ra; \
            L->ci = ci; \
            base = L->base = ci->base; \
            if (nresults == 1) { \
              if (_fr < L->top) { setobjs2s(_res, _fr); } \
              else { setnilvalue(_res); } \
              L->top = ci->top; \
            } \
            else if (nresults == 0) { \
              L->top = ci->top; \
            } \
            else { \
              int _wanted = nresults; \
              while (_wanted != 0 && _fr < L->top) { \
                setobjs2s(_res++, _fr++); \
                _wanted--; \
              } \
              while (_wanted-- > 0) setnilvalue(_res++); \
              L->top = (nresults >= 0) ? ci->top : _res; \
            } \
            ci->u.l.pc = &pc; \
            ci->state = CI_HASFRAME; \
            pc = ci->u.l.savedpc; \
            cl = &clvalue(base - 1)->l; \
            k = cl->p->k; \
            VMNEXT(); \
          } \
          luaD_poscall(L, nresults, ra); \
          if (nresults >= 0) L->top = L->ci->top; \
          goto retentry; \
        } \
      } \
      VMCASE(OP_FORLOOP) { \
        lua_Number step, idx, limit; \
        const TObject *plimit = ra+1; \
        const TObject *pstep = ra+2; \
        if (!ttisnumber(ra)) \
          luaG_runerror(L, "`for' initial value must be a number"); \
        if (!tonumber(plimit, ra+1)) \
          luaG_runerror(L, "`for' limit must be a number"); \
        if (!tonumber(pstep, ra+2)) \
          luaG_runerror(L, "`for' step must be a number"); \
        step = nvalue(pstep); \
        idx = lua_numfloat(nvalue(ra) + step);  /* increment index */ \
        limit = nvalue(plimit); \
        if (step > 0 ? idx <= limit : idx >= limit) { \
          dojump(pc, GETARG_sBx(i));  /* jump back */ \
          chgnvalue(ra, idx);  /* update index */ \
        } \
        VMNEXT(); \
      } \
      VMCASE(OP_TFORLOOP) { \
        int nvar = GETARG_C(i) + 1; \
        StkId cb = ra + nvar + 2;  /* call base */ \
        if (iscfunction(ra) && clvalue(ra)->c.f == G(L)->next_fn && \
            ttistable(ra + 1) && \
            !(L->hookmask & (LUA_MASKCALL | LUA_MASKRET))) { \
          Table *_h = hvalue(ra + 1); \
          const TObject *_ck = ra + 2; \
          int _idx = -1; \
          if (ttisnil(_ck)) { \
            _idx = 0; \
          } \
          else if (ttisnumber(_ck)) { \
            lua_Number _kn = nvalue(_ck); \
            if (_kn >= 1.0 && _kn <= cast(lua_Number, sizearray(_h))) { \
              int _ki = cast(int, _kn); \
              if (cast(lua_Number, _ki) == _kn) { \
                _idx = _ki; \
              } \
            } \
          } \
          if (_idx >= 0) { \
            int _found = 0; \
            while (_idx < sizearray(_h)) { \
              if (!ttisnil(&_h->array[_idx])) { \
                int _j; \
                setnvalue(ra + 2, cast(lua_Number, _idx + 1)); \
                if (nvar >= 2) setobj2s(ra + 3, &_h->array[_idx]); \
                for (_j = 2; _j < nvar; _j++) setnilvalue(ra + 2 + _j); \
                _found = 1; \
                break; \
              } \
              _idx++; \
            } \
            if (!_found && _h->lsizenode > 0) { \
              int _nsize = sizenode(_h); \
              int _hi; \
              for (_hi = 0; _hi < _nsize; _hi++) { \
                Node *_n = &_h->node[_hi]; \
                if (!ttisnil(gval(_n))) { \
                  int _j; \
                  setobj2s(ra + 2, gkey(_n)); \
                  if (nvar >= 2) setobj2s(ra + 3, gval(_n)); \
                  for (_j = 2; _j < nvar; _j++) setnilvalue(ra + 2 + _j); \
                  _found = 1; \
                  break; \
                } \
              } \
            } \
            if (_found) { \
              dojump(pc, GETARG_sBx(*pc) + 1); \
            } else { \
              int _j; \
              for (_j = 0; _j < nvar; _j++) setnilvalue(ra + 2 + _j); \
              pc++; \
            } \
            VMNEXT(); \
          } \
          setobjs2s(cb, ra + 2); \
          if (luaH_next(L, _h, cb)) { \
            int _j; \
            setobjs2s(ra + 2, cb); \
            if (nvar >= 2) setobjs2s(ra + 3, cb + 1); \
            for (_j = 2; _j < nvar; _j++) setnilvalue(ra + 2 + _j); \
            dojump(pc, GETARG_sBx(*pc) + 1); \
          } else { \
            int _j; \
            for (_j = 0; _j < nvar; _j++) setnilvalue(ra + 2 + _j); \
            pc++; \
          } \
          VMNEXT(); \
        } \
        setobjs2s(cb, ra); \
        setobjs2s(cb+1, ra+1); \
        setobjs2s(cb+2, ra+2); \
        L->top = cb+3;  /* func. + 2 args (state and index) */ \
        luaD_call(L, cb, nvar); \
        L->top = L->ci->top; \
        ra = XRA(i) + 2;  /* final position of first result */ \
        cb = ra + nvar; \
        do {  /* move results to proper positions */ \
          nvar--; \
          setobjs2s(ra+nvar, cb+nvar); \
        } while (nvar > 0); \
        if (ttisnil(ra))  /* break loop? */ \
          pc++;  /* skip jump (break loop) */ \
        else \
          dojump(pc, GETARG_sBx(*pc) + 1);  /* jump back */ \
        VMSYNC(); \
        VMNEXT(); \
      } \
      VMCASE(OP_TFORPREP) {  /* for compatibility only */ \
        if (ttistable(ra)) { \
          global_State *_g = G(L); \
          TString *_nk = _g->next_key; \
          if (_nk == NULL) _nk = _g->next_key = luaS_newliteral(L, "next"); \
          setobjs2s(ra+1, ra); \
          setobj2s(ra, luaH_getstr(hvalue(gt(L)), _nk)); \
        } \
        dojump(pc, GETARG_sBx(i)); \
        VMNEXT(); \
      } \
      VMCASE(OP_SETLIST) \
      VMCASE(OP_SETLISTO) { \
        int bc; \
        int n; \
        Table *h; \
        runtime_check(L, ttistable(ra)); \
        h = hvalue(ra); \
        bc = GETARG_Bx(i); \
        if (GET_OPCODE(i) == OP_SETLIST) \
          n = (bc&(LFIELDS_PER_FLUSH-1)) + 1; \
        else { \
          n = L->top - ra - 1; \
          L->top = L->ci->top; \
        } \
        bc &= ~(LFIELDS_PER_FLUSH-1);  /* bc = bc - bc%FPF */ \
        for (; n > 0; n--) \
          setobj2t(luaH_setnum(L, h, bc+n), ra+n);  /* write barrier */ \
        VMNEXT(); \
      } \
      VMCASE(OP_CLOSE) { \
        luaF_close(L, ra); \
        VMNEXT(); \
      } \
      VMCASE(OP_CLOSURE) { \
        Proto *p; \
        Closure *ncl; \
        int nup, j; \
        p = cl->p->p[GETARG_Bx(i)]; \
        nup = p->nups; \
        ncl = luaF_newLclosure(L, nup, &cl->g); \
        ncl->l.p = p; \
        for (j=0; j<nup; j++, pc++) { \
          if (GET_OPCODE(*pc) == OP_GETUPVAL) \
            ncl->l.upvals[j] = cl->upvals[GETARG_B(*pc)]; \
          else { \
            lua_assert(GET_OPCODE(*pc) == OP_MOVE); \
            ncl->l.upvals[j] = luaF_findupval(L, base + GETARG_B(*pc)); \
          } \
        } \
        setclvalue(ra, ncl); \
        luaC_checkGC(L); \
        VMSYNC(); \
        VMNEXT(); \
      }


#define VM_SW_CASE(op)       case op:
#define VM_SW_FAST_NEXT()    goto fast_entry
#define VM_SW_HOOKED_NEXT()  goto hooked_loop
#define VM_HOOKED_SYNC()     do { base = L->base; } while (0)
#define VM_FAST_SYNC()       do { \
                               base = L->base; \
                               if (L->hookmask & (LUA_MASKLINE | LUA_MASKCOUNT)) \
                                 goto hooked_loop; \
                             } while (0)

#if (defined(__GNUC__) || defined(__clang__)) && !defined(OSC_NO_COMPUTED_GOTO)
#define VM_CG_CASE(op)       L_##op:
#define VM_CG_NEXT()         do { \
                               i = *pc++; \
                               ra = RA(i); \
                               goto *fast_dispatch[GET_OPCODE(i)]; \
                             } while (0)
#endif


StkId luaV_execute (lua_State *L) {
  LClosure *cl;
  TObject *k;
  const Instruction *pc;
  StkId base, ra;
  Instruction i;
#if (defined(__GNUC__) || defined(__clang__)) && !defined(OSC_NO_COMPUTED_GOTO)
  static const void *const fast_dispatch[NUM_OPCODES] = {
    &&L_OP_MOVE, &&L_OP_LOADK, &&L_OP_LOADBOOL, &&L_OP_LOADNIL,
    &&L_OP_GETUPVAL, &&L_OP_GETGLOBAL, &&L_OP_GETTABLE, &&L_OP_SETGLOBAL,
    &&L_OP_SETUPVAL, &&L_OP_SETTABLE, &&L_OP_NEWTABLE, &&L_OP_SELF,
    &&L_OP_ADD, &&L_OP_SUB, &&L_OP_MUL, &&L_OP_DIV,
    &&L_OP_POW, &&L_OP_BOR, &&L_OP_BAND, &&L_OP_SHL,
    &&L_OP_SHR, &&L_OP_UNM, &&L_OP_NOT, &&L_OP_LEN,
    &&L_OP_CONCAT, &&L_OP_JMP, &&L_OP_EQ, &&L_OP_LT,
    &&L_OP_LE, &&L_OP_TEST, &&L_OP_CALL, &&L_OP_TAILCALL,
    &&L_OP_RETURN, &&L_OP_FORLOOP, &&L_OP_TFORLOOP, &&L_OP_TFORPREP,
    &&L_OP_SETLIST, &&L_OP_SETLISTO, &&L_OP_CLOSE, &&L_OP_CLOSURE
  };
#ifdef __cplusplus
  static_assert(sizeof(fast_dispatch) / sizeof(fast_dispatch[0]) == NUM_OPCODES,
                "fast_dispatch must match NUM_OPCODES");
#endif
#endif

 callentry:  /* entry point when calling new functions */
  if (L->hookmask & LUA_MASKCALL) {
    L->ci->u.l.pc = &pc;
    luaD_callhook(L, LUA_HOOKCALL, -1);
  }
 retentry:  /* entry point when returning to old functions */
  L->ci->u.l.pc = &pc;
  lua_assert(L->ci->state == CI_SAVEDPC ||
             L->ci->state == (CI_SAVEDPC | CI_CALLING));
  L->ci->state = CI_HASFRAME;  /* activate frame */
  pc = L->ci->u.l.savedpc;
  cl = &clvalue(L->base - 1)->l;
  k = cl->p->k;
  base = L->base;
  if (L->hookmask & (LUA_MASKLINE | LUA_MASKCOUNT))
    goto hooked_loop;

 fast_entry:
#if (defined(__GNUC__) || defined(__clang__)) && !defined(OSC_NO_COMPUTED_GOTO)
  VM_CG_NEXT();
  OSC_VM_OPCODES(VM_CG_CASE, VM_CG_NEXT, VM_FAST_SYNC)
#else
  for (;;) {
    i = *pc++;
    ra = RA(i);
    lua_assert(L->ci->state & CI_HASFRAME);
    lua_assert(base == L->ci->base);
    lua_assert(L->top <= L->stack + L->stacksize && L->top >= base);
    lua_assert(L->top == L->ci->top ||
         GET_OPCODE(i) == OP_CALL ||   GET_OPCODE(i) == OP_TAILCALL ||
         GET_OPCODE(i) == OP_RETURN || GET_OPCODE(i) == OP_SETLISTO);
    switch (GET_OPCODE(i)) {
      OSC_VM_OPCODES(VM_SW_CASE, VM_SW_FAST_NEXT, VM_FAST_SYNC)
    }
  }
#endif

 hooked_loop:
  for (;;) {
    if (!(L->hookmask & (LUA_MASKLINE | LUA_MASKCOUNT))) {
      base = L->base;
      goto fast_entry;
    }
    i = *pc++;
    if (--L->hookcount == 0 || (L->hookmask & LUA_MASKLINE)) {
      traceexec(L);
      if (L->ci->state & CI_YIELD) {  /* did hook yield? */
        L->ci->u.l.savedpc = pc - 1;
        L->ci->state = CI_YIELD | CI_SAVEDPC;
        return NULL;
      }
    }
    base = L->base;
    ra = RA(i);
    lua_assert(L->ci->state & CI_HASFRAME);
    lua_assert(base == L->ci->base);
    lua_assert(L->top <= L->stack + L->stacksize && L->top >= base);
    lua_assert(L->top == L->ci->top ||
         GET_OPCODE(i) == OP_CALL ||   GET_OPCODE(i) == OP_TAILCALL ||
         GET_OPCODE(i) == OP_RETURN || GET_OPCODE(i) == OP_SETLISTO);
    switch (GET_OPCODE(i)) {
      OSC_VM_OPCODES(VM_SW_CASE, VM_SW_HOOKED_NEXT, VM_HOOKED_SYNC)
    }
  }
}


