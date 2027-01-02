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
#define BBV_SHORT_LIMIT	32	/* Repeated short exits before cooling a root. */
#define BBV_COOLDOWN	512	/* Interpreter probes before retrying it. */
#define BBV_OFS(t, f)	((int)offsetof(t, f))  /* DynASM expects int offsets. */

/* Tag numbers follow the inverted TValue tags. */
enum {
  BBV_NUM = ~LJ_TNUMX, BBV_INT, BBV_ANY, BBV_UNSEEN
};

typedef struct BBVVersion BBVVersion;
typedef struct BBVProto BBVProto;

/* The VM reads the first two fields of a link, also used in the root cache. */
typedef struct BBVRoot {
  const BCIns *pc;
  MCode *target;
} BBVRoot;

typedef struct BBVLink {
  BBVRoot dest;
  BBVVersion *from;	/* NULL for a return with no preserved facts. */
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
  uint16_t regin, regout;	/* Numeric slots cached in FP registers. */
  uint16_t carried;		/* Numeric facts carried across the block. */
  uint8_t nins, nguard, generic, self;
  uint8_t deferred;		/* Successor needs a newly produced value. */
  uint8_t *in;			/* Constraints on live-in slots only. */
  uint8_t *out;			/* Facts common to all successor edges. */
};

typedef struct BBVStats {
  uint64_t compiled, executed, entries, misses, exits, fallbacks;
  uint64_t links, direct, reglinks, returns, deferred, generic, failures;
  uint64_t backoffs, evictions, tailcalls;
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
  uint8_t maxversions;
  uint8_t oom;
  struct dasm_State *D;
  global_State *g;
} BBVState;

LJ_FUNC int lj_bbv_init(lua_State *L);
LJ_FUNC void lj_bbv_flushproto(global_State *g, GCproto *pt);
LJ_FUNC void lj_bbv_flushall(jit_State *J);
LJ_FUNC void lj_bbv_reclaim(jit_State *J, size_t need);
LJ_FUNC void lj_bbv_free(jit_State *J);
LJ_FUNC const BBVVersion *lj_bbv_versions(jit_State *J, GCproto *pt, BCPos pc);
LJ_FUNCA MCode *lj_bbv_resolve(lua_State *L, const BCIns *pc, BBVLink *link);

#else

#define lj_bbv_flushproto(g, pt)	((void)0)
#define lj_bbv_flushall(J)		((void)0)
#define lj_bbv_free(J)			((void)0)

#endif
#endif
