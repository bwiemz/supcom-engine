/*
** $Id: ltable.c,v 1.132 2003/04/03 13:35:34 roberto Exp $
** Lua tables (hash)
** See Copyright Notice in lua.h
*/


/*
** Implementation of tables (aka arrays, objects, or hash tables).
** Tables keep its elements in two parts: an array part and a hash part.
** Non-negative integer keys are all candidates to be kept in the array
** part. The actual size of the array is the largest `n' such that at
** least half the slots between 0 and n are in use.
** Hash uses a mix of chained scatter table with Brent's variation.
** A main invariant of these tables is that, if an element is not
** in its main position (i.e. the `original' position that its hash gives
** to it), then the colliding element is in its own main position.
** In other words, there are collisions only when two elements have the
** same main position (i.e. the same hash values for that table size).
** Because of that, the load factor of these tables can be 100% without
** performance penalties.
*/

#include <string_view>
#include <unordered_set>

#include <string.h>

#define ltable_c

#include "lua.h"

#include "ldebug.h"
#include "ldo.h"
#include "lgc.h"
#include "lmem.h"
#include "lobject.h"
#include "lstate.h"
#include "ltable.h"
#include "ltm.h"


/*
** max size of array part is 2^MAXBITS
*/
#if BITS_INT > 26
#define MAXBITS		24
#else
#define MAXBITS		(BITS_INT-2)
#endif

/* check whether `x' < 2^MAXBITS */
#define toobig(x)	((((x)-1) >> MAXBITS) != 0)


/* function to convert a lua_Number to int (with any rounding method) */
#ifndef lua_number2int
#define lua_number2int(i,n)	((i)=(int)(n))
#endif


#define hashpow2(t,n)      (gnode(t, lmod((n), sizenode(t))))
  
#define hashstr(t,str)  hashpow2(t, (str)->tsv.hash)
#define hashboolean(t,p)        hashpow2(t, p)


/*
** for some types, it is better to avoid modulus by power of 2, as
** they tend to have many 2 factors.
*/
#define hashmod(t,n)	(gnode(t, ((n) % ((sizenode(t)-1)|1))))


#define hashpointer(t,p)	hashmod(t, IntPoint(p))


/*
** number of ints inside a lua_Number
*/
#define numints		cast(int, sizeof(lua_Number)/sizeof(int))


/*
** hash for lua_Numbers
*/
static Node *hashnum (const Table *t, lua_Number n) {
  unsigned int a[numints];
  int i;
  n += 1;  /* normalize number (avoid -0) */
  lua_assert(sizeof(a) <= sizeof(n));
  memcpy(a, &n, sizeof(a));
  for (i = 1; i < numints; i++) a[0] += a[i];
  return hashmod(t, cast(lu_hash, a[0]));
}



/*
** returns the `main' position of an element in a table (that is, the index
** of its hash value)
*/
Node *luaH_mainposition (const Table *t, const TObject *key) {
  switch (ttype(key)) {
    case LUA_TNUMBER:
      return hashnum(t, nvalue(key));
    case LUA_TSTRING:
      return hashstr(t, tsvalue(key));
    case LUA_TBOOLEAN:
      return hashboolean(t, bvalue(key));
    case LUA_TLIGHTUSERDATA:
      return hashpointer(t, pvalue(key));
    default:
      return hashpointer(t, gcvalue(key));
  }
}


/*
** returns the index for `key' if `key' is an appropriate key to live in
** the array part of the table, -1 otherwise.
*/
static int arrayindex (const TObject *key) {
  if (ttisnumber(key)) {
    lua_Number n = nvalue(key);
    if (n >= 1.0 && n <= 2147483647.0) {
      int k;
      lua_number2int(k, n);
      if (cast(lua_Number, k) == n && k >= 1 && !toobig(k))
        return k;
    }
  }
  return -1;  /* `key' did not match some condition */
}


/*
** returns the index of a `key' for table traversals. First goes all
** elements in the array part, then elements in the hash part. The
** beginning and end of a traversal are signalled by -1.
*/
static int luaH_index (lua_State *L, Table *t, StkId key) {
  int i;
  if (ttisnil(key)) return -1;  /* first iteration */
  if (ttisstring(key)) {
    const TObject *v = luaH_getstr(t, tsvalue(key));
    if (v == &luaO_nilobject)
      luaG_runerror(L, "invalid key for `next'");
    i = cast(int, (cast(const lu_byte *, v) -
                   cast(const lu_byte *, gval(gnode(t, 0)))) / sizeof(Node));
    return i + sizearray(t);
  }
  i = arrayindex(key);
  if (0 <= i && i <= sizearray(t)) {  /* is `key' inside array part? */
    return i-1;  /* yes; that's the index (corrected to C) */
  }
  else {
    const TObject *v = luaH_get(t, key);
    if (v == &luaO_nilobject)
      luaG_runerror(L, "invalid key for `next'");
    i = cast(int, (cast(const lu_byte *, v) -
                   cast(const lu_byte *, gval(gnode(t, 0)))) / sizeof(Node));
    return i + sizearray(t);  /* hash elements are numbered after array ones */
  }
}


int luaH_next (lua_State *L, Table *t, StkId key) {
  int i = luaH_index(L, t, key);  /* find original element */
  for (i++; i < sizearray(t); i++) {  /* try first array part */
    if (!ttisnil(&t->array[i])) {  /* a non-nil value? */
      setnvalue(key, cast(lua_Number, i+1));
      setobj2s(key+1, &t->array[i]);
      return 1;
    }
  }
  if (t->lsizenode > 0) {
    int nsize = sizenode(t);
    for (i -= sizearray(t); i < nsize; i++) {  /* then hash part */
      Node *n = gnode(t, i);
      if (!ttisnil(gval(n))) {  /* a non-nil value? */
        setobj2s(key, gkey(n));
        setobj2s(key+1, gval(n));
        return 1;
      }
    }
  }
  return 0;  /* no more elements */
}


/*
** {=============================================================
** Rehash
** ==============================================================
*/


static void computesizes  (int nums[], int ntotal, int *narray, int *nhash) {
  int i;
  int a = nums[0];  /* number of elements smaller than 2^i */
  int na = a;  /* number of elements to go to array part */
  int n = (na == 0) ? -1 : 0;  /* (log of) optimal size for array part */
  for (i = 1; a < *narray && *narray >= twoto(i-1); i++) {
    if (nums[i] > 0) {
      a += nums[i];
      if (a >= twoto(i-1)) {  /* more than half elements in use? */
        n = i;
        na = a;
      }
    }
  }
  lua_assert(na <= *narray && *narray <= ntotal);
  *nhash = ntotal - na;
  *narray = (n == -1) ? 0 : twoto(n);
  lua_assert(na <= *narray && na >= *narray/2);
}


static void numuse (const Table *t, int *narray, int *nhash) {
  int nums[MAXBITS+1];
  int i, lg;
  int totaluse = 0;
  /* count elements in array part */
  for (i=0, lg=0; lg<=MAXBITS; lg++) {  /* for each slice [2^(lg-1) to 2^lg) */
    int ttlg = twoto(lg);  /* 2^lg */
    if (ttlg > sizearray(t)) {
      ttlg = sizearray(t);
      if (i >= ttlg) break;
    }
    nums[lg] = 0;
    for (; i<ttlg; i++) {
      if (!ttisnil(&t->array[i])) {
        nums[lg]++;
        totaluse++;
      }
    }
  }
  for (; lg<=MAXBITS; lg++) nums[lg] = 0;  /* reset other counts */
  *narray = totaluse;  /* all previous uses were in array part */
  /* count elements in hash part */
  i = sizenode(t);
  while (i--) {
    Node *n = &t->node[i];
    if (!ttisnil(gval(n))) {
      int k = arrayindex(gkey(n));
      if (k >= 0) {  /* is `key' an appropriate array index? */
        nums[luaO_log2(k-1)+1]++;  /* count as such */
        (*narray)++;
      }
      totaluse++;
    }
  }
  computesizes(nums, totaluse, narray, nhash);
}


static TObject *noarray (void) {
  return cast(TObject *, const_cast<void *>(static_cast<const void *>(luaO_noarray + 1)));
}


static void setarrayvector (lua_State *L, Table *t, int size) {
  int i;
  const int had = hasarray(t);
  const int old = sizearray(t);
  ArrayHead *head;
  if (size == 0 && (!had || arraycount(t) < 0)) {  /* no array part? */
    if (had) luaM_free(L, arrayhead(t), luaH_arraybytes(old));
    t->array = noarray();
    return;
  }
  head = cast(ArrayHead *, luaM_realloc(L, had ? arrayhead(t) : NULL,
                                        had ? luaH_arraybytes(old) : 0,
                                        luaH_arraybytes(size)));
  if (!had) head->n = -1;
  head->size = size;
  t->array = cast(TObject *, cast(void *, head + 1));
  for (i=old; i<size; i++)
     setnilvalue(&t->array[i]);
}


static void setnodevector (lua_State *L, Table *t, int lsize) {
  int i;
  int size = twoto(lsize);
  if (lsize > MAXBITS)
    luaG_runerror(L, "table overflow");
  if (lsize == 0) {  /* no elements to hash part? */
    t->node = G(L)->dummynode;  /* use common `dummynode' */
    lua_assert(ttisnil(gkey(t->node)));  /* assert invariants: */
    lua_assert(ttisnil(gval(t->node)));
    lua_assert(luaH_link(t, 0) == 0);  /* (`dummynode' must be empty) */
  }
  else {
    t->node = cast(Node *, luaM_malloc(L, luaH_nodebytes(lsize)));
    t->lsizenode = cast(lu_byte, lsize);
    for (i=0; i<size; i++) {
      luaH_setlink(t, i, i);
      setnilvalue(gkey(gnode(t, i)));
      setnilvalue(gval(gnode(t, i)));
    }
  }
  t->lsizenode = cast(lu_byte, lsize);
  t->firstfree = cast(unsigned int, size-1);  /* first free position to be used */
}


static void resize (lua_State *L, Table *t, int nasize, int nhsize) {
  int i;
  int oldasize = sizearray(t);
  int oldhsize = t->lsizenode;
  Node *nold;
  Node temp[1];
  if (oldhsize)
    nold = t->node;  /* save old hash ... */
  else {  /* old hash is `dummynode' */
    lua_assert(t->node == G(L)->dummynode);
    temp[0] = t->node[0];  /* copy it to `temp' */
    nold = temp;
    setnilvalue(gkey(G(L)->dummynode));  /* restate invariant */
    setnilvalue(gval(G(L)->dummynode));
  }
  if (nasize > oldasize)  /* array part must grow? */
    setarrayvector(L, t, nasize);
  /* create new hash part with appropriate size */
  setnodevector(L, t, nhsize);  
  /* re-insert elements */
  if (nasize < oldasize) {  /* array part must shrink? */
    arrayhead(t)->size = nasize;
    /* re-insert elements from vanishing slice */
    for (i=nasize; i<oldasize; i++) {
      if (!ttisnil(&t->array[i]))
        setobjt2t(luaH_setnum(L, t, i+1), &t->array[i]);
    }
    /* shrink array */
    arrayhead(t)->size = oldasize;  /* (its block's size, until now) */
    setarrayvector(L, t, nasize);
  }
  /* re-insert elements in hash part */
  for (i = twoto(oldhsize) - 1; i >= 0; i--) {
    Node *old = nold+i;
    if (!ttisnil(gval(old)))
      setobjt2t(luaH_set(L, t, gkey(old)), gval(old));
  }
  if (oldhsize)
    luaM_free(L, nold, luaH_nodebytes(oldhsize));  /* free old array */
}


static void rehash (lua_State *L, Table *t) {
  int nasize, nhsize;
  numuse(t, &nasize, &nhsize);  /* compute new sizes for array and hash parts */
  resize(L, t, nasize, luaO_log2(nhsize)+1);
}



/*
** }=============================================================
*/


Table *luaH_new (lua_State *L, int narray, int lnhash) {
  Table *t = luaM_new(L, Table);
  luaC_link(L, valtogco(t), LUA_TTABLE);
  /* OpenSupCom: during f_luaopen defaultmeta is not a table yet (gc is
     NULL); read the pointer without the member access hvalue() does. */
  t->metatable = cast(Table *, cast(void *, rawgcvalue(defaultmeta(L))));
  t->flags = cast(lu_byte, TM_FASTFLAGS_INIT);
  t->extra_flags = 0;
  /* temporary values (kept only if some malloc fails) */
  t->array = noarray();
  t->lsizenode = 0;
  t->node = NULL;
  setarrayvector(L, t, narray);
  setnodevector(L, t, lnhash);
  return t;
}


void luaH_free (lua_State *L, Table *t) {
  if (!(t->extra_flags & TABLE_BORROWS)) {
    if (t->lsizenode)
      luaM_free(L, t->node, luaH_nodebytes(t->lsizenode));
    if (hasarray(t))
      luaM_free(L, arrayhead(t), luaH_arraybytes(sizearray(t)));
  }
  luaM_freelem(L, t);
}


void luaH_setcount (lua_State *L, Table *t, int n) {
  if (t->extra_flags & TABLE_SHARED) luaH_unshare(L, t);
  if (!hasarray(t)) {
    ArrayHead *head;
    if (n < 0) return;
    head = cast(ArrayHead *, luaM_malloc(L, luaH_arraybytes(0)));
    head->size = 0;
    t->array = cast(TObject *, cast(void *, head + 1));
  }
  arrayhead(t)->n = n;
}


/*
** OpenSupCom: a game's blueprints say the same small things thousands of
** times over: a curve's point, a size, a list of names. Every such table is
** its own to scripts, but once frozen (lua_freeze) equal ones can keep what
** they hold in one place. The first of them owns it; a script that writes to
** one, which hardly happens, gives it parts of its own first (lgc.c:
** luaC_frozenwrite). Only tables that hold no other objects than strings are
** ever equal.
*/

static int isleaf (const Table *t) {
  int i;
  for (i = 0; i < sizearray(t); i++) {
    const TObject *o = &t->array[i];
    if (iscollectable(o) && !ttisstring(o)) return 0;
  }
  if (t->lsizenode == 0) return 1;
  for (i = 0; i < sizenode(t); i++) {
    const Node *n = gnode(t, i);
    if ((iscollectable(gkey(n)) && !ttisstring(gkey(n))) ||
        (iscollectable(gval(n)) && !ttisstring(gval(n)))) return 0;
  }
  return 1;
}


static size_t nodebytes (const Table *t) {
  return t->lsizenode ? luaH_nodebytes(t->lsizenode) : 0;
}


static size_t arraybytes (const Table *t) {
  return hasarray(t) ? luaH_arraybytes(sizearray(t)) : 0;
}


namespace {

struct PartsHash {
  size_t operator() (const Table *t) const {
    const std::string_view a(reinterpret_cast<const char *>(arrayhead(t)), arraybytes(t));
    const std::string_view n(reinterpret_cast<const char *>(t->node), nodebytes(t));
    return std::hash<std::string_view>()(a) * 31u + std::hash<std::string_view>()(n);
  }
};

struct PartsEqual {
  bool operator() (const Table *a, const Table *b) const {
    return arraybytes(a) == arraybytes(b) && nodebytes(a) == nodebytes(b) &&
           memcmp(arrayhead(a), arrayhead(b), arraybytes(a)) == 0 &&
           memcmp(a->node, b->node, nodebytes(a)) == 0;
  }
};

}  // namespace


void luaH_share (lua_State *L, GCObject *frozen) {
  std::unordered_set<Table *, PartsHash, PartsEqual> seen;
  for (GCObject *o = frozen; o != NULL; o = o->gch.next) {
    Table *t;
    if (o->gch.tt != LUA_TTABLE) continue;
    t = gcotoh(o);
    if ((t->extra_flags & TABLE_SHARED) || nodebytes(t) + arraybytes(t) == 0 || !isleaf(t))
      continue;
    const auto [first, fresh] = seen.insert(t);
    if (!fresh) {
      if (hasarray(t)) luaM_free(L, arrayhead(t), arraybytes(t));
      if (t->lsizenode) luaM_free(L, t->node, nodebytes(t));
      t->array = (*first)->array;
      t->node = (*first)->node;
      t->extra_flags |= TABLE_BORROWS;
    }
    t->extra_flags |= TABLE_SHARED;
  }
}


/* a table's own copy of what it shares; what the owner leaves to the others
   goes on `leftparts', for lua_close */
void luaH_unshare (lua_State *L, Table *t) {
  const int owns = !(t->extra_flags & TABLE_BORROWS);
  const size_t abytes = arraybytes(t);
  const size_t nbytes = nodebytes(t);
  global_State *g = G(L);
  luaM_growvector(L, g->leftparts, g->nleftparts + 1, g->sizeleftparts, LeftPart, MAX_INT,
                  "shared parts");  /* (room for two) */
  ArrayHead *head = NULL;
  Node *node = NULL;
  if (abytes) {
    head = cast(ArrayHead *, luaM_malloc(L, abytes));
    memcpy(head, arrayhead(t), abytes);
    /* (its place until the table has both: with no memory for the other copy,
       the table is as it was and lua_close frees this one) */
    g->leftparts[g->nleftparts++] = {head, abytes};
  }
  if (nbytes) {
    node = cast(Node *, luaM_malloc(L, nbytes));
    memcpy(node, t->node, nbytes);
  }
  if (abytes) {
    g->nleftparts--;
    if (owns) g->leftparts[g->nleftparts++] = {arrayhead(t), abytes};
    t->array = cast(TObject *, cast(void *, head + 1));
  }
  if (nbytes) {
    if (owns) g->leftparts[g->nleftparts++] = {t->node, nbytes};
    t->node = node;
  }
  t->extra_flags &= ~(TABLE_SHARED | TABLE_BORROWS);
}


/*
** inserts a new key into a hash table; first, check whether key's main 
** position is free. If not, check whether colliding node is in its main 
** position or not: if it is not, move colliding node to an empty place and 
** put new key in its main position; otherwise (colliding node is in its main 
** position), new key goes to an empty position. 
*/
static TObject *newkey (lua_State *L, Table *t, const TObject *key) {
  TObject *val;
  Node *mp = luaH_mainposition(t, key);
  if (!ttisnil(gval(mp))) {  /* main position is not free? */
    Node *othern = luaH_mainposition(t, gkey(mp));  /* `mp' of colliding node */
    Node *n = gnode(t, t->firstfree);  /* get a free place */
    if (othern != mp) {  /* is colliding node out of its main position? */
      /* yes; move colliding node into free position */
      const int mi = cast(int, mp - t->node), ni = cast(int, n - t->node);
      const int next = luaH_link(t, mi);
      int oi = cast(int, othern - t->node);
      while (luaH_link(t, oi) != mi) oi = luaH_link(t, oi);  /* find previous */
      luaH_setlink(t, oi, ni);  /* redo the chain with `n' in place of `mp' */
      *n = *mp;  /* copy colliding node into free pos. ... */
      luaH_setlink(t, ni, (next == mi) ? ni : next);  /* ... its link too */
      luaH_setlink(t, mi, mi);  /* now `mp' is free */
      setnilvalue(gval(mp));
    }
    else {  /* colliding node is in its own main position */
      /* new node will go into free position */
      const int mi = cast(int, mp - t->node), ni = cast(int, n - t->node);
      const int next = luaH_link(t, mi);
      luaH_setlink(t, ni, (next == mi) ? ni : next);  /* chain new position */
      luaH_setlink(t, mi, ni);
      mp = n;
    }
  }
  setobj2t(gkey(mp), key);  /* write barrier */
  lua_assert(ttisnil(gval(mp)));
  for (;;) {  /* correct `firstfree' */
    if (ttisnil(gkey(gnode(t, t->firstfree))))
      return gval(mp);  /* OK; table still has a free place */
    else if (t->firstfree == 0) break;  /* cannot decrement from here */
    else (t->firstfree)--;
  }
  /* no more free places; must create one */
  setbvalue(gval(mp), 0);  /* avoid new key being removed */
  rehash(L, t);  /* grow table */
  val = cast(TObject *, luaH_get(t, key));  /* get new position */
  lua_assert(ttisboolean(val));
  setnilvalue(val);
  return val;
}


/*
** generic search function
*/
static const TObject *luaH_getany (Table *t, const TObject *key) {
  if (ttisnil(key)) return &luaO_nilobject;
  else {
    Node *n = luaH_mainposition(t, key);
    do {  /* check whether `key' is somewhere in the chain */
      if (luaO_rawequalObj(gkey(n), key)) return gval(n);  /* that's it */
      else n = luaH_nextnode(t, n);
    } while (n);
    return &luaO_nilobject;
  }
}


/*
** search function for integers
*/
const TObject *luaH_getnum (Table *t, int key) {
  if (1 <= key && key <= sizearray(t))
    return &t->array[key-1];
  else {
    lua_Number nk = cast(lua_Number, key);
    Node *n = hashnum(t, nk);
    do {  /* check whether `key' is somewhere in the chain */
      if (ttisnumber(gkey(n)) && nvalue(gkey(n)) == nk)
        return gval(n);  /* that's it */
      else n = luaH_nextnode(t, n);
    } while (n);
    return &luaO_nilobject;
  }
}


/*
** search function for strings
*/
const TObject *luaH_getstr (Table *t, TString *key) {
  const TObject *v = luaH_findstr(t, key);
  return (v != NULL) ? v : &luaO_nilobject;
}


/*
** main search function
*/
const TObject *luaH_get (Table *t, const TObject *key) {
  switch (ttype(key)) {
    case LUA_TSTRING: return luaH_getstr(t, tsvalue(key));
    case LUA_TNUMBER: {
      lua_Number n = nvalue(key);
      if (n >= -2147483648.0 && n <= 2147483647.0) {
        int k;
        lua_number2int(k, n);
        if (cast(lua_Number, k) == n)  /* is an integer index? */
          return luaH_getnum(t, k);  /* use specialized version */
      }
      /* else go through */
    }
    default: return luaH_getany(t, key);
  }
}


void luaH_note_cobj_val (lua_State *L, Table *t, const TObject *key, const TObject *val) {
  global_State *g = G(L);
  TString *ts;
  if (!ttisstring(key)) return;
  ts = tsvalue(key);
  if (g->cobj_key[1] == NULL) {
    if (ts->tsv.len < 7 || getstr(ts)[0] != '_') return;
    if (ts->tsv.len == 7 && memcmp(getstr(ts), "_c_unit", 7) == 0) {
      t->extra_flags |= TABLE_HAS_CUNIT;
      return;
    }
    if (ts->tsv.len == 10 && memcmp(getstr(ts), "_c_sim_gen", 10) == 0) {
      t->extra_flags |= TABLE_HAS_SIMGEN;
      if (ttisnumber(val)) {
        lua_Number nv = nvalue(val);
        uint32_t ugen = cast(uint32_t, nv);
        if (ugen >= 1u && ugen < 0xFFFFFFFEu && cast(lua_Number, ugen) == nv) {
          if (g->single_sim_gen == 0u) g->single_sim_gen = ugen;
          else if (g->single_sim_gen != ugen) g->single_sim_gen = 0xFFFFFFFFu;
        }
        else g->single_sim_gen = 0xFFFFFFFFu;
      }
      else g->single_sim_gen = 0xFFFFFFFFu;
    }
    return;
  }
  if (ts == g->cobj_key[1]) {
    t->extra_flags |= TABLE_HAS_CUNIT;
  }
  else if (ts == g->cobj_key[2]) {
    t->extra_flags |= TABLE_HAS_SIMGEN;
    if (ttisnumber(val)) {
      lua_Number nv = nvalue(val);
      uint32_t ugen = cast(uint32_t, nv);
      if (ugen >= 1u && ugen < 0xFFFFFFFEu && cast(lua_Number, ugen) == nv) {
        if (g->single_sim_gen == 0u) g->single_sim_gen = ugen;
        else if (g->single_sim_gen != ugen) g->single_sim_gen = 0xFFFFFFFFu;
      }
      else g->single_sim_gen = 0xFFFFFFFFu;
    }
    else g->single_sim_gen = 0xFFFFFFFFu;
  }
}


TObject *luaH_set (lua_State *L, Table *t, const TObject *key) {
  global_State *g = G(L);
  luaC_frozenbarrier(L, t);  /* OpenSupCom (M224g): lgc.h */
  if (g->category_mt != NULL && t->metatable == g->category_mt)
    g->category_write_epoch++;
  if (t->extra_flags & TABLE_IS_INDEX_TARGET)
    g->index_cache_epoch++;
  if (ttisstring(key)) {
    TString *ts = tsvalue(key);
    if (g->cobj_key[1] != NULL) {
      if (ts == g->cobj_key[1]) t->extra_flags |= TABLE_HAS_CUNIT;
    }
    else if (ts->tsv.len == 7 && getstr(ts)[0] == '_' &&
             memcmp(getstr(ts), "_c_unit", 7) == 0) {
      t->extra_flags |= TABLE_HAS_CUNIT;
    }
  }
  const TObject *p = luaH_get(t, key);
  t->flags = 0;
  t->extra_flags &= cast(lu_byte, ~TABLE_NO_METATABLE_FIELD);
  if (p != &luaO_nilobject)
    return cast(TObject *, p);
  else {
    if (ttisnil(key)) luaG_runerror(L, "table index is nil");
    else if (ttisnumber(key) && nvalue(key) != nvalue(key))
      luaG_runerror(L, "table index is NaN");
    return newkey(L, t, key);
  }
}


TObject *luaH_setnum (lua_State *L, Table *t, int key) {
  global_State *g = G(L);
  luaC_frozenbarrier(L, t);  /* OpenSupCom (M224g): lgc.h */
  if (g->category_mt != NULL && t->metatable == g->category_mt)
    g->category_write_epoch++;
  if (t->extra_flags & TABLE_IS_INDEX_TARGET)
    g->index_cache_epoch++;
  const TObject *p = luaH_getnum(t, key);
  if (p != &luaO_nilobject)
    return cast(TObject *, p);
  else {
    TObject k;
    setnvalue(&k, cast(lua_Number, key));
    return newkey(L, t, &k);
  }
}

