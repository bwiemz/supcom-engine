/*
** $Id: lgc.c,v 1.171b 2003/04/03 13:35:34 roberto Exp $
** Garbage Collector
** See Copyright Notice in lua.h
*/

#include <string.h>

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
#include <xmmintrin.h>
#define OSC_PREFETCH(p) _mm_prefetch(cast(const char *, (p)), _MM_HINT_T1)
#else
#define OSC_PREFETCH(p) ((void)0)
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


static lu_mem propagatemarks (GCState *st) {
  lu_mem mf = 0;
  while (st->tmark) {  /* traverse marked objects */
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
        mf += sizeof(Table) + sizeof(TObject) * h->sizearray +
                              sizeof(Node) * sizenode(h);
        break;
      }
      case LUA_TFUNCTION: {
        Closure *cl = gcotocl(o);
        GCObject *next = cl->c.gclist;
        st->tmark = next;
        if (next) OSC_PREFETCH(next);
        traverseclosure(st, cl);
        mf += (cl->c.isC) ? sizeCclosure(cl->c.nupvalues) :
                            sizeLclosure(cl->l.nupvalues);
        break;
      }
      case LUA_TTHREAD: {
        lua_State *th = gcototh(o);
        GCObject *next = th->gclist;
        st->tmark = next;
        if (next) OSC_PREFETCH(next);
        traversestack(st, th);
        mf += sizeof(lua_State) + sizeof(TObject) * th->stacksize +
                                  sizeof(CallInfo) * th->size_ci;
        break;
      }
      case LUA_TPROTO: {
        Proto *p = gcotop(o);
        GCObject *next = p->gclist;
        st->tmark = next;
        if (next) OSC_PREFETCH(next);
        traverseproto(st, p);
        /* do not need 'mf' for this case (cannot happen inside a udata) */
        break;
      }
      default: lua_assert(0);
    }
  }
  return mf;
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
    case LUA_TUPVAL: luaM_freelem(L, gcotouv(o)); break;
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


static size_t mark (lua_State *L) {
  size_t deadmem;
  GCState st;
  GCObject *wkv;
  st.g = G(L);
  st.curwhite = st.g->currentwhite;
  st.strkeep = cast(lu_byte, STR_FIXED | st.curwhite);
  st.tmark = NULL;
  st.wkv = st.wk = st.wv = NULL;
  markroot(&st, L);
  propagatemarks(&st);  /* mark all reachable objects */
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
      if ((curr->gch.marked & ~(KEYWEAK | VALUEWEAK)) > 0) {  /* alive */
        unmark(curr);
        g->sweeppos = &curr->gch.next;
        work -= 1;
      }
      else {  /* garbage */
        *g->sweeppos = next;
        freeobj(L, curr);
        work -= SWEEPFREECOST;
      }
    }
    if (*g->sweeppos != NULL) return 0;
    /* ended: the survivors lead, the objects made meanwhile follow */
    *g->sweeppos = g->rootgc;
    g->rootgc = g->sweepgc;
    g->sweepgc = NULL;
    g->sweeppos = NULL;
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
  /* Bump before mark/sweep so external Table* caches never see ABA reuse. */
  g->gc_epoch++;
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
  if (testbit(t->marked, FROZENROOTBIT)) return;
  luaM_growvector(L, g->frozenroots, g->nfrozenroots, g->sizefrozenroots,
                  Table *, MAX_INT, "frozen roots");
  g->frozenroots[g->nfrozenroots++] = t;
  setbit(t->marked, FROZENROOTBIT);
}


static int freezable (lua_State *L, const Table *t) {
  return t->metatable == hvalue(defaultmeta(L));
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
      Table *mt = hvalue(moho);
      int i;
      freeze_cclosures_in_table(mt);
      for (i = 0; i < sizenode(mt); i++) {
        const TObject *v = gval(gnode(mt, i));
        if (ttistable(v)) freeze_cclosures_in_table(hvalue(v));
      }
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


void luaC_link (lua_State *L, GCObject *o, lu_byte tt) {
  o->gch.next = G(L)->rootgc;
  G(L)->rootgc = o;
  o->gch.marked = 0;
  o->gch.tt = tt;
}

