/*
** $Id: lstate.h,v 1.109 2003/02/27 11:52:30 roberto Exp $
** Global State
** See Copyright Notice in lua.h
*/

#ifndef lstate_h
#define lstate_h

#include "lua.h"

#include "lhost.h"
#include "lobject.h"
#include "ltm.h"
#include "lzio.h"


/*
** macros for thread synchronization inside Lua core machine:
** all accesses to the global state and to global objects are synchronized.
** Because threads can read the stack of other threads
** (when running garbage collection),
** a thread must also synchronize any write-access to its own stack.
** Unsynchronized accesses are allowed only when reading its own stack,
** or when reading immutable fields from global objects
** (such as string values and udata values). 
*/
/* OpenSupCom (OE-134): the engine may install a check that a state is
** used only from the thread that owns it now (the sim's own thread runs the
** sim's state while the main thread draws). Compiled out in Release unless
** OSC_LUA_THREAD_CHECK is defined so lua_lock(L) carries zero overhead. */
#ifdef OSC_LUA_THREAD_CHECK
extern void (*osc_lua_lock_check)(lua_State *L);
#ifndef lua_lock
#define lua_lock(L)	(osc_lua_lock_check ? osc_lua_lock_check(L) : (void) 0)
#endif
#else
#ifndef lua_lock
#define lua_lock(L)	((void) 0)
#endif
#endif

#ifndef lua_unlock
#define lua_unlock(L)	((void) 0)
#endif


#ifndef lua_userstateopen
#define lua_userstateopen(l)
#endif



struct lua_longjmp;  /* defined in ldo.c */


/* default meta table (both for tables and udata) */
#define defaultmeta(L)	(&G(L)->_defaultmeta)

/* table of globals */
#define gt(L)	(&L->_gt)

/* registry */
#define registry(L)	(&G(L)->_registry)


/* extra stack space to handle TM calls and some other extras */
#define EXTRA_STACK   5


#define BASIC_CI_SIZE           8

#define BASIC_STACK_SIZE        (2*LUA_MINSTACK)



typedef struct stringtable {
  GCObject **hash;
  ls_nstr nuse;  /* number of elements */
  int size;
} stringtable;


/*
** informations about a call
*/
typedef struct CallInfo {
  StkId base;  /* base for called function */
  StkId	top;  /* top for this function */
  int state;  /* bit fields; see below */
  union {
    struct {  /* for Lua functions */
      const Instruction *savedpc;
      const Instruction **pc;  /* points to `pc' variable in `luaV_execute' */
      int tailcalls;  /* number of tail calls lost under this entry */
    } l;
    struct {  /* for C functions */
      int dummy;  /* just to avoid an empty struct */
    } c;
  } u;
} CallInfo;


/*
** bit fields for `CallInfo.state'
*/
#define CI_C		(1<<0)  /* 1 if function is a C function */
/* 1 if (Lua) function has an active `luaV_execute' running it */
#define CI_HASFRAME	(1<<1)
/* 1 if Lua function is calling another Lua function (and therefore its
   `pc' is being used by the other, and therefore CI_SAVEDPC is 1 too) */
#define CI_CALLING	(1<<2)
#define CI_SAVEDPC	(1<<3)  /* 1 if `savedpc' is updated */
#define CI_YIELD	(1<<4)  /* 1 if thread is suspended */


#define ci_func(ci)	(clvalue((ci)->base - 1))


#define THREAD_POOL_MAX         128
#define TABLE_POOL_MAX          4096
#define NODE2_POOL_MAX          2048
#define NODE4_POOL_MAX          2048
#define VEC3_POOL_MAX           4096
#define LCLOSURE0_POOL_MAX      1024
#define LCLOSURE1_POOL_MAX      1024
#define UPVAL_POOL_MAX          1024

#define INDEX_CACHE_SIZE        2048
#define INDEX_CACHE_MASK        (INDEX_CACHE_SIZE - 1)

typedef struct IndexCacheEntry {
  uint64_t epoch;
  const struct Table *mt;
  const TString *key;
  TObject val;
} IndexCacheEntry;

/*
** `global state', shared by all threads of this state
*/
typedef struct global_State {
  stringtable strt;  /* hash table for strings */
  GCObject *rootgc;  /* list of (almost) all collectable objects */
  GCObject *rootudata;   /* (separated) list of all userdata */
  GCObject *tmudata;  /* list of userdata to be GC */
  /* OpenSupCom (M224g): a lazy sweep -- the objects of the last collection
     still to be swept, a slice at a time, and where it is in them */
  GCObject *sweepgc;
  GCObject **sweeppos;  /* NULL: no object sweep under way */
  lu_mem sweepdead;  /* the collection's dead memory, for its threshold */
  lu_byte lazysweep;  /* sweep `rootgc' and `strt' lazily (lua_setlazysweep) */
  /* OpenSupCom: 2-white lazy string sweep state */
  lu_byte currentwhite;     /* STR_WHITE0 or STR_WHITE1: live string mark */
  lu_byte sweepstr_active;  /* 1 while a lazy string-table sweep is in progress */
  int sweepstrgc;           /* next string-table bucket index to sweep */
  /* OpenSupCom: adaptive lazy-sweep backlog tracking */
  size_t nrootgc;             /* objects currently linked on rootgc */
  size_t sweep_obj_remaining; /* remaining objects in active lazy sweep */
  int sweep_budget_ticks;     /* beats remaining before next tick-70 GC */
  /* OpenSupCom (M208c): collect only when told (lua_setmanualgc) --
     a collection leaves the threshold at MAX_LUMEM */
  lu_byte manualgc;
  GCObject *frozengc;  /* frozen objects (lua_freeze): never swept */
  struct Table **frozenroots;  /* frozen tables the mark traverses */
  int nfrozenroots;
  int sizefrozenroots;
  /* OpenSupCom: optional parallel-for callback for exact stop-the-world mark */
  lua_ParallelForFn parallel_for;
  void *parallel_ud;
  int parallel_workers;
  void *gc_par_scratch;  /* reusable parallel mark/weak-clear scratch buffers */
  Mbuffer buff;  /* temporary buffer for string concatentation */
  lu_mem GCthreshold;
  lu_mem nblocks;  /* number of `bytes' currently allocated */
  lua_CFunction panic;  /* to be called in unprotected errors */
  TObject _registry;
  TObject _defaultmeta;
  struct lua_State *mainthread;
  Node dummynode[1];  /* common node array for all empty tables */
  TString *tmname[TM_N];  /* array with tag-method names */
  Table *mt[NUM_TAGS + 1];  /* LuaPlus: per-type metatables (indexed by LUA_T* type) */

  /* OpenSupCom: the host's pointer (lua_sethostdata), its keys
     (lua_pushhostkey), cached metatables, and epochs (lhost.h) */
  void *hostdata;
  TString *hostkey[LUA_HOSTKEYS];
  TString *cobj_key[3];       /* "_c_object", "_c_unit", "_c_sim_gen" */
  TString *meta_key;          /* "__metatable" (lazy-interned) */
  TString *n_key;             /* "n" (lazy-interned for getn/setn) */
  TString *next_key;          /* "next" (lazy-interned for TFORPREP/pairs) */
  TString *type_names[NUM_TAGS + 1]; /* lazy-interned lua_typename strings */
  lua_CFunction next_fn;      /* standard luaB_next for OP_TFORLOOP fast path */
  struct Table *vector_mt;    /* cached metatable for lua_pushvec3 */
  struct Table *category_mt;  /* registered metatable for category write epoch */
  uint64_t gc_epoch;
  uint64_t category_write_epoch;
  uint64_t frozen_write_epoch;
  /* OpenSupCom: L2 direct-mapped (mt, key) -> TObject metatable-index cache */
  uint64_t index_cache_epoch;
  IndexCacheEntry *index_cache;  /* lazily allocated INDEX_CACHE_SIZE entries */
  /* OpenSupCom: L6a single-generation fast path for _c_sim_gen (0 = unset,
     0xFFFFFFFFu = mixed/non-integer, else unique u32 sim generation). */
  uint32_t single_sim_gen;
  /* OpenSupCom: recycled coroutine structs / default stacks / default CIs */
  struct lua_State *thread_pool[THREAD_POOL_MAX];
  int nthread_pool;
  TObject *stack_pool[THREAD_POOL_MAX];
  int nstack_pool;
  CallInfo *ci_pool[THREAD_POOL_MAX];
  int nci_pool;
  /* OpenSupCom: L6a intrusive small-object freelists (next ptr in first 8B) */
  void *table_pool;
  int ntable_pool;
  void *node2_pool;
  int nnode2_pool;
  void *node4_pool;
  int nnode4_pool;
  void *vec3_pool;
  int nvec3_pool;
  void *lclosure0_pool;
  int nlclosure0_pool;
  void *lclosure1_pool;
  int nlclosure1_pool;
  void *upval_pool;
  int nupval_pool;
} global_State;


/*
** `per thread' state
*/
struct lua_State {
  CommonHeader;
  StkId top;  /* first free slot in the stack */
  StkId base;  /* base of current function */
  global_State *l_G;
  CallInfo *ci;  /* call info for current function */
  StkId stack_last;  /* last free slot in the stack */
  StkId stack;  /* stack base */
  int stacksize;
  CallInfo *end_ci;  /* points after end of ci array*/
  CallInfo *base_ci;  /* array of CallInfo's */
  unsigned short size_ci;  /* size of array `base_ci' */
  unsigned short nCcalls;  /* number of nested C calls */
  lu_byte hookmask;
  lu_byte allowhook;
  lu_byte hookinit;
  int basehookcount;
  int hookcount;
  lua_Hook hook;
  TObject _gt;  /* table of globals */
  GCObject *openupval;  /* list of open upvalues in this stack */
  GCObject *gclist;
  struct lua_longjmp *errorJmp;  /* current error recover point */
  ptrdiff_t errfunc;  /* current error handling function (stack index) */
};


#define G(L)	(L->l_G)


/*
** Union of all collectable objects
*/
union GCObject {
  GCheader gch;
  union TString ts;
  union Udata u;
  union Closure cl;
  struct Table h;
  struct Proto p;
  struct UpVal uv;
  struct lua_State th;  /* thread */
};


/* macros to convert a GCObject into a specific value */
#define gcotots(o)	check_exp((o)->gch.tt == LUA_TSTRING, &((o)->ts))
#define gcotou(o)	check_exp((o)->gch.tt == LUA_TUSERDATA, &((o)->u))
#define gcotocl(o)	check_exp((o)->gch.tt == LUA_TFUNCTION, &((o)->cl))
#define gcotoh(o)	check_exp((o)->gch.tt == LUA_TTABLE, &((o)->h))
#define gcotop(o)	check_exp((o)->gch.tt == LUA_TPROTO, &((o)->p))
#define gcotouv(o)	check_exp((o)->gch.tt == LUA_TUPVAL, &((o)->uv))
/* OpenSupCom: branch instead of taking &NULL->uv, which is UB (UBSan). */
#define ngcotouv(o) ((o) == NULL ? cast(UpVal *, NULL) : gcotouv(o))
#define gcototh(o)	check_exp((o)->gch.tt == LUA_TTHREAD, &((o)->th))

/* macro to convert any value into a GCObject */
#define valtogco(v)	(cast(GCObject *, (v)))


lua_State *luaE_newthread (lua_State *L);
void luaE_freethread (lua_State *L, lua_State *L1);

#endif

