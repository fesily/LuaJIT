/*
** StarveJIT Verifier #6: Post-Opt / Pre-ASM Trace IR & SINK Soundness Checker
**
** Strictly compiled under #ifdef SJ_VERIFIER && LJ_HASJIT (zero production overhead).
** Called in vm/src/lj_trace.c right before lj_asm_trace(J, &J->cur) after
** lj_opt_dce / lj_opt_loop / lj_opt_split / lj_opt_sink have completed.
**
** Statically verifies on EVERY compiled trace before machine-code emission:
**   1. IR structural bounds, operand-type soundness (IR_FLOAD/IR_FREF field
**      base types across all IRFL_* enums, IR_UREFO/IR_UREFC -> IRT_FUNC,
**      IR_HREF/IR_NEWREF -> IRT_TAB, IR_HREFK -> node/array pointer), and
**      startpc/bc_extent bounds.
**   2. gcstep_barrier consistency: any non-sunk GC-allocating IR in a loop body
**      (including IR_CALLXS returning IRT_TAB/IRT_UDATA) must be reflected by
**      the trace's gcstep_barrier chain (catching missed loop GC barriers).
**   3. Write-barrier completeness: every non-sunk GC-val IR_USTORE (on IR_UREFC),
**      IR_HSTORE, IR_ASTORE, and IR_FSTORE(IRFL_TAB_META) whose base is not a
**      proven fresh-white allocation after the latest IR_LOOP/IR_CALLS/IR_CALLXS
**      must have a valid covering IR_OBAR / IR_TBAR in the same GC-step-free block.
**   4. RID_SINK legality: no sunk allocation (IR_TNEW/IR_TDUP/IR_CNEW/IR_CNEWI/
**      IR_CALLA/sunk PHI) may escape to any guard, call, non-sunk store, stored
**      value, non-sunk load/PHI/barrier, or final snapshot of a non-loop trace;
**      and no sunk closure (IR_CALLA returning IRT_FUNC) may cross a mutating
**      IR_CALLS(sj_jit_ccall) or IR_CALLXS.
**   5. SJPIC & Snapshot invariants: monotonic snap->ref & mapofs, in-bounds
**      snapmap refs, valid sj_pic_kind (0..2) & pre-ASM sj_pic_reg (0xff),
**      and non-null sj_pic_anchor whenever sj_pic_key != 0.
**
** Environment knobs:
**   SJ_IR_VERIFY=0      disable verifier (default: 1 in SJ_VERIFIER builds)
**   SJ_IR_VERIFY_LOG=1  print summary counters at process exit
*/

#ifndef SJ_IR_VERIFY_H
#define SJ_IR_VERIFY_H

#if defined(SJ_VERIFIER) && LJ_HASJIT

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lj_ircall.h"

typedef struct SJIRVerifyStats {
  uint64_t traces_checked;
  uint64_t stores_checked;
  uint64_t sinks_checked;
  uint64_t snaps_checked;
  uint64_t failures;
} SJIRVerifyStats;

static SJIRVerifyStats g_sj_irv_stats;
static int g_sj_irv_inited = 0;
static int g_sj_irv_enabled = 1;
static int g_sj_irv_log = 0;
static int g_sj_irv_nonfatal = 0;
static uint64_t g_sj_irv_nonfatal_hits = 0;

static void sj_irv_atexit(void)
{
  if (g_sj_irv_log || g_sj_irv_stats.failures > 0) {
    fprintf(stderr,
            "[SJ-IR-VERIFY] traces=%llu stores=%llu sinks=%llu snaps=%llu failures=%llu\n",
            (unsigned long long)g_sj_irv_stats.traces_checked,
            (unsigned long long)g_sj_irv_stats.stores_checked,
            (unsigned long long)g_sj_irv_stats.sinks_checked,
            (unsigned long long)g_sj_irv_stats.snaps_checked,
            (unsigned long long)g_sj_irv_stats.failures);
  }
}

static void sj_irv_init_once(void)
{
  if (g_sj_irv_inited) return;
  g_sj_irv_inited = 1;
  {
    const char *e = getenv("SJ_IR_VERIFY");
    if (e && e[0] == '0' && e[1] == '\0') g_sj_irv_enabled = 0;
    const char *l = getenv("SJ_IR_VERIFY_LOG");
    if (l && l[0] && l[0] != '0') g_sj_irv_log = 1;
  }
  atexit(sj_irv_atexit);
}

static void sj_irv_fail(const GCtrace *T, const char *kind, IRRef ref,
                        const char *detail)
{
  if (g_sj_irv_nonfatal) {
    g_sj_irv_nonfatal_hits++;
    return;
  }
  g_sj_irv_stats.failures++;
  fprintf(stderr,
          "[SJ-IR-VERIFY FAIL] %s trace=%u ref=%04u (nins=%04u): %s\n",
          kind, (unsigned)T->traceno,
          (unsigned)(ref >= REF_BIAS ? ref - REF_BIAS : 0),
          (unsigned)(T->nins >= REF_BIAS ? T->nins - REF_BIAS : 0),
          detail);
  {
    IRRef lo = (ref > REF_BASE + 16) ? ref - 16 : REF_BASE;
    IRRef hi = (ref + 16 < T->nins) ? ref + 16 : T->nins;
    IRRef r;
    for (r = lo; r < hi; r++) {
      const IRIns *ir = &T->ir[r];
      fprintf(stderr, "  %04u op=%u t=0x%02x op1=%04d op2=%04d r=0x%02x\n",
              (unsigned)(r - REF_BIAS), (unsigned)ir->o, (unsigned)ir->t.irt,
              (int)ir->op1 - (int)REF_BIAS, (int)ir->op2 - (int)REF_BIAS,
              (unsigned)ir->r);
    }
    fprintf(stderr, "  [TBAR/OBAR list]:");
    for (r = REF_BASE; r < T->nins; r++) {
      const IRIns *ir = &T->ir[r];
      if (ir->o == IR_TBAR || ir->o == IR_OBAR)
        fprintf(stderr, " %04u(%s,%04d,%04d)", (unsigned)(r - REF_BIAS),
                ir->o == IR_TBAR ? "TBAR" : "OBAR",
                (int)ir->op1 - (int)REF_BIAS, (int)ir->op2 - (int)REF_BIAS);
    }
    fprintf(stderr, "\n");
  }
  fflush(stderr);
  abort();
}

static int sj_irv_is_gc_alloc_ir(const IRIns *ir)
{
  if (ir->r == RID_SINK) return 0;
  switch (ir->o) {
  case IR_SNEW: case IR_XSNEW:
  case IR_TNEW: case IR_TDUP:
  case IR_CNEW: case IR_CNEWI:
  case IR_BUFSTR: case IR_TOSTR:
  case IR_CALLA:
    return 1;
  case IR_CALLS:
#ifdef STARVEJIT
    return (ir->op2 == IRCALL_sj_jit_ccall);
#else
    return 0;
#endif
  case IR_CALLXS:
    return (irt_type(ir->t) == IRT_UDATA || irt_type(ir->t) == IRT_TAB);
  default:
    return 0;
  }
}

static int sj_irv_fload_expected_op1(IRFieldID fid)
{
  switch (fid) {
  case IRFL_STR_LEN:
  case IRFL_STR_HASHALG:
    return (int)IRT_STR;
  case IRFL_FUNC_ENV:
  case IRFL_FUNC_PC:
  case IRFL_FUNC_FFID:
    return (int)IRT_FUNC;
  case IRFL_THREAD_ENV:
  case IRFL_THREAD_OPENUPVAL:
    return (int)IRT_THREAD;
  case IRFL_UV_V:
    return (int)IRT_PGC;
  case IRFL_TAB_META:
  case IRFL_TAB_ARRAY:
  case IRFL_TAB_NODE:
  case IRFL_TAB_ASIZE:
  case IRFL_TAB_HMASK:
  case IRFL_TAB_NOMM:
  case IRFL_TAB_SJFLAGS:
  case IRFL_TAB_FBSLOT:
  case IRFL_TAB_BLOOM:
  case IRFL_TAB_FREETOP:
    return (int)IRT_TAB;
  case IRFL_UDATA_META:
  case IRFL_UDATA_UDTYPE:
  case IRFL_UDATA_LEN:
  case IRFL_UDATA_FILE:
  case IRFL_SBUF_W:
  case IRFL_SBUF_E:
  case IRFL_SBUF_B:
  case IRFL_SBUF_L:
  case IRFL_SBUF_REF:
  case IRFL_SBUF_R:
    return (int)IRT_UDATA;
  case IRFL_CDATA_CTYPEID:
  case IRFL_CDATA_PTR:
  case IRFL_CDATA_INT:
  case IRFL_CDATA_INT64:
  case IRFL_CDATA_INT64_4:
    return (int)IRT_CDATA;
  default:
    return -1;
  }
}

static int sj_irv_is_fresh_tab_alloc(const IRIns *ir)
{
  if (ir->o == IR_TNEW || ir->o == IR_TDUP) return 1;
#if defined(STARVEJIT) && LJ_GC64
  if (ir->o == IR_CALLA && ir->op2 == IRCALL_lj_tab_new_fb_jit) return 1;
#endif
  return 0;
}

static int sj_irv_is_sunk_alloc_ir(const IRIns *ir)
{
  if (ir->r != RID_SINK) return 0;
  return (ir->o == IR_TNEW || ir->o == IR_TDUP ||
          ir->o == IR_CNEW || ir->o == IR_CNEWI ||
          ir->o == IR_CALLA || ir->o == IR_PHI);
}

static int sj_irv_has_gc_call_between(const GCtrace *T, IRRef lo, IRRef hi)
{
  IRRef r;
  for (r = lo + 1; r < hi; r++) {
    const IRIns *ir = &T->ir[r];
    if (ir->o == IR_CALLXS)
      return 1;
#ifdef STARVEJIT
    if (ir->o == IR_CALLS && ir->op2 == IRCALL_sj_jit_ccall)
      return 1;
#endif
  }
  return 0;
}

static IRRef sj_irv_resolve_store_tab(const GCtrace *T, IRRef op1)
{
  const IRIns *addr;
  if (op1 < REF_FIRST || op1 >= T->nins) return 0;
  addr = &T->ir[op1];
  if (addr->o == IR_HREF || addr->o == IR_NEWREF) {
    return addr->op1;
  }
  if (addr->o == IR_HREFK || addr->o == IR_AREF) {
    IRRef fl = addr->op1;
    if (fl >= REF_FIRST && fl < T->nins && T->ir[fl].o == IR_FLOAD)
      return T->ir[fl].op1;
    return fl;
  }
  if (addr->o == IR_FREF) {
    return addr->op1;
  }
  return 0;
}

static int sj_irv_has_tbar(const GCtrace *T, IRRef loopref, int loop_drives_gc,
                           IRRef sref, IRRef tref, IRRef vref)
{
  IRRef r;
  /* Forward search within same loop section (normal recorder placement). */
  for (r = sref + 1; r < T->nins; r++) {
    const IRIns *ir = &T->ir[r];
    if (ir->o == IR_LOOP) break;
    if (ir->o == IR_TBAR && ir->op1 == tref &&
        (ir->op2 == REF_NIL || ir->op2 == vref))
      return 1;
  }
  /* Backward search (CSE'd TBAR within same GC-step-free segment). */
  for (r = sref - 1; r >= REF_BASE; r--) {
    const IRIns *ir = &T->ir[r];
    if (ir->o == IR_TBAR && ir->op1 == tref &&
        (ir->op2 == REF_NIL || ir->op2 == vref)) {
      if (loopref && r < loopref && sref >= loopref && loop_drives_gc)
        return 0;
      return 1;
    }
  }
  return 0;
}

static int sj_irv_has_obar(const GCtrace *T, IRRef loopref, int loop_drives_gc,
                           IRRef sref, IRRef uref, IRRef vref)
{
  IRRef r;
  for (r = sref + 1; r < T->nins; r++) {
    const IRIns *ir = &T->ir[r];
    if (ir->o == IR_LOOP) break;
    if (ir->o == IR_OBAR && ir->op1 == uref && ir->op2 == vref)
      return 1;
  }
  for (r = sref - 1; r >= REF_BASE; r--) {
    const IRIns *ir = &T->ir[r];
    if (ir->o == IR_OBAR && ir->op1 == uref && ir->op2 == vref) {
      if (loopref && r < loopref && sref >= loopref && loop_drives_gc)
        return 0;
      return 1;
    }
  }
  return 0;
}

static void sj_ir_verify_trace(jit_State *J)
{
  GCtrace *T = &J->cur;
  IRRef ref, loopref = J->loopref;
  int loop_drives_gc = 0;
  int loop_has_callxs_gc = 0;
  char msg[256];

  sj_irv_init_once();
  if (!g_sj_irv_enabled && !g_sj_irv_nonfatal) return;

  g_sj_irv_stats.traces_checked++;

  /* 1. Structural trace bounds & startpc/bc_extent check. */
  if (T->nk > REF_BIAS || T->nins < REF_BASE) {
    sj_irv_fail(T, "BAD_IR_BOUNDS", REF_BASE, "nk > REF_BIAS or nins < REF_BASE");
    return;
  }
  if (gcref(T->startpt)) {
    const GCproto *pt = &gcref(T->startpt)->pt;
    const BCIns *startpc = mref(T->startpc, const BCIns);
    if (startpc && (startpc < proto_bc(pt) || startpc >= proto_bc(pt) + pt->sizebc)) {
      snprintf(msg, sizeof(msg), "startpc=%p outside proto_bc=[%p..%p)",
               (const void *)startpc, (const void *)proto_bc(pt),
               (const void *)(proto_bc(pt) + pt->sizebc));
      sj_irv_fail(T, "BAD_STARTPC_EXTENT", REF_BASE, msg);
    }
  }
  if (T->sj_pic_key != 0 && gcref(T->sj_pic_anchor) == NULL) {
    sj_irv_fail(T, "PIC_KEY_WITHOUT_ANCHOR", REF_BASE,
                "sj_pic_key != 0 with NULL sj_pic_anchor");
  }

  for (ref = REF_BASE; ref < T->nins; ref++) {
    const IRIns *ir = &T->ir[ref];
    uint8_t mode;
    if (ir->o >= IR__MAX) {
      snprintf(msg, sizeof(msg), "invalid IROp %u", (unsigned)ir->o);
      sj_irv_fail(T, "INVALID_IROP", ref, msg);
      return;
    }
    if (ir->o == IR_NOP || ir->o == IR_LOOP || ir->o == IR_BASE)
      continue;
    mode = lj_ir_mode[ir->o];
    if (irm_op1(mode) == IRMref) {
      if (ir->op1 < T->nk || ir->op1 >= ref) {
        snprintf(msg, sizeof(msg), "op=%u op1=%04u out of [%04u..%04u)",
                 (unsigned)ir->o, (unsigned)ir->op1, (unsigned)T->nk, (unsigned)ref);
        sj_irv_fail(T, "BAD_IR_OP1", ref, msg);
      }
    }
    if (irm_op2(mode) == IRMref) {
      if (ir->op2 < T->nk || ir->op2 >= ref) {
        snprintf(msg, sizeof(msg), "op=%u op2=%04u out of [%04u..%04u)",
                 (unsigned)ir->o, (unsigned)ir->op2, (unsigned)T->nk, (unsigned)ref);
        sj_irv_fail(T, "BAD_IR_OP2", ref, msg);
      }
    }
    /* Strict operand-type verification on memory/field/upvalue/table refs. */
    if (ir->o == IR_FLOAD && ir->op1 == REF_NIL) {
      /* lj_ir_ggfload: GG_State field load uses op1 == REF_NIL, op2 == ofs>>2. */
      if (ir->op2 < IRFL__MAX || ir->op2 > 0x3ff ||
          (size_t)ir->op2 * 4u >= sizeof(GG_State)) {
        snprintf(msg, sizeof(msg), "IR_FLOAD(REF_NIL) invalid GG_State ofs/4=%u",
                 (unsigned)ir->op2);
        sj_irv_fail(T, "BAD_GGFLOAD_OFS", ref, msg);
      }
    } else if ((ir->o == IR_FLOAD || ir->o == IR_FREF) &&
               ir->op1 >= T->nk && ir->op1 < ref) {
      int exp_t = sj_irv_fload_expected_op1((IRFieldID)ir->op2);
      if (exp_t < 0) {
        snprintf(msg, sizeof(msg), "%s invalid field id=%u",
                 ir->o == IR_FLOAD ? "IR_FLOAD" : "IR_FREF", (unsigned)ir->op2);
        sj_irv_fail(T, "BAD_FIELD_ID", ref, msg);
      } else {
        IRType got_t = irt_type(T->ir[ir->op1].t);
        if ((int)got_t != exp_t) {
          snprintf(msg, sizeof(msg),
                   "%s field=%u expects op1 type=%d, got op1=%04d type=%d (op=%u)",
                   ir->o == IR_FLOAD ? "IR_FLOAD" : "IR_FREF",
                   (unsigned)ir->op2, exp_t,
                   (int)ir->op1 - (int)REF_BIAS, (int)got_t,
                   (unsigned)T->ir[ir->op1].o);
          sj_irv_fail(T, ir->o == IR_FLOAD ? "BAD_FLOAD_OP1_TYPE"
                                            : "BAD_FREF_OP1_TYPE",
                      ref, msg);
        }
      }
    } else if ((ir->o == IR_UREFO || ir->o == IR_UREFC) &&
               ir->op1 >= T->nk && ir->op1 < ref) {
      IRType got_t = irt_type(T->ir[ir->op1].t);
      if (got_t != IRT_FUNC) {
        snprintf(msg, sizeof(msg),
                 "%s expects op1 IRT_FUNC (%d), got op1=%04d type=%d (op=%u)",
                 ir->o == IR_UREFO ? "IR_UREFO" : "IR_UREFC",
                 (int)IRT_FUNC, (int)ir->op1 - (int)REF_BIAS, (int)got_t,
                 (unsigned)T->ir[ir->op1].o);
        sj_irv_fail(T, "BAD_UREF_OP1_TYPE", ref, msg);
      }
    } else if ((ir->o == IR_HREF || ir->o == IR_NEWREF) &&
               ir->op1 >= T->nk && ir->op1 < ref) {
      IRType got_t = irt_type(T->ir[ir->op1].t);
      if (got_t != IRT_TAB) {
        snprintf(msg, sizeof(msg),
                 "%s expects op1 IRT_TAB (%d), got op1=%04d type=%d (op=%u)",
                 ir->o == IR_HREF ? "IR_HREF" : "IR_NEWREF",
                 (int)IRT_TAB, (int)ir->op1 - (int)REF_BIAS, (int)got_t,
                 (unsigned)T->ir[ir->op1].o);
        sj_irv_fail(T, "BAD_HREF_OP1_TYPE", ref, msg);
      }
    } else if (ir->o == IR_HREFK &&
               ir->op1 >= T->nk && ir->op1 < ref) {
      const IRIns *base_ir = &T->ir[ir->op1];
      IRType got_t = irt_type(base_ir->t);
      if ((got_t != IRT_PGC && got_t != IRT_PTR) ||
          (ir->op1 >= REF_FIRST && base_ir->o == IR_FLOAD &&
           base_ir->op2 != IRFL_TAB_NODE && base_ir->op2 != IRFL_TAB_ARRAY)) {
        snprintf(msg, sizeof(msg),
                 "IR_HREFK expects node/array ptr (IRT_PGC/IRT_PTR), got op1=%04d op=%u type=%d fl=%u",
                 (int)ir->op1 - (int)REF_BIAS, (unsigned)base_ir->o,
                 (int)got_t, (unsigned)base_ir->op2);
        sj_irv_fail(T, "BAD_HREFK_OP1_TYPE", ref, msg);
      }
    }
    if (loopref && ref >= loopref && sj_irv_is_gc_alloc_ir(ir)) {
      loop_drives_gc = 1;
      if (ir->o == IR_CALLXS)
        loop_has_callxs_gc = 1;
    }
  }

  /* 2. gcstep_barrier consistency check for looped traces. */
  if (loopref && loop_drives_gc) {
    int fold_has_barrier =
      (J->chain[IR_SNEW] || J->chain[IR_XSNEW] ||
       J->chain[IR_TNEW] || J->chain[IR_TDUP] ||
       J->chain[IR_CNEW] || J->chain[IR_CNEWI] ||
       J->chain[IR_BUFSTR] || J->chain[IR_TOSTR] ||
       J->chain[IR_CALLA] || J->chain[IR_CALLS] ||
       J->chain[IR_CALLXS]);
    if (!fold_has_barrier) {
      sj_irv_fail(T, "GCSTEP_BARRIER_MISMATCH", loopref,
                  "loop body drives as->gcsteps++ but gcstep_barrier chains are all empty");
    }
    /* Catch IR_CALLXS(IRT_TAB/IRT_UDATA) being the sole loop GC driver if
    ** lj_opt_fold.c's gcstep_barrier omits IR_CALLXS! */
    if (loop_has_callxs_gc && !J->chain[IR_CALLXS]) {
      sj_irv_fail(T, "GCSTEP_BARRIER_CALLXS_MISSING", loopref,
                  "loop body has GC-allocating IR_CALLXS but J->chain[IR_CALLXS] is empty");
    }
  }

  /* 3. Write-barrier completeness on GC-value stores. */
  for (ref = REF_BASE; ref < T->nins; ref++) {
    const IRIns *ir = &T->ir[ref];
    if (ir->r == RID_SINK) continue;

    if (ir->o == IR_HSTORE || ir->o == IR_ASTORE) {
      IRRef tref;
      if (!irt_isgcv(ir->t)) continue;
      g_sj_irv_stats.stores_checked++;
      tref = sj_irv_resolve_store_tab(T, ir->op1);
      if (tref < REF_FIRST || tref >= T->nins) continue; /* constant or TMPREF */
      if (tref == ir->op2) continue; /* self-store */
      /* Same-table element move (e.g. table.remove 1-element shift:
      ** t[pos] = t[len]): child already lives in `tref`, no new GC edge. */
      if (ir->op2 >= REF_FIRST && ir->op2 < T->nins &&
          (T->ir[ir->op2].o == IR_ALOAD || T->ir[ir->op2].o == IR_HLOAD) &&
          sj_irv_resolve_store_tab(T, T->ir[ir->op2].op1) == tref &&
          !(loopref && ir->op2 < loopref && ref >= loopref)) {
        continue;
      }
      if (sj_irv_is_fresh_tab_alloc(&T->ir[tref]) &&
          !(loopref && tref < loopref && ref >= loopref) &&
          !sj_irv_has_gc_call_between(T, tref, ref)) {
        continue;
      }
      if (!sj_irv_has_tbar(T, loopref, loop_drives_gc, ref, tref, ir->op2)) {
        snprintf(msg, sizeof(msg),
                 "%s of GC val=%04u into tab=%04u lacks covering IR_TBAR (loopref=%04u)",
                 ir->o == IR_HSTORE ? "IR_HSTORE" : "IR_ASTORE",
                 (unsigned)(ir->op2 >= REF_BIAS ? ir->op2 - REF_BIAS : 0),
                 (unsigned)(tref - REF_BIAS),
                 (unsigned)(loopref >= REF_BIAS ? loopref - REF_BIAS : 0));
        sj_irv_fail(T, "MISSING_TBAR", ref, msg);
      }
    } else if (ir->o == IR_FSTORE) {
      if (!irt_isgcv(ir->t)) continue;
      if (ir->op2 < REF_BIAS && T->ir[ir->op2].o == IR_KNULL) continue;
      if (ir->op1 >= REF_FIRST && ir->op1 < T->nins &&
          T->ir[ir->op1].o == IR_FREF &&
          T->ir[ir->op1].op2 == IRFL_TAB_META) {
        IRRef tref = T->ir[ir->op1].op1;
        g_sj_irv_stats.stores_checked++;
        if (tref >= REF_FIRST && tref < T->nins && tref != ir->op2) {
          if (!(sj_irv_is_fresh_tab_alloc(&T->ir[tref]) &&
                !(loopref && tref < loopref && ref >= loopref) &&
                !sj_irv_has_gc_call_between(T, tref, ref))) {
            if (!sj_irv_has_tbar(T, loopref, loop_drives_gc, ref, tref, ir->op2)) {
              sj_irv_fail(T, "MISSING_META_TBAR", ref,
                          "IR_FSTORE(IRFL_TAB_META) lacks covering IR_TBAR");
            }
          }
        }
      }
    } else if (ir->o == IR_USTORE) {
      const IRIns *ur;
      if (!irt_isgcv(ir->t)) continue;
      if (ir->op1 < REF_FIRST || ir->op1 >= T->nins) continue;
      ur = &T->ir[ir->op1];
      if (ur->o != IR_UREFC) continue; /* IR_UREFO lives on thread stack */
      g_sj_irv_stats.stores_checked++;
      /* Only non-guarded local preclosed upvalue of a fresh white IR_CALLA
      ** closure in the same call/loop-free block can safely skip IR_OBAR. */
      if (!(ur->t.irt & IRT_GUARD) &&
          ur->op1 >= REF_FIRST && ur->op1 < T->nins &&
          T->ir[ur->op1].o == IR_CALLA &&
#if defined(STARVEJIT) && LJ_GC64
          T->ir[ur->op1].op2 == IRCALL_sj_func_newL_imm &&
#endif
          !(loopref && ur->op1 < loopref && ref >= loopref) &&
          !sj_irv_has_gc_call_between(T, ur->op1, ref)) {
        continue;
      }
      if (!sj_irv_has_obar(T, loopref, loop_drives_gc, ref, ir->op1, ir->op2)) {
        snprintf(msg, sizeof(msg),
                 "IR_USTORE of GC val=%04u into IR_UREFC=%04u (guard=%u, fn=%04u) lacks covering IR_OBAR",
                 (unsigned)(ir->op2 >= REF_BIAS ? ir->op2 - REF_BIAS : 0),
                 (unsigned)(ir->op1 - REF_BIAS),
                 (unsigned)((ur->t.irt & IRT_GUARD) != 0),
                 (unsigned)(ur->op1 >= REF_BIAS ? ur->op1 - REF_BIAS : 0));
        sj_irv_fail(T, "MISSING_OBAR", ref, msg);
      }
    }
  }

  /* 4. RID_SINK legality check (when trace has sunk allocations). */
  if (T->sinktags) {
    MSize nref = (MSize)(T->nins - REF_BIAS);
    uint8_t *is_sunk = (uint8_t *)calloc(nref + 1u, 1);
    if (is_sunk) {
      for (ref = REF_BASE; ref < T->nins; ref++) {
        const IRIns *ir = &T->ir[ref];
        if (sj_irv_is_sunk_alloc_ir(ir)) {
          is_sunk[ref - REF_BIAS] = 1;
          g_sj_irv_stats.sinks_checked++;
          /* Sunk closure (IR_CALLA returning IRT_FUNC) must never cross
          ** a mutating IR_CALLS(sj_jit_ccall) or IR_CALLXS. */
          if (ir->o == IR_CALLA && irt_type(ir->t) == IRT_FUNC) {
            IRRef r2;
            for (r2 = ref + 1; r2 < T->nins; r2++) {
              const IRIns *c = &T->ir[r2];
              if (c->o == IR_CALLXS ||
#ifdef STARVEJIT
                  (c->o == IR_CALLS && c->op2 == IRCALL_sj_jit_ccall)
#else
                  0
#endif
                 ) {
                sj_irv_fail(T, "SUNK_CLOSURE_CROSSES_CCALL", ref,
                            "sunk closure allocation crosses IR_CALLS(sj_jit_ccall)/IR_CALLXS");
                break;
              }
            }
          }
        }
      }
      for (ref = REF_BASE; ref < T->nins; ref++) {
        const IRIns *ir = &T->ir[ref];
        int op1_sunk = 0, op2_sunk = 0;
        uint8_t mode;
        if (ir->o == IR_NOP || ir->o == IR_LOOP || ir->o == IR_BASE) continue;
        mode = lj_ir_mode[ir->o];
        if (irm_op1(mode) == IRMref && ir->op1 >= REF_BASE && ir->op1 < T->nins)
          op1_sunk = is_sunk[ir->op1 - REF_BIAS];
        if (irm_op2(mode) == IRMref && ir->op2 >= REF_BASE && ir->op2 < T->nins)
          op2_sunk = is_sunk[ir->op2 - REF_BIAS];
        /* Non-sunk store whose address chain (HREF/HREFK/NEWREF/AREF/FREF)
        ** resolves back to a sunk allocation is also an illegal escape. */
        if (ir->r != RID_SINK &&
            (ir->o == IR_ASTORE || ir->o == IR_HSTORE || ir->o == IR_FSTORE)) {
          IRRef tref = sj_irv_resolve_store_tab(T, ir->op1);
          if (tref >= REF_BASE && tref < T->nins && is_sunk[tref - REF_BIAS]) {
            sj_irv_fail(T, "SINK_ESCAPE_ADDR_STORE", ref,
                        "non-sunk store writes through address of sunk allocation");
          }
        }
        if (ir->r != RID_SINK && ir->o == IR_USTORE &&
            ir->op1 >= REF_FIRST && ir->op1 < T->nins &&
            T->ir[ir->op1].o == IR_UREFC &&
            T->ir[ir->op1].op1 >= REF_BASE && T->ir[ir->op1].op1 < T->nins &&
            is_sunk[T->ir[ir->op1].op1 - REF_BIAS]) {
          sj_irv_fail(T, "SINK_ESCAPE_USTORE", ref,
                      "non-sunk IR_USTORE writes through IR_UREFC of sunk closure");
        }
        if (!op1_sunk && !op2_sunk) continue;

        /* Guards (non-sunk) must never consume a sunk allocation. */
        if (irt_isguard(ir->t) && ir->r != RID_SINK) {
          snprintf(msg, sizeof(msg), "guard op=%u consumes sunk allocation", (unsigned)ir->o);
          sj_irv_fail(T, "SINK_ESCAPE_GUARD", ref, msg);
        }
        /* Calls must never consume a sunk allocation directly. */
        if (ir->o == IR_CALLN || ir->o == IR_CALLL ||
            ir->o == IR_CALLS || ir->o == IR_CALLXS) {
          snprintf(msg, sizeof(msg), "call op=%u consumes sunk allocation", (unsigned)ir->o);
          sj_irv_fail(T, "SINK_ESCAPE_CALL", ref, msg);
        }
        /* Barriers must never reference a sunk allocation. */
        if (ir->o == IR_TBAR || ir->o == IR_OBAR) {
          sj_irv_fail(T, "SINK_ESCAPE_BARRIER", ref,
                      "IR_TBAR/IR_OBAR references sunk allocation");
        }
        /* Non-sunk PHI must never merge a sunk allocation. */
        if (ir->o == IR_PHI && ir->r != RID_SINK) {
          sj_irv_fail(T, "SINK_ESCAPE_PHI", ref,
                      "non-sunk IR_PHI references sunk allocation");
        }
        /* Any store's value (op2) must never be a sunk allocation, and any
        ** non-sunk store's target (op1) must never be a sunk allocation. */
        if (ir->o == IR_ASTORE || ir->o == IR_HSTORE ||
            ir->o == IR_FSTORE || ir->o == IR_XSTORE || ir->o == IR_USTORE) {
          if (op2_sunk) {
            sj_irv_fail(T, "SINK_ESCAPE_STORED_VAL", ref,
                        "sunk allocation stored as value (op2)");
          }
          if (op1_sunk && ir->r != RID_SINK) {
            sj_irv_fail(T, "SINK_ESCAPE_NONSUNK_STORE", ref,
                        "non-sunk store targets sunk allocation");
          }
        }
        /* Non-sunk memory loads cannot read directly from a sunk allocation. */
        if (ir->o == IR_ALOAD || ir->o == IR_HLOAD ||
            ir->o == IR_XLOAD || ir->o == IR_ALEN) {
          sj_irv_fail(T, "SINK_ESCAPE_LOAD", ref,
                      "load instruction directly consumes sunk allocation");
        }
      }
      /* For a non-loop trace, the final snapshot must not reference a sunk
      ** allocation directly (sink_mark_snap marks T->snap[nsnap-1]). */
      if (!loopref && T->nsnap > 0) {
        const SnapShot *last = &T->snap[T->nsnap - 1];
        const SnapEntry *map = &T->snapmap[last->mapofs];
        MSize k;
        for (k = 0; k < last->nent; k++) {
          IRRef sr = snap_ref(map[k]);
          if (sr >= REF_BASE && sr < T->nins && is_sunk[sr - REF_BIAS]) {
            sj_irv_fail(T, "SINK_ESCAPE_FINAL_SNAP", sr,
                        "sunk allocation escapes through final snapshot of non-loop trace");
          }
        }
      }
      free(is_sunk);
    }
  }

  /* 5. Snapshot bounds & SJPIC pre-ASM invariants. */
  {
    SnapNo s;
    for (s = 0; s < T->nsnap; s++) {
      const SnapShot *snap = &T->snap[s];
      MSize k;
      g_sj_irv_stats.snaps_checked++;
      if (snap->ref < REF_BASE || snap->ref > T->nins) {
        snprintf(msg, sizeof(msg), "snap[%u].ref=%04u out of [%04u..%04u]",
                 (unsigned)s, (unsigned)snap->ref, (unsigned)REF_BASE, (unsigned)T->nins);
        sj_irv_fail(T, "BAD_SNAP_REF", REF_BASE, msg);
      }
      if (snap->mapofs + snap->nent > T->nsnapmap) {
        snprintf(msg, sizeof(msg), "snap[%u] mapofs=%u + nent=%u > nsnapmap=%u",
                 (unsigned)s, (unsigned)snap->mapofs, (unsigned)snap->nent,
                 (unsigned)T->nsnapmap);
        sj_irv_fail(T, "BAD_SNAP_MAPOFS", snap->ref, msg);
        continue;
      }
      if (s > 0 && snap->ref < T->snap[s - 1].ref) {
        snprintf(msg, sizeof(msg), "snap[%u].ref=%04u < snap[%u].ref=%04u",
                 (unsigned)s, (unsigned)snap->ref, (unsigned)(s - 1),
                 (unsigned)T->snap[s - 1].ref);
        sj_irv_fail(T, "NONMONOTONIC_SNAP_REF", snap->ref, msg);
      }
      if (snap->sj_pic_kind > 2) {
        snprintf(msg, sizeof(msg), "snap[%u].sj_pic_kind=%u invalid (expected 0..2)",
                 (unsigned)s, (unsigned)snap->sj_pic_kind);
        sj_irv_fail(T, "BAD_SJPIC_KIND", snap->ref, msg);
      }
      if (snap->sj_pic_kind != 0 && snap->sj_pic_reg != 0xff) {
        snprintf(msg, sizeof(msg), "snap[%u].sj_pic_reg=0x%02x must be 0xff pre-ASM",
                 (unsigned)s, (unsigned)snap->sj_pic_reg);
        sj_irv_fail(T, "BAD_SJPIC_REG_PREASM", snap->ref, msg);
      }
      for (k = 0; k < snap->nent; k++) {
        IRRef sr = snap_ref(T->snapmap[snap->mapofs + k]);
        if (sr < T->nk || sr >= T->nins) {
          snprintf(msg, sizeof(msg), "snap[%u].ent[%u] ref=%04u out of [%04u..%04u)",
                   (unsigned)s, (unsigned)k, (unsigned)sr, (unsigned)T->nk, (unsigned)T->nins);
          sj_irv_fail(T, "BAD_SNAP_ENTRY_REF", snap->ref, msg);
        }
      }
    }
  }
}

/* Verifier-only C API entrypoint for deterministic self-tests. */
int sj_ir_verify_trace_check(jit_State *J, int nonfatal)
{
  int prev_nf = g_sj_irv_nonfatal;
  uint64_t hits;
  g_sj_irv_nonfatal = nonfatal ? 1 : 0;
  g_sj_irv_nonfatal_hits = 0;
  sj_ir_verify_trace(J);
  hits = g_sj_irv_nonfatal_hits;
  g_sj_irv_nonfatal = prev_nf;
  return (int)hits;
}

#endif /* SJ_VERIFIER && LJ_HASJIT */
#endif /* SJ_IR_VERIFY_H */
