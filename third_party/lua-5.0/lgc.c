/*
** $Id: lgc.c,v 1.171b 2003/04/03 13:35:34 roberto Exp $
** Garbage Collector
** See Copyright Notice in lua.h
*/

#include <algorithm>
#include <string.h>
#include <vector>

#define lgc_c

#include "lua.h"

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

#if defined(__GNUC__) || defined(__clang__)
#define OSC_PREFETCH(p) __builtin_prefetch((p), 0, 1)
#elif defined(_MSC_VER)
#include <intrin.h>
#include <xmmintrin.h>
#define OSC_PREFETCH(p) _mm_prefetch(cast(const char *, (p)), _MM_HINT_T1)
#else
#define OSC_PREFETCH(p) ((void)0)
#endif

/* Portable relaxed byte/size atomics for exact parallel stop-the-world mark
   (MSVC + GCC/Clang + TSan clean). */
#if defined(_MSC_VER)
static inline lu_byte gc_atomic_load_byte (const lu_byte *p) {
  return *cast(const volatile lu_byte *, p);
}
static inline lu_byte gc_atomic_fetch_or_byte (lu_byte *p, lu_byte mask) {
  return cast(lu_byte, _InterlockedOr8(cast(volatile char *, p), cast(char, mask)));
}
static inline void gc_atomic_store_byte (lu_byte *p, lu_byte val) {
  _InterlockedExchange8(cast(volatile char *, p), cast(char, val));
}
static inline size_t gc_atomic_fetch_add_size (size_t *p, size_t delta) {
#if defined(_WIN64)
  return cast(size_t, _InterlockedExchangeAdd64(
      cast(volatile long long *, p), cast(long long, delta)));
#else
  return cast(size_t, _InterlockedExchangeAdd(
      cast(volatile long *, p), cast(long, delta)));
#endif
}
#else
static inline lu_byte gc_atomic_load_byte (const lu_byte *p) {
  return __atomic_load_n(p, __ATOMIC_RELAXED);
}
static inline lu_byte gc_atomic_fetch_or_byte (lu_byte *p, lu_byte mask) {
  return __atomic_fetch_or(p, mask, __ATOMIC_RELAXED);
}
static inline void gc_atomic_store_byte (lu_byte *p, lu_byte val) {
  __atomic_store_n(p, val, __ATOMIC_RELAXED);
}
static inline size_t gc_atomic_fetch_add_size (size_t *p, size_t delta) {
  return __atomic_fetch_add(p, delta, __ATOMIC_RELAXED);
}
#endif

typedef struct GCState {
  GCObject *tmark;  /* list of marked objects to be traversed */
  GCObject *wk;  /* list of traversed key-weak tables (to be cleared) */
  GCObject *wv;  /* list of traversed value-weak tables */
  GCObject *wkv;  /* list of traversed key-value weak tables */
  global_State *g;
  lu_byte curwhite; /* cached g->currentwhite */
  lu_byte strkeep;  /* STR_FIXED | curwhite: strings with any bit set need no write */
} GCState;


/*
** some userful bit tricks
*/
#define setbit(x,b)	((x) |= (1<<(b)))
#define resetbit(x,b)	((x) &= cast(lu_byte, ~(1<<(b))))
#define testbit(x,b)	((x) & (1<<(b)))

#define unmark(x)	resetbit((x)->gch.marked, 0)
#define ismarked(x)	((x)->gch.marked & ((1<<4)|1))

#define stringmark(g,s) do { \
  if (((s)->tsv.marked & (STR_FIXED | (g)->currentwhite)) == 0) \
    (s)->tsv.marked = (g)->currentwhite; \
} while (0)

#define stringmark_fast(st,s) do { \
  if (((s)->tsv.marked & (st)->strkeep) == 0) \
    (s)->tsv.marked = (st)->curwhite; \
} while (0)


#define isfinalized(u)		(!testbit((u)->uv.marked, 1))
#define markfinalized(u)	resetbit((u)->uv.marked, 1)


#define KEYWEAKBIT    1
#define VALUEWEAKBIT  2
#define KEYWEAK         (1<<KEYWEAKBIT)
#define VALUEWEAK       (1<<VALUEWEAKBIT)



#define markobject(st,o) do { checkconsistency(o); \
  int _tt = ttype(o); \
  if (_tt >= LUA_TSTRING) { \
    GCObject *_gc = (o)->value.gc; \
    if (_tt == LUA_TSTRING) { \
      if ((_gc->ts.tsv.marked & (st)->strkeep) == 0) \
        _gc->ts.tsv.marked = (st)->curwhite; \
    } else if (_tt == LUA_TTABLE) { \
      if (!ismarked(_gc)) { \
        setbit(_gc->gch.marked, 0); \
        _gc->h.gclist = (st)->tmark; \
        (st)->tmark = _gc; \
      } \
    } else if (!ismarked(_gc)) { \
      reallymarkobject(st, _gc); \
    } \
  } } while (0)

#define condmarkobject(st,o,c) do { checkconsistency(o); \
  if ((c) && iscollectable(o)) { \
    GCObject *_gc = (o)->value.gc; \
    if (ttisstring(o)) { \
      if ((_gc->ts.tsv.marked & (st)->strkeep) == 0) \
        _gc->ts.tsv.marked = (st)->curwhite; \
    } else if (!ismarked(_gc)) { \
      reallymarkobject(st, _gc); \
    } \
  } } while (0)

#define markvalue(st,t) { if (!ismarked(valtogco(t))) \
		reallymarkobject(st, valtogco(t)); }



static void reallymarkobject (GCState *st, GCObject *o) {
  if (o->gch.tt == LUA_TSTRING) {
    stringmark(st->g, gcotots(o));
    return;
  }
  lua_assert(!ismarked(o));
  setbit(o->gch.marked, 0);  /* mark object */
  switch (o->gch.tt) {
    case LUA_TUSERDATA: {
      markvalue(st, gcotou(o)->uv.metatable);
      break;
    }
    case LUA_TFUNCTION: {
      gcotocl(o)->c.gclist = st->tmark;
      st->tmark = o;
      break;
    }
    case LUA_TTABLE: {
      gcotoh(o)->gclist = st->tmark;
      st->tmark = o;
      break;
    }
    case LUA_TTHREAD: {
      gcototh(o)->gclist = st->tmark;
      st->tmark = o;
      break;
    }
    case LUA_TPROTO: {
      gcotop(o)->gclist = st->tmark;
      st->tmark = o;
      break;
    }
    default: lua_assert(o->gch.tt == LUA_TSTRING);
  }
}


static void marktmu (GCState *st) {
  GCObject *u;
  for (u = st->g->tmudata; u; u = u->gch.next) {
    unmark(u);  /* may be marked, if left from previous GC */
    reallymarkobject(st, u);
  }
}


/* move `dead' udata that need finalization to list `tmudata' */
size_t luaC_separateudata (lua_State *L) {
  size_t deadmem = 0;
  GCObject **p = &G(L)->rootudata;
  GCObject *curr;
  GCObject *collected = NULL;  /* to collect udata with gc event */
  GCObject **lastcollected = &collected;
  while ((curr = *p) != NULL) {
    lua_assert(curr->gch.tt == LUA_TUSERDATA);
    if (ismarked(curr) || isfinalized(gcotou(curr)))
      p = &curr->gch.next;  /* don't bother with them */

    else if (fasttm(L, gcotou(curr)->uv.metatable, TM_GC) == NULL) {
      markfinalized(gcotou(curr));  /* don't need finalization */
      p = &curr->gch.next;
    }
    else {  /* must call its gc method */
      deadmem += sizeudata(gcotou(curr)->uv.len);
      *p = curr->gch.next;
      curr->gch.next = NULL;  /* link `curr' at the end of `collected' list */
      *lastcollected = curr;
      lastcollected = &curr->gch.next;
    }
  }
  /* insert collected udata with gc event into `tmudata' list */
  *lastcollected = G(L)->tmudata;
  G(L)->tmudata = collected;
  return deadmem;
}


static void removekey (Node *n) {
  setnilvalue(gval(n));  /* remove corresponding value ... */
  if (iscollectable(gkey(n)))
    setttype(gkey(n), LUA_TNONE);  /* dead key; remove it */
}


static void traversetable (GCState *st, Table *h) {
  int weakkey = 0;
  int weakvalue = 0;
  Table *mt = h->metatable;
  if (!ismarked(valtogco(mt))) {
    setbit(mt->marked, 0);
    mt->gclist = st->tmark;
    st->tmark = valtogco(mt);
  }
  lua_assert(h->lsizenode || h->node == st->g->dummynode);
  if (!(mt->flags & (1u << TM_MODE))) {
    if (mt->flags & TM_MODECACHED) {
      weakkey = (mt->flags & TM_WEAKKEY) != 0;
      weakvalue = (mt->flags & TM_WEAKVALUE) != 0;
    }
    else {
      const TObject *mode = luaT_gettm(mt, TM_MODE, st->g->tmname[TM_MODE]);
      if (mode != NULL) {
        if (ttisstring(mode)) {
          weakkey = (strchr(svalue(mode), 'k') != NULL);
          weakvalue = (strchr(svalue(mode), 'v') != NULL);
        }
        mt->flags |= cast(lu_byte, TM_MODECACHED |
                          (weakkey ? TM_WEAKKEY : 0) |
                          (weakvalue ? TM_WEAKVALUE : 0));
      }
    }
    if (weakkey || weakvalue) {  /* is really weak? */
      GCObject **weaklist;
      h->marked &= ~(KEYWEAK | VALUEWEAK);  /* clear bits */
      h->marked |= cast(lu_byte, (weakkey << KEYWEAKBIT) |
                                 (weakvalue << VALUEWEAKBIT));
      weaklist = (weakkey && weakvalue) ? &st->wkv :
                              (weakkey) ? &st->wk :
                                          &st->wv;
      h->gclist = *weaklist;  /* must be cleared after GC, ... */
      *weaklist = valtogco(h);  /* ... so put in the appropriate list */
    }
  }
  if (!weakkey && !weakvalue) {
    /* Fast path for normal (non-weak) tables (~99.9% of heap): forward linear
       scans friendly to HW prefetchers, inline table/string marking, and skip
       the hash loop completely when the table uses dummynode (lsizenode == 0). */
    if (h->sizearray > 0) {
      TObject *o = h->array;
      TObject *end = o + h->sizearray;
      for (; o < end; o++) {
        markobject(st, o);
      }
    }
    if (h->lsizenode > 0) {
      Node *n = h->node;
      Node *end = n + sizenode(h);
      for (; n < end; n++) {
        if (!ttisnil(gval(n))) {
          lua_assert(!ttisnil(gkey(n)));
          markobject(st, gkey(n));
          markobject(st, gval(n));
        }
      }
    }
    return;
  }
  if (!weakvalue && h->sizearray > 0) {
    TObject *o = h->array;
    TObject *end = o + h->sizearray;
    for (; o < end; o++)
      markobject(st, o);
  }
  if (h->lsizenode > 0) {
    Node *n = h->node;
    Node *end = n + sizenode(h);
    for (; n < end; n++) {
      if (!ttisnil(gval(n))) {
        lua_assert(!ttisnil(gkey(n)));
        condmarkobject(st, gkey(n), !weakkey);
        condmarkobject(st, gval(n), !weakvalue);
      }
    }
  }
}


static void traverseproto (GCState *st, Proto *f) {
  int i;
  if (f->source) stringmark(st->g, f->source);
  for (i=0; i<f->sizek; i++) {  /* mark literal strings */
    if (ttisstring(f->k+i))
      stringmark(st->g, tsvalue(f->k+i));
  }
  for (i=0; i<f->sizeupvalues; i++) {  /* mark upvalue names */
    if (f->upvalues[i]) stringmark(st->g, f->upvalues[i]);
  }
  for (i=0; i<f->sizep; i++)  /* mark nested protos */
    markvalue(st, f->p[i]);
  for (i=0; i<f->sizelocvars; i++) {  /* mark local-variable names */
    if (f->locvars[i].varname) stringmark(st->g, f->locvars[i].varname);
  }
  lua_assert(luaG_checkcode(f));
}



static void traverseclosure (GCState *st, Closure *cl) {
  if (cl->c.isC) {
    int i;
    for (i=0; i<cl->c.nupvalues; i++)  /* mark its upvalues */
      markobject(st, &cl->c.upvalue[i]);
  }
  else {
    int i;
    lua_assert(cl->l.nupvalues == cl->l.p->nups);
    markvalue(st, hvalue(&cl->l.g));
    markvalue(st, cl->l.p);
    for (i=0; i<cl->l.nupvalues; i++) {  /* mark its upvalues */
      UpVal *u = cl->l.upvals[i];
      markobject(st, u->v);
      if (!u->marked) u->marked = 1;
    }
  }
}


static void checkstacksizes (lua_State *L, StkId max) {
  int used = L->ci - L->base_ci;  /* number of `ci' in use */
  if (4*used < L->size_ci && 2*BASIC_CI_SIZE < L->size_ci)
    luaD_reallocCI(L, L->size_ci/2);  /* still big enough... */
  else condhardstacktests(luaD_reallocCI(L, L->size_ci));
  used = max - L->stack;  /* part of stack in use */
  if (4*used < L->stacksize && 2*(BASIC_STACK_SIZE+EXTRA_STACK) < L->stacksize)
    luaD_reallocstack(L, L->stacksize/2);  /* still big enough... */
  else condhardstacktests(luaD_reallocstack(L, L->stacksize));
}


static void traversestack (GCState *st, lua_State *L1) {
  StkId o, lim;
  CallInfo *ci;
  markobject(st, gt(L1));
  lim = L1->top;
  for (ci = L1->base_ci; ci <= L1->ci; ci++) {
    lua_assert(ci->top <= L1->stack_last);
    lua_assert(ci->state & (CI_C | CI_HASFRAME | CI_SAVEDPC));
    if (lim < ci->top)
      lim = ci->top;
  }
  for (o = L1->stack; o < L1->top; o++)
    markobject(st, o);
  for (; o <= lim; o++)
    setnilvalue(o);
  checkstacksizes(L1, lim);
}


static lu_mem propagatemarks_one (GCState *st) {
  GCObject *o = st->tmark;
  switch (o->gch.tt) {
    case LUA_TTABLE: {
      Table *h = gcotoh(o);
      GCObject *next = h->gclist;
      st->tmark = next;
      if (next) OSC_PREFETCH(next);
      if (h->sizearray > 0) OSC_PREFETCH(h->array);
      if (h->lsizenode > 0) OSC_PREFETCH(h->node);
      traversetable(st, h);
      return sizeof(Table) + sizeof(TObject) * h->sizearray +
             sizeof(Node) * sizenode(h);
    }
    case LUA_TFUNCTION: {
      Closure *cl = gcotocl(o);
      GCObject *next = cl->c.gclist;
      st->tmark = next;
      if (next) OSC_PREFETCH(next);
      traverseclosure(st, cl);
      return (cl->c.isC) ? sizeCclosure(cl->c.nupvalues) :
                           sizeLclosure(cl->l.nupvalues);
    }
    case LUA_TTHREAD: {
      lua_State *th = gcototh(o);
      GCObject *next = th->gclist;
      st->tmark = next;
      if (next) OSC_PREFETCH(next);
      traversestack(st, th);
      return sizeof(lua_State) + sizeof(TObject) * th->stacksize +
             sizeof(CallInfo) * th->size_ci;
    }
    case LUA_TPROTO: {
      Proto *p = gcotop(o);
      GCObject *next = p->gclist;
      st->tmark = next;
      if (next) OSC_PREFETCH(next);
      traverseproto(st, p);
      return 0;
    }
    default: lua_assert(0); return 0;
  }
}


static lu_mem propagatemarks (GCState *st) {
  lu_mem mf = 0;
  while (st->tmark) {  /* traverse marked objects */
    mf += propagatemarks_one(st);
  }
  return mf;
}


/*
** OpenSupCom: exact parallel stop-the-world mark.
** Runs only when the mutator is stopped (SimState::end_beat tick-70 GC) via
** g->parallel_for. Preserves the exact mathematical reachable set, weak-table
** clearing, and rootudata __gc order:
**  1. Uses relaxed byte atomics on gch.marked / UpVal::marked / TString::marked
**     (with a fast non-atomic pre-check on already-marked/frozen objects).
**  2. Reads mt->__mode strictly read-only via luaH_getstr (never mutates
**     mt->flags during parallel mark).
**  3. Records weak tables in worker-local vectors and applies KEYWEAK/VALUEWEAK
**     bits + weak-list linking serially post-barrier (zero RMW race on h->marked).
**  4. Uses worker-local vectors instead of intrusive gclist pointers and defers
**     checkstacksizes() to a serial post-barrier pass (zero heap alloc/free).
*/
#define GC_PAR_MAX_WORKERS     16
#define GC_PAR_CHUNK_SIZE      64u
#define GC_PAR_LOCAL_BUDGET    512u
#define GC_PAR_MIN_FRONTIER    128u
#define GC_PAR_GIANT_THRESHOLD 1024
#define GC_PAR_GIANT_CHUNK     512
#define GC_PAR_WEAK_MIN_SLOTS  1024u

struct ParWeakRec {
  Table *h;
  lu_byte bits;
};

struct ParShrinkRec {
  lua_State *th;
  StkId lim;
};

struct ParTableRange {
  Table *h;
  int start;
  int end;
  lu_byte flags; /* bit 0: is_node, bit 1: weakkey, bit 2: weakvalue */
};

struct ParWeakRange {
  Table *h;
  int start;
  int end;
  lu_byte is_node;
};

struct alignas(64) ParWorkerState {
  global_State *g = NULL;
  lu_byte curwhite = 0;
  lu_byte strkeep = 0;
  lu_mem mf = 0;
  std::vector<GCObject *> local;
  std::vector<GCObject *> overflow;
  std::vector<ParTableRange> giant_overflow;
  std::vector<ParWeakRec> weak;
  std::vector<ParShrinkRec> shrink;
};

struct ParMarkScratch {
  std::vector<GCObject *> frontier;
  std::vector<ParTableRange> giant_ranges;
  std::vector<Table *> par_wv_tables;
  std::vector<Table *> par_wk_tables;
  std::vector<ParWeakRange> weak_ranges;
  ParWorkerState workers[GC_PAR_MAX_WORKERS];
};

static ParMarkScratch *get_par_scratch (global_State *g) {
  if (g->gc_par_scratch == NULL) {
    g->gc_par_scratch = new ParMarkScratch();
  }
  return cast(ParMarkScratch *, g->gc_par_scratch);
}

void luaC_freeparscratch (global_State *g) {
  if (g->gc_par_scratch != NULL) {
    delete cast(ParMarkScratch *, g->gc_par_scratch);
    g->gc_par_scratch = NULL;
  }
}

struct ParMarkCtx {
  const std::vector<GCObject *> *frontier = NULL;
  const std::vector<ParTableRange> *giant_ranges = NULL;
  size_t next_idx = 0;
  size_t next_range = 0;
  ParWorkerState *workers = NULL;
};

static inline void par_stringmark (ParWorkerState *w, TString *s) {
  if ((gc_atomic_load_byte(&s->tsv.marked) & w->strkeep) == 0)
    gc_atomic_store_byte(&s->tsv.marked, w->curwhite);
}

static inline void par_claim_nonstring (ParWorkerState *w, GCObject *gc) {
  if ((gc_atomic_load_byte(&gc->gch.marked) & ((1u << 4u) | 1u)) != 0)
    return;
  if (gc == valtogco(w->g->mainthread))
    return;
  if ((gc_atomic_fetch_or_byte(&gc->gch.marked, 1u) & ((1u << 4u) | 1u)) != 0)
    return;
  if (gc->gch.tt == LUA_TUSERDATA) {
    Table *umt = gcotou(gc)->uv.metatable;
    if (umt != NULL) par_claim_nonstring(w, valtogco(umt));
  }
  else {
    w->local.push_back(gc);
  }
}

static inline void par_markobject (ParWorkerState *w, const TObject *o) {
  int tt = ttype(o);
  if (tt >= LUA_TSTRING) {
    GCObject *gc = o->value.gc;
    if (tt == LUA_TSTRING) {
      par_stringmark(w, &gc->ts);
    }
    else {
      par_claim_nonstring(w, gc);
    }
  }
}

static void push_giant_table_ranges (std::vector<ParTableRange> &out, Table *h,
                                     int weakkey, int weakvalue) {
  lu_byte base_flags = cast(lu_byte, (weakkey ? 2u : 0u) | (weakvalue ? 4u : 0u));
  if (!weakvalue && h->sizearray > 0) {
    int s;
    for (s = 0; s < h->sizearray; s += GC_PAR_GIANT_CHUNK) {
      ParTableRange r;
      r.h = h;
      r.start = s;
      r.end = (s + GC_PAR_GIANT_CHUNK < h->sizearray) ? (s + GC_PAR_GIANT_CHUNK) : h->sizearray;
      r.flags = base_flags;
      out.push_back(r);
    }
  }
  if (h->lsizenode > 0) {
    int nsize = sizenode(h);
    int s;
    for (s = 0; s < nsize; s += GC_PAR_GIANT_CHUNK) {
      ParTableRange r;
      r.h = h;
      r.start = s;
      r.end = (s + GC_PAR_GIANT_CHUNK < nsize) ? (s + GC_PAR_GIANT_CHUNK) : nsize;
      r.flags = cast(lu_byte, base_flags | 1u);
      out.push_back(r);
    }
  }
}

static void par_traversetable_header (ParWorkerState *w, Table *h,
                                      int *out_wk, int *out_wv) {
  int weakkey = 0;
  int weakvalue = 0;
  Table *mt = h->metatable;
  par_claim_nonstring(w, valtogco(mt));
  /* Strictly read-only TM_MODE probe: never mutate mt->flags in parallel! */
  if (!(mt->flags & (1u << TM_MODE))) {
    if (mt->flags & TM_MODECACHED) {
      weakkey = (mt->flags & TM_WEAKKEY) != 0;
      weakvalue = (mt->flags & TM_WEAKVALUE) != 0;
    }
    else {
      const TObject *mode = luaH_getstr(mt, w->g->tmname[TM_MODE]);
      if (ttisstring(mode)) {
        weakkey = (strchr(svalue(mode), 'k') != NULL);
        weakvalue = (strchr(svalue(mode), 'v') != NULL);
      }
    }
    if (weakkey || weakvalue) {
      ParWeakRec rec;
      rec.h = h;
      rec.bits = cast(lu_byte, (weakkey << KEYWEAKBIT) | (weakvalue << VALUEWEAKBIT));
      w->weak.push_back(rec);
    }
  }
  *out_wk = weakkey;
  *out_wv = weakvalue;
}

static void par_traverse_range (ParWorkerState *w, const ParTableRange &r) {
  Table *h = r.h;
  int is_node = (r.flags & 1u) != 0;
  int weakkey = (r.flags & 2u) != 0;
  int weakvalue = (r.flags & 4u) != 0;
  if (!is_node) {
    TObject *o = h->array + r.start;
    TObject *end = h->array + r.end;
    for (; o < end; o++) par_markobject(w, o);
  }
  else {
    Node *n = h->node + r.start;
    Node *end = h->node + r.end;
    if (!weakkey && !weakvalue) {
      for (; n < end; n++) {
        if (!ttisnil(gval(n))) {
          par_markobject(w, gkey(n));
          par_markobject(w, gval(n));
        }
      }
    }
    else {
      for (; n < end; n++) {
        if (!ttisnil(gval(n))) {
          if (!weakkey) par_markobject(w, gkey(n));
          if (!weakvalue) par_markobject(w, gval(n));
        }
      }
    }
  }
}

static void serial_traverse_range (GCState *st, const ParTableRange &r) {
  Table *h = r.h;
  int is_node = (r.flags & 1u) != 0;
  int weakkey = (r.flags & 2u) != 0;
  int weakvalue = (r.flags & 4u) != 0;
  if (!is_node) {
    TObject *o = h->array + r.start;
    TObject *end = h->array + r.end;
    for (; o < end; o++) markobject(st, o);
  }
  else {
    Node *n = h->node + r.start;
    Node *end = h->node + r.end;
    if (!weakkey && !weakvalue) {
      for (; n < end; n++) {
        if (!ttisnil(gval(n))) {
          lua_assert(!ttisnil(gkey(n)));
          markobject(st, gkey(n));
          markobject(st, gval(n));
        }
      }
    }
    else {
      for (; n < end; n++) {
        if (!ttisnil(gval(n))) {
          lua_assert(!ttisnil(gkey(n)));
          condmarkobject(st, gkey(n), !weakkey);
          condmarkobject(st, gval(n), !weakvalue);
        }
      }
    }
  }
}

static void par_traversetable (ParWorkerState *w, Table *h) {
  int weakkey = 0;
  int weakvalue = 0;
  par_traversetable_header(w, h, &weakkey, &weakvalue);
  if (!weakkey && !weakvalue) {
    if (h->sizearray > 0) {
      TObject *o = h->array;
      TObject *end = o + h->sizearray;
      for (; o < end; o++) par_markobject(w, o);
    }
    if (h->lsizenode > 0) {
      Node *n = h->node;
      Node *end = n + sizenode(h);
      for (; n < end; n++) {
        if (!ttisnil(gval(n))) {
          par_markobject(w, gkey(n));
          par_markobject(w, gval(n));
        }
      }
    }
    return;
  }
  if (!weakvalue && h->sizearray > 0) {
    TObject *o = h->array;
    TObject *end = o + h->sizearray;
    for (; o < end; o++) par_markobject(w, o);
  }
  if (h->lsizenode > 0) {
    Node *n = h->node;
    Node *end = n + sizenode(h);
    for (; n < end; n++) {
      if (!ttisnil(gval(n))) {
        if (!weakkey) par_markobject(w, gkey(n));
        if (!weakvalue) par_markobject(w, gval(n));
      }
    }
  }
}

static void par_traverseproto (ParWorkerState *w, Proto *f) {
  int i;
  if (f->source) par_stringmark(w, f->source);
  for (i = 0; i < f->sizek; i++) {
    if (ttisstring(f->k + i)) par_stringmark(w, tsvalue(f->k + i));
  }
  for (i = 0; i < f->sizeupvalues; i++) {
    if (f->upvalues[i]) par_stringmark(w, f->upvalues[i]);
  }
  for (i = 0; i < f->sizep; i++) {
    par_claim_nonstring(w, valtogco(f->p[i]));
  }
  for (i = 0; i < f->sizelocvars; i++) {
    if (f->locvars[i].varname) par_stringmark(w, f->locvars[i].varname);
  }
}

static void par_traverseclosure (ParWorkerState *w, Closure *cl) {
  int i;
  if (cl->c.isC) {
    for (i = 0; i < cl->c.nupvalues; i++)
      par_markobject(w, &cl->c.upvalue[i]);
  }
  else {
    par_claim_nonstring(w, valtogco(hvalue(&cl->l.g)));
    par_claim_nonstring(w, valtogco(cl->l.p));
    for (i = 0; i < cl->l.nupvalues; i++) {
      UpVal *u = cl->l.upvals[i];
      /* The value first, marked or not, as the serial mark does: an open
         upvalue is born marked (luaF_findupval), and nothing else reaches
         its value once the stack it points into is a dropped coroutine's. */
      par_markobject(w, u->v);
      if ((gc_atomic_load_byte(&u->marked) & 1u) == 0) {
        gc_atomic_fetch_or_byte(&u->marked, 1u);
      }
    }
  }
}

static void par_traversestack (ParWorkerState *w, lua_State *L1) {
  StkId o, lim;
  CallInfo *ci;
  int used_ci, used_stk;
  par_markobject(w, gt(L1));
  lim = L1->top;
  for (ci = L1->base_ci; ci <= L1->ci; ci++) {
    if (lim < ci->top) lim = ci->top;
  }
  for (o = L1->stack; o < L1->top; o++)
    par_markobject(w, o);
  for (; o <= lim; o++)
    setnilvalue(o);
  used_ci = cast(int, L1->ci - L1->base_ci);
  used_stk = cast(int, lim - L1->stack);
  if ((4 * used_ci < L1->size_ci && 2 * BASIC_CI_SIZE < L1->size_ci) ||
      (4 * used_stk < L1->stacksize && 2 * (BASIC_STACK_SIZE + EXTRA_STACK) < L1->stacksize)) {
    ParShrinkRec rec;
    rec.th = L1;
    rec.lim = lim;
    w->shrink.push_back(rec);
  }
}

static void par_drain_local (ParWorkerState *w) {
  size_t steps = 0;
  while (!w->local.empty() && steps < GC_PAR_LOCAL_BUDGET) {
    GCObject *o = w->local.back();
    w->local.pop_back();
    if (!w->local.empty()) OSC_PREFETCH(w->local.back());
    steps++;
    switch (o->gch.tt) {
      case LUA_TTABLE: {
        Table *h = gcotoh(o);
        int nsize = (h->lsizenode > 0) ? sizenode(h) : 0;
        if (h->sizearray + nsize >= GC_PAR_GIANT_THRESHOLD) {
          int wk = 0, wv = 0;
          par_traversetable_header(w, h, &wk, &wv);
          push_giant_table_ranges(w->giant_overflow, h, wk, wv);
        }
        else {
          if (h->sizearray > 0) OSC_PREFETCH(h->array);
          if (h->lsizenode > 0) OSC_PREFETCH(h->node);
          par_traversetable(w, h);
        }
        w->mf += sizeof(Table) + sizeof(TObject) * h->sizearray +
                 sizeof(Node) * sizenode(h);
        break;
      }
      case LUA_TFUNCTION: {
        Closure *cl = gcotocl(o);
        par_traverseclosure(w, cl);
        w->mf += (cl->c.isC) ? sizeCclosure(cl->c.nupvalues) :
                               sizeLclosure(cl->l.nupvalues);
        break;
      }
      case LUA_TTHREAD: {
        lua_State *th = gcototh(o);
        par_traversestack(w, th);
        w->mf += sizeof(lua_State) + sizeof(TObject) * th->stacksize +
                 sizeof(CallInfo) * th->size_ci;
        break;
      }
      case LUA_TPROTO: {
        par_traverseproto(w, gcotop(o));
        break;
      }
      default: break;
    }
  }
  if (!w->local.empty()) {
    w->overflow.insert(w->overflow.end(), w->local.begin(), w->local.end());
    w->local.clear();
  }
}

static void par_mark_task (void *ctx_ptr, size_t lo, size_t hi) {
  ParMarkCtx *ctx = cast(ParMarkCtx *, ctx_ptr);
  const std::vector<GCObject *> &frontier = *ctx->frontier;
  const std::vector<ParTableRange> &giant_ranges = *ctx->giant_ranges;
  const size_t total_objs = frontier.size();
  const size_t total_ranges = giant_ranges.size();
  size_t wid;
  for (wid = lo; wid < hi; wid++) {
    ParWorkerState *w = &ctx->workers[wid];
    for (;;) {
      size_t ridx = gc_atomic_fetch_add_size(&ctx->next_range, 1u);
      if (ridx >= total_ranges) break;
      par_traverse_range(w, giant_ranges[ridx]);
      if (!w->local.empty()) par_drain_local(w);
    }
    for (;;) {
      size_t start = gc_atomic_fetch_add_size(&ctx->next_idx, GC_PAR_CHUNK_SIZE);
      size_t end, i;
      if (start >= total_objs) break;
      end = start + GC_PAR_CHUNK_SIZE;
      if (end > total_objs) end = total_objs;
      for (i = start; i < end; i++) {
        w->local.push_back(frontier[i]);
      }
      par_drain_local(w);
    }
  }
}

static GCObject *gcobj_next_gclist (GCObject *o) {
  switch (o->gch.tt) {
    case LUA_TTABLE: return gcotoh(o)->gclist;
    case LUA_TFUNCTION: return gcotocl(o)->c.gclist;
    case LUA_TTHREAD: return gcototh(o)->gclist;
    case LUA_TPROTO: return gcotop(o)->gclist;
    default: return NULL;
  }
}

static void gcobj_set_gclist (GCObject *o, GCObject *next) {
  switch (o->gch.tt) {
    case LUA_TTABLE: gcotoh(o)->gclist = next; break;
    case LUA_TFUNCTION: gcotocl(o)->c.gclist = next; break;
    case LUA_TTHREAD: gcototh(o)->gclist = next; break;
    case LUA_TPROTO: gcotop(o)->gclist = next; break;
    default: break;
  }
}

static lu_mem propagatemarks_parallel (GCState *st) {
  global_State *g = st->g;
  int nw;
  lu_mem total_mf = 0;
  if (g->parallel_for == NULL || g->parallel_workers <= 1) {
    return propagatemarks(st);
  }
  nw = g->parallel_workers;
  if (nw > GC_PAR_MAX_WORKERS) nw = GC_PAR_MAX_WORKERS;

  ParMarkScratch *scratch = get_par_scratch(g);
  std::vector<GCObject *> &frontier = scratch->frontier;
  std::vector<ParTableRange> &giant_ranges = scratch->giant_ranges;
  frontier.clear();
  giant_ranges.clear();
  if (frontier.capacity() < 4096u) frontier.reserve(4096u);

  /* Drain all initial roots directly (splitting giant tables like registry(L)
     into 512-slot parallel ranges immediately in Wave 0). */
  while (st->tmark != NULL) {
    GCObject *o = st->tmark;
    st->tmark = gcobj_next_gclist(o);
    if (o->gch.tt == LUA_TTABLE) {
      Table *h = gcotoh(o);
      int nsize = (h->lsizenode > 0) ? sizenode(h) : 0;
      if (h->sizearray + nsize >= GC_PAR_GIANT_THRESHOLD) {
        int weakkey = 0;
        int weakvalue = 0;
        Table *mt = h->metatable;
        if (!ismarked(valtogco(mt))) {
          setbit(mt->marked, 0);
          mt->gclist = st->tmark;
          st->tmark = valtogco(mt);
        }
        if (!(mt->flags & (1u << TM_MODE))) {
          if (mt->flags & TM_MODECACHED) {
            weakkey = (mt->flags & TM_WEAKKEY) != 0;
            weakvalue = (mt->flags & TM_WEAKVALUE) != 0;
          }
          else {
            const TObject *mode = luaT_gettm(mt, TM_MODE, g->tmname[TM_MODE]);
            if (mode != NULL) {
              if (ttisstring(mode)) {
                weakkey = (strchr(svalue(mode), 'k') != NULL);
                weakvalue = (strchr(svalue(mode), 'v') != NULL);
              }
              mt->flags |= cast(lu_byte, TM_MODECACHED |
                                (weakkey ? TM_WEAKKEY : 0) |
                                (weakvalue ? TM_WEAKVALUE : 0));
            }
          }
          if (weakkey || weakvalue) {
            GCObject **weaklist = (weakkey && weakvalue) ? &st->wkv :
                                  (weakkey) ? &st->wk : &st->wv;
            h->marked &= ~(KEYWEAK | VALUEWEAK);
            h->marked |= cast(lu_byte, (weakkey << KEYWEAKBIT) |
                                       (weakvalue << VALUEWEAKBIT));
            h->gclist = *weaklist;
            *weaklist = valtogco(h);
          }
        }
        total_mf += sizeof(Table) + sizeof(TObject) * h->sizearray +
                    sizeof(Node) * sizenode(h);
        push_giant_table_ranges(giant_ranges, h, weakkey, weakvalue);
        continue;
      }
    }
    frontier.push_back(o);
  }

  if (frontier.size() < GC_PAR_MIN_FRONTIER && giant_ranges.size() < 4u) {
    for (size_t i = 0; i < giant_ranges.size(); i++) {
      serial_traverse_range(st, giant_ranges[i]);
    }
    for (size_t i = frontier.size(); i-- > 0;) {
      gcobj_set_gclist(frontier[i], st->tmark);
      st->tmark = frontier[i];
    }
    frontier.clear();
    giant_ranges.clear();
    return total_mf + propagatemarks(st);
  }

  ParWorkerState *workers = scratch->workers;
  for (int i = 0; i < nw; i++) {
    workers[i].g = g;
    workers[i].curwhite = st->curwhite;
    workers[i].strkeep = st->strkeep;
    workers[i].mf = 0;
    workers[i].local.clear();
    workers[i].overflow.clear();
    workers[i].giant_overflow.clear();
    workers[i].weak.clear();
    workers[i].shrink.clear();
    if (workers[i].local.capacity() < 1024u) workers[i].local.reserve(1024u);
  }

  while (frontier.size() >= GC_PAR_MIN_FRONTIER || giant_ranges.size() >= 4u) {
    ParMarkCtx ctx;
    ctx.frontier = &frontier;
    ctx.giant_ranges = &giant_ranges;
    ctx.next_idx = 0;
    ctx.next_range = 0;
    ctx.workers = workers;
    g->parallel_for(g->parallel_ud, cast(size_t, nw), 1u, par_mark_task, &ctx);

    size_t next_objs = 0;
    size_t next_ranges = 0;
    for (int i = 0; i < nw; i++) {
      next_objs += workers[i].overflow.size();
      next_ranges += workers[i].giant_overflow.size();
    }
    frontier.clear();
    giant_ranges.clear();
    if (next_objs == 0 && next_ranges == 0) break;
    if (next_objs > frontier.capacity()) frontier.reserve(next_objs);
    if (next_ranges > giant_ranges.capacity()) giant_ranges.reserve(next_ranges);
    for (int i = 0; i < nw; i++) {
      if (!workers[i].overflow.empty()) {
        frontier.insert(frontier.end(), workers[i].overflow.begin(),
                        workers[i].overflow.end());
        workers[i].overflow.clear();
      }
      if (!workers[i].giant_overflow.empty()) {
        giant_ranges.insert(giant_ranges.end(), workers[i].giant_overflow.begin(),
                            workers[i].giant_overflow.end());
        workers[i].giant_overflow.clear();
      }
    }
  }

  /* Serial post-barrier merge: apply weak-table bits & link lists, run deferred
     checkstacksizes, and finish any tiny frontier/giant tail serially. */
  for (int i = 0; i < nw; i++) {
    total_mf += workers[i].mf;
    for (size_t j = 0; j < workers[i].weak.size(); j++) {
      Table *h = workers[i].weak[j].h;
      lu_byte bits = workers[i].weak[j].bits;
      int wk = (bits & KEYWEAK) != 0;
      int wv = (bits & VALUEWEAK) != 0;
      GCObject **weaklist = (wk && wv) ? &st->wkv : (wk ? &st->wk : &st->wv);
      h->marked = cast(lu_byte, (h->marked & ~(KEYWEAK | VALUEWEAK)) | bits);
      h->gclist = *weaklist;
      *weaklist = valtogco(h);
    }
    workers[i].weak.clear();
    for (size_t j = 0; j < workers[i].shrink.size(); j++) {
      checkstacksizes(workers[i].shrink[j].th, workers[i].shrink[j].lim);
    }
    workers[i].shrink.clear();
  }

  if (!giant_ranges.empty()) {
    for (size_t i = 0; i < giant_ranges.size(); i++) {
      serial_traverse_range(st, giant_ranges[i]);
    }
    giant_ranges.clear();
  }
  if (!frontier.empty()) {
    for (size_t i = frontier.size(); i-- > 0;) {
      gcobj_set_gclist(frontier[i], st->tmark);
      st->tmark = frontier[i];
    }
    frontier.clear();
  }
  if (st->tmark != NULL) {
    total_mf += propagatemarks(st);
  }
  return total_mf;
}


static int valismarked (GCState *st, const TObject *o) {
  if (ttisstring(o)) {
    stringmark(st->g, tsvalue(o));  /* strings are `values', so are never weak */
    return 1;
  }
  /* (fixed -- a frozen object -- counts as marked: it is never collected) */
  return !iscollectable(o) || ismarked(o->value.gc);
}


/*
** clear collected keys from weaktables
*/
static void cleartablekeys (GCState *st, GCObject *l) {
  while (l) {
    Table *h = gcotoh(l);
    int i = sizenode(h);
    lua_assert(h->marked & KEYWEAK);
    while (i--) {
      Node *n = gnode(h, i);
      if (!valismarked(st, gkey(n)))  /* key was collected? */
        removekey(n);  /* remove entry from table */
    }
    l = h->gclist;
  }
}


/*
** clear collected values from weaktables
*/
static void cleartablevalues (GCState *st, GCObject *l) {
  while (l) {
    Table *h = gcotoh(l);
    int i = h->sizearray;
    lua_assert(h->marked & VALUEWEAK);
    while (i--) {
      TObject *o = &h->array[i];
      if (!valismarked(st, o))  /* value was collected? */
        setnilvalue(o);  /* remove value */
    }
    i = sizenode(h);
    while (i--) {
      Node *n = gnode(h, i);
      if (!valismarked(st, gval(n)))  /* value was collected? */
        removekey(n);  /* remove entry from table */
    }
    l = h->gclist;
  }
}


static void freeobj (lua_State *L, GCObject *o) {
  switch (o->gch.tt) {
    case LUA_TPROTO: luaF_freeproto(L, gcotop(o)); break;
    case LUA_TFUNCTION: luaF_freeclosure(L, gcotocl(o)); break;
    case LUA_TUPVAL: luaF_freeupval(L, gcotouv(o)); break;
    case LUA_TTABLE: luaH_free(L, gcotoh(o)); break;
    case LUA_TTHREAD: {
      lua_assert(gcototh(o) != L && gcototh(o) != G(L)->mainthread);
      luaE_freethread(L, gcototh(o));
      break;
    }
    case LUA_TSTRING: {
      luaM_free(L, o, sizestring(gcotots(o)->tsv.len));
      break;
    }
    case LUA_TUSERDATA: {
      luaM_free(L, o, sizeudata(gcotou(o)->uv.len));
      break;
    }
    default: lua_assert(0);
  }
}


static int sweeplist (lua_State *L, GCObject **p, int limit) {
  GCObject *curr;
  int count = 0;  /* number of collected items */
  int is_rootgc = (p == &G(L)->rootgc);
  while ((curr = *p) != NULL) {
    GCObject *next = curr->gch.next;
    if (next) OSC_PREFETCH(next);
    if ((curr->gch.marked & ~(KEYWEAK | VALUEWEAK)) > limit) {
      unmark(curr);
      p = &curr->gch.next;
    }
    else {
      count++;
      *p = next;
      freeobj(L, curr);
      if (is_rootgc && G(L)->nrootgc > 0) G(L)->nrootgc--;
    }
  }
  return count;
}


static void sweepstrings (lua_State *L, int all) {
  global_State *g = G(L);
  lu_byte deadwhite = otherwhite(g);
  int i;
  for (i=0; i<g->strt.size; i++) {  /* for each list */
    GCObject **p = &g->strt.hash[i];
    GCObject *curr;
    while ((curr = *p) != NULL) {
      if (!all && curr->gch.marked != deadwhite) {
        p = &curr->gch.next;
      }
      else {
        *p = curr->gch.next;
        freeobj(L, curr);
        g->strt.nuse--;
      }
    }
  }
}


static void checkbuffers (lua_State *L) {
  /* check size of string hash */
  if (G(L)->strt.nuse < cast(ls_nstr, G(L)->strt.size/4) &&
      G(L)->strt.size > MINSTRTABSIZE*2)
    luaS_resize(L, G(L)->strt.size/2);  /* table is too big */
  /* check size of buffer */
  if (luaZ_sizebuffer(&G(L)->buff) > LUA_MINBUFFER*2) {  /* buffer too big? */
    size_t newsize = luaZ_sizebuffer(&G(L)->buff) / 2;
    luaZ_resizebuffer(L, &G(L)->buff, newsize);
  }
}


/* the threshold a collection leaves: none in a state that collects only
   when told (OpenSupCom, M208c) */
static lu_mem nextthreshold (global_State *g, lu_mem deadmem) {
  return g->manualgc ? MAX_LUMEM : 2*g->nblocks - deadmem;
}


static void checkSizes (lua_State *L, size_t deadmem) {
  checkbuffers(L);
  G(L)->GCthreshold = nextthreshold(G(L), deadmem);  /* new threshold */
}


static void do1gcTM (lua_State *L, Udata *udata) {
  const TObject *tm = fasttm(L, udata->uv.metatable, TM_GC);
  if (tm != NULL) {
    setobj2s(L->top, tm);
    setuvalue(L->top+1, udata);
    L->top += 2;
    luaD_call(L, L->top - 2, 0);
  }
}


void luaC_callGCTM (lua_State *L) {
  lu_byte oldah = L->allowhook;
  L->allowhook = 0;  /* stop debug hooks during GC tag methods */
  L->top++;  /* reserve space to keep udata while runs its gc method */
  while (G(L)->tmudata != NULL) {
    GCObject *o = G(L)->tmudata;
    Udata *udata = gcotou(o);
    G(L)->tmudata = udata->uv.next;  /* remove udata from `tmudata' */
    udata->uv.next = G(L)->rootudata;  /* return it to `root' list */
    G(L)->rootudata = o;
    setuvalue(L->top - 1, udata);  /* keep a reference to it */
    unmark(o);
    markfinalized(udata);
    do1gcTM(L, udata);
  }
  L->top--;
  L->allowhook = oldah;  /* restore hooks */
}


void luaC_sweep (lua_State *L, int all) {
  global_State *g = G(L);
  luaC_endsweep(L);  /* (lua_close: the last collection's sweep, first) */
  if (all) all = 256;  /* larger than any mark */
  sweeplist(L, &g->rootudata, all);
  sweepstrings(L, all);
  sweeplist(L, &g->rootgc, all);
  if (all) {  /* lua_close: the frozen tables go too */
    sweeplist(L, &g->frozengc, all);
    luaM_freearray(L, g->frozenroots, g->sizefrozenroots, Table *);
    g->frozenroots = NULL;
    g->nfrozenroots = g->sizefrozenroots = 0;
  }
}


/* mark root set */
static void markroot (GCState *st, lua_State *L) {
  global_State *g = st->g;
  int i;
  markobject(st, defaultmeta(L));
  markobject(st, registry(L));
  /* LuaPlus: mark per-type metatables */
  for (i = 0; i <= NUM_TAGS; i++) {
    if (g->mt[i]) markvalue(st, g->mt[i]);
  }
  /* OpenSupCom: cached metatables and host keys */
  if (g->vector_mt) markvalue(st, g->vector_mt);
  if (g->category_mt) markvalue(st, g->category_mt);
  for (i = 0; i < LUA_HOSTKEYS; i++) {
    if (g->hostkey[i]) stringmark(g, g->hostkey[i]);
  }
  for (i = 0; i < 3; i++) {
    if (g->cobj_key[i]) stringmark(g, g->cobj_key[i]);
  }
  if (g->meta_key) stringmark(g, g->meta_key);
  if (g->n_key) stringmark(g, g->n_key);
  if (g->next_key) stringmark(g, g->next_key);
  for (i = 0; i <= NUM_TAGS; i++) {
    if (g->type_names[i]) stringmark(g, g->type_names[i]);
  }
  traversestack(st, g->mainthread);
  if (L != g->mainthread)  /* another thread is running? */
    markvalue(st, L);  /* cannot collect it */
  /* OpenSupCom (M224g): frozen roots, traversed though fixed (a frozen
     table is `marked', so markobject would pass it by) */
  for (i = 0; i < g->nfrozenroots; i++) {
    Table *h = g->frozenroots[i];
    h->gclist = st->tmark;
    st->tmark = valtogco(h);
  }
}


struct ParWeakClearCtx {
  const std::vector<ParWeakRange> *ranges = NULL;
  lu_byte curwhite = 0;
  lu_byte strkeep = 0;
  int clear_keys = 0; /* 0 = values, 1 = keys */
};

static inline int par_valismarked (lu_byte curwhite, lu_byte strkeep,
                                   const TObject *o) {
  if (ttisstring(o)) {
    TString *s = tsvalue(o);
    if ((gc_atomic_load_byte(&s->tsv.marked) & strkeep) == 0)
      gc_atomic_store_byte(&s->tsv.marked, curwhite);
    return 1;
  }
  return !iscollectable(o) || ismarked(o->value.gc);
}

static void par_clear_weak_task (void *ctx_ptr, size_t lo, size_t hi) {
  ParWeakClearCtx *ctx = cast(ParWeakClearCtx *, ctx_ptr);
  const std::vector<ParWeakRange> &ranges = *ctx->ranges;
  lu_byte curwhite = ctx->curwhite;
  lu_byte strkeep = ctx->strkeep;
  int clear_keys = ctx->clear_keys;
  size_t idx;
  for (idx = lo; idx < hi; idx++) {
    const ParWeakRange &r = ranges[idx];
    Table *h = r.h;
    if (clear_keys) {
      int i;
      lua_assert(r.is_node);
      for (i = r.start; i < r.end; i++) {
        Node *n = gnode(h, i);
        if (!par_valismarked(curwhite, strkeep, gkey(n)))
          removekey(n);
      }
    }
    else if (!r.is_node) {
      int i;
      for (i = r.start; i < r.end; i++) {
        TObject *o = &h->array[i];
        if (!par_valismarked(curwhite, strkeep, o))
          setnilvalue(o);
      }
    }
    else {
      int i;
      for (i = r.start; i < r.end; i++) {
        Node *n = gnode(h, i);
        if (!par_valismarked(curwhite, strkeep, gval(n)))
          removekey(n);
      }
    }
  }
}

static void run_parallel_weak_clear (GCState *st, ParMarkScratch *scratch,
                                     const std::vector<Table *> &tables,
                                     int clear_keys) {
  global_State *g = st->g;
  if (tables.empty()) return;
#ifndef NDEBUG
  {
    std::vector<const Table *> uniq(tables.begin(), tables.end());
    std::sort(uniq.begin(), uniq.end());
    lua_assert(std::adjacent_find(uniq.begin(), uniq.end()) == uniq.end());
  }
#endif
  size_t total_slots = 0;
  for (size_t i = 0; i < tables.size(); i++) {
    Table *h = tables[i];
    if (!clear_keys) total_slots += cast(size_t, h->sizearray);
    if (h->lsizenode > 0) total_slots += cast(size_t, sizenode(h));
  }
  if (g->parallel_for == NULL || g->parallel_workers <= 1 ||
      total_slots < GC_PAR_WEAK_MIN_SLOTS) {
    for (size_t i = 0; i < tables.size(); i++) {
      Table *h = tables[i];
      if (clear_keys) {
        if (h->lsizenode > 0) {
          int k = sizenode(h);
          while (k--) {
            Node *n = gnode(h, k);
            if (!valismarked(st, gkey(n))) removekey(n);
          }
        }
      }
      else {
        int k = h->sizearray;
        while (k--) {
          TObject *o = &h->array[k];
          if (!valismarked(st, o)) setnilvalue(o);
        }
        if (h->lsizenode > 0) {
          k = sizenode(h);
          while (k--) {
            Node *n = gnode(h, k);
            if (!valismarked(st, gval(n))) removekey(n);
          }
        }
      }
    }
    return;
  }

  std::vector<ParWeakRange> &ranges = scratch->weak_ranges;
  ranges.clear();
  for (size_t i = 0; i < tables.size(); i++) {
    Table *h = tables[i];
    if (!clear_keys && h->sizearray > 0) {
      int s;
      for (s = 0; s < h->sizearray; s += GC_PAR_GIANT_CHUNK) {
        ParWeakRange r;
        r.h = h;
        r.start = s;
        r.end = (s + GC_PAR_GIANT_CHUNK < h->sizearray) ? (s + GC_PAR_GIANT_CHUNK) : h->sizearray;
        r.is_node = 0;
        ranges.push_back(r);
      }
    }
    if (h->lsizenode > 0) {
      int nsize = sizenode(h);
      int s;
      for (s = 0; s < nsize; s += GC_PAR_GIANT_CHUNK) {
        ParWeakRange r;
        r.h = h;
        r.start = s;
        r.end = (s + GC_PAR_GIANT_CHUNK < nsize) ? (s + GC_PAR_GIANT_CHUNK) : nsize;
        r.is_node = 1;
        ranges.push_back(r);
      }
    }
  }
  if (ranges.empty()) return;

  ParWeakClearCtx ctx;
  ctx.ranges = &ranges;
  ctx.curwhite = st->curwhite;
  ctx.strkeep = st->strkeep;
  ctx.clear_keys = clear_keys;
  g->parallel_for(g->parallel_ud, ranges.size(), 1u, par_clear_weak_task, &ctx);
  ranges.clear();
}

static size_t mark (lua_State *L) {
  size_t deadmem;
  GCState st;
  global_State *g = G(L);
  st.g = g;
  st.curwhite = g->currentwhite;
  st.strkeep = cast(lu_byte, STR_FIXED | st.curwhite);
  st.tmark = NULL;
  st.wkv = st.wk = st.wv = NULL;
  markroot(&st, L);
  propagatemarks_parallel(&st);  /* mark all reachable objects */
  if (g->parallel_for != NULL && g->parallel_workers > 1 &&
      (st.wkv != NULL || st.wv != NULL || st.wk != NULL)) {
    ParMarkScratch *scratch = get_par_scratch(g);
    GCObject *l;
    scratch->par_wv_tables.clear();
    scratch->par_wk_tables.clear();
    for (l = st.wkv; l != NULL; l = gcotoh(l)->gclist) {
      scratch->par_wv_tables.push_back(gcotoh(l));
      scratch->par_wk_tables.push_back(gcotoh(l));
    }
    for (l = st.wv; l != NULL; l = gcotoh(l)->gclist) {
      scratch->par_wv_tables.push_back(gcotoh(l));
    }
    for (l = st.wk; l != NULL; l = gcotoh(l)->gclist) {
      scratch->par_wk_tables.push_back(gcotoh(l));
    }
    st.wkv = st.wv = st.wk = NULL;
    run_parallel_weak_clear(&st, scratch, scratch->par_wv_tables, 0);
    scratch->par_wv_tables.clear();
    deadmem = luaC_separateudata(L);  /* separate userdata to be preserved */
    marktmu(&st);  /* mark `preserved' userdata */
    deadmem += propagatemarks(&st);  /* remark, to propagate `preserveness' */
    run_parallel_weak_clear(&st, scratch, scratch->par_wk_tables, 1);
    scratch->par_wk_tables.clear();
    /* `propagatemarks' may resuscitate some weak tables; clear them too */
    cleartablekeys(&st, st.wk);
    cleartablevalues(&st, st.wv);
    cleartablekeys(&st, st.wkv);
    cleartablevalues(&st, st.wkv);
  }
  else {
    GCObject *wkv;
    cleartablevalues(&st, st.wkv);
    cleartablevalues(&st, st.wv);
    wkv = st.wkv;  /* keys must be cleared after preserving udata */
    st.wkv = NULL;
    st.wv = NULL;
    deadmem = luaC_separateudata(L);  /* separate userdata to be preserved */
    marktmu(&st);  /* mark `preserved' userdata */
    deadmem += propagatemarks(&st);  /* remark, to propagate `preserveness' */
    cleartablekeys(&st, wkv);
    /* `propagatemarks' may resuscitate some weak tables; clear them too */
    cleartablekeys(&st, st.wk);
    cleartablevalues(&st, st.wv);
    cleartablekeys(&st, st.wkv);
    cleartablevalues(&st, st.wkv);
  }
  /* Weak-table clearing may have removed keys from __index targets. */
  st.g->index_cache_epoch++;
  return deadmem;
}


/*
** OpenSupCom (M224g): a lazy sweep. A collection marks everything at once,
** as Lua 5.0 does, and sweeps userdata at once too. Both `rootgc' objects
** and `strt' string buckets (via 2-white string marking + luaS_newlstr read
** barrier) are swept incrementally in `luaC_sweepstep', a slice at a time.
** What scripts observe -- weak entries cleared, finalizers run -- still
** happens in the collection.
*/

/* what freeing an object costs, against stepping over a live one: a slice
   is a budget of work, not of objects, since the newest objects -- the first
   swept -- are mostly garbage, and freeing is most of a sweep's time */
#define SWEEPFREECOST	8

/* sweep `work' units of the sweep under way: 1 when none is */
int luaC_sweepstep (lua_State *L, int work) {
  global_State *g = G(L);
  GCObject *curr;
  if (!g->sweepstr_active && g->sweeppos == NULL) return 1;

  /* Adaptive pacing: scale the per-beat slice smoothly when sweep backlog grows
     so tick-70 luaC_endsweep() rarely flushes leftover dead objects synchronously. */
  if (work > 0 && work < MAX_INT / 24 && g->sweep_budget_ticks > 0) {
    size_t str_left = g->sweepstr_active && g->sweepstrgc < g->strt.size
                          ? cast(size_t, g->strt.size - g->sweepstrgc)
                          : 0u;
    size_t est_work = g->sweep_obj_remaining * 4u + str_left * 2u;
    size_t min_needed = est_work / cast(size_t, g->sweep_budget_ticks);
    int max_slice = work * 20;
    if (min_needed > cast(size_t, work)) {
      work = (min_needed > cast(size_t, max_slice)) ? max_slice : cast(int, min_needed);
    }
    if (g->sweep_budget_ticks > 1) g->sweep_budget_ticks--;
  }

  if (g->sweepstr_active) {
    lu_byte deadwhite = otherwhite(g);
    while (work > 0 && g->sweepstrgc < g->strt.size) {
      GCObject **p = &g->strt.hash[g->sweepstrgc++];
      if (*p == NULL) {
        work -= 1;
        continue;
      }
      while ((curr = *p) != NULL) {
        if (curr->gch.marked == deadwhite) {
          *p = curr->gch.next;
          freeobj(L, curr);
          g->strt.nuse--;
          work -= SWEEPFREECOST;
        }
        else {
          p = &curr->gch.next;
          work -= 1;
        }
      }
    }
    if (g->sweepstrgc >= g->strt.size) {
      g->sweepstr_active = 0;
      g->sweepstrgc = 0;
      if (g->strt.nuse < cast(ls_nstr, g->strt.size/4) &&
          g->strt.size > MINSTRTABSIZE*2)
        luaS_resize(L, g->strt.size/2);
    }
    if (g->sweepstr_active) return 0;
  }

  if (g->sweeppos != NULL) {
    while (work > 0 && (curr = *g->sweeppos) != NULL) {
      GCObject *next = curr->gch.next;
      if (next) OSC_PREFETCH(next);
      if (g->sweep_obj_remaining > 0) g->sweep_obj_remaining--;
      if ((curr->gch.marked & ~(KEYWEAK | VALUEWEAK)) > 0) {  /* alive */
        unmark(curr);
        g->sweeppos = &curr->gch.next;
        work -= 1;
      }
      else {  /* garbage */
        *g->sweeppos = next;
        freeobj(L, curr);
        if (g->nrootgc > 0) g->nrootgc--;
        work -= SWEEPFREECOST;
      }
    }
    if (*g->sweeppos != NULL) return 0;
    /* ended: the survivors lead, the objects made meanwhile follow */
    *g->sweeppos = g->rootgc;
    g->rootgc = g->sweepgc;
    g->sweepgc = NULL;
    g->sweeppos = NULL;
    g->sweep_obj_remaining = 0;
    g->sweep_budget_ticks = 0;
  }

  if (luaZ_sizebuffer(&g->buff) > LUA_MINBUFFER*2) {
    size_t newsize = luaZ_sizebuffer(&g->buff) / 2;
    luaZ_resizebuffer(L, &g->buff, newsize);
  }
  g->GCthreshold = nextthreshold(g, g->sweepdead);  /* as checkSizes sets it */
  return 1;
}


void luaC_endsweep (lua_State *L) {
  while (!luaC_sweepstep(L, MAX_INT)) {}
}


void luaC_collectgarbage (lua_State *L) {
  global_State *g = G(L);
  size_t deadmem;
  /* Bump before mark/sweep so external Table* and VM index caches never see ABA reuse. */
  g->gc_epoch++;
  g->index_cache_epoch++;
  luaC_endsweep(L);  /* the last collection's sweep ends before this one */
  g->currentwhite = otherwhite(g);  /* flip string white before marking */
  deadmem = mark(L);
  sweeplist(L, &g->rootudata, 0);
  if (g->lazysweep) {
    g->sweepstrgc = 0;
    g->sweepstr_active = 1;
    g->sweepgc = g->rootgc;
    g->rootgc = NULL;
    g->sweeppos = &g->sweepgc;
    g->sweepdead = deadmem;
    g->sweep_obj_remaining = g->nrootgc;
    g->sweep_budget_ticks = 60;  /* aim to finish cleanly before tick-70 GC */
    g->GCthreshold = MAX_LUMEM;  /* no collection until this sweep ends */
  }
  else {
    sweepstrings(L, 0);
    sweeplist(L, &g->rootgc, 0);
    checkSizes(L, deadmem);
  }
  luaC_callGCTM(L);
}


/*
** OpenSupCom (M224g): lua_freeze. Static data -- the blueprints, immutable
** Protos, and 0-upvalue C closures -- is most of the live heap, and a Lua 5.0
** collection marks and sweeps all of it every time. Freezing takes it out of
** both: a frozen object is fixed (its mark bit is `on' for good, so the mark
** passes it by and weak tables keep it) and moves off `rootgc' to `frozengc',
** which only lua_close sweeps. Its strings are fixed too. Only plain tables
** (no metatable), immutable Protos, and 0-upvalue C closures freeze; a frozen
** table holding anything else -- an LClosure, a CClosure with upvalues, a
** userdata, a table that can't freeze -- is a frozen root, which the mark
** still traverses, so what it holds lives. The write barrier (luaH_set,
** luaH_setnum, lua_setmetatable) makes a frozen table written to a root too.
*/

void luaC_frozenwrite (lua_State *L, Table *t) {
  global_State *g = G(L);
  g->frozen_write_epoch++;
  if (testbit(t->marked, FROZENROOTBIT)) return;
  luaM_growvector(L, g->frozenroots, g->nfrozenroots, g->sizefrozenroots,
                  Table *, MAX_INT, "frozen roots");
  g->frozenroots[g->nfrozenroots++] = t;
  setbit(t->marked, FROZENROOTBIT);
}


static int freezable (lua_State *L, const Table *t) {
  return t->metatable == hvalue(defaultmeta(L));
}

static int is_weak_table (lua_State *L, const Table *t) {
  Table *mt = t->metatable;
  if (mt == NULL || mt == hvalue(defaultmeta(L))) return 0;
  if (!(mt->flags & (1u << TM_MODE))) {
    const TObject *mode = luaH_getstr(mt, G(L)->tmname[TM_MODE]);
    if (ttisstring(mode) &&
        (strchr(svalue(mode), 'k') != NULL || strchr(svalue(mode), 'v') != NULL)) {
      return 1;
    }
  }
  return 0;
}

static int is_cobject_table (lua_State *L, Table *t) {
  global_State *g = G(L);
  if (t->lsizenode == 0) return 0;
  if (t->extra_flags & (TABLE_HAS_CUNIT | TABLE_HAS_SIMGEN)) return 1;
  if (g->cobj_key[0] == NULL) {
    g->cobj_key[0] = luaS_newliteral(L, "_c_object");
    g->cobj_key[1] = luaS_newliteral(L, "_c_unit");
    g->cobj_key[2] = luaS_newliteral(L, "_c_sim_gen");
  }
  if (!ttisnil(luaH_getstr(t, g->cobj_key[0]))) return 1;
  if (!ttisnil(luaH_getstr(t, g->cobj_key[1]))) return 1;
  return 0;
}

static int freezable_static (lua_State *L, Table *t) {
  if (t == NULL || t == hvalue(defaultmeta(L))) return 0;
  if (is_weak_table(L, t)) return 0;
  if (is_cobject_table(L, t)) return 0;
  return 1;
}


static void freeze_proto (lua_State *L, Proto *root_p) {
  Proto **stack = NULL;
  int n = 0, size = 0;
  if (root_p == NULL || isfrozen(root_p)) return;
  root_p->marked |= cast(lu_byte, (1<<FROZENBIT) | (1<<4));
  luaM_growvector(L, stack, n, size, Proto *, MAX_INT, "freeze proto");
  stack[n++] = root_p;
  while (n > 0) {
    Proto *p = stack[--n];
    int i;
    if (p->source != NULL) luaS_fix(p->source);
    for (i = 0; i < p->sizek; i++) {
      if (ttisstring(p->k + i)) luaS_fix(tsvalue(p->k + i));
    }
    for (i = 0; i < p->sizelocvars; i++) {
      if (p->locvars[i].varname != NULL) luaS_fix(p->locvars[i].varname);
    }
    for (i = 0; i < p->sizeupvalues; i++) {
      if (p->upvalues[i] != NULL) luaS_fix(p->upvalues[i]);
    }
    for (i = 0; i < p->sizep; i++) {
      Proto *sub = p->p[i];
      if (sub != NULL && !isfrozen(sub)) {
        sub->marked |= cast(lu_byte, (1<<FROZENBIT) | (1<<4));
        luaM_growvector(L, stack, n, size, Proto *, MAX_INT, "freeze proto");
        stack[n++] = sub;
      }
    }
  }
  luaM_freearray(L, stack, size, Proto *);
}


static void move_frozen_off_rootgc (global_State *g) {
  GCObject **p = &g->rootgc;
  GCObject *curr;
  while ((curr = *p) != NULL) {
    if (testbit(curr->gch.marked, FROZENBIT)) {
      *p = curr->gch.next;
      curr->gch.next = g->frozengc;
      g->frozengc = curr;
      if (g->nrootgc > 0) g->nrootgc--;
    }
    else p = &curr->gch.next;
  }
}


void luaC_freezeclosure (lua_State *L, Closure *cl) {
  luaC_endsweep(L);
  if (cl->c.isC) {
    if (cl->c.nupvalues == 0 && !isfrozen(&cl->c)) {
      cl->c.marked |= cast(lu_byte, (1<<FROZENBIT) | (1<<4));
      move_frozen_off_rootgc(G(L));
    }
  }
  else {
    freeze_proto(L, cl->l.p);
    move_frozen_off_rootgc(G(L));
  }
}


static void freeze_cclosures_in_table (Table *t) {
  int i;
  for (i = 0; i < t->sizearray; i++) {
    const TObject *o = &t->array[i];
    if (ttisfunction(o)) {
      Closure *cl = clvalue(o);
      if (cl->c.isC && cl->c.nupvalues == 0) {
        cl->c.marked |= cast(lu_byte, (1u<<FROZENBIT) | (1u<<4u));
      }
    }
  }
  for (i = 0; i < sizenode(t); i++) {
    const TObject *o = gval(gnode(t, i));
    if (ttisfunction(o)) {
      Closure *cl = clvalue(o);
      if (cl->c.isC && cl->c.nupvalues == 0) {
        cl->c.marked |= cast(lu_byte, (1u<<FROZENBIT) | (1u<<4u));
      }
    }
  }
}


void luaC_freezecode (lua_State *L) {
  global_State *g = G(L);
  GCObject *o;
  luaC_endsweep(L);  /* every live object on `rootgc' */
  for (o = g->rootgc; o != NULL; o = o->gch.next) {
    if (o->gch.tt == LUA_TPROTO) {
      freeze_proto(L, gcotop(o));
    }
  }
  if (ttistable(gt(L))) {
    Table *globals = hvalue(gt(L));
    const TObject *moho;
    freeze_cclosures_in_table(globals);
    moho = luaH_getstr(globals, luaS_newliteral(L, "moho"));
    if (ttistable(moho)) {
      luaC_freeze_static_tree(L, hvalue(moho));
    }
  }
  move_frozen_off_rootgc(g);
}


void luaC_freeze (lua_State *L, Table *root) {
  global_State *g = G(L);
  Table **stack = NULL;
  int n = 0, size = 0;
  if (isfrozen(root) || !freezable(L, root)) return;
  luaC_endsweep(L);  /* every object on `rootgc' */
  root->marked |= cast(lu_byte, (1<<FROZENBIT) | (1<<4));
  luaM_growvector(L, stack, n, size, Table *, MAX_INT, "freeze");
  stack[n++] = root;
  while (n > 0) {
    Table *t = stack[--n];
    int holdsother = 0;
    int i = t->sizearray + sizenode(t) * 2;
    while (i--) {
      const TObject *o;
      if (i < t->sizearray) o = &t->array[i];
      else {
        Node *nd = gnode(t, (i - t->sizearray) / 2);
        if (ttisnil(gval(nd))) continue;
        o = ((i - t->sizearray) % 2) ? gkey(nd) : gval(nd);
      }
      if (!iscollectable(o)) continue;
      if (ttisstring(o)) {
        luaS_fix(tsvalue(o));
      }
      else if (ttistable(o) && isfrozen(hvalue(o))) {
        /* already frozen */
      }
      else if (ttistable(o) && freezable(L, hvalue(o))) {
        Table *c = hvalue(o);
        c->marked |= cast(lu_byte, (1<<FROZENBIT) | (1<<4));
        luaM_growvector(L, stack, n, size, Table *, MAX_INT, "freeze");
        stack[n++] = c;
      }
      else if (ttisfunction(o)) {
        Closure *cl = clvalue(o);
        if (cl->c.isC && cl->c.nupvalues == 0) {
          cl->c.marked |= cast(lu_byte, (1<<FROZENBIT) | (1<<4));
        }
        else {
          if (!cl->c.isC) freeze_proto(L, cl->l.p);
          holdsother = 1;
        }
      }
      else holdsother = 1;
    }
    if (holdsother) luaC_frozenwrite(L, t);
  }
  luaM_freearray(L, stack, size, Table *);
  move_frozen_off_rootgc(g);
}


void luaC_freeze_static_tree (lua_State *L, Table *root) {
  global_State *g = G(L);
  Table **stack = NULL;
  int n = 0, size = 0;
  if (isfrozen(root) || !freezable_static(L, root)) return;
  luaC_endsweep(L);  /* every live object on `rootgc' */
  root->marked |= cast(lu_byte, (1u << FROZENBIT) | (1u << 4u));
  luaM_growvector(L, stack, n, size, Table *, MAX_INT, "freeze static");
  stack[n++] = root;
  while (n > 0) {
    Table *t = stack[--n];
    Table *mt = t->metatable;
    int holdsother = 0;
    int i = t->sizearray + sizenode(t) * 2;
    /* Traverse t->metatable so freezing a metatabled table never strands mt! */
    if (mt != NULL && mt != hvalue(defaultmeta(L))) {
      if (isfrozen(mt)) {
        /* already frozen */
      }
      else if (freezable_static(L, mt)) {
        mt->marked |= cast(lu_byte, (1u << FROZENBIT) | (1u << 4u));
        luaM_growvector(L, stack, n, size, Table *, MAX_INT, "freeze static");
        stack[n++] = mt;
      }
      else {
        holdsother = 1;
      }
    }
    while (i--) {
      const TObject *o;
      if (i < t->sizearray) o = &t->array[i];
      else {
        Node *nd = gnode(t, (i - t->sizearray) / 2);
        if (ttisnil(gval(nd))) continue;
        o = ((i - t->sizearray) % 2) ? gkey(nd) : gval(nd);
      }
      if (!iscollectable(o)) continue;
      if (ttisstring(o)) {
        luaS_fix(tsvalue(o));
      }
      else if (ttistable(o) && isfrozen(hvalue(o))) {
        /* already frozen */
      }
      else if (ttistable(o) && freezable_static(L, hvalue(o))) {
        Table *c = hvalue(o);
        c->marked |= cast(lu_byte, (1u << FROZENBIT) | (1u << 4u));
        luaM_growvector(L, stack, n, size, Table *, MAX_INT, "freeze static");
        stack[n++] = c;
      }
      else if (ttisfunction(o)) {
        Closure *cl = clvalue(o);
        if (cl->c.isC && cl->c.nupvalues == 0) {
          cl->c.marked |= cast(lu_byte, (1u << FROZENBIT) | (1u << 4u));
        }
        else {
          if (!cl->c.isC) freeze_proto(L, cl->l.p);
          holdsother = 1;
        }
      }
      else holdsother = 1;
    }
    if (holdsother) luaC_frozenwrite(L, t);
  }
  luaM_freearray(L, stack, size, Table *);
  move_frozen_off_rootgc(g);
}


void luaC_link (lua_State *L, GCObject *o, lu_byte tt) {
  o->gch.next = G(L)->rootgc;
  G(L)->rootgc = o;
  G(L)->nrootgc++;
  o->gch.marked = 0;
  o->gch.tt = tt;
}

