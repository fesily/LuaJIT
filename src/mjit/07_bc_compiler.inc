/* ======================================================================== */
/* == Section 5: Compact Single-Pass Bytecode Compiler (Stub-Backed!)     == */
/* ======================================================================== */

static void m_add_fixup(MjitCtx *c, uint32_t patch_pos, uint32_t target_bc)
{
  if (c->nfixups >= c->capfixups) {
    uint32_t ncap = c->capfixups ? c->capfixups * 2u : 64u;
    MjitFixup *nf = (MjitFixup *)realloc(c->fixups, ncap * sizeof(MjitFixup));
    if (!nf) { c->oom = 1; return; }
    c->fixups = nf;
    c->capfixups = ncap;
  }
  c->fixups[c->nfixups].patch_pos = patch_pos;
  c->fixups[c->nfixups].target_bc = target_bc;
  c->nfixups++;
}

static void e_link_stub(MjitCtx *c, uint8_t stub_id, int tail)
{
  if (c->nsfixups >= c->capsfixups) {
    uint32_t ncap = c->capsfixups ? c->capsfixups * 2u : 64u;
    MjitStubFixup *nf = (MjitStubFixup *)realloc(c->sfixups, ncap * sizeof(MjitStubFixup));
    if (!nf) { c->oom = 1; return; }
    c->sfixups = nf;
    c->capsfixups = ncap;
  }
  m_u8(c, tail ? 0xe9 : 0xe8);	/* jmp/call rel32 */
  c->sfixups[c->nsfixups].patch_pos = (uint32_t)c->len;
  c->sfixups[c->nsfixups].stub_id = stub_id;
  c->nsfixups++;
  m_u32(c, 0);
}

static void e_call_stub(MjitCtx *c, uint8_t stub_id)
{
  e_link_stub(c, stub_id, 0);
}

static void e_jmp_bc(MjitCtx *c, uint32_t target_bc)
{
  uint32_t pos = e_jmp_rel32(c);
  m_add_fixup(c, pos, target_bc);
}

static void e_jcc_bc(MjitCtx *c, int cc, uint32_t target_bc)
{
  uint32_t pos = e_jcc_rel32(c, cc);
  m_add_fixup(c, pos, target_bc);
}

static void e_osr_exit(MjitCtx *c, uint32_t bc_idx)
{
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)(c->bc + bc_idx));
  e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
  e_jmp_reg(c, X_RCX);
}

static void m_add_h2c(MjitCtx *c, uint32_t patch_pos, uint32_t cold_off)
{
  if (c->nh2c >= c->caph2c) {
    uint32_t ncap = c->caph2c ? c->caph2c * 2u : 32u;
    MjitColdJmp *nf = (MjitColdJmp *)realloc(c->h2c_fixups, ncap * sizeof(MjitColdJmp));
    if (!nf) { c->oom = 1; return; }
    c->h2c_fixups = nf;
    c->caph2c = ncap;
  }
  c->h2c_fixups[c->nh2c].patch_pos = patch_pos;
  c->h2c_fixups[c->nh2c].target_off = cold_off;
  c->nh2c++;
}

static void m_add_c2h(MjitCtx *c, uint32_t patch_pos, uint32_t hot_off)
{
  if (c->nc2h >= c->capc2h) {
    uint32_t ncap = c->capc2h ? c->capc2h * 2u : 32u;
    MjitColdJmp *nf = (MjitColdJmp *)realloc(c->c2h_fixups, ncap * sizeof(MjitColdJmp));
    if (!nf) { c->oom = 1; return; }
    c->c2h_fixups = nf;
    c->capc2h = ncap;
  }
  c->c2h_fixups[c->nc2h].patch_pos = patch_pos;
  c->c2h_fixups[c->nc2h].target_off = hot_off;
  c->nc2h++;
}

/* Swap active emission buffers between hot stream and per-function cold tail. */
static void mjit_cold_swap(MjitCtx *c)
{
  uint8_t *tb = c->buf; size_t tl = c->len, tc = c->cap;
  MjitStubFixup *ts = c->sfixups; uint32_t tns = c->nsfixups, tcs = c->capsfixups;
  c->buf = c->cold_buf; c->len = c->cold_len; c->cap = c->cold_cap;
  c->sfixups = c->cold_sfixups; c->nsfixups = c->ncold_sfixups; c->capsfixups = c->capcold_sfixups;
  c->cold_buf = tb; c->cold_len = tl; c->cold_cap = tc;
  c->cold_sfixups = ts; c->ncold_sfixups = tns; c->capcold_sfixups = tcs;
}

#define mjit_cold_begin(c)	mjit_cold_swap(c)
#define mjit_cold_end(c)	mjit_cold_swap(c)

/* Inline opcode check + 2-instruction hotcount countdown for MJIT loops:
** - SJ_MJIT_F_BRIDGE_ME: single cmp8 on OFS_DISP_ACTIVE -> cold OSR (0 writes,
**   0 hotcount traffic, full starvejit.profile / SIGPROF visibility).
** - While orig_op: decrements hotcount inline (0 stub calls on 55/56 iters).
** - When compiled (BC_J*): enters STUB_LOOP_T2 on iteration 1 (immune to
**   hotcount collisions or 56-iter lockouts!).
** - When blacklisted (BC_I*): skips hotcount & stub completely when active
**   (0 writes!), falling into STUB_LOOP_T2 -> OSR if sj_mjit_active == 0. */
static void e_emit_loop_t2(MjitCtx *c, uint32_t pc_idx, BCOp orig_op, BCOp interp_op)
{
  uint32_t hot_slot, j_not_orig, j_borrow, j_not_interp, done_off, cold_not_orig, cold_osr;
  if ((c->pt->sj_mjit_flags & SJ_MJIT_F_BRIDGE_ME)) {
    uint32_t j_inact, cold_off;
    e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
    j_inact = e_jcc_rel32(c, MJIT_CC_E);
    cold_off = (uint32_t)c->cold_len;
    m_add_h2c(c, j_inact, cold_off);
    mjit_cold_begin(c);
    e_osr_exit(c, pc_idx);
    mjit_cold_end(c);
    return;
  }
  hot_slot = (uint32_t)((((uintptr_t)(c->bc + pc_idx + 1u)) >> 1) & HOTCOUNT_PCMASK);
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)(c->bc + pc_idx));
  e_cmp8_mi(c, X_RAX, 0, (uint8_t)orig_op);
  j_not_orig = e_jcc_rel32(c, MJIT_CC_NE);
  e_sub16_mi(c, R_DISP, OFS_DISP_HOT + (int32_t)hot_slot, (uint8_t)HOTCOUNT_LOOP);
  j_borrow = e_jcc_rel32(c, MJIT_CC_B);
  done_off = (uint32_t)c->len;

  cold_not_orig = (uint32_t)c->cold_len;
  m_add_h2c(c, j_not_orig, cold_not_orig);
  mjit_cold_begin(c);
  e_cmp8_mi(c, X_RAX, 0, (uint8_t)interp_op);
  j_not_interp = e_jcc_rel32(c, MJIT_CC_NE);
  e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
  m_add_c2h(c, e_jcc_rel32(c, MJIT_CC_NE), done_off);
  e_patch_here(c, j_not_interp);
  cold_osr = (uint32_t)c->len;
  m_add_h2c(c, j_borrow, cold_osr);
  e_mov_ri32(c, X_RDI, pc_idx | ((uint32_t)orig_op << 16) | ((uint32_t)interp_op << 24));
  e_call_stub(c, STUB_LOOP_T2);
  m_add_c2h(c, e_jmp_rel32(c), done_off);
  mjit_cold_end(c);
}

static LJ_AINLINE void e_reload_base(MjitCtx *c)
{
  e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
}

#if LJ_HASFFI
static void e_call_equal_cd(MjitCtx *c, uint32_t pc, uint32_t target,
                            BCIns ins, const BCIns *bc)
{
  uint32_t j_fall, j_osr3, j_osr4;
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_mov_ri32(c, R_ARG3, (uint32_t)ins);
  e_mov_ri64(c, R_ARG4, (uint64_t)(uintptr_t)(bc + pc + 1u));
  e_call_c(c, (const void *)mjit_h_equal_cd);
  e_reload_base(c);
  e_cmp32_ri(c, X_RAX, 1);
  e_jcc_bc(c, MJIT_CC_E, target);
  j_fall = e_jcc_rel32(c, MJIT_CC_B);
  e_cmp32_ri(c, X_RAX, 2);
  j_osr3 = e_jcc_rel32(c, MJIT_CC_NE);
  e_osr_exit(c, pc);
  e_patch_here(c, j_osr3);
  e_cmp32_ri(c, X_RAX, 3);
  j_osr4 = e_jcc_rel32(c, MJIT_CC_NE);
  e_osr_exit(c, pc + 2u);
  e_patch_here(c, j_osr4);
  e_osr_exit(c, target);
  e_patch_here(c, j_fall);
}
#endif

static LJ_AINLINE uint64_t m_tag_gc(const void *ptr, uint32_t tp)
{
  return (uint64_t)(uintptr_t)ptr | ((uint64_t)tp << 47);
}

static LJ_AINLINE uint64_t m_pri_bits(uint32_t d)
{
  return ~((uint64_t)d << 47);
}

static void e_emit_return(MjitCtx *c, int is_vararg)
{
  if (is_vararg) {
    e_mov_rm(c, X_R8, R_BASE, -8);
    e_sub_ri(c, X_R8, (int32_t)FRAME_VARG);
    e_sub_rr(c, R_BASE, X_R8);
    e_add_rr(c, X_RCX, X_R8);
  }
  e_cmp32_mi(c, R_L, OFS_L_SJTC_LEN, 0);
  {
    uint32_t j_no_tc = e_jcc_rel32(c, MJIT_CC_E);
    e_push(c, X_RAX);
    e_push(c, X_RCX);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_prune_tc);
    e_pop(c, X_RCX);
    e_pop(c, X_RAX);
    e_patch_here(c, j_no_tc);
  }
  e_pop(c, R_KBASE);
  e_ret(c);
}

/* Compact BC_CALL: direct native Tier-1 call fast path + 15B stub_call fallback! */
static void e_emit_call(MjitCtx *c, uint32_t pc_idx, uint32_t ra,
                        uint32_t nres1, uint32_t nargs1)
{
  int32_t frame_delta = (int32_t)((ra + 2u) * 8u);
  uint32_t j_s1, j_s2, j_s3, j_s4, j_s5, j_s6;

  /* Write genuine FRAME_LUA caller PC into [new_base - 8]. */
  e_mov_ri64(c, X_RDX, (uint64_t)(uintptr_t)(c->bc + pc_idx + 1u));
  e_mov_mr(c, R_BASE, (int32_t)((ra + 1u) * 8u), X_RDX);

  /* Check callee is fixed-arg Tier-1 Lua function, active, and NOT promoted to BC_JFUNCF! */
  if (c->rax_slot != (int)ra)
    e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
  j_s1 = e_check_tp_clear(c, X_RAX, X_R11, LJ_TFUNC);
  e_cmp8_mi(c, X_RAX, OFS_FN_FFID, FF_LUA);
  j_s2 = e_jcc_rel32(c, MJIT_CC_NE);
  e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
  j_s3 = e_jcc_rel32(c, MJIT_CC_E);
  e_mov_rm(c, X_RCX, X_RAX, OFS_FN_PC);
  /* CRITICAL: if callee was promoted to Tier-2 BC_JFUNCF, dispatch to Tier-2!
  ** EXCEPT if callee is flagged SJ_MJIT_F_BRIDGE_ME (recursive/polymorphic):
  ** keep recursive calls natively in Tier-1.5 instead of ping-ponging into Tier-2! */
  e_cmp8_mi(c, X_RCX, 0, (uint8_t)BC_JFUNCF);
  {
    uint32_t j_not_jf = e_jcc_rel32(c, MJIT_CC_NE);
    e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
    j_s4 = e_jcc_rel32(c, MJIT_CC_E);
    e_patch_here(c, j_not_jf);
  }
  e_test8_mi(c, X_RCX, OFS_PC2PT_FLAGS, (uint8_t)PROTO_VARARG);
  j_s5 = e_jcc_rel32(c, MJIT_CC_NE);
  e_mov_rm(c, X_RAX, X_RCX, OFS_PC2PT_ENTRY);
  e_test_rr(c, X_RAX, X_RAX);
  j_s6 = e_jcc_rel32(c, MJIT_CC_E);

  /* DIRECT NATIVE x86-64 CALL! Keep L->base synced for accurate profiler attribution. */
  e_add_ri(c, R_BASE, frame_delta);
  e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
  e_mov_ri32(c, X_RDX, nargs1);
  e_call_reg(c, X_RAX);

  /* CRITICAL (async SIGPROF safety): Restore L->base to caller_base BEFORE
  ** writing return values into [callee_base - 16] / [callee_base - 8] (which
  ** overwrites the callee's FRAME_LUA PC slot!). */
  e_lea(c, X_R9, R_BASE, -frame_delta);
  e_mov_mr(c, R_L, OFS_L_BASE, X_R9);

  if (nres1 == 1u) {
    e_sub_ri(c, R_BASE, frame_delta);
  } else if (nres1 == 2u) {
    uint32_t j_zero;
    e_mov_ri64(c, X_RDX, (uint64_t)-1);
    e_cmp32_ri(c, X_RAX, 1);
    j_zero = e_jcc_rel32(c, MJIT_CC_BE);
    e_mov_rm_sib(c, X_RDX, R_BASE, X_RCX, 0, 0);
    e_patch_here(c, j_zero);
    e_sub_ri(c, R_BASE, frame_delta);
    e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RDX);
  } else if (nres1 > 2u) {
    uint32_t want = nres1 - 1u;
    uint32_t j_copy_done, j_fill_done;
    e_mov_rr(c, X_R8, R_BASE);
    e_add_rr(c, X_R8, X_RCX);
    e_lea(c, X_R9, R_BASE, -16);
    e_mov32_rr(c, X_RDX, X_RAX);
    e_sub32_ri(c, X_RDX, 1);
    e_cmp32_ri(c, X_RDX, (int32_t)want);
    {
      uint32_t j_le = e_jcc_rel32(c, MJIT_CC_BE);
      e_mov_ri32(c, X_RDX, want);
      e_patch_here(c, j_le);
    }
    e_mov_ri32(c, X_R10, want);
    e_sub_rr(c, X_R10, X_RDX);
    e_test32_rr(c, X_RDX, X_RDX);
    j_copy_done = e_jcc_rel32(c, MJIT_CC_E);
    {
      uint32_t lp = (uint32_t)c->len;
      e_mov_rm(c, X_R11, X_R8, 0);
      e_mov_mr(c, X_R9, 0, X_R11);
      e_add_ri(c, X_R8, 8);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_RDX, 1);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_patch_here(c, j_copy_done);
    e_test32_rr(c, X_R10, X_R10);
    j_fill_done = e_jcc_rel32(c, MJIT_CC_E);
    {
      uint32_t lp = (uint32_t)c->len;
      e_mov64_mi32(c, X_R9, 0, -1);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_R10, 1);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_patch_here(c, j_fill_done);
    e_sub_ri(c, R_BASE, frame_delta);
  } else {
    uint32_t j_copy_done;
    e_mov_rm(c, X_R10, R_L, OFS_L_CFRAME);
    e_alu64_ri(c, 4, X_R10, (int32_t)CFRAME_RAWMASK);
    e_mov32_mr(c, X_R10, CFRAME_OFS_MULTRES, X_RAX);
    e_mov_rr(c, X_R8, R_BASE);
    e_add_rr(c, X_R8, X_RCX);
    e_lea(c, X_R9, R_BASE, -16);
    e_sub32_ri(c, X_RAX, 1);
    j_copy_done = e_jcc_rel32(c, MJIT_CC_E);
    {
      uint32_t lp = (uint32_t)c->len;
      e_mov_rm(c, X_R11, X_R8, 0);
      e_mov_mr(c, X_R9, 0, X_R11);
      e_add_ri(c, X_R8, 8);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_RAX, 1);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_patch_here(c, j_copy_done);
    e_sub_ri(c, R_BASE, frame_delta);
  }

  if (c->use_cold) {
    uint32_t j_inact, done_off, cold_inact, cold_slow;
    e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
    j_inact = e_jcc_rel32(c, MJIT_CC_E);
    done_off = (uint32_t)c->len;

    cold_inact = (uint32_t)c->cold_len;
    m_add_h2c(c, j_inact, cold_inact);
    mjit_cold_begin(c);
    e_osr_exit(c, pc_idx + 1u);

    /* Compact slow path via STUB_CALL / STUB_CALL_IC outlined in cold tail! */
    cold_slow = (uint32_t)c->len;
    m_add_h2c(c, j_s1, cold_slow);
    m_add_h2c(c, j_s2, cold_slow);
    m_add_h2c(c, j_s3, cold_slow);
    m_add_h2c(c, j_s4, cold_slow);
    m_add_h2c(c, j_s5, cold_slow);
    m_add_h2c(c, j_s6, cold_slow);
    e_mov_ri32(c, X_RDI, ra | (nres1 << 8) | ((pc_idx + 1u) << 16));
    e_mov_ri32(c, X_RSI, nargs1);
    if (c->call_ics && nres1 >= 1u && nres1 <= 4u && nargs1 >= 2u) {
      e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)&c->call_ics[c->call_ic_next++]);
      e_call_stub(c, STUB_CALL_IC);
    } else {
      e_call_stub(c, STUB_CALL);
    }
    m_add_c2h(c, e_jmp_rel32(c), done_off);
    mjit_cold_end(c);
  } else {
    uint32_t j_done;
    e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
    {
      uint32_t j_act = e_jcc_rel32(c, MJIT_CC_NE);
      e_osr_exit(c, pc_idx + 1u);
      e_patch_here(c, j_act);
    }
    j_done = e_jmp_rel32(c);
    e_patch_here(c, j_s1);
    e_patch_here(c, j_s2);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_patch_here(c, j_s6);
    e_mov_ri32(c, X_RDI, ra | (nres1 << 8) | ((pc_idx + 1u) << 16));
    e_mov_ri32(c, X_RSI, nargs1);
    if (c->call_ics && nres1 >= 1u && nres1 <= 4u && nargs1 >= 2u) {
      e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)&c->call_ics[c->call_ic_next++]);
      e_call_stub(c, STUB_CALL_IC);
    } else {
      e_call_stub(c, STUB_CALL);
    }
    e_patch_here(c, j_done);
  }
}

static void e_emit_callt(MjitCtx *c, uint32_t pc_idx, uint32_t ra, uint32_t nargs1)
{
  uint32_t j_s1, j_s2, j_s3, j_s4, j_s5, j_s6, j_s7;

  if (c->pt->flags & PROTO_VARARG) {
    e_osr_exit(c, pc_idx);
    return;
  }

  if (c->rax_slot != (int)ra)
    e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
  e_mov_rr(c, X_R9, X_RAX);
  j_s1 = e_check_tp_clear(c, X_RAX, X_R11, LJ_TFUNC);
  e_cmp8_mi(c, X_RAX, OFS_FN_FFID, FF_LUA);
  j_s2 = e_jcc_rel32(c, MJIT_CC_NE);
  e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
  j_s3 = e_jcc_rel32(c, MJIT_CC_E);
  e_mov_rm(c, X_RCX, X_RAX, OFS_FN_PC);
  e_cmp8_mi(c, X_RCX, 0, (uint8_t)BC_JFUNCF);
  {
    uint32_t j_not_jf = e_jcc_rel32(c, MJIT_CC_NE);
    e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
    j_s4 = e_jcc_rel32(c, MJIT_CC_E);
    e_patch_here(c, j_not_jf);
  }
  e_test8_mi(c, X_RCX, OFS_PC2PT_FLAGS, (uint8_t)PROTO_VARARG);
  j_s5 = e_jcc_rel32(c, MJIT_CC_NE);
  e_mov_rm(c, X_R8, X_RCX, OFS_PC2PT_ENTRY);
  e_test_rr(c, X_R8, X_R8);
  j_s6 = e_jcc_rel32(c, MJIT_CC_E);
  /* Lua 5.1 tail-call depth parity: OSR-exit to BC_CALLT_Z when deep stack is
  ** at budget <= 0 so sj_check_tailcall_depth enforces exact depth before collapse. */
  e_test32_mi(c, R_L, OFS_L_STACKSIZE, -32768);
  {
    uint32_t j_shallow = e_branch8(c, MJIT_CC_E);
    e_cmp32_mi(c, R_L, OFS_L_CALL_BUDGET, 0);
    j_s7 = e_jcc_rel32(c, MJIT_CC_LE);
    e_patch8_here(c, j_shallow);
  }

  e_mov_rm(c, X_RAX, R_L, OFS_L_OPENUV);
  e_test_rr(c, X_RAX, X_RAX);
  {
    uint32_t j_no_uv1 = e_jcc_rel32(c, MJIT_CC_E);
    e_cmp_rm(c, R_BASE, X_RAX, OFS_UV_V);
    {
      uint32_t j_no_uv2 = e_jcc_rel32(c, MJIT_CC_A);
      e_mov_rr(c, X_RDX, R_BASE);
      e_call_stub(c, STUB_CLOSEUV);
      e_mov_rm(c, X_R9, R_BASE, (int32_t)(ra * 8u));
      /* Restore callee MJIT entry in X_R8 after STUB_CLOSEUV clobbered volatile regs. */
      e_mov_rr(c, X_R8, X_R9);
      e_cleartp(c, X_R8);
      e_mov_rm(c, X_R8, X_R8, OFS_FN_PC);
      e_mov_rm(c, X_R8, X_R8, OFS_PC2PT_ENTRY);
      e_patch_here(c, j_no_uv2);
    }
    e_patch_here(c, j_no_uv1);
  }

  e_mov_mr(c, R_BASE, -16, X_R9);
  {
    uint32_t nargs = nargs1 > 0 ? nargs1 - 1u : 0u;
    uint32_t i;
    for (i = 0; i < nargs; i++) {
      e_mov_rm(c, X_RAX, R_BASE, (int32_t)((ra + 2u + i) * 8u));
      e_mov_mr(c, R_BASE, (int32_t)(i * 8u), X_RAX);
    }
  }

  /* Fast zero-push tail-call record (preserves X_R8 on fast path!). */
  e_call_stub(c, STUB_TAILCALL_REC);

  e_pop(c, R_KBASE);
  e_mov_ri32(c, X_RDX, nargs1);
  e_jmp_reg(c, X_R8);

  if (c->use_cold) {
    uint32_t cold_s2, cold_osr;
    cold_s2 = (uint32_t)c->cold_len;
    m_add_h2c(c, j_s2, cold_s2);
    mjit_cold_begin(c);
    /* A C callee returns to the next instruction before exiting this
    ** method. Only fold an exact single-result forwarding continuation. */
    if (nargs1 == 2 && G(c->L)->sj_direct_count &&
        pc_idx + 1u < c->sizebc &&
        c->bc[pc_idx+1] == BCINS_AD(BC_RETM, ra, 0)) {
      e_mov_ri64(c, X_RDX, (uint64_t)(uintptr_t)(c->bc + pc_idx));
      e_link_stub(c, STUB_TAIL_PRED, 1);
    }
    cold_osr = (uint32_t)c->len;
    m_add_h2c(c, j_s1, cold_osr);
    m_add_h2c(c, j_s3, cold_osr);
    m_add_h2c(c, j_s4, cold_osr);
    m_add_h2c(c, j_s5, cold_osr);
    m_add_h2c(c, j_s6, cold_osr);
    m_add_h2c(c, j_s7, cold_osr);
    e_osr_exit(c, pc_idx);
    mjit_cold_end(c);
  } else {
    e_patch_here(c, j_s2);
    /* A C callee returns to the next instruction before exiting this
    ** method. Only fold an exact single-result forwarding continuation. */
    if (nargs1 == 2 && G(c->L)->sj_direct_count &&
        pc_idx + 1u < c->sizebc &&
        c->bc[pc_idx+1] == BCINS_AD(BC_RETM, ra, 0)) {
      e_mov_ri64(c, X_RDX, (uint64_t)(uintptr_t)(c->bc + pc_idx));
      e_link_stub(c, STUB_TAIL_PRED, 1);
    }
    e_patch_here(c, j_s1);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_patch_here(c, j_s6);
    e_patch_here(c, j_s7);
    e_osr_exit(c, pc_idx);
  }
}

static BCIns mjit_orig_loop_ins(global_State *g, BCIns ins)
{
#if LJ_HASJIT
  BCOp op = bc_op(ins);
  if (op == BC_JFORL || op == BC_JITERL || op == BC_JLOOP) {
    jit_State *J = G2J(g);
    TraceNo tr = (TraceNo)bc_d(ins);
    if (tr > 0 && tr < J->sizetrace && traceref(J, tr) != NULL)
      return traceref(J, tr)->startins;
  }
#else
  UNUSED(g);
#endif
  return ins;
}

static int mjit_compile_proto(MjitCtx *c)
{
  global_State *g = G(c->L);
  GCproto *pt = c->pt;
  const BCIns *bc = c->bc;
  uint32_t sizebc = c->sizebc;
  uint32_t pc;
  int is_vararg = (pt->flags & PROTO_VARARG) != 0;

  for (pc = 1; pc < sizebc; pc++) {
    BCIns ins = bc[pc];
    BCOp op = bc_op(ins);
    switch (op) {
    case BC_JMP: case BC_UCLO:
    case BC_FORI: case BC_JFORI:
    case BC_FORL: case BC_IFORL: case BC_JFORL:
    case BC_ITERL: case BC_IITERL: case BC_JITERL:
    case BC_ISNEXT: {
      BCIns oins = mjit_orig_loop_ins(g, ins);
      int32_t tgt = (int32_t)pc + 1 + (int32_t)bc_j(oins);
      if (tgt >= 1 && (uint32_t)tgt < sizebc)
        c->is_target[tgt] = 1;
      break;
    }
    default:
      break;
    }
  }

  /* ---- Function Prologue (fixed CFA = rsp + 16!) ---- */
  c->bc_off[0] = 0;
  e_push(c, R_KBASE);
  e_mov_ri64(c, R_KBASE, (uint64_t)(uintptr_t)mref(pt->k, void));

  /* Call-frame budget (zero-write, 1-taken-branch when stacksize < 32768) + stack check! */
  {
    uint32_t j_grow, j_ok1, j_ok2;
    e_lea(c, X_R8, R_BASE, (int32_t)((uint32_t)pt->framesize * 8u));
    e_cmp_rm(c, X_R8, R_L, OFS_L_MAXSTACK);
    j_grow = e_branch8(c, MJIT_CC_A);
    e_test32_mi(c, R_L, OFS_L_STACKSIZE, -32768);
    j_ok1 = e_branch8(c, MJIT_CC_E);
    e_sub32_mi(c, R_L, OFS_L_CALL_BUDGET, 1);
    j_ok2 = e_branch8(c, MJIT_CC_NS);
    e_patch8_here(c, j_grow);
    e_mov_ri32(c, X_RDI, (uint32_t)pt->framesize);
    e_call_stub(c, STUB_GROWSTACK);
    e_patch8_here(c, j_ok1);
    e_patch8_here(c, j_ok2);
  }

  /* Fill missing fixed parameters with LJ_TNIL if edx <= numparams. */
  if (!is_vararg && pt->numparams > 0) {
    uint32_t j_enough;
    e_cmp32_ri(c, X_RDX, (int32_t)pt->numparams);
    j_enough = e_branch8(c, MJIT_CC_A);
    {
      uint32_t lp = (uint32_t)c->len;
      e_mov_ri64(c, X_RAX, (uint64_t)-1);
      e_mov_mr_sib(c, R_BASE, X_RDX, 3, -8, X_RAX);
      e_add32_ri(c, X_RDX, 1);
      e_cmp32_ri(c, X_RDX, (int32_t)pt->numparams);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_BE); e_patch_rel32(c, j, lp); }
    }
    e_patch8_here(c, j_enough);
  }

  /* 3-Tier Adaptive Promotion countdown (fixed-arg non-poly functions -> Tier-2!). */
  if (!is_vararg && g->sj_mjit_t2_hotfunc > 0 &&
      !(pt->flags & PROTO_NOJIT) &&
      !(pt->sj_mjit_flags & SJ_MJIT_F_NO_T2_FUNC) &&
      ((pt->flags & 0xe0u) < PROTO_CLC_POLY)) {
    uint32_t j_skip1, j_skip2;
    e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)&pt->sj_mjit_t2_cnt);
    e_cmp16_mi(c, X_RAX, 0, 0);
    j_skip1 = e_branch8(c, MJIT_CC_E);
    e_sub16_mi(c, X_RAX, 0, 1);
    j_skip2 = e_branch8(c, MJIT_CC_NE);
    e_call_stub(c, STUB_T2_PROMOTE);
    e_patch8_here(c, j_skip1);
    e_patch8_here(c, j_skip2);
  }

  /* ---- Main Single-Pass Bytecode Translation Loop ---- */
  c->rax_slot = -1;
  for (pc = 1; pc < sizebc; pc++) {
    BCIns ins = bc[pc];
    BCOp op = bc_op(ins);
    uint32_t ra, rb, rc, rd;
    int next_rax = -1;

    if (c->oom) return 0;
    c->bc_off[pc] = (int32_t)c->len;
    if (c->is_target[pc]) c->rax_slot = -1;

    /* Unwrap BC_JLOOP to its original T->startins (BC_LOOP, BC_ITERN, or BC_RET*):
    ** Tier-2 patches BC_ITERN and down-recursive BC_RET* to BC_JLOOP! */
    if (LJ_UNLIKELY(op == BC_JLOOP)) {
      ins = mjit_orig_loop_ins(g, ins);
      op = bc_op(ins);
      if (LJ_UNLIKELY(op == BC_JLOOP)) {
        e_osr_exit(c, pc);
        c->rax_slot = -1;
        continue;
      }
    }
    ra = bc_a(ins);
    rb = bc_b(ins);
    rc = bc_c(ins);
    rd = bc_d(ins);

    switch (op) {

    /* -- Moves & Constants ---------------------------------------------- */
    case BC_MOV:
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;

    case BC_KSHORT: {
      union { double d; uint64_t u; } v;
      v.d = (double)(int16_t)rd;
      e_mov_ri64(c, X_RAX, v.u);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    case BC_KNUM:
      e_mov_rm(c, X_RAX, R_KBASE, (int32_t)(rd * 8u));
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;

    case BC_KSTR: {
      GCobj *o = proto_kgc(pt, ~(ptrdiff_t)rd);
      e_mov_ri64(c, X_RAX, m_tag_gc(o, LJ_TSTR));
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    case BC_KPRI:
      if (rd == 0) {
        e_mov64_mi32(c, R_BASE, (int32_t)(ra * 8u), -1);
      } else {
        e_mov_ri64(c, X_RAX, m_pri_bits(rd));
        e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
        next_rax = (int)ra;
      }
      break;

    case BC_KNIL: {
      uint32_t s;
      if (rd - ra <= 6u) {
        for (s = ra; s <= rd; s++)
          e_mov64_mi32(c, R_BASE, (int32_t)(s * 8u), -1);
      } else {
        e_lea(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_mov_ri32(c, X_RDX, rd - ra + 1u);
        {
          uint32_t lp = (uint32_t)c->len;
          e_mov64_mi32(c, X_RCX, 0, -1);
          e_add_ri(c, X_RCX, 8);
          e_sub32_ri(c, X_RDX, 1);
          { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
        }
      }
      break;
    }

    case BC_KEXT0: case BC_KEXT1: case BC_KEXT2: case BC_KEXT3:
    case BC_KEXT4: case BC_KEXT5: case BC_KEXT6: case BC_KEXT7:
    case BC_KEXT8: case BC_KEXT9: case BC_KEXT10: case BC_KEXT11:
    case BC_KEXT12: case BC_KEXT13: case BC_KEXT14: case BC_KEXT15:
    case BC_KEXT16: case BC_KEXT17: case BC_KEXT18: case BC_KEXT19:
    case BC_KEXT20: case BC_KEXT21: case BC_KEXT22: case BC_KEXT23:
    case BC_KEXT24: case BC_KEXT25: case BC_KEXT26: case BC_KEXT27:
    case BC_KEXT28: case BC_KEXT29: case BC_KEXT30: case BC_KEXT31: {
      uint32_t kidx = ((uint32_t)(op - BC_KEXT0) << 16) + rd;
      e_mov_ri64(c, X_RAX, pt->kext[kidx].u64);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    case BC_KCDATA: {
      GCobj *o = proto_kgc(pt, ~(ptrdiff_t)rd);
      e_mov_ri64(c, X_RAX, m_tag_gc(o, LJ_TCDATA));
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    /* -- Unary Ops ------------------------------------------------------ */
    case BC_NOT: {
      uint32_t j_truthy, j_end;
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_sar_ri(c, X_RAX, 47);
      e_cmp32_ri(c, X_RAX, (int32_t)LJ_TISTRUECOND);
      j_truthy = e_jcc_rel32(c, MJIT_CC_B);
      e_mov_ri64(c, X_RAX, m_pri_bits(2));
      j_end = e_jmp_rel32(c);
      e_patch_here(c, j_truthy);
      e_mov_ri64(c, X_RAX, m_pri_bits(1));
      e_patch_here(c, j_end);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    case BC_UNM: {
      uint32_t j_slow;
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      j_slow = e_check_num_reg(c, X_RAX, X_RCX);
      e_mov_ri64(c, X_RDX, U64x(80000000, 00000000));
      e_xor_rr(c, X_RAX, X_RDX);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      if (c->use_cold) {
        uint32_t done_off = (uint32_t)c->len, cold_off = (uint32_t)c->cold_len;
        m_add_h2c(c, j_slow, cold_off);
        mjit_cold_begin(c);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        m_add_c2h(c, e_jmp_rel32(c), done_off);
        mjit_cold_end(c);
      } else {
        uint32_t j_done = e_jmp_rel32(c);
        e_patch_here(c, j_slow);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        e_patch_here(c, j_done);
      }
      break;
    }

    case BC_LEN: {
      uint32_t j_nostr, j_notab, j_done1, j_done2;
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_mov_rr(c, X_RCX, X_RAX);
      e_cleartp(c, X_RAX);
      e_sar_ri(c, X_RCX, 47);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TSTR);
      j_nostr = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov32_rm(c, X_RAX, X_RAX, OFS_STR_LEN);
      e_cvtsi2sd32_xr(c, 0, X_RAX);
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      j_done1 = e_jmp_rel32(c);

      e_patch_here(c, j_nostr);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TTAB);
      j_notab = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rr(c, R_ARG1, X_RAX);
      e_call_c(c, (const void *)lj_tab_len);
      e_cvtsi2sd32_xr(c, 0, X_RAX);
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      j_done2 = e_jmp_rel32(c);

      e_patch_here(c, j_notab);
      e_mov_ri32(c, X_RDI, ra | (rd << 8) | ((pc + 1u) << 16));
      e_call_stub(c, STUB_LEN_SLOW);
      e_patch_here(c, j_done1);
      e_patch_here(c, j_done2);
      break;
    }

    /* -- Binary Arithmetic Ops (straight-line FP; cold-tail outlined on looping protos) */
    case BC_ADDVN: case BC_SUBVN: case BC_MULVN: case BC_DIVVN: {
      static const uint8_t sd_ops[4] = { 0x58, 0x5c, 0x59, 0x5e };
      uint32_t j_slow = e_check_num_slot(c, rb, X_RAX);
      e_movsd_xm(c, 0, R_BASE, (int32_t)(rb * 8u));
      e_sd_op_xm(c, sd_ops[op - BC_ADDVN], 0, R_KBASE, (int32_t)(rc * 8u));
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      if (c->use_cold) {
        uint32_t done_off = (uint32_t)c->len, cold_off = (uint32_t)c->cold_len;
        m_add_h2c(c, j_slow, cold_off);
        mjit_cold_begin(c);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        m_add_c2h(c, e_jmp_rel32(c), done_off);
        mjit_cold_end(c);
      } else {
        uint32_t j_done = e_jmp_rel32(c);
        e_patch_here(c, j_slow);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        e_patch_here(c, j_done);
      }
      break;
    }

    case BC_ADDNV: case BC_SUBNV: case BC_MULNV: case BC_DIVNV: {
      static const uint8_t sd_ops[4] = { 0x58, 0x5c, 0x59, 0x5e };
      uint32_t j_slow = e_check_num_slot(c, rb, X_RAX);
      e_movsd_xm(c, 0, R_KBASE, (int32_t)(rc * 8u));
      e_sd_op_xm(c, sd_ops[op - BC_ADDNV], 0, R_BASE, (int32_t)(rb * 8u));
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      if (c->use_cold) {
        uint32_t done_off = (uint32_t)c->len, cold_off = (uint32_t)c->cold_len;
        m_add_h2c(c, j_slow, cold_off);
        mjit_cold_begin(c);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        m_add_c2h(c, e_jmp_rel32(c), done_off);
        mjit_cold_end(c);
      } else {
        uint32_t j_done = e_jmp_rel32(c);
        e_patch_here(c, j_slow);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        e_patch_here(c, j_done);
      }
      break;
    }

    case BC_ADDVV: case BC_SUBVV: case BC_MULVV: case BC_DIVVV: {
      static const uint8_t sd_ops[4] = { 0x58, 0x5c, 0x59, 0x5e };
      uint32_t j_s1 = e_check_num_slot(c, rb, X_RAX);
      uint32_t j_s2 = e_check_num_slot(c, rc, X_RAX);
      e_movsd_xm(c, 0, R_BASE, (int32_t)(rb * 8u));
      e_sd_op_xm(c, sd_ops[op - BC_ADDVV], 0, R_BASE, (int32_t)(rc * 8u));
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      if (c->use_cold) {
        uint32_t done_off = (uint32_t)c->len, cold_off = (uint32_t)c->cold_len;
        m_add_h2c(c, j_s1, cold_off);
        m_add_h2c(c, j_s2, cold_off);
        mjit_cold_begin(c);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        m_add_c2h(c, e_jmp_rel32(c), done_off);
        mjit_cold_end(c);
      } else {
        uint32_t j_done = e_jmp_rel32(c);
        e_patch_here(c, j_s1);
        e_patch_here(c, j_s2);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        e_patch_here(c, j_done);
      }
      break;
    }

    case BC_MODVN: case BC_MODNV: case BC_MODVV: case BC_POW:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_ARITH);
      break;

    case BC_CAT:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_CAT);
      break;

    case BC_BNOT: case BC_BAND: case BC_BOR: case BC_BXOR:
    case BC_BSHL: case BC_BSHR: case BC_BSAR:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_BITOP);
      break;

    /* -- Comparisons & Branches (fused with following JMP) -------------- */
    case BC_IST: case BC_ISF: case BC_ISTC: case BC_ISFC: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      int want_true = (op == BC_IST || op == BC_ISTC);
      int do_copy = (op == BC_ISTC || op == BC_ISFC);
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_mov_rr(c, X_RCX, X_RAX);
      e_sar_ri(c, X_RCX, 47);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TISTRUECOND);
      if (!do_copy) {
        e_jcc_bc(c, want_true ? MJIT_CC_B : MJIT_CC_AE, target);
        next_rax = (int)rd;
      } else {
        uint32_t j_skip = e_jcc_rel32(c, want_true ? MJIT_CC_AE : MJIT_CC_B);
        e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
        e_jmp_bc(c, target);
        e_patch_here(c, j_skip);
        next_rax = (int)rd;
      }
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISEQP: case BC_ISNEP: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      int rax_hit = (rd == 0 && c->rax_slot == (int)ra);
      if (rd == 0) {
        if (rax_hit) e_cmp_ri(c, X_RAX, -1);
        else e_cmp64_mi32(c, R_BASE, (int32_t)(ra * 8u), -1);
      } else {
        e_mov_ri64(c, X_RAX, m_pri_bits(rd));
        e_cmp_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
      }
#if LJ_HASFFI
      if (op == BC_ISEQP) {
        uint32_t j_done;
        e_jcc_bc(c, MJIT_CC_E, target);
        if (rax_hit) e_mov_rr(c, X_RCX, X_RAX);
        else e_mov_rm(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_sar_ri(c, X_RCX, 47);
        e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
        j_done = e_jcc_rel32(c, MJIT_CC_NE);
        e_call_equal_cd(c, pc, target, ins, bc);
        e_patch_here(c, j_done);
      } else {
        uint32_t j_done = e_jcc_rel32(c, MJIT_CC_E);
        if (rax_hit) e_mov_rr(c, X_RCX, X_RAX);
        else e_mov_rm(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_sar_ri(c, X_RCX, 47);
        e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
        e_jcc_bc(c, MJIT_CC_NE, target);
        e_call_equal_cd(c, pc, target, ins, bc);
        e_patch_here(c, j_done);
      }
#else
      e_jcc_bc(c, (op == BC_ISEQP) ? MJIT_CC_E : MJIT_CC_NE, target);
#endif
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISEQS: case BC_ISNES: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      GCobj *o = proto_kgc(pt, ~(ptrdiff_t)rd);
      e_mov_ri64(c, X_RAX, m_tag_gc(o, LJ_TSTR));
      e_cmp_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
#if LJ_HASFFI
      if (op == BC_ISEQS) {
        uint32_t j_done;
        e_jcc_bc(c, MJIT_CC_E, target);
        e_mov_rm(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_sar_ri(c, X_RCX, 47);
        e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
        j_done = e_jcc_rel32(c, MJIT_CC_NE);
        e_call_equal_cd(c, pc, target, ins, bc);
        e_patch_here(c, j_done);
      } else {
        uint32_t j_done = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_sar_ri(c, X_RCX, 47);
        e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
        e_jcc_bc(c, MJIT_CC_NE, target);
        e_call_equal_cd(c, pc, target, ins, bc);
        e_patch_here(c, j_done);
      }
#else
      e_jcc_bc(c, (op == BC_ISEQS) ? MJIT_CC_E : MJIT_CC_NE, target);
#endif
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISEQN: case BC_ISNEN: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      int is_ne = (op == BC_ISNEN);
      uint32_t j_notnum = e_check_num_slot(c, ra, X_RAX);
      e_movsd_xm(c, 0, R_BASE, (int32_t)(ra * 8u));
      e_ucomisd_xm(c, 0, R_KBASE, (int32_t)(rd * 8u));
      if (!is_ne) {
        uint32_t j_nan = e_jcc_rel32(c, MJIT_CC_P);
        e_jcc_bc(c, MJIT_CC_E, target);
        e_patch_here(c, j_nan);
#if LJ_HASFFI
        {
          uint32_t j_done = e_jmp_rel32(c);
          uint32_t j_nocd;
          e_patch_here(c, j_notnum);
          e_cmp32_ri(c, X_RAX, (int32_t)LJ_TCDATA);
          j_nocd = e_jcc_rel32(c, MJIT_CC_NE);
          e_call_equal_cd(c, pc, target, ins, bc);
          e_patch_here(c, j_nocd);
          e_patch_here(c, j_done);
        }
#else
        e_patch_here(c, j_notnum);
#endif
      } else {
        e_jcc_bc(c, MJIT_CC_P, target);
        e_jcc_bc(c, MJIT_CC_NE, target);
        {
          uint32_t j_eq = e_jmp_rel32(c);
          e_patch_here(c, j_notnum);
#if LJ_HASFFI
          e_cmp32_ri(c, X_RAX, (int32_t)LJ_TCDATA);
          e_jcc_bc(c, MJIT_CC_NE, target);
          e_call_equal_cd(c, pc, target, ins, bc);
#else
          e_jmp_bc(c, target);
#endif
          e_patch_here(c, j_eq);
        }
      }
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISEQV: case BC_ISNEV: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      int is_ne = (op == BC_ISNEV);
      uint32_t j_n1, j_n2, j_same, j_diff_tp, j_tab_ok, j_nomm, j_done;
#if LJ_HASFFI
      uint32_t j_cd1, j_cd2;
#endif

      e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, R_BASE, (int32_t)(rd * 8u));
      j_n1 = e_check_num_reg(c, X_RAX, X_RCX);
      j_n2 = e_check_num_reg(c, X_RDX, X_R8);
      e_movsd_xm(c, 0, R_BASE, (int32_t)(ra * 8u));
      e_ucomisd_xm(c, 0, R_BASE, (int32_t)(rd * 8u));
      if (!is_ne) {
        uint32_t j_nan = e_jcc_rel32(c, MJIT_CC_P);
        e_jcc_bc(c, MJIT_CC_E, target);
        e_patch_here(c, j_nan);
      } else {
        e_jcc_bc(c, MJIT_CC_P, target);
        e_jcc_bc(c, MJIT_CC_NE, target);
      }
      j_done = e_jmp_rel32(c);

      e_patch_here(c, j_n1);
      e_patch_here(c, j_n2);
      e_mov_rr(c, X_RCX, X_RAX);
      e_sar_ri(c, X_RCX, 47);
      e_mov_rr(c, X_R8, X_RDX);
      e_sar_ri(c, X_R8, 47);
#if LJ_HASFFI
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
      j_cd1 = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp32_ri(c, X_R8, (int32_t)LJ_TCDATA);
      j_cd2 = e_jcc_rel32(c, MJIT_CC_E);
#endif
      e_cmp_rr(c, X_RAX, X_RDX);
      j_same = e_jcc_rel32(c, MJIT_CC_E);

      e_cmp32_rr(c, X_RCX, X_R8);
      j_diff_tp = e_jcc_rel32(c, MJIT_CC_NE);

      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TTAB);
      j_tab_ok = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TUDATA);
      j_nomm = e_jcc_rel32(c, MJIT_CC_NE);

      e_patch_here(c, j_tab_ok);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri32(c, R_ARG4, rd);
      e_mov_ri32(c, R_ARG5, (uint32_t)is_ne);
      e_mov_ri64(c, R_ARG6, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_equal);
      e_reload_base(c);
      e_cmp32_ri(c, X_RAX, 1);
      e_jcc_bc(c, MJIT_CC_E, target);
      {
        uint32_t j_fall = e_jcc_rel32(c, MJIT_CC_B);
        uint32_t j_osr3, j_osr4;
        e_cmp32_ri(c, X_RAX, 2);
        j_osr3 = e_jcc_rel32(c, MJIT_CC_NE);
        e_osr_exit(c, pc);
        e_patch_here(c, j_osr3);
        e_cmp32_ri(c, X_RAX, 3);
        j_osr4 = e_jcc_rel32(c, MJIT_CC_NE);
        e_osr_exit(c, pc + 2u);
        e_patch_here(c, j_osr4);
        e_osr_exit(c, target);
        e_patch_here(c, j_fall);
      }
      {
        uint32_t j_end2 = e_jmp_rel32(c);
        e_patch_here(c, j_same);
        if (!is_ne) e_jmp_bc(c, target);
        {
          uint32_t j_end3 = e_jmp_rel32(c);
          e_patch_here(c, j_diff_tp);
          e_patch_here(c, j_nomm);
          if (is_ne) e_jmp_bc(c, target);
          e_patch_here(c, j_end3);
        }
#if LJ_HASFFI
        {
          uint32_t j_end4 = e_jmp_rel32(c);
          e_patch_here(c, j_cd1);
          e_patch_here(c, j_cd2);
          e_call_equal_cd(c, pc, target, ins, bc);
          e_patch_here(c, j_end4);
        }
#endif
        e_patch_here(c, j_end2);
      }
      e_patch_here(c, j_done);
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISLT: case BC_ISGE: case BC_ISLE: case BC_ISGT: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      uint32_t j_s1 = e_check_num_slot(c, ra, X_RAX);
      uint32_t j_s2 = e_check_num_slot(c, rd, X_RAX);
      uint32_t j_done;
      static const int cc_map[4] = { MJIT_CC_A, MJIT_CC_BE, MJIT_CC_AE, MJIT_CC_B };
      e_movsd_xm(c, 0, R_BASE, (int32_t)(ra * 8u));
      e_movsd_xm(c, 1, R_BASE, (int32_t)(rd * 8u));
      e_ucomisd_xx(c, 1, 0);
      e_jcc_bc(c, cc_map[op - BC_ISLT], target);
      j_done = e_jmp_rel32(c);

      e_patch_here(c, j_s1);
      e_patch_here(c, j_s2);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri32(c, R_ARG4, rd);
      e_mov_ri32(c, R_ARG5, (uint32_t)op);
      e_mov_ri64(c, R_ARG6, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_comp);
      e_reload_base(c);
      e_cmp32_ri(c, X_RAX, 1);
      e_jcc_bc(c, MJIT_CC_E, target);
      {
        uint32_t j_fall = e_jcc_rel32(c, MJIT_CC_B);
        uint32_t j_osr3, j_osr4;
        e_cmp32_ri(c, X_RAX, 2);
        j_osr3 = e_jcc_rel32(c, MJIT_CC_NE);
        e_osr_exit(c, pc);
        e_patch_here(c, j_osr3);
        e_cmp32_ri(c, X_RAX, 3);
        j_osr4 = e_jcc_rel32(c, MJIT_CC_NE);
        e_osr_exit(c, pc + 2u);
        e_patch_here(c, j_osr4);
        e_osr_exit(c, target);
        e_patch_here(c, j_fall);
      }
      e_patch_here(c, j_done);
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISTYPE: {
      uint32_t j_ok;
      if (c->rax_slot != (int)ra)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
      e_sar_ri(c, X_RAX, 47);
      e_add32_ri(c, X_RAX, (int32_t)rd);
      j_ok = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri32(c, R_ARG4, rd);
      e_mov_ri64(c, R_ARG5, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_istype);
      e_reload_base(c);
      e_patch_here(c, j_ok);
      break;
    }

    case BC_ISNUM: {
      uint32_t j_ok;
      if (c->rax_slot != (int)ra)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
      e_sar_ri(c, X_RAX, 47);
      e_cmp32_ri(c, X_RAX, (int32_t)LJ_TISNUM);
      j_ok = e_jcc_rel32(c, MJIT_CC_B);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri32(c, R_ARG4, rd);
      e_mov_ri64(c, R_ARG5, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_istype);
      e_reload_base(c);
      e_patch_here(c, j_ok);
      break;
    }

    case BC_JMP: {
      uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(ins));
      e_jmp_bc(c, target);
      break;
    }

    /* -- Upvalues & Closures -------------------------------------------- */
    case BC_UGET:
      e_mov_rm(c, X_RAX, R_BASE, -16);
      e_cleartp(c, X_RAX);
      e_mov_rm(c, X_RAX, X_RAX, OFS_FN_UVPTR + (int32_t)(rd * 8u));
      e_mov_rm(c, X_RAX, X_RAX, OFS_UV_V);
      e_mov_rm(c, X_RAX, X_RAX, 0);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;

    case BC_USETV: {
      uint32_t j_nobar1, j_nobar2, j_nobar3;
      e_mov_rm(c, X_RCX, R_BASE, -16);
      e_cleartp(c, X_RCX);
      e_mov_rm(c, X_RCX, X_RCX, OFS_FN_UVPTR + (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, X_RCX, OFS_UV_V);
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_mov_mr(c, X_RDX, 0, X_RAX);
      e_cmp8_mi(c, X_RCX, OFS_UV_CLOSED, 0);
      j_nobar1 = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rr(c, X_R8, X_RAX);
      e_sar_ri(c, X_R8, 47);
      e_sub32_ri(c, X_R8, (int32_t)LJ_TISGCV);
      e_cmp32_ri(c, X_R8, (int32_t)(LJ_TNUMX - LJ_TISGCV));
      j_nobar2 = e_jcc_rel32(c, MJIT_CC_BE);
      e_cleartp(c, X_RAX);
      e_test8_mi(c, X_RAX, OFS_GCH_MARKED, (uint8_t)LJ_GC_WHITES);
      j_nobar3 = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RDX);
      e_call_c(c, (const void *)mjit_h_barrieruv);
      e_patch_here(c, j_nobar1);
      e_patch_here(c, j_nobar2);
      e_patch_here(c, j_nobar3);
      break;
    }

    case BC_USETS: {
      GCobj *o = proto_kgc(pt, ~(ptrdiff_t)rd);
      uint32_t j_nobar1, j_nobar2;
      e_mov_rm(c, X_RCX, R_BASE, -16);
      e_cleartp(c, X_RCX);
      e_mov_rm(c, X_RCX, X_RCX, OFS_FN_UVPTR + (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, X_RCX, OFS_UV_V);
      e_mov_ri64(c, X_RAX, m_tag_gc(o, LJ_TSTR));
      e_mov_mr(c, X_RDX, 0, X_RAX);
      e_cmp8_mi(c, X_RCX, OFS_UV_CLOSED, 0);
      j_nobar1 = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)o);
      e_test8_mi(c, X_R8, OFS_GCH_MARKED, (uint8_t)LJ_GC_WHITES);
      j_nobar2 = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RDX);
      e_call_c(c, (const void *)mjit_h_barrieruv);
      e_patch_here(c, j_nobar1);
      e_patch_here(c, j_nobar2);
      break;
    }

    case BC_USETN:
      e_mov_rm(c, X_RCX, R_BASE, -16);
      e_cleartp(c, X_RCX);
      e_mov_rm(c, X_RCX, X_RCX, OFS_FN_UVPTR + (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, X_RCX, OFS_UV_V);
      e_mov_rm(c, X_RAX, R_KBASE, (int32_t)(rd * 8u));
      e_mov_mr(c, X_RDX, 0, X_RAX);
      break;

    case BC_USETP:
      e_mov_rm(c, X_RCX, R_BASE, -16);
      e_cleartp(c, X_RCX);
      e_mov_rm(c, X_RCX, X_RCX, OFS_FN_UVPTR + (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, X_RCX, OFS_UV_V);
      if (rd == 0) {
        e_mov64_mi32(c, X_RDX, 0, -1);
      } else {
        e_mov_ri64(c, X_RAX, m_pri_bits(rd));
        e_mov_mr(c, X_RDX, 0, X_RAX);
      }
      break;

    case BC_UCLO: {
      uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(ins));
      uint32_t j_no1, j_no2;
      e_mov_rm(c, X_RAX, R_L, OFS_L_OPENUV);
      e_test_rr(c, X_RAX, X_RAX);
      j_no1 = e_jcc_rel32(c, MJIT_CC_E);
      e_lea(c, X_RDX, R_BASE, (int32_t)(ra * 8u));
      e_cmp_rm(c, X_RDX, X_RAX, OFS_UV_V);
      j_no2 = e_jcc_rel32(c, MJIT_CC_A);
      e_call_stub(c, STUB_CLOSEUV);
      e_patch_here(c, j_no1);
      e_patch_here(c, j_no2);
      if (target != pc + 1u)
        e_jmp_bc(c, target);
      break;
    }

    case BC_FNEW:
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rd);
      e_call_stub(c, STUB_FNEW);
      break;

    /* -- Table Ops (Ultra-Compact 14-18B Shared Stub Calls + Slab Fast-Paths!) -- */
    case BC_TNEW: {
      uint32_t asize = rd & 0x7ffu;
      uint32_t hbits = rd >> 11;
      if (asize == 0x7ffu) asize = 0x801u;
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rd);
#if defined(SJ_USE_SLAB) && LJ_HASJIT
      if (rd == 0u || (!g->sj_no_shape && g->sj_tnew_presize &&
                       asize == 0u && hbits >= 1u && hbits <= 4u)) {
        e_call_stub(c, STUB_TNEW_ZERO);
      } else if (hbits == 0u && asize <= LJ_MAX_COLOSIZE) {
        uint32_t sz = (uint32_t)sizeof(GCtab) + asize * (uint32_t)sizeof(TValue);
        uint32_t cls = sj_slab_sz2cls[(sz + 7u) >> 3];
        uint32_t packed = asize | (cls << 8) | ((uint32_t)sj_slab_cls2sz[cls] << 16);
        e_mov_ri32(c, X_RCX, packed);
        e_call_stub(c, STUB_TNEW_ARR);
      } else if (asize == 0u && hbits >= 1u && hbits <= SJ_TAB_COLO_HASH_MAX) {
        uint32_t nsz = (1u << hbits) * (uint32_t)sizeof(Node);
        uint32_t totalsz = (uint32_t)sizeof(GCtab) + nsz;
        uint32_t total_cls = sj_slab_sz2cls[(totalsz + 7u) >> 3];
        uint32_t packed = hbits | (total_cls << 8) | (nsz << 16);
        e_mov_ri32(c, X_RCX, packed);
        e_call_stub(c, STUB_TNEW_HCOLO);
      } else if (asize == 0u && hbits > SJ_TAB_COLO_HASH_MAX && hbits <= SJ_SLAB_MAX_HBITS) {
        uint32_t nsz = (1u << hbits) * (uint32_t)sizeof(Node);
        uint32_t node_cls = sj_slab_sz2cls[(nsz + 7u) >> 3];
        uint32_t packed = hbits | (node_cls << 8) | (nsz << 16);
        e_mov_ri32(c, X_RCX, packed);
        e_call_stub(c, STUB_TNEW_HASH);
      } else
#endif
      {
        e_call_stub(c, STUB_TNEW);
      }
      break;
    }

    case BC_TDUP: {
      const GCtab *kt = gco2tab(proto_kgc(pt, ~(ptrdiff_t)rd));
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rd);
#if defined(SJ_USE_SLAB) && LJ_HASJIT
      if (kt->hmask == 0u && kt->asize <= LJ_MAX_COLOSIZE) {
        uint32_t asize = kt->asize;
        uint32_t sz = (uint32_t)sizeof(GCtab) + asize * (uint32_t)sizeof(TValue);
        uint32_t cls = sj_slab_sz2cls[(sz + 7u) >> 3];
        uint32_t packed = asize | (cls << 8) | ((uint32_t)sj_slab_cls2sz[cls] << 16);
        e_mov_rm(c, X_RCX, R_KBASE, -(int32_t)((rd + 1u) * 8u));
        e_mov_ri32(c, X_RDX, packed);
        e_call_stub(c, STUB_TDUP_ARR);
      } else if (kt->asize == 0u && kt->hmask > 0u && (lj_fls(kt->hmask) + 1u) <= SJ_TAB_COLO_HASH_MAX) {
        uint32_t hbits = lj_fls(kt->hmask) + 1u;
        uint32_t nsz = (kt->hmask + 1u) * (uint32_t)sizeof(Node);
        uint32_t totalsz = (uint32_t)sizeof(GCtab) + nsz;
        uint32_t total_cls = sj_slab_sz2cls[(totalsz + 7u) >> 3];
        uint32_t packed = hbits | (total_cls << 8) | (nsz << 16);
        e_mov_rm(c, X_RCX, R_KBASE, -(int32_t)((rd + 1u) * 8u));
        e_mov_ri32(c, X_RDX, packed);
        e_call_stub(c, STUB_TDUP_HCOLO);
      } else
#endif
      {
        UNUSED(kt);
        e_call_stub(c, STUB_TDUP);
      }
      break;
    }

    case BC_GGET:
      e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rd + 1u) * 8u));
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      if (c->gget_ics) {
        e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)&c->gget_ics[c->gget_ic_next++]);
        e_call_stub(c, STUB_GGET_IC);
      } else {
        e_call_stub(c, STUB_GGET);
      }
      break;

    case BC_GSET:
      e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rd + 1u) * 8u));
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_call_stub(c, STUB_GSET);
      break;

    case BC_TGETS:
      if (c->rax_slot == (int)rb) e_mov_rr(c, X_RCX, X_RAX);
      else e_mov_rm(c, X_RCX, R_BASE, (int32_t)(rb * 8u));
      if (c->tab_ics) {
        SJMjitIC *ic = &c->tab_ics[c->tab_ic_next++];
        GCstr *ks = gco2str(proto_kgc(pt, ~(ptrdiff_t)rc));
        uint32_t j_m1, j_m2, j_m3, j_m4, j_m5, j_done;
        /* Compact rel8 inline own-field IC hit + rax_slot carry (smaller hot path & total MCode). */
        e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)ic);
        e_mov_rr(c, X_R11, X_RCX);
        e_sar_ri(c, X_R11, 47);
        e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
        j_m1 = e_branch8(c, MJIT_CC_NE);
        e_mov_rr(c, X_R11, X_RCX);
        e_cleartp(c, X_R11);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_HMASK);
        e_test32_rr(c, X_R10, X_R10);
        j_m2 = e_branch8(c, MJIT_CC_E);
        e_cmp32_rm(c, X_R10, X_R11, OFS_TAB_HMASK);
        j_m3 = e_branch8(c, MJIT_CC_NE);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
        e_add_rm(c, X_R10, X_R11, OFS_TAB_NODE);
        e_mov_ri64(c, X_R9, ((uint64_t)LJ_TSTR << 47) | (uintptr_t)ks);
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_m4 = e_branch8(c, MJIT_CC_NE);
        e_mov_rm(c, X_RAX, X_R10, OFS_NODE_VAL);
        e_cmp_ri(c, X_RAX, -1);
        j_m5 = e_branch8(c, MJIT_CC_E);
        e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
        j_done = e_branch8(c, -1);
        e_patch8_here(c, j_m1);
        e_patch8_here(c, j_m2);
        e_patch8_here(c, j_m3);
        e_patch8_here(c, j_m4);
        e_patch8_here(c, j_m5);
        e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rc + 1u) * 8u));
        e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
        e_call_stub(c, STUB_TGETS_IC);
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
        e_patch8_here(c, j_done);
        next_rax = (int)ra;
      } else {
        e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rc + 1u) * 8u));
        e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
        e_call_stub(c, STUB_TGETS);
      }
      break;

    case BC_TSETS:
      if (c->rax_slot == (int)rb) e_mov_rr(c, X_RCX, X_RAX);
      else e_mov_rm(c, X_RCX, R_BASE, (int32_t)(rb * 8u));
      if (c->tab_ics) {
        SJMjitIC *ic = &c->tab_ics[c->tab_ic_next++];
        GCstr *ks = gco2str(proto_kgc(pt, ~(ptrdiff_t)rc));
        uint32_t j_m1, j_m2, j_m3, j_m5, j_m5b = 0, j_m6, j_m7, j_m8, j_m9, j_done;
        /* Compact rel8 inline existing-field overwrite IC hit + rax_slot carry! */
        e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)ic);
        e_mov_rr(c, X_R11, X_RCX);
        e_sar_ri(c, X_R11, 47);
        e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
        j_m1 = e_branch8(c, MJIT_CC_NE);
        e_mov_rr(c, X_R11, X_RCX);
        e_cleartp(c, X_R11);
        e_test8_mi(c, X_R11, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
        j_m2 = e_branch8(c, MJIT_CC_NE);
        e_test8_mi(c, X_R11, OFS_TAB_SJFLAGS, (uint8_t)(SJ_TAB_IS_MT2 | SJ_TAB_EVER_MT));
        j_m3 = e_branch8(c, MJIT_CC_NE);
        e_cmp_rm(c, X_R11, R_DISP, OFS_DISP_PROP_ENV);
        j_m5 = e_branch8(c, MJIT_CC_E);
        if (sj_is_std_gkey_str(ks)) {
          e_cmp_rm(c, X_R11, R_DISP, OFS_DISP_G_STD_ENV);
          j_m5b = e_branch8(c, MJIT_CC_E);
        }
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_HMASK);
        e_test32_rr(c, X_R10, X_R10);
        j_m6 = e_branch8(c, MJIT_CC_E);
        e_cmp32_rm(c, X_R10, X_R11, OFS_TAB_HMASK);
        j_m7 = e_branch8(c, MJIT_CC_NE);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
        e_add_rm(c, X_R10, X_R11, OFS_TAB_NODE);
        e_mov_ri64(c, X_R9, ((uint64_t)LJ_TSTR << 47) | (uintptr_t)ks);
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_m8 = e_branch8(c, MJIT_CC_NE);
        e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
        j_m9 = e_branch8(c, MJIT_CC_E);
        e_mov8_mi(c, X_R11, OFS_TAB_NOMM, 0);
        if (c->rax_slot != (int)ra)
          e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
        e_mov_mr(c, X_R10, OFS_NODE_VAL, X_RAX);
        j_done = e_branch8(c, -1);
        e_patch8_here(c, j_m1);
        e_patch8_here(c, j_m2);
        e_patch8_here(c, j_m3);
        e_patch8_here(c, j_m5);
        if (j_m5b) e_patch8_here(c, j_m5b);
        e_patch8_here(c, j_m6);
        e_patch8_here(c, j_m7);
        e_patch8_here(c, j_m8);
        e_patch8_here(c, j_m9);
        e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rc + 1u) * 8u));
        e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
        e_call_stub(c, STUB_TSETS_IC);
        e_patch8_here(c, j_done);
      } else {
        e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rc + 1u) * 8u));
        e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
        e_call_stub(c, STUB_TSETS);
      }
      break;

    case BC_TGETB:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_TGETB);
      break;

    case BC_TSETB:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_TSETB);
      break;

    case BC_TGETV:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_TGETV);
      break;

    case BC_TSETV:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_TSETV);
      break;

    case BC_TGETR:
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ins);
      e_mov_ri64(c, R_ARG4, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_tget);
      e_reload_base(c);
      break;

    case BC_TSETR:
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ins);
      e_mov_ri64(c, R_ARG4, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_tset);
      e_reload_base(c);
      break;

    case BC_TSETM:
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rd);
      e_call_stub(c, STUB_TSETM);
      break;

    /* -- Calls, Varargs, Returns ---------------------------------------- */
    case BC_CALL:
      e_emit_call(c, pc, ra, rb, rc);
      break;

    case BC_CALLM:
      e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rc);
      e_call_stub(c, STUB_CALLM);
      break;

    case BC_CALLT:
      e_emit_callt(c, pc, ra, rd);
      /* Both the native tail jump and the VM fallback terminate this
      ** path. Keep any separate entry into the trailing return intact. */
      if (pc + 2u == sizebc && !c->is_target[pc+1] &&
          bc_op(bc[pc+1]) == BC_RETM && pc > 1 &&
          bc_op(bc[pc-1]) > BC_ISNUM)
        ++pc;
      break;

    case BC_CALLMT:
      e_osr_exit(c, pc);
      break;

    case BC_VARG:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_VARG);
      break;

    case BC_RET0:
      e_mov_ri32(c, X_RCX, 0);
      e_mov_ri32(c, X_RAX, 1);
      e_emit_return(c, is_vararg);
      break;

    case BC_RET1:
      e_mov_ri32(c, X_RCX, ra * 8u);
      e_mov_ri32(c, X_RAX, 2);
      e_emit_return(c, is_vararg);
      break;

    case BC_RET:
      e_mov_ri32(c, X_RCX, ra * 8u);
      e_mov_ri32(c, X_RAX, rd);
      e_emit_return(c, is_vararg);
      break;

    case BC_RETM: {
      uint32_t j_no1, j_no2;
      e_mov_rm(c, X_RAX, R_L, OFS_L_OPENUV);
      e_test_rr(c, X_RAX, X_RAX);
      j_no1 = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp_rm(c, R_BASE, X_RAX, OFS_UV_V);
      j_no2 = e_jcc_rel32(c, MJIT_CC_A);
      e_mov_rr(c, X_RDX, R_BASE);
      e_call_stub(c, STUB_CLOSEUV);
      e_patch_here(c, j_no1);
      e_patch_here(c, j_no2);
      e_mov_rm(c, X_R8, R_L, OFS_L_CFRAME);
      e_alu64_ri(c, 4, X_R8, (int32_t)CFRAME_RAWMASK);
      e_mov32_rm(c, X_RAX, X_R8, CFRAME_OFS_MULTRES);
      e_add32_ri(c, X_RAX, (int32_t)rd);
      e_mov_ri32(c, X_RCX, ra * 8u);
      e_emit_return(c, is_vararg);
      break;
    }

    /* -- Loops & Tier-2 Tracing JIT Coexistence ------------------------- */
    case BC_FORI: case BC_JFORI: {
      uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(ins));
      uint32_t j_s1, j_s2, j_s3, j_neg, j_cmp_done, done_off, cold_off;
      if (!(pt->sj_mjit_flags & SJ_MJIT_F_BRIDGE_ME)) {
        uint32_t j_is_jfori, after_jf, cold_jf;
        e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)(bc + pc));
        e_cmp8_mi(c, X_RAX, 0, (uint8_t)BC_JFORI);
        j_is_jfori = e_jcc_rel32(c, MJIT_CC_E);
        after_jf = (uint32_t)c->len;
        cold_jf = (uint32_t)c->cold_len;
        m_add_h2c(c, j_is_jfori, cold_jf);
        mjit_cold_begin(c);
        e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)bc);
        e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
        m_add_c2h(c, e_jcc_rel32(c, MJIT_CC_NE), after_jf);
        e_osr_exit(c, pc);
        mjit_cold_end(c);
      }

      j_s1 = e_check_num_slot(c, ra + FORL_IDX, X_RAX);
      j_s2 = e_check_num_slot(c, ra + FORL_STOP, X_RAX);
      j_s3 = e_check_num_slot(c, ra + FORL_STEP, X_RAX);
      done_off = (uint32_t)c->len;
      cold_off = (uint32_t)c->cold_len;
      m_add_h2c(c, j_s1, cold_off);
      m_add_h2c(c, j_s2, cold_off);
      m_add_h2c(c, j_s3, cold_off);
      mjit_cold_begin(c);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri64(c, R_ARG4, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_fori);
      e_reload_base(c);
      m_add_c2h(c, e_jmp_rel32(c), done_off);
      mjit_cold_end(c);

      e_movsd_xm(c, 0, R_BASE, (int32_t)((ra + FORL_IDX) * 8u));
      e_movsd_xm(c, 1, R_BASE, (int32_t)((ra + FORL_STOP) * 8u));
      e_mov_rm(c, X_RAX, R_BASE, (int32_t)((ra + FORL_STEP) * 8u));
      e_movsd_mx(c, R_BASE, (int32_t)((ra + FORL_EXT) * 8u), 0);
      e_test_rr(c, X_RAX, X_RAX);
      j_neg = e_jcc_rel32(c, MJIT_CC_S);
      e_ucomisd_xx(c, 1, 0);
      j_cmp_done = e_jmp_rel32(c);
      e_patch_here(c, j_neg);
      e_ucomisd_xx(c, 0, 1);
      e_patch_here(c, j_cmp_done);
      e_jcc_bc(c, MJIT_CC_B, target);
      break;
    }

    case BC_FORL: case BC_IFORL: case BC_JFORL: {
      BCIns oins = mjit_orig_loop_ins(g, ins);
      if (bc_op(oins) == BC_JFORL) {
        e_osr_exit(c, pc);
        break;
      }
      {
        uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(oins));
        uint32_t j_neg, j_cmp_done;
        e_emit_loop_t2(c, pc, BC_FORL, BC_IFORL);
        e_movsd_xm(c, 0, R_BASE, (int32_t)((ra + FORL_IDX) * 8u));
        e_sd_op_xm(c, 0x58, 0, R_BASE, (int32_t)((ra + FORL_STEP) * 8u));
        e_movsd_mx(c, R_BASE, (int32_t)((ra + FORL_IDX) * 8u), 0);
        e_movsd_mx(c, R_BASE, (int32_t)((ra + FORL_EXT) * 8u), 0);
        e_movsd_xm(c, 1, R_BASE, (int32_t)((ra + FORL_STOP) * 8u));
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)((ra + FORL_STEP) * 8u));
        e_test_rr(c, X_RAX, X_RAX);
        j_neg = e_jcc_rel32(c, MJIT_CC_S);
        e_ucomisd_xx(c, 1, 0);
        j_cmp_done = e_jmp_rel32(c);
        e_patch_here(c, j_neg);
        e_ucomisd_xx(c, 0, 1);
        e_patch_here(c, j_cmp_done);
        e_jcc_bc(c, MJIT_CC_AE, target);
      }
      break;
    }

    case BC_LOOP: case BC_ILOOP:
      e_emit_loop_t2(c, pc, BC_LOOP, BC_ILOOP);
      break;

    case BC_ISNEXT: {
      uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(ins));
      uint32_t j_f1, j_f2, j_f3, j_f4;
      e_mov_rm(c, X_RAX, R_BASE, (int32_t)((ra - 3u) * 8u));
      j_f1 = e_check_tp_clear(c, X_RAX, X_R11, LJ_TFUNC);
      e_cmp8_mi(c, X_RAX, OFS_FN_FFID, FF_next_N);
      j_f2 = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RCX, R_BASE, (int32_t)((ra - 2u) * 8u));
      e_sar_ri(c, X_RCX, 47);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TTAB);
      j_f3 = e_jcc_rel32(c, MJIT_CC_NE);
      e_cmp64_mi32(c, R_BASE, (int32_t)((ra - 1u) * 8u), -1);
      j_f4 = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_ri64(c, X_RAX, (uint64_t)LJ_KEYINDEX << 32);
      e_mov_mr(c, R_BASE, (int32_t)((ra - 1u) * 8u), X_RAX);
      e_jmp_bc(c, target);
      e_patch_here(c, j_f1);
      e_patch_here(c, j_f2);
      e_patch_here(c, j_f3);
      e_patch_here(c, j_f4);
      e_jmp_bc(c, target);
      break;
    }

    case BC_ITERN: {
      BCIns liter = mjit_orig_loop_ins(g, bc[pc + 1u]);
      uint32_t iterl_target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(liter));
      uint32_t j_iterc;
      e_emit_loop_t2(c, pc, BC_ITERN, BC_ITERC);
      e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
      e_call_stub(c, STUB_ITERN);
      /* eax: 1 = found entry, 0 = done (skip ITERL), 2 = custom ITERC (fall through to ITERL). */
      e_cmp32_ri(c, X_RAX, 1);
      j_iterc = e_jcc_rel32(c, MJIT_CC_A);	/* 2 -> fall through to ITERL */
      if (bc_op(liter) != BC_JITERL) {
        e_jcc_bc(c, MJIT_CC_E, iterl_target);
      } else {
        uint32_t j_zero = e_jcc_rel32(c, MJIT_CC_NE);
        e_osr_exit(c, pc + 1u);
        e_patch_here(c, j_zero);
      }
      e_jmp_bc(c, pc + 2u);
      e_patch_here(c, j_iterc);
      break;
    }

    case BC_ITERC:
      e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
      e_call_stub(c, STUB_ITERC);
      break;

    case BC_ITERL: case BC_IITERL: case BC_JITERL: {
      BCIns oins = mjit_orig_loop_ins(g, ins);
      if (bc_op(oins) == BC_JITERL) {
        e_osr_exit(c, pc);
        break;
      }
      {
        uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(oins));
        uint32_t j_nil;
        e_emit_loop_t2(c, pc, BC_ITERL, BC_IITERL);
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
        e_cmp_ri(c, X_RAX, -1);
        j_nil = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_mr(c, R_BASE, (int32_t)((ra - 1u) * 8u), X_RAX);
        e_jmp_bc(c, target);
        e_patch_here(c, j_nil);
      }
      break;
    }

    default:
      e_osr_exit(c, pc);
      break;
    }
    c->rax_slot = next_rax;
  }

  /* Append cold tail section after hot code and patch hot<->cold + cold stub fixups! */
  if (c->cold_len > 0 && !c->oom) {
    uint32_t cold_base = (uint32_t)c->len;
    uint32_t i;
    if (c->len + c->cold_len > c->cap) {
      m_grow(c, c->cold_len);
      if (c->oom) return 0;
    }
    memcpy(c->buf + cold_base, c->cold_buf, c->cold_len);
    c->len += c->cold_len;
    if (c->ncold_sfixups > 0) {
      if (c->nsfixups + c->ncold_sfixups > c->capsfixups) {
        uint32_t ncap = c->capsfixups ? c->capsfixups * 2u : 64u;
        MjitStubFixup *nf;
        while (ncap < c->nsfixups + c->ncold_sfixups) ncap *= 2u;
        nf = (MjitStubFixup *)realloc(c->sfixups, ncap * sizeof(MjitStubFixup));
        if (!nf) { c->oom = 1; return 0; }
        c->sfixups = nf;
        c->capsfixups = ncap;
      }
      for (i = 0; i < c->ncold_sfixups; i++) {
        c->sfixups[c->nsfixups].patch_pos = cold_base + c->cold_sfixups[i].patch_pos;
        c->sfixups[c->nsfixups].stub_id = c->cold_sfixups[i].stub_id;
        c->nsfixups++;
      }
    }
    for (i = 0; i < c->nh2c; i++)
      e_patch_rel32(c, c->h2c_fixups[i].patch_pos, cold_base + c->h2c_fixups[i].target_off);
    for (i = 0; i < c->nc2h; i++)
      e_patch_rel32(c, cold_base + c->c2h_fixups[i].patch_pos, c->c2h_fixups[i].target_off);
  }

  /* Resolve internal bytecode branch fixups. */
  {
    uint32_t i;
    for (i = 0; i < c->nfixups; i++) {
      uint32_t tgt = c->fixups[i].target_bc;
      if (tgt >= sizebc || c->bc_off[tgt] < 0)
        return 0;
      e_patch_rel32(c, c->fixups[i].patch_pos, (uint32_t)c->bc_off[tgt]);
    }
  }
  return !c->oom;
}

static void *mjit_compile_impl(lua_State *L, GCproto *pt)
{
  global_State *g = G(L);
  SJMjitState *ms;
  MjitCtx ctx;
  uint64_t t0;
  void *entry = NULL;

  if (!g->sj_mjit_enabled || !pt) return NULL;
  if (pt->sj_mjit_entry) return pt->sj_mjit_entry;
  if ((pt->sj_mjit_flags & (SJ_MJIT_F_FAILED | SJ_MJIT_F_DISABLED)))
    return NULL;
  if (pt->sizebc < 2u || pt->sizebc > 4096u) {
    pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_FAILED;
    return NULL;
  }

  ms = (SJMjitState *)g->sj_mjit_state;
  if (!ms) {
    ms = (SJMjitState *)calloc(1, sizeof(SJMjitState));
    if (!ms) return NULL;
    {
      const char *value = getenv("STARVEJIT_MJIT_MAX_MB");
      char *end = NULL;
      unsigned long mb = value ? strtoul(value, &end, 10) : 0;
      if (!value || end == value || *end || mb > 4096) mb = 128;
      ms->arena_limit = mb ? (size_t)mb << 20 : SIZE_MAX;
    }
    g->sj_mjit_state = ms;
  }

  t0 = mjit_now_ns();
  memset(&ctx, 0, sizeof(ctx));
  ctx.L = L;
  ctx.pt = pt;
  ctx.bc = proto_bc(pt);
  ctx.sizebc = pt->sizebc;
  ctx.bc_off = (int32_t *)malloc(pt->sizebc * sizeof(int32_t));
  ctx.is_target = (uint8_t *)calloc(pt->sizebc, 1);
  if (!ctx.bc_off || !ctx.is_target) {
    free(ctx.bc_off);
    free(ctx.is_target);
    pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_FAILED;
    ms->stats.failed_funcs++;
    return NULL;
  }
  memset(ctx.bc_off, -1, pt->sizebc * sizeof(int32_t));

  /* Allocate or reuse per-site BC_GGET, BC_TGETS/BC_TSETS & BC_CALL Direct-Bridge IC arrays. */
  {
    SJMjitMeta *existing = (SJMjitMeta *)pt->sj_mjit_meta;
    uint32_t ngget = 0, ncall = 0, ntab = 0, i;
    int has_loop = 0;
    for (i = 1u; i < pt->sizebc; i++) {
      BCIns ins = ctx.bc[i];
      BCOp op = bc_op(ins);
      if (op == BC_GGET) {
        ngget++;
      } else if (op == BC_TGETS || op == BC_TSETS) {
        ntab++;
      } else if (op == BC_CALL) {
        uint32_t rb = bc_b(ins), rc = bc_c(ins);
        if (rb >= 1u && rb <= 4u && rc >= 2u) ncall++;
      } else if (op == BC_FORL || op == BC_IFORL || op == BC_JFORL ||
                 op == BC_ITERL || op == BC_IITERL || op == BC_JITERL ||
                 op == BC_ITERN || op == BC_LOOP || op == BC_ILOOP ||
                 op == BC_JLOOP) {
        has_loop = 1;
      }
    }
    if (has_loop) {
      pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_HAS_LOOP;
      ctx.use_cold = 1;
    }
    if (ngget > 0) {
      if (existing && existing->gget_ics && existing->ngget_ics == ngget) {
        memset(existing->gget_ics, 0, ngget * sizeof(SJMjitGGetIC));
        ctx.gget_ics = existing->gget_ics;
      } else {
        ctx.gget_ics = (SJMjitGGetIC *)calloc(ngget, sizeof(SJMjitGGetIC));
      }
    }
    if (ntab > 0) {
      if (existing && existing->tab_ics && existing->ntab_ics == ntab) {
        memset(existing->tab_ics, 0, ntab * sizeof(SJMjitIC));
        ctx.tab_ics = existing->tab_ics;
      } else {
        ctx.tab_ics = (SJMjitIC *)calloc(ntab, sizeof(SJMjitIC));
      }
    }
    if (ncall > 0) {
      if (existing && existing->call_ics && existing->ncall_ics == ncall) {
        memset(existing->call_ics, 0, ncall * sizeof(SJMjitCallIC));
        ctx.call_ics = existing->call_ics;
      } else {
        ctx.call_ics = (SJMjitCallIC *)calloc(ncall, sizeof(SJMjitCallIC));
      }
    }
  }

  if (mjit_compile_proto(&ctx) && ctx.len > 0) {
    SJMjitArena *arena = NULL;
    entry = mjit_arena_alloc(ms, ctx.len, &arena);
    if (entry && arena) {
      SJMjitMeta *meta = (SJMjitMeta *)pt->sj_mjit_meta;
      uint32_t i;
      memcpy(entry, ctx.buf, ctx.len);
      /* Patch all 5-byte `call/jmp rel32` shared stub references against this arena! */
      for (i = 0; i < ctx.nsfixups; i++) {
        uint32_t pos = ctx.sfixups[i].patch_pos;
        uint8_t sid = ctx.sfixups[i].stub_id;
        intptr_t stub_addr = (intptr_t)(arena->base + arena->stubs[sid]);
        intptr_t next_ip = (intptr_t)((uint8_t *)entry + pos + 4u);
        int32_t rel = (int32_t)(stub_addr - next_ip);
        memcpy((uint8_t *)entry + pos, &rel, 4);
      }
      if (!meta) {
        meta = (SJMjitMeta *)calloc(1, sizeof(SJMjitMeta));
        if (meta) {
          meta->pt = pt;
          meta->next = ms->metas;
          if (ms->metas) ms->metas->prev = meta;
          ms->metas = meta;
          pt->sj_mjit_meta = meta;
        }
      }
      /* Generated code embeds IC addresses. Do not publish an entry
      ** whose metadata allocation failed and whose ICs will be freed. */
      if (!meta) {
        entry = NULL;
        goto finish_compile;
      }
      {
        meta->entry = entry;
        meta->code_size = (uint32_t)ctx.len;
        if (ctx.gget_ics && meta->gget_ics != ctx.gget_ics) {
          free(meta->gget_ics);
          meta->gget_ics = ctx.gget_ics;
          meta->ngget_ics = ctx.gget_ic_next;
        }
        ctx.gget_ics = NULL;	/* Ownership transferred to meta! */
        if (ctx.call_ics && meta->call_ics != ctx.call_ics) {
          free(meta->call_ics);
          meta->call_ics = ctx.call_ics;
          meta->ncall_ics = ctx.call_ic_next;
        }
        ctx.call_ics = NULL;	/* Ownership transferred to meta! */
        if (ctx.tab_ics && meta->tab_ics != ctx.tab_ics) {
          free(meta->tab_ics);
          meta->tab_ics = ctx.tab_ics;
          meta->ntab_ics = ctx.tab_ic_next;
        }
        ctx.tab_ics = NULL;	/* Ownership transferred to meta! */
      }
      /* Arm 3-Tier promotion counter for eligible fixed-arg monomorphic protos
      ** (thrashing short BC_JFUNCF roots auto-demote surgically via SJ_MJIT_F_NO_T2_FUNC). */
      if (!(pt->flags & PROTO_VARARG) && g->sj_mjit_t2_hotfunc > 0 &&
          !(pt->sj_mjit_flags & SJ_MJIT_F_NO_T2_FUNC) &&
          ((pt->flags & 0xe0u) < PROTO_CLC_POLY)) {
        uint16_t t2_cnt = g->sj_mjit_t2_hotfunc;
#if LJ_HASJIT
        {
          jit_State *J = G2J(g);
          int32_t floor_cnt = J->param[JIT_P_hotloop] - J->param[JIT_P_hotexit];
          if (floor_cnt > (int32_t)t2_cnt && floor_cnt <= 65535)
            t2_cnt = (uint16_t)floor_cnt;
        }
#endif
        pt->sj_mjit_t2_cnt = t2_cnt;
        pt->sj_mjit_t2_tries = 2u;
      } else {
        pt->sj_mjit_t2_cnt = 0;
        pt->sj_mjit_t2_tries = 0;
      }
#if SJ_PROF_MCODE
      sj_prof_mcode(SJ_CODE_METHOD, 0, entry, ctx.len, pt, ctx.bc_off, 0);
#endif
      pt->sj_mjit_entry = entry;
      pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_COMPILED;
      ms->stats.compiled_funcs++;
      ms->stats.mcode_bytes += ctx.len;
      ms->stats.compile_ns += (mjit_now_ns() - t0);
    }
  }

finish_compile:
  if (!entry) {
    pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_FAILED;
    ms->stats.failed_funcs++;
  }
  if (ctx.gget_ics &&
      (!pt->sj_mjit_meta || ((SJMjitMeta *)pt->sj_mjit_meta)->gget_ics != ctx.gget_ics))
    free(ctx.gget_ics);
  if (ctx.call_ics &&
      (!pt->sj_mjit_meta || ((SJMjitMeta *)pt->sj_mjit_meta)->call_ics != ctx.call_ics))
    free(ctx.call_ics);
  if (ctx.tab_ics &&
      (!pt->sj_mjit_meta || ((SJMjitMeta *)pt->sj_mjit_meta)->tab_ics != ctx.tab_ics))
    free(ctx.tab_ics);
  free(ctx.fixups);
  free(ctx.sfixups);
  free(ctx.buf);
  free(ctx.cold_buf);
  free(ctx.cold_sfixups);
  free(ctx.h2c_fixups);
  free(ctx.c2h_fixups);
  free(ctx.bc_off);
  free(ctx.is_target);
  return entry;
}

/* Experimental admission control for synchronous method compilation. */
void * LJ_FASTCALL lj_mjit_compile(lua_State *L, GCproto *pt)
{
#if LJ_HASJIT
  jit_State *J = L2J(L);
  if (J->sj_frame_start_ns && J->sj_frame_budget_ns && pt && !pt->sj_mjit_entry) {
    if (J->sj_frame_compile_ns >= J->sj_frame_budget_ns) {
      /* Retry after another hot-call interval. Deferred does not mean failed. */
      pt->sj_mjit_calls = 0;
      return NULL;
    }
    /* An enclosing lj_trace_ins already times compilation during recording. */
    if (J->state == LJ_TRACE_IDLE) {
      uint64_t start = mjit_now_ns();
      void *entry = mjit_compile_impl(L, pt);
      J->sj_frame_compile_ns += mjit_now_ns() - start;
      return entry;
    }
  }
#endif
  return mjit_compile_impl(L, pt);
}

