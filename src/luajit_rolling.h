/*
** LuaJIT -- a Just-In-Time Compiler for Lua. https://luajit.org/
**
** Copyright (C) 2005-2026 Mike Pall. All rights reserved.
**
** Permission is hereby granted, free of charge, to any person obtaining
** a copy of this software and associated documentation files (the
** "Software"), to deal in the Software without restriction, including
** without limitation the rights to use, copy, modify, merge, publish,
** distribute, sublicense, and/or sell copies of the Software, and to
** permit persons to whom the Software is furnished to do so, subject to
** the following conditions:
**
** The above copyright notice and this permission notice shall be
** included in all copies or substantial portions of the Software.
**
** THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
** EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
** MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
** IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
** CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
** TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
** SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
**
** [ MIT license: https://www.opensource.org/licenses/mit-license.php ]
*/

#ifndef _LUAJIT_H
#define _LUAJIT_H

#include "lua.h"
#include <stdint.h>
#define STARVEJIT_DIRECT_LEAF 1
typedef enum SJDirectArgKind {
  SJ_DARG_NONE = 0,
  SJ_DARG_SELF_THIS,      /* Guard ud MT/len/optional tag, load non-NULL C++ this. */
  SJ_DARG_NUM,            /* Lua number -> double. */
  SJ_DARG_INT32,          /* Lua number -> int32_t (truncating). */
  SJ_DARG_BOOL,           /* Lua truthiness (nil/false -> 0, else 1) -> int32_t. */
  SJ_DARG_STRICT_BOOL,    /* Strict Lua boolean only (false->0, true->1). */
  SJ_DARG_STR_PTR,        /* Lua string -> NUL-terminated const char *. */
  SJ_DARG_STR_LEN,        /* Lua string -> uint32_t length. */
  SJ_DARG_STR_HASH,       /* Const Lua string -> record-time uint32_t hash. */
  SJ_DARG_NUM_OR_STRHASH, /* Const Lua string -> hash, OR number -> uint32_t. */
  SJ_DARG_OUT3_PTR,       /* Implicit double * scratch buffer (no Lua arg). */
  SJ_DARG_LUA_STATE,      /* Implicit lua_State * (from g->cur_L, no Lua arg). */
  SJ_DARG_OPT_STR_PTR,    /* Optional Lua string -> const char *, or nil/absent -> NULL. */
  SJ_DARG_TAB_PTR,        /* Lua table -> GCtab * (passed as void *). */
  SJ_DARG_OPT_UDATA_THIS, /* Optional Lua ud matching MT/len/tag -> C++ this, or nil/absent -> NULL. */
  SJ_DARG_OPT_TAB_PTR     /* Optional Lua table -> GCtab *, or nil/false/absent -> NULL. */
} SJDirectArgKind;

typedef enum SJDirectRetKind {
  SJ_DRET_VOID = 0,       /* Native int32_t: 0=ok (0 Lua res), <0=deopt pre-call. */
  SJ_DRET_NUM,            /* Native double (infallible, 1 Lua number res). */
  SJ_DRET_OPT_NUM,        /* Native int32_t: 1=num in out[0], 0=nil, <0=deopt. */
  SJ_DRET_BOOL,           /* Native int32_t: 1=true, 0=false, <0=deopt. */
  SJ_DRET_OPT_BOOL,       /* Native int32_t: 1=true, 0=false, 2=nil, <0=deopt. */
  SJ_DRET_NUM3,           /* Native int32_t: 0=ok (out[0..2]), <0=deopt. */
  SJ_DRET_UDATA,          /* Native void * (GCudata *): non-NULL=udata res, NULL=deopt. */
  SJ_DRET_NUM2,           /* Native int32_t: 0=ok (out[0..1]), <0=deopt. */
  SJ_DRET_TAB             /* Native void * (GCtab *): non-NULL=table res, NULL=deopt. */
} SJDirectRetKind;

#define SJ_DCALL_NOFPRCLOBBER 0x01u  /* Leaf uses GPRs only (zero XMM clobber). */
#define SJ_DCALL_PURE_READ    0x02u  /* No visible C state mutation. */
#define SJ_DCALL_NO_TAB_MUT   0x04u  /* Does not mutate/rehash any Lua table (e.g. net_* ctors). */

#define SJ_DIRECT_MAX_NATIVE_ARGS 10

typedef struct SJDirectCFuncDesc {
  lua_CFunction lua_cfunc;        /* Required: GCfuncC::f to match. */
  uint8_t match_uv0_lud;          /* 1: also require upvalue[0] == expected_uv0_lud. */
  void *expected_uv0_lud;         /* Expected lightuserdata in upvalue[0]. */
  void *native_fn;                /* Bare C function pointer (<= 10 native args). */
  uint8_t nlua_args;              /* Max/exact Lua arg count (0..8). */
  uint8_t nnative_args;           /* Native arg count (0..10). */
  uint8_t arg_kinds[SJ_DIRECT_MAX_NATIVE_ARGS];   /* SJDirectArgKind per native arg. */
  uint8_t arg_lua_pos[SJ_DIRECT_MAX_NATIVE_ARGS]; /* 0=auto, else 1-based Lua arg idx. */
  uint8_t ret_kind;               /* SJDirectRetKind. */
  uint32_t flags;                 /* SJ_DCALL_* bitmask. */
  const char *ud_mt_name;         /* Registry metatable key (required if SELF_THIS). */
  uint32_t min_ud_len;            /* Minimum GCudata::len in bytes. */
  uint16_t tag_ofs;               /* Optional immutable tag offset inside ud payload. */
  uint16_t this_ofs;              /* C++ this pointer offset inside ud payload. */
  void *expected_tag;             /* If non-NULL, guard *(void**)(payload+tag_ofs). */
  uint32_t (*str_hash_fn)(const char *s, size_t len); /* Record-time string hash. */
  uint8_t min_lua_args;           /* Min Lua arg count (0 = exact nlua_args). */
} SJDirectCFuncDesc;

LUA_API int starvejit_register_direct_cfunc(lua_State *L, const SJDirectCFuncDesc *desc);


#define LUAJIT_VERSION		"LuaJIT 2.1.ROLLING"
#define LUAJIT_VERSION_NUM	20199  /* Deprecated. */
#define LUAJIT_VERSION_SYM	luaJIT_version_2_1_ROLLING
#define LUAJIT_COPYRIGHT	"Copyright (C) 2005-2026 Mike Pall"
#define LUAJIT_URL		"https://luajit.org/"

/* Modes for luaJIT_setmode. */
#define LUAJIT_MODE_MASK	0x00ff

enum {
  LUAJIT_MODE_ENGINE,		/* Set mode for whole JIT engine. */
  LUAJIT_MODE_DEBUG,		/* Set debug mode (idx = level). */

  LUAJIT_MODE_FUNC,		/* Change mode for a function. */
  LUAJIT_MODE_ALLFUNC,		/* Recurse into subroutine protos. */
  LUAJIT_MODE_ALLSUBFUNC,	/* Change only the subroutines. */

  LUAJIT_MODE_TRACE,		/* Flush a compiled trace. */

  LUAJIT_MODE_WRAPCFUNC = 0x10,	/* Set wrapper mode for C function calls. */

  LUAJIT_MODE_MAX
};

/* Flags or'ed in to the mode. */
#define LUAJIT_MODE_OFF		0x0000	/* Turn feature off. */
#define LUAJIT_MODE_ON		0x0100	/* Turn feature on. */
#define LUAJIT_MODE_FLUSH	0x0200	/* Flush JIT-compiled code. */

/* LuaJIT public C API. */

/* Control the JIT engine. */
LUA_API int luaJIT_setmode(lua_State *L, int idx, int mode);

/* Low-overhead profiling API. */
typedef void (*luaJIT_profile_callback)(void *data, lua_State *L,
					int samples, int vmstate);
LUA_API void luaJIT_profile_start(lua_State *L, const char *mode,
				  luaJIT_profile_callback cb, void *data);
LUA_API void luaJIT_profile_stop(lua_State *L);
LUA_API const char *luaJIT_profile_dumpstack(lua_State *L, const char *fmt,
					     int depth, size_t *len);

/* Enforce (dynamic) linker error for version mismatches. Call from main. */
LUA_API void LUAJIT_VERSION_SYM(void);

#error "DO NOT USE luajit_rolling.h -- only include build-generated luajit.h"
#endif
