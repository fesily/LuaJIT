  /* -------------------------------------------------------------------- */
  /* STUB_ITERC: edi = ra | (rb<<8) | ((pc+1)<<16)                        */
  /*   Pure-x64 fast path for FF_ipairs_aux (ipairs loops at ~3 ns/iter!) */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_ic_s1, j_ic_s2, j_ic_s3, j_ic_s4, j_ic_s5, j_ic_s6, j_ic_s7;
    uint32_t j_ic_s8, j_ic_s9, j_ic_oob, j_ic_hmask, j_ic_nil, j_ic_rb2_hit, j_ic_rb2_nil;
    e_align16(c);
    a->stubs[STUB_ITERC] = (uint32_t)(a->used + c->len);
    /* Zero-push fast path for FF_ipairs_aux! */
    /* esi = ra, r10d = rb (nres1) */
    e_mov32_rr(c, X_RSI, X_RDI);
    e_and32_ri(c, X_RSI, 0xffu);
    e_mov32_rr(c, X_R10, X_RDI);
    e_shr32_ri(c, X_R10, 8);
    e_and32_ri(c, X_R10, 0xffu);
    /* Fast path supports rb == 2 (`for i in ipairs`) and rb == 3 (`for i,v in ipairs`) */
    e_cmp32_ri(c, X_R10, 2);
    j_ic_s1 = e_jcc_rel32(c, MJIT_CC_B);
    e_cmp32_ri(c, X_R10, 3);
    j_ic_s2 = e_jcc_rel32(c, MJIT_CC_A);
    /* Check [BASE + (ra-3)*8] is FF_ipairs_aux */
    e_mov_rm_sib(c, X_RAX, R_BASE, X_RSI, 3, -24);
    j_ic_s3 = e_check_tp_clear(c, X_RAX, X_R11, LJ_TFUNC);
    e_cmp8_mi(c, X_RAX, OFS_FN_FFID, (uint8_t)FF_ipairs_aux);
    j_ic_s4 = e_jcc_rel32(c, MJIT_CC_NE);
    /* Check [BASE + (ra-2)*8] is GCtab* */
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RSI, 3, -16);
    j_ic_s5 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    /* Check [BASE + (ra-1)*8] is exact non-negative int32 number */
    e_mov_rm_sib(c, X_RDX, R_BASE, X_RSI, 3, -8);
    j_ic_s6 = e_check_num_reg(c, X_RDX, X_R11);
    e_movq_xr(c, 0, X_RDX);
    e_cvttsd2si32_rx(c, X_RAX, 0);
    e_cvtsi2sd32_xr(c, 1, X_RAX);
    e_ucomisd_xx(c, 0, 1);
    j_ic_s7 = e_jcc_rel32(c, MJIT_CC_NE);
    j_ic_s8 = e_jcc_rel32(c, MJIT_CC_P);
    e_test32_rr(c, X_RAX, X_RAX);
    j_ic_s9 = e_jcc_rel32(c, MJIT_CC_S);
    e_add32_ri(c, X_RAX, 1);			/* eax = idx + 1 (>= 1) */
    e_cmp32_rm(c, X_RAX, X_RCX, OFS_TAB_ASIZE);
    j_ic_oob = e_jcc_rel32(c, MJIT_CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_R9, X_R8, X_RAX, 3, 0);
    e_cmp_ri(c, X_R9, -1);
    j_ic_nil = e_jcc_rel32(c, MJIT_CC_E);
    /* Found array[idx+1]! Store idx+1 (as double) at BASE[ra] and val at BASE[ra+1]. */
    e_cvtsi2sd32_xr(c, 0, X_RAX);
    e_lea_sib(c, X_R8, R_BASE, X_RSI, 3, 0);
    e_movsd_mx(c, X_R8, 0, 0);
    e_cmp32_ri(c, X_R10, 2);
    j_ic_rb2_hit = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_mr(c, X_R8, 8, X_R9);
    e_patch_here(c, j_ic_rb2_hit);
    e_ret(c);

    /* idx+1 >= asize: if hmask == 0, guaranteed nil (end of ipairs)! */
    e_patch_here(c, j_ic_oob);
    e_cmp32_mi(c, X_RCX, OFS_TAB_HMASK, 0);
    j_ic_hmask = e_jcc_rel32(c, MJIT_CC_NE);
    e_patch_here(c, j_ic_nil);
    e_lea_sib(c, X_R8, R_BASE, X_RSI, 3, 0);
    e_mov64_mi32(c, X_R8, 0, -1);
    e_cmp32_ri(c, X_R10, 2);
    j_ic_rb2_nil = e_jcc_rel32(c, MJIT_CC_E);
    e_mov64_mi32(c, X_R8, 8, -1);
    e_patch_here(c, j_ic_rb2_nil);
    e_ret(c);

    /* Fallback to C mjit_h_iterc for custom iterators or hash-part integer keys. */
    e_patch_here(c, j_ic_s1);
    e_patch_here(c, j_ic_s2);
    e_patch_here(c, j_ic_s3);
    e_patch_here(c, j_ic_s4);
    e_patch_here(c, j_ic_s5);
    e_patch_here(c, j_ic_s6);
    e_patch_here(c, j_ic_s7);
    e_patch_here(c, j_ic_s8);
    e_patch_here(c, j_ic_s9);
    e_patch_here(c, j_ic_hmask);
    e_push(c, R_KBASE);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG4, X_RAX);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_iterc);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_ITERN: edi = ra | (rb<<8) | ((pc+1)<<16) (zero-push fast path!) */
  /*   Returns eax = 1 (entry found), 0 (done), 2 (ITERC ran -> ITERL).    */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_not_keyidx, j_hash_start, j_arr_nil, j_iter_done, j_hash_nil, j_osr;
    e_align16(c);
    a->stubs[STUB_ITERN] = (uint32_t)(a->used + c->len);
    /* esi = ra */
    e_mov32_rr(c, X_RSI, X_RDI);
    e_and32_ri(c, X_RSI, 0xffu);
    e_mov_rm_sib(c, X_RAX, R_BASE, X_RSI, 3, -8);
    e_shr_ri(c, X_RAX, 32);
    e_cmp32_ri(c, X_RAX, (int32_t)LJ_KEYINDEX);
    j_not_keyidx = e_jcc_rel32(c, MJIT_CC_NE);

    e_mov_rm_sib(c, X_RCX, R_BASE, X_RSI, 3, -16);
    e_cleartp(c, X_RCX);				/* rcx = GCtab *t */
    e_mov32_rm_sib(c, X_RDX, R_BASE, X_RSI, 3, -8);	/* edx = idx */
    e_mov32_rm(c, X_R8, X_RCX, OFS_TAB_ASIZE);		/* r8d = asize */
    e_mov_rm(c, X_R9, X_RCX, OFS_TAB_ARRAY);		/* r9 = array */
    {
      uint32_t arr_lp = (uint32_t)c->len;
      e_cmp32_rr(c, X_RDX, X_R8);
      j_hash_start = e_jcc_rel32(c, MJIT_CC_AE);
      e_mov_rm_sib(c, X_RAX, X_R9, X_RDX, 3, 0);
      e_cmp_ri(c, X_RAX, -1);
      j_arr_nil = e_jcc_rel32(c, MJIT_CC_E);
      e_cvtsi2sd32_xr(c, 0, X_RDX);
      e_lea_sib(c, X_R10, R_BASE, X_RSI, 3, 0);
      e_movsd_mx(c, X_R10, 0, 0);
      e_mov_mr(c, X_R10, 8, X_RAX);
      e_add32_ri(c, X_RDX, 1);
      e_mov32_mr(c, X_R10, -8, X_RDX);
      e_mov_ri32(c, X_RAX, 1);
      e_ret(c);
      e_patch_here(c, j_arr_nil);
      e_add32_ri(c, X_RDX, 1);
      { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, arr_lp); }
    }
    e_patch_here(c, j_hash_start);
    e_sub32_rr(c, X_RDX, X_R8);
    {
      uint32_t j_it_sh = 0, j_sh_done = 0, j_sh_nil = 0;
      e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
      j_it_sh = e_jcc_rel32(c, MJIT_CC_L);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
      {
        uint32_t hash_lp = (uint32_t)c->len;
        e_cmp32_rr(c, X_RDX, X_R10);
        j_iter_done = e_jcc_rel32(c, MJIT_CC_A);
        e_mov32_rr(c, X_RAX, X_RDX);
        e_mul3_reg(c, X_RAX);
        e_shl_ri(c, X_RAX, 3);
        e_add_rr(c, X_RAX, X_R11);
        e_mov_rm(c, X_R9, X_RAX, OFS_NODE_VAL);
        e_cmp_ri(c, X_R9, -1);
        j_hash_nil = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_RCX, X_RAX, OFS_NODE_KEY);
        e_mov_mr_sib(c, R_BASE, X_RSI, 3, 0, X_RCX);
        e_mov_mr_sib(c, R_BASE, X_RSI, 3, 8, X_R9);
        e_add32_rr(c, X_RDX, X_R8);
        e_add32_ri(c, X_RDX, 1);
        e_mov32_mr_sib(c, R_BASE, X_RSI, 3, -8, X_RDX);
        e_mov_ri32(c, X_RAX, 1);
        e_ret(c);
        e_patch_here(c, j_hash_nil);
        e_add32_ri(c, X_RDX, 1);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, hash_lp); }
      }
      /* Shaped table dense inline ITERN scan (asize == 0, rdx = slot index)! */
      e_patch_here(c, j_it_sh);
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
      e_movzx8_rm(c, X_R10, X_R11, OFS_SHAPE_NKEYS);
      e_mov_rm(c, X_R11, X_R11, OFS_SHAPE_KEYS);
      e_mov_rm(c, X_RCX, X_RCX, OFS_TAB_ARRAY);
      {
        uint32_t sh_lp = (uint32_t)c->len;
        e_cmp32_rr(c, X_RDX, X_R10);
        j_sh_done = e_jcc_rel32(c, MJIT_CC_AE);
        e_mov_rm_sib(c, X_R9, X_RCX, X_RDX, 3, 0);
        e_cmp_ri(c, X_R9, -1);
        j_sh_nil = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm_sib(c, X_RAX, X_R11, X_RDX, 3, 0);
        e_mov_ri64(c, X_R8, (uint64_t)LJ_TSTR << 47);
        e_or_rr(c, X_RAX, X_R8);
        e_mov_mr_sib(c, R_BASE, X_RSI, 3, 0, X_RAX);
        e_mov_mr_sib(c, R_BASE, X_RSI, 3, 8, X_R9);
        e_add32_ri(c, X_RDX, 1);
        e_mov32_mr_sib(c, R_BASE, X_RSI, 3, -8, X_RDX);
        e_mov_ri32(c, X_RAX, 1);
        e_ret(c);
        e_patch_here(c, j_sh_nil);
        e_add32_ri(c, X_RDX, 1);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, sh_lp); }
      }
      e_patch_here(c, j_sh_done);
    }
    e_patch_here(c, j_iter_done);
    e_mov_ri32(c, X_RAX, 0);
    e_ret(c);

    /* Custom iterator fallback: call mjit_h_iterc and return eax = 2! */
    e_patch_here(c, j_not_keyidx);
    e_push(c, R_KBASE);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG4, X_RAX);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_iterc);
    e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
    e_test_rr(c, X_RAX, X_RAX);
    j_osr = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_ri32(c, X_RAX, 2);
    e_pop(c, R_KBASE);
    e_ret(c);
    e_patch_here(c, j_osr);
    e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
    e_jmp_reg(c, X_RCX);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TNEW / ZERO / ARR / HCOLO / HASH / STUB_TDUP* / FNEW            */
  /*   Fast paths call DynASM bump-pointer slab allocators directly!       */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_arr_slow2, j_arr_slow3;
    uint32_t j_hc_slow1, j_hc_slow2;
    uint32_t j_hs_slow1, j_hs_slow2;
    uint32_t j_z_gc, j_z_null;
    uint32_t j_da_slow1, j_da_slow2;
    uint32_t j_dh_slow1, j_dh_slow2;

#if defined(SJ_USE_SLAB) && LJ_HASJIT
    /* STUB_TNEW_ARR (rd != 0, hbits == 0, asize <= 16): NEVER gated by sj_tnew_presize! */
    e_align16(c);
    a->stubs[STUB_TNEW_ARR] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_arr_slow2 = e_jcc_rel32(c, MJIT_CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tnew_arr_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_arr_slow3 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* STUB_TNEW_HCOLO: edi = ra | ((pc+1)<<16), esi = rd, ecx = packed_hcolo */
    e_align16(c);
    a->stubs[STUB_TNEW_HCOLO] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_hc_slow1 = e_jcc_rel32(c, MJIT_CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tnew_hcolo_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_hc_slow2 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* STUB_TNEW_HASH (hbits 4..6): edi = ra | ((pc+1)<<16), esi = rd, ecx = packed_hash */
    e_align16(c);
    a->stubs[STUB_TNEW_HASH] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_hs_slow1 = e_jcc_rel32(c, MJIT_CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tnew_hash_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_hs_slow2 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* STUB_TNEW_ZERO (rd == 0, `{}`): unified call to shared lj_vm_tnew_fb_fast!
    ** Handles presize=0, ready skeletons, trained hbits 0..6 / aidx 1..4, AND
    ** steady-state empty `{}` (tpl_state == 0 && alloc_cnt >= 4) in one shared stub! */
    e_align16(c);
    a->stubs[STUB_TNEW_ZERO] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_z_gc = e_jcc_rel32(c, MJIT_CC_AE);
    e_mov_rm(c, X_RCX, R_BASE, -16);
    e_cleartp(c, X_RCX);				/* rcx = GCfunc *fn */
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);				/* eax = pcoffs = pc + 1 */
    e_mov_rm(c, X_RDX, X_RCX, OFS_FN_PC);
    e_lea_sib(c, X_RDX, X_RDX, X_RAX, 2, 0);		/* rdx = pc_next */
    e_call_vm_slab(c, (const void *)lj_vm_tnew_fb_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_z_null = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);
#endif

    e_align16(c);
    a->stubs[STUB_TNEW] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
#if defined(SJ_USE_SLAB) && LJ_HASJIT
    e_patch_here(c, j_arr_slow2);
    e_patch_here(c, j_arr_slow3);
    e_patch_here(c, j_hc_slow1);
    e_patch_here(c, j_hc_slow2);
    e_patch_here(c, j_hs_slow1);
    e_patch_here(c, j_hs_slow2);
    e_patch_here(c, j_z_gc);
    e_patch_here(c, j_z_null);
#endif
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG5, X_RAX);
    e_mov32_rr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tnew);
    e_stub_ret_reload(c);

#if defined(SJ_USE_SLAB) && LJ_HASJIT
    /* STUB_TDUP_ARR: edi = ra | ((pc+1)<<16), esi = rd, rcx = kt, edx = packed */
    e_align16(c);
    a->stubs[STUB_TDUP_ARR] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_da_slow1 = e_jcc_rel32(c, MJIT_CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tdup_arr_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_da_slow2 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* STUB_TDUP_HCOLO: edi = ra | ((pc+1)<<16), esi = rd, rcx = kt, edx = packed */
    e_align16(c);
    a->stubs[STUB_TDUP_HCOLO] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_dh_slow1 = e_jcc_rel32(c, MJIT_CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tdup_hcolo_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_dh_slow2 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);
#endif

    e_align16(c);
    a->stubs[STUB_TDUP] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
#if defined(SJ_USE_SLAB) && LJ_HASJIT
    e_patch_here(c, j_da_slow1);
    e_patch_here(c, j_da_slow2);
    e_patch_here(c, j_dh_slow1);
    e_patch_here(c, j_dh_slow2);
#endif
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG5, X_RAX);
    e_mov32_rr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tdup);
    e_stub_ret_reload(c);
  }

  e_align16(c);
  a->stubs[STUB_FNEW] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
#ifdef SJ_USE_SLAB
  /* Pure-x64 fast slab closure allocation for nuv <= 2 (inherited or already-open local UVs!). */
  {
    uint32_t j_fn_s[24];
    int nfn = 0;
    uint32_t j_uv_done, j_slab_bump, j_slab_got, j_no_clc;
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_fn_s[nfn++] = e_jcc_rel32(c, MJIT_CC_AE);
    e_cmp8_mi(c, R_DISP, OFS_DISP_PROF_ALLOC, 0);
    j_fn_s[nfn++] = e_jcc_rel32(c, MJIT_CC_NE);

    /* r8 = child_pt = ((GCRef *)KBASE)[-(rd+1)] */
    e_mov32_rr(c, X_RAX, X_RSI);
    e_add32_ri(c, X_RAX, 1);
    e_shl_ri(c, X_RAX, 3);
    e_mov_rr(c, X_R8, R_KBASE);
    e_sub_rr(c, X_R8, X_RAX);
    e_mov_rm(c, X_R8, X_R8, 0);

    /* ecx = nuv = child_pt->sizeuv; fast path handles 0..2. */
    e_movzx8_rm(c, X_RCX, X_R8, OFS_PT_SIZEUV);
    e_cmp32_ri(c, X_RCX, 2);
    j_fn_s[nfn++] = e_jcc_rel32(c, MJIT_CC_A);

    /* r9 = parent GCfuncL* from [R_BASE - 16]. */
    e_mov_rm(c, X_R9, R_BASE, -16);
    e_cleartp(c, X_R9);

    /* Resolve upvalues 0..nuv-1 BEFORE popping GCfuncL slab: uv0 -> r11, uv1 -> R_KBASE. */
    e_test32_rr(c, X_RCX, X_RCX);
    j_uv_done = e_jcc_rel32(c, MJIT_CC_E);
    {
      int ui;
      for (ui = 0; ui < 2; ui++) {
        int dst_reg = (ui == 0) ? X_R11 : R_KBASE;
        uint32_t j_skip_u1 = 0, j_loc, j_got;
        if (ui == 1) {
          e_cmp32_ri(c, X_RCX, 2);
          j_skip_u1 = e_jcc_rel32(c, MJIT_CC_B);
        }
        e_mov_rm(c, X_R10, X_R8, OFS_PT_UV);
        e_movzx16_rm(c, X_RAX, X_R10, ui * 2);
        e_cmp32_ri(c, X_RAX, (int32_t)PROTO_UV_LOCAL);
        j_loc = e_jcc_rel32(c, MJIT_CC_AE);
        /* Inherited upvalue from parent->uvptr[v]. */
        e_mov_rm_sib(c, dst_reg, X_R9, X_RAX, 3, OFS_FN_UVPTR);
        j_got = e_jmp_rel32(c);

        /* Local upvalue: scan L->openupval (sorted descending!) with r10 = GCRef *pp.
        ** R31A-P3c: On miss, allocate fresh 48B open GCupval inline from sj_slab.bins[4]! */
        e_patch_here(c, j_loc);
        e_mov32_rr(c, X_RDX, X_RAX);
        e_and32_ri(c, X_RDX, 0xffu);
        e_lea_sib(c, X_RDX, R_BASE, X_RDX, 3, 0);	/* rdx = slot */
        e_lea(c, X_R10, R_L, OFS_L_OPENUV);		/* r10 = pp = &L->openupval */
        {
          uint32_t lp = (uint32_t)c->len;
          uint32_t j_hit, j_miss1, j_miss2, j_uv_bump, j_uv_got, j_got_exist;
          e_mov_rm(c, dst_reg, X_R10, 0);		/* dst_reg = *pp */
          e_test_rr(c, dst_reg, dst_reg);
          j_miss1 = e_jcc_rel32(c, MJIT_CC_E);
          e_cmp_rm(c, X_RDX, dst_reg, OFS_UV_V);
          j_hit = e_jcc_rel32(c, MJIT_CC_E);
          j_miss2 = e_jcc_rel32(c, MJIT_CC_A);
          e_lea(c, X_R10, dst_reg, OFS_GCH_NEXTGC);	/* pp = &p->nextgc */
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }

          /* Hit existing open upvalue in L->openupval. */
          e_patch_here(c, j_hit);
          e_shr32_ri(c, X_RAX, 14);
          e_and32_ri(c, X_RAX, 1u);
          e_movzx8_rm(c, X_RDX, dst_reg, OFS_UV_IMMUTABLE);
          e_cmp32_rr(c, X_RAX, X_RDX);
          j_fn_s[nfn++] = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov_rm(c, X_R10, X_R8, OFS_PT_UV);
          e_movzx16_rm(c, X_RAX, X_R10, ui * 2);
          e_shl_ri(c, X_RAX, 24);
          e_mov32_rm(c, X_RDX, X_R9, OFS_FN_PC);
          e_xor32_rr(c, X_RAX, X_RDX);
          e_cmp32_rm(c, X_RAX, dst_reg, OFS_UV_DHASH);
          j_fn_s[nfn++] = e_jcc_rel32(c, MJIT_CC_NE);
          e_movzx8_rm(c, X_RDX, R_DISP, OFS_DISP_GC_WHITE);
          e_mov_ri32(c, X_RAX, (int32_t)LJ_GC_WHITES);
          e_xor32_rr(c, X_RDX, X_RAX);
          e_and32_rr(c, X_RDX, X_RAX);
          e_movzx8_rm(c, X_RAX, dst_reg, OFS_GCH_MARKED);
          e_test32_rr(c, X_RAX, X_RDX);
          j_fn_s[nfn++] = e_jcc_rel32(c, MJIT_CC_NE);
          j_got_exist = e_jmp_rel32(c);

          /* Miss: allocate fresh 48B open GCupval from sj_slab.bins[4] (r10=pp, rdx=slot)! */
          e_patch_here(c, j_miss1);
          e_patch_here(c, j_miss2);
          {
            int32_t bin4_ofs = OFS_DISP_SLAB_BINS + 4 * (int32_t)sizeof(SJSlabBin);
            e_mov_rm(c, dst_reg, R_DISP, bin4_ofs);
            e_test_rr(c, dst_reg, dst_reg);
            j_uv_bump = e_jcc_rel32(c, MJIT_CC_E);
            e_mov_rm(c, X_RAX, dst_reg, 0);
            e_mov_mr(c, R_DISP, bin4_ofs, X_RAX);
            e_prefetch_t0(c, X_RAX);
            e_mov32_rm(c, X_RAX, R_DISP, bin4_ofs + OFS_SBIN_FREECNT);
            e_sub32_ri(c, X_RAX, 1);
            e_mov32_mr(c, R_DISP, bin4_ofs + OFS_SBIN_FREECNT, X_RAX);
            j_uv_got = e_jmp_rel32(c);

            e_patch_here(c, j_uv_bump);
            e_mov_rm(c, dst_reg, R_DISP, bin4_ofs + OFS_SBIN_BUMP);
            e_cmp_rm(c, dst_reg, R_DISP, bin4_ofs + OFS_SBIN_BUMPEND);
            j_fn_s[nfn++] = e_jcc_rel32(c, MJIT_CC_AE);
            e_lea(c, X_RAX, dst_reg, (int32_t)sizeof(GCupval));
            e_mov_mr(c, R_DISP, bin4_ofs + OFS_SBIN_BUMP, X_RAX);

            e_patch_here(c, j_uv_got);
            /* g->gc.total += sizeof(GCupval) (48) */
            e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
            e_add_ri(c, X_RAX, (int32_t)sizeof(GCupval));
            e_mov_mr(c, R_DISP, OFS_DISP_GC_TOTAL, X_RAX);
            /* uv->v = slot (rdx) */
            e_mov_mr(c, dst_reg, OFS_UV_V, X_RDX);
            /* Reload v = proto_uv(child_pt)[ui] into eax; compute dhash & packed header! */
            e_mov_rm(c, X_RAX, X_R8, OFS_PT_UV);
            e_movzx16_rm(c, X_RAX, X_RAX, ui * 2);
            e_mov32_rr(c, X_RDX, X_RAX);
            e_shl_ri(c, X_RDX, 24);
            e_mov32_rm(c, X_RAX, X_R9, OFS_FN_PC);
            e_xor32_rr(c, X_RDX, X_RAX);
            e_mov32_mr(c, dst_reg, OFS_UV_DHASH, X_RDX);
            /* Pack (marked | gct<<8 | closed<<16 | immutable<<24) in one 32-bit write! */
            e_mov_rm(c, X_RAX, X_R8, OFS_PT_UV);
            e_movzx16_rm(c, X_RAX, X_RAX, ui * 2);
            e_shr32_ri(c, X_RAX, 14);
            e_and32_ri(c, X_RAX, 1u);
            e_shl_ri(c, X_RAX, 24);
            e_movzx8_rm(c, X_RDX, R_DISP, OFS_DISP_GC_WHITE);
            e_and32_ri(c, X_RDX, (uint32_t)LJ_GC_WHITES);
            e_or32_rr(c, X_RAX, X_RDX);
            e_mov_ri32(c, X_RDX, ((uint32_t)(uint8_t)(~LJ_TUPVAL)) << 8);
            e_or32_rr(c, X_RAX, X_RDX);
            e_mov32_mr(c, dst_reg, OFS_GCH_MARKED, X_RAX);
            /* Link into sorted L->openupval at r10 = pp: uv->nextgc = *pp; *pp = uv; */
            e_mov_rm(c, X_RAX, X_R10, 0);
            e_mov_mr(c, dst_reg, OFS_GCH_NEXTGC, X_RAX);
            e_mov_mr(c, X_R10, 0, dst_reg);
            /* Link into g->uvhead doubly-linked list. */
            e_lea(c, X_RAX, R_DISP, OFS_DISP_UVHEAD);
            e_mov_mr(c, dst_reg, OFS_UV_PREV, X_RAX);
            e_mov_rm(c, X_RDX, X_RAX, OFS_UV_NEXT);
            e_mov_mr(c, dst_reg, OFS_UV_NEXT, X_RDX);
            e_mov_mr(c, X_RDX, OFS_UV_PREV, dst_reg);
            e_mov_mr(c, X_RAX, OFS_UV_NEXT, dst_reg);
          }
          e_patch_here(c, j_got_exist);
        }
        e_patch_here(c, j_got);
        if (ui == 1)
          e_patch_here(c, j_skip_u1);
      }
    }
    e_patch_here(c, j_uv_done);

    /* Allocate GCfuncL from sj_slab.bins[3 + nuv] (slot_sz = 40 + nuv*8: 40/48/56B). */
    e_lea(c, X_R10, X_RCX, 3);
    e_shl_ri(c, X_R10, 5);
    e_add_rr(c, X_R10, R_DISP);
    e_add_ri(c, X_R10, OFS_DISP_SLAB_BINS);
    e_mov_rm(c, X_RAX, X_R10, 0);
    e_test_rr(c, X_RAX, X_RAX);
    j_slab_bump = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_rm(c, X_RDX, X_RAX, 0);
    e_mov_mr(c, X_R10, 0, X_RDX);
    e_prefetch_t0(c, X_RDX);
    e_mov32_rm(c, X_RDX, X_R10, OFS_SBIN_FREECNT);
    e_sub32_ri(c, X_RDX, 1);
    e_mov32_mr(c, X_R10, OFS_SBIN_FREECNT, X_RDX);
    j_slab_got = e_jmp_rel32(c);

    e_patch_here(c, j_slab_bump);
    e_mov_rm(c, X_RAX, X_R10, OFS_SBIN_BUMP);
    e_cmp_rm(c, X_RAX, X_R10, OFS_SBIN_BUMPEND);
    j_fn_s[nfn++] = e_jcc_rel32(c, MJIT_CC_AE);
    e_lea_sib(c, X_RDX, X_RAX, X_RCX, 3, 40);
    e_mov_mr(c, X_R10, OFS_SBIN_BUMP, X_RDX);

    /* Initialize GCfuncL header & link into g->gc.root / total / young_objs (0 bailouts past here!). */
    e_patch_here(c, j_slab_got);
    e_mov32_rr(c, X_RDX, X_RCX);
    e_shl_ri(c, X_RDX, 3);
    e_add_ri(c, X_RDX, 40);
    e_add_rm(c, X_RDX, R_DISP, OFS_DISP_GC_TOTAL);
    e_mov_mr(c, R_DISP, OFS_DISP_GC_TOTAL, X_RDX);
    e_mov_rm(c, X_RDX, R_DISP, OFS_DISP_GC_ROOT);
    e_mov_mr(c, X_RAX, OFS_GCH_NEXTGC, X_RDX);
    e_mov_mr(c, R_DISP, OFS_DISP_GC_ROOT, X_RAX);
    e_mov32_rm(c, X_RDX, R_DISP, OFS_DISP_YOUNG_OBJS);
    e_add32_ri(c, X_RDX, 1);
    e_mov32_mr(c, R_DISP, OFS_DISP_YOUNG_OBJS, X_RDX);

    e_movzx8_rm(c, X_RDX, R_DISP, OFS_DISP_GC_WHITE);
    e_and32_ri(c, X_RDX, (uint32_t)LJ_GC_WHITES);
    e_mov32_rr(c, X_R10, X_RCX);
    e_shl_ri(c, X_R10, 24);
    e_or32_rr(c, X_RDX, X_R10);
    e_mov_ri32(c, X_R10, (((uint32_t)(uint8_t)(~LJ_TFUNC)) << 8) | ((uint32_t)FF_LUA << 16));
    e_or32_rr(c, X_RDX, X_R10);
    e_mov32_mr(c, X_RAX, OFS_GCH_MARKED, X_RDX);
    e_mov32_mi(c, X_RAX, OFS_FN_TNEWSLOT, 0);
    e_mov_rm(c, X_RDX, X_R9, OFS_FN_ENV);
    e_mov_mr(c, X_RAX, OFS_FN_ENV, X_RDX);
    e_lea(c, X_RDX, X_R8, (int32_t)sizeof(GCproto));
    e_mov_mr(c, X_RAX, OFS_FN_PC, X_RDX);

    e_test32_rr(c, X_RCX, X_RCX);
    {
      uint32_t j_nu0 = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_mr(c, X_RAX, OFS_FN_UVPTR, X_R11);
      e_cmp32_ri(c, X_RCX, 2);
      {
        uint32_t j_nu1 = e_jcc_rel32(c, MJIT_CC_B);
        e_mov_mr(c, X_RAX, OFS_FN_UVPTR + 8, R_KBASE);
        e_patch_here(c, j_nu1);
      }
      e_patch_here(c, j_nu0);
    }

    /* Saturating 3-bit closure counter on child_pt->flags (exact lj_func.c:152). */
    e_movzx8_rm(c, X_RDX, X_R8, OFS_PT_FLAGS);
    e_mov32_rr(c, X_R10, X_RDX);
    e_and32_ri(c, X_R10, 0xe0u);
    e_cmp32_ri(c, X_R10, 0xe0u);
    j_no_clc = e_jcc_rel32(c, MJIT_CC_E);
    e_add32_ri(c, X_RDX, (int32_t)PROTO_CLCOUNT);
    e_mov8_mr(c, X_R8, OFS_PT_FLAGS, X_RDX);
    e_patch_here(c, j_no_clc);

    e_mov_ri64(c, X_RDX, (uint64_t)LJ_TFUNC << 47);
    e_or_rr(c, X_RAX, X_RDX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    {
      int fi;
      lj_assertX(nfn <= 24, "STUB_FNEW slow jump overflow");
      for (fi = 0; fi < nfn; fi++) e_patch_here(c, j_fn_s[fi]);
    }
  }
#endif
  e_mov32_rr(c, X_RAX, X_RDI);
  e_shr32_ri(c, X_RAX, 16);
  e_compute_pc_ptr(c, R_ARG5, X_RAX);
  e_mov32_rr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_and32_ri(c, R_ARG3, 0xffu);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_fnew);
  e_stub_ret_reload(c);

  e_align16(c);
  a->stubs[STUB_TSETM] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_mov32_rr(c, X_RAX, X_RDI);
  e_shr32_ri(c, X_RAX, 16);
  e_compute_pc_ptr(c, R_ARG5, X_RAX);
  e_mov32_rr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_and32_ri(c, R_ARG3, 0xffu);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_tsetm);
  e_stub_ret_reload(c);

  /* -------------------------------------------------------------------- */
  /* STUB_CLOSEUV: rax = L->openupval (non-NULL), rdx = level (<= uv->v)  */
  /*   R31A-P3c: Pure-x64 close for live current-white UVs; C fallback    */
  /*   only for rare dead/gray/black UVs during GC.                       */
  /* -------------------------------------------------------------------- */
  {
    uint32_t lp, j_slow, j_done;
    e_align16(c);
    a->stubs[STUB_CLOSEUV] = (uint32_t)(a->used + c->len);
    lp = (uint32_t)c->len;
    e_movzx8_rm(c, X_RCX, R_DISP, OFS_DISP_GC_WHITE);
    e_and32_ri(c, X_RCX, (uint32_t)LJ_GC_WHITES);
    e_movzx8_rm(c, X_R8, X_RAX, OFS_GCH_MARKED);
    e_and32_ri(c, X_R8, (uint32_t)(LJ_GC_WHITES | LJ_GC_BLACK));
    e_cmp32_rr(c, X_R8, X_RCX);
    j_slow = e_jcc_rel32(c, MJIT_CC_NE);
    /* Pop from L->openupval into r10. */
    e_mov_rm(c, X_R10, X_RAX, OFS_GCH_NEXTGC);
    e_mov_mr(c, R_L, OFS_L_OPENUV, X_R10);
    /* Unlink from g->uvhead doubly-linked list. */
    e_mov_rm(c, X_R8, X_RAX, OFS_UV_PREV);
    e_mov_rm(c, X_R11, X_RAX, OFS_UV_NEXT);
    e_mov_mr(c, X_R11, OFS_UV_PREV, X_R8);
    e_mov_mr(c, X_R8, OFS_UV_NEXT, X_R11);
    /* Copy *uv->v to uv->tv, set uv->v = &uv->tv, uv->closed = 1. */
    e_mov_rm(c, X_R8, X_RAX, OFS_UV_V);
    e_mov_rm(c, X_R11, X_R8, 0);
    e_mov_mr(c, X_RAX, OFS_UV_TV, X_R11);
    e_lea(c, X_R8, X_RAX, OFS_UV_TV);
    e_mov_mr(c, X_RAX, OFS_UV_V, X_R8);
    e_mov8_mi(c, X_RAX, OFS_UV_CLOSED, 1);
    /* Link closed UV into g->gc.root and increment young_objs. */
    e_mov_rm(c, X_R8, R_DISP, OFS_DISP_GC_ROOT);
    e_mov_mr(c, X_RAX, OFS_GCH_NEXTGC, X_R8);
    e_mov_mr(c, R_DISP, OFS_DISP_GC_ROOT, X_RAX);
    e_mov32_rm(c, X_R8, R_DISP, OFS_DISP_YOUNG_OBJS);
    e_add32_ri(c, X_R8, 1);
    e_mov32_mr(c, R_DISP, OFS_DISP_YOUNG_OBJS, X_R8);
    /* Next open UV in r10. */
    e_mov_rr(c, X_RAX, X_R10);
    e_test_rr(c, X_RAX, X_RAX);
    j_done = e_jcc_rel32(c, MJIT_CC_E);
    e_cmp_rm(c, X_RDX, X_RAX, OFS_UV_V);
    { uint32_t j = e_jcc_rel32(c, MJIT_CC_BE); e_patch_rel32(c, j, lp); }
    e_patch_here(c, j_done);
    e_ret(c);

    e_patch_here(c, j_slow);
    e_push(c, R_KBASE);
    e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, X_RDX);
    e_call_c(c, (const void *)lj_func_closeuv);
    e_pop(c, R_KBASE);
    e_ret(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_VARG: edi = ins, esi = pc_idx + 1 (zero-push pure-x64 fast!)    */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_nv0, j_nv_done, j_multret, j_varg_slow;
    e_align16(c);
    a->stubs[STUB_VARG] = (uint32_t)(a->used + c->len);
    e_mov_rm(c, X_R8, R_BASE, -8);
    e_sub_ri(c, X_R8, (int32_t)FRAME_VARG);		/* r8 = delta (bytes) */
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_and32_ri(c, X_RAX, 0xffu);			/* eax = numparams */
    e_mov_rr(c, X_RCX, R_BASE);
    e_sub_rr(c, X_RCX, X_R8);
    e_lea_sib(c, X_RCX, X_RCX, X_RAX, 3, 0);		/* rcx = src = base - delta + numparams*8 */
    e_lea(c, X_RDX, R_BASE, -16);			/* rdx = src_end = base - 2 */
    e_sub_rr(c, X_RDX, X_RCX);				/* rdx = (src_end - src) bytes */
    j_nv0 = e_jcc_rel32(c, MJIT_CC_LE);
    e_shr_ri(c, X_RDX, 3);				/* rdx = nvarg > 0 */
    j_nv_done = e_jmp_rel32(c);
    e_patch_here(c, j_nv0);
    e_xor32_rr(c, X_RDX, X_RDX);
    e_patch_here(c, j_nv_done);

    e_mov32_rr(c, X_R8, X_RDI);
    e_shr32_ri(c, X_R8, 8);
    e_and32_ri(c, X_R8, 0xffu);				/* r8d = ra */
    e_lea_sib(c, X_R9, R_BASE, X_R8, 3, 0);		/* r9 = dst = &BASE[ra] */
    e_mov32_rr(c, X_R10, X_RDI);
    e_shr32_ri(c, X_R10, 24);				/* r10d = nres1 */
    e_test32_rr(c, X_R10, X_R10);
    j_multret = e_jcc_rel32(c, MJIT_CC_E);

    /* Fixed nres1 > 0: copy min(nvarg, want) and nil-fill remainder! */
    e_sub32_ri(c, X_R10, 1);				/* r10d = want */
    e_mov32_rr(c, X_RAX, X_RDX);
    e_cmp32_rr(c, X_RAX, X_R10);
    {
      uint32_t j_le = e_jcc_rel32(c, MJIT_CC_BE);
      e_mov32_rr(c, X_RAX, X_R10);
      e_patch_here(c, j_le);
    }
    e_sub32_rr(c, X_R10, X_RAX);			/* r10d = nfill */
    e_test32_rr(c, X_RAX, X_RAX);
    {
      uint32_t j_cd = e_jcc_rel32(c, MJIT_CC_E);
      uint32_t lp = (uint32_t)c->len;
      e_mov_rm(c, X_R11, X_RCX, 0);
      e_mov_mr(c, X_R9, 0, X_R11);
      e_add_ri(c, X_RCX, 8);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_RAX, 1);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      e_patch_here(c, j_cd);
    }
    e_test32_rr(c, X_R10, X_R10);
    {
      uint32_t j_fd = e_jcc_rel32(c, MJIT_CC_E);
      uint32_t lp = (uint32_t)c->len;
      e_mov64_mi32(c, X_R9, 0, -1);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_R10, 1);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      e_patch_here(c, j_fd);
    }
    e_ret(c);

    /* MULTRET (nres1 == 0): check maxstack, set cframe_multres, copy nvarg slots! */
    e_patch_here(c, j_multret);
    e_lea_sib(c, X_R11, X_R9, X_RDX, 3, 0);		/* dst + nvarg */
    e_cmp_rm(c, X_R11, R_L, OFS_L_MAXSTACK);
    j_varg_slow = e_jcc_rel32(c, MJIT_CC_A);
    e_mov_rm(c, X_R10, R_L, OFS_L_CFRAME);
    e_alu64_ri(c, 4, X_R10, (int32_t)CFRAME_RAWMASK);
    e_lea(c, X_RAX, X_RDX, 1);
    e_mov32_mr(c, X_R10, CFRAME_OFS_MULTRES, X_RAX);
    e_test32_rr(c, X_RDX, X_RDX);
    {
      uint32_t j_md = e_jcc_rel32(c, MJIT_CC_E);
      uint32_t lp = (uint32_t)c->len;
      e_mov_rm(c, X_R11, X_RCX, 0);
      e_mov_mr(c, X_R9, 0, X_R11);
      e_add_ri(c, X_RCX, 8);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_RDX, 1);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      e_patch_here(c, j_md);
    }
    e_ret(c);

    /* Stack growth fallback -> mjit_h_varg. */
    e_patch_here(c, j_varg_slow);
    e_push(c, R_KBASE);
    e_compute_pc_ptr(c, R_ARG6, X_RSI);
    e_mov32_rr(c, R_ARG5, X_RDI);
    e_shr32_ri(c, R_ARG5, 16);
    e_and32_ri(c, R_ARG5, 0xffu);			/* rc = numparams */
    e_mov32_rr(c, R_ARG4, X_RDI);
    e_shr32_ri(c, R_ARG4, 24);				/* rb = nres1 */
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_shr32_ri(c, R_ARG3, 8);
    e_and32_ri(c, R_ARG3, 0xffu);			/* ra */
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_varg);
    e_stub_ret_reload(c);
  }

  /* STUB_GROWSTACK: edx = nargs1, edi = framesize (restores edx = nargs1 on return!) */
  e_align16(c);
  a->stubs[STUB_GROWSTACK] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_mov_ri32(c, X_RAX, 1);
  e_compute_pc_ptr(c, R_ARG5, X_RAX);	/* bc + 1 */
  e_mov32_rr(c, R_ARG4, X_RDI);		/* framesize */
  e_mov32_rr(c, R_ARG3, X_RDX);		/* nargs1 */
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_growstack);
  e_mov_rr(c, R_BASE, X_RAX);
  e_mov_rm(c, X_RDX, R_L, OFS_L_TOP);
  e_sub_rr(c, X_RDX, R_BASE);
  e_shr_ri(c, X_RDX, 3);
  e_add32_ri(c, X_RDX, 1);
  e_pop(c, R_KBASE);
  e_ret(c);

  /* -------------------------------------------------------------------- */
  /* STUB_LOOP_T2: edi = pc_idx | (orig_op<<16) | (interp_op<<24) (0-push)*/
  /*   Called ONLY on compiled BC_J* entry or inline hotcount borrow!     */
  /*   Checks sj_mjit_active, BRIDGE_ME/NOJIT, live opcode -> OSR or ret. */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_osr1, j_osr_do, j_bridged, j_nojit, j_not_orig, j_is_interp;
    e_align16(c);
    a->stubs[STUB_LOOP_T2] = (uint32_t)(a->used + c->len);
    /* R9 = proto_bc(pt), RAX = pc_ptr = R9 + pc_idx*4, R8 = hot_slot */
    e_mov_rm(c, X_R9, R_BASE, -16);
    e_cleartp(c, X_R9);
    e_mov_rm(c, X_R9, X_R9, OFS_FN_PC);
    e_mov32_rr(c, X_RCX, X_RDI);
    e_and32_ri(c, X_RCX, 0xffffu);
    e_lea_sib(c, X_RAX, X_R9, X_RCX, 2, 0);	/* rax = pc_ptr */
    e_lea(c, X_R8, X_RAX, 4);
    e_shr32_ri(c, X_R8, 1);
    e_and32_ri(c, X_R8, HOTCOUNT_PCMASK);

    e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
    j_osr1 = e_jcc_rel32(c, MJIT_CC_E);

    /* CRITICAL (18A-1): NEVER re-enter Tier-2 inside BRIDGE_ME or PROTO_NOJIT. */
    e_test8_mi(c, X_R9, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
    j_bridged = e_jcc_rel32(c, MJIT_CC_NE);
    e_test8_mi(c, X_R9, OFS_PC2PT_FLAGS, (uint8_t)PROTO_NOJIT);
    j_nojit = e_jcc_rel32(c, MJIT_CC_NE);

    e_movzx8_rm(c, X_RCX, X_RAX, 0);		/* ecx = live bc_op(*pc_ptr) */
    e_mov32_rr(c, X_RDX, X_RDI);
    e_shr32_ri(c, X_RDX, 16);
    e_and32_ri(c, X_RDX, 0xffu);		/* edx = orig_op */
    e_cmp32_rr(c, X_RCX, X_RDX);
    j_not_orig = e_jcc_rel32(c, MJIT_CC_NE);

    /* orig_op (hotcount just borrowed!): set slot=0 so interpreter fires lj_trace_hot! */
    e_mov16_mi_sib(c, R_DISP, X_R8, 0, OFS_DISP_HOT, 0);
    j_osr_do = e_jmp_rel32(c);

    /* Non-orig: if blacklisted (interp_op), return without touching hotcount;
    ** else compiled Tier-2 (BC_JFORL/JLOOP/JITERL) -> OSR immediately (preserve hotcount)! */
    e_patch_here(c, j_not_orig);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_shr32_ri(c, X_RDX, 24);			/* edx = interp_op */
    e_cmp32_rr(c, X_RCX, X_RDX);
    j_is_interp = e_jcc_rel32(c, MJIT_CC_E);
    {
      uint32_t j_osr_j = e_jmp_rel32(c);
      /* Inactive MJIT: restore neutral hotcount (112) and OSR-exit cleanly. */
      e_patch_here(c, j_osr1);
      e_mov16_mi_sib(c, R_DISP, X_R8, 0, OFS_DISP_HOT, (uint16_t)(56u * HOTCOUNT_LOOP));
      e_patch_here(c, j_osr_do);
      e_patch_here(c, j_osr_j);
      /* RAX already holds exact pc_ptr! */
      e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
      e_jmp_reg(c, X_RCX);
    }

    /* BRIDGE_ME / PROTO_NOJIT: stay in MJIT and refill hotcount slot to 112. */
    e_patch_here(c, j_bridged);
    e_patch_here(c, j_nojit);
    e_mov16_mi_sib(c, R_DISP, X_R8, 0, OFS_DISP_HOT, (uint16_t)(56u * HOTCOUNT_LOOP));
    e_patch_here(c, j_is_interp);
    e_ret(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TAILCALL_REC: zero-push fast-path sj_tailcall_record(L, BASE)!  */
  /*   Preserves X_R8 (callee MJIT entry) on fast path; slow path (realloc*/
  /*   or stale-entry prune) pushes R_KBASE, calls C helper, reloads X_R8.*/
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_empty, j_slow1, j_slow2, j_push_new;
    e_align16(c);
    a->stubs[STUB_TAILCALL_REC] = (uint32_t)(a->used + c->len);
    e_lea(c, X_R11, R_BASE, -8);			/* r11 = base - 1 (new sj_tc_top) */
    e_mov_rr(c, X_RCX, X_R11);
    e_sub_rm(c, X_RCX, R_L, OFS_L_STACK);
    e_shr_ri(c, X_RCX, 3);				/* ecx = slot */
    e_mov32_rm(c, X_RDX, R_L, OFS_L_SJTC_LEN);
    e_test32_rr(c, X_RDX, X_RDX);
    j_empty = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_rm(c, X_R9, R_L, OFS_L_SJTC);
    e_mov32_rm_sib(c, X_RAX, X_R9, X_RDX, 3, -8);	/* eax = sj_tc[len-1].frame_slot */
    e_cmp32_rr(c, X_RAX, X_RCX);
    j_slow1 = e_jcc_rel32(c, MJIT_CC_G);			/* stale entries > slot -> C prune */
    j_push_new = e_jcc_rel32(c, MJIT_CC_L);			/* nested tailcall -> push */
    /* Same frame_slot: increment count in place (0 pushes, 0 C calls, X_R8 intact!). */
    e_add32_mi_sib(c, X_R9, X_RDX, 3, -4, 1);
    e_ret(c);

    e_patch_here(c, j_empty);
    e_patch_here(c, j_push_new);
    e_cmp32_rm(c, X_RDX, R_L, OFS_L_SJTC_CAP);
    j_slow2 = e_jcc_rel32(c, MJIT_CC_AE);			/* need realloc -> C helper */
    e_mov_rm(c, X_R9, R_L, OFS_L_SJTC);
    e_mov32_mr_sib(c, X_R9, X_RDX, 3, 0, X_RCX);	/* sj_tc[len].frame_slot = slot */
    e_mov32_mi_sib(c, X_R9, X_RDX, 3, 4, 1u);		/* sj_tc[len].count = 1 */
    e_add32_ri(c, X_RDX, 1);
    e_mov32_mr(c, R_L, OFS_L_SJTC_LEN, X_RDX);
    e_mov_mr(c, R_L, OFS_L_SJTC_TOP, X_R11);
    e_ret(c);

    e_patch_here(c, j_slow1);
    e_patch_here(c, j_slow2);
    e_push(c, R_KBASE);
    e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)sj_tailcall_record);
    e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
    e_mov_rm(c, X_R8, R_BASE, -16);
    e_cleartp(c, X_R8);
    e_mov_rm(c, X_R8, X_R8, OFS_FN_PC);
    e_mov_rm(c, X_R8, X_R8, OFS_PC2PT_ENTRY);
    e_pop(c, R_KBASE);
    e_ret(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_T2_PROMOTE: called from prologue when pt->sj_mjit_t2_cnt hits 0  */
  /* -------------------------------------------------------------------- */
  e_align16(c);
  a->stubs[STUB_T2_PROMOTE] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_promote_t2);
  e_stub_ret_osr(c);

  /* Tail jump, not a call. The method's saved KBASE is still on the
  ** stack. A rejected predicate must resume at CALLT with all slots intact. */
  e_align16(c);
  a->stubs[STUB_TAIL_PRED] = (uint32_t)(a->used + c->len);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_predicate);
  e_test_rr(c, X_RAX, X_RAX);
  {
    uint32_t ok = e_branch8(c, MJIT_CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
    e_jmp_reg(c, X_RCX);
    e_patch8_here(c, ok);
  }
  e_mov_ri32(c, X_RCX, 0);
  e_mov_ri32(c, X_RAX, 2);
  e_emit_return(c, 0);

