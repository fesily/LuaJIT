/*
** Lazy basic block versioning.
** See Copyright Notice in luajit.h
*/

#ifndef _LJ_BBV_H
#define _LJ_BBV_H

#include "lj_obj.h"

#if LJ_HASBBV
#include "lj_jit.h"

#define BBV_ROOTS	256	/* Direct-mapped VM entry cache. */
#define BBV_PROTOS	128	/* Weak prototype hash table. */
#define BBV_MAXVERSIONS	16
#define BBV_DEFAULTVERSIONS 4
#define BBV_TIERWARM	8	/* Default threshold before first-tier code. */
#define BBV_MAXINS	32	/* Also bounds hook latency. */
/* Volatile FP registers after the scratch registers. Win64 preserves
** xmm6..xmm15, AArch64 preserves the low halves of v8..v15. */
#if LJ_TARGET_ARM64
#define BBV_NFP		16
#elif LJ_ABI_WIN
#define BBV_NFP		3
#else
#define BBV_NFP		13
#endif
/* Cache tagged integer values in unused volatile GPRs. The Win64
** convention reserves rdi and rsi as VM registers. */
#if LJ_DUALNUM && LJ_TARGET_ARM64
#define BBV_NGP		8	/* x0..x7 */
#elif LJ_DUALNUM && LJ_TARGET_X64 && !LJ_ABI_WIN
#define BBV_NGP		2	/* rsi and rdi */
#else
#define BBV_NGP		0
#endif
#define BBV_NREG	(BBV_NFP+BBV_NGP)
#define BBV_ALLREG	((1u << BBV_NREG)-1)
#if BBV_NREG > 16
typedef uint32_t BBVRegSet;
#else
typedef uint16_t BBVRegSet;
#endif

#define BBV_SHORT_LIMIT	32	/* Repeated short exits before cooling a root. */
#define BBV_COOLDOWN	512	/* Interpreter probes before retrying it. */
#define BBV_OFS(t, f)	((int)offsetof(t, f))  /* DynASM expects int offsets. */

/* Tag numbers follow the inverted TValue tags. */
enum {
  BBV_NUM = ~LJ_TNUMX, BBV_INT, BBV_ANY, BBV_UNSEEN
};

typedef struct BBVVersion BBVVersion;
typedef struct BBVProto BBVProto;
typedef struct BBVIRIns BBVIRIns;

/* The VM reads the first two fields of a link, also used in the root cache. */
typedef struct BBVRoot {
  const BCIns *pc;
  MCode *target;
} BBVRoot;

typedef struct BBVLink {
  BBVRoot dest;
  BBVVersion *from;	/* NULL for a return with no preserved facts. */
  MCode *fallback;	/* Target following a deferred writeback, if any. */
} BBVLink;

struct BBVVersion {
  BBVVersion *next;
  MCode *entry;			/* Checks the input context. */
  MCode *body;			/* Entry when all checks are implied. */
  MCode *fast;			/* Context and cached registers match. */
  BBVLink miss;			/* Try the next version, or specialize. */
  BBVLink edge[2];		/* Resolved lazily, independently. */
  uint64_t hits;
  uint32_t size;
  BBVRegSet regin, regout;	/* Physical register masks. */
  uint16_t carried;		/* Carried facts for the first 16 slots. */
  BBVRegSet loopregs;		/* Dirty registers on a native self-edge. */
  BBVRegSet accept, pending;	/* Dirty register masks on linked edges. */
  uint8_t slots[BBV_NREG];	/* Register to stack slot, or NO_REG. */
  uint8_t nins, nguard, generic, self;
  uint8_t ncarry, nreg, nsnap, nelide, nkreg;
  uint8_t nloadcheck, nreuse, ngp;
  uint8_t deferred;		/* Successor needs a newly produced value. */
  uint8_t *in;			/* Constraints on live-in slots only. */
  uint8_t *out;			/* Facts common to all successor edges. */
  BBVIRIns *ir;			/* Optional copy for inspection. */
};

typedef struct BBVStats {
  uint64_t compiled, executed, entries, misses, exits, fallbacks;
  uint64_t links, direct, reglinks, returns, deferred, generic, failures;
  uint64_t backoffs, evictions, tailcalls;
  uint64_t irins, elided, snapshots, loopregs, carried;
  uint64_t hoisted, forwarded;
  uint64_t loadchecks, reused;
  uint64_t handoffs, promotions, sideprobes, tracejoins;
  size_t bytes, mapped, metadata;
  uint32_t blocks, versions, protos;
} BBVStats;

typedef struct BBVState {
  BBVRoot root[BBV_ROOTS];
  uint8_t shortexit[BBV_ROOTS];
  uint16_t warm[BBV_ROOTS];	/* Never overwrite Trace's hotcount/penalty. */
  const BCIns *origin;
  uint64_t entered;
  BBVProto *proto[BBV_PROTOS];
  BBVProto *hand;	/* Clock hand over the prototypes with code. */
  BBVLink *ret;		/* Last native call site, keyed by its Lua return PC. */
  BBVStats stats;
  int32_t hotloop;	/* -1 inherits jit.opt.hotloop. */
  uint16_t tierwarm;	/* Separate warmup, independent of trace penalties. */
  uint8_t maxversions;
  uint8_t keepir;		/* Retain IR for subsequently compiled versions. */
  uint8_t oom;
  struct dasm_State *D;
  global_State *g;
} BBVState;

LJ_FUNC int lj_bbv_init(lua_State *L);
LJ_FUNC void lj_bbv_initwarm(jit_State *J);
LJ_FUNC int lj_bbv_canside(const jit_State *J, const BCIns *pc);
LJ_FUNC void lj_bbv_traceroot(jit_State *J, GCproto *pt, const BCIns *pc);
LJ_FUNC void lj_bbv_flushproto(global_State *g, GCproto *pt);
LJ_FUNC void lj_bbv_flushall(jit_State *J);
LJ_FUNC void lj_bbv_reclaim(jit_State *J, size_t need);
LJ_FUNC void lj_bbv_free(jit_State *J);
LJ_FUNC const BBVVersion *lj_bbv_versions(jit_State *J, GCproto *pt, BCPos pc);
LJ_FUNCA MCode *lj_bbv_resolve(lua_State *L, const BCIns *pc, BBVLink *link);

#else

#define lj_bbv_flushproto(g, pt)	((void)0)
#define lj_bbv_traceroot(J, pt, pc)	((void)0)
#define lj_bbv_flushall(J)		((void)0)
#define lj_bbv_free(J)			((void)0)

#endif
#endif
