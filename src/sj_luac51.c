/*
** StarveJIT: Native PUC-Rio Lua 5.1 bytecode (\x1bLuaQ) frontend & transpiler.
**
** Transpiles standard and obfuscated/anti-decompiler PUC-Rio Lua 5.1 binary
** chunks directly into native LuaJIT 2 GCproto bytecode so both the assembly
** interpreter and the tracing JIT compiler execute .luac at full speed.
*/

#define sj_luac51_c
#define LUA_CORE

#include <string.h>
#include <stdlib.h>

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_buf.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_bc.h"
#include "lj_lex.h"
#include "lj_parse.h"
#include "lj_strfmt.h"
#include "lj_debug.h"
#if LJ_HASJIT
#include "lj_jit.h"
#include "lj_dispatch.h"
#endif
#include "sj_luac51.h"

/* -- Zero-overhead Jump-Island Relaxation (STARVEJIT-3Z) ----------------- */

enum {
  SJ_LK_NONE = 0,
  SJ_LK_FORI,
  SJ_LK_FORL,
  SJ_LK_ITER_HEAD,
  SJ_LK_ITER_CALL,
  SJ_LK_ITER_LOOP,
  SJ_LK_ITER_ORPHAN
};

typedef struct SJIsland {
  int32_t *dsts;
  uint32_t len;
  uint32_t cap;
  uint32_t *ht;		/* Open-addressed index table: 0 = empty, slot+1. */
  uint32_t ht_mask;
} SJIsland;

static int sj_island_grow_ht(SJIsland *isl, uint32_t ncap)
{
  uint32_t *nht = (uint32_t *)calloc(ncap, sizeof(uint32_t));
  uint32_t nmask = ncap - 1u, i;
  if (!nht) return 0;
  for (i = 0; i < isl->len; i++) {
    uint32_t idx = ((uint32_t)isl->dsts[i] * 2654435761u) & nmask;
    while (nht[idx] != 0) idx = (idx + 1u) & nmask;
    nht[idx] = i + 1u;
  }
  free(isl->ht);
  isl->ht = nht;
  isl->ht_mask = nmask;
  return 1;
}

static int sj_island_intern(SJIsland *isl, int32_t dst)
{
  uint32_t idx;
  if (!isl->ht) {
    if (!sj_island_grow_ht(isl, 16u)) return 0;
  } else if ((isl->len + 1u) * 2u > isl->ht_mask + 1u) {
    if (!sj_island_grow_ht(isl, (isl->ht_mask + 1u) * 2u)) return 0;
  }
  idx = ((uint32_t)dst * 2654435761u) & isl->ht_mask;
  for (;;) {
    uint32_t v = isl->ht[idx];
    if (v == 0) break;
    if (isl->dsts[v - 1u] == dst) return 1;
    idx = (idx + 1u) & isl->ht_mask;
  }
  if (isl->len >= isl->cap) {
    uint32_t ncap = isl->cap ? isl->cap * 2u : 8u;
    int32_t *nd = (int32_t *)realloc(isl->dsts, ncap * sizeof(int32_t));
    if (!nd) return 0;
    isl->dsts = nd;
    isl->cap = ncap;
  }
  isl->dsts[isl->len] = dst;
  isl->ht[idx] = isl->len + 1u;
  isl->len++;
  return 1;
}

static uint32_t sj_island_find(const SJIsland *isl, int32_t dst)
{
  uint32_t idx = ((uint32_t)dst * 2654435761u) & isl->ht_mask;
  for (;;) {
    uint32_t v = isl->ht[idx];
    if (v == 0) return ~(uint32_t)0;
    if (isl->dsts[v - 1u] == dst) return v - 1u;
    idx = (idx + 1u) & isl->ht_mask;
  }
}

/* Safe bytecode boundary before instruction p where inserting a skip-guarded
** BC_JMP island never splits paired LuaJIT bytecodes or canonical loop headers. */
static int sj_is_safe_island_pos(const BCIns *bc, uint32_t n, uint32_t p)
{
  BCOp prev_op, cur_op;
  if (p < 2u || p >= n) return 0;
  prev_op = bc_op(bc[p - 1u]);
  cur_op = bc_op(bc[p]);
  if (prev_op <= BC_ISNUM) return 0;
  if (prev_op == BC_CALLM || prev_op == BC_CALLMT || prev_op == BC_CALLT ||
      prev_op == BC_ITERC || prev_op == BC_ITERN ||
      (prev_op == BC_CALL && bc_b(bc[p - 1u]) == 0) ||
      (prev_op == BC_VARG && bc_b(bc[p - 1u]) == 0))
    return 0;
  if (cur_op == BC_RETM || cur_op == BC_TSETM ||
      cur_op == BC_CALLM || cur_op == BC_CALLMT ||
      cur_op == BC_ITERL || cur_op == BC_IITERL || cur_op == BC_JITERL ||
      cur_op == BC_FORL || cur_op == BC_IFORL || cur_op == BC_JFORL ||
      cur_op == BC_ITERN || cur_op == BC_ITERC)
    return 0;
  if (prev_op == BC_UCLO ||
      prev_op == BC_FORI || prev_op == BC_JFORI ||
      prev_op == BC_FORL || prev_op == BC_IFORL || prev_op == BC_JFORL ||
      prev_op == BC_ISNEXT ||
      prev_op == BC_ITERL || prev_op == BC_IITERL || prev_op == BC_JITERL)
    return 0;
  if (p + 1u < n) {
    BCOp next_op = bc_op(bc[p + 1u]);
    if (next_op == BC_ITERN || next_op == BC_ITERC || next_op == BC_FORL)
      return 0;
  }
  return 1;
}

static int sj_relax_wide_jmps(const BCIns *bc_in, const BCLine *lines_in,
		       const int32_t *tgt_in, uint32_t nbc,
		       uint8_t framesize,
		       BCIns **bc_out, BCLine **lines_out,
		       uint32_t *nbc_out, uint32_t **orig_to_new_out)
{
  BCIns *cur_bc = NULL;
  BCLine *cur_lines = NULL;
  int32_t *cur_tgt = NULL;
  uint32_t *cum_map = NULL;
  uint32_t cur_n = nbc;
  int pass, rc = 0;

  *bc_out = NULL;
  *lines_out = NULL;
  *nbc_out = 0;
  if (orig_to_new_out) *orig_to_new_out = NULL;

  cur_bc = (BCIns *)malloc(nbc * sizeof(BCIns));
  cur_lines = (BCLine *)malloc(nbc * sizeof(BCLine));
  cur_tgt = (int32_t *)malloc(nbc * sizeof(int32_t));
  cum_map = (uint32_t *)malloc((nbc + 1u) * sizeof(uint32_t));
  if (!cur_bc || !cur_lines || !cur_tgt || !cum_map) {
    rc = -1;
    goto fail;
  }
  memcpy(cur_bc, bc_in, nbc * sizeof(BCIns));
  memcpy(cur_lines, lines_in, nbc * sizeof(BCLine));
  memcpy(cur_tgt, tgt_in, nbc * sizeof(int32_t));
  {
    uint32_t i;
    for (i = 0; i <= nbc; i++) cum_map[i] = i;
  }

  for (pass = 0; pass < 10; pass++) {
    uint32_t pc;
    int has_wide_loop = 0;
    int has_wide_jmp = 0;
    uint8_t *lkind = NULL;
    uint32_t *lpair = NULL;

    /* 1. Scan for any out-of-range jumps (and demote wide BC_LOOP to bc_j=0 sentinel). */
    for (pc = 1u; pc < cur_n; pc++) {
      BCOp op = bc_op(cur_bc[pc]);
      int32_t dst, delta;
      if (bcmode_d(op) != BCMjump) continue;
      dst = cur_tgt[pc];
      if (op == BC_LOOP && dst < 0) continue;
      /* Demote BC_LOOP whenever its paired back-edge jump at dst-1 is wide,
      ** so Step B rerouting that back-edge to an island never leaves rec_setup_root
      ** reading an island-targeted jump as J->bc_min. */
      if (op == BC_LOOP && dst >= 2 && (uint32_t)dst <= cur_n) {
	uint32_t end_pc = (uint32_t)(dst - 1);
	BCOp eop = bc_op(cur_bc[end_pc]);
	if ((eop == BC_JMP || eop == BC_UCLO) && cur_tgt[end_pc] >= 0) {
	  int32_t edelta = cur_tgt[end_pc] - (int32_t)(end_pc + 1u);
	  if (edelta < -32768 || edelta > 32767) {
	    cur_tgt[pc] = -1;
	    continue;
	  }
	}
      }
      delta = dst - (int32_t)(pc + 1u);
      if (delta >= -32768 && delta <= 32767) continue;
      if (op == BC_LOOP) {
	cur_tgt[pc] = -1;
	continue;
      }
      if (op == BC_JMP || op == BC_UCLO) {
	has_wide_jmp = 1;
	continue;
      }
      has_wide_loop = 1;
    }

    /* Check if any paired loop header/tail needs canonical widening (even if only
    ** one of the pair overflowed, e.g. FORI forward or FORL backward). */
    if (has_wide_loop) {
      lkind = (uint8_t *)calloc(cur_n, 1);
      lpair = (uint32_t *)calloc(cur_n, sizeof(uint32_t));
      if (!lkind || !lpair) {
	free(lkind); free(lpair);
	rc = -1;
	goto fail;
      }
      for (pc = 1u; pc < cur_n; pc++) {
	BCOp op = bc_op(cur_bc[pc]);
	if (op == BC_FORI) {
	  int32_t after_loop = cur_tgt[pc];
	  if (after_loop >= (int32_t)pc + 2 && (uint32_t)after_loop <= cur_n) {
	    uint32_t forl_pc = (uint32_t)(after_loop - 1);
	    if (bc_op(cur_bc[forl_pc]) == BC_FORL &&
		cur_tgt[forl_pc] == (int32_t)(pc + 1u)) {
	      int32_t d1 = after_loop - (int32_t)(pc + 1u);
	      int32_t d2 = (int32_t)(pc + 1u) - (int32_t)(forl_pc + 1u);
	      if (d1 < -32768 || d1 > 32767 || d2 < -32768 || d2 > 32767) {
		lkind[pc] = SJ_LK_FORI; lpair[pc] = forl_pc;
		lkind[forl_pc] = SJ_LK_FORL; lpair[forl_pc] = pc;
	      }
	    }
	  }
	} else if (op == BC_ITERL) {
	  int32_t body_start = cur_tgt[pc];
	  int32_t d_back = body_start - (int32_t)(pc + 1u);
	  int matched = 0;
	  if (pc >= 3u &&
	      (bc_op(cur_bc[pc - 1u]) == BC_ITERN || bc_op(cur_bc[pc - 1u]) == BC_ITERC) &&
	      body_start >= 2 && (uint32_t)body_start <= pc - 1u) {
	    uint32_t iter_pc = pc - 1u;
	    uint32_t head_pc = (uint32_t)(body_start - 1);
	    BCOp hop = bc_op(cur_bc[head_pc]);
	    if ((hop == BC_ISNEXT || hop == BC_JMP) &&
		cur_tgt[head_pc] == (int32_t)iter_pc) {
	      int32_t d_fwd = (int32_t)iter_pc - (int32_t)(head_pc + 1u);
	      if (d_fwd < -32768 || d_fwd > 32767 || d_back < -32768 || d_back > 32767) {
		lkind[head_pc] = SJ_LK_ITER_HEAD; lpair[head_pc] = iter_pc;
		lkind[iter_pc] = SJ_LK_ITER_CALL; lpair[iter_pc] = head_pc;
		lkind[pc] = SJ_LK_ITER_LOOP; lpair[pc] = head_pc;
	      }
	      matched = 1;
	    }
	  }
	  if (!matched && (d_back < -32768 || d_back > 32767))
	    lkind[pc] = SJ_LK_ITER_ORPHAN;
	}
      }
      /* Verify every overflowing non-JMP/UCLO loop op was matched. */
      for (pc = 1u; pc < cur_n; pc++) {
	BCOp op = bc_op(cur_bc[pc]);
	int32_t delta;
	if (bcmode_d(op) != BCMjump || op == BC_JMP || op == BC_UCLO || op == BC_LOOP)
	  continue;
	delta = cur_tgt[pc] - (int32_t)(pc + 1u);
	if ((delta < -32768 || delta > 32767) && lkind[pc] == SJ_LK_NONE) {
	  free(lkind); free(lpair);
	  rc = -2;
	  goto fail;
	}
      }

      /* Step A: Emit canonical 4/5-insn trampolines for wide loops. */
      {
	uint32_t *step_map = (uint32_t *)malloc((cur_n + 1u) * sizeof(uint32_t));
	uint32_t new_n = 1u;
	BCIns *next_bc = NULL;
	BCLine *next_lines = NULL;
	int32_t *next_tgt = NULL;
	if (!step_map) {
	  free(lkind); free(lpair);
	  rc = -1;
	  goto fail;
	}
	step_map[0] = 0;
	for (pc = 1u; pc < cur_n; pc++) {
	  step_map[pc] = new_n;
	  switch (lkind[pc]) {
	  case SJ_LK_FORI: new_n += 4u; break;
	  case SJ_LK_ITER_HEAD: new_n += 5u; break;
	  case SJ_LK_ITER_LOOP: break;  /* Removed; maps to after_loop. */
	  case SJ_LK_ITER_ORPHAN: new_n += 3u; break;
	  default: new_n += 1u; break;
	  }
	}
	step_map[cur_n] = new_n;
	if (new_n >= LJ_MAX_BCINS) {
	  free(step_map); free(lkind); free(lpair);
	  rc = -2;
	  goto fail;
	}
	next_bc = (BCIns *)malloc(new_n * sizeof(BCIns));
	next_lines = (BCLine *)malloc(new_n * sizeof(BCLine));
	next_tgt = (int32_t *)malloc(new_n * sizeof(int32_t));
	if (!next_bc || !next_lines || !next_tgt) {
	  free(next_bc); free(next_lines); free(next_tgt);
	  free(step_map); free(lkind); free(lpair);
	  rc = -1;
	  goto fail;
	}
	next_bc[0] = cur_bc[0];
	next_lines[0] = cur_lines[0];
	next_tgt[0] = -1;
	for (pc = 1u; pc < cur_n; pc++) {
	  uint32_t np = step_map[pc];
	  switch (lkind[pc]) {
	  case SJ_LK_FORI: {
	    uint32_t forl_pc = lpair[pc];
	    BCReg base = bc_a(cur_bc[pc]);
	    next_bc[np + 0u] = BCINS_AJ(BC_FORI, base, 2);
	    next_lines[np + 0u] = cur_lines[pc];
	    next_tgt[np + 0u] = (int32_t)(np + 3u);
	    next_bc[np + 1u] = BCINS_AJ(BC_JMP, framesize, 2);
	    next_lines[np + 1u] = cur_lines[pc];
	    next_tgt[np + 1u] = (int32_t)(np + 4u);
	    next_bc[np + 2u] = BCINS_AJ(BC_FORL, base, -2);
	    next_lines[np + 2u] = cur_lines[forl_pc];
	    next_tgt[np + 2u] = (int32_t)(np + 1u);
	    next_bc[np + 3u] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np + 3u] = cur_lines[pc];
	    next_tgt[np + 3u] = (int32_t)step_map[forl_pc + 1u];
	    break;
	  }
	  case SJ_LK_FORL: {
	    uint32_t fori_pc = lpair[pc];
	    next_bc[np] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np] = cur_lines[pc];
	    next_tgt[np] = (int32_t)(step_map[fori_pc] + 2u);
	    break;
	  }
	  case SJ_LK_ITER_HEAD: {
	    uint32_t iter_pc = lpair[pc];
	    uint32_t iterl_pc = iter_pc + 1u;
	    next_bc[np + 0u] = BCINS_AJ(bc_op(cur_bc[pc]), bc_a(cur_bc[pc]), 1);
	    next_lines[np + 0u] = cur_lines[pc];
	    next_tgt[np + 0u] = (int32_t)(np + 2u);
	    next_bc[np + 1u] = BCINS_AJ(BC_JMP, framesize, 3);
	    next_lines[np + 1u] = cur_lines[pc];
	    next_tgt[np + 1u] = (int32_t)(np + 5u);
	    next_bc[np + 2u] = cur_bc[iter_pc];
	    next_lines[np + 2u] = cur_lines[iter_pc];
	    next_tgt[np + 2u] = -1;
	    next_bc[np + 3u] = BCINS_AJ(BC_ITERL, bc_a(cur_bc[iterl_pc]), -3);
	    next_lines[np + 3u] = cur_lines[iterl_pc];
	    next_tgt[np + 3u] = (int32_t)(np + 1u);
	    next_bc[np + 4u] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np + 4u] = cur_lines[iterl_pc];
	    next_tgt[np + 4u] = (int32_t)step_map[iterl_pc + 1u];
	    break;
	  }
	  case SJ_LK_ITER_CALL: {
	    uint32_t head_pc = lpair[pc];
	    next_bc[np] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np] = cur_lines[pc];
	    next_tgt[np] = (int32_t)(step_map[head_pc] + 2u);
	    break;
	  }
	  case SJ_LK_ITER_LOOP:
	    break;
	  case SJ_LK_ITER_ORPHAN: {
	    next_bc[np + 0u] = BCINS_AJ(BC_IITERL, bc_a(cur_bc[pc]), 1);
	    next_lines[np + 0u] = cur_lines[pc];
	    next_tgt[np + 0u] = (int32_t)(np + 2u);
	    next_bc[np + 1u] = BCINS_AJ(BC_JMP, framesize, 1);
	    next_lines[np + 1u] = cur_lines[pc];
	    next_tgt[np + 1u] = (int32_t)(np + 3u);
	    next_bc[np + 2u] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np + 2u] = cur_lines[pc];
	    next_tgt[np + 2u] = (int32_t)step_map[cur_tgt[pc]];
	    break;
	  }
	  default:
	    next_bc[np] = cur_bc[pc];
	    next_lines[np] = cur_lines[pc];
	    if (cur_tgt[pc] >= 0)
	      next_tgt[np] = (int32_t)step_map[cur_tgt[pc]];
	    else
	      next_tgt[np] = -1;
	    break;
	  }
	}
	{
	  uint32_t i;
	  for (i = 0; i <= nbc; i++) cum_map[i] = step_map[cum_map[i]];
	}
	free(step_map); free(lkind); free(lpair);
	free(cur_bc); free(cur_lines); free(cur_tgt);
	cur_bc = next_bc; cur_lines = next_lines; cur_tgt = next_tgt; cur_n = new_n;
	continue;
      }
    }

    if (!has_wide_jmp)
      break;  /* Converged: every jump strictly fits in [-32768..+32767]! */

      /* Step B: Place stepping-stone BC_JMP islands for all wide BC_JMP / BC_UCLO. */
    {
      uint32_t step = (pass <= 1) ? 24000u : (pass <= 3) ? 16000u : 8000u;
      uint32_t search_rad = (step >= 16000u) ? 8000u : 2600u;
      uint32_t max_anchors = cur_n / step + 4u;
      uint32_t *anchors = (uint32_t *)malloc(max_anchors * sizeof(uint32_t));
      uint8_t *unsafe = (uint8_t *)calloc(cur_n, 1);
      SJIsland *isl = NULL;
      uint32_t *isl_base = NULL;
      uint32_t *step_map = NULL;
      BCIns *next_bc = NULL;
      BCLine *next_lines = NULL;
      int32_t *next_tgt = NULL;
      uint32_t n_anchors = 0, pos = step, prev_a = 1u, ai, new_n;
      uint64_t new_n64;
      if (!anchors || !unsafe) { rc = -1; goto stepb_fail; }

      /* Forbid island anchors that would detach a custom-iterator BC_JMP header
      ** from BC_ITERL's body_start, split SJ_LK_ITER_ORPHAN's np+2 target, or
      ** detach a BC_LOOP's after_loop target from its paired backward BC_JMP. */
      for (pc = 1u; pc < cur_n; pc++) {
	BCOp op = bc_op(cur_bc[pc]);
	if ((op == BC_ITERL || op == BC_IITERL || op == BC_JITERL || op == BC_LOOP) &&
	    cur_tgt[pc] >= 1 && (uint32_t)cur_tgt[pc] < cur_n) {
	  unsafe[(uint32_t)cur_tgt[pc]] = 1;
	}
      }

      while (pos < cur_n - 1u) {
	uint32_t found = 0, d;
	for (d = 0; d <= search_rad; d++) {
	  if (pos + d < cur_n && pos + d > prev_a + 1u &&
	      !unsafe[pos + d] &&
	      sj_is_safe_island_pos(cur_bc, cur_n, pos + d)) {
	    found = pos + d; break;
	  }
	  if (d > 0 && pos > d && pos - d > prev_a + 1u &&
	      !unsafe[pos - d] &&
	      sj_is_safe_island_pos(cur_bc, cur_n, pos - d)) {
	    found = pos - d; break;
	  }
	}
	if (!found) {
	  rc = -2;
	  goto stepb_fail;
	}
	if (n_anchors >= max_anchors) {
	  uint32_t nm = max_anchors * 2u;
	  uint32_t *na = (uint32_t *)realloc(anchors, nm * sizeof(uint32_t));
	  if (!na) { rc = -1; goto stepb_fail; }
	  anchors = na; max_anchors = nm;
	}
	anchors[n_anchors++] = found;
	prev_a = found;
	pos = found + step;
      }
      free(unsafe);
      unsafe = NULL;

      if (n_anchors == 0) {
	rc = -2;
	goto stepb_fail;
      }

      isl = (SJIsland *)calloc(n_anchors, sizeof(SJIsland));
      isl_base = (uint32_t *)calloc(n_anchors, sizeof(uint32_t));
      step_map = (uint32_t *)malloc((cur_n + 1u) * sizeof(uint32_t));
      if (!isl || !isl_base || !step_map) {
	rc = -1;
	goto stepb_fail;
      }

      /* Collect deduplicated destinations at each crossed anchor. */
      for (pc = 1u; pc < cur_n; pc++) {
	BCOp op = bc_op(cur_bc[pc]);
	int32_t dst, delta;
	if ((op != BC_JMP && op != BC_UCLO) || cur_tgt[pc] < 0) continue;
	dst = cur_tgt[pc];
	delta = dst - (int32_t)(pc + 1u);
	if (delta >= -32768 && delta <= 32767) continue;
	if (dst > (int32_t)pc) {
	  uint32_t k, added = 0;
	  for (k = 0; k < n_anchors; k++) {
	    if ((int32_t)anchors[k] <= (int32_t)pc) continue;
	    if ((int32_t)anchors[k] >= dst) break;
	    if (!sj_island_intern(&isl[k], dst)) { rc = -1; goto stepb_fail; }
	    added = 1;
	  }
	  if (!added) { rc = -2; goto stepb_fail; }
	} else {
	  uint32_t k, added = 0;
	  for (k = n_anchors; k > 0; k--) {
	    uint32_t idx = k - 1u;
	    if ((int32_t)anchors[idx] >= (int32_t)pc) continue;
	    if ((int32_t)anchors[idx] <= dst) break;
	    if (!sj_island_intern(&isl[idx], dst)) { rc = -1; goto stepb_fail; }
	    added = 1;
	  }
	  if (!added) { rc = -2; goto stepb_fail; }
	}
      }

      /* Build step_map[0..cur_n] and island base PCs (64-bit checked against LJ_MAX_BCINS). */
      step_map[0] = 0;
      new_n64 = 1u;
      ai = 0;
      for (pc = 1u; pc < cur_n; pc++) {
	if (ai < n_anchors && pc == anchors[ai]) {
	  if (isl[ai].len > 0) {
	    /* [new_n] = skip BC_JMP, [new_n+1 .. new_n+len] = stepping stones. */
	    if (new_n64 + 1u + (uint64_t)isl[ai].len >= (uint64_t)LJ_MAX_BCINS) {
	      rc = -2;
	      goto stepb_fail;
	    }
	    isl_base[ai] = (uint32_t)(new_n64 + 1u);
	    new_n64 += 1u + (uint64_t)isl[ai].len;
	  }
	  ai++;
	}
	if (new_n64 >= (uint64_t)LJ_MAX_BCINS) { rc = -2; goto stepb_fail; }
	step_map[pc] = (uint32_t)(new_n64++);
      }
      if (new_n64 >= (uint64_t)LJ_MAX_BCINS) { rc = -2; goto stepb_fail; }
      new_n = (uint32_t)new_n64;
      step_map[cur_n] = new_n;

      next_bc = (BCIns *)malloc(new_n * sizeof(BCIns));
      next_lines = (BCLine *)malloc(new_n * sizeof(BCLine));
      next_tgt = (int32_t *)malloc(new_n * sizeof(int32_t));
      if (!next_bc || !next_lines || !next_tgt) { rc = -1; goto stepb_fail; }
      next_bc[0] = cur_bc[0];
      next_lines[0] = cur_lines[0];
      next_tgt[0] = -1;

      /* Emit skip-guarded islands + remapped original instructions. */
      ai = 0;
      for (pc = 1u; pc < cur_n; pc++) {
	uint32_t np;
	if (ai < n_anchors && pc == anchors[ai]) {
	  if (isl[ai].len > 0) {
	    uint32_t skip_pc = isl_base[ai] - 1u;
	    uint32_t s;
	    BCLine ln = cur_lines[pc];
	    next_bc[skip_pc] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[skip_pc] = ln;
	    next_tgt[skip_pc] = (int32_t)step_map[pc];
	    for (s = 0; s < isl[ai].len; s++) {
	      int32_t old_dst = isl[ai].dsts[s];
	      uint32_t slot_pc = isl_base[ai] + s;
	      uint32_t hop_pc;
	      if ((int32_t)anchors[ai] < old_dst) {
		if (ai + 1u < n_anchors && (int32_t)anchors[ai + 1u] < old_dst) {
		  uint32_t s2 = sj_island_find(&isl[ai + 1u], old_dst);
		  hop_pc = isl_base[ai + 1u] + s2;
		} else {
		  hop_pc = step_map[old_dst];
		}
	      } else {
		if (ai > 0 && (int32_t)anchors[ai - 1u] > old_dst) {
		  uint32_t s2 = sj_island_find(&isl[ai - 1u], old_dst);
		  hop_pc = isl_base[ai - 1u] + s2;
		} else {
		  hop_pc = step_map[old_dst];
		}
	      }
	      next_bc[slot_pc] = BCINS_AJ(BC_JMP, framesize, 0);
	      next_lines[slot_pc] = ln;
	      next_tgt[slot_pc] = (int32_t)hop_pc;
	    }
	  }
	  ai++;
	}
	np = step_map[pc];
	next_bc[np] = cur_bc[pc];
	next_lines[np] = cur_lines[pc];
	if (cur_tgt[pc] < 0) {
	  next_tgt[np] = -1;
	} else {
	  int32_t old_dst = cur_tgt[pc];
	  int32_t old_delta = old_dst - (int32_t)(pc + 1u);
	  BCOp op = bc_op(cur_bc[pc]);
	  if ((op == BC_JMP || op == BC_UCLO) &&
	      (old_delta < -32768 || old_delta > 32767)) {
	    uint32_t k_first = ~(uint32_t)0;
	    if (old_dst > (int32_t)pc) {
	      uint32_t k;
	      for (k = 0; k < n_anchors; k++) {
		if ((int32_t)anchors[k] > (int32_t)pc) { k_first = k; break; }
	      }
	    } else {
	      uint32_t k;
	      for (k = n_anchors; k > 0; k--) {
		if ((int32_t)anchors[k - 1u] < (int32_t)pc) { k_first = k - 1u; break; }
	      }
	    }
	    if (k_first == ~(uint32_t)0) { rc = -2; goto stepb_fail; }
	    next_tgt[np] = (int32_t)(isl_base[k_first] + sj_island_find(&isl[k_first], old_dst));
	  } else {
	    next_tgt[np] = (int32_t)step_map[old_dst];
	  }
	}
      }

      {
	uint32_t i;
	for (i = 0; i <= nbc; i++) cum_map[i] = step_map[cum_map[i]];
      }
      for (ai = 0; ai < n_anchors; ai++) {
	free(isl[ai].dsts);
	free(isl[ai].ht);
      }
      free(isl); free(isl_base); free(step_map); free(anchors);
      free(cur_bc); free(cur_lines); free(cur_tgt);
      cur_bc = next_bc; cur_lines = next_lines; cur_tgt = next_tgt; cur_n = new_n;
      continue;

    stepb_fail:
      if (isl) {
	for (ai = 0; ai < n_anchors; ai++) {
	  free(isl[ai].dsts);
	  free(isl[ai].ht);
	}
	free(isl);
      }
      free(isl_base); free(step_map); free(unsafe); free(anchors);
      free(next_bc); free(next_lines); free(next_tgt);
      goto fail;
    }
  }

  /* Verify convergence and write final 16-bit biased jump displacements. */
  {
    uint32_t pc;
    for (pc = 1u; pc < cur_n; pc++) {
      BCOp op = bc_op(cur_bc[pc]);
      if (bcmode_d(op) != BCMjump) continue;
      if (op == BC_LOOP && cur_tgt[pc] < 0) {
	setbc_j(&cur_bc[pc], 0);
      } else {
	int32_t delta = cur_tgt[pc] - (int32_t)(pc + 1u);
	if (delta < -32768 || delta > 32767) {
	  rc = -2;
	  goto fail;
	}
	setbc_j(&cur_bc[pc], delta);
      }
    }
  }

  free(cur_tgt);
  *bc_out = cur_bc;
  *lines_out = cur_lines;
  *nbc_out = cur_n;
  if (orig_to_new_out) *orig_to_new_out = cum_map;
  else free(cum_map);
  return 0;

fail:
  free(cur_bc);
  free(cur_lines);
  free(cur_tgt);
  free(cum_map);
  return rc;
}

#include "luac51/01_format_reader.inc"
#include "luac51/02_transpiler.inc"
#include "luac51/03_emitter_dump.inc"
