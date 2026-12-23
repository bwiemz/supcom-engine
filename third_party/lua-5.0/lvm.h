/*
** $Id: lvm.h,v 1.47 2002/11/14 16:16:21 roberto Exp $
** Lua virtual machine
** See Copyright Notice in lua.h
*/

#ifndef lvm_h
#define lvm_h


#include "ldo.h"
#include "lobject.h"
#include "ltm.h"


#define tostring(L,o) (ttisstring(o) || (luaV_tostring(L, o)))

#define tonumber(o,n)	(ttisnumber(o) || \
                         (((o) = luaV_tonumber(o,n)) != NULL))



int luaV_lessthan (lua_State *L, const TObject *l, const TObject *r);
int luaV_equalval (lua_State *L, const TObject *t1, const TObject *t2);

/* (a number by its value; the rest whole, two tables or userdata that are
   not the same one by their __eq) */
static inline int equalobj (lua_State *L, const TObject *o1, const TObject *o2) {
  if (ttisnumber(o1)) return ttisnumber(o2) && nvalue(o1) == nvalue(o2);
  if (o1->u == o2->u) return 1;
  if ((ttistable(o1) && ttistable(o2)) || (ttisuserdata(o1) && ttisuserdata(o2)))
    return luaV_equalval(L, o1, o2);
  return 0;
}

const TObject *luaV_tonumber (const TObject *obj, TObject *n);
int luaV_tostring (lua_State *L, StkId obj);
const TObject *luaV_gettable (lua_State *L, const TObject *t, TObject *key,
                              int loop);
void luaV_settable (lua_State *L, const TObject *t, TObject *key, StkId val);
StkId luaV_execute (lua_State *L);
void luaV_concat (lua_State *L, int total, int last);

#endif
