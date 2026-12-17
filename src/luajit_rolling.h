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

#include <stdint.h>
#include "lua.h"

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

/* StarveJIT DST compatibility helpers (Klei Lua 5.1 C API extensions). */
#define STARVEJIT_HAS_TNEW_PRESIZE 1
#define STARVEJIT_HAS_RODATA_RANGE 1
LUA_API void starvejit_setfuncsource(lua_State *L, int idx, const char *name);
LUA_API const char *starvejit_getfuncsource(lua_State *L, int idx);
LUA_API void starvejit_set_prng_hooks(void (*seed_fn)(unsigned int),
                                      unsigned int (*rand_fn)(void),
                                      double rand_max);
LUA_API void starvejit_gc_set_auto(lua_State *L, int enabled);
LUA_API int starvejit_gc_get_auto(lua_State *L);
LUA_API int starvejit_gc_step_budget(lua_State *L, float budget_sec);
LUA_API int starvejit_gc_update_collect_guard(lua_State *L, float budget_sec);
LUA_API void starvejit_set_tnew_presize(lua_State *L, int enabled);
LUA_API void starvejit_set_rodata_range(lua_State *L, uintptr_t base, size_t size);

/* StarveJIT per-frame JIT compile budget & frame-elapsed clock. */
#define STARVEJIT_HAS_JIT_FRAME_BUDGET 1
LUA_API void starvejit_jit_frame_reset(lua_State *L);
LUA_API uint64_t starvejit_frame_elapsed_ns(lua_State *L);

/* StarveJIT generic table batch/probe C API helpers. */
#define STARVEJIT_HAS_TABLE_HELPERS 1
#define STARVEJIT_HAS_CHILD_FIELD_EX 1
LUA_API void starvejit_table_gather_ints(lua_State *L, int src_idx,
                                         const uint32_t *keys, int n);
LUA_API int starvejit_has_child_field(lua_State *L, int map_idx,
                                      uint32_t key, const char *field,
                                      const char *child_table);
LUA_API int starvejit_has_child_field_ex(lua_State *L, int map_idx,
                                         uint32_t key, const char *field,
                                         const char *child_table,
                                         int prop_index_fn_idx,
                                         const char *prop_store_key);

#define STARVEJIT_HAS_ENTITY_SKIP_PROBES 1
#define STARVEJIT_HAS_UDATA_HELPERS 1
#define STARVEJIT_HAS_R12_TABLE_HELPERS 1
LUA_API int starvejit_table_has_any_nonzero_field(lua_State *L, int map_idx,
                                                  uint32_t key,
                                                  const char *const *fields,
                                                  int nfields);
LUA_API int starvejit_table_subtable_empty(lua_State *L, int map_idx,
                                           uint32_t key,
                                           const char *subtable_field);
LUA_API int starvejit_table_nested_has_key(lua_State *L, int map_idx,
                                           uint32_t key,
                                           const char *subtable_field,
                                           const char *nested_key);
LUA_API void *starvejit_newuserdata_mt_nothrow(lua_State *L, size_t sz,
                                               int mt_ref, void **payload_out);
LUA_API void *starvejit_newuserdata_mt_push(lua_State *L, size_t sz, int mt_ref);
#define SJ_COMP_MT_SAFE   1u
#define SJ_COMP_MT_UNSAFE 2u
#define SJ_COMP_MT_PROP   3u
LUA_API int starvejit_check_components_no_field(lua_State *L, int ents_idx,
                                                uint32_t guid,
                                                const char *field_name,
                                                size_t field_len,
                                                const void *class_idx_fn,
                                                const void **mt_ptrs,
                                                uint8_t *mt_states,
                                                uint32_t mt_mask);
LUA_API int starvejit_filter_dirty_events(lua_State *L, int ents_idx,
                                          uint32_t guid, int sg_brain_ok,
                                          const void *stock_sg_mt,
                                          const void *stock_sg_islist_fn,
                                          const void *stock_brain_push_fn,
                                          const void **brain_mt_cache,
                                          uint8_t *brain_mt_state,
                                          uint32_t brain_mt_mask,
                                          const char *const *ev_ptrs,
                                          const uint32_t *ev_lens,
                                          size_t ev_count,
                                          uint8_t *skip_mask);
#define STARVEJIT_HAS_R6_VM_HELPERS 1
LUA_API int starvejit_filter_dirty_events_ex(lua_State *L, int ents_idx,
                                             uint32_t guid, int sg_brain_ok,
                                             const void *stock_sg_mt,
                                             const void *stock_sg_islist_fn,
                                             const void *stock_brain_push_fn,
                                             const void **brain_mt_cache,
                                             uint8_t *brain_mt_state,
                                             uint32_t brain_mt_mask,
                                             const char *const *ev_ptrs,
                                             const uint32_t *ev_lens,
                                             size_t ev_count,
                                             uint8_t *skip_mask,
                                             const void *expected_es_mt);
LUA_API const void *starvejit_find_interned_str_pin(lua_State *L,
                                                    const char *str,
                                                    size_t len);
LUA_API int starvejit_read_dense_u16_array(lua_State *L, int idx,
                                           uint16_t *out, int max_n);
LUA_API int starvejit_read_dense_u16_table(void *tab_ptr,
                                           uint16_t *out, int max_n);

/* StarveJIT host-registered direct-to-native C++ JIT intrinsic bridge. */
#define STARVEJIT_HAS_DIRECT_CFUNC 1
#define STARVEJIT_HAS_DIRECT_CFUNC_R12 1
#define STARVEJIT_HAS_R28_BRIDGE_HELPERS 1
#define STARVEJIT_HAS_R32_BRIDGE_HELPERS 1
#define STARVEJIT_HAS_DIRECT_TAB_RET 1

LUA_API int starvejit_tab_can_setstr_norehash(void *tab_ptr, void *str_ptr);
LUA_API int starvejit_tab_setstr_udata_norehash(lua_State *L, void *tab_ptr,
                                                void *str_ptr, void *ud_ptr);
LUA_API int starvejit_tab_setstr_udata_nothrow(lua_State *L, void *tab_ptr,
                                               void *str_ptr, void *ud_ptr);
LUA_API void *starvejit_tab_new_1kv_nothrow(lua_State *L, void *str_ptr,
                                            void *ud_ptr);
LUA_API void *starvejit_tab_new_array_nothrow(lua_State *L, uint32_t narray);
LUA_API int starvejit_tab_can_setint_norehash(void *tab_ptr, int32_t k);
LUA_API int starvejit_tab_setint_tab_norehash(lua_State *L, void *tab_ptr,
                                              int32_t k, void *val_tab_ptr);
LUA_API size_t starvejit_prefault_reserve(lua_State *L, size_t target_bytes);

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

/* Legacy ABI only. No Lua methods are replaced. Both calls return 0. */
LUA_API int starvejit_install_dst_core_fast(lua_State *L);
LUA_API int starvejit_is_dst_core_fast_fn(lua_State *L, int idx);

/* StarveJIT Advanced Profiler (SJProf) C API for engine integration. */
LUA_API void starvejit_profiler_set_static_range(uintptr_t base, size_t size);
LUA_API void starvejit_profiler_set_host_info(const char *proc_name,
                                              uintptr_t exe_base);
LUA_API void starvejit_profiler_zone_push(const char *name, const char *file,
                                          int line, unsigned char cat);
LUA_API void starvejit_profiler_zone_pop(void);
LUA_API void starvejit_profiler_lua_enter(lua_State *L);
LUA_API void starvejit_profiler_lua_leave(lua_State *L);

/* StarveJIT crash-reporter runtime telemetry snapshot C API (cold-path only). */
#define SJ_MAX_CODE_RANGES 64

typedef struct SJCodeRange {
  uint64_t base;
  uint64_t size;
  uint32_t kind;   /* 1=trace_mcode, 2=mjit_arena, 3=estub, 4=trampoline */
  uint32_t pad;
} SJCodeRange;

typedef struct SJRuntimeSnapshot {
  uint64_t gc_total_bytes;
  uint64_t mcode_total_bytes;
  uint64_t mcode_free_bytes;
  uint64_t traces_compiled;
  uint64_t traces_aborted;
  uint64_t traces_flushed;
  uint32_t live_traces;
  uint32_t jit_flags;
  uint32_t mjit_enabled;
  uint32_t mjit_active;
  uint64_t mjit_compiled_funcs;
  uint64_t mjit_failed_funcs;
  uint64_t mjit_mcode_bytes;
  uint64_t mjit_arenas;
  uint32_t last_trace_no;
  uint32_t last_abort_code;
  char     last_trace_loc[128];
  uint32_t num_code_ranges;
  uint32_t pad;
  SJCodeRange code_ranges[SJ_MAX_CODE_RANGES];
} SJRuntimeSnapshot;

/* A zero size retires a previously announced range at this base. */
typedef void (*SJCodeRangeHook)(uint64_t base, uint64_t size, uint32_t kind);
LUA_API void starvejit_set_code_range_hook(SJCodeRangeHook cb);
LUA_API int starvejit_get_runtime_snapshot(lua_State *L, SJRuntimeSnapshot *out);

/* Crash-safe, lock-free, read-only JIT trace lookup by mcode PC (zero alloc). */
#define STARVEJIT_HAS_FIND_TRACE_BY_PC 1
LUA_API int luaSJ_find_trace_by_pc(lua_State *L, uintptr_t pc,
                                   uint32_t *traceno,
                                   char *loc_buf, size_t loc_sz);

/* Lock-free check: returns 1 if a JIT trace is active (jit_base != NULL). */
#define STARVEJIT_HAS_IN_JIT 1
LUA_API int luaSJ_in_jit(lua_State *L);

/* Cold-path diagnostic hook fired once on unexpected Direct-Bridge C-API re-entry. */
#define STARVEJIT_HAS_DIRECT_REENTRY_CB 1
typedef void (*SJDirectReentryCB)(lua_State *L, void *retaddr);
LUA_API void starvejit_set_direct_reentry_cb(lua_State *L, SJDirectReentryCB cb);

/* Gate FFI numeric literal suffixes (1LL/1ULL/1i) to plugin chunk imports only. */
#define STARVEJIT_HAS_FFI_LEX_ALLOW 1
LUA_API int starvejit_set_ffi_lex_allow(lua_State *L, int allow);

/* Reject precompiled (\x1b) bytecode chunks identically to Klei DST. */
#define STARVEJIT_HAS_DISALLOW_BYTECODE 1
LUA_API void starvejit_set_disallow_bytecode(lua_State *L, int enabled);
LUA_API int starvejit_get_disallow_bytecode(lua_State *L);

/* Match Win64 DST's MSVCR90.dll strtod() rounding on decimal float literals. */
#define STARVEJIT_HAS_MSVCR90_STRTOD 1
LUA_API void starvejit_set_msvcr90_strtod(lua_State *L, int enabled);
LUA_API int starvejit_get_msvcr90_strtod(lua_State *L);

#error "DO NOT USE luajit_rolling.h -- only include build-generated luajit.h"
#endif
