/*
** StarveJIT Tier-1 Baseline Method JIT (x64 SysV & Win64, LJ_GC64).
** Single-pass bytecode-to-x64 compiler with Inline Caches, direct native
** Lua-to-Lua calls, diamond control-flow merge, and Tier-2 Tracing JIT OSR.
*/

#ifndef _LJ_MJIT_H
#define _LJ_MJIT_H

#include "lj_obj.h"

#if defined(STARVEJIT) && LJ_TARGET_X64 && LJ_GC64 && !LJ_DUALNUM
#define SJ_HAS_MJIT	1
#else
#define SJ_HAS_MJIT	0
#endif

/* Per-prototype Tier-1 flags (GCproto.sj_mjit_flags). */
#define SJ_MJIT_F_COMPILED	0x0001u
#define SJ_MJIT_F_FAILED	0x0002u
#define SJ_MJIT_F_DISABLED	0x0004u
#define SJ_MJIT_F_NO_COMPILE	(SJ_MJIT_F_COMPILED | SJ_MJIT_F_FAILED | SJ_MJIT_F_DISABLED)
#define SJ_MJIT_F_PROP_CHECKED	0x0010u	/* Checked for property-proxy metamethod pattern. */
#define SJ_MJIT_F_PROP_INDEX	0x0020u	/* Generic property-proxy __index(t, k). */
#define SJ_MJIT_F_PROP_NEWINDEX	0x0040u	/* Generic property-proxy __newindex(t, k, v). */
#define SJ_MJIT_F_BRIDGE_ME	0x0080u	/* Callee hit Tier-2 NYI -> bridge via Tier-1. */
#define SJ_MJIT_F_NO_BRIDGE	0x0100u	/* Blacklisted from Tier-2 -> Tier-1 bridge. */
#define SJ_MJIT_F_LOOP_TRIED	0x0200u	/* Loop root trace attempted on this proto. */
#define SJ_MJIT_F_HAS_LOOP	0x0400u	/* Proto contains a loop bytecode. */
#define SJ_MJIT_F_NO_T2_FUNC	0x0800u	/* Demoted from BC_JFUNCF due to dead-exit thrash. */
#define SJ_MJIT_F_DEEP_CHK	0x1000u	/* Checked bytecode for framedepth >= 2 bridge safety. */
#define SJ_MJIT_F_DEEP_SAFE	0x2000u	/* Proven call-free & metamethod/error-free leaf proto. */

/* Inline Cache entry for BC_TGETS / BC_GGET / BC_TSETS / BC_GSET (32 bytes).
** Note on mt safety: mt is ONLY compared for pointer identity against the live
** t->metatable (NEVER dereferenced directly), and every fast-path hit validates
** live SJ_TAB_SELFIDX_BIT, live hmask == mt_hmask (bounding mt_node_ofs), live
** node->key == str, and live node->val != nil — making it 100% UAF/ABA-safe. */
typedef struct SJMjitIC {
  uint32_t hmask;	/* Cached t->hmask for direct field hit. */
  uint32_t node_ofs;	/* Cached byte offset into t->node (idx * sizeof(Node)). */
  uint64_t epoch;	/* Reserved / optional epoch slot. */
  GCtab   *mt;		/* Expected live t->metatable (compared, NEVER dereferenced!). */
  uint32_t mt_hmask;	/* Cached mt->hmask for self-indexing __index method lookup. */
  uint32_t mt_node_ofs;	/* Cached byte offset into mt->node (bit 0 = 2-hop flag). */
} SJMjitIC;

/* Monomorphic BC_GGET Inline Cache entry (24 bytes, 100% UAF-proof without GC epoch!). */
typedef struct SJMjitGGetIC {
  GCtab   *env;		/* Expected live fn->l.env (compared, NEVER dereferenced!). */
  Node    *node_base;	/* Expected live env->node (compared against live env->node!). */
  uint32_t hmask;	/* Expected live env->hmask. */
  uint32_t node_ofs;	/* Byte offset into live env->node. */
} SJMjitGGetIC;

/* Direct-Bridge per-site BC_CALL inline cache entry (UAF-proof via GC epoch + direct_count). */
typedef struct SJMjitCallIC {
  lua_CFunction cfunc;		/* Expected fn->c.f (static text ptr, GC-safe). */
  const void *native_fn;	/* Cached de->native_fn. */
  uint32_t (*str_hash_fn)(const char *s, size_t len); /* Cached de->str_hash_fn. */
  GCtab *exp_mt;		/* Expected self->metatable (valid iff epoch == sj_mjit_gc_epoch). */
  void *expected_tag;		/* Cached de->expected_tag (or NULL). */
  uint64_t mt_key, mt_value; /* Tagged values. Recheck both in live node array. */
  uint32_t mt_hmask, mt_offset;
  uint64_t expected_uv0_tv;	/* Expected fn->c.upvalue[0].u64 if match_uv0_lud, else 0. */
  uint64_t epoch;		/* Cached g->sj_mjit_gc_epoch. */
  uint32_t direct_count;	/* Cached g->sj_direct_count. */
  uint32_t min_ud_len;		/* Cached de->min_ud_len. */
  uint16_t tag_ofs;		/* Cached de->tag_ofs. */
  uint16_t this_ofs;		/* Cached de->this_ofs. */
  uint8_t arg_sig;		/* 0=uninit/unsupported, 1..10=pure-x64 arg marshalling sig. */
  uint8_t ret_kind;		/* Cached de->ret_kind (SJ_DRET_*). */
  uint8_t min_lua_args;		/* Effective min args required for arg_sig. */
  uint8_t max_lua_args;		/* Cached de->nlua_args. */
} SJMjitCallIC;

/* Statistics exposed for diagnostics / benchmarks. */
typedef struct SJMjitStats {
  uint64_t compiled_funcs;
  uint64_t failed_funcs;
  uint64_t mcode_bytes;
  uint64_t compile_ns;
  uint64_t arenas_alloc;
} SJMjitStats;

#if SJ_HAS_MJIT

/* Lifecycle & compilation API. */
LJ_FUNC void lj_mjit_initstate(global_State *g);
LJ_FUNC void lj_mjit_freestate(global_State *g);
LJ_FUNCA void * LJ_FASTCALL lj_mjit_compile(lua_State *L, GCproto *pt);
LJ_FUNC void lj_mjit_freeproto(global_State *g, GCproto *pt);
LJ_FUNC void lj_mjit_flushproto(global_State *g, GCproto *pt, int disable);
struct SJCodeRange;
LJ_FUNC void lj_mjit_flushall(global_State *g);
LJ_FUNC void lj_mjit_getstats(global_State *g, SJMjitStats *out);
LJ_FUNC uint32_t lj_mjit_get_ranges(global_State *g, struct SJCodeRange *out, uint32_t max_ranges);

#else

#define lj_mjit_initstate(g)		UNUSED(g)
#define lj_mjit_freestate(g)		UNUSED(g)
#define lj_mjit_freeproto(g, pt)	do { UNUSED(g); UNUSED(pt); } while (0)
#define lj_mjit_flushproto(g, pt, d)	do { UNUSED(g); UNUSED(pt); UNUSED(d); } while (0)
#define lj_mjit_flushall(g)		UNUSED(g)

#endif

#endif
