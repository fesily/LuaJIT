/*
** Fast function call recorder.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_FFRECORD_H
#define _LJ_FFRECORD_H

#include "lj_obj.h"
#include "lj_jit.h"

#ifdef STARVEJIT
#define SJ_DIRECT_HTSIZE	512u
#define SJ_DIRECT_MT_MAX	64u

typedef struct SJDirectEntry {
  lua_CFunction lua_cfunc;
  void *expected_uv0_lud;
  void *native_fn;
  void *expected_tag;
  uint32_t (*str_hash_fn)(const char *s, size_t len);
  uint32_t generation;  /* Replacing a registration invalidates recorded calls. */
  uint32_t flags;
  uint32_t min_ud_len;
  uint16_t tag_ofs;
  uint16_t this_ofs;
  uint8_t match_uv0_lud;
  uint8_t nlua_args;
  uint8_t min_lua_args;
  uint8_t nnative_args;
  uint8_t ret_kind;
  uint8_t arg_kinds[10];
  uint8_t arg_lua_idx[10];
  uint8_t ud_mt_len;
  char ud_mt_name[SJ_DIRECT_MT_MAX];
} SJDirectEntry;

LJ_FUNC const SJDirectEntry *sj_direct_lookup(global_State *g, GCfunc *fn);
LJ_FUNC void sj_direct_free(global_State *g);
#endif

#if LJ_HASJIT
/* Data used by handlers to record a fast function. */
typedef struct RecordFFData {
  TValue *argv;		/* Runtime argument values. */
  ptrdiff_t nres;	/* Number of returned results (defaults to 1). */
  uint32_t data;	/* Per-ffid auxiliary data (opcode, literal etc.). */
} RecordFFData;

LJ_FUNC int32_t lj_ffrecord_select_mode(jit_State *J, TRef tr, TValue *tv);
LJ_FUNC void lj_ffrecord_func(jit_State *J);
#ifdef STARVEJIT
#if LJ_64
typedef uint64_t SJCcallArgSig;
#else
typedef uint32_t SJCcallArgSig;
#endif
#define SJ_CCALL_MAX_INLINE	32
typedef struct SJCCallInlineFrame {
  GCfunc *fn;
  GCproto *pt;
  const BCIns *retpc;
  uint8_t baseslot;
  uint8_t tc_cnt;
} SJCCallInlineFrame;

LJ_FUNC int32_t sj_jit_ccall(lua_State *L, GCfunc *fn, uint32_t meta, uint32_t type_sig, SJCcallArgSig arg_sig);
LJ_FUNC void sj_ccall_blacklist(lua_State *L, GCfunc *fn);
LJ_FUNC void sj_ccall_mark_no_bridge_chain(global_State *g);
LJ_FUNC void sj_ccall_abort_cleanup(global_State *g);
LJ_FUNC int sj_ccall_is_synthetic_cframe(lua_State *L, cTValue *frame);
LJ_FUNC int sj_ccall_nth_synthetic_cframe(lua_State *L, int idx, cTValue **out_frame);
LJ_FUNC int sj_ccall_find_synthetic_index(lua_State *L, cTValue *frame);
LJ_FUNC int sj_ccall_recover_frames(lua_State *L, cTValue *syn_frame,
                                    SJCCallInlineFrame *out, int max_out);
LJ_FUNC void lj_ffrecord_post_ccall(jit_State *J);
LJ_FUNC int lj_ffrecord_mjitcall(jit_State *J);
#endif
#elif defined(STARVEJIT)
#define sj_ccall_mark_no_bridge_chain(g)	UNUSED(g)
#define sj_ccall_is_synthetic_cframe(L, f)	(UNUSED(L), UNUSED(f), 0)
#endif

#endif
