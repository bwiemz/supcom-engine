/*
** $Id: ltable.h,v 1.44 2003/03/18 12:50:04 roberto Exp $
** Lua tables (hash)
** See Copyright Notice in lua.h
*/

#ifndef ltable_h
#define ltable_h

#include "lobject.h"


#define gnode(t,i)	(&(t)->node[i])
#define gkey(n)		(&(n)->i_key)
#define gval(n)		(&(n)->i_val)


/*
** OpenSupCom: a hash part is one block, its nodes and then a link for each:
** the position of the next node in its chain, or its own at the chain's end.
** The links are as wide as the positions need.
*/
#define LINK8_MAX	8  /* log2 of the most nodes a byte can number */
#define LINK16_MAX	16

static inline size_t luaH_nodebytes (int lsize) {
  const size_t link = (lsize <= LINK8_MAX) ? 1 : (lsize <= LINK16_MAX) ? 2 : 4;
  return (cast(size_t, 1) << lsize) * (sizeof(Node) + link);
}

static inline int luaH_link (const Table *t, int i) {
  const void *links = t->node + sizenode(t);
  if (t->lsizenode <= LINK8_MAX) return cast(const lu_byte *, links)[i];
  if (t->lsizenode <= LINK16_MAX) return cast(const uint16_t *, links)[i];
  return cast(const int32_t *, links)[i];
}

static inline void luaH_setlink (Table *t, int i, int next) {
  void *links = t->node + sizenode(t);
  if (t->lsizenode <= LINK8_MAX) cast(lu_byte *, links)[i] = cast(lu_byte, next);
  else if (t->lsizenode <= LINK16_MAX) cast(uint16_t *, links)[i] = cast(uint16_t, next);
  else cast(int32_t *, links)[i] = next;
}

/* the node after `n' in its chain, or NULL */
static inline Node *luaH_nextnode (const Table *t, const Node *n) {
  const int i = cast(int, n - t->node);
  const int next = luaH_link(t, i);
  return (next == i) ? NULL : gnode(t, next);
}

/* the value of the string `key', or NULL */
static inline TObject *luaH_findstr (const Table *t, const TString *key) {
  const uint64_t box = LV_BOX(LUA_TSTRING, key);
  const int size = sizenode(t);
  int i = lmod(key->tsv.hash, size);
  if (t->node[i].i_key.u == box) return gval(gnode(t, i));
  if (t->lsizenode <= LINK8_MAX) {
    const lu_byte *links = cast(const lu_byte *, t->node + size);
    for (;;) {
      const int next = links[i];
      if (next == i) return NULL;
      i = next;
      if (t->node[i].i_key.u == box) return gval(gnode(t, i));
    }
  }
  for (;;) {
    const int next = luaH_link(t, i);
    if (next == i) return NULL;
    i = next;
    if (t->node[i].i_key.u == box) return gval(gnode(t, i));
  }
}


const TObject *luaH_getnum (Table *t, int key);
TObject *luaH_setnum (lua_State *L, Table *t, int key);
const TObject *luaH_getstr (Table *t, TString *key);
const TObject *luaH_get (Table *t, const TObject *key);
TObject *luaH_set (lua_State *L, Table *t, const TObject *key);
/* an array part's block, its ArrayHead included */
#define luaH_arraybytes(n)	(sizeof(ArrayHead) + cast(size_t, n) * sizeof(TObject))

/* Lua 5.0's setn: how many elements it is said to have (-1: count them) */
void luaH_setcount (lua_State *L, Table *t, int n);
/* the frozen tables on this list that hold the same keep it in one place */
void luaH_share (lua_State *L, GCObject *frozen);
void luaH_unshare (lua_State *L, Table *t);
Table *luaH_new (lua_State *L, int narray, int lnhash);
void luaH_free (lua_State *L, Table *t);
int luaH_next (lua_State *L, Table *t, StkId key);
void luaH_note_cobj_val (lua_State *L, Table *t, const TObject *key, const TObject *val);

/* exported only for debugging */
Node *luaH_mainposition (const Table *t, const TObject *key);


#endif
