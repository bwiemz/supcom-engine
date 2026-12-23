/*
** OpenSupCom: a Lua state's own allocator for small blocks.
**
** Lua names a block's size when it frees it, so a block needs no header of
** its own, and a state is one thread's at a time, so neither does it need a
** lock. A page holds blocks of one size; a block's page is its address
** rounded down. malloc puts 8 to 16 bytes round every block, and a game's
** state is a million tables of 64.
*/

#ifndef lslab_h
#define lslab_h

#include <stddef.h>

typedef struct Slab Slab;

/* blocks over this are malloc's */
#define SLAB_MAX	1152  /* (a hash part of 64 nodes is 1088) */

Slab *luaA_new (void);
void luaA_delete (Slab *s);
/* NULL when there is no memory; `size' is at most SLAB_MAX, and not 0 */
void *luaA_alloc (Slab *s, size_t size);
void luaA_free (Slab *s, void *block, size_t size);
/* whether a block of `osize' does for `size' as it is */
int luaA_fits (size_t osize, size_t size);
/* the memory the slab has taken for its pages */
size_t luaA_reserved (const Slab *s);

#endif
