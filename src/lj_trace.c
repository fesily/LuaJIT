/*
** Trace management.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_trace_c
#define LUA_CORE

#include "lj_obj.h"

#if LJ_HASJIT

#include "lj_gc.h"
#include "lj_err.h"
#include "lj_debug.h"
#include "lj_str.h"
#include "lj_frame.h"
#include "lj_state.h"
#include "lj_bc.h"
#include "lj_ir.h"
#include "lj_jit.h"
#include "lj_iropt.h"
#include "lj_mcode.h"
#include "lj_trace.h"
#include "lj_snap.h"
#include "lj_gdbjit.h"
#include "lj_record.h"
#include "lj_asm.h"
#include "lj_dispatch.h"
#include "lj_vm.h"
#include "lj_vmevent.h"
#include "lj_target.h"
#include "lj_prng.h"
#ifdef STARVEJIT
#include "lj_mjit.h"
#include "sj_profiler.h"
#include <stdio.h>
#endif
#include <stdlib.h>

#ifdef SJ_VERIFIER
#include "sj_ir_verify.h"
#endif

/* -- Error handling ------------------------------------------------------ */

/* Synchronous abort with error message. */
void lj_trace_err(jit_State *J, TraceError e)
{
  setnilV(&J->errinfo);  /* No error info. */
  setintV(J->L->top++, (int32_t)e);
  lj_err_throw(J->L, LUA_ERRRUN);
}

/* Synchronous abort with error message and error info. */
void lj_trace_err_info(jit_State *J, TraceError e)
{
  setintV(J->L->top++, (int32_t)e);
  lj_err_throw(J->L, LUA_ERRRUN);
}

/* -- Trace management ---------------------------------------------------- */

/* The current trace is first assembled in J->cur. The variable length
** arrays point to shared, growable buffers (J->irbuf etc.). When trace
** recording ends successfully, the current trace and its data structures
** are copied to a new (compact) GCtrace object.
*/

/* Find a free trace number. */
static TraceNo trace_findfree(jit_State *J)
{
  MSize osz, lim;
  if (J->freetrace == 0)
    J->freetrace = 1;
  for (; J->freetrace < J->sizetrace; J->freetrace++)
    if (traceref(J, J->freetrace) == NULL)
      return J->freetrace++;
  /* Need to grow trace array. */
  lim = (MSize)J->param[JIT_P_maxtrace] + 1;
  if (lim < 2) lim = 2; else if (lim > 65535) lim = 65535;
  osz = J->sizetrace;
  if (osz >= lim)
    return 0;  /* Too many traces. */
  lj_mem_growvec(J->L, J->trace, J->sizetrace, lim, GCRef);
  for (; osz < J->sizetrace; osz++)
    setgcrefnull(J->trace[osz]);
  return J->freetrace;
}

#define TRACE_APPENDVEC(field, szfield, tp) \
  T->field = (tp *)p; \
  memcpy(p, J->cur.field, J->cur.szfield*sizeof(tp)); \
  p += J->cur.szfield*sizeof(tp);

#ifdef LUAJIT_USE_PERFTOOLS
/*
** Create symbol table of JIT-compiled code. For use with Linux perf tools.
** Example usage:
**   perf record -f -e cycles luajit test.lua
**   perf report -s symbol
**   rm perf.data /tmp/perf-*.map
*/
#include <stdio.h>
#include <unistd.h>

static void perftools_addtrace(GCtrace *T)
{
  static FILE *fp;
  GCproto *pt = &gcref(T->startpt)->pt;
  const BCIns *startpc = mref(T->startpc, const BCIns);
  const char *name = proto_chunknamestr(pt);
  BCLine lineno;
  if (name[0] == '@' || name[0] == '=')
    name++;
  else
    name = "(string)";
  lj_assertX(startpc >= proto_bc(pt) && startpc < proto_bc(pt) + pt->sizebc,
	     "trace PC out of range");
  lineno = lj_debug_line(pt, proto_bcpos(pt, startpc));
  if (!fp) {
    char fname[40];
    sprintf(fname, "/tmp/perf-%d.map", getpid());
    if (!(fp = fopen(fname, "w"))) return;
    setlinebuf(fp);
  }
  fprintf(fp, "%lx %x TRACE_%d::%s:%u\n",
	  (long)T->mcode, T->szmcode, T->traceno, name, lineno);
}
#endif

/* Allocate space for copy of T. */
GCtrace * LJ_FASTCALL lj_trace_alloc(lua_State *L, GCtrace *T)
{
  size_t sztr = ((sizeof(GCtrace)+7)&~7);
  size_t szins = (T->nins-T->nk)*sizeof(IRIns);
  size_t sz = sztr + szins +
	      T->nsnap*sizeof(SnapShot) +
	      T->nsnapmap*sizeof(SnapEntry)
#ifdef STARVEJIT
	      + T->sj_tc_ovf_len*sizeof(SJSnapTcOvf)
#endif
	      ;
  GCtrace *T2 = lj_mem_newt_t(L, (MSize)sz, GCtrace, SJ_PROF_ALLOC_TRACE);
  char *p = (char *)T2 + sztr;
  T2->gct = ~LJ_TTRACE;
  T2->marked = 0;
  T2->traceno = 0;
  T2->ir = (IRIns *)p - T->nk;
  T2->nins = T->nins;
  T2->nk = T->nk;
  T2->nsnap = T->nsnap;
  T2->nsnapmap = T->nsnapmap;
  T2->sj_pic = NULL;
  T2->mcode = NULL;
  T2->szmcode = 0;
#ifdef STARVEJIT
  T2->sj_mcode_alloc_sz = 0;
  T2->sj_mcode_kbot = NULL;
  T2->sj_mcode_kbot_sz = 0;
  T2->sj_tc_ovf = NULL;
  T2->sj_tc_ovf_len = T->sj_tc_ovf_len;
#endif
  memcpy(p, T->ir + T->nk, szins);
  return T2;
}

/* Save current trace by copying and compacting it. */
static void trace_save(jit_State *J, GCtrace *T)
{
  size_t sztr = ((sizeof(GCtrace)+7)&~7);
  size_t szins = (J->cur.nins-J->cur.nk)*sizeof(IRIns);
  char *p = (char *)T + sztr;
  memcpy(T, &J->cur, sizeof(GCtrace));
  setgcrefr(T->nextgc, J2G(J)->gc.root);
  setgcrefp(J2G(J)->gc.root, T);
  newwhite(J2G(J), T);
  T->gct = ~LJ_TTRACE;
  T->ir = (IRIns *)p - J->cur.nk;  /* The IR has already been copied above. */
#if LJ_ABI_PAUTH
  T->mcauth = lj_ptr_sign((ASMFunction)T->mcode, T);
#endif
  p += szins;
  TRACE_APPENDVEC(snap, nsnap, SnapShot)
  TRACE_APPENDVEC(snapmap, nsnapmap, SnapEntry)
#ifdef STARVEJIT
  if (J->cur.sj_tc_ovf_len > 0) {
    T->sj_tc_ovf = (SJSnapTcOvf *)p;
    memcpy(p, J->cur.sj_tc_ovf, J->cur.sj_tc_ovf_len * sizeof(SJSnapTcOvf));
    p += J->cur.sj_tc_ovf_len * sizeof(SJSnapTcOvf);
  } else {
    T->sj_tc_ovf = NULL;
  }
  J->cur.sj_tc_ovf_len = 0;
#endif
  J->cur.traceno = 0;
  J->cur.sj_pic = NULL;
  J->curfinal = NULL;
  setgcrefp(J->trace[T->traceno], T);
  lj_gc_barriertrace(J2G(J), T->traceno);
  lj_gdbjit_addtrace(J, T);
#ifdef LUAJIT_USE_PERFTOOLS
  perftools_addtrace(T);
#endif
}

static void sj_pic_free_one(SJPIC *pic)
{
  free(pic->entries);
  free(pic->anchors);
  free(pic->entry_tr);
  free(pic);
}

void LJ_FASTCALL lj_trace_free(global_State *g, GCtrace *T)
{
  jit_State *J = G2J(g);
#ifdef STARVEJIT
  if (T->traceno && J->sj_mcslabs) {
#ifdef SJ_VERIFIER
    lj_assertJ(g->sj_ccall_depth == 0 && tvref(g->jit_base) == NULL,
               "VERIFIER#2: lj_trace_free on live trace while in JIT/Direct-Bridge");
#endif
    if (T->mcode && T->sj_mcode_alloc_sz) {
      lj_mcode_free_block(J, T->mcode, T->sj_mcode_alloc_sz);
      T->mcode = NULL;
      T->sj_mcode_alloc_sz = 0;
    }
    if (T->sj_mcode_kbot && T->sj_mcode_kbot_sz) {
      lj_mcode_free_block(J, T->sj_mcode_kbot, T->sj_mcode_kbot_sz);
      T->sj_mcode_kbot = NULL;
      T->sj_mcode_kbot_sz = 0;
    }
  }
#endif
  {
    SJPIC *pic = T->sj_pic;
    T->sj_pic = NULL;
    while (pic) {
      SJPIC *next = pic->next;
#ifdef STARVEJIT
      if (T->traceno && J->sj_mcslabs && pic->stub && pic->stub_alloc_sz)
        lj_mcode_free_block(J, pic->stub, pic->stub_alloc_sz);
#endif
      sj_pic_free_one(pic);
      pic = next;
    }
  }
  if (T->traceno) {
    lj_gdbjit_deltrace(J, T);
    if (T->traceno < J->freetrace)
      J->freetrace = T->traceno;
    setgcrefnull(J->trace[T->traceno]);
  }
  lj_mem_free(g, T,
    ((sizeof(GCtrace)+7)&~7) + (T->nins-T->nk)*sizeof(IRIns) +
    T->nsnap*sizeof(SnapShot) + T->nsnapmap*sizeof(SnapEntry)
#ifdef STARVEJIT
    + T->sj_tc_ovf_len*sizeof(SJSnapTcOvf)
#endif
    );
}

/* Re-enable compiling a prototype by unpatching any modified bytecode. */
void lj_trace_reenableproto(GCproto *pt)
{
#ifdef STARVEJIT
  pt->sj_mjit_flags &= ~(uint16_t)SJ_MJIT_F_NO_T2_FUNC;
#endif
  if ((pt->flags & PROTO_ILOOP)) {
    BCIns *bc = proto_bc(pt);
    BCPos i, sizebc = pt->sizebc;
    pt->flags &= ~PROTO_ILOOP;
    if (bc_op(bc[0]) == BC_IFUNCF)
      setbc_op(&bc[0], BC_FUNCF);
    for (i = 1; i < sizebc; i++) {
      BCOp op = bc_op(bc[i]);
      if (op == BC_IFORL || op == BC_IITERL || op == BC_ILOOP)
	setbc_op(&bc[i], (int)op+(int)BC_LOOP-(int)BC_ILOOP);
    }
  }
}

/* Unpatch the bytecode modified by a root trace. */
static void trace_unpatch(jit_State *J, GCtrace *T)
{
  BCOp op = bc_op(T->startins);
  BCIns *pc = mref(T->startpc, BCIns);
  UNUSED(J);
  if (op == BC_JMP)
    return;  /* No need to unpatch branches in parent traces (yet). */
  switch (bc_op(*pc)) {
  case BC_JFORL:
    if (bc_d(*pc) != T->traceno) return;
    lj_assertJ(traceref(J, bc_d(*pc)) == T, "JFORL references other trace");
    *pc = T->startins;
    pc += bc_j(T->startins);
    lj_assertJ(bc_op(*pc) == BC_JFORI, "FORL does not point to JFORI");
    setbc_op(pc, BC_FORI);
    break;
  case BC_JITERL:
  case BC_JLOOP:
    if (bc_d(*pc) != T->traceno) return;
    lj_assertJ(op == BC_ITERL || op == BC_ITERN || op == BC_LOOP ||
	       bc_isret(op), "bad original bytecode %d", op);
    *pc = T->startins;
    break;
  case BC_JFUNCF:
    if (bc_d(*pc) != T->traceno) return;
    lj_assertJ(op == BC_FUNCF, "bad original bytecode %d", op);
    *pc = T->startins;
    break;
  default:  /* Already unpatched. */
    break;
  }
}

/* Flush a root trace. */
static void trace_flushroot(jit_State *J, GCtrace *T)
{
  GCproto *pt = &gcref(T->startpt)->pt;
  lj_assertJ(T->root == 0, "not a root trace");
  lj_assertJ(pt != NULL, "trace has no prototype");
#ifdef STARVEJIT
  J2G(J)->gcgen.trmark_had_flush = 1;
#endif
  /* Unlink root trace from chain anchored in prototype. */
  if (pt->trace == T->traceno) {  /* Trace is first in chain. Easy. */
    pt->trace = T->nextroot;
unpatch:
    /* Unpatch modified bytecode only if the trace has not been flushed. */
    trace_unpatch(J, T);
#ifdef STARVEJIT
    if (bc_op(T->startins) == BC_FUNCF)
      pt->sj_mjit_flags &= ~(uint16_t)SJ_MJIT_F_NO_T2_FUNC;
#endif
  } else if (pt->trace) {  /* Otherwise search in chain of root traces. */
    GCtrace *T2 = traceref(J, pt->trace);
    if (T2) {
      for (; T2->nextroot; T2 = traceref(J, T2->nextroot))
	if (T2->nextroot == T->traceno) {
	  T2->nextroot = T->nextroot;  /* Unlink from chain. */
	  goto unpatch;
	}
    }
  }
}

/* Flush a trace. Only root traces are considered. */
void lj_trace_flush(jit_State *J, TraceNo traceno)
{
#ifdef STARVEJIT
  if (LJ_UNLIKELY(J2G(J)->sj_ccall_depth > 0 || tvref(J2G(J)->jit_base) != NULL)) {
    J2G(J)->sj_ccall_force_exit = 1;
    J2G(J)->sj_ccall_need_flush = 1;
    return;
  }
#endif
  if (traceno > 0 && traceno < J->sizetrace) {
    GCtrace *T = traceref(J, traceno);
    if (T && T->root == 0)
      trace_flushroot(J, T);
  }
}

/* Flush all traces associated with a prototype. */
void lj_trace_flushproto(global_State *g, GCproto *pt)
{
  while (pt->trace != 0)
    trace_flushroot(G2J(g), traceref(G2J(g), pt->trace));
}

/* -- Selective cold-trace aging & eviction ------------------------------- */

typedef struct EvictRoot {
  TraceNo traceno;
  uint32_t slots;
#ifdef STARVEJIT
  size_t mcode_bytes;
#endif
  int64_t coldness;
} EvictRoot;

#ifndef STARVEJIT
typedef struct EvictArea {
  uintptr_t base;
  uintptr_t end;
  int64_t min_coldness;
  uint32_t ntraces;
} EvictArea;
#endif

static uint32_t evict_log2(uint32_t x)
{
  uint32_t r = 0;
  while (x >>= 1) r++;
  return r;
}

static int evict_cmp_root(const void *a, const void *b)
{
  int64_t ca = ((const EvictRoot *)a)->coldness;
  int64_t cb = ((const EvictRoot *)b)->coldness;
  if (ca > cb) return -1;  /* Coldest first. */
  if (ca < cb) return 1;
  return (((const EvictRoot *)a)->traceno < ((const EvictRoot *)b)->traceno) ? -1 : 1;
}

#ifdef STARVEJIT
static LJ_AINLINE uint64_t sj_mcode_used_bytes(jit_State *J)
{
  return (J->szallmcarea > J->sj_mcfree_bytes)
           ? (uint64_t)(J->szallmcarea - J->sj_mcfree_bytes) : 0;
}

static size_t sj_trace_mcode_bytes(const GCtrace *T)
{
  size_t sz = (size_t)T->sj_mcode_alloc_sz + (size_t)T->sj_mcode_kbot_sz;
  const SJPIC *pic;
  for (pic = T->sj_pic; pic; pic = pic->next)
    if (pic->stub) sz += (size_t)pic->stub_alloc_sz;
  return sz;
}
#else
static int evict_cmp_area(const void *a, const void *b)
{
  int64_t ca = ((const EvictArea *)a)->min_coldness;
  int64_t cb = ((const EvictArea *)b)->min_coldness;
  if (ca > cb) return -1;  /* Area with coldest warmest-trace first. */
  if (ca < cb) return 1;
  return 0;
}
#endif

/* Compute transitive closure of kept traces:
** - Every kept trace keeps its root (if side trace) and its linked trace.
** - Every kept root keeps all of its side traces.
** Returns number of evictable traces (!keep[i] && traceref(J, i) != NULL).
*/
static uint32_t evict_close_keep(jit_State *J, MSize N, uint8_t *keep,
                                 const uint8_t *pinned)
{
  TraceNo i;
  int changed;
  uint32_t nvictim = 0;

  /* Re-assert pinned traces and clear non-pinned sides of victim roots. */
  for (i = 1; i < N; i++) {
    GCtrace *T = traceref(J, i);
    if (!T) {
      keep[i] = 0;
    } else if (pinned[i]) {
      keep[i] = 1;
    } else if (T->root && T->root < N && !keep[T->root]) {
      keep[i] = 0;
    }
  }

  /* Fixed-point closure (monotonic 0 -> 1). */
  do {
    changed = 0;
    for (i = 1; i < N; i++) {
      GCtrace *T = traceref(J, i);
      if (!T) { keep[i] = 0; continue; }
      if (keep[i]) {
        if (T->root && T->root < N && traceref(J, T->root) && !keep[T->root]) {
          keep[T->root] = 1;
          changed = 1;
        }
        if (T->link && T->link < N &&
            T->linktype != LJ_TRLINK_STITCH &&
            traceref(J, T->link) && !keep[T->link]) {
          keep[T->link] = 1;
          changed = 1;
        }
      } else {
        if (T->root && T->root < N && keep[T->root]) {
          keep[i] = 1;
          changed = 1;
        }
      }
    }
  } while (changed);

  for (i = 1; i < N; i++) {
    GCtrace *T = traceref(J, i);
    if (T && T != &J->cur && !keep[i])
      nvictim++;
  }
  return nvictim;
}

/* Selectively evict a batch of the coldest root traces (and their side trees)
** instead of flushing the entire trace cache.
** If need_mcode != 0, prioritizes emptying the coldest reclaimable MCode area(s).
** Returns 1 if sufficient slots/mcode were reclaimed, 0 to fall back to flushall.
*/
int lj_trace_evict_cold(jit_State *J, int need_mcode)
{
  MSize N = J->sizetrace;
  uint8_t *keep = NULL, *pinned = NULL;
  uint32_t *tree_epoch = NULL, *tree_hits = NULL, *tree_slots = NULL;
#ifdef STARVEJIT
  size_t *tree_mcode = NULL;
  size_t total_live_mcode = 0, freed_mcode_bytes = 0;
#else
  EvictArea *areas = NULL;
#endif
  EvictRoot *roots = NULL;
  uint32_t live_count = 0, nroots = 0, nvictim = 0, evicted = 0;
  TraceNo i;
  int result = 0;
#ifdef STARVEJIT
  uint64_t sj_t0 = 0, sj_c0 = 0;
  SJProfEvictDiag sj_diag;
  if (LJ_UNLIKELY(sj_prof_vm_flag)) {
    memset(&sj_diag, 0, sizeof(sj_diag));
    sj_t0 = sj_prof_wall_ns();
    sj_c0 = sj_prof_fast_cpu_ns();
    sj_diag.need_mcode = need_mcode ? 1 : 0;
    sj_diag.mcode_before = sj_mcode_used_bytes(J);
  }
#endif

  if ((J2G(J)->hookmask & HOOK_GC) || N <= 2) {
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_t0)) {
      sj_diag.fail_stage = SJ_PROF_EVICT_FAIL_GC_TINY;
      sj_diag.mcode_after = sj_mcode_used_bytes(J);
      sj_prof_trace_evict_diag(J, &sj_diag, sj_t0, sj_c0);
    }
#endif
    return 0;
  }
#ifdef STARVEJIT
  if (J2G(J)->sj_ccall_depth > 0 || tvref(J2G(J)->jit_base) != NULL) {
    if (LJ_UNLIKELY(sj_t0)) {
      sj_diag.fail_stage = SJ_PROF_EVICT_FAIL_CCALL;
      sj_diag.mcode_after = sj_mcode_used_bytes(J);
      sj_prof_trace_evict_diag(J, &sj_diag, sj_t0, sj_c0);
    }
    return 0;
  }
#endif

#ifdef SJ_VERIFIER
  lj_assertJ(J2G(J)->sj_ccall_depth == 0 && tvref(J2G(J)->jit_base) == NULL,
             "VERIFIER#2: lj_trace_evict_cold past guard while in JIT/Direct-Bridge");
#endif
  /* If mcode is needed and an area is already empty, reclaim without evicting. */
  if (need_mcode) {
#ifdef STARVEJIT
    uint32_t sj_sb = 0;
    if (LJ_UNLIKELY(sj_t0)) {
      MCode *mc;
      for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) sj_sb++;
    }
#endif
    if (lj_mcode_reclaim(J)) {
#ifdef STARVEJIT
      if (LJ_UNLIKELY(sj_t0)) {
        uint32_t sj_sa = 0;
        MCode *mc;
        for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) sj_sa++;
        sj_diag.succeeded = 1;
        sj_diag.fail_stage = SJ_PROF_EVICT_RECLAIM_ONLY;
        sj_diag.total_slabs = sj_sb;
        sj_diag.reclaimed_slabs = (sj_sb > sj_sa) ? (sj_sb - sj_sa) : 1u;
        sj_diag.mcode_after = sj_mcode_used_bytes(J);
        sj_prof_trace_evict_diag(J, &sj_diag, sj_t0, sj_c0);
      }
#endif
      return 1;
    }
  }

  keep = (uint8_t *)malloc(N * sizeof(uint8_t));
  pinned = (uint8_t *)calloc(N, sizeof(uint8_t));
  tree_epoch = (uint32_t *)calloc(N, sizeof(uint32_t));
  tree_hits = (uint32_t *)calloc(N, sizeof(uint32_t));
  tree_slots = (uint32_t *)calloc(N, sizeof(uint32_t));
#ifdef STARVEJIT
  tree_mcode = (size_t *)calloc(N, sizeof(size_t));
#endif
  roots = (EvictRoot *)malloc(N * sizeof(EvictRoot));
  if (!keep || !pinned || !tree_epoch || !tree_hits || !tree_slots ||
#ifdef STARVEJIT
      !tree_mcode ||
#endif
      !roots)
    goto cleanup;

  memset(keep, 0, N * sizeof(uint8_t));

  /* Pass 1: identify live traces and initialize root tree stats. */
  for (i = 1; i < N; i++) {
    GCtrace *T = traceref(J, i);
    if (!T) continue;
    keep[i] = 1;
    if (T == &J->cur) {
      pinned[i] = 1;
      continue;
    }
    live_count++;
    if (T->root == 0) {
      tree_epoch[i] = T->sj_epoch;
      tree_hits[i] = T->sj_hits;
      tree_slots[i] = 1;
#ifdef STARVEJIT
      {
        size_t msz = sj_trace_mcode_bytes(T);
        tree_mcode[i] = msz;
        total_live_mcode += msz;
      }
#endif
    }
  }
  if (live_count < 2) {
#ifdef STARVEJIT
    sj_diag.fail_stage = SJ_PROF_EVICT_FAIL_LIVE;
#endif
    goto cleanup;
  }

  /* Pass 2: fold side traces into their root tree stats; drop orphans. */
  for (i = 1; i < N; i++) {
    GCtrace *T = traceref(J, i);
    if (!T || T == &J->cur || T->root == 0) continue;
    if (T->root < N && traceref(J, T->root) && traceref(J, T->root) != &J->cur) {
      TraceNo r = T->root;
      if (T->sj_epoch > tree_epoch[r])
        tree_epoch[r] = T->sj_epoch;
      {
        uint32_t sum = tree_hits[r] + T->sj_hits;
        tree_hits[r] = (sum < tree_hits[r]) ? 0xffffffffu : sum;
      }
      tree_slots[r]++;
#ifdef STARVEJIT
      {
        size_t msz = sj_trace_mcode_bytes(T);
        tree_mcode[r] += msz;
        total_live_mcode += msz;
      }
#endif
    } else {
      keep[i] = 0;  /* Orphaned side trace whose root was already collected. */
    }
  }

  /* Pin currently active / referenced traces so we never evict them. */
  if (J->cur.traceno && J->cur.traceno < N) {
    pinned[J->cur.traceno] = 1;
    if (J->cur.link && J->cur.link < N && traceref(J, J->cur.link))
      pinned[J->cur.link] = 1;
    if (J->cur.root && J->cur.root < N && traceref(J, J->cur.root))
      pinned[J->cur.root] = 1;
  }
  if (J->parent && J->parent < N && traceref(J, J->parent))
    pinned[J->parent] = 1;
  if (J->parent == 0 && J->exitno && J->exitno < N && traceref(J, J->exitno))
    pinned[J->exitno] = 1;

  /* Propagate pins to roots (side trace pin -> root pin). */
  for (i = 1; i < N; i++) {
    if (pinned[i]) {
      GCtrace *T = traceref(J, i);
      if (T && T->root && T->root < N)
        pinned[T->root] = 1;
    }
  }

  /* Compute coldness score for each root trace. */
  for (i = 1; i < N; i++) {
    GCtrace *T = traceref(J, i);
    if (!T || T == &J->cur || T->root != 0 || pinned[i])
      continue;
    {
      uint32_t age = J->sj_epoch - tree_epoch[i];
      uint32_t logh = tree_hits[i] ? (evict_log2(tree_hits[i]) + 1u) : 0u;
      roots[nroots].traceno = i;
      roots[nroots].slots = tree_slots[i];
#ifdef STARVEJIT
      roots[nroots].mcode_bytes = tree_mcode[i];
#endif
      roots[nroots].coldness = (int64_t)age - (int64_t)(24u * logh);
      nroots++;
    }
  }
  if (nroots == 0) {
#ifdef STARVEJIT
    sj_diag.fail_stage = SJ_PROF_EVICT_FAIL_NROOTS;
#endif
    goto cleanup;
  }

#ifdef STARVEJIT
  if (need_mcode) {
    /* Sub-slab MCode reuse: evict the coldest ~25% (or ~50% on retry) of
    ** live MCode bytes directly into coalesced per-slab free blocks —
    ** completely bypassing the whole-slab pinned[r] / exitstub blockers!
    */
    size_t target_bytes, acc_bytes;
    uint32_t k;
    int attempt;
    if (LJ_UNLIKELY(sj_t0)) {
      MCode *mc;
      for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) sj_diag.total_slabs++;
      sj_diag.reclaimable_slabs = sj_diag.total_slabs;
    }
    qsort(roots, nroots, sizeof(EvictRoot), evict_cmp_root);
    for (attempt = 0; attempt < 2; attempt++) {
      target_bytes = (attempt == 0) ? (total_live_mcode >> 2)
                                    : (total_live_mcode >> 1);
      if (target_bytes < 65536u && total_live_mcode >= 131072u)
        target_bytes = 65536u;
      else if (target_bytes < 4096u)
        target_bytes = 4096u;
      if (target_bytes > total_live_mcode)
        target_bytes = total_live_mcode;

      if (attempt > 0) {
        for (i = 1; i < N; i++)
          keep[i] = (traceref(J, i) != NULL) ? 1 : 0;
      }
      acc_bytes = 0;
      for (k = 0; k < nroots && acc_bytes < target_bytes; k++) {
        keep[roots[k].traceno] = 0;
        acc_bytes += roots[k].mcode_bytes;
      }
      nvictim = evict_close_keep(J, N, keep, pinned);
      if (nvictim > 0)
        break;
    }
  } else
#else
  if (need_mcode) {
    /* Area-aware eviction: empty the coldest reclaimable MCode area(s). */
    uint32_t nareas = 0, capareas = 0;
    MCode *mc;
    for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next)
      capareas++;
    if (capareas == 0)
      goto cleanup;
    areas = (EvictArea *)malloc(capareas * sizeof(EvictArea));
    if (!areas)
      goto cleanup;

    for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) {
      int is_cur = (mc == J->mcarea);
      size_t sz = ((MCLink *)mc)->size;
      uintptr_t base = (uintptr_t)mc;
      uintptr_t end = base + sz;
      int blocked = 0;
      uint32_t g, cnt = 0;
      int64_t min_cold = ((int64_t)1 << 62);

      if (!is_cur) {
        for (g = 0; g < LJ_MAX_EXITSTUBGR; g++) {
          uintptr_t eg = (uintptr_t)J->exitstubgroup[g];
          if (eg >= base && eg < end) {
            blocked = 1;
            break;
          }
        }
      }
      if (blocked) continue;

      for (i = 1; i < N; i++) {
        GCtrace *T = traceref(J, i);
        if (!T || T == &J->cur || !T->mcode) continue;
        {
          uintptr_t addr = (uintptr_t)T->mcode;
          if (addr >= base && addr < end) {
            TraceNo r = T->root ? T->root : i;
            if (pinned[i] || (r < N && pinned[r])) {
              blocked = 1;
              break;
            }
            if (r < N) {
              uint32_t age = J->sj_epoch - tree_epoch[r];
              uint32_t logh = tree_hits[r] ? (evict_log2(tree_hits[r]) + 1u) : 0u;
              int64_t c = (int64_t)age - (int64_t)(24u * logh);
              if (c < min_cold) min_cold = c;
            }
            cnt++;
          }
        }
      }
      if (!blocked && cnt > 0) {
        areas[nareas].base = base;
        areas[nareas].end = end;
        areas[nareas].min_coldness = min_cold;
        areas[nareas].ntraces = cnt;
        nareas++;
      }
    }
    if (nareas == 0)
      goto cleanup;

    qsort(areas, nareas, sizeof(EvictArea), evict_cmp_area);
    {
      uint32_t pick = nareas >> 2;
      uint32_t a;
      if (pick < 1) pick = 1;
      for (a = 0; a < pick; a++) {
        for (i = 1; i < N; i++) {
          GCtrace *T = traceref(J, i);
          if (!T || T == &J->cur || !T->mcode) continue;
          if ((uintptr_t)T->mcode >= areas[a].base &&
              (uintptr_t)T->mcode < areas[a].end) {
            TraceNo r = T->root ? T->root : i;
            if (r < N && !pinned[r])
              keep[r] = 0;
          }
        }
      }
      nvictim = evict_close_keep(J, N, keep, pinned);
    }
  } else
#endif
  {
    /* Trace-slot pressure: evict the coldest ~25% of live trace slots. */
    uint32_t target, acc, k;
    int attempt;
    qsort(roots, nroots, sizeof(EvictRoot), evict_cmp_root);
    for (attempt = 0; attempt < 2; attempt++) {
      target = (attempt == 0) ? (live_count >> 2) : (live_count >> 1);
      if (target < 16 && live_count >= 32) target = 16;
      else if (target < 4) target = 4;
      if (target >= live_count) target = live_count - 1;

      if (attempt > 0) {
        for (i = 1; i < N; i++)
          keep[i] = (traceref(J, i) != NULL) ? 1 : 0;
      }
      acc = 0;
      for (k = 0; k < nroots && acc < target; k++) {
        keep[roots[k].traceno] = 0;
        acc += roots[k].slots;
      }
      nvictim = evict_close_keep(J, N, keep, pinned);
      if (nvictim > 0)
        break;
    }
  }

  if (nvictim == 0) {
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_t0)) {
      if (sj_diag.total_slabs == 0) {
        MCode *mc;
        for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) sj_diag.total_slabs++;
      }
      sj_diag.fail_stage = SJ_PROF_EVICT_FAIL_NVICTIM;
    }
#endif
    goto cleanup;
  }

  /* Phase A: Unlink and unpatch ALL victim root traces while J->trace[] is intact. */
  for (i = 1; i < N; i++) {
    if (!keep[i]) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur && T->root == 0 && gcref(T->startpt))
        trace_flushroot(J, T);
    }
  }

  /* Phase A2: Splice any remaining evicted nodes out of surviving pt->trace
  ** and nextroot chains while J->trace[] is still intact.
  */
  for (i = 1; i < N; i++) {
    if (keep[i]) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        if (T->root == 0 && gcref(T->startpt)) {
          GCproto *pt = &gcref(T->startpt)->pt;
          TraceNo nxt = pt->trace;
          while (nxt && nxt < N && (!keep[nxt] || !traceref(J, nxt))) {
            GCtrace *D = traceref(J, nxt);
            nxt = (D && D != &J->cur) ? D->nextroot : 0;
          }
          pt->trace = (nxt < N) ? (TraceNo1)nxt : 0;
        }
        if (T->nextroot) {
          TraceNo nxt = T->nextroot;
          while (nxt && nxt < N && (!keep[nxt] || !traceref(J, nxt))) {
            GCtrace *D = traceref(J, nxt);
            nxt = (D && D != &J->cur) ? D->nextroot : 0;
          }
          T->nextroot = (nxt < N) ? (TraceNo1)nxt : 0;
        }
      }
    }
  }

  /* Phase B: Return exact MCode spans + PIC stubs to per-slab free lists,
  ** free C-heap SJPIC tables immediately, clear J->trace[] slots & freetrace.
  */
  for (i = 1; i < N; i++) {
    if (!keep[i]) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        lj_gdbjit_deltrace(J, T);
#ifdef STARVEJIT
        if (T->mcode && T->sj_mcode_alloc_sz) {
          freed_mcode_bytes += lj_mcode_free_block(J, T->mcode, T->sj_mcode_alloc_sz);
          T->mcode = NULL;
          T->szmcode = 0;
          T->sj_mcode_alloc_sz = 0;
        }
        if (T->sj_mcode_kbot && T->sj_mcode_kbot_sz) {
          freed_mcode_bytes += lj_mcode_free_block(J, T->sj_mcode_kbot, T->sj_mcode_kbot_sz);
          T->sj_mcode_kbot = NULL;
          T->sj_mcode_kbot_sz = 0;
        }
        {
          SJPIC *pic = T->sj_pic;
          T->sj_pic = NULL;
          while (pic) {
            SJPIC *next = pic->next;
            if (pic->stub && pic->stub_alloc_sz)
              freed_mcode_bytes += lj_mcode_free_block(J, pic->stub, pic->stub_alloc_sz);
            sj_pic_free_one(pic);
            pic = next;
          }
        }
#endif
        T->traceno = T->link = 0;  /* Blacklist link for cont_stitch & stop GC walk. */
        T->nextroot = T->nextside = 0;
#ifdef STARVEJIT
        if ((J2G(J)->gc.state == GCStrmark || J2G(J)->gc.state == GCSatomic) &&
            isblack(obj2gco(T)))
          makewhite(J2G(J), obj2gco(T));
#endif
        setgcrefnull(J->trace[i]);
        if (i < J->freetrace)
          J->freetrace = i;
        evicted++;
      }
    }
  }

  /* Phase C: Maintain incremental/generational GC invariant, unlink evicted
  ** stitch children, and age surviving hits.
  */
  {
    global_State *g = J2G(J);
    int need_barrier = (g->gc.state >= GCSpropagate && g->gc.state <= GCSatomic2) ||
                       (g->gc.genflags & (LJ_GC_GEN_ACTIVE | LJ_GC_GEN_SWEEP2GEN));
    for (i = 1; i < N; i++) {
      if (keep[i]) {
        GCtrace *T = traceref(J, i);
        if (T && T != &J->cur) {
          T->sj_hits >>= 1;  /* Exponential decay so dead hot traces cool down. */
#ifdef STARVEJIT
          T->sj_done_exits >>= 1;
#endif
          if (T->linktype == LJ_TRLINK_STITCH && T->link &&
              (T->link >= N || !keep[T->link]))
            T->link = 0;  /* Safe: cont_stitch re-stitches when link == 0. */
          if (T->nextroot && (T->nextroot >= N || !keep[T->nextroot]))
            T->nextroot = 0;
          if (need_barrier) {
            if (T->nextroot)
              lj_gc_barriertrace(g, T->nextroot);
            if (T->root == 0 && gcref(T->startpt)) {
              GCproto *pt = &gcref(T->startpt)->pt;
              if (pt->trace)
                lj_gc_barriertrace(g, pt->trace);
            }
          }
        }
      }
    }
  }

  /* Phase D: Reclaim any MCode areas that are now completely empty. */
  {
#ifdef STARVEJIT
    uint32_t slabs_before = 0, slabs_after = 0;
    if (LJ_UNLIKELY(sj_t0)) {
      MCode *mc;
      for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) slabs_before++;
      if (sj_diag.total_slabs == 0) sj_diag.total_slabs = slabs_before;
    }
#endif
    int mc_reclaimed = lj_mcode_reclaim(J);
#ifdef STARVEJIT
    result = need_mcode ? (mc_reclaimed || freed_mcode_bytes > 0) : (evicted > 0);
    if (LJ_UNLIKELY(sj_t0)) {
      MCode *mc;
      for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) slabs_after++;
      sj_diag.evicted_traces = evicted;
      sj_diag.reclaimed_slabs = (slabs_before > slabs_after)
                                  ? (slabs_before - slabs_after) : 0u;
      sj_diag.succeeded = result ? 1 : 0;
      sj_diag.fail_stage = result ? SJ_PROF_EVICT_OK : SJ_PROF_EVICT_FAIL_RECLAIM;
    }
#else
    result = need_mcode ? mc_reclaimed : (evicted > 0);
#endif
  }

cleanup:
#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_t0)) {
    sj_diag.live_traces = live_count;
    sj_diag.evicted_traces = evicted;
    sj_diag.mcode_after = sj_mcode_used_bytes(J);
    sj_prof_trace_evict_diag(J, &sj_diag, sj_t0, sj_c0);
  }
  free(tree_mcode);
#else
  free(areas);
#endif
  free(roots);
  free(tree_slots);
  free(tree_hits);
  free(tree_epoch);
  free(pinned);
  free(keep);
  return result;
}

#if LJ_TARGET_X64 && LJ_GC64
static LJ_AINLINE int32_t sj_pic_maxside(const jit_State *J)
{
  int32_t lim = J->param[JIT_P_maxside];
  if (lim >= 64)
    lim += SJPIC_MAX;
  return lim;
}
#endif

#if defined(STARVEJIT) || (LJ_TARGET_X64 && LJ_GC64)
/* Lookup PIC hub attached to trace P at exitno. */
static SJPIC *sj_pic_find(GCtrace *P, ExitNo exitno)
{
  SJPIC *pic;
  for (pic = P->sj_pic; pic; pic = pic->next)
    if (pic->exitno == exitno)
      return pic;
  return NULL;
}
#endif

#ifdef STARVEJIT
/* Check whether a GCobj is a dead (white) collectable reference that a trace
** or SJPIC entry should not keep alive: GCfunc, GCproto, GCtab, or GCudata.
*/
static LJ_AINLINE int sj_obj_is_dead_ref(const GCobj *o)
{
  if (o == NULL || !iswhite(o))
    return 0;
  {
    uint8_t gct = o->gch.gct;
    return (gct == ~LJ_TFUNC || gct == ~LJ_TPROTO ||
            gct == ~LJ_TTAB || gct == ~LJ_TUDATA);
  }
}

/* Check whether a trace's own startpt or IR_KGC pins any white (unreachable)
** GCfunc, GCproto, GCtab, or GCudata. Does NOT inspect T->sj_pic anchors so
** a live parent hub survives when individual SJPIC entries die.
*/
static int sj_trace_has_dead_ref(const GCtrace *T)
{
  IRRef ref;
  if (!gcref(T->startpt) || iswhite(gcref(T->startpt)))
    return 1;
  if (sj_obj_is_dead_ref(gcref(T->sj_pic_anchor)))
    return 1;
  for (ref = T->nk; ref < REF_TRUE; ref++) {
    const IRIns *ir = &T->ir[ref];
    if (ir->o == IR_KGC) {
      GCobj *o = ir_kgc(ir);
      if (sj_obj_is_dead_ref(o))
        return 1;
    }
    if (irt_is64(ir->t) && ir->o != IR_KNULL)
      ref++;
  }
  return 0;
}

/* Prune dead entries (white anchor or dead target trace) from an active
** (promoted) SJPIC hash table using exact pic->entry_tr[i] tracking and
** rehash surviving entries cleanly in-place with the exact same Fibonacci
** hash as sj_pic_insert / lj_asm_pic_emit.
*/
static uint32_t sj_pic_prune_active(SJPIC *pic, jit_State *J,
                                    const uint8_t *dead, MSize N)
{
  uint32_t sz, mask, i, removed = 0;
  uint8_t slot_dead[1u << SJPIC_MAX_BITS];
  SJPICEntry tmp_e[1u << SJPIC_MAX_BITS];
  GCRef tmp_a[1u << SJPIC_MAX_BITS];
  TraceNo1 tmp_t[1u << SJPIC_MAX_BITS];
  if (!pic->entries || !pic->anchors || !pic->entry_tr || !pic->bits ||
      pic->bits > SJPIC_MAX_BITS)
    return 0;
  sz = 1u << pic->bits;
  for (i = 0; i < sz; i++) {
    slot_dead[i] = 0;
    if (pic->entries[i].key != 0) {
      GCobj *a = gcref(pic->anchors[i]);
      TraceNo cno = pic->entry_tr[i];
      int is_dead = sj_obj_is_dead_ref(a) ||
                    (cno == 0 || cno >= N || dead[cno] || !traceref(J, cno));
      if (is_dead) {
        slot_dead[i] = 1;
        removed++;
      }
    }
  }
  if (removed == 0)
    return 0;
  memcpy(tmp_e, pic->entries, sz * sizeof(SJPICEntry));
  memcpy(tmp_a, pic->anchors, sz * sizeof(GCRef));
  memcpy(tmp_t, pic->entry_tr, sz * sizeof(TraceNo1));
  memset(pic->entries, 0, sz * sizeof(SJPICEntry));
  memset(pic->anchors, 0, sz * sizeof(GCRef));
  memset(pic->entry_tr, 0, sz * sizeof(TraceNo1));
  pic->count = 0;
  mask = sz - 1u;
  for (i = 0; i < sz; i++) {
    uintptr_t k = tmp_e[i].key;
    if (k != 0 && !slot_dead[i]) {
      uint32_t slot = (((uint32_t)k * 0x9e3779b1u) >> (32 - pic->bits)) & mask;
      uint32_t j;
      for (j = 0; j < sz; j++) {
        uint32_t idx = (slot + j) & mask;
        if (pic->entries[idx].key == 0) {
          pic->entries[idx] = tmp_e[i];
          pic->anchors[idx] = tmp_a[i];
          pic->entry_tr[idx] = tmp_t[i];
          pic->count++;
          break;
        }
      }
    }
  }
  return removed;
}

/* Check whether a trace is cleanly live during incremental GCStrmark (no white
** GCfunc/GCproto/GCtab/GCudata refs, no dead SJPIC anchors, not detached).
*/
int lj_trace_is_clean_live(global_State *g, const GCtrace *T)
{
  jit_State *J = G2J(g);
  const SJPIC *pic;
  if (!T || T == &J->cur || T->traceno == 0)
    return 1;
  if (sj_trace_has_dead_ref(T))
    return 0;
  for (pic = T->sj_pic; pic; pic = pic->next) {
    if (pic->stub == NULL) {
      TraceNo cno = pic->first_tr;
      if (sj_obj_is_dead_ref(gcref(pic->first_anchor)) ||
          cno == 0 || cno >= J->sizetrace || !traceref(J, cno))
        return 0;
    } else {
      if (sj_obj_is_dead_ref(gcref(pic->first_anchor)))
        return 0;
      if (pic->entries && pic->anchors && pic->entry_tr && pic->bits) {
        uint32_t j, sz = 1u << pic->bits;
        for (j = 0; j < sz; j++) {
          if (pic->entries[j].key != 0) {
            TraceNo cno = pic->entry_tr[j];
            if (sj_obj_is_dead_ref(gcref(pic->anchors[j])) ||
                cno == 0 || cno >= J->sizetrace || !traceref(J, cno))
              return 0;
          }
        }
      }
    }
  }
  if (T->root == 0) {
    BCOp op = bc_op(T->startins);
    if (op == BC_FORL || op == BC_LOOP || op == BC_ITERL ||
        op == BC_FUNCF || op == BC_ITERN || bc_isret(op)) {
      GCproto *pt;
      TraceNo r;
      int hops = 64;
      if (!gcref(T->startpt))
        return 0;
      pt = &gcref(T->startpt)->pt;
      r = pt->trace;
      while (r && r < J->sizetrace && --hops >= 0) {
        GCtrace *R;
        if (r == T->traceno)
          return 1;
        R = traceref(J, r);
        if (!R || R == &J->cur) break;
        r = R->nextroot;
      }
      return 0;
    }
  } else {
    GCtrace *R = (T->root < J->sizetrace) ? traceref(J, T->root) : NULL;
    if (!R || R == &J->cur)
      return 0;
  }
  return 1;
}

/* Surgically evict traces pinning dead (white) closures, prototypes, tables,
** or userdata, as well as detached/flushed roots, during major GC atomic1
** without wiping out live parent/root trace trees or sibling SJPIC entries.
*/
void lj_trace_gc_evict_dead(global_State *g)
{
  jit_State *J = G2J(g);
  MSize N = J->sizetrace;
  uint8_t *dead, *reach;
  TraceNo i;
  int any = 0, changed;

  if (J->state != LJ_TRACE_IDLE || g->sj_ccall_depth > 0 ||
      tvref(g->jit_base) != NULL || N <= 2)
    return;

#ifdef SJ_VERIFIER
  lj_assertJ(g->sj_ccall_depth == 0 && tvref(g->jit_base) == NULL,
             "VERIFIER#2: lj_trace_gc_evict_dead past guard while in JIT/Direct-Bridge");
#endif
  dead = (uint8_t *)calloc(N, sizeof(uint8_t));
  if (!dead) return;

  /* Pass 1: seed dead set ONLY for traces whose own startpt or IR_KGC
  ** references a white GCfunc/GCproto/GCtab/GCudata, and for SJPIC target
  ** child traces whose anchor is white. NEVER mark dead[T->root] or dead[P] here!
  */
  for (i = 1; i < N; i++) {
    GCtrace *T = traceref(J, i);
    SJPIC *pic;
    if (!T || T == &J->cur) continue;
    if (sj_trace_has_dead_ref(T)) {
      dead[i] = 1;
      any = 1;
    }
    for (pic = T->sj_pic; pic; pic = pic->next) {
      if (pic->stub == NULL) {
        if (sj_obj_is_dead_ref(gcref(pic->first_anchor))) {
          TraceNo cno = pic->first_tr;
          if (cno && cno < N) dead[cno] = 1;
          any = 1;
        }
      } else {
        if (sj_obj_is_dead_ref(gcref(pic->first_anchor)))
          any = 1;
        if (pic->entries && pic->anchors && pic->entry_tr && pic->bits) {
          uint32_t j, sz = 1u << pic->bits;
          for (j = 0; j < sz; j++) {
            if (pic->entries[j].key != 0 &&
                sj_obj_is_dead_ref(gcref(pic->anchors[j]))) {
              TraceNo cno = pic->entry_tr[j];
              if (cno && cno < N) dead[cno] = 1;
              any = 1;
            }
          }
        }
      }
    }
  }

  /* Pass 2: downward-only transitive closure over dead roots, dead parents,
  ** and dead direct (non-stitch) link targets. Never propagate UP to T->root
  ** or T->parent on x86/x64 where surviving parents can unpatch dead exits.
  */
  if (any) {
    do {
      changed = 0;
      for (i = 1; i < N; i++) {
        GCtrace *T = traceref(J, i);
        TraceNo pno;
        if (!T || T == &J->cur) continue;
#if !LJ_TARGET_X86ORX64
        if (dead[i]) {
          if (T->root && T->root < N && !dead[T->root]) {
            dead[T->root] = 1;
            changed = 1;
          }
          continue;
        }
#else
        if (dead[i]) continue;
#endif
        pno = (T->root != 0) ? (TraceNo)T->ir[REF_BASE].op1 : 0;
        if ((T->root && T->root < N && dead[T->root]) ||
            (pno && pno < N && dead[pno]) ||
            (T->link && T->link < N && T->linktype != LJ_TRLINK_STITCH &&
             dead[T->link])) {
          dead[i] = 1;
          changed = 1;
        }
      }
    } while (changed);
  }

  /* Pass 2b: evict detached/flushed roots (T->root == 0 neither in any live
  ** pt->trace chain nor targeted by any reachable live trace's link) and
  ** their unreachable children/stitch descendants.
  */
  reach = (uint8_t *)calloc(N, sizeof(uint8_t));
  if (reach) {
    for (i = 1; i < N; i++) {
      GCtrace *T = traceref(J, i);
      if (!T || T == &J->cur || dead[i]) continue;
      if (T->root == 0 && gcref(T->startpt) && !iswhite(gcref(T->startpt))) {
        TraceNo r = (&gcref(T->startpt)->pt)->trace;
        while (r && r < N && !(reach[r] & 2)) {
          GCtrace *R = traceref(J, r);
          reach[r] |= 2;
          if (!R || R == &J->cur) break;
          if (!dead[r]) reach[r] |= 1;
          r = R->nextroot;
        }
      }
    }
    do {
      changed = 0;
      for (i = 1; i < N; i++) {
        GCtrace *T = traceref(J, i);
        if (!T || T == &J->cur || dead[i]) continue;
        if (reach[i] & 1) {
          if (T->link && T->link < N && !dead[T->link] &&
              !(reach[T->link] & 1)) {
            GCtrace *L = traceref(J, T->link);
            if (L && L != &J->cur) {
              reach[T->link] |= 1;
              changed = 1;
            }
          }
          if (T->root && T->root < N && !dead[T->root] &&
              !(reach[T->root] & 1)) {
            GCtrace *R = traceref(J, T->root);
            if (R && R != &J->cur) {
              reach[T->root] |= 1;
              changed = 1;
            }
          }
        } else if (T->root && T->root < N && (reach[T->root] & 1)) {
          reach[i] |= 1;
          changed = 1;
        }
      }
    } while (changed);
    for (i = 1; i < N; i++) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur && !dead[i] && !(reach[i] & 1)) {
        dead[i] = 1;
        any = 1;
      }
    }
    free(reach);
  }

  if (!any) {
    free(dead);
    return;
  }

  /* Phase A: unlink and unpatch victim root traces while J->trace[] is intact. */
  for (i = 1; i < N; i++) {
    if (dead[i]) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur && T->root == 0) {
        BCOp op = bc_op(T->startins);
        if (gcref(T->startpt))
          trace_flushroot(J, T);
        /* Idempotent belt-and-suspenders unpatch only for root-patchable ops
        ** (never stitched BC_CALL/BC_CALLM/BC_ITERC), guarded by traceno match.
        */
        if (mref(T->startpc, BCIns) &&
            (op == BC_FORL || op == BC_LOOP || op == BC_ITERL ||
             op == BC_FUNCF || op == BC_ITERN || bc_isret(op)))
          trace_unpatch(J, T);
      }
    }
  }

#if LJ_TARGET_X86ORX64
  /* Phase A2.1: prune SJPIC hubs on SURVIVING traces using exact TraceNo1
  ** tracking (pic->first_tr / pic->entry_tr[]) while J->trace[] is intact.
  */
  for (i = 1; i < N; i++) {
    GCtrace *P = (!dead[i]) ? traceref(J, i) : NULL;
    SJPIC **pp;
    if (!P || P == &J->cur || !P->sj_pic) continue;
    pp = &P->sj_pic;
    while (*pp) {
      SJPIC *pic = *pp;
      if (pic->stub == NULL) {
        TraceNo cno = pic->first_tr;
        int is_dead = sj_obj_is_dead_ref(gcref(pic->first_anchor)) ||
                      (cno == 0 || cno >= N || dead[cno] || !traceref(J, cno));
        if (is_dead) {
          /* Defensive unpatch if first_tr had no matching dead trace;
          ** otherwise Phase A2.2 unpatches P's exit cleanly in one place.
          */
          if (!(cno && cno < N && dead[cno] && traceref(J, cno)) &&
              P->mcode && pic->first_mcode && pic->exitno < P->nsnap) {
            lj_asm_repatchexit(J, P, pic->first_mcode,
                               exitstub_addr(J, pic->exitno));
            P->snap[pic->exitno].count = 0;
          }
          *pp = pic->next;
          sj_pic_free_one(pic);
          continue;
        }
      } else {
        /* Redundant once promoted; clear so first_anchor never pins dead objs. */
        setgcrefnull(pic->first_anchor);
        pic->first_mcode = NULL;
        pic->first_key = 0;
        pic->first_tr = 0;
        if (sj_pic_prune_active(pic, J, dead, N) > 0) {
          if (pic->count < SJPIC_MAX &&
              pic->exitno < P->nsnap &&
              P->snap[pic->exitno].count == SNAPCOUNT_DONE) {
            P->snap[pic->exitno].count = 0;
          }
        }
      }
      pp = &pic->next;
    }
  }

  /* Phase A2.2: unpatch dead direct (non-PIC) side exits on surviving parents. */
  for (i = 1; i < N; i++) {
    if (dead[i]) {
      GCtrace *C = traceref(J, i);
      if (C && C != &J->cur && C->root != 0) {
        TraceNo pno = (TraceNo)C->ir[REF_BASE].op1;
        ExitNo exitno = (ExitNo)C->ir[REF_BASE].op2;
        if (pno && pno < N && !dead[pno]) {
          GCtrace *P = traceref(J, pno);
          if (P && P != &J->cur && exitno < P->nsnap &&
              !sj_pic_find(P, exitno)) {
            if (P->mcode && C->mcode)
              lj_asm_repatchexit(J, P, C->mcode, exitstub_addr(J, exitno));
            P->snap[exitno].count = 0;
          }
        }
      }
    }
  }

  /* Phase A2.3: unlink dead side traces from surviving roots' nextside chains,
  ** decrement nchild, and reopen active PIC hubs if nchild drops below cap.
  */
  for (i = 1; i < N; i++) {
    if (!dead[i]) {
      GCtrace *R = traceref(J, i);
      if (R && R != &J->cur && R->root == 0 && R->nextside) {
        uint16_t old_nchild = R->nchild;
        TraceNo1 *linkp = &R->nextside;
        while (*linkp) {
          TraceNo sno = *linkp;
          GCtrace *S = (sno < N) ? traceref(J, sno) : NULL;
          if (!S || dead[sno]) {
            *linkp = S ? S->nextside : 0;
            if (R->nchild > 0) R->nchild--;
          } else {
            linkp = &S->nextside;
          }
        }
#if LJ_TARGET_X64 && LJ_GC64
        if (R->nchild < old_nchild &&
            (int32_t)(R->nchild + 1) < sj_pic_maxside(J)) {
          TraceNo tno = i;
          while (tno && tno < N) {
            GCtrace *P = traceref(J, tno);
            SJPIC *pic;
            if (!P || P == &J->cur) break;
            for (pic = P->sj_pic; pic; pic = pic->next) {
              if (pic->stub != NULL && pic->count < SJPIC_MAX &&
                  pic->exitno < P->nsnap &&
                  P->snap[pic->exitno].count == SNAPCOUNT_DONE) {
                P->snap[pic->exitno].count = 0;
              }
            }
            tno = P->nextside;
          }
        }
#else
        UNUSED(old_nchild);
#endif
      }
    }
  }
#endif

  /* Phase A2.4: splice dead nodes out of surviving pt->trace & nextroot chains
  ** while J->trace[] is intact.
  */
  for (i = 1; i < N; i++) {
    if (!dead[i]) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        if (T->root == 0 && gcref(T->startpt)) {
          GCproto *pt = &gcref(T->startpt)->pt;
          TraceNo nxt = pt->trace;
          while (nxt && nxt < N && (dead[nxt] || !traceref(J, nxt))) {
            GCtrace *D = traceref(J, nxt);
            nxt = (D && D != &J->cur) ? D->nextroot : 0;
          }
          pt->trace = (nxt < N) ? (TraceNo1)nxt : 0;
        }
        if (T->nextroot) {
          TraceNo nxt = T->nextroot;
          while (nxt && nxt < N && (dead[nxt] || !traceref(J, nxt))) {
            GCtrace *D = traceref(J, nxt);
            nxt = (D && D != &J->cur) ? D->nextroot : 0;
          }
          T->nextroot = (nxt < N) ? (TraceNo1)nxt : 0;
        }
      }
    }
  }

  /* Phase B: free MCode spans & SJPIC tables, clear J->trace[] slots. */
  for (i = 1; i < N; i++) {
    if (dead[i]) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        lj_gdbjit_deltrace(J, T);
        if (T->mcode && T->sj_mcode_alloc_sz) {
#ifdef LUA_USE_ASSERT
          {
            uintptr_t lo = (uintptr_t)T->mcode;
            uintptr_t hi = lo + (uintptr_t)T->sj_mcode_alloc_sz;
            TraceNo k;
            for (k = 1; k < N; k++) {
              GCtrace *S = (!dead[k]) ? traceref(J, k) : NULL;
              SJPIC *sp;
              if (!S || S == &J->cur) continue;
              for (sp = S->sj_pic; sp; sp = sp->next) {
                uintptr_t fm = (uintptr_t)sp->first_mcode;
                lj_assertJ(!(fm >= lo && fm < hi),
                           "dangling SJPIC first_mcode into freed trace %u", i);
                if (sp->entries && sp->bits) {
                  uint32_t j, sz = 1u << sp->bits;
                  for (j = 0; j < sz; j++) {
                    uintptr_t tg = (uintptr_t)sp->entries[j].target;
                    lj_assertJ(sp->entries[j].key == 0 || !(tg >= lo && tg < hi),
                               "dangling SJPIC target into freed trace %u", i);
                  }
                }
              }
            }
          }
#endif
          lj_mcode_free_block(J, T->mcode, T->sj_mcode_alloc_sz);
          T->mcode = NULL;
          T->szmcode = 0;
          T->sj_mcode_alloc_sz = 0;
        }
        if (T->sj_mcode_kbot && T->sj_mcode_kbot_sz) {
          lj_mcode_free_block(J, T->sj_mcode_kbot, T->sj_mcode_kbot_sz);
          T->sj_mcode_kbot = NULL;
          T->sj_mcode_kbot_sz = 0;
        }
        {
          SJPIC *pic = T->sj_pic;
          T->sj_pic = NULL;
          while (pic) {
            SJPIC *next = pic->next;
            if (pic->stub && pic->stub_alloc_sz)
              lj_mcode_free_block(J, pic->stub, pic->stub_alloc_sz);
            sj_pic_free_one(pic);
            pic = next;
          }
        }
        T->traceno = T->link = 0;
        T->nextroot = T->nextside = 0;
        if (isblack(obj2gco(T)))
          makewhite(g, obj2gco(T));
        setgcrefnull(J->trace[i]);
        if (i < J->freetrace)
          J->freetrace = i;
      }
    }
  }

  /* Phase C: detach evicted stitch targets & nextroot chains on survivors. */
  for (i = 1; i < N; i++) {
    if (!dead[i]) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        if (T->linktype == LJ_TRLINK_STITCH && T->link &&
            (T->link >= N || dead[T->link]))
          T->link = 0;
        if (T->nextroot && (T->nextroot >= N || dead[T->nextroot]))
          T->nextroot = 0;
      }
    }
  }

  /* Phase D: reclaim completely empty MCode slabs. */
  lj_mcode_reclaim(J);
  free(dead);
}
#endif

/* Flush all traces. */
int lj_trace_flushall(lua_State *L)
{
  jit_State *J = L2J(L);
  ptrdiff_t i;
  if ((J2G(J)->hookmask & HOOK_GC)) {
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_prof_vm_flag))
      sj_prof_set_flush_reason(J, SJ_PROF_FLUSH_UNKNOWN);
#endif
    return 1;
  }
#ifdef STARVEJIT
  if (LJ_UNLIKELY(J2G(J)->sj_ccall_depth > 0 || tvref(J2G(J)->jit_base) != NULL)) {
    J2G(J)->sj_ccall_force_exit = 1;
    J2G(J)->sj_ccall_need_flush = 1;
    return 0;
  }
  if (LJ_UNLIKELY(sj_prof_vm_flag))
    sj_prof_trace_flush_begin(J);
#endif
#ifdef SJ_VERIFIER
  lj_assertJ(J2G(J)->sj_ccall_depth == 0 && tvref(J2G(J)->jit_base) == NULL,
             "VERIFIER#2: lj_trace_flushall past guard while in JIT/Direct-Bridge");
#endif
  for (i = (ptrdiff_t)J->sizetrace-1; i > 0; i--) {
    GCtrace *T = traceref(J, i);
    if (T) {
      if (T->root == 0)
	trace_flushroot(J, T);
      lj_gdbjit_deltrace(J, T);
#ifdef STARVEJIT
      {
        SJPIC *pic = T->sj_pic;
        T->sj_pic = NULL;
        while (pic) {
          SJPIC *next = pic->next;
          sj_pic_free_one(pic);
          pic = next;
        }
      }
      T->mcode = NULL;
      T->szmcode = 0;
      T->sj_mcode_alloc_sz = 0;
      T->sj_mcode_kbot = NULL;
      T->sj_mcode_kbot_sz = 0;
#endif
      T->traceno = T->link = 0;  /* Blacklist the link for cont_stitch. */
#ifdef STARVEJIT
      if ((J2G(J)->gc.state == GCStrmark || J2G(J)->gc.state == GCSatomic) &&
          isblack(obj2gco(T)))
        makewhite(J2G(J), obj2gco(T));
#endif
      setgcrefnull(J->trace[i]);
    }
  }
  J->cur.traceno = 0;
  J->freetrace = 0;
  /* Clear penalty cache. */
  memset(J->penalty, 0, sizeof(J->penalty));
  memset(J->sj_hetero_pc, 0, sizeof(J->sj_hetero_pc));
  J->sj_hetero_slot = 0;
#ifdef STARVEJIT
  J2GG(J)->sj_diag_traces_flushed++;
  memset(J->sj_hrefk_seen, 0, sizeof(J->sj_hrefk_seen));
#endif
  /* Free the whole machine code and invalidate all exit stub groups. */
  lj_mcode_free(J);
  memset(J->exitstubgroup, 0, sizeof(J->exitstubgroup));
  lj_vmevent_send(J2G(J), TRACE,
    setstrV(V, V->top++, lj_str_newlit(V, "flush"));
  );
  return 0;
}

/* Initialize JIT compiler state. */
void lj_trace_initstate(global_State *g)
{
  jit_State *J = G2J(g);
  TValue *tv;

  /* Initialize aligned SIMD constants. */
  J->sj_epoch = 1;
  J->sj_evict_retry = 0;
#ifdef STARVEJIT
  J->sj_frame_start_ns = 0;
  J->sj_frame_compile_ns = 0;
  J->sj_frame_compiles = 0;
  J->sj_frame_budget_ns = 0ULL;  /* Disabled by default; opt-in via STARVEJIT_JIT_FRAME_BUDGET_US. */
  {
    const char *benv = getenv("STARVEJIT_JIT_FRAME_BUDGET_US");
    if (benv && benv[0] != '\0') {
      char *endp = NULL;
      unsigned long long us = strtoull(benv, &endp, 10);
      if (endp && endp != benv) {
        if (us == 0ULL)
          J->sj_frame_budget_ns = 0ULL;
        else if (us > 60000000ULL)
          J->sj_frame_budget_ns = 60000000000ULL;
        else
          J->sj_frame_budget_ns = (uint64_t)us * 1000ULL;
      }
    }
  }
#endif
  tv = LJ_KSIMD(J, LJ_KSIMD_ABS);
  tv[0].u64 = U64x(7fffffff,ffffffff);
  tv[1].u64 = U64x(7fffffff,ffffffff);
  tv = LJ_KSIMD(J, LJ_KSIMD_NEG);
  tv[0].u64 = U64x(80000000,00000000);
  tv[1].u64 = U64x(80000000,00000000);

  /* Initialize 32/64 bit constants. */
#if LJ_TARGET_X64 || LJ_TARGET_MIPS64
  J->k64[LJ_K64_M2P64].u64 = U64x(c3f00000,00000000);
#endif
#if LJ_TARGET_X86ORX64
  J->k64[LJ_K64_TOBIT].u64 = U64x(43380000,00000000);
  J->k64[LJ_K64_2P64].u64 = U64x(43f00000,00000000);
#endif
#if LJ_TARGET_MIPS64
  J->k64[LJ_K64_2P63].u64 = U64x(43e00000,00000000);
#endif
#if LJ_TARGET_MIPS
  J->k64[LJ_K64_2P31].u64 = U64x(41e00000,00000000);
#endif

#if LJ_TARGET_X86ORX64 || LJ_TARGET_MIPS64
  J->k32[LJ_K32_M2P64] = 0xdf800000;
#endif
#if LJ_TARGET_MIPS64
  J->k32[LJ_K32_2P63] = 0x5f000000;
#endif
#if LJ_TARGET_PPC
  J->k32[LJ_K32_2P52_2P31] = 0x59800004;
  J->k32[LJ_K32_2P52] = 0x59800000;
#endif
#if LJ_TARGET_PPC
  J->k32[LJ_K32_2P31] = 0x4f000000;
#endif

#if LJ_TARGET_PPC || LJ_TARGET_MIPS32
  J->k32[LJ_K32_VM_EXIT_HANDLER] = (uintptr_t)(void *)lj_vm_exit_handler;
  J->k32[LJ_K32_VM_EXIT_INTERP] = (uintptr_t)(void *)lj_vm_exit_interp;
#endif
#if LJ_TARGET_ARM64 || LJ_TARGET_MIPS64
  J->k64[LJ_K64_VM_EXIT_HANDLER].u64 = (uintptr_t)lj_ptr_sign((void *)lj_vm_exit_handler, 0);
  J->k64[LJ_K64_VM_EXIT_INTERP].u64 = (uintptr_t)lj_ptr_sign((void *)lj_vm_exit_interp, 0);
#endif
}

/* Free everything associated with the JIT compiler state. */
void lj_trace_freestate(global_State *g)
{
  jit_State *J = G2J(g);
#ifdef LUA_USE_ASSERT
  {  /* This assumes all traces have already been freed. */
    ptrdiff_t i;
    for (i = 1; i < (ptrdiff_t)J->sizetrace; i++)
      lj_assertG(i == (ptrdiff_t)J->cur.traceno || traceref(J, i) == NULL,
		 "trace still allocated");
  }
#endif
  lj_mcode_free(J);
#ifdef STARVEJIT
  lj_mcode_huge_free_all(J);
#endif
  lj_mem_freevec(g, J->snapmapbuf, J->sizesnapmap, SnapEntry);
  lj_mem_freevec(g, J->snapbuf, J->sizesnap, SnapShot);
#ifdef STARVEJIT
  if (J->sj_tc_ovfbuf)
    lj_mem_freevec(g, J->sj_tc_ovfbuf, J->sj_sizetcovf, SJSnapTcOvf);
#endif
  lj_mem_freevec(g, J->irbuf + J->irbotlim, J->irtoplim - J->irbotlim, IRIns);
  lj_mem_freevec(g, J->trace, J->sizetrace, GCRef);
#ifdef STARVEJIT
  if (J->sj_ccall_ht)
    lj_mem_freevec(g, J->sj_ccall_ht, SJ_CCALL_HTSIZE, SJCCallEntry);
#endif
}

/* -- Penalties and blacklisting ------------------------------------------ */

/* Blacklist a bytecode instruction. */
static void blacklist_pc(GCproto *pt, BCIns *pc)
{
  if (bc_op(*pc) == BC_ITERN) {
    BCIns *isnext = pc+1+bc_j(pc[1]);
    if (bc_op(*isnext) == BC_ISNEXT) {
      setbc_op(isnext, BC_JMP);
      setbc_op(pc, BC_ITERC);
    } else {  /* Cannot despecialize table.foreach() loop. */
      pt->flags |= PROTO_NOJIT;  /* Disable JIT for the builtin. */
    }
  } else {
    setbc_op(pc, (int)bc_op(*pc)+(int)BC_ILOOP-(int)BC_LOOP);
    pt->flags |= PROTO_ILOOP;
  }
}

/* Penalize a bytecode instruction. */
static void penalty_pc(jit_State *J, GCproto *pt, BCIns *pc, TraceError e)
{
  uint32_t i, val = PENALTY_MIN;
#ifdef STARVEJIT
  uint32_t base = sj_pc_setbase(pc, PENALTY_SLOTS / PENALTY_WAYS, PENALTY_WAYS);
  uint32_t empty = PENALTY_SLOTS;
  for (i = base; i < base + PENALTY_WAYS; i++) {
    const BCIns *epc = mref(J->penalty[i].pc, const BCIns);
    if (epc == pc) {  /* Cache slot found? */
      /* First try to bump its hotcount several times. */
      val = ((uint32_t)J->penalty[i].val << 1) +
	    (lj_prng_u64(&J2G(J)->prng) & ((1u<<PENALTY_RNDBITS)-1));
      if (val > PENALTY_MAX) {
	blacklist_pc(pt, pc);  /* Blacklist it, if that didn't help. */
	setmref(J->penalty[i].pc, NULL);  /* Free slot for reuse. */
	J->penalty[i].val = 0;
	J->penalty[i].reason = 0;
	return;
      }
      goto setpenalty;
    } else if (epc == NULL && empty == PENALTY_SLOTS) {
      empty = i;
    }
  }
  /* Assign an empty way or evict round-robin within the 4-way set. */
  if (empty < PENALTY_SLOTS) {
    i = empty;
  } else {
    i = base + (J->penaltyslot & (PENALTY_WAYS - 1));
    J->penaltyslot++;
  }
  setmref(J->penalty[i].pc, pc);
#else
  for (i = 0; i < PENALTY_SLOTS; i++)
    if (mref(J->penalty[i].pc, const BCIns) == pc) {  /* Cache slot found? */
      /* First try to bump its hotcount several times. */
      val = ((uint32_t)J->penalty[i].val << 1) +
	    (lj_prng_u64(&J2G(J)->prng) & ((1u<<PENALTY_RNDBITS)-1));
      if (val > PENALTY_MAX) {
	blacklist_pc(pt, pc);  /* Blacklist it, if that didn't help. */
	return;
      }
      goto setpenalty;
    }
  /* Assign a new penalty cache slot. */
  i = J->penaltyslot;
  J->penaltyslot = (J->penaltyslot + 1) & (PENALTY_SLOTS-1);
  setmref(J->penalty[i].pc, pc);
#endif
setpenalty:
  J->penalty[i].val = (uint16_t)val;
  J->penalty[i].reason = e;
  hotcount_set(J2GG(J), pc+1, val);
}

/* -- Trace compiler state machine ---------------------------------------- */

/* Start tracing. */
static void trace_start(jit_State *J)
{
  TraceNo traceno;
  GCproto *start_pt = J->pt;
#ifdef STARVEJIT
  if (!start_pt && J->parent != 0 && bc_op(*J->pc) == BC_FUNCC &&
      frame_islua(J->L->base - 1)) {
    TValue *pframe = frame_prevl(J->L->base - 1);
    if (pframe > tvref(J->L->stack) && isluafunc(frame_func(pframe)))
      start_pt = funcproto(frame_func(pframe));
  }
  if (!start_pt || (start_pt->flags & PROTO_NOJIT)) {  /* JIT disabled for this proto? */
#else
  if ((J->pt->flags & PROTO_NOJIT)) {  /* JIT disabled for this proto? */
#endif
    if (J->parent == 0 && J->exitno == 0 && bc_op(*J->pc) != BC_ITERN) {
      /* Lazy bytecode patching to disable hotcount events. */
      lj_assertJ(bc_op(*J->pc) == BC_FORL || bc_op(*J->pc) == BC_ITERL ||
		 bc_op(*J->pc) == BC_LOOP || bc_op(*J->pc) == BC_FUNCF,
		 "bad hot bytecode %d", bc_op(*J->pc));
      setbc_op(J->pc, (int)bc_op(*J->pc)+(int)BC_ILOOP-(int)BC_LOOP);
      J->pt->flags |= PROTO_ILOOP;
    }
    J->state = LJ_TRACE_IDLE;  /* Silently ignored. */
    return;
  }

  /* Ensuring forward progress for BC_ITERN can trigger hotcount again. */
  if (!J->parent && bc_op(*J->pc) == BC_JLOOP) {  /* Already compiled. */
    J->state = LJ_TRACE_IDLE;  /* Silently ignored. */
    return;
  }

#ifdef STARVEJIT
  if (J->parent == 0 && start_pt != NULL) {
    BCOp sop = bc_op(*J->pc);
    if (sop == BC_FORL || sop == BC_ITERL || sop == BC_ITERN || sop == BC_LOOP)
      start_pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_LOOP_TRIED;
  }
#endif

  /* Get a new trace number. */
  J->sj_evict_retry = 0;
#ifdef STARVEJIT
  J->sj_mcres_minneed = 0;
#endif
  traceno = trace_findfree(J);
  if (LJ_UNLIKELY(traceno == 0)) {  /* No free trace? */
    lj_assertJ((J2G(J)->hookmask & HOOK_GC) == 0,
	       "recorder called from GC hook");
    if (lj_trace_evict_cold(J, 0))
      traceno = trace_findfree(J);
    if (LJ_UNLIKELY(traceno == 0)) {
#ifdef STARVEJIT
      if (LJ_UNLIKELY(sj_prof_vm_flag))
        sj_prof_set_flush_reason(J, SJ_PROF_FLUSH_MAXTRACE);
#endif
      lj_trace_flushall(J->L);
      J->state = LJ_TRACE_IDLE;  /* Silently ignored. */
      return;
    }
  }
  setgcrefp(J->trace[traceno], &J->cur);

  /* Setup enough of the current trace to be able to send the vmevent. */
  memset(&J->cur, 0, sizeof(GCtrace));
  J->cur.traceno = traceno;
  J->cur.nins = J->cur.nk = REF_BASE;
  J->cur.ir = J->irbuf;
  J->cur.snap = J->snapbuf;
  J->cur.snapmap = J->snapmapbuf;
#ifdef STARVEJIT
  J->cur.sj_tc_ovf = J->sj_tc_ovfbuf;
  J->cur.sj_tc_ovf_len = 0;
#endif
  J->mergesnap = 0;
  J->needsnap = 0;
  J->bcskip = 0;
  J->guardemit.irt = 0;
  J->postproc = LJ_POST_NONE;
  lj_resetsplit(J);
  J->retryrec = 0;
  J->ktrace = 0;
#ifdef STARVEJIT
  J->sj_tc_rec_len = 0;
#endif
  setgcref(J->cur.startpt, obj2gco(start_pt));
#ifdef STARVEJIT
  if (!J->pt && frame_islua(J->L->base - 1))
    setmref(J->cur.startpc, frame_pc(J->L->base - 1) - 1);
#endif

  lj_vmevent_send_(J2G(J), TRACE,
    TValue savetv = J2G(J)->tmptv;
    TValue savetv2 = J2G(J)->tmptv2;
    TraceNo parent = J->parent;
    ExitNo exitno = J->exitno;
    setstrV(V, V->top++, lj_str_newlit(V, "start"));
    setintV(V->top++, traceno);
    setfuncV(V, V->top++, J->fn);
    setintV(V->top++, J->pt ? (int32_t)proto_bcpos(J->pt, J->pc) : -1);
    if (J->parent) {
      setintV(V->top++, J->parent);
      setintV(V->top++, J->exitno);
    } else {
      BCOp op = bc_op(*J->pc);
      if (op == BC_CALLM || op == BC_CALL || op == BC_ITERC) {
	setintV(V->top++, J->exitno);  /* Parent of stitched trace. */
	setintV(V->top++, -1);
      }
    }
  ,
    J2G(J)->tmptv = savetv;
    J2G(J)->tmptv2 = savetv2;
    J->parent = parent;
    J->exitno = exitno;
  );
#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_prof_vm_flag))
    sj_prof_trace_record_begin(J);
#endif
  lj_record_setup(J);
#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_prof_vm_flag))
    sj_prof_trace_record_setup_end(J);
#endif
}

#if LJ_TARGET_X64 && LJ_GC64
/* Allocate or grow PIC open-addressed hash table to (1 << new_bits) slots. */
static int sj_pic_grow(SJPIC *pic, uint8_t new_bits)
{
  uint32_t new_size, new_mask;
  SJPICEntry *new_entries;
  GCRef *new_anchors;
  TraceNo1 *new_entry_tr;
  if (new_bits < SJPIC_INIT_BITS || new_bits > SJPIC_MAX_BITS)
    return 0;
  new_size = 1u << new_bits;
  new_mask = new_size - 1u;
  new_entries = (SJPICEntry *)calloc(new_size, sizeof(SJPICEntry));
  new_anchors = (GCRef *)calloc(new_size, sizeof(GCRef));
  new_entry_tr = (TraceNo1 *)calloc(new_size, sizeof(TraceNo1));
  if (!new_entries || !new_anchors || !new_entry_tr) {
    free(new_entries);
    free(new_anchors);
    free(new_entry_tr);
    return 0;
  }
  if (pic->entries && pic->bits) {
    uint32_t old_size = 1u << pic->bits;
    uint32_t i;
    for (i = 0; i < old_size; i++) {
      uintptr_t k = pic->entries[i].key;
      if (k != 0) {
        uint32_t slot = (((uint32_t)k * 0x9e3779b1u) >> (32 - new_bits)) & new_mask;
        uint32_t j;
        for (j = 0; j < new_size; j++) {
          uint32_t idx = (slot + j) & new_mask;
          if (new_entries[idx].key == 0) {
            new_entries[idx] = pic->entries[i];
            new_anchors[idx] = pic->anchors[i];
            new_entry_tr[idx] = pic->entry_tr[i];
            break;
          }
        }
      }
    }
    free(pic->entries);
    free(pic->anchors);
    free(pic->entry_tr);
  }
  pic->entries = new_entries;
  pic->anchors = new_anchors;
  pic->entry_tr = new_entry_tr;
  pic->bits = new_bits;
  pic->shift = (uint8_t)(32u - new_bits - 4u);
  pic->mask_bytes = new_mask << 4;
  return 1;
}

#ifdef STARVEJIT
/* Prevent dynamic closure factories (many closures sharing the same GCproto*
** or C function pointer with nupvalues > 0) from flooding SJPIC slots and
** pinning large captured object graphs. Distinct classes/methods have distinct
** GCproto or c.f pointers and retain full SJPIC_MAX capacity.
*/
#define SJPIC_SAME_CLOSURE_MAX	4

static int sj_pic_closure_capped(const SJPIC *pic, GCobj *anchor)
{
  if (!anchor || anchor->gch.gct != ~LJ_TFUNC || !pic->anchors || !pic->bits)
    return 0;
  {
    GCfunc *fn = gco2func(anchor);
    uint32_t i, sz = 1u << pic->bits, same = 0;
    if (isluafunc(fn)) {
      GCproto *pt;
      if (fn->l.nupvalues == 0) return 0;
      pt = funcproto(fn);
      for (i = 0; i < sz; i++) {
        GCobj *a = gcref(pic->anchors[i]);
        if (a && a->gch.gct == ~LJ_TFUNC && isluafunc(gco2func(a)) &&
            gco2func(a)->l.nupvalues > 0 && funcproto(gco2func(a)) == pt) {
          if (++same >= SJPIC_SAME_CLOSURE_MAX)
            return 1;
        }
      }
    } else {
      lua_CFunction cf;
      if (fn->c.nupvalues == 0) return 0;
      cf = fn->c.f;
      for (i = 0; i < sz; i++) {
        GCobj *a = gcref(pic->anchors[i]);
        if (a && a->gch.gct == ~LJ_TFUNC && iscfunc(gco2func(a)) &&
            gco2func(a)->c.nupvalues > 0 && gco2func(a)->c.f == cf) {
          if (++same >= SJPIC_SAME_CLOSURE_MAX)
            return 1;
        }
      }
    }
  }
  return 0;
}

/* Check whether key is already registered in pic (bimorphic or active hash). */
static int sj_pic_has_key(const SJPIC *pic, uintptr_t key)
{
  if (!pic || key == 0)
    return 0;
  if (pic->stub == NULL)
    return (pic->first_key == key);
  if (pic->entries && pic->bits) {
    uint32_t sz = 1u << pic->bits;
    uint32_t mask = sz - 1u;
    uint32_t slot = (((uint32_t)key * 0x9e3779b1u) >> (32 - pic->bits)) & mask;
    uint32_t i;
    for (i = 0; i < sz; i++) {
      uintptr_t k = pic->entries[(slot + i) & mask].key;
      if (k == key) return 1;
      if (k == 0) return 0;
    }
  }
  return 0;
}
#endif

/* Insert (key -> target) + GC anchor + exact TraceNo1 into PIC hash table.
** Returns 1 if inserted/updated, 0 if rejected/capped/OOM.
*/
static int sj_pic_insert(jit_State *J, GCtrace *P, SJPIC *pic,
                         uintptr_t key, MCode *target, GCobj *anchor,
                         TraceNo1 tr)
{
  uint32_t size, mask, slot, i;
  if (!pic->entries || !pic->anchors || !pic->entry_tr || pic->bits == 0) {
    if (!sj_pic_grow(pic, SJPIC_INIT_BITS)) return 0;
  }
  size = 1u << pic->bits;
  mask = size - 1u;
  slot = (((uint32_t)key * 0x9e3779b1u) >> (32 - pic->bits)) & mask;
  for (i = 0; i < size; i++) {
    uint32_t idx = (slot + i) & mask;
    SJPICEntry *e = &pic->entries[idx];
    if (e->key == key) {
      e->target = target;
      pic->entry_tr[idx] = tr;
      if (anchor) {
        setgcrefp(pic->anchors[idx], anchor);
        lj_gc_objbarrier(J->L, P, anchor);
      } else {
        setgcrefnull(pic->anchors[idx]);
      }
      return 1;
    }
    if (e->key == 0)
      break;
  }
#ifdef STARVEJIT
  if (sj_pic_closure_capped(pic, anchor)) return 0;
#endif
  if (pic->count >= SJPIC_MAX) return 0;
  if ((uint32_t)(pic->count + 1u) > (size >> 1)) {
    if (pic->bits >= SJPIC_MAX_BITS || !sj_pic_grow(pic, (uint8_t)(pic->bits + 1u)))
      return 0;
    size = 1u << pic->bits;
    mask = size - 1u;
    slot = (((uint32_t)key * 0x9e3779b1u) >> (32 - pic->bits)) & mask;
  }
  for (i = 0; i < size; i++) {
    uint32_t idx = (slot + i) & mask;
    SJPICEntry *e = &pic->entries[idx];
    if (e->key == 0) {
      e->target = target;
      pic->entry_tr[idx] = tr;
      if (anchor) {
        setgcrefp(pic->anchors[idx], anchor);
        lj_gc_objbarrier(J->L, P, anchor);
      } else {
        setgcrefnull(pic->anchors[idx]);
      }
      e->key = key;
      pic->count++;
      return 1;
    }
  }
  return 0;
}
#endif

/* Stop tracing. */
static void trace_stop(jit_State *J)
{
  BCIns *pc = mref(J->cur.startpc, BCIns);
  BCOp op = bc_op(J->cur.startins);
  GCproto *pt = &gcref(J->cur.startpt)->pt;
  TraceNo traceno = J->cur.traceno;
  GCtrace *T = J->curfinal;
  MCode *commit_top = J->cur.mcode;

  switch (op) {
  case BC_FORL:
    setbc_op(pc+bc_j(J->cur.startins), BC_JFORI);  /* Patch FORI, too. */
    /* fallthrough */
  case BC_LOOP:
  case BC_ITERL:
  case BC_FUNCF:
    /* Patch bytecode of starting instruction in root trace. */
    setbc_op(pc, (int)op+(int)BC_JLOOP-(int)BC_LOOP);
    setbc_d(pc, traceno);
  addroot:
    /* Add to root trace chain in prototype. */
    J->cur.nextroot = pt->trace;
    pt->trace = (TraceNo1)traceno;
    break;
  case BC_ITERN:
  case BC_RET:
  case BC_RET0:
  case BC_RET1:
    *pc = BCINS_AD(BC_JLOOP, J->cur.snap[0].nslots, traceno);
    goto addroot;
  case BC_JMP: {
    GCtrace *P = traceref(J, J->parent);
    SnapShot *snap = &P->snap[J->exitno];
    /* Patch exit branch in parent to side trace entry (or O(1) PIC hub). */
    lj_assertJ(J->parent != 0 && J->cur.root != 0, "not a side trace");
#if LJ_TARGET_X64 && LJ_GC64
    {
      SJPIC *pic = sj_pic_find(P, J->exitno);
      GCtrace *root = traceref(J, J->cur.root);
      int can_reopen = ((int32_t)(root->nchild + 1) < sj_pic_maxside(J));
      GCobj *anchor = gcref(J->cur.sj_pic_anchor);
      if (pic) {
        int key_ok = (J->cur.sj_pic_key != 0) &&
                     (pic->kind == 1 || J->cur.sj_pic_is_lua);
        uintptr_t key = key_ok ? J->cur.sj_pic_key : 0;
        if (pic->stub == NULL) {
          /* Promote bimorphic call site -> O(1) x64 PIC dispatch hub! */
          if (key != 0 && key != pic->first_key && sj_pic_grow(pic, SJPIC_INIT_BITS)) {
            MCode *stub = lj_asm_pic_emit(J, pic, exitstub_addr(J, J->exitno),
                                          J->cur.mcode,
#ifdef STARVEJIT
                                          J->sj_mcres_bot
#else
                                          J->mcbot
#endif
                                          );
            if (stub) {
              pic->stub = stub;
#ifdef STARVEJIT
              pic->stub_alloc_sz = (MSize)((char *)J->cur.mcode - (char *)stub);
#endif
              sj_pic_insert(J, P, pic, pic->first_key, pic->first_mcode,
                            gcref(pic->first_anchor), pic->first_tr);
              sj_pic_insert(J, P, pic, key, J->cur.mcode, anchor,
                            (TraceNo1)traceno);
              lj_asm_repatchexit(J, P, pic->first_mcode, stub);
              setgcrefnull(pic->first_anchor);
              pic->first_mcode = NULL;
              pic->first_key = 0;
              pic->first_tr = 0;
              commit_top = stub;
              J->cur.sj_pic_hub = (TraceNo1)J->parent;
              J->cur.sj_pic_exit = (uint16_t)J->exitno;
              snap->count = (pic->count < SJPIC_MAX && can_reopen)
                              ? 0 : SNAPCOUNT_DONE;
#ifdef STARVEJIT
              if (LJ_UNLIKELY(sj_prof_vm_flag))
                sj_prof_pic_event(J, J->parent, J->exitno, SJ_PROF_PIC_EV_PROMOTE, pic->count);
#endif
              goto pic_done;
            }
            free(pic->entries);
            free(pic->anchors);
            free(pic->entry_tr);
            pic->entries = NULL;
            pic->anchors = NULL;
            pic->entry_tr = NULL;
            pic->bits = 0;
            pic->shift = 0;
            pic->mask_bytes = 0;
          }
          snap->count = SNAPCOUNT_DONE;
#ifdef STARVEJIT
          if (LJ_UNLIKELY(sj_prof_vm_flag))
            sj_prof_pic_event(J, J->parent, J->exitno, SJ_PROF_PIC_EV_CLOSE, pic->count);
#endif
          goto pic_discard;
        } else {
          /* Active PIC hub: install new polymorphic class directly in table. */
          if (key != 0 && pic->count < SJPIC_MAX) {
#ifdef STARVEJIT
            uint16_t prev_cnt = pic->count;
#endif
            int inserted = sj_pic_insert(J, P, pic, key, J->cur.mcode, anchor,
                                         (TraceNo1)traceno);
            if (!inserted) {
#ifdef STARVEJIT
              int capped = sj_pic_closure_capped(pic, anchor);
              snap->count = (capped && pic->count < SJPIC_MAX && can_reopen)
                              ? 0 : SNAPCOUNT_DONE;
              if (LJ_UNLIKELY(sj_prof_vm_flag))
                sj_prof_pic_event(J, J->parent, J->exitno,
                                  (pic->count >= SJPIC_MAX) ? SJ_PROF_PIC_EV_FULL : SJ_PROF_PIC_EV_CLOSE,
                                  pic->count);
#else
              snap->count = SNAPCOUNT_DONE;
#endif
              goto pic_discard;
            }
            J->cur.sj_pic_hub = (TraceNo1)J->parent;
            J->cur.sj_pic_exit = (uint16_t)J->exitno;
            snap->count = (pic->count < SJPIC_MAX && can_reopen)
                            ? 0 : SNAPCOUNT_DONE;
#ifdef STARVEJIT
            if (LJ_UNLIKELY(sj_prof_vm_flag)) {
              if (pic->count > prev_cnt)
                sj_prof_pic_event(J, J->parent, J->exitno, SJ_PROF_PIC_EV_INSERT, pic->count);
              if (pic->count >= SJPIC_MAX)
                sj_prof_pic_event(J, J->parent, J->exitno, SJ_PROF_PIC_EV_FULL, pic->count);
            }
#endif
          } else {
            snap->count = SNAPCOUNT_DONE;
#ifdef STARVEJIT
            if (LJ_UNLIKELY(sj_prof_vm_flag))
              sj_prof_pic_event(J, J->parent, J->exitno,
                                (pic->count >= SJPIC_MAX) ? SJ_PROF_PIC_EV_FULL : SJ_PROF_PIC_EV_CLOSE,
                                pic->count);
#endif
            goto pic_discard;
          }
          goto pic_done;
        }
      } else if (J->cur.linktype == LJ_TRLINK_INTERP &&
                 snap->sj_pic_kind != 0 && snap->sj_pic_reg < 16 &&
                 J->cur.sj_pic_key != 0 &&
                 (snap->sj_pic_kind == 1 || J->cur.sj_pic_is_lua)) {
        /* 1st child at a PIC-capable exit aborted tryside times -> emit
        ** LJ_TRLINK_INTERP behind an O(1) PIC stub right away so this single
        ** aborting class cannot poison the hub for future healthy classes!
        */
        SJPIC *npic = (SJPIC *)calloc(1, sizeof(SJPIC));
        if (npic) {
          MCode *stub = NULL;
          npic->exitno = J->exitno;
          npic->kind = snap->sj_pic_kind;
          npic->reg = snap->sj_pic_reg;
          if (sj_pic_grow(npic, SJPIC_INIT_BITS)) {
            stub = lj_asm_pic_emit(J, npic, exitstub_addr(J, J->exitno),
                                   J->cur.mcode,
#ifdef STARVEJIT
                                   J->sj_mcres_bot
#else
                                   J->mcbot
#endif
                                   );
          }
          if (stub) {
            npic->stub = stub;
#ifdef STARVEJIT
            npic->stub_alloc_sz = (MSize)((char *)J->cur.mcode - (char *)stub);
#endif
            npic->next = P->sj_pic;
            P->sj_pic = npic;
            sj_pic_insert(J, P, npic, J->cur.sj_pic_key, J->cur.mcode, anchor,
                          (TraceNo1)traceno);
            lj_asm_patchexit(J, P, J->exitno, stub);
            commit_top = stub;
            J->cur.sj_pic_hub = (TraceNo1)J->parent;
            J->cur.sj_pic_exit = (uint16_t)J->exitno;
            snap->count = can_reopen ? 0 : SNAPCOUNT_DONE;
#ifdef STARVEJIT
            if (LJ_UNLIKELY(sj_prof_vm_flag))
              sj_prof_pic_event(J, J->parent, J->exitno, SJ_PROF_PIC_EV_PROMOTE, npic->count);
#endif
            goto pic_done;
          }
          sj_pic_free_one(npic);
        }
      }
    }
#endif
    lj_asm_patchexit(J, P, J->exitno, J->cur.mcode);
    /* Avoid compiling a side trace twice (stack resizing uses parent exit). */
    snap->count = SNAPCOUNT_DONE;
#if LJ_TARGET_X64 && LJ_GC64
    if (snap->sj_pic_kind != 0 && snap->sj_pic_reg < 16) {
      int key_ok = (J->cur.sj_pic_key != 0) &&
                   (snap->sj_pic_kind == 1 || J->cur.sj_pic_is_lua);
      uintptr_t key = key_ok ? J->cur.sj_pic_key : 0;
      if (key != 0) {
        SJPIC *pic = (SJPIC *)calloc(1, sizeof(SJPIC));
        if (pic) {
          GCobj *anchor = gcref(J->cur.sj_pic_anchor);
          pic->exitno = J->exitno;
          pic->kind = snap->sj_pic_kind;
          pic->reg = snap->sj_pic_reg;
          pic->first_mcode = J->cur.mcode;
          pic->first_key = key;
          pic->first_tr = (TraceNo1)traceno;
          if (anchor) {
            setgcrefp(pic->first_anchor, anchor);
            lj_gc_objbarrier(J->L, P, anchor);
          }
          pic->next = P->sj_pic;
          P->sj_pic = pic;
          J->cur.sj_pic_hub = (TraceNo1)J->parent;
          J->cur.sj_pic_exit = (uint16_t)J->exitno;
#ifdef STARVEJIT
          if (LJ_UNLIKELY(sj_prof_vm_flag))
            sj_prof_pic_event(J, J->parent, J->exitno, SJ_PROF_PIC_EV_ARM, 1);
#endif
        }
      }
    }
  pic_done:
#endif
    if (J->cur.topslot > snap->topslot) snap->topslot = J->cur.topslot;
    /* Add to side trace chain in root trace. */
    {
      GCtrace *root = traceref(J, J->cur.root);
      root->nchild++;
      J->cur.nextside = root->nextside;
      root->nextside = (TraceNo1)traceno;
    }
    break;
#if LJ_TARGET_X64 && LJ_GC64
  pic_discard:
    /* Unlinked side trace (PIC promotion failed, capped, or full): abort
    ** MCode reservation and discard trace cleanly instead of leaking MCode.
    */
    lj_mcode_abort(J);
#ifdef STARVEJIT
    J->sj_mcres_minneed = 0;
#endif
    if (J->curfinal) {
      lj_trace_free(J2G(J), J->curfinal);
      J->curfinal = NULL;
    }
    J->postproc = LJ_POST_NONE;
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_prof_vm_flag))
      sj_prof_trace_abort(J, LJ_TRERR_GFAIL);
#endif
    setgcrefnull(J->trace[traceno]);
    if (traceno < J->freetrace)
      J->freetrace = traceno;
    J->cur.traceno = 0;
    J->cur.mcode = NULL;
    J->cur.szmcode = 0;
#ifdef STARVEJIT
    J->cur.sj_mcode_alloc_sz = 0;
#endif
    return;
#endif
  }
  case BC_CALLM:
  case BC_CALL:
  case BC_ITERC:
    /* Trace stitching: patch link of previous trace. */
    traceref(J, J->exitno)->link = traceno;
    break;
  default:
    lj_assertJ(0, "bad stop bytecode %d", op);
    break;
  }

  /* Commit new mcode only after all patching is done. */
  lj_mcode_commit(J, commit_top);
  J->postproc = LJ_POST_NONE;
  if (++J->sj_epoch == 0) J->sj_epoch = 1;
  J->cur.sj_epoch = J->sj_epoch;
  J->cur.sj_hits = 1;
#ifdef STARVEJIT
  J->cur.sj_done_exits = 0;
#endif
  if (J->cur.root) {
    GCtrace *root = traceref(J, J->cur.root);
    if (root) {
      root->sj_epoch = J->sj_epoch;
      if (root->sj_hits < 0x7fffffffu) root->sj_hits++;
    }
  }
  trace_save(J, T);
#ifdef STARVEJIT
#if SJ_PROF_MCODE
  if (gcref(T->startpt)) {
    GCproto *proto = &gcref(T->startpt)->pt;
    BCPos pc = proto_bcpos(proto, mref(T->startpc, const BCIns));
    if (pc < proto->sizebc)
      sj_prof_mcode(SJ_CODE_TRACE, T->traceno, T->mcode,
                    T->sj_mcode_alloc_sz ? T->sj_mcode_alloc_sz : T->szmcode,
                    proto, NULL, pc);
  }
#endif
  J->sj_frame_compiles++;
  {
    GG_State *GG = J2GG(J);
    GG->sj_diag_traces_compiled++;
    GG->sj_diag_last_trace_no = (uint32_t)T->traceno;
    if (gcref(T->startpt)) {
      GCproto *proto = &gcref(T->startpt)->pt;
      BCPos pc = proto_bcpos(proto, mref(T->startpc, const BCIns));
      BCLine line = (pc < proto->sizebc) ? lj_debug_line(proto, pc) : proto->firstline;
      const char *name = proto_chunknamestr(proto);
      snprintf(GG->sj_diag_last_trace_loc, sizeof(GG->sj_diag_last_trace_loc),
               "%s:%d", name ? name : "?", (int)line);
    }
  }
  if (LJ_UNLIKELY(sj_prof_vm_flag))
    sj_prof_trace_stop(J, T);
#endif

  lj_vmevent_send(J2G(J), TRACE,
    setstrV(V, V->top++, lj_str_newlit(V, "stop"));
    setintV(V->top++, traceno);
    setfuncV(V, V->top++, J->fn);
  );
}

/* Start a new root trace for down-recursion. */
static int trace_downrec(jit_State *J)
{
  /* Restart recording at the return instruction. */
  lj_assertJ(J->pt != NULL, "no active prototype");
  lj_assertJ(bc_isret(bc_op(*J->pc)), "not at a return bytecode");
  if (bc_op(*J->pc) == BC_RETM)
    return 0;  /* NYI: down-recursion with RETM. */
  J->parent = 0;
  J->exitno = 0;
  J->state = LJ_TRACE_RECORD;
  trace_start(J);
  return 1;
}

/* Abort tracing. */
static int trace_abort(jit_State *J)
{
  lua_State *L = J->L;
  TraceError e = LJ_TRERR_RECERR;
  TraceNo traceno;

  J->postproc = LJ_POST_NONE;
#ifdef STARVEJIT
  J2G(J)->sj_recording_ccall = 0;
  J2G(J)->sj_ccall_reentered = 0;
  J2G(J)->sj_rec_prop_bypass = 0;
#endif
  lj_mcode_abort(J);
  if (J->curfinal) {
    lj_trace_free(J2G(J), J->curfinal);
    J->curfinal = NULL;
  }
  if (tvisnumber(L->top-1))
    e = (TraceError)numberVint(L->top-1);
  if (e == LJ_TRERR_MCODELM) {
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_prof_vm_flag))
      sj_prof_trace_retry(J, e);
#endif
    L->top--;  /* Remove error object */
    J->state = LJ_TRACE_ASM;
    return 1;  /* Retry ASM with new MCode area. */
  }
#ifdef STARVEJIT
  J->sj_mcres_minneed = 0;
#endif
  /* Penalize or blacklist starting bytecode instruction. */
  if (J->parent == 0 && !bc_isret(bc_op(J->cur.startins))) {
    if (J->exitno == 0) {
      BCIns *startpc = mref(J->cur.startpc, BCIns);
      if (e == LJ_TRERR_RETRY)
	hotcount_set(J2GG(J), startpc+1, 1);  /* Immediate retry. */
      else
	penalty_pc(J, &gcref(J->cur.startpt)->pt, startpc, e);
    } else {
      traceref(J, J->exitno)->link = J->exitno;  /* Self-link is blacklisted. */
    }
  }
#ifdef STARVEJIT
  else if (J->parent != 0 && J->parent < J->sizetrace) {
    GCtrace *P = traceref(J, J->parent);
    if (P && J->exitno < P->nsnap) {
      uint32_t lim = (uint32_t)(J->param[JIT_P_hotexit] + J->param[JIT_P_tryside]);
      if (P->snap[J->exitno].count >= lim) {
        /* Even the 0-instruction LJ_TRLINK_INTERP fallback aborted (e.g. NYICOAL
        ** on parent snapshot registers): blacklist exit to stop 60-225x retries! */
        P->snap[J->exitno].count = SNAPCOUNT_DONE;
      } else if (e == LJ_TRERR_TRACEOV ||
                 (e == LJ_TRERR_LUNROLL &&
                  P->snap[J->exitno].count >= (uint32_t)J->param[JIT_P_hotexit] + 1u)) {
#if LJ_TARGET_X64 && LJ_GC64
        SJPIC *pic = sj_pic_find(P, J->exitno);
        if (pic && pic->stub != NULL) {
          /* Active PIC hub: jump straight to tryside threshold so the next miss
          ** installs an anti-poisoning INTERP entry for ONLY this failing class.
          */
          P->snap[J->exitno].count = (uint8_t)(lim < SNAPCOUNT_DONE ? lim : SNAPCOUNT_DONE);
        } else
#endif
        {
          /* Deterministic overflow or repeat LUNROLL on a side exit: stop retrying. */
          P->snap[J->exitno].count = SNAPCOUNT_DONE;
        }
      }
#if LJ_TARGET_X64 && LJ_GC64
      else {
        /* If a bimorphic->PIC promotion aborted, restore parent's SNAPCOUNT_DONE
        ** (1st child C1 still retries up to tryside and promotes via LJ_TRLINK_INTERP).
        */
        SJPIC *pic = sj_pic_find(P, J->exitno);
        if (pic && pic->stub == NULL) {
          P->snap[J->exitno].count = SNAPCOUNT_DONE;
        }
      }
#endif
    }
  }
#elif LJ_TARGET_X64 && LJ_GC64
  else if (J->parent != 0 && J->parent < J->sizetrace) {
    /* If a bimorphic->PIC promotion aborted, restore parent's SNAPCOUNT_DONE
    ** (1st child C1 still retries up to tryside and promotes via LJ_TRLINK_INTERP).
    */
    GCtrace *P = traceref(J, J->parent);
    if (P && J->exitno < P->nsnap) {
      SJPIC *pic = sj_pic_find(P, J->exitno);
      if (pic && pic->stub == NULL) {
        P->snap[J->exitno].count = SNAPCOUNT_DONE;
      }
    }
  }
#endif

  /* Is there anything to abort? */
  traceno = J->cur.traceno;
  if (traceno) {
#ifdef STARVEJIT
    {
      GG_State *GG = J2GG(J);
      GG->sj_diag_traces_aborted++;
      GG->sj_diag_last_abort_code = (uint32_t)e;
    }
    if (LJ_UNLIKELY(sj_prof_vm_flag))
      sj_prof_trace_abort(J, e);
#endif
    J->cur.link = 0;
    J->cur.linktype = LJ_TRLINK_NONE;
    lj_vmevent_send(J2G(J), TRACE,
      cTValue *bot = tvref(L->stack)+LJ_FR2;
      cTValue *frame;
      const BCIns *pc;
      BCPos pos = 0;
      setstrV(V, V->top++, lj_str_newlit(V, "abort"));
      setintV(V->top++, traceno);
      /* Find original Lua function call to generate a better error message. */
      for (frame = L->base-1, pc = J->pc; ; frame = frame_prev(frame)) {
	if (isluafunc(frame_func(frame))) {
	  pos = proto_bcpos(funcproto(frame_func(frame)), pc);
	  break;
	} else if (frame_prev(frame) <= bot) {
	  break;
	} else if (frame_iscont(frame)) {
	  pc = frame_contpc(frame) - 1;
	} else {
	  pc = frame_pc(frame) - 1;
	}
      }
      setfuncV(V, V->top++, frame_func(frame));
      setintV(V->top++, pos);
      copyTV(V, V->top++, L->top-1);
      copyTV(V, V->top++, &J->errinfo);
    );
    /* Drop aborted trace after the vmevent (which may still access it). */
    setgcrefnull(J->trace[traceno]);
    if (traceno < J->freetrace)
      J->freetrace = traceno;
    J->cur.traceno = 0;
  }
  L->top--;  /* Remove error object */
  if (e == LJ_TRERR_DOWNREC) {
    return trace_downrec(J);
  } else if (e == LJ_TRERR_MCODEAL) {
    if (!J->mcarea) {  /* Disable JIT compiler if first mcode alloc fails. */
      J->flags &= ~JIT_F_ON;
      lj_dispatch_update(J2G(J), 0);
    }
    lj_trace_flushall(L);
  }
  return 0;
}

/* Perform pending re-patch of a bytecode instruction. */
static LJ_AINLINE void trace_pendpatch(jit_State *J, int force)
{
  if (LJ_UNLIKELY(J->patchpc)) {
    if (force || J->bcskip == 0) {
      *J->patchpc = J->patchins;
      J->patchpc = NULL;
    } else {
      J->bcskip = 0;
    }
  }
}

/* State machine for the trace compiler. Protected callback. */
static TValue *trace_state(lua_State *L, lua_CFunction dummy, void *ud)
{
  jit_State *J = (jit_State *)ud;
  UNUSED(dummy);
  do {
  retry:
    switch (J->state) {
    case LJ_TRACE_START:
      J->state = LJ_TRACE_RECORD;  /* trace_start() may change state. */
      trace_start(J);
      lj_dispatch_update(J2G(J), 0);
      if (J->state != LJ_TRACE_RECORD_1ST)
	break;
      /* fallthrough */

    case LJ_TRACE_RECORD_1ST:
      J->state = LJ_TRACE_RECORD;
      /* fallthrough */
    case LJ_TRACE_RECORD:
      trace_pendpatch(J, 0);
      setvmstate(J2G(J), RECORD);
      lj_vmevent_send_(J2G(J), RECORD,
	/* Save/restore state for trace recorder. */
	TValue savetv = J2G(J)->tmptv;
	TValue savetv2 = J2G(J)->tmptv2;
	TraceNo parent = J->parent;
	ExitNo exitno = J->exitno;
	setintV(V->top++, J->cur.traceno);
	setfuncV(V, V->top++, J->fn);
	setintV(V->top++, J->pt ? (int32_t)proto_bcpos(J->pt, J->pc) : -1);
	setintV(V->top++, J->framedepth);
      ,
	J2G(J)->tmptv = savetv;
	J2G(J)->tmptv2 = savetv2;
	J->parent = parent;
	J->exitno = exitno;
      );
#ifdef STARVEJIT
      if (LJ_UNLIKELY(sj_prof_vm_flag)) {
	sj_prof_trace_record_step_begin(J);
	lj_record_ins(J);
	sj_prof_trace_record_step_end(J);
      } else
#endif
	lj_record_ins(J);
      break;

    case LJ_TRACE_END:
#ifdef STARVEJIT
      if (LJ_UNLIKELY(sj_prof_vm_flag))
	sj_prof_trace_compile_begin(J);
#endif
      trace_pendpatch(J, 1);
      J->loopref = 0;
      if ((J->flags & JIT_F_OPT_LOOP) &&
	  J->cur.link == J->cur.traceno && J->framedepth + J->retdepth == 0) {
	setvmstate(J2G(J), OPT);
	lj_opt_dce(J);
	if (lj_opt_loop(J)) {  /* Loop optimization failed? */
#ifdef STARVEJIT
	  if (LJ_UNLIKELY(sj_prof_vm_flag))
	    sj_prof_trace_compile_cancel(J);
#endif
	  J->cur.link = 0;
	  J->cur.linktype = LJ_TRLINK_NONE;
	  J->loopref = J->cur.nins;
	  J->state = LJ_TRACE_RECORD;  /* Try to continue recording. */
	  break;
	}
	J->loopref = J->chain[IR_LOOP];  /* Needed by assembler. */
      }
      lj_opt_split(J);
      lj_opt_sink(J);
      if (!J->loopref) J->cur.snap[J->cur.nsnap-1].count = SNAPCOUNT_DONE;
#ifdef SJ_VERIFIER
      sj_ir_verify_trace(J);
#endif
      J->state = LJ_TRACE_ASM;
      break;

    case LJ_TRACE_ASM:
      setvmstate(J2G(J), ASM);
      lj_asm_trace(J, &J->cur);
      trace_stop(J);
      setvmstate(J2G(J), INTERP);
      J->state = LJ_TRACE_IDLE;
      lj_dispatch_update(J2G(J), 0);
      return NULL;

    default:  /* Trace aborted asynchronously. */
      setintV(L->top++, (int32_t)LJ_TRERR_RECERR);
      /* fallthrough */
    case LJ_TRACE_ERR:
      trace_pendpatch(J, 1);
      if (trace_abort(J))
	goto retry;
      setvmstate(J2G(J), INTERP);
      J->state = LJ_TRACE_IDLE;
      lj_dispatch_update(J2G(J), 0);
      return NULL;
    }
  } while (J->state > LJ_TRACE_RECORD);
  return NULL;
}

/* -- Event handling ------------------------------------------------------ */

#ifdef STARVEJIT
static LJ_AINLINE int sj_jit_frame_budget_exceeded(const jit_State *J)
{
  return J->sj_frame_start_ns != 0 && J->sj_frame_budget_ns > 0 &&
         J->sj_frame_compile_ns >= J->sj_frame_budget_ns;
}
#endif

/* A bytecode instruction is about to be executed. Record it. */
void lj_trace_ins(jit_State *J, const BCIns *pc)
{
#ifdef STARVEJIT
  uint64_t sj_t0 = (J->sj_frame_start_ns != 0 &&
                    (J->sj_frame_budget_ns > 0 || J2G(J)->sj_mjit_enabled))
                     ? sj_prof_wall_ns() : 0ULL;
#endif
  /* Note: J->L must already be set. pc is the true bytecode PC here. */
  J->pc = pc;
  J->fn = curr_func(J->L);
  J->pt = isluafunc(J->fn) ? funcproto(J->fn) : NULL;
  while (lj_vm_cpcall(J->L, NULL, (void *)J, trace_state) != 0)
    J->state = LJ_TRACE_ERR;
#ifdef STARVEJIT
  if (sj_t0 != 0) {
    uint64_t sj_t1 = sj_prof_wall_ns();
    if (sj_t1 > sj_t0)
      J->sj_frame_compile_ns += (sj_t1 - sj_t0);
  }
#endif
}

/* A hotcount triggered. Start recording a root trace. */
void LJ_FASTCALL lj_trace_hot(jit_State *J, const BCIns *pc)
{
  /* Note: pc is the interpreter bytecode PC here. It's offset by 1. */
  ERRNO_SAVE
  /* Reset hotcount. */
  hotcount_set(J2GG(J), pc, J->param[JIT_P_hotloop]*HOTCOUNT_LOOP);
  /* Only start a new trace if not recording or inside __gc call, vmevent, or debug hook. */
  if (J->state == LJ_TRACE_IDLE &&
#ifdef STARVEJIT
      !(J2G(J)->hookmask & (HOOK_GC|HOOK_VMEVENT|HOOK_EVENTMASK))) {
#else
      !(J2G(J)->hookmask & (HOOK_GC|HOOK_VMEVENT))) {
#endif
#ifdef STARVEJIT
    if (LJ_UNLIKELY(J2G(J)->sj_ccall_depth > 0 || sj_jit_frame_budget_exceeded(J))) {
      ERRNO_RESTORE
      return;
    }
    if (bc_op(pc[-1]) == BC_FUNCF) {
      const GCproto *start_pt = (const GCproto *)((const char *)(pc - 1) - sizeof(GCproto));
      if (start_pt->gct == ~LJ_TPROTO && (start_pt->sj_mjit_flags & SJ_MJIT_F_NO_T2_FUNC)) {
        ERRNO_RESTORE
        return;
      }
    }
    J->sj_exit_pic_key = 0;
    setgcrefnull(J->sj_exit_pic_anchor);
    J->sj_exit_pic_is_lua = 0;
#endif
    J->parent = 0;  /* Root trace. */
    J->exitno = 0;
    J->state = LJ_TRACE_START;
    lj_trace_ins(J, pc-1);
  }
  ERRNO_RESTORE
}

/* Check for a hot side exit. If yes, start recording a side trace. */
static void trace_hotside(jit_State *J, const BCIns *pc)
{
  GCtrace *P = traceref(J, J->parent);
  SnapShot *snap = &P->snap[J->exitno];
  if (LJ_UNLIKELY(J2G(J)->sj_ccall_depth > 0
#ifdef STARVEJIT
                  || J2GG(J)->sj_def_stack_n != 0
#endif
     ))
    return;
#ifdef STARVEJIT
  if (snap->count == SNAPCOUNT_DONE) {
    /* Auto-demote thrashing short BC_JFUNCF LJ_TRLINK_RETURN root traces whose
    ** dead exit (either directly on the root trace or via a tryside
    ** LJ_TRLINK_INTERP child stub) traps callers in repeated snapshot-restore
    ** churn (e.g. T#2795 PriorityNode:Visit 134,199x exits). Unpatch back to
    ** BC_FUNCF so caller traces can still inline the proto and MJIT runs
    ** natively. */
    GCtrace *R = (P->root == 0) ? P
      : ((P->linktype == LJ_TRLINK_INTERP && P->root < J->sizetrace)
           ? traceref(J, P->root) : NULL);
    if (R && R->root == 0 && R->linktype == LJ_TRLINK_RETURN &&
        bc_op(R->startins) == BC_FUNCF &&
        R->nins < REF_FIRST + 200 && R->nchild <= 2) {
      if (R->sj_done_exits < 0xffffu) R->sj_done_exits++;
      if (R->sj_done_exits >= 256u &&
          (uint64_t)R->sj_done_exits * 5ULL >= (uint64_t)R->sj_hits &&
          gcref(R->startpt) != NULL) {
        GCproto *pt = &gcref(R->startpt)->pt;
        if (bc_op(proto_bc(pt)[0]) == BC_JFUNCF &&
            bc_d(proto_bc(pt)[0]) == R->traceno) {
          trace_unpatch(J, R);
          pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_NO_T2_FUNC;
          pt->sj_mjit_t2_cnt = 0;
          pt->sj_mjit_t2_tries = 0;
        }
      }
    }
    return;
  }
#endif
#ifdef STARVEJIT
  if (!(J2G(J)->hookmask & (HOOK_GC|HOOK_VMEVENT|HOOK_EVENTMASK)) &&
      (isluafunc(curr_func(J->L)) ||
       (bc_op(*pc) == BC_FUNCC && J->L->base > tvref(J->L->stack) + 1 &&
        frame_islua(J->L->base - 1))) &&
#else
  if (!(J2G(J)->hookmask & (HOOK_GC|HOOK_VMEVENT)) &&
      isluafunc(curr_func(J->L)) &&
#endif
      snap->count != SNAPCOUNT_DONE &&
      ++snap->count >= J->param[JIT_P_hotexit]) {
    lj_assertJ(J->state == LJ_TRACE_IDLE, "hot side exit while recording");
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_jit_frame_budget_exceeded(J))) {
      /* Preserve pre-increment count so tryside is never poisoned and the exit
      ** compiles cleanly on the very next frame.
      */
      snap->count--;
      return;
    }
#endif
#if LJ_TARGET_X64 && LJ_GC64
    /* Bimorphic -> PIC Hub promotion: if first child of a PIC-armed hub
    ** misses at its entry call guard (exitno == 0), redirect compilation
    ** directly to the hub (H, E) so all polymorphic classes share the exact
    ** same register layout and dispatch in O(1)!
    */
    if (J->exitno == 0 && P->sj_pic_hub != 0 &&
        P->sj_pic_hub < J->sizetrace &&
        snap->count <= J->param[JIT_P_hotexit] + J->param[JIT_P_tryside]) {
      GCtrace *H = traceref(J, P->sj_pic_hub);
      if (H && P->sj_pic_exit < H->nsnap) {
        SJPIC *pic = sj_pic_find(H, P->sj_pic_exit);
        if (pic && pic->stub == NULL) {
          SnapShot *hsnap = &H->snap[P->sj_pic_exit];
          const BCIns *spc = snap_pc(&P->snapmap[snap->mapofs + snap->nent]);
          const BCIns *hpc = snap_pc(&H->snapmap[hsnap->mapofs + hsnap->nent]);
          if (spc == hpc && spc == pc) {
            J->parent = P->sj_pic_hub;
            J->exitno = P->sj_pic_exit;
            hsnap->count = snap->count;
          }
        }
      }
    }
#endif
    /* Avoid compiling useless LJ_TRLINK_INTERP traces past maxside:
    ** blacklist the exit directly instead of wasting a TraceNo slot & mcode.
    */
#ifdef STARVEJIT
    {
      GCtrace *curP = traceref(J, J->parent);
      SnapShot *curSnap = &curP->snap[J->exitno];
      TraceNo rootno = curP->root ? curP->root : J->parent;
      GCtrace *root = traceref(J, rootno);
      int32_t side_lim = J->param[JIT_P_maxside];
      int is_pic_exit = 0;
#if LJ_TARGET_X64 && LJ_GC64
      SJPIC *curPic = sj_pic_find(curP, J->exitno);
      if (curPic) {
        is_pic_exit = 1;
        side_lim = sj_pic_maxside(J);
        if (curPic->count >= SJPIC_MAX) {
          curSnap->count = SNAPCOUNT_DONE;
          snap->count = SNAPCOUNT_DONE;
          return;
        }
        /* Child stack/calldepth checks reuse parent exitno with the already-
        ** dispatched key still in sj_pic_reg; never recompile or close the
        ** hub for a class already installed in curPic. */
        if (J->sj_exit_pic_key != 0 && sj_pic_has_key(curPic, J->sj_exit_pic_key)) {
          curSnap->count = 0;
          return;
        }
        if (sj_pic_closure_capped(curPic, gcref(J->sj_exit_pic_anchor))) {
          curSnap->count = 0;
          return;
        }
      }
#endif
      /* When Tier-1.5 Method JIT is enabled, apply a conservative non-PIC
      ** side-trace fanout safety cap (320/root) and temporarily defer deep
      ** fanout (>= 60 children) during heavy cold-burst ticks (>= 2 ms JIT
      ** compile time already spent in this frame), preserving pre-increment
      ** snap->count so exits compile cleanly on subsequent ticks. */
      if (!is_pic_exit && J2G(J)->sj_mjit_enabled) {
        if (side_lim > 320) side_lim = 320;
        if (J->sj_frame_start_ns != 0 && J->sj_frame_compile_ns >= 2000000ULL &&
            root && root->nchild >= 60) {
          snap->count--;
          return;
        }
      }
      if (root && (int32_t)root->nchild >= side_lim) {
        curSnap->count = SNAPCOUNT_DONE;
        snap->count = SNAPCOUNT_DONE;
        return;
      }
    }
#endif
    /* J->parent is non-zero for a side trace. */
    J->state = LJ_TRACE_START;
    lj_trace_ins(J, pc);
  }
}

/* Stitch a new trace to the previous trace. */
void LJ_FASTCALL lj_trace_stitch(jit_State *J, const BCIns *pc)
{
  /* Only start a new trace if not recording or inside __gc call, vmevent, or debug hook. */
  if (J->state == LJ_TRACE_IDLE &&
#ifdef STARVEJIT
      !(J2G(J)->hookmask & (HOOK_GC|HOOK_VMEVENT|HOOK_EVENTMASK))) {
#else
      !(J2G(J)->hookmask & (HOOK_GC|HOOK_VMEVENT))) {
#endif
#ifdef STARVEJIT
    if (LJ_UNLIKELY(J2G(J)->sj_ccall_depth > 0 || sj_jit_frame_budget_exceeded(J)))
      return;
#endif
    if (J->exitno > 0 && J->exitno < J->sizetrace) {
      GCtrace *T = traceref(J, J->exitno);
      if (T) {
        T->sj_epoch = J->sj_epoch;
        if (T->sj_hits < 0x7fffffffu) T->sj_hits++;
      }
    }
    J->parent = 0;  /* Have to treat it like a root trace. */
    /* J->exitno is set to the invoking trace. */
#ifdef STARVEJIT
    J->sj_exit_pic_key = 0;
    setgcrefnull(J->sj_exit_pic_anchor);
    J->sj_exit_pic_is_lua = 0;
#endif
    J->state = LJ_TRACE_START;
    lj_trace_ins(J, pc);
  }
}


#ifdef STARVEJIT
/* Unpatch all active PIC hubs and direct side-trace exits back to exit stubs
** when deferred resizestack transitions 0 -> 1, making T_parent -> T_side
** unreachable while a suspended trace may still hold REF_BASE in oldst.
*/
void sj_trace_unpatch_all_exits(jit_State *J)
{
#if LJ_TARGET_X86ORX64
  MSize N = J->sizetrace;
  TraceNo i;
  for (i = 1; i < N; i++) {
    GCtrace *P = traceref(J, i);
    if (!P || P == &J->cur || !P->mcode)
      continue;
#if LJ_TARGET_X64 && LJ_GC64
    {
      SJPIC *pic;
      for (pic = P->sj_pic; pic != NULL; pic = pic->next) {
        if (pic->exitno < P->nsnap) {
          MCode *oldtarget = pic->stub ? pic->stub : pic->first_mcode;
          if (oldtarget)
            lj_asm_repatchexit(J, P, oldtarget, exitstub_addr(J, pic->exitno));
        }
      }
    }
#endif
  }
  for (i = 1; i < N; i++) {
    GCtrace *C = traceref(J, i);
    if (C && C != &J->cur && C->root != 0 && C->mcode) {
      TraceNo pno = (TraceNo)C->ir[REF_BASE].op1;
      ExitNo exitno = (ExitNo)C->ir[REF_BASE].op2;
      if (pno && pno < N) {
        GCtrace *P = traceref(J, pno);
        if (P && P != &J->cur && P->mcode && exitno < P->nsnap) {
#if LJ_TARGET_X64 && LJ_GC64
          SJPIC *pic = sj_pic_find(P, exitno);
          if (pic && (pic->stub || pic->first_mcode))
            continue;
#endif
          lj_asm_repatchexit(J, P, C->mcode, exitstub_addr(J, exitno));
        }
      }
    }
  }
#else
  UNUSED(J);
#endif
}

/* Execute deferred lj_trace_flushall once safely back in the interpreter.
** vm_exit_interp does not maintain L->top, so raise L->top safely above the
** caller frame and any live multres values before lj_trace_flushall (which
** may invoke a TRACE vmevent listener via lj_vmevent_prepare/lj_vm_pcall).
*/
void LJ_FASTCALL sj_trace_flush_deferred(lua_State *L, int32_t multres)
{
  global_State *g = G(L);
  if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0))
    sj_state_sync_and_relocate_deferred(L);
  if (g->sj_ccall_depth == 0 && tvref(g->jit_base) == NULL) {
    if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0))
      sj_state_drain_deferred_stacks(g);
    if (g->sj_ccall_need_flush) {
      ptrdiff_t old_top = savestack(L, L->top);
      MSize cur_top_ofs = (L->top > L->base) ? (MSize)(L->top - L->base) : 0;
      MSize frame_slots = curr_funcisL(L) ? (MSize)curr_proto(L)->framesize : 0;
      MSize res_slots = (multres > 0) ? (MSize)multres : 0;
      MSize safe_slots = frame_slots + res_slots;
      if (cur_top_ofs > safe_slots)
        safe_slots = cur_top_ofs;
      if (L->base + safe_slots + LUA_MINSTACK >= tvref(L->maxstack)) {
        if (L->top < L->base)
          L->top = L->base;
        lj_state_growstack(L, safe_slots + LUA_MINSTACK);
      }
      L->top = L->base + safe_slots;
      g->sj_ccall_need_flush = 0;
      if (LJ_UNLIKELY(sj_prof_vm_flag))
        sj_prof_set_flush_reason_default(G2J(g), SJ_PROF_FLUSH_CCALL_DEFER);
      lj_trace_flushall(L);
      L->top = restorestack(L, old_top);
    }
  }
}
#endif

/* Tiny struct to pass data to protected call. */
typedef struct ExitDataCP {
  jit_State *J;
  void *exptr;		/* Pointer to exit state. */
  const BCIns *pc;	/* Restart interpreter at this PC. */
} ExitDataCP;

/* Need to protect lj_snap_restore because it may throw. */
static TValue *trace_exit_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  ExitDataCP *exd = (ExitDataCP *)ud;
  /* Always catch error here and don't call error function. */
  cframe_errfunc(L->cframe) = 0;
  cframe_nres(L->cframe) = -2*LUAI_MAXSTACK*(int)sizeof(TValue);
  exd->pc = lj_snap_restore(exd->J, exd->exptr);
  UNUSED(dummy);
  return NULL;
}

#ifndef LUAJIT_DISABLE_VMEVENT
/* Push all registers from exit state. */
static void trace_exit_regs(lua_State *V, ExitState *ex)
{
  int32_t i;
  setintV(V->top++, RID_NUM_GPR);
  setintV(V->top++, RID_NUM_FPR);
  for (i = 0; i < RID_NUM_GPR; i++) {
    if (sizeof(ex->gpr[i]) == sizeof(int32_t))
      setintV(V->top++, (int32_t)ex->gpr[i]);
    else
      setnumV(V->top++, (lua_Number)ex->gpr[i]);
  }
#if !LJ_SOFTFP
  for (i = 0; i < RID_NUM_FPR; i++) {
    setnumV(V->top, ex->fpr[i]);
    if (LJ_UNLIKELY(tvisnan(V->top)))
      setnanV(V->top);
    V->top++;
  }
#endif
}
#endif

#if defined(EXITSTATE_PCREG) || (LJ_UNWIND_JIT && !EXITTRACE_VMSTATE)
/* Determine trace number from pc of exit instruction. */
static TraceNo trace_exit_find(jit_State *J, MCode *pc)
{
  TraceNo traceno;
  for (traceno = 1; traceno < J->sizetrace; traceno++) {
    GCtrace *T = traceref(J, traceno);
    if (T && pc >= T->mcode && pc < (MCode *)((char *)T->mcode + T->szmcode))
      return traceno;
  }
  lj_assertJ(0, "bad exit pc");
  return 0;
}
#endif

/* A trace exited. Restore interpreter state. */
int LJ_FASTCALL lj_trace_exit(jit_State *J, void *exptr)
{
  ERRNO_SAVE
  lua_State *L = J->L;
  ExitState *ex = (ExitState *)exptr;
  ExitDataCP exd;
  int errcode, exitcode = J->exitcode;
  TValue exiterr;
  const BCIns *pc, *retpc;
  void *cf;
  GCtrace *T;

  setnilV(&exiterr);
  if (exitcode) {  /* Trace unwound with error code. */
    J->exitcode = 0;
    copyTV(L, &exiterr, L->top-1);
  }
#ifdef STARVEJIT
  if (LJ_UNLIKELY(L2GG(L)->sj_def_stack_n != 0))
    sj_state_sync_and_relocate_deferred(L);
#endif

#ifdef EXITSTATE_PCREG
  J->parent = trace_exit_find(J, (MCode *)(intptr_t)ex->gpr[EXITSTATE_PCREG]);
#else
  UNUSED(ex);
#endif
  T = traceref(J, J->parent); UNUSED(T);
#if defined(STARVEJIT) && LJ_TARGET_X64 && LJ_GC64
  {
    int sj_is_stackcheck = 0;
#ifdef EXITSTATE_CHECKEXIT
    if (J->exitno == T->nsnap) {  /* Treat stack check like a parent exit. */
      lj_assertJ(T->root != 0, "stack check in root trace");
      sj_is_stackcheck = 1;
      J->exitno = T->ir[REF_BASE].op2;
      J->parent = T->ir[REF_BASE].op1;
      T = traceref(J, J->parent);
    }
#endif
    J->sj_exit_pic_key = 0;
    setgcrefnull(J->sj_exit_pic_anchor);
    J->sj_exit_pic_is_lua = 0;
    if (!sj_is_stackcheck && !exitcode && T && J->exitno < T->nsnap) {
      SnapShot *esnap = &T->snap[J->exitno];
      if (esnap->sj_pic_kind != 0 && esnap->sj_pic_reg < 16 &&
          esnap->sj_pic_reg != RID_ESP && esnap->sj_pic_reg != RID_DISPATCH) {
        uintptr_t rv = (uintptr_t)ex->gpr[esnap->sj_pic_reg - RID_MIN_GPR];
        if (rv != 0) {
          if (esnap->sj_pic_kind == 1) {
            lj_assertJ(rv >= 0x10000u && (rv & 7u) == 0,
                       "bad GCfunc ptr in PIC exit reg");
            if (LJ_LIKELY(rv >= 0x10000u && (rv & 7u) == 0)) {
              GCfunc *fn = (GCfunc *)rv;
              lj_assertJ(fn->c.gct == ~LJ_TFUNC, "bad GCfunc in PIC exit reg");
              if (LJ_LIKELY(fn->c.gct == ~LJ_TFUNC)) {
                if (isluafunc(fn)) {
                  uintptr_t pc_u = (uintptr_t)mref(fn->l.pc, const BCIns);
                  lj_assertJ(pc_u >= 0x10000u + sizeof(GCproto),
                             "bad GCproto ptr in PIC func");
                  if (LJ_LIKELY(pc_u >= 0x10000u + sizeof(GCproto))) {
                    GCproto *pt = funcproto(fn);
                    lj_assertJ(pt->gct == ~LJ_TPROTO, "bad GCproto in PIC func");
                    if (LJ_LIKELY(pt->gct == ~LJ_TPROTO)) {
                      J->sj_exit_pic_key = (uintptr_t)proto_bc(pt);
                      setgcref(J->sj_exit_pic_anchor, obj2gco(pt));
                      J->sj_exit_pic_is_lua = 1;
                    }
                  }
                } else {
                  J->sj_exit_pic_key = (uintptr_t)fn;
                  setgcref(J->sj_exit_pic_anchor, obj2gco(fn));
                  J->sj_exit_pic_is_lua = 0;
                }
              }
            }
          } else if (esnap->sj_pic_kind == 2) {
            const BCIns *bc = (const BCIns *)rv;
            const BCIns *bcff_lo = &J2GG(J)->bcff[0];
            const BCIns *bcff_hi = &J2GG(J)->bcff[GG_NUM_ASMFF];
            if (bc != &J2G(J)->bc_cfunc_ext && bc != &J2G(J)->bc_cfunc_int &&
                !(bc >= bcff_lo && bc < bcff_hi)) {
              lj_assertJ(rv >= 0x10000u + sizeof(GCproto) && (rv & 3u) == 0,
                         "bad GCproto ptr in PIC exit reg");
              if (LJ_LIKELY(rv >= 0x10000u + sizeof(GCproto) && (rv & 3u) == 0)) {
                GCproto *pt = (GCproto *)((char *)bc - sizeof(GCproto));
                lj_assertJ(pt->gct == ~LJ_TPROTO, "bad GCproto in PIC exit reg");
                if (LJ_LIKELY(pt->gct == ~LJ_TPROTO)) {
                  J->sj_exit_pic_key = rv;
                  setgcref(J->sj_exit_pic_anchor, obj2gco(pt));
                  J->sj_exit_pic_is_lua = 1;
                }
              }
            }
          }
        }
      }
    }
  }
#else
#ifdef EXITSTATE_CHECKEXIT
  if (J->exitno == T->nsnap) {  /* Treat stack check like a parent exit. */
    lj_assertJ(T->root != 0, "stack check in root trace");
    J->exitno = T->ir[REF_BASE].op2;
    J->parent = T->ir[REF_BASE].op1;
    T = traceref(J, J->parent);
  }
#endif
#endif
  lj_assertJ(T != NULL && J->exitno < T->nsnap, "bad trace or exit number");
  if (T) {
    T->sj_epoch = J->sj_epoch;
    if (T->sj_hits < 0x7fffffffu) T->sj_hits++;
    if (T->root && T->root < J->sizetrace) {
      GCtrace *R = traceref(J, T->root);
      if (R) {
        R->sj_epoch = J->sj_epoch;
        if (R->sj_hits < 0x7fffffffu) R->sj_hits++;
      }
    }
  }
#ifdef STARVEJIT
  if (LJ_LIKELY(!exitcode &&
                !(T->snap[J->exitno].sj_flags & SJ_SNAP_HAS_SINK) &&
                L->base + T->snap[J->exitno].topslot < tvref(L->maxstack))) {
    exd.pc = lj_snap_restore_ex(J, exptr, 1);
    errcode = 0;
  } else
#endif
  {
    exd.J = J;
    exd.exptr = exptr;
    errcode = lj_vm_cpcall(L, NULL, &exd, trace_exit_cp);
  }
  if (errcode) {
#ifdef STARVEJIT
    J->sj_exit_pic_key = 0;
    setgcrefnull(J->sj_exit_pic_anchor);
    J->sj_exit_pic_is_lua = 0;
    if (LJ_UNLIKELY(sj_prof_vm_flag))
      sj_prof_trace_exit(J, J->parent, J->exitno, NULL, SJ_PROF_EXIT_ERROR);
    G(L)->sj_ccall_poly_flag = 0;
    G(L)->sj_ccall_poly_nwant = 0;
    G(L)->sj_ccall_poly_multres = 0;
    G(L)->sj_ccall_grow_need = 0;
    if (LJ_UNLIKELY(L2GG(L)->sj_def_stack_n != 0 && G(L)->sj_ccall_depth == 0 &&
                    tvref(G(L)->jit_base) == NULL))
      sj_state_drain_deferred_stacks(G(L));
    if (LJ_UNLIKELY(G(L)->sj_ccall_need_flush && G(L)->sj_ccall_depth == 0)) {
      G(L)->sj_ccall_need_flush = 0;
      if (LJ_UNLIKELY(sj_prof_vm_flag))
        sj_prof_set_flush_reason_default(J, SJ_PROF_FLUSH_CCALL_DEFER);
      lj_trace_flushall(L);
    }
#endif
    return -errcode;  /* Return negated error code. */
  }
#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_prof_vm_flag)) {
    uint8_t sj_ehint = 0;
    if (exitcode) {
      sj_ehint = SJ_PROF_EXIT_ERROR;
    } else if (LJ_HASPROFILE && (G(L)->hookmask & HOOK_PROFILE)) {
      sj_ehint = SJ_PROF_EXIT_PROFILE;
    } else if (G(L)->sj_ccall_poly_flag || G(L)->sj_ccall_grow_need ||
               G(L)->sj_ccall_need_flush) {
      sj_ehint = SJ_PROF_EXIT_CCALL_POLY;
    } else if (!G(L)->gcgen.auto_gc_disabled &&
               (G(L)->gc.state == GCSatomic || G(L)->gc.state == GCSatomic2 ||
                G(L)->gc.state == GCSfinalize ||
                (G(L)->gc.genflags & LJ_GC_GEN_MINORPEND))) {
      sj_ehint = SJ_PROF_EXIT_GC;
    }
    sj_prof_trace_exit(J, J->parent, J->exitno, exd.pc, sj_ehint);
  }
#endif

  if (exitcode) copyTV(L, L->top++, &exiterr);  /* Anchor the error object. */

#ifdef STARVEJIT
  {
    int sj_was_poly = 0;
    if (LJ_UNLIKELY(!exitcode && L->sj_call_budget < 256)) {
      int32_t old_b = L->sj_call_budget;
      sj_sync_call_budget(L);
      if (L->sj_call_budget != old_b || L->sj_call_budget < 256)
        sj_was_poly = 1;
    }
    if (LJ_UNLIKELY(G(L)->sj_ccall_grow_need)) {
      MSize need = (MSize)G(L)->sj_ccall_grow_need;
      G(L)->sj_ccall_grow_need = 0;
      sj_was_poly = 1;
      if (L->base + need >= tvref(L->maxstack) &&
          L->stacksize + need < LUAI_MAXSTACK)
        lj_state_growstack(L, need);
    }
    if (LJ_UNLIKELY(G(L)->sj_ccall_poly_flag)) {
      global_State *g = G(L);
      uint32_t nw = g->sj_ccall_poly_nwant;
      BCReg cb = g->sj_ccall_poly_cbase;
      uint32_t is_m = g->sj_ccall_poly_multres;
      TValue *src = (nw <= SJ_CCALL_MAXRES) ? g->sj_ccall_poly : g->sj_ccall_poly_ext;
      uint32_t i;
      sj_was_poly = 1;
      if (LJ_UNLIKELY(L->base + cb + nw >= tvref(L->maxstack))) {
        if (is_m || L->top < L->base + cb)
          L->top = L->base + cb;
        lj_state_growstack(L, (MSize)(cb + nw + 8));
      }
      if (src) {
        for (i = 0; i < nw; i++) {
          copyTV(L, L->base + cb + i, &src[i]);
          setnilV(&src[i]);
        }
      }
      g->sj_ccall_poly_flag = 0;
      g->sj_ccall_poly_nwant = 0;
      g->sj_ccall_poly_multres = 0;
      if (is_m)
        L->top = L->base + cb + nw;
    }
    if (LJ_UNLIKELY(L2GG(L)->sj_def_stack_n != 0 && G(L)->sj_ccall_depth == 0 &&
                    tvref(G(L)->jit_base) == NULL))
      sj_state_drain_deferred_stacks(G(L));
    if (LJ_UNLIKELY(G(L)->sj_ccall_need_flush && G(L)->sj_ccall_depth == 0)) {
      G(L)->sj_ccall_need_flush = 0;
      sj_was_poly = 1;
      if (LJ_UNLIKELY(sj_prof_vm_flag))
        sj_prof_set_flush_reason_default(J, SJ_PROF_FLUSH_CCALL_DEFER);
      lj_trace_flushall(L);
    }
#endif

  if (!(LJ_HASPROFILE && (G(L)->hookmask & HOOK_PROFILE)))
    lj_vmevent_send(G(L), TEXIT,
      lj_state_checkstack(V, 4+RID_NUM_GPR+RID_NUM_FPR+LUA_MINSTACK);
      setintV(V->top++, J->parent);
      setintV(V->top++, J->exitno);
      trace_exit_regs(V, ex);
    );

  pc = exd.pc;
  cf = cframe_raw(L->cframe);
  setcframe_pc(cf, pc);
  if (exitcode) {
    return -exitcode;
  } else if (LJ_HASPROFILE && (G(L)->hookmask & HOOK_PROFILE)) {
    /* Just exit to interpreter. */
  } else if (!G(L)->gcgen.auto_gc_disabled &&
	     (G(L)->gc.state == GCSatomic || G(L)->gc.state == GCSatomic2 ||
	      G(L)->gc.state == GCSfinalize ||
	      (G(L)->gc.genflags & LJ_GC_GEN_MINORPEND))) {
    if (!(G(L)->hookmask & HOOK_GC))
      lj_gc_step(L);  /* Exited because of GC: drive GC forward. */
#ifdef STARVEJIT
  } else if ((J->flags & JIT_F_ON) && !sj_was_poly) {
    trace_hotside(J, pc);
  }
  J->sj_exit_pic_key = 0;
  setgcrefnull(J->sj_exit_pic_anchor);
  J->sj_exit_pic_is_lua = 0;
  }
#else
  } else if ((J->flags & JIT_F_ON)) {
    trace_hotside(J, pc);
  }
#endif
  /* Return MULTRES or 0 or -17. */
  ERRNO_RESTORE
  switch (bc_op(*pc)) {
  case BC_CALLM: case BC_CALLMT:
    return (int)((BCReg)(L->top - L->base) - bc_a(*pc) - bc_c(*pc) - LJ_FR2);
  case BC_RETM:
    return (int)((BCReg)(L->top - L->base) + 1 - bc_a(*pc) - bc_d(*pc));
  case BC_TSETM:
    return (int)((BCReg)(L->top - L->base) + 1 - bc_a(*pc));
  case BC_JLOOP:
    retpc = &traceref(J, bc_d(*pc))->startins;
    if (bc_isret(bc_op(*retpc)) || bc_op(*retpc) == BC_ITERN) {
      /* Dispatch to original ins to ensure forward progress. */
      if (J->state != LJ_TRACE_RECORD) return -17;
      /* Unpatch bytecode when recording. */
      J->patchins = *pc;
      J->patchpc = (BCIns *)pc;
      *J->patchpc = *retpc;
      J->bcskip = 1;
    }
    return 0;
  default:
    if (bc_op(*pc) >= BC_FUNCF)
      return (int)((BCReg)(L->top - L->base) + 1);
    return 0;
  }
}

#if LJ_UNWIND_JIT
/* Given an mcode address determine trace exit address for unwinding. */
uintptr_t LJ_FASTCALL lj_trace_unwind(jit_State *J, uintptr_t addr, ExitNo *ep)
{
#if EXITTRACE_VMSTATE
  TraceNo traceno = J2G(J)->vmstate;
#else
  TraceNo traceno = trace_exit_find(J, (MCode *)addr);
#endif
  GCtrace *T = traceref(J, traceno);
  if (T
#if EXITTRACE_VMSTATE
      && addr >= (uintptr_t)T->mcode && addr < (uintptr_t)T->mcode + T->szmcode
#endif
     ) {
    SnapShot *snap = T->snap;
    SnapNo lo = 0, exitno = T->nsnap;
    uintptr_t ofs = (uintptr_t)((MCode *)addr - T->mcode);  /* MCode units! */
    /* Rightmost binary search for mcode offset to determine exit number. */
    do {
      SnapNo mid = (lo+exitno) >> 1;
      if (ofs < snap[mid].mcofs) exitno = mid; else lo = mid + 1;
    } while (lo < exitno);
    exitno--;
    *ep = exitno;
#ifdef EXITSTUBS_PER_GROUP
    return (uintptr_t)exitstub_addr(J, exitno);
#else
    return (uintptr_t)exitstub_trace_addr(T, exitno);
#endif
  }
  /* Cannot correlate addr with trace/exit. This will be fatal. */
  lj_assertJ(0, "bad exit pc");
  return 0;
}
#endif

#endif
