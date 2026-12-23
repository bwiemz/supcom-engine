/*
** $Id: lmem.c,v 1.61 2002/12/04 17:38:31 roberto Exp $
** Interface to Memory Manager
** See Copyright Notice in lua.h
*/


#include <stdlib.h>
#include <string.h>

#define lmem_c

#include "lua.h"

#include "ldebug.h"
#include "ldo.h"
#include "lmem.h"
#include "lslab.h"
#include "lobject.h"
#include "lstate.h"



/*
** OpenSupCom: a state's small blocks are its slab's (lslab.h), the rest
** malloc's. What is there before the state's slab, and goes after it (`s' is
** NULL: the state itself), is malloc's too.
*/
static inline int slabbed (const Slab *s, lu_mem size) {
  return s != NULL && size <= SLAB_MAX;
}

static void l_free (Slab *s, void *block, lu_mem size) {
  if (slabbed(s, size)) luaA_free(s, block, size);
  else free(block);
}

static void *l_realloc (Slab *s, void *block, lu_mem oldsize, lu_mem size) {
  void *moved;
  if (block == NULL)
    return slabbed(s, size) ? luaA_alloc(s, size) : malloc(size);
  if (!slabbed(s, oldsize) && !slabbed(s, size)) return realloc(block, size);
  if (slabbed(s, oldsize) && slabbed(s, size) && luaA_fits(oldsize, size))
    return block;
  moved = slabbed(s, size) ? luaA_alloc(s, size) : malloc(size);
  if (moved == NULL) return NULL;
  memcpy(moved, block, (oldsize < size) ? oldsize : size);
  l_free(s, block, oldsize);
  return moved;
}


#define MINSIZEARRAY	4


void *luaM_growaux (lua_State *L, void *block, int *size, int size_elems,
                    int limit, const char *errormsg) {
  void *newblock;
  int newsize = (*size)*2;
  if (newsize < MINSIZEARRAY)
    newsize = MINSIZEARRAY;  /* minimum size */
  else if (*size >= limit/2) {  /* cannot double it? */
    if (*size < limit - MINSIZEARRAY)  /* try something smaller... */
      newsize = limit;  /* still have at least MINSIZEARRAY free places */
    else luaG_runerror(L, errormsg);
  }
  newblock = luaM_realloc(L, block,
                          cast(lu_mem, *size)*cast(lu_mem, size_elems),
                          cast(lu_mem, newsize)*cast(lu_mem, size_elems));
  *size = newsize;  /* update only when everything else is OK */
  return newblock;
}


/*
** generic allocation routine.
*/
void *luaM_realloc (lua_State *L, void *block, lu_mem oldsize, lu_mem size) {
  Slab *s = (L != NULL) ? G(L)->slab : NULL;
  lua_assert((oldsize == 0) == (block == NULL));
  if (size == 0) {
    if (block != NULL) {
      l_free(s, block, oldsize);
      block = NULL;
    }
    else return NULL;  /* avoid `nblocks' computations when oldsize==size==0 */
  }
  else if (size >= MAX_SIZET)
    luaG_runerror(L, "memory allocation error: block too big");
  else {
    block = l_realloc(s, block, oldsize, size);
    if (block == NULL) {
      if (L)
        luaD_throw(L, LUA_ERRMEM);
      else return NULL;  /* error before creating state! */
    }
  }
  if (L) {
    lua_assert(G(L) != NULL && G(L)->nblocks > 0);
    G(L)->nblocks -= oldsize;
    G(L)->nblocks += size;
  }
  return block;
}

