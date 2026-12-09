/*
** $Id: lstate.c,v 1.123 2003/04/03 13:35:34 roberto Exp $
** Global State
** See Copyright Notice in lua.h
*/


#include <stdlib.h>
#include <string.h>

#define lstate_c

#include "lua.h"

#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "lgc.h"
#include "llex.h"
#include "lmem.h"
#include "lstate.h"
#include "lstring.h"
#include "ltable.h"
#include "ltm.h"


/*
** macro to allow the inclusion of user information in Lua state
*/
#ifndef LUA_USERSTATE
#define EXTRASPACE	0
#else
union UEXTRASPACE {L_Umaxalign a; LUA_USERSTATE b;};
#define EXTRASPACE (sizeof(union UEXTRASPACE))
#endif



/*
** you can change this function through the official API:
** call `lua_setpanicf'
*/
static int default_panic (lua_State *L) {
  UNUSED(L);
  return 0;
}


static lua_State *mallocstate (lua_State *L) {
  if (L != NULL && G(L)->nthread_pool > 0) {
    global_State *g = G(L);
    lua_State *L1 = g->thread_pool[--g->nthread_pool];
    g->nblocks += sizeof(lua_State) + EXTRASPACE;
    return L1;
  }
  lu_byte *block = (lu_byte *)luaM_malloc(L, sizeof(lua_State) + EXTRASPACE);
  if (block == NULL) return NULL;
  else {
    block += EXTRASPACE;
    return cast(lua_State *, block);
  }
}


static void freestate (lua_State *L, lua_State *L1) {
  if (L != NULL && G(L)->nthread_pool < THREAD_POOL_MAX) {
    global_State *g = G(L);
    g->nblocks -= sizeof(lua_State) + EXTRASPACE;
    g->thread_pool[g->nthread_pool++] = L1;
    return;
  }
  luaM_free(L, cast(lu_byte *, L1) - EXTRASPACE,
               sizeof(lua_State) + EXTRASPACE);
}


static void stack_init (lua_State *L1, lua_State *L) {
  global_State *g = G(L);
  if (L != L1 && g->nstack_pool > 0) {
    L1->stack = g->stack_pool[--g->nstack_pool];
    g->nblocks += cast(lu_mem, BASIC_STACK_SIZE + EXTRA_STACK) * sizeof(TObject);
  }
  else {
    L1->stack = luaM_newvector(L, BASIC_STACK_SIZE + EXTRA_STACK, TObject);
  }
  L1->stacksize = BASIC_STACK_SIZE + EXTRA_STACK;
  L1->top = L1->stack;
  L1->stack_last = L1->stack+(L1->stacksize - EXTRA_STACK)-1;
  if (L != L1 && g->nci_pool > 0) {
    L1->base_ci = g->ci_pool[--g->nci_pool];
    g->nblocks += cast(lu_mem, BASIC_CI_SIZE) * sizeof(CallInfo);
  }
  else {
    L1->base_ci = luaM_newvector(L, BASIC_CI_SIZE, CallInfo);
  }
  L1->ci = L1->base_ci;
  L1->ci->state = CI_C;  /*  not a Lua function */
  setnilvalue(L1->top++);  /* `function' entry for this `ci' */
  L1->base = L1->ci->base = L1->top;
  L1->ci->top = L1->top + LUA_MINSTACK;
  L1->size_ci = BASIC_CI_SIZE;
  L1->end_ci = L1->base_ci + L1->size_ci;
}


static void freestack (lua_State *L, lua_State *L1) {
  global_State *g = G(L);
  if (L != L1 && L1->size_ci == BASIC_CI_SIZE && g->nci_pool < THREAD_POOL_MAX) {
    g->nblocks -= cast(lu_mem, BASIC_CI_SIZE) * sizeof(CallInfo);
    g->ci_pool[g->nci_pool++] = L1->base_ci;
  }
  else {
    luaM_freearray(L, L1->base_ci, L1->size_ci, CallInfo);
  }
  if (L != L1 && L1->stacksize == BASIC_STACK_SIZE + EXTRA_STACK &&
      g->nstack_pool < THREAD_POOL_MAX) {
    g->nblocks -= cast(lu_mem, BASIC_STACK_SIZE + EXTRA_STACK) * sizeof(TObject);
    g->stack_pool[g->nstack_pool++] = L1->stack;
  }
  else {
    luaM_freearray(L, L1->stack, L1->stacksize, TObject);
  }
}

static void drain_intrusive_pool (void **head, int *count, size_t elem_size) {
  void *p = *head;
  while (p != NULL) {
    void *next = *cast(void **, p);
    luaM_realloc(NULL, p, elem_size, 0);
    p = next;
  }
  *head = NULL;
  *count = 0;
}

static void drain_thread_pools (global_State *g) {
  int i;
  for (i = 0; i < g->nthread_pool; i++) {
    luaM_realloc(NULL, cast(lu_byte *, g->thread_pool[i]) - EXTRASPACE,
                 sizeof(lua_State) + EXTRASPACE, 0);
  }
  g->nthread_pool = 0;
  for (i = 0; i < g->nstack_pool; i++) {
    luaM_realloc(NULL, g->stack_pool[i],
                 cast(lu_mem, BASIC_STACK_SIZE + EXTRA_STACK) * sizeof(TObject), 0);
  }
  g->nstack_pool = 0;
  for (i = 0; i < g->nci_pool; i++) {
    luaM_realloc(NULL, g->ci_pool[i],
                 cast(lu_mem, BASIC_CI_SIZE) * sizeof(CallInfo), 0);
  }
  g->nci_pool = 0;
  drain_intrusive_pool(&g->table_pool, &g->ntable_pool, sizeof(Table));
  drain_intrusive_pool(&g->node2_pool, &g->nnode2_pool, 2 * sizeof(Node));
  drain_intrusive_pool(&g->node4_pool, &g->nnode4_pool, 4 * sizeof(Node));
  drain_intrusive_pool(&g->vec3_pool, &g->nvec3_pool, 3 * sizeof(TObject));
  drain_intrusive_pool(&g->lclosure0_pool, &g->nlclosure0_pool, sizeLclosure(0));
  drain_intrusive_pool(&g->lclosure1_pool, &g->nlclosure1_pool, sizeLclosure(1));
  drain_intrusive_pool(&g->upval_pool, &g->nupval_pool, sizeof(UpVal));
  if (g->index_cache != NULL) {
    free(g->index_cache);
    g->index_cache = NULL;
  }
  luaC_freeparscratch(g);
}


/*
** open parts that may cause memory-allocation errors
*/
static void f_luaopen (lua_State *L, void *ud) {
  /* create a new global state */
  global_State *g = luaM_new(NULL, global_State);
  UNUSED(ud);
  if (g == NULL) luaD_throw(L, LUA_ERRMEM);
  L->l_G = g;
  g->mainthread = L;
  g->GCthreshold = 0;  /* mark it as unfinished state */
  g->strt.size = 0;
  g->strt.nuse = 0;
  g->strt.hash = NULL;
  setnilvalue(defaultmeta(L));
  setnilvalue(registry(L));
  luaZ_initbuffer(L, &g->buff);
  g->panic = default_panic;
  g->rootgc = NULL;
  g->rootudata = NULL;
  g->tmudata = NULL;
  g->sweepgc = NULL;
  g->sweeppos = NULL;
  g->sweepdead = 0;
  g->lazysweep = 0;
  g->currentwhite = STR_WHITE0;
  g->sweepstr_active = 0;
  g->sweepstrgc = 0;
  g->nrootgc = 0;
  g->sweep_obj_remaining = 0;
  g->sweep_budget_ticks = 0;
  g->manualgc = 0;
  g->frozengc = NULL;
  g->frozenroots = NULL;
  g->nfrozenroots = 0;
  g->sizefrozenroots = 0;
  g->parallel_for = NULL;
  g->parallel_ud = NULL;
  g->parallel_workers = 0;
  g->gc_par_scratch = NULL;
  memset(g->mt, 0, sizeof(g->mt));  /* LuaPlus: init per-type metatables */
  g->hostdata = NULL;
  memset(g->hostkey, 0, sizeof(g->hostkey));
  memset(g->cobj_key, 0, sizeof(g->cobj_key));
  g->meta_key = NULL;
  g->n_key = NULL;
  g->next_key = NULL;
  memset(g->type_names, 0, sizeof(g->type_names));
  g->next_fn = NULL;
  g->vector_mt = NULL;
  g->category_mt = NULL;
  g->gc_epoch = 0;
  g->category_write_epoch = 0;
  g->frozen_write_epoch = 0;
  g->index_cache_epoch = 1;
  g->index_cache = NULL;
  g->single_sim_gen = 0;
  g->nthread_pool = 0;
  g->nstack_pool = 0;
  g->nci_pool = 0;
  g->table_pool = NULL;
  g->ntable_pool = 0;
  g->node2_pool = NULL;
  g->nnode2_pool = 0;
  g->node4_pool = NULL;
  g->nnode4_pool = 0;
  g->vec3_pool = NULL;
  g->nvec3_pool = 0;
  g->lclosure0_pool = NULL;
  g->nlclosure0_pool = 0;
  g->lclosure1_pool = NULL;
  g->nlclosure1_pool = 0;
  g->upval_pool = NULL;
  g->nupval_pool = 0;
  setnilvalue(gkey(g->dummynode));
  setnilvalue(gval(g->dummynode));
  g->dummynode->next = NULL;
  g->nblocks = sizeof(lua_State) + sizeof(global_State);
  stack_init(L, L);  /* init stack */
  /* create default meta table with a dummy table, and then close the loop */
  defaultmeta(L)->tt = LUA_TTABLE;
  defaultmeta(L)->value.gc = NULL;  /* OpenSupCom: read by luaH_new below */
  sethvalue(defaultmeta(L), luaH_new(L, 0, 0));
  hvalue(defaultmeta(L))->metatable = hvalue(defaultmeta(L));
  sethvalue(gt(L), luaH_new(L, 0, 4));  /* table of globals */
  sethvalue(registry(L), luaH_new(L, 4, 4));  /* registry */
  luaS_resize(L, MINSTRTABSIZE);  /* initial size of string table */
  luaT_init(L);
  luaX_init(L);
  luaS_fix(luaS_newliteral(L, MEMERRMSG));
  g->GCthreshold = 4*G(L)->nblocks;
}


static void preinit_state (lua_State *L) {
  L->stack = NULL;
  L->stacksize = 0;
  L->errorJmp = NULL;
  L->hook = NULL;
  L->hookmask = L->hookinit = 0;
  L->basehookcount = 0;
  L->allowhook = 1;
  resethookcount(L);
  L->openupval = NULL;
  L->size_ci = 0;
  L->nCcalls = 0;
  L->base_ci = L->ci = NULL;
  L->errfunc = 0;
  setnilvalue(gt(L));
}


static void close_state (lua_State *L) {
  luaF_close(L, L->stack);  /* close all upvalues for this thread */
  if (G(L)) {  /* close global state */
    luaC_sweep(L, 1);  /* collect all elements */
    lua_assert(G(L)->rootgc == NULL);
    lua_assert(G(L)->rootudata == NULL);
    luaS_freeall(L);
    luaZ_freebuffer(L, &G(L)->buff);
  }
  freestack(L, L);
  if (G(L)) {
    drain_thread_pools(G(L));
    lua_assert(G(L)->nblocks == sizeof(lua_State) + sizeof(global_State));
    luaM_freelem(NULL, G(L));
  }
  freestate(NULL, L);
}


lua_State *luaE_newthread (lua_State *L) {
  lua_State *L1 = mallocstate(L);
  luaC_link(L, valtogco(L1), LUA_TTHREAD);
  preinit_state(L1);
  L1->l_G = L->l_G;
  stack_init(L1, L);  /* init stack */
  setobj2n(gt(L1), gt(L));  /* share table of globals */
  return L1;
}


void luaE_freethread (lua_State *L, lua_State *L1) {
  luaF_close(L1, L1->stack);  /* close all upvalues for this thread */
  lua_assert(L1->openupval == NULL);
  freestack(L, L1);
  freestate(L, L1);
}


LUA_API lua_State *lua_open (void) {
  lua_State *L = mallocstate(NULL);
  if (L) {  /* allocation OK? */
    L->tt = LUA_TTHREAD;
    L->marked = 0;
    L->next = L->gclist = NULL;
    preinit_state(L);
    L->l_G = NULL;
    if (luaD_rawrunprotected(L, f_luaopen, NULL) != 0) {
      /* memory allocation error: free partial state */
      close_state(L);
      L = NULL;
    }
  }
  lua_userstateopen(L);
  return L;
}


static void callallgcTM (lua_State *L, void *ud) {
  UNUSED(ud);
  luaC_callGCTM(L);  /* call GC metamethods for all udata */
}


LUA_API void lua_close (lua_State *L) {
  lua_lock(L);
  L = G(L)->mainthread;  /* only the main thread can be closed */
  luaF_close(L, L->stack);  /* close all upvalues for this thread */
  luaC_separateudata(L);  /* separate udata that have GC metamethods */
  L->errfunc = 0;  /* no error function during GC metamethods */
  do {  /* repeat until no more errors */
    L->ci = L->base_ci;
    L->base = L->top = L->ci->base;
    L->nCcalls = 0;
  } while (luaD_rawrunprotected(L, callallgcTM, NULL) != 0);
  lua_assert(G(L)->tmudata == NULL);
  close_state(L);
}

