/*
** $Id: lobject.h,v 1.159 2003/03/18 12:50:04 roberto Exp $
** Type definitions for Lua objects
** See Copyright Notice in lua.h
*/

#ifndef lobject_h
#define lobject_h


#include "llimits.h"
#include "lua.h"


/* tags for values visible from Lua */
#define NUM_TAGS	LUA_TTHREAD


/*
** Extra tags for non-values
*/
#define LUA_TPROTO	(NUM_TAGS+1)
#define LUA_TUPVAL	(NUM_TAGS+2)


/*
** Union of all collectable objects
*/
typedef union GCObject GCObject;


/*
** Common Header for all collectable objects (in macro form, to be
** included in other objects)
*/
#define CommonHeader	GCObject *next; lu_byte tt; lu_byte marked


/*
** Common header in struct form
*/
typedef struct GCheader {
  CommonHeader;
} GCheader;




/*
** Lua values (or `tagged objects').
**
** OpenSupCom: eight bytes, where stock Lua's are sixteen (a type beside a
** union). A number is its own double. Every other value is a NaN no number
** has: its top 16 bits say which type, its low 48 hold the pointer. A game's
** tables are its scripts' largest cost, and a table's entry is two values.
**
**   0x0000... - 0xFFF8...  a number (0xFFF8... is x86's own NaN)
**   0xFFF9  nil, a boolean, or no value at all (a dead key: LUA_TNONE);
**           the low byte is the type + 1, the next one a boolean's value
**   0xFFFA  a light userdata (its sign bit is extended: any address the
**           hardware takes comes back whole)
**   0xFFFB - 0xFFFF  a string, table, function, userdata, thread
**
** A NaN from outside with a payload of its own could pass for one of those:
** setnvalue takes the payload away.
*/
typedef union lua_TObject {
  uint64_t u;
  lua_Number n;
} TObject;

#ifdef __cplusplus
static_assert(sizeof(TObject) == 8 && sizeof(lua_Number) == 8 && sizeof(void *) == 8,
              "a value is a 64-bit double or a 48-bit pointer");
#endif

#define LV_FIRST	UINT64_C(0xFFF9000000000000)  /* below it: a number */
#define LV_PAYLOAD	UINT64_C(0x0000FFFFFFFFFFFF)
#define LV_NONE		(LV_FIRST | (LUA_TNONE+1))
#define LV_NIL		(LV_FIRST | (LUA_TNIL+1))
#define LV_FALSE	(LV_FIRST | (LUA_TBOOLEAN+1))
#define LV_TRUE		(LV_FALSE | 0x100)
#define LV_NAN		UINT64_C(0xFFF8000000000000)
#define LV_LIGHT	UINT64_C(0xFFFA000000000000)
/* a collectable type's tag: LUA_TSTRING is 4, its tag 0xFFFB */
#define LV_TAG(tt)	(cast(uint64_t, 0xFFF7 + (tt)) << 48)
#define LV_GC		LV_TAG(LUA_TSTRING)  /* from it up: collectable */
#define LV_HAS(o,tt)	(((o)->u >> 48) == cast(uint64_t, 0xFFF7 + (tt)))

/* a collectable object's value, to compare whole */
#define LV_BOX(tt,x)	(LV_TAG(tt) | cast(uint64_t, cast(uintptr_t, (x))))


static inline int luaO_type (const TObject *o) {
  const uint64_t u = o->u;
  int tag;
  if (u < LV_FIRST) return LUA_TNUMBER;
  tag = cast(int, u >> 48) - 0xFFF7;
  if (tag >= LUA_TSTRING) return tag;
  return (tag == 3) ? LUA_TLIGHTUSERDATA : cast(int, u & 0xFF) - 1;
}

static inline void luaO_setnumber (TObject *o, lua_Number n) {
  o->n = n;
  if (o->u >= LV_FIRST) o->u = LV_NAN;
}


/* Macros to test type */
#define ttisnil(o)	((o)->u == LV_NIL)
#define ttisnumber(o)	((o)->u < LV_FIRST)
#define ttisstring(o)	LV_HAS(o, LUA_TSTRING)
#define ttistable(o)	LV_HAS(o, LUA_TTABLE)
#define ttisfunction(o)	LV_HAS(o, LUA_TFUNCTION)
#define ttisboolean(o)	(((o)->u & ~UINT64_C(0x100)) == LV_FALSE)
#define ttisuserdata(o)	LV_HAS(o, LUA_TUSERDATA)
#define ttisthread(o)	LV_HAS(o, LUA_TTHREAD)
#define ttislightuserdata(o)	(((o)->u >> 48) == (LV_LIGHT >> 48))

/* Macros to access values */
#define ttype(o)	luaO_type(o)
#define rawgcvalue(o)	(cast(GCObject *, cast(uintptr_t, (o)->u & LV_PAYLOAD)))
#define gcvalue(o)	check_exp(iscollectable(o), rawgcvalue(o))
#define pvalue(o)	check_exp(ttislightuserdata(o), \
	cast(void *, cast(intptr_t, cast(int64_t, (o)->u << 16) >> 16)))
#define nvalue(o)	check_exp(ttisnumber(o), (o)->n)
#define tsvalue(o)	check_exp(ttisstring(o), &rawgcvalue(o)->ts)
#define uvalue(o)	check_exp(ttisuserdata(o), &rawgcvalue(o)->u)
#define clvalue(o)	check_exp(ttisfunction(o), &rawgcvalue(o)->cl)
#define hvalue(o)	check_exp(ttistable(o), &rawgcvalue(o)->h)
#define bvalue(o)	check_exp(ttisboolean(o), cast(int, ((o)->u >> 8) & 1))
#define thvalue(o)	check_exp(ttisthread(o), &rawgcvalue(o)->th)

#define l_isfalse(o)	((o)->u == LV_NIL || (o)->u == LV_FALSE)

/* Macros to set values */
#define setnvalue(obj,x) \
  { TObject *i_o=(obj); luaO_setnumber(i_o, (x)); }

/* what arithmetic on two numbers gives: its NaNs are theirs, or the
   processor's own, so none needs the check (a negated one does) */
#define setarithvalue(obj,x) \
  { TObject *i_o=(obj); i_o->n=(x); }

#define chgnvalue(obj,x) \
	check_exp(ttisnumber(obj), luaO_setnumber((obj), (x)))

#define setpvalue(obj,x) \
  { TObject *i_o=(obj); \
    i_o->u=LV_LIGHT | (cast(uint64_t, cast(uintptr_t, cast(void *, (x)))) & LV_PAYLOAD); }

#define setbvalue(obj,x) \
  { TObject *i_o=(obj); i_o->u=((x) ? LV_TRUE : LV_FALSE); }

#define setgcvalue(obj,x,t) \
  { TObject *i_o=(obj); GCObject *i_g=cast(GCObject *, (x)); \
    i_o->u=LV_TAG(t) | cast(uint64_t, cast(uintptr_t, i_g)); \
    lua_assert(i_g->gch.tt == (t)); }

#define setsvalue(obj,x)	setgcvalue(obj, x, LUA_TSTRING)
#define setuvalue(obj,x)	setgcvalue(obj, x, LUA_TUSERDATA)
#define setthvalue(obj,x)	setgcvalue(obj, x, LUA_TTHREAD)
#define setclvalue(obj,x)	setgcvalue(obj, x, LUA_TFUNCTION)
#define sethvalue(obj,x)	setgcvalue(obj, x, LUA_TTABLE)

#define setnilvalue(obj) ((obj)->u=LV_NIL)
#define setdeadkey(obj)	((obj)->u=LV_NONE)  /* a key whose object is gone */
#define ttisdeadkey(o)	((o)->u == LV_NONE)



/*
** for internal debug only
*/
#define checkconsistency(obj) \
  lua_assert(!iscollectable(obj) || (ttype(obj) == rawgcvalue(obj)->gch.tt))


#define setobj(obj1,obj2) \
  { const TObject *o2=(obj2); TObject *o1=(obj1); \
    checkconsistency(o2); \
    o1->u=o2->u; }


/*
** different types of sets, according to destination
*/

/* from stack to (same) stack */
#define setobjs2s	setobj
/* to stack (not from same stack) */
#define setobj2s	setobj
#define setsvalue2s	setsvalue
/* from table to same table */
#define setobjt2t	setobj
/* to table */
#define setobj2t	setobj
/* to new object */
#define setobj2n	setobj
#define setsvalue2n	setsvalue


#define iscollectable(o)	((o)->u >= LV_GC)



typedef TObject *StkId;  /* index to stack elements */


/*
** String headers for string table
*/
typedef union TString {
  L_Umaxalign dummy;  /* ensures maximum alignment for strings */
  struct {
    CommonHeader;
    lu_byte reserved;
    lu_hash hash;
    size_t len;
  } tsv;
} TString;


#define getstr(ts)	cast(const char *, (ts) + 1)
#define svalue(o)       getstr(tsvalue(o))



typedef union Udata {
  L_Umaxalign dummy;  /* ensures maximum alignment for `local' udata */
  struct {
    CommonHeader;
    struct Table *metatable;
    size_t len;
  } uv;
} Udata;




/*
** Function Prototypes
*/
typedef struct Proto {
  CommonHeader;
  TObject *k;  /* constants used by the function */
  Instruction *code;
  struct Proto **p;  /* functions defined inside the function */
  int *lineinfo;  /* map from opcodes to source lines */
  struct LocVar *locvars;  /* information about local variables */
  TString **upvalues;  /* upvalue names */
  TString  *source;
  int sizeupvalues;
  int sizek;  /* size of `k' */
  int sizecode;
  int sizelineinfo;
  int sizep;  /* size of `p' */
  int sizelocvars;
  int lineDefined;
  lu_byte nups;  /* number of upvalues */
  lu_byte numparams;
  lu_byte is_vararg;
  lu_byte maxstacksize;
} Proto;


typedef struct LocVar {
  TString *varname;
  int startpc;  /* first point where variable is active */
  int endpc;    /* first point where variable is dead */
} LocVar;



/*
** Upvalues
*/

typedef struct UpVal {
  CommonHeader;
  TObject *v;  /* points to stack or to its own value */
  TObject value;  /* the value (when closed) */
} UpVal;


/*
** Closures
*/

#define ClosureHeader \
	CommonHeader; lu_byte isC; lu_byte nupvalues

typedef struct CClosure {
  ClosureHeader;
  lua_CFunction f;
  TObject upvalue[1];
} CClosure;


typedef struct LClosure {
  ClosureHeader;
  struct Proto *p;
  TObject g;  /* global table for this closure */
  UpVal *upvals[1];
} LClosure;


typedef union Closure {
  CClosure c;
  LClosure l;
} Closure;


#define iscfunction(o)	(ttisfunction(o) && clvalue(o)->c.isC)
#define isLfunction(o)	(ttisfunction(o) && !clvalue(o)->c.isC)


/*
** Tables
*/

/* OpenSupCom: a node's next in its chain is not here but in the links after
   the nodes (ltable.h), a byte each in most tables. 17 bytes a node, then,
   where stock Lua's are 40. */
typedef struct Node {
  TObject i_key;
  TObject i_val;
} Node;


/* OpenSupCom: sticky table metadata in `extra_flags' (never cleared by
   `t->flags = 0'). */
#define TABLE_IS_INDEX_TARGET    (1u << 0u)  /* used as mt/__index in VM index cache */
#define TABLE_HAS_CUNIT          (1u << 1u)  /* _c_unit key written (weapons) */
#define TABLE_HAS_SIMGEN         (1u << 2u)  /* _c_sim_gen key written */
#define TABLE_NO_METATABLE_FIELD (1u << 3u)  /* cached: "__metatable" key is nil */


#define TABLE_SHARED             (1u << 4u)  /* its parts may be other tables' too (luaH_share) */
#define TABLE_BORROWS            (1u << 5u)  /* ... and are not its own to free */
#define TABLE_WRITTEN            (1u << 6u)  /* frozen, and written to since */
#define TABLE_ROOTS_META         (1u << 7u)  /* the metatable of a frozen root on the outlets' list */


/* OpenSupCom: what stands before the first element of an array part. (A table
   with neither has luaO_noarray, which nothing writes to.) */
typedef struct ArrayHead {
  int size;  /* size of `array' */
  int n;  /* Lua 5.0 setn/getn side-size (-1 = unset) */
} ArrayHead;

extern const ArrayHead luaO_noarray[1];


/* OpenSupCom: 40 bytes, where stock Lua's would be 64. A game's state holds
   the better part of a million tables, half of them empty and few with an
   array. The collector keeps its lists of objects itself (lgc.c), so there is
   no `gclist' here, and the free position is a number (a hash part has at
   most 2^24 nodes). */
typedef struct Table {
  CommonHeader;
  lu_byte flags;  /* 1<<p means tagmethod(p) is not present */ 
  lu_byte lsizenode;  /* log2 of size of `node' array */
  unsigned int extra_flags : 8;  /* OpenSupCom: TABLE_* metadata flags */
  unsigned int firstfree : 24;  /* this position is free; all positions after it are full */
  struct Table *metatable;
  TObject *array;  /* array part, after its ArrayHead */
  Node *node;
} Table;

#define arrayhead(t)	(cast(ArrayHead *, cast(void *, (t)->array)) - 1)
#define sizearray(t)	(arrayhead(t)->size)
#define arraycount(t)	(arrayhead(t)->n)  /* (luaH_setcount sets it) */
#define hasarray(t)	(arrayhead(t) != luaO_noarray)

#ifdef __cplusplus
static_assert(sizeof(Table) == 40, "a table is five words");
static_assert(sizeof(ArrayHead) == sizeof(TObject), "an array part is all of 8-byte words");
#endif



/*
** `module' operation for hashing (size is always a power of 2)
*/
#define lmod(s,size) \
	check_exp((size&(size-1))==0, (cast(int, (s) & ((size)-1))))


#define twoto(x)	(1<<(x))
#define sizenode(t)	(twoto((t)->lsizenode))



extern const TObject luaO_nilobject;

int luaO_log2 (unsigned int x);
int luaO_int2fb (unsigned int x);
#define fb2int(x)	(((x) & 7) << ((x) >> 3))

int luaO_rawequalObj (const TObject *t1, const TObject *t2);
int luaO_str2d (const char *s, lua_Number *result);

const char *luaO_pushvfstring (lua_State *L, const char *fmt, va_list argp);
const char *luaO_pushfstring (lua_State *L, const char *fmt, ...);
void luaO_chunkid (char *out, const char *source, int len);


#endif
