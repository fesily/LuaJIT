/*
** StarveJIT Verifier #7: Bytecode Structural Invariant Verifier
**
** Strictly compiled under #ifdef SJ_VERIFIER (zero production overhead).
** Hooks on every finalized/loaded GCproto in:
**   - vm/src/lj_parse.c:fs_finish()
**   - vm/src/sj_luac51.c:sj_luac51_read_proto()
**   - vm/src/lj_bcread.c:bcread_proto()
**
** Verifies:
**   1. Header & sizebc sanity (bc[0] FUNCF/FUNCV, bc_a(bc[0]) == framesize).
**   2. Valid opcodes (< BC__MAX, no function headers in body) & all bc_j within
**      [-32768, +32767] targeting strictly [1 .. sizebc-1].
**   3. Exact BC_FORI/BC_FORL pairing (mutual targets, matching base, base+3 < framesize).
**   4. Exact BC_ITERL/BC_IITERL invariants (bc_j < 0, valid BC_ITERC/BC_ITERN
**      predecessor with matching base); BC_ITERN followed by BC_ITERL/IITERL/JITERL.
**   5. Exact BC_LOOP/BC_ILOOP invariants (bc_j >= -1, pc + bc_j < sizebc; when
**      bc_j > 0 and bc[pc + bc_j] is a backward BC_JMP, its target <= pc).
**   6. Zero split IS*+JMP pairs (every IS* followed by BC_JMP; no jump targets
**      the JMP half of an IS*+JMP pair) and zero split CALLM/TSETM/RETM/ITERL pairs.
**   7. Valid register (< framesize), upvalue (< sizeuv), and constant pool
**      (< sizekgc / sizekn / sizekext) operand bounds.
**
** Environment knobs:
**   SJ_BC_VERIFY=0      disable verifier (default: 1 in SJ_VERIFIER builds)
**   SJ_BC_VERIFY_LOG=1  print summary counters at process exit
*/

#ifndef SJ_BC_VERIFY_H
#define SJ_BC_VERIFY_H

#ifdef SJ_VERIFIER

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct SJBCVerifyStats {
  uint64_t protos_checked;
  uint64_t insns_checked;
  uint64_t jumps_checked;
  uint64_t loops_checked;
  uint64_t failures;
} SJBCVerifyStats;

static SJBCVerifyStats g_sj_bcv_stats;
static int g_sj_bcv_inited = 0;
static int g_sj_bcv_enabled = 1;
static int g_sj_bcv_log = 0;
static int g_sj_bcv_nonfatal = 0;
static uint64_t g_sj_bcv_nonfatal_hits = 0;

static void sj_bcv_atexit(void)
{
  if (g_sj_bcv_log || g_sj_bcv_stats.failures > 0) {
    fprintf(stderr,
            "[SJ-BC-VERIFY] protos=%llu insns=%llu jumps=%llu loops=%llu failures=%llu\n",
            (unsigned long long)g_sj_bcv_stats.protos_checked,
            (unsigned long long)g_sj_bcv_stats.insns_checked,
            (unsigned long long)g_sj_bcv_stats.jumps_checked,
            (unsigned long long)g_sj_bcv_stats.loops_checked,
            (unsigned long long)g_sj_bcv_stats.failures);
  }
}

static void sj_bcv_init_once(void)
{
  if (g_sj_bcv_inited) return;
  g_sj_bcv_inited = 1;
  {
    const char *e = getenv("SJ_BC_VERIFY");
    if (e && e[0] == '0' && e[1] == '\0') g_sj_bcv_enabled = 0;
    const char *l = getenv("SJ_BC_VERIFY_LOG");
    if (l && l[0] && l[0] != '0') g_sj_bcv_log = 1;
  }
  atexit(sj_bcv_atexit);
}

static void sj_bcv_fail(const GCproto *pt, const char *origin,
                        const char *kind, MSize pc, const char *detail)
{
  if (g_sj_bcv_nonfatal) {
    g_sj_bcv_nonfatal_hits++;
    return;
  }
  g_sj_bcv_stats.failures++;
  fprintf(stderr,
          "[SJ-BC-VERIFY FAIL] origin=%s kind=%s chunk=%s pc=%u/%u framesize=%u: %s\n",
          origin ? origin : "?", kind,
          pt && gcref(pt->chunkname) ? proto_chunknamestr(pt) : "?",
          (unsigned)pc, pt ? (unsigned)pt->sizebc : 0u,
          pt ? (unsigned)pt->framesize : 0u, detail);
  fflush(stderr);
  abort();
}

static int sj_bcv_is_multires_producer(BCIns ins, BCOp consumer)
{
  BCOp op = bc_op(ins);
  if (op == BC_CALL && bc_b(ins) == 0) return 1;
  if (op == BC_CALLM && bc_b(ins) == 0) return 1;
  if (op == BC_VARG && bc_b(ins) == 0) return 1;
  if (consumer == BC_RETM && (op == BC_CALLT || op == BC_CALLMT || op == BC_UCLO))
    return 1;
  return 0;
}

static void sj_bc_verify_proto_impl(const GCproto *pt, const char *origin)
{
  const BCIns *bc;
  MSize n, pc;
  BCReg fsz;
  BCOp hdrop;
  char msg[256];

  sj_bcv_init_once();
  if (!g_sj_bcv_enabled && !g_sj_bcv_nonfatal) return;
  if (!pt) return;

  g_sj_bcv_stats.protos_checked++;
  n = pt->sizebc;
  fsz = pt->framesize;
  if (n < 2) {
    sj_bcv_fail(pt, origin, "BAD_SIZEBC", 0, "pt->sizebc < 2");
    return;
  }
  if (fsz < 1 || pt->numparams > fsz) {
    snprintf(msg, sizeof(msg), "framesize=%u numparams=%u",
             (unsigned)fsz, (unsigned)pt->numparams);
    sj_bcv_fail(pt, origin, "BAD_FRAMESIZE", 0, msg);
    return;
  }
  bc = proto_bc(pt);
  hdrop = bc_op(bc[0]);
  if (hdrop == BC_NOT) {
    /* Non-native FR2 cross-compiled proto (fs_fixup_bc); skip body check. */
    return;
  }
  if (hdrop != BC_FUNCF && hdrop != BC_IFUNCF && hdrop != BC_JFUNCF &&
      hdrop != BC_FUNCV && hdrop != BC_IFUNCV && hdrop != BC_JFUNCV) {
    snprintf(msg, sizeof(msg), "unexpected header opcode %u", (unsigned)hdrop);
    sj_bcv_fail(pt, origin, "BAD_HEADER_OP", 0, msg);
  }
  if (bc_a(bc[0]) != fsz) {
    snprintf(msg, sizeof(msg), "header bc_a=%u != framesize=%u",
             (unsigned)bc_a(bc[0]), (unsigned)fsz);
    sj_bcv_fail(pt, origin, "BAD_HEADER_FRAMESIZE", 0, msg);
  }

  for (pc = 1; pc < n; pc++) {
    BCIns ins = bc[pc];
    BCOp op = bc_op(ins);
    BCReg a = bc_a(ins);
    BCReg b = bc_b(ins);
    BCReg c = bc_c(ins);
    BCReg d = bc_d(ins);
    BCMode ma, mb, mc;

    g_sj_bcv_stats.insns_checked++;
    if (op >= BC__MAX || op >= BC_FUNCF) {
      snprintf(msg, sizeof(msg), "invalid body opcode %u", (unsigned)op);
      sj_bcv_fail(pt, origin, "INVALID_OPCODE", pc, msg);
      return;
    }

    ma = bcmode_a(op);
    mb = bcmode_b(op);
    mc = bcmode_c(op);

    /* 1. Operand A bounds. */
    switch (ma) {
    case BCMdst:
    case BCMvar:
      if (a >= fsz) {
        snprintf(msg, sizeof(msg), "op=%u A=%u >= framesize=%u",
                 (unsigned)op, (unsigned)a, (unsigned)fsz);
        sj_bcv_fail(pt, origin, "OOB_REG_A", pc, msg);
      }
      break;
    case BCMbase:
    case BCMrbase:
      if (a > fsz) {
        snprintf(msg, sizeof(msg), "op=%u base/rbase A=%u > framesize=%u",
                 (unsigned)op, (unsigned)a, (unsigned)fsz);
        sj_bcv_fail(pt, origin, "OOB_BASE_A", pc, msg);
      }
      break;
    case BCMuv:
      if (a >= pt->sizeuv) {
        snprintf(msg, sizeof(msg), "op=%u uv A=%u >= sizeuv=%u",
                 (unsigned)op, (unsigned)a, (unsigned)pt->sizeuv);
        sj_bcv_fail(pt, origin, "OOB_UV_A", pc, msg);
      }
      break;
    default:
      break;
    }

    /* 2. Operand B and C/D bounds. */
    if (mb != BCMnone) {
      /* ABC format. */
      if ((mb == BCMvar || mb == BCMrbase) && b >= fsz) {
        snprintf(msg, sizeof(msg), "op=%u B=%u >= framesize=%u",
                 (unsigned)op, (unsigned)b, (unsigned)fsz);
        sj_bcv_fail(pt, origin, "OOB_REG_B", pc, msg);
      }
      switch (mc) {
      case BCMvar:
      case BCMrbase:
        if (c >= fsz) {
          snprintf(msg, sizeof(msg), "op=%u C=%u >= framesize=%u",
                   (unsigned)op, (unsigned)c, (unsigned)fsz);
          sj_bcv_fail(pt, origin, "OOB_REG_C", pc, msg);
        }
        break;
      case BCMstr:
      case BCMtab:
      case BCMfunc:
      case BCMcdata:
        if (c >= pt->sizekgc) {
          snprintf(msg, sizeof(msg), "op=%u kgc C=%u >= sizekgc=%u",
                   (unsigned)op, (unsigned)c, (unsigned)pt->sizekgc);
          sj_bcv_fail(pt, origin, "OOB_KGC_C", pc, msg);
        }
        break;
      case BCMnum:
        if (c >= pt->sizekn) {
          snprintf(msg, sizeof(msg), "op=%u knum C=%u >= sizekn=%u",
                   (unsigned)op, (unsigned)c, (unsigned)pt->sizekn);
          sj_bcv_fail(pt, origin, "OOB_KNUM_C", pc, msg);
        }
        break;
      default:
        break;
      }
      if (op == BC_CAT && b > c) {
        snprintf(msg, sizeof(msg), "BC_CAT B=%u > C=%u", (unsigned)b, (unsigned)c);
        sj_bcv_fail(pt, origin, "BAD_CAT_RANGE", pc, msg);
      }
    } else {
      /* AD format. */
      switch (mc) {
      case BCMvar:
        if (d >= fsz) {
          snprintf(msg, sizeof(msg), "op=%u D=%u >= framesize=%u",
                   (unsigned)op, (unsigned)d, (unsigned)fsz);
          sj_bcv_fail(pt, origin, "OOB_REG_D", pc, msg);
        }
        break;
      case BCMbase:
        if (d >= fsz) {
          snprintf(msg, sizeof(msg), "op=%u base D=%u >= framesize=%u",
                   (unsigned)op, (unsigned)d, (unsigned)fsz);
          sj_bcv_fail(pt, origin, "OOB_BASE_D", pc, msg);
        }
        if (op == BC_KNIL && a > d) {
          snprintf(msg, sizeof(msg), "BC_KNIL A=%u > D=%u", (unsigned)a, (unsigned)d);
          sj_bcv_fail(pt, origin, "BAD_KNIL_RANGE", pc, msg);
        }
        break;
      case BCMuv:
        if (d >= pt->sizeuv) {
          snprintf(msg, sizeof(msg), "op=%u uv D=%u >= sizeuv=%u",
                   (unsigned)op, (unsigned)d, (unsigned)pt->sizeuv);
          sj_bcv_fail(pt, origin, "OOB_UV_D", pc, msg);
        }
        break;
      case BCMstr:
      case BCMtab:
      case BCMfunc:
      case BCMcdata:
        if (d >= pt->sizekgc) {
          snprintf(msg, sizeof(msg), "op=%u kgc D=%u >= sizekgc=%u",
                   (unsigned)op, (unsigned)d, (unsigned)pt->sizekgc);
          sj_bcv_fail(pt, origin, "OOB_KGC_D", pc, msg);
        }
        break;
      case BCMnum:
        if (d >= pt->sizekn) {
          snprintf(msg, sizeof(msg), "op=%u knum D=%u >= sizekn=%u",
                   (unsigned)op, (unsigned)d, (unsigned)pt->sizekn);
          sj_bcv_fail(pt, origin, "OOB_KNUM_D", pc, msg);
        }
        break;
      case BCMjump: {
        ptrdiff_t j = bc_j(ins);
        ptrdiff_t tgt = (ptrdiff_t)pc + 1 + j;
        g_sj_bcv_stats.jumps_checked++;
        if (j < -32768 || j > 32767) {
          snprintf(msg, sizeof(msg), "op=%u bc_j=%td out of int16 range",
                   (unsigned)op, j);
          sj_bcv_fail(pt, origin, "OOB_JUMP_DELTA", pc, msg);
        }
        if (tgt < 1 || tgt >= (ptrdiff_t)n) {
          /* Note: BC_LOOP with j==0 on last insn is impossible because last
          ** insn is RET*, and FORI/LOOP exit targets must be < sizebc. */
          snprintf(msg, sizeof(msg), "op=%u j=%td target=%td outside [1..%u)",
                   (unsigned)op, j, tgt, (unsigned)n);
          sj_bcv_fail(pt, origin, "OOB_JUMP_TARGET", pc, msg);
        } else {
          BCOp top = bc_op(bc[tgt]);
          /* No jump may land on the JMP half of an IS*+JMP pair (ISLT..ISF). */
          if (tgt > 1 && bc_op(bc[tgt - 1]) <= BC_ISF) {
            snprintf(msg, sizeof(msg),
                     "op=%u jumps to %td which is JMP half of IS*(op=%u)+JMP",
                     (unsigned)op, tgt, (unsigned)bc_op(bc[tgt - 1]));
            sj_bcv_fail(pt, origin, "SPLIT_IS_JMP_TARGET", pc, msg);
          }
          /* No jump may split an ITERC/ITERN+ITERL or MULTRES pair. */
          if (top == BC_ITERL || top == BC_IITERL || top == BC_JITERL ||
              top == BC_TSETM || top == BC_CALLM || top == BC_CALLMT ||
              (top == BC_RETM && !(op == BC_UCLO && j == 0))) {
            snprintf(msg, sizeof(msg),
                     "op=%u jumps to %td directly onto paired op=%u",
                     (unsigned)op, tgt, (unsigned)top);
            sj_bcv_fail(pt, origin, "SPLIT_PAIR_TARGET", pc, msg);
          }
        }
        break;
      }
      default:
        break;
      }
      /* Extended constant pool KEXT0..KEXT31 bounds. */
#ifdef STARVEJIT
      if (op >= BC_KEXT0 && op <= BC_KEXT31) {
        uint32_t kidx = (((uint32_t)(op - BC_KEXT0)) << 16) | (uint32_t)d;
        if (kidx >= pt->sizekext) {
          snprintf(msg, sizeof(msg), "KEXT idx=%u >= sizekext=%u",
                   (unsigned)kidx, (unsigned)pt->sizekext);
          sj_bcv_fail(pt, origin, "OOB_KEXT", pc, msg);
        }
      }
#endif
    }

    /* 3. IS* + JMP atomic pair invariant (ISLT..ISF; ISTYPE/ISNUM do not jump). */
    if (op <= BC_ISF) {
      if (pc + 1 >= n || bc_op(bc[pc + 1]) != BC_JMP) {
        snprintf(msg, sizeof(msg), "IS* op=%u not followed by BC_JMP (next=%u)",
                 (unsigned)op, pc + 1 < n ? (unsigned)bc_op(bc[pc + 1]) : 999u);
        sj_bcv_fail(pt, origin, "UNPAIRED_IS_OP", pc, msg);
      }
    }

    /* 4. MULTRES consumer pairing (CALLM/CALLMT/TSETM/RETM). */
    if (op == BC_TSETM || op == BC_CALLM || op == BC_CALLMT || op == BC_RETM) {
      /* Walk back across MULTRES-preserving ops (UCLO, and in sj_luac51
      ** arg-shifting MOV / dead trailing RETM after CALLT+RETM). */
      MSize p = pc - 1;
      int is_luac51 = (origin && origin[0] == 's' && origin[1] == 'j');
      int ok_mr = 0;
      while (p >= 1) {
        BCIns pins = bc[p];
        BCOp pop = bc_op(pins);
        if (sj_bcv_is_multires_producer(pins, op)) {
          ok_mr = 1;
          break;
        }
        if (op == BC_RETM && pop == BC_UCLO) {
          p--;
          continue;
        }
        if (is_luac51 && (pop == BC_MOV || (op == BC_RETM && pop == BC_RETM))) {
          p--;
          continue;
        }
        break;
      }
      if (pc < 2 || !ok_mr) {
        snprintf(msg, sizeof(msg), "MULTRES consumer op=%u lacks preceding MULTRES producer (prev=%u)",
                 (unsigned)op, pc >= 1 ? (unsigned)bc_op(bc[pc - 1]) : 999u);
        sj_bcv_fail(pt, origin, "UNPAIRED_MULTRES", pc, msg);
      }
    }

    /* 5. BC_FORI / BC_FORL exact pairing. */
    if (op == BC_FORI || op == BC_JFORI) {
      ptrdiff_t j = bc_j(ins);
      ptrdiff_t forl_pc = (ptrdiff_t)pc + j;
      g_sj_bcv_stats.loops_checked++;
      if (a + 3 >= fsz) {
        snprintf(msg, sizeof(msg), "FORI base=%u + 3 >= framesize=%u",
                 (unsigned)a, (unsigned)fsz);
        sj_bcv_fail(pt, origin, "FORI_OOB_SLOTS", pc, msg);
      }
      if (j < 1 || forl_pc < (ptrdiff_t)pc + 1 || forl_pc >= (ptrdiff_t)n) {
        snprintf(msg, sizeof(msg), "FORI j=%td gives invalid forl_pc=%td", j, forl_pc);
        sj_bcv_fail(pt, origin, "BAD_FORI_OFFSET", pc, msg);
      } else {
        BCIns lins = bc[forl_pc];
        BCOp lop = bc_op(lins);
        if (lop != BC_FORL && lop != BC_IFORL && lop != BC_JFORL) {
          snprintf(msg, sizeof(msg), "FORI at %u expects FORL at %td, found op=%u",
                   (unsigned)pc, forl_pc, (unsigned)lop);
          sj_bcv_fail(pt, origin, "FORI_MISSING_FORL", pc, msg);
        } else if (bc_a(lins) != a) {
          snprintf(msg, sizeof(msg), "FORI base=%u != FORL base=%u at %td",
                   (unsigned)a, (unsigned)bc_a(lins), forl_pc);
          sj_bcv_fail(pt, origin, "FORI_FORL_BASE_MISMATCH", pc, msg);
        } else if ((lop == BC_FORL || lop == BC_IFORL) &&
                   forl_pc + 1 + bc_j(lins) != (ptrdiff_t)pc + 1) {
          snprintf(msg, sizeof(msg), "FORL at %td targets %td != FORI+1 (%u)",
                   forl_pc, forl_pc + 1 + bc_j(lins), (unsigned)(pc + 1));
          sj_bcv_fail(pt, origin, "FORI_FORL_TARGET_MISMATCH", pc, msg);
        }
      }
    } else if (op == BC_FORL || op == BC_IFORL) {
      ptrdiff_t j = bc_j(ins);
      ptrdiff_t fori_pc = (ptrdiff_t)pc + j;
      if (a + 3 >= fsz) {
        snprintf(msg, sizeof(msg), "FORL base=%u + 3 >= framesize=%u",
                 (unsigned)a, (unsigned)fsz);
        sj_bcv_fail(pt, origin, "FORL_OOB_SLOTS", pc, msg);
      }
      if (j >= 0 || fori_pc < 1 || fori_pc >= (ptrdiff_t)pc) {
        snprintf(msg, sizeof(msg), "FORL j=%td gives invalid fori_pc=%td", j, fori_pc);
        sj_bcv_fail(pt, origin, "BAD_FORL_OFFSET", pc, msg);
      } else {
        BCIns iins = bc[fori_pc];
        BCOp iop = bc_op(iins);
        if ((iop != BC_FORI && iop != BC_JFORI) ||
            bc_a(iins) != a ||
            fori_pc + 1 + bc_j(iins) != (ptrdiff_t)pc + 1) {
          snprintf(msg, sizeof(msg), "FORL at %u unmatched with op=%u at %td",
                   (unsigned)pc, (unsigned)iop, fori_pc);
          sj_bcv_fail(pt, origin, "FORL_UNMATCHED_FORI", pc, msg);
        }
      }
    }

    /* 6. BC_ITERL / BC_IITERL / BC_ITERN pairing. */
    if (op == BC_ITERL || op == BC_IITERL) {
      ptrdiff_t j = bc_j(ins);
      g_sj_bcv_stats.loops_checked++;
      if (j >= 0) {
        snprintf(msg, sizeof(msg), "ITERL has non-negative bc_j=%td", j);
        sj_bcv_fail(pt, origin, "ITERL_NONNEG_JUMP", pc, msg);
      }
      if (pc < 2 || (bc_op(bc[pc - 1]) != BC_ITERC && bc_op(bc[pc - 1]) != BC_ITERN)) {
        snprintf(msg, sizeof(msg), "ITERL lacks preceding ITERC/ITERN (prev=%u)",
                 pc >= 1 ? (unsigned)bc_op(bc[pc - 1]) : 999u);
        sj_bcv_fail(pt, origin, "ITERL_MISSING_ITER", pc, msg);
      } else if (bc_a(bc[pc - 1]) != a) {
        snprintf(msg, sizeof(msg), "ITERL base=%u != ITERC/ITERN base=%u",
                 (unsigned)a, (unsigned)bc_a(bc[pc - 1]));
        sj_bcv_fail(pt, origin, "ITERL_BASE_MISMATCH", pc, msg);
      }
    } else if (op == BC_ITERN) {
      if (pc + 1 >= n ||
          (bc_op(bc[pc + 1]) != BC_ITERL && bc_op(bc[pc + 1]) != BC_IITERL &&
           bc_op(bc[pc + 1]) != BC_JITERL)) {
        sj_bcv_fail(pt, origin, "ITERN_MISSING_ITERL", pc,
                    "BC_ITERN not immediately followed by BC_ITERL/IITERL/JITERL");
      }
    }

    /* 7. BC_LOOP / BC_ILOOP back-edge consistency. */
    if (op == BC_LOOP || op == BC_ILOOP) {
      ptrdiff_t j = bc_j(ins);
      g_sj_bcv_stats.loops_checked++;
      /* parse_label emits -1 for a goto target without a known loop extent. */
      if (j < -1) {
        snprintf(msg, sizeof(msg), "BC_LOOP has negative bc_j=%td", j);
        sj_bcv_fail(pt, origin, "LOOP_NEG_JUMP", pc, msg);
      } else if (j > 0) {
        ptrdiff_t end_pc = (ptrdiff_t)pc + j; /* == (pc + 1 + j) - 1 */
        if (end_pc < (ptrdiff_t)pc + 1 || end_pc >= (ptrdiff_t)n) {
          snprintf(msg, sizeof(msg), "BC_LOOP end_pc=%td out of bounds [pc+1..%u)",
                   end_pc, (unsigned)n);
          sj_bcv_fail(pt, origin, "LOOP_BAD_ENDPC", pc, msg);
        } else {
          BCIns eins = bc[end_pc];
          BCOp eop = bc_op(eins);
          if ((eop == BC_JMP || eop == BC_UCLO) && bc_j(eins) < 0) {
            ptrdiff_t back_tgt = end_pc + 1 + bc_j(eins);
            if (back_tgt > (ptrdiff_t)pc) {
              snprintf(msg, sizeof(msg),
                       "BC_LOOP back-edge at %td jumps to %td > loop_pc=%u",
                       end_pc, back_tgt, (unsigned)pc);
              sj_bcv_fail(pt, origin, "LOOP_BACKEDGE_PAST_HEADER", pc, msg);
            }
          }
        }
      }
    }
  }
}

void sj_bc_verify_proto(const GCproto *pt, const char *origin)
{
  sj_bc_verify_proto_impl(pt, origin);
}

int sj_bc_verify_proto_check(const GCproto *pt, int nonfatal)
{
  int prev_nf = g_sj_bcv_nonfatal;
  uint64_t hits;
  g_sj_bcv_nonfatal = nonfatal ? 1 : 0;
  g_sj_bcv_nonfatal_hits = 0;
  sj_bc_verify_proto_impl(pt, "selftest");
  hits = g_sj_bcv_nonfatal_hits;
  g_sj_bcv_nonfatal = prev_nf;
  return (int)hits;
}

#endif /* SJ_VERIFIER */
#endif /* SJ_BC_VERIFY_H */
