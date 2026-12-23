/*
** $Id: lgc.c,v 1.171b 2003/04/03 13:35:34 roberto Exp $
** Garbage Collector
** See Copyright Notice in lua.h
*/

#include <algorithm>
#include <unordered_set>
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
static inline lu_byte gc_atomic_fetch_and_byte (lu_byte *p, lu_byte mask) {
  return cast(lu_byte, _InterlockedAnd8(cast(volatile char *, p), cast(char, mask)));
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
static inline lu_byte gc_atomic_fetch_and_byte (lu_byte *p, lu_byte mask) {
  return __atomic_fetch_and(p, mask, __ATOMIC_RELAXED);
}
static inline void gc_atomic_store_byte (lu_byte *p, lu_byte val) {
  __atomic_store_n(p, val, __ATOMIC_RELAXED);
}
static inline size_t gc_atomic_fetch_add_size (size_t *p, size_t delta) {
  return __atomic_fetch_add(p, delta, __ATOMIC_RELAXED);
}
#endif

/* OpenSupCom: the collector's lists are its own; stock Lua strings them
   through the objects, a pointer in every table for one use in a collection */
typedef struct GCState {
  std::vector<GCObject *> tmark;  /* marked objects to be traversed, the last first */
  std::vector<Table *> wk;  /* traversed key-weak tables (to be cleared) */
  std::vector<Table *> wv;  /* traversed value-weak tables */
  std::vector<Table *> wkv;  /* traversed key-value weak tables */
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
  if (iscollectable(o)) { \
    GCObject *_gc = rawgcvalue(o); \
    if (ttisstring(o)) { \
      if ((_gc->ts.tsv.marked & (st)->strkeep) == 0) \
        _gc->ts.tsv.marked = (st)->curwhite; \
    } else if (ttistable(o)) { \
      if (!ismarked(_gc)) { \
        setbit(_gc->gch.marked, 0); \
        (st)->tmark.push_back(_gc); \
      } \
    } else if (!ismarked(_gc)) { \
      reallymarkobject(st, _gc); \
    } \
  } } while (0)

#define condmarkobject(st,o,c) do { checkconsistency(o); \
  if ((c) && iscollectable(o)) { \
    GCObject *_gc = rawgcvalue(o); \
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
    default: {
      lua_assert(o->gch.tt == LUA_TFUNCTION || o->gch.tt == LUA_TTABLE ||
                 o->gch.tt == LUA_TTHREAD || o->gch.tt == LUA_TPROTO);
      st->tmark.push_back(o);
    }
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
    setdeadkey(gkey(n));  /* dead key; remove it */
}


static std::vector<Table *> &weaklist (GCState *st, int weakkey, int weakvalue) {
  return (weakkey && weakvalue) ? st->wkv : (weakkey ? st->wk : st->wv);
}


static void traversetable (GCState *st, Table *h) {
  int weakkey = 0;
  int weakvalue = 0;
  Table *mt = h->metatable;
  if (!ismarked(valtogco(mt))) {
    setbit(mt->marked, 0);
    st->tmark.push_back(valtogco(mt));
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
      h->marked &= ~(KEYWEAK | VALUEWEAK);  /* clear bits */
      h->marked |= cast(lu_byte, (weakkey << KEYWEAKBIT) |
                                 (weakvalue << VALUEWEAKBIT));
      /* must be cleared after GC, so put in the appropriate list */
      weaklist(st, weakkey, weakvalue).push_back(h);
    }
  }
  if (!weakkey && !weakvalue) {
    /* Fast path for normal (non-weak) tables (~99.9% of heap): forward linear
       scans friendly to HW prefetchers, inline table/string marking, and skip
       the hash loop completely when the table uses dummynode (lsizenode == 0). */
    if (sizearray(h) > 0) {
      TObject *o = h->array;
      TObject *end = o + sizearray(h);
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
  if (!weakvalue && sizearray(h) > 0) {
    TObject *o = h->array;
    TObject *end = o + sizearray(h);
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
  GCObject *o = st->tmark.back();
  st->tmark.pop_back();
  if (!st->tmark.empty()) OSC_PREFETCH(st->tmark.back());
  switch (o->gch.tt) {
    case LUA_TTABLE: {
      Table *h = gcotoh(o);
      OSC_PREFETCH(arrayhead(h));
      if (h->lsizenode > 0) OSC_PREFETCH(h->node);
      traversetable(st, h);
      return sizeof(Table) + sizeof(TObject) * sizearray(h) +
             sizeof(Node) * sizenode(h);
    }
    case LUA_TFUNCTION: {
      Closure *cl = gcotocl(o);
      traverseclosure(st, cl);
      return (cl->c.isC) ? sizeCclosure(cl->c.nupvalues) :
                           sizeLclosure(cl->l.nupvalues);
    }
    case LUA_TTHREAD: {
      lua_State *th = gcototh(o);
      traversestack(st, th);
      return sizeof(lua_State) + sizeof(TObject) * th->stacksize +
             sizeof(CallInfo) * th->size_ci;
    }
    case LUA_TPROTO: {
      Proto *p = gcotop(o);
      traverseproto(st, p);
      return 0;
    }
    default: lua_assert(0); return 0;
  }
}


static lu_mem propagatemarks (GCState *st) {
  lu_mem mf = 0;
  while (!st->tmark.empty()) {  /* traverse marked objects */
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
**  3. Records weak tables in worker-local vectors, joined post-barrier; their
**     KEYWEAK/VALUEWEAK bits are set by the worker that claimed them.
**  4. Uses worker-local vectors instead of intrusive gclist pointers and defers
**     checkstacksizes() to a serial post-barrier pass (zero heap alloc/free).
*/
#define GC_PAR_MAX_WORKERS     16
#define GC_PAR_CHUNK_SIZE      64u
#define GC_PAR_LOCAL_BUDGET    512u
#define GC_PAR_MIN_FRONTIER    128u
#define GC_PAR_GIANT_THRESHOLD 1024
#define GC_PAR_GIANT_CHUNK     512
#define GC_PAR_WEAK_TABLES     64u  /* weak tables cleared at a time */
/* The heap is far larger than any cache, and most of a mark is waiting for it.
   So a worker asks for an object's memory when it finds it, and looks at it so
   many finds later; and again for what it holds, before traversing it. */
#define GC_PAR_CLAIMS_AHEAD    16u
#define GC_PAR_PARTS_AHEAD     4u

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

struct alignas(64) ParWorkerState {
  global_State *g = NULL;
  lu_byte curwhite = 0;
  lu_byte strkeep = 0;
  lu_mem mf = 0;
  GCObject *claims[GC_PAR_CLAIMS_AHEAD] = {};  /* found, not looked at yet */
  GCObject *parts[GC_PAR_PARTS_AHEAD] = {};  /* claimed, their parts on the way */
  unsigned int nclaims = 0;
  unsigned int nparts = 0;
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

static inline void par_claim_nonstring (ParWorkerState *w, GCObject *gc);

/* mark `gc', if no worker has, to be traversed */
static inline void par_claim_now (ParWorkerState *w, GCObject *gc) {
  if ((gc_atomic_load_byte(&gc->gch.marked) & ((1u << 4u) | 1u)) != 0)
    return;
  if (gc == valtogco(w->g->mainthread))
    return;
  if ((gc_atomic_fetch_or_byte(&gc->gch.marked, 1u) & ((1u << 4u) | 1u)) != 0)
    return;
  if (gc->gch.tt == LUA_TUSERDATA) {
    Table *umt = gcotou(gc)->uv.metatable;
    if (umt != NULL) par_claim_nonstring(w, valtogco(umt));
    return;
  }
  if (gc->gch.tt == LUA_TTABLE) {
    /* an empty one, as half of them are, is done with: weak or not, it has
       nothing to mark, nor to clear */
    const Table *h = gcotoh(gc);
    if (h->lsizenode == 0 && !hasarray(h) &&
        (gc_atomic_load_byte(&h->metatable->marked) & ((1u << 4u) | 1u)) != 0) {
      w->mf += sizeof(Table);
      return;
    }
  }
  w->local.push_back(gc);
}

static inline void par_claim_nonstring (ParWorkerState *w, GCObject *gc) {
  OSC_PREFETCH(gc);
  std::swap(gc, w->claims[w->nclaims++ % GC_PAR_CLAIMS_AHEAD]);
  if (gc != NULL) par_claim_now(w, gc);
}

/* the claims still waiting (one may add another: a userdata's metatable) */
static void par_flush_claims (ParWorkerState *w) {
  int any;
  do {
    any = 0;
    for (unsigned int i = 0; i < GC_PAR_CLAIMS_AHEAD; i++) {
      GCObject *gc = NULL;
      std::swap(gc, w->claims[w->nclaims++ % GC_PAR_CLAIMS_AHEAD]);
      if (gc != NULL) {
        par_claim_now(w, gc);
        any = 1;
      }
    }
  } while (any);
}

static inline void par_markobject (ParWorkerState *w, const TObject *o) {
  if (iscollectable(o)) {
    GCObject *gc = rawgcvalue(o);
    if (ttisstring(o)) {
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
  if (!weakvalue && sizearray(h) > 0) {
    int s;
    for (s = 0; s < sizearray(h); s += GC_PAR_GIANT_CHUNK) {
      ParTableRange r;
      r.h = h;
      r.start = s;
      r.end = (s + GC_PAR_GIANT_CHUNK < sizearray(h)) ? (s + GC_PAR_GIANT_CHUNK) : sizearray(h);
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
      /* its bits, which the sweep leaves, mostly stand from the last mark */
      if ((gc_atomic_load_byte(&h->marked) & (KEYWEAK | VALUEWEAK)) != rec.bits) {
        gc_atomic_fetch_and_byte(&h->marked, cast(lu_byte, ~(KEYWEAK | VALUEWEAK)));
        gc_atomic_fetch_or_byte(&h->marked, rec.bits);
      }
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
    if (sizearray(h) > 0) {
      TObject *o = h->array;
      TObject *end = o + sizearray(h);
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
  if (!weakvalue && sizearray(h) > 0) {
    TObject *o = h->array;
    TObject *end = o + sizearray(h);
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

/* ask for what traversing `o' will read */
static inline void par_prefetch_parts (const GCObject *o) {
  switch (o->gch.tt) {
    case LUA_TTABLE: {
      const Table *h = &o->h;
      OSC_PREFETCH(arrayhead(h));
      if (h->lsizenode > 0) {
        OSC_PREFETCH(h->node);
        OSC_PREFETCH(cast(const char *, cast(const void *, h->node)) + 64);
      }
      break;
    }
    case LUA_TFUNCTION: {
      const Closure *cl = &o->cl;
      if (!cl->c.isC) {
        for (int i = 0; i < cl->l.nupvalues; i++) OSC_PREFETCH(cl->l.upvals[i]);
      }
      break;
    }
    case LUA_TTHREAD: {
      OSC_PREFETCH(o->th.base_ci);
      OSC_PREFETCH(o->th.stack);
      break;
    }
    default: break;
  }
}

static void par_traverse (ParWorkerState *w, GCObject *o) {
  switch (o->gch.tt) {
    case LUA_TTABLE: {
      Table *h = gcotoh(o);
      int nsize = (h->lsizenode > 0) ? sizenode(h) : 0;
      if (sizearray(h) + nsize >= GC_PAR_GIANT_THRESHOLD) {
        int wk = 0, wv = 0;
        par_traversetable_header(w, h, &wk, &wv);
        push_giant_table_ranges(w->giant_overflow, h, wk, wv);
      }
      else {
        par_traversetable(w, h);
      }
      w->mf += sizeof(Table) + sizeof(TObject) * sizearray(h) +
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

static void par_drain_local (ParWorkerState *w) {
  size_t steps = 0;
  unsigned int none = 0;  /* turns since there was an object to take up */
  while (steps < GC_PAR_LOCAL_BUDGET) {
    GCObject *o = NULL;
    if (w->local.empty()) par_flush_claims(w);
    if (!w->local.empty()) {
      o = w->local.back();
      w->local.pop_back();
      par_prefetch_parts(o);
      none = 0;
    }
    else if (++none > GC_PAR_PARTS_AHEAD) return;  /* none waiting either */
    std::swap(o, w->parts[w->nparts++ % GC_PAR_PARTS_AHEAD]);
    if (o != NULL) {
      par_traverse(w, o);
      steps++;
    }
  }
  /* the rest is for whoever is free */
  par_flush_claims(w);
  w->overflow.insert(w->overflow.end(), w->local.begin(), w->local.end());
  w->local.clear();
  for (GCObject *&o : w->parts) {
    if (o != NULL) w->overflow.push_back(o);
    o = NULL;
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
      par_drain_local(w);
    }
    for (;;) {
      size_t start = gc_atomic_fetch_add_size(&ctx->next_idx, GC_PAR_CHUNK_SIZE);
      size_t end, i;
      if (start >= total_objs) break;
      end = start + GC_PAR_CHUNK_SIZE;
      if (end > total_objs) end = total_objs;
      for (i = start; i < end; i++) {
        OSC_PREFETCH(frontier[i]);
        w->local.push_back(frontier[i]);
      }
      par_drain_local(w);
    }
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
  while (!st->tmark.empty()) {
    GCObject *o = st->tmark.back();
    st->tmark.pop_back();
    if (o->gch.tt == LUA_TTABLE) {
      Table *h = gcotoh(o);
      int nsize = (h->lsizenode > 0) ? sizenode(h) : 0;
      if (sizearray(h) + nsize >= GC_PAR_GIANT_THRESHOLD) {
        int weakkey = 0;
        int weakvalue = 0;
        Table *mt = h->metatable;
        if (!ismarked(valtogco(mt))) {
          setbit(mt->marked, 0);
          st->tmark.push_back(valtogco(mt));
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
            h->marked &= ~(KEYWEAK | VALUEWEAK);
            h->marked |= cast(lu_byte, (weakkey << KEYWEAKBIT) |
                                       (weakvalue << VALUEWEAKBIT));
            weaklist(st, weakkey, weakvalue).push_back(h);
          }
        }
        total_mf += sizeof(Table) + sizeof(TObject) * sizearray(h) +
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
      st->tmark.push_back(frontier[i]);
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

  /* Serial post-barrier merge: list the weak tables (without a look at them:
     there are thousands, and no cache holds them), run deferred
     checkstacksizes, and finish any tiny frontier/giant tail serially. */
  for (int i = 0; i < nw; i++) {
    total_mf += workers[i].mf;
    for (size_t j = 0; j < workers[i].weak.size(); j++) {
      lu_byte bits = workers[i].weak[j].bits;
      weaklist(st, (bits & KEYWEAK) != 0, (bits & VALUEWEAK) != 0)
          .push_back(workers[i].weak[j].h);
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
      st->tmark.push_back(frontier[i]);
    }
    frontier.clear();
  }
  if (!st->tmark.empty()) {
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
  return !iscollectable(o) || ismarked(rawgcvalue(o));
}


/*
** clear collected keys from weaktables
*/
static void cleartablekeys (GCState *st, const std::vector<Table *> &l) {
  for (Table *h : l) {
    int i = sizenode(h);
    lua_assert(h->marked & KEYWEAK);
    while (i--) {
      Node *n = gnode(h, i);
      if (!valismarked(st, gkey(n)))  /* key was collected? */
        removekey(n);  /* remove entry from table */
    }
  }
}


/*
** clear collected values from weaktables
*/
static void cleartablevalues (GCState *st, const std::vector<Table *> &l) {
  for (Table *h : l) {
    int i = sizearray(h);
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


static void sweeplist (lua_State *L, GCObject **p, int limit) {
  GCObject *curr;
  while ((curr = *p) != NULL) {
    if ((curr->gch.marked & ~(KEYWEAK | VALUEWEAK)) > limit) {
      unmark(curr);
      p = &curr->gch.next;
    }
    else {
      *p = curr->gch.next;
      freeobj(L, curr);
    }
  }
}


/* make a chain of `rootgc'; this may move `chains'. (No memory for it:
   `rootgc' just grows on, for this may be the middle of a sweep, which can't
   be left.) */
static int newchain (global_State *g) {
  if (g->nchains == g->sizechains) {
    int size = g->sizechains ? g->sizechains * 2 : 64;
    void *chains = realloc(g->chains, cast(size_t, size) * sizeof(GCChain));
    if (chains == NULL) return 0;
    g->chains = cast(GCChain *, chains);
    g->sizechains = size;
  }
  g->chains[g->nchains].head = g->rootgc;
  g->chains[g->nchains].n = g->nnewgc;
  g->nchains++;
  g->rootgc = NULL;
  g->nnewgc = 0;
  return 1;
}


/* put `o' with the collectable objects, its mark as it is */
void luaC_relink (lua_State *L, GCObject *o) {
  global_State *g = G(L);
  o->gch.next = g->rootgc;
  g->rootgc = o;
  g->nrootgc++;
  if (++g->nnewgc >= GCCHAIN) newchain(g);
}


/*
** OpenSupCom: the sweep of the chains. Nearly every object it steps to has to
** come from memory, so it walks SWEEPLANES chains side by side, and asks for
** the next object of each before it goes round the others.
*/
#define SWEEPLANES	16
/* what freeing an object costs, against stepping over a live one: a slice
   is a budget of work, not of objects, since the newest objects -- the first
   swept -- are mostly garbage, and freeing is most of a sweep's time */
#define SWEEPFREECOST	4
#define SWEEPFREESAHEAD	8u  /* and for what freeing one touches, so many before */

static inline void prefetch_free (const GCObject *o) {
  if (o->gch.tt == LUA_TTABLE) {
    const Table *h = &o->h;
    if (h->lsizenode > 0) OSC_PREFETCH(h->node);
    if (hasarray(h)) OSC_PREFETCH(arrayhead(h));
  }
}

static void begin_sweep (global_State *g) {
  lua_assert(g->rootgc == NULL);  /* luaC_collectgarbage chained it */
  std::reverse(g->chains, g->chains + g->nchains);  /* the newest are mostly garbage */
  g->sweepgc_active = 1;
  g->sweepnext = g->sweepkept = 0;
  g->sweepend = g->nchains;
  g->sweeptail = NULL;
}

/* sweep the next chains; the work it was: an object walked past is 1 */
static int sweepchains (lua_State *L) {
  global_State *g = G(L);
  /* (freeing a thread may link its upvalues, and so move `chains') */
  GCObject *head[SWEEPLANES];
  GCObject **at[SWEEPLANES];  /* the link to a lane's next object */
  int alive[SWEEPLANES];
  int lane[SWEEPLANES];  /* those that have not ended */
  GCObject *dead[SWEEPFREESAHEAD] = {};
  unsigned int ndead = 0;
  int nlanes = 0;
  int walked = 0;
  int i;
  for (; nlanes < SWEEPLANES && g->sweepnext < g->sweepend; nlanes++) {
    const GCChain *c = &g->chains[g->sweepnext++];
    OSC_PREFETCH(c->head);
    head[nlanes] = c->head;
    at[nlanes] = &head[nlanes];
    alive[nlanes] = 0;
    lane[nlanes] = nlanes;
    walked += c->n;
  }
  for (int left = nlanes; left > 0;) {
    for (int k = 0; k < left;) {
      GCObject *curr = *at[lane[k]];
      if (curr == NULL) {
        lane[k] = lane[--left];
        continue;
      }
      GCObject *next = curr->gch.next;
      OSC_PREFETCH(next);
      if ((curr->gch.marked & ~(KEYWEAK | VALUEWEAK)) > 0) {
        unmark(curr);
        at[lane[k]] = &curr->gch.next;
        alive[lane[k]]++;
      }
      else {
        *at[lane[k]] = next;
        prefetch_free(curr);
        std::swap(curr, dead[ndead++ % SWEEPFREESAHEAD]);
        if (curr != NULL) freeobj(L, curr);
      }
      k++;
    }
  }
  for (GCObject *o : dead)
    if (o != NULL) freeobj(L, o);
  for (i = 0; i < nlanes; i++) {
    if (alive[i] == 0) continue;
    if (g->sweepkept > 0 && g->chains[g->sweepkept - 1].n + alive[i] <= GCCHAIN) {
      *g->sweeptail = head[i];
      g->chains[g->sweepkept - 1].n += alive[i];
    }
    else {
      g->chains[g->sweepkept].head = head[i];
      g->chains[g->sweepkept].n = alive[i];
      g->sweepkept++;
    }
    g->sweeptail = at[i];
  }
  g->nrootgc -= ndead;
  g->sweep_obj_remaining -= cast(size_t, walked);
  if (g->sweepnext >= g->sweepend) {
    std::copy(g->chains + g->sweepend, g->chains + g->nchains, g->chains + g->sweepkept);
    g->nchains -= g->sweepend - g->sweepkept;
    g->sweepgc_active = 0;
    g->sweep_obj_remaining = 0;
  }
  return walked + cast(int, ndead) * SWEEPFREECOST;
}


static void sweepstrings (lua_State *L, int all) {
  global_State *g = G(L);
  lu_byte deadwhite = otherwhite(g);
  int i;
  for (i=0; i<g->strt.size; i++) {  /* for each list */
    GCObject **p = &g->strt.hash[i];
    GCObject *curr;
    if (i + SWEEPLANES < g->strt.size) OSC_PREFETCH(g->strt.hash[i + SWEEPLANES]);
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
  for (int i = 0; i < g->nchains; i++) {
    GCObject *head = g->chains[i].head;  /* (`chains' may move, as in sweepchains) */
    sweeplist(L, &head, all);
    g->chains[i].head = head;
  }
  if (all) {  /* lua_close: the frozen tables go too */
    /* (a thread's upvalues may have been linked as it went) */
    sweeplist(L, &g->rootgc, all);
    free(g->chains);
    g->chains = NULL;
    g->nchains = g->sizechains = 0;
    sweeplist(L, &g->frozengc, all);
    luaM_freearray(L, g->frozenroots, g->sizefrozenroots, Table *);
    g->frozenroots = NULL;
    g->nfrozenroots = g->sizefrozenroots = 0;
    g->outlets = NULL;
    for (int i = 0; i < g->nleftparts; i++)
      luaM_free(L, g->leftparts[i].block, g->leftparts[i].bytes);
    luaM_freearray(L, g->leftparts, g->sizeleftparts, LeftPart);
    g->leftparts = NULL;
    g->nleftparts = g->sizeleftparts = 0;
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
  if (g->outlets != NULL) markvalue(st, g->outlets);
  for (i = 0; i < g->nfrozenroots; i++) {
    if (g->outlets != NULL && i == g->nscannedroots) i = g->nlistedroots;
    if (i == g->nfrozenroots) break;
    st->tmark.push_back(valtogco(g->frozenroots[i]));
  }
}


struct ParWeakClearCtx {
  const std::vector<Table *> *tables = NULL;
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
  return !iscollectable(o) || ismarked(rawgcvalue(o));
}

/* drop what one weak table holds that the mark did not reach: by its keys, or
   by its values */
static void par_clear_weak_table (const ParWeakClearCtx *ctx, Table *h) {
  int i;
  int nsize = (h->lsizenode > 0) ? sizenode(h) : 0;
  if (!ctx->clear_keys) {
    for (i = 0; i < sizearray(h); i++) {
      TObject *o = &h->array[i];
      if (!par_valismarked(ctx->curwhite, ctx->strkeep, o))
        setnilvalue(o);
    }
  }
  for (i = 0; i < nsize; i++) {
    Node *n = gnode(h, i);
    if (!par_valismarked(ctx->curwhite, ctx->strkeep,
                         ctx->clear_keys ? gkey(n) : gval(n)))
      removekey(n);
  }
}

static void par_clear_weak_task (void *ctx_ptr, size_t lo, size_t hi) {
  ParWeakClearCtx *ctx = cast(ParWeakClearCtx *, ctx_ptr);
  const std::vector<Table *> &tables = *ctx->tables;
  for (size_t i = lo; i < hi; i++) {
    /* the tables to come, then their slots */
    if (i + 8u < hi) OSC_PREFETCH(tables[i + 8u]);
    if (i + 4u < hi) {
      const Table *next = tables[i + 4u];
      OSC_PREFETCH(arrayhead(next));
      if (next->lsizenode > 0) OSC_PREFETCH(next->node);
    }
    par_clear_weak_table(ctx, tables[i]);
  }
}

static void run_parallel_weak_clear (GCState *st,
                                     const std::vector<Table *> &tables,
                                     int clear_keys) {
  global_State *g = st->g;
  ParWeakClearCtx ctx;
  if (tables.empty()) return;
#ifndef NDEBUG
  {
    std::vector<const Table *> uniq(tables.begin(), tables.end());
    std::sort(uniq.begin(), uniq.end());
    lua_assert(std::adjacent_find(uniq.begin(), uniq.end()) == uniq.end());
  }
#endif
  ctx.tables = &tables;
  ctx.curwhite = st->curwhite;
  ctx.strkeep = st->strkeep;
  ctx.clear_keys = clear_keys;
  if (g->parallel_for == NULL || g->parallel_workers <= 1)
    par_clear_weak_task(&ctx, 0u, tables.size());
  else  /* (one lot of tables runs here, without the pool) */
    g->parallel_for(g->parallel_ud, tables.size(), GC_PAR_WEAK_TABLES,
                    par_clear_weak_task, &ctx);
}

/* (Nothing may leave this halfway, with objects marked that the next
   collection would then take for traversed: no memory for its lists ends the
   program.) */
static size_t mark (lua_State *L) noexcept {
  size_t deadmem;
  GCState st;
  global_State *g = G(L);
  st.g = g;
  st.curwhite = g->currentwhite;
  st.strkeep = cast(lu_byte, STR_FIXED | st.curwhite);
  markroot(&st, L);
  propagatemarks_parallel(&st);  /* mark all reachable objects */
  if (g->parallel_for != NULL && g->parallel_workers > 1 &&
      (!st.wkv.empty() || !st.wv.empty() || !st.wk.empty())) {
    ParMarkScratch *scratch = get_par_scratch(g);
    std::vector<Table *> &values = scratch->par_wv_tables;
    std::vector<Table *> &keys = scratch->par_wk_tables;
    values.assign(st.wkv.begin(), st.wkv.end());
    values.insert(values.end(), st.wv.begin(), st.wv.end());
    keys.assign(st.wkv.begin(), st.wkv.end());
    keys.insert(keys.end(), st.wk.begin(), st.wk.end());
    st.wkv.clear();
    st.wv.clear();
    st.wk.clear();
    run_parallel_weak_clear(&st, scratch->par_wv_tables, 0);
    scratch->par_wv_tables.clear();
    deadmem = luaC_separateudata(L);  /* separate userdata to be preserved */
    marktmu(&st);  /* mark `preserved' userdata */
    deadmem += propagatemarks(&st);  /* remark, to propagate `preserveness' */
    run_parallel_weak_clear(&st, scratch->par_wk_tables, 1);
    scratch->par_wk_tables.clear();
    /* `propagatemarks' may resuscitate some weak tables; clear them too */
    cleartablekeys(&st, st.wk);
    cleartablevalues(&st, st.wv);
    cleartablekeys(&st, st.wkv);
    cleartablevalues(&st, st.wkv);
  }
  else {
    std::vector<Table *> wkv;
    cleartablevalues(&st, st.wkv);
    cleartablevalues(&st, st.wv);
    wkv.swap(st.wkv);  /* keys must be cleared after preserving udata */
    st.wv.clear();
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
** as Lua 5.0 does, and sweeps userdata at once too. Both the chains' objects
** and `strt' string buckets (via 2-white string marking + luaS_newlstr read
** barrier) are swept incrementally in `luaC_sweepstep', a slice at a time.
** What scripts observe -- weak entries cleared, finalizers run -- still
** happens in the collection.
*/

/* the beats a lazy sweep is shared out over: garbage waits in memory for it */
#define SWEEPBEATS	20

/* sweep `work' units of the sweep under way: 1 when none is */
int luaC_sweepstep (lua_State *L, int work) {
  global_State *g = G(L);
  GCObject *curr;
  if (!g->sweepstr_active && !g->sweepgc_active) return 1;

  /* A sweep is shared out evenly over the beats after the one that marked:
     that beat's tick is the longest already. (Twenty times `work' is the most
     one beat does.) */
  if (g->sweep_budget_ticks > SWEEPBEATS) {
    g->sweep_budget_ticks = SWEEPBEATS;
    return 0;
  }
  if (work > 0 && work < MAX_INT / 24 && g->sweep_budget_ticks > 0) {
    size_t str_left = g->sweepstr_active && g->sweepstrgc < g->strt.size
                          ? cast(size_t, g->strt.size - g->sweepstrgc)
                          : 0u;
    size_t est_work = g->sweep_obj_remaining * 2u + str_left * 2u;
    size_t share = est_work / cast(size_t, g->sweep_budget_ticks) + 64u;
    int max_slice = work * 20;
    work = (share > cast(size_t, max_slice)) ? max_slice : cast(int, share);
    if (g->sweep_budget_ticks > 1) g->sweep_budget_ticks--;
  }

  if (g->sweepstr_active) {
    lu_byte deadwhite = otherwhite(g);
    while (work > 0 && g->sweepstrgc < g->strt.size) {
      GCObject **p = &g->strt.hash[g->sweepstrgc++];
      if (g->sweepstrgc + SWEEPLANES < g->strt.size)
        OSC_PREFETCH(g->strt.hash[g->sweepstrgc + SWEEPLANES]);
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

  while (g->sweepgc_active) {
    if (work <= 0) return 0;
    work -= sweepchains(L);
  }
  g->sweep_budget_ticks = 0;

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


/* whether metatable `mt' makes its tables weak, or may yet, unseen; if not,
   a script's write to it will tell (luaC_frozenwrite) */
static int mayweaken (lua_State *L, Table *mt) {
  if (mt == hvalue(defaultmeta(L))) return 0;
  if (!isfrozen(mt) || (mt->extra_flags & TABLE_WRITTEN)) return 1;
  if (fasttm(L, mt, TM_MODE) != NULL) return 1;
  mt->extra_flags |= TABLE_ROOTS_META;
  return 0;
}


/*
** OpenSupCom: the frozen roots are a game's classes, thousands of tables of
** hundreds of methods, each copied to every class below its own: 20 MB to
** read for some thousand closures. A frozen table stays as it is till
** something writes to it (luaC_frozenwrite), so what the roots hold that is
** not frozen is found once, and the mark starts from a list of that. The few
** that scripts do write to are traversed every time, as before; when another
** joins them the list is made anew, once a collection finds no more of them.
*/
static void note_outlets (lua_State *L) {
  global_State *g = G(L);
  std::unordered_set<uint64_t> seen;
  std::vector<TObject> found;
  const auto note = [&](const TObject *o) {
    if (!iscollectable(o)) return;
    if (ttisstring(o) ? (tsvalue(o)->tsv.marked & STR_FIXED) != 0 : isfrozen(&rawgcvalue(o)->gch)) return;
    if (seen.insert(o->u).second) found.push_back(*o);
  };
  if (g->outlets_stale) {
    g->outlets_stale = 0;
    g->outlets = NULL;
    return;
  }
  if (g->outlets != NULL || g->nfrozenroots == 0) return;
  g->nscannedroots = 0;
  for (int k = 0; k < g->nfrozenroots; k++) {
    Table *t = g->frozenroots[k];
    if ((t->extra_flags & TABLE_WRITTEN) || mayweaken(L, t->metatable)) {
      std::swap(g->frozenroots[k], g->frozenroots[g->nscannedroots]);
      g->nscannedroots++;
      continue;
    }
    for (int i = 0; i < sizearray(t); i++) note(&t->array[i]);
    if (t->lsizenode == 0) continue;
    for (int i = 0; i < sizenode(t); i++) {
      const Node *n = gnode(t, i);
      if (ttisnil(gval(n))) continue;
      note(gkey(n));
      note(gval(n));
    }
  }
  Table *list = luaH_new(L, cast(int, found.size()), 0);
  std::copy(found.begin(), found.end(), list->array);
  g->outlets = list;
  g->nlistedroots = g->nfrozenroots;
}


void luaC_collectgarbage (lua_State *L) {
  global_State *g = G(L);
  size_t deadmem;
  /* Bump before mark/sweep so external Table* and VM index caches never see ABA reuse. */
  g->gc_epoch++;
  g->index_cache_epoch++;
  luaC_endsweep(L);  /* the last collection's sweep ends before this one */
  note_outlets(L);
  /* what is new goes on a chain before anything is marked: without the memory
     for that there is no collection, this time */
  if (g->rootgc != NULL && !newchain(g)) return;
  g->currentwhite = otherwhite(g);  /* flip string white before marking */
  deadmem = mark(L);
  sweeplist(L, &g->rootudata, 0);
  if (g->lazysweep) {
    g->sweepstrgc = 0;
    g->sweepstr_active = 1;
    g->sweepdead = deadmem;
    g->sweep_obj_remaining = g->nrootgc;
    begin_sweep(g);
    g->sweep_budget_ticks = SWEEPBEATS + 1;  /* none in the next beat */
    g->GCthreshold = MAX_LUMEM;  /* no collection until this sweep ends */
  }
  else {
    sweepstrings(L, 0);
    g->sweep_obj_remaining = g->nrootgc;
    begin_sweep(g);
    while (g->sweepgc_active) sweepchains(L);
    checkSizes(L, deadmem);
  }
  luaC_callGCTM(L);
}


/*
** OpenSupCom (M224g): lua_freeze. Static data -- the blueprints, immutable
** Protos, and 0-upvalue C closures -- is most of the live heap, and a Lua 5.0
** collection marks and sweeps all of it every time. Freezing takes it out of
** both: a frozen object is fixed (its mark bit is `on' for good, so the mark
** passes it by and weak tables keep it) and moves off the chains to `frozengc',
** which only lua_close sweeps. Its strings are fixed too. Only plain tables
** (no metatable), immutable Protos, and 0-upvalue C closures freeze; a frozen
** table holding anything else -- an LClosure, a CClosure with upvalues, a
** userdata, a table that can't freeze -- is a frozen root, which the mark
** still traverses, so what it holds lives. The write barrier (luaH_set,
** luaH_setnum, lua_setmetatable) makes a frozen table written to a root too.
*/

/* a script writes to frozen table `t' */
void luaC_frozenwrite (lua_State *L, Table *t) {
  const int listed = testbit(t->marked, FROZENROOTBIT);
  global_State *g = G(L);
  if (t->extra_flags & TABLE_SHARED) luaH_unshare(L, t);
  if ((listed || (t->extra_flags & TABLE_ROOTS_META)) && !(t->extra_flags & TABLE_WRITTEN))
    g->outlets_stale = 1;
  t->extra_flags |= TABLE_WRITTEN;
  if (listed) g->frozen_write_epoch++;
  else {
    const int stale = g->outlets_stale;
    luaC_frozenroot(L, t);
    g->outlets_stale = stale;  /* (it held nothing of the list's) */
  }
}


/* frozen table `t' holds something that is not */
void luaC_frozenroot (lua_State *L, Table *t) {
  global_State *g = G(L);
  g->frozen_write_epoch++;
  g->outlets_stale = 1;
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


/* the frozen objects of a list go to `frozengc'; so many they were */
static int move_frozen (global_State *g, GCObject **p) {
  int moved = 0;
  GCObject *curr;
  while ((curr = *p) != NULL) {
    if (testbit(curr->gch.marked, FROZENBIT)) {
      *p = curr->gch.next;
      curr->gch.next = g->frozengc;
      g->frozengc = curr;
      moved++;
    }
    else p = &curr->gch.next;
  }
  g->nrootgc -= cast(size_t, moved);
  return moved;
}

/* (no sweep is under way) */
void luaC_movefrozen (lua_State *L) {
  global_State *g = G(L);
  g->nnewgc -= move_frozen(g, &g->rootgc);
  for (int i = 0; i < g->nchains; i++)
    g->chains[i].n -= move_frozen(g, &g->chains[i].head);
}


void luaC_freezeclosure (lua_State *L, Closure *cl) {
  luaC_endsweep(L);
  if (cl->c.isC) {
    if (cl->c.nupvalues == 0 && !isfrozen(&cl->c)) {
      cl->c.marked |= cast(lu_byte, (1<<FROZENBIT) | (1<<4));
      luaC_movefrozen(L);
    }
  }
  else {
    freeze_proto(L, cl->l.p);
    luaC_movefrozen(L);
  }
}


static void freeze_cclosures_in_table (Table *t) {
  int i;
  for (i = 0; i < sizearray(t); i++) {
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
  const auto freeze_protos = [L](GCObject *o) {
    for (; o != NULL; o = o->gch.next) {
      if (o->gch.tt == LUA_TPROTO) freeze_proto(L, gcotop(o));
    }
  };
  luaC_endsweep(L);  /* none is garbage found and not yet freed */
  freeze_protos(g->rootgc);
  for (int i = 0; i < g->nchains; i++) freeze_protos(g->chains[i].head);
  if (ttistable(gt(L))) {
    Table *globals = hvalue(gt(L));
    const TObject *moho;
    freeze_cclosures_in_table(globals);
    moho = luaH_getstr(globals, luaS_newliteral(L, "moho"));
    if (ttistable(moho)) {
      luaC_freeze_static_tree(L, hvalue(moho));
    }
  }
  luaC_movefrozen(L);
}


void luaC_freeze (lua_State *L, Table *root) {
  global_State *g = G(L);
  Table **stack = NULL;
  int n = 0, size = 0;
  if (isfrozen(root) || !freezable(L, root)) return;
  luaC_endsweep(L);  /* none is garbage found and not yet freed */
  root->marked |= cast(lu_byte, (1<<FROZENBIT) | (1<<4));
  luaM_growvector(L, stack, n, size, Table *, MAX_INT, "freeze");
  stack[n++] = root;
  while (n > 0) {
    Table *t = stack[--n];
    int holdsother = 0;
    int i = sizearray(t) + sizenode(t) * 2;
    while (i--) {
      const TObject *o;
      if (i < sizearray(t)) o = &t->array[i];
      else {
        Node *nd = gnode(t, (i - sizearray(t)) / 2);
        if (ttisnil(gval(nd))) continue;
        o = ((i - sizearray(t)) % 2) ? gkey(nd) : gval(nd);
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
    if (holdsother) luaC_frozenroot(L, t);
  }
  luaM_freearray(L, stack, size, Table *);
  luaC_movefrozen(L);
}


void luaC_freeze_static_tree (lua_State *L, Table *root) {
  global_State *g = G(L);
  Table **stack = NULL;
  int n = 0, size = 0;
  if (isfrozen(root) || !freezable_static(L, root)) return;
  luaC_endsweep(L);  /* none is garbage found and not yet freed */
  root->marked |= cast(lu_byte, (1u << FROZENBIT) | (1u << 4u));
  luaM_growvector(L, stack, n, size, Table *, MAX_INT, "freeze static");
  stack[n++] = root;
  while (n > 0) {
    Table *t = stack[--n];
    Table *mt = t->metatable;
    int holdsother = 0;
    int i = sizearray(t) + sizenode(t) * 2;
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
      if (i < sizearray(t)) o = &t->array[i];
      else {
        Node *nd = gnode(t, (i - sizearray(t)) / 2);
        if (ttisnil(gval(nd))) continue;
        o = ((i - sizearray(t)) % 2) ? gkey(nd) : gval(nd);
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
    if (holdsother) luaC_frozenroot(L, t);
  }
  luaM_freearray(L, stack, size, Table *);
  luaC_movefrozen(L);
}


void luaC_link (lua_State *L, GCObject *o, lu_byte tt) {
  o->gch.marked = 0;
  o->gch.tt = tt;
  luaC_relink(L, o);
}
