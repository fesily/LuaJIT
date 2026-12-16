#if LJ_ABI_WIN
  /* -------------------------------------------------------------------- */
  /* STUB_WIN64_CCALL: Shared SysV-internal -> Win64 C-call adapter       */
  /*   Input:  rax = target Win64 C fn, rdi/rsi/rdx/rcx/r8/r9 = arg1..6   */
  /*           rsp % 16 == 8 (return address pushed by `call rel32`)       */
  /*   Output: rax = C return value; rbx/rbp/rdi/rsi/r12..r15 preserved   */
  /*   SEH:    UWOP_ALLOC_SMALL(56), prolog 4B (exact match!)             */
  /* -------------------------------------------------------------------- */
  c->in_stubs = 1;
  c->win64_ccall_off = (uint32_t)c->len;
  a->stubs[STUB_WIN64_CCALL] = (uint32_t)(a->used + c->len);
  {
    uint32_t p0 = (uint32_t)c->len;
    e_sub_ri(c, X_RSP, 56);			/* 32B shadow + 16B stack args + 8B align */
    lj_assertX((uint32_t)c->len - p0 == 4u, "STUB_WIN64_CCALL prolog must be 4 bytes");
    UNUSED(p0);
  }
  e_mov_mr(c, X_RSP, 32, X_R8);			/* arg5 -> [rsp+32] */
  e_mov_mr(c, X_RSP, 40, X_R9);			/* arg6 -> [rsp+40] */
  e_mov_rr(c, X_R9,  X_RCX);			/* arg4 -> r9 */
  e_mov_rr(c, X_R8,  X_RDX);			/* arg3 -> r8 */
  e_mov_rr(c, X_RDX, X_RSI);			/* arg2 -> rdx */
  e_mov_rr(c, X_RCX, X_RDI);			/* arg1 -> rcx */
  e_call_reg(c, X_RAX);
  m_u8(c, 0x90);				/* Keep return RIP out of Win64 epilog! */
  e_add_ri(c, X_RSP, 56);
  e_ret(c);
  e_align16(c);
  a->win64_ccall_end = (uint32_t)(a->used + c->len);
#endif

  /* -------------------------------------------------------------------- */
  /* STUB_GGET_IC, STUB_GGET & STUB_TGETS                                 */
  /*   STUB_GGET_IC: r8=SJMjitGGetIC*, rdx=GCstr*, edi=ra|((pc+1)<<16)    */
  /*   STUB_GGET:    rdx=GCstr*, edi=ra | ((pc+1)<<16)                    */
  /*   STUB_TGETS:   rcx=TValue, rdx=GCstr*, edi=ra|(rb<<8)|((pc+1)<<16)  */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_ic_m1, j_ic_m2, j_ic_m3, j_ic_m4, j_ic_m5;
    uint32_t j_ic_bloom0, j_ic_found, j_ic_miss, j_ic_nil, j_ic_to_absent, j_ic_sh;
    uint32_t j_tic_to_notab, j_tic_to_absent, j_tgets_sh, j_pp_sh;
    uint32_t j_to_body, j_notab, j_bloom0, j_found_t, j_miss_t, j_t_nil;
    uint32_t j_nomt, j_nomm, j_selfidx, j_noprop;
    uint32_t j_pp_s1, j_pp_s2, j_pp_s3;
    uint32_t j_pp_gotpt, j_pp_nopt, j_pp_pt_notab, j_pp_pt_mt, j_pp_pt_bl, j_pp_mt_bl;
    uint32_t j_mt_bloom0, j_found_mt, j_mt_miss, j_mt_nil, j_mt_parent;

    /* STUB_GGET_IC: 100% UAF-proof per-site monomorphic global IC (0 push/pop on hit!). */
    e_align16(c);
    a->stubs[STUB_GGET_IC] = (uint32_t)(a->used + c->len);
    e_mov_rm(c, X_RCX, R_BASE, -16);
    e_cleartp(c, X_RCX);
    e_mov_rm(c, X_RCX, X_RCX, OFS_FN_ENV);	/* rcx = live env (GCtab *) */
    e_cmp_rm(c, X_RCX, X_R8, OFS_GGETIC_ENV);
    j_ic_m1 = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm(c, X_R10, X_RCX, OFS_TAB_NODE);	/* r10 = live env->node */
    e_cmp_rm(c, X_R10, X_R8, OFS_GGETIC_NODE);
    j_ic_m2 = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_HMASK);
    e_cmp32_rm(c, X_RAX, X_R8, OFS_GGETIC_HMASK);
    j_ic_m3 = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov32_rm(c, X_RAX, X_R8, OFS_GGETIC_OFS);
    e_add_rr(c, X_R10, X_RAX);
    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);
    e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
    j_ic_m4 = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);
    e_cmp_ri(c, X_R10, -1);
    j_ic_m5 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
    e_ret(c);

    /* IC miss: probe live env (rcx) and populate *ic (r8) on non-nil hit! */
    e_patch_here(c, j_ic_m1);
    e_patch_here(c, j_ic_m2);
    e_patch_here(c, j_ic_m3);
    e_patch_here(c, j_ic_m4);
    e_patch_here(c, j_ic_m5);
    e_push(c, R_KBASE);
    e_mov_ri32(c, X_RSI, 1u << 16);		/* is_gget = 1 */
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_ic_bloom0 = e_jcc_rel32(c, MJIT_CC_AE);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_ic_sh = e_jcc_rel32(c, MJIT_CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);	/* r11 = node_base */
    e_add_rr(c, X_R10, X_R11);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_ic_found = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_ic_miss = e_jmp_rel32(c);

    e_patch_here(c, j_ic_found);
    e_mov_rm(c, R_KBASE, X_R10, OFS_NODE_VAL);	/* rbp = val (free scratch!) */
    e_cmp_ri(c, R_KBASE, -1);
    j_ic_nil = e_jcc_rel32(c, MJIT_CC_E);
    /* Populate IC: env, node_base, hmask, node_ofs! */
    e_mov_mr(c, X_R8, OFS_GGETIC_ENV, X_RCX);
    e_mov_mr(c, X_R8, OFS_GGETIC_NODE, X_R11);
    e_sub_rr(c, X_R10, X_R11);
    e_mov32_mr(c, X_R8, OFS_GGETIC_OFS, X_R10);
    e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
    e_mov32_mr(c, X_R8, OFS_GGETIC_HMASK, X_R11);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, R_KBASE);
    e_pop(c, R_KBASE);
    e_ret(c);

    e_patch_here(c, j_ic_bloom0);
    e_patch_here(c, j_ic_miss);
    e_patch_here(c, j_ic_nil);
    j_ic_to_absent = e_jmp_rel32(c);

    e_align16(c);
    a->stubs[STUB_GGET] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RCX, R_BASE, -16);
    e_cleartp(c, X_RCX);
    e_mov_rm(c, X_RCX, X_RCX, OFS_FN_ENV);
    e_mov_ri32(c, X_RSI, 1u << 16);		/* is_gget = 1 */
    j_to_body = e_jmp_rel32(c);

    e_align16(c);
    a->stubs[STUB_TGETS_IC] = (uint32_t)(a->used + c->len);
    /* Zero-push per-site monomorphic own-field + 1/2-hop OOP method IC!
    ** r8=SJMjitIC*, rcx=TValue t, rdx=GCstr*, edi=ra|(rb<<8)|((pc+1)<<16) */
    {
      uint32_t j_nt, j_m1, j_m2, j_m3, j_m4, j_probe_own, j_ret_nil;
      uint32_t j_mo[24], j_2hop;
      uint32_t j_p_found, j_p_miss, j_p_nil, j_sh_out;
      uint32_t j_o1_no, j_o1_noself, j_o1_bl0, j_o1_found, j_o1_miss, j_o1_nil;
      uint32_t j_o2_no, j_o2_nomm, j_o2_noself, j_o2_bl0, j_o2_found, j_o2_miss, j_o2_nil;
      int nmo = 0, k;

      j_nt = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R9, X_RDX);
      /* Fast Path 1: Own-field IC hit (0 push/pop, 0 sid, 0 bloom, 0 hash!).
      ** Supports BOTH hash tables (ic->hmask > 0) AND shaped tables (ic->hmask < 0)! */
      e_mov32_rm(c, X_R10, X_R8, OFS_TIC_HMASK);
      e_test32_rr(c, X_R10, X_R10);
      j_m1 = e_jcc_rel32(c, MJIT_CC_E);
      {
        uint32_t j_sh_ic = e_jcc_rel32(c, MJIT_CC_S);
        e_cmp32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
        j_m2 = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
        e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_m3 = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);
        e_cmp_ri(c, X_R10, -1);
        j_m4 = e_jcc_rel32(c, MJIT_CC_E);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
        e_ret(c);

        /* Shaped own-field IC hit: compare (t->sj_freetop_ofs & 0x8000ffffu) == ic->hmask! */
        e_patch_here(c, j_sh_ic);
        e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_FREETOP_OFS);
        e_and32_ri(c, X_RAX, 0x8000ffffu);
        e_cmp32_rr(c, X_R10, X_RAX);
        {
          uint32_t j_shm1 = e_jcc_rel32(c, MJIT_CC_NE);
          uint32_t j_shm2;
          e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
          e_add_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
          e_mov_rm(c, X_R10, X_R10, 0);
          e_cmp_ri(c, X_R10, -1);
          j_shm2 = e_jcc_rel32(c, MJIT_CC_E);
          e_mov32_rr(c, X_RAX, X_RDI);
          e_and32_ri(c, X_RAX, 0xffu);
          e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
          e_ret(c);
          e_patch_here(c, j_shm1);
          e_patch_here(c, j_shm2);
        }
      }

      /* Own-field IC miss: check t->sj_str_bloom first! */
      e_patch_here(c, j_m1);
      e_patch_here(c, j_m2);
      e_patch_here(c, j_m3);
      e_patch_here(c, j_m4);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_probe_own = e_jcc_rel32(c, MJIT_CC_B);		/* jc => might exist in t */

      /* Bloom miss on t: guaranteed absent from t! Check mt == NULL, OOP IC, or absent OOP fast nil! */
      e_mov_rm(c, X_R10, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R10, X_R10);
      j_ret_nil = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp_rm(c, X_R10, X_R8, OFS_TIC_MT);
      {
        uint32_t j_ic_mt_hit = e_jcc_rel32(c, MJIT_CC_E);
        /* Polymorphic self-indexing OOP absent fast path (0 push/pop, e.g., self.OnStop / self.children!):
        ** If mt has SELFIDX + NOMETA_INDEX + epoch==0, and either global SJ_STR_IN_MT==0
        ** (with mt EVER_MT) OR mt's bloom misses key -> return nil! */
        uint32_t j_skip_bl;
        e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
        j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
        e_test8_mi(c, X_RDX, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_MT);
        {
          uint32_t j_inmt = e_jcc_rel32(c, MJIT_CC_NE);
          e_test8_mi(c, X_R10, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_EVER_MT);
          uint32_t j_noemt = e_jcc_rel32(c, MJIT_CC_E);
          j_skip_bl = e_jmp_rel32(c);
          e_patch_here(c, j_inmt);
          e_patch_here(c, j_noemt);
        }
        e_mov32_rm(c, X_R11, X_R10, OFS_TAB_BLOOM);
        e_bt32_rr(c, X_R11, X_RAX);
        j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_B);
        e_patch_here(c, j_skip_bl);
        e_test8_mi(c, X_R10, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
        e_cmp8_mi(c, R_DISP, OFS_DISP_MT2_EPOCH, 0);
        j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_NE);
        /* Confirmed absent across self -> mt1 -> (mt2 has no __index): return nil! */
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
        e_ret(c);
        e_patch_here(c, j_ic_mt_hit);
      }
      e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_R8, OFS_TIC_MT_OFS, 1u);
      j_2hop = e_jcc_rel32(c, MJIT_CC_NE);
      /* Fast Path 2a: 1-hop OOP method IC hit (0 push/pop!). */
      e_mov32_rm(c, X_R11, X_R8, OFS_TIC_MT_HMASK);
      e_test32_rr(c, X_R11, X_R11);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp32_rm(c, X_R11, X_R10, OFS_TAB_HMASK);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov32_rm(c, X_R11, X_R8, OFS_TIC_MT_OFS);
      e_add_rm(c, X_R11, X_R10, OFS_TAB_NODE);
      e_cmp_rm(c, X_R9, X_R11, OFS_NODE_KEY);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_R11, X_R11, OFS_NODE_VAL);
      e_cmp_ri(c, X_R11, -1);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R11);
      e_ret(c);

      /* Fast Path 2b: 2-hop OOP method IC hit (e.g. SubClass -> BehaviourNode, 0 push/pop!). */
      e_patch_here(c, j_2hop);
      e_mov32_rm(c, X_R11, X_R10, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R11, X_RAX);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_B);		/* jc => subclass may have override! */
      e_mov_rm(c, X_R10, X_R10, OFS_TAB_MT);
      e_test_rr(c, X_R10, X_R10);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rm(c, X_R11, X_R8, OFS_TIC_MT_HMASK);
      e_test32_rr(c, X_R11, X_R11);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp32_rm(c, X_R11, X_R10, OFS_TAB_HMASK);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov32_rm(c, X_R11, X_R8, OFS_TIC_MT_OFS);
      e_and32_ri(c, X_R11, ~1u);
      e_add_rm(c, X_R11, X_R10, OFS_TAB_NODE);
      e_cmp_rm(c, X_R9, X_R11, OFS_NODE_KEY);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_R11, X_R11, OFS_NODE_VAL);
      e_cmp_ri(c, X_R11, -1);
      j_mo[nmo++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R11);
      e_ret(c);

      /* Fast Path 3: mt == NULL -> nil (0 push/pop!). */
      e_patch_here(c, j_ret_nil);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_ret(c);

      /* Cold Path A: probe t and populate own-field IC on non-nil hit! */
      e_patch_here(c, j_probe_own);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      {
        uint32_t j_sh_pr, j_sh_empty, j_sh_found, j_sh_miss, j_sh_nil;
        e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
        j_sh_pr = e_jcc_rel32(c, MJIT_CC_L);
        e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
        e_and32_rr(c, X_R10, X_RAX);
        e_mul3_reg(c, X_R10);
        e_shl_ri(c, X_R10, 3);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_add_rr(c, X_R10, X_R11);
        {
          uint32_t lp = (uint32_t)c->len;
          e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
          j_p_found = e_jcc_rel32(c, MJIT_CC_E);
          e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
          e_test_rr(c, X_R10, X_R10);
          { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
        }
        j_p_miss = e_jmp_rel32(c);

        /* Shaped table own-field probe + IC population! */
        e_patch_here(c, j_sh_pr);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);		/* r11 = SJShape *sh */
        e_movzx8_rm(c, X_R10, X_R11, OFS_SHAPE_HMASK);		/* r10d = sh->hash_mask */
        e_test32_rr(c, X_R10, X_R10);
        j_sh_empty = e_jcc_rel32(c, MJIT_CC_E);
        e_mov32_rr(c, X_RSI, X_RAX);
        e_and32_rr(c, X_RSI, X_R10);				/* esi = sid & hash_mask */
        e_mov_rm(c, R_KBASE, X_R11, OFS_SHAPE_SLOTHASH);
        e_mov_rm(c, X_R11, X_R11, OFS_SHAPE_KEYS);
        {
          uint32_t lp = (uint32_t)c->len;
          e_movzx8_rm_sib(c, X_R9, R_KBASE, X_RSI, 0, 0);
          e_test32_rr(c, X_R9, X_R9);
          j_sh_miss = e_jcc_rel32(c, MJIT_CC_E);
          e_sub32_ri(c, X_R9, 1);
          e_cmp_rm_sib(c, X_RDX, X_R11, X_R9, 3, 0);
          j_sh_found = e_jcc_rel32(c, MJIT_CC_E);
          e_add32_ri(c, X_RSI, 1);
          e_and32_rr(c, X_RSI, X_R10);
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        }
        e_patch_here(c, j_sh_found);
        e_shl_ri(c, X_R9, 3);					/* r9 = slot * 8 */
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_ARRAY);
        e_mov_rm_sib(c, R_KBASE, X_R11, X_R9, 0, 0);		/* rbp = slots[slot] */
        e_cmp_ri(c, R_KBASE, -1);
        j_sh_nil = e_jcc_rel32(c, MJIT_CC_E);
        e_mov32_mr(c, X_R8, OFS_TIC_OFS, X_R9);
        e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_FREETOP_OFS);
        e_and32_ri(c, X_R11, 0x8000ffffu);
        e_mov32_mr(c, X_R8, OFS_TIC_HMASK, X_R11);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, R_KBASE);
        e_pop(c, R_KBASE);
        e_ret(c);

        e_patch_here(c, j_sh_miss);
        e_patch_here(c, j_sh_nil);
        e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
        e_or_rr(c, X_R9, X_RDX);
        e_mov_ri32(c, X_RSI, 0);
        e_patch_here(c, j_sh_empty);
        j_sh_out = e_jmp_rel32(c);

        e_patch_here(c, j_p_found);
        e_mov_rm(c, R_KBASE, X_R10, OFS_NODE_VAL);
        e_cmp_ri(c, R_KBASE, -1);
        j_p_nil = e_jcc_rel32(c, MJIT_CC_E);
        e_sub_rr(c, X_R10, X_R11);
        e_mov32_mr(c, X_R8, OFS_TIC_OFS, X_R10);
        e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
        e_mov32_mr(c, X_R8, OFS_TIC_HMASK, X_R11);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, R_KBASE);
        e_pop(c, R_KBASE);
        e_ret(c);
      }

      /* Cold Path B: populate 1-hop or 2-hop OOP IC, else delegate to STUB_TGETS! */
      for (k = 0; k < nmo; k++) e_patch_here(c, j_mo[k]);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      e_patch_here(c, j_p_miss);
      e_patch_here(c, j_p_nil);
      e_patch_here(c, j_sh_out);
      e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_MT);		/* rbp = leaf mt1 */
      e_test_rr(c, R_KBASE, R_KBASE);
      j_o1_no = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, R_KBASE, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_o1_noself = e_jcc_rel32(c, MJIT_CC_E);
      /* 1-hop probe on mt1 (R_KBASE): skip hash probe if !SJ_STR_IN_MT && EVER_MT! */
      uint32_t j_o1_notinmt;
      e_test8_mi(c, X_RDX, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_MT);
      {
        uint32_t j_inmt = e_jcc_rel32(c, MJIT_CC_NE);
        e_test8_mi(c, R_KBASE, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_EVER_MT);
        j_o1_notinmt = e_jcc_rel32(c, MJIT_CC_NE);
        e_patch_here(c, j_inmt);
      }
      e_mov32_rm(c, X_R10, R_KBASE, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_o1_bl0 = e_jcc_rel32(c, MJIT_CC_AE);
      e_mov32_rm(c, X_R10, R_KBASE, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_mov_rm(c, X_R11, R_KBASE, OFS_TAB_NODE);
      e_add_rr(c, X_R10, X_R11);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_o1_found = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_o1_miss = e_jmp_rel32(c);

      e_patch_here(c, j_o1_found);
      e_mov_rm(c, X_RSI, X_R10, OFS_NODE_VAL);
      e_cmp_ri(c, X_RSI, -1);
      j_o1_nil = e_jcc_rel32(c, MJIT_CC_E);
      /* Populate 1-hop OOP IC! */
      e_mov_mr(c, X_R8, OFS_TIC_MT, R_KBASE);
      e_sub_rr(c, X_R10, X_R11);
      e_mov32_mr(c, X_R8, OFS_TIC_MT_OFS, X_R10);
      e_mov32_rm(c, X_R11, R_KBASE, OFS_TAB_HMASK);
      e_mov32_mr(c, X_R8, OFS_TIC_MT_HMASK, X_R11);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_RSI);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* 2-hop probe on mt2 = mt1->metatable (stored in X_RSI) */
      e_patch_here(c, j_o1_notinmt);
      e_patch_here(c, j_o1_bl0);
      e_patch_here(c, j_o1_miss);
      e_patch_here(c, j_o1_nil);
      e_mov_rm(c, X_RSI, R_KBASE, OFS_TAB_MT);
      e_test_rr(c, X_RSI, X_RSI);
      j_o2_no = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_RSI, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      j_o2_nomm = e_jcc_rel32(c, MJIT_CC_NE);
      e_test8_mi(c, X_RSI, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_o2_noself = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rm(c, X_R10, X_RSI, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_o2_bl0 = e_jcc_rel32(c, MJIT_CC_AE);
      e_mov32_rm(c, X_R10, X_RSI, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_mov_rm(c, X_R11, X_RSI, OFS_TAB_NODE);
      e_add_rr(c, X_R10, X_R11);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_o2_found = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_o2_miss = e_jmp_rel32(c);

      e_patch_here(c, j_o2_found);
      e_mov_rm(c, X_RAX, X_R10, OFS_NODE_VAL);		/* rax = val (sid no longer needed on hit!) */
      e_cmp_ri(c, X_RAX, -1);
      j_o2_nil = e_jcc_rel32(c, MJIT_CC_E);
      /* Populate 2-hop OOP IC (bit 0 of mt_node_ofs = 1)! */
      e_mov_mr(c, X_R8, OFS_TIC_MT, R_KBASE);
      e_sub_rr(c, X_R10, X_R11);
      e_alu32_ri(c, 1, X_R10, 1);			/* or r10d, 1 (2-hop flag) */
      e_mov32_mr(c, X_R8, OFS_TIC_MT_OFS, X_R10);
      e_mov32_rm(c, X_R11, X_RSI, OFS_TAB_HMASK);
      e_mov32_mr(c, X_R8, OFS_TIC_MT_HMASK, X_R11);
      e_mov32_rr(c, X_R10, X_RDI);
      e_and32_ri(c, X_R10, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_R10, 3, 0, X_RAX);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Direct nil return when mt1 == NULL, mt2 == NULL, or mt2 has no __index (skips STUB_TGETS double-walk!). */
      e_patch_here(c, j_o2_nomm);
      {
        uint32_t j_a2, j_d2;
        e_test8_mi(c, R_KBASE, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        j_a2 = e_jcc_rel32(c, MJIT_CC_NE);
        e_cmp8_mi(c, R_DISP, OFS_DISP_MT2_EPOCH, 0);
        j_d2 = e_jcc_rel32(c, MJIT_CC_NE);
        e_or8_mi(c, X_RSI, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_IS_MT2);
        e_or8_mi(c, R_KBASE, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        e_patch_here(c, j_a2);
        e_patch_here(c, j_d2);
      }
      e_patch_here(c, j_o1_no);
      e_patch_here(c, j_o2_no);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_o2_nil);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);		/* restore eax = sid */
      e_patch_here(c, j_o1_noself);
      e_patch_here(c, j_o2_noself);
      e_patch_here(c, j_o2_bl0);
      e_patch_here(c, j_o2_miss);
      e_mov_ri32(c, X_RSI, 0);				/* restore is_gget = 0 */
      j_tic_to_absent = e_jmp_rel32(c);

      e_patch_here(c, j_nt);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      j_tic_to_notab = e_jmp_rel32(c);
    }

    e_align16(c);
    a->stubs[STUB_TGETS] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_ri32(c, X_RSI, 0);			/* is_gget = 0 */
    j_notab = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);

    e_patch_here(c, j_to_body);
    /* rcx=GCtab*, rdx=GCstr*, edi=ra|(rb<<8)|((pc+1)<<16), esi=is_gget<<16 */
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);	/* eax = key->sid */
    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);			/* r9 = tagged_str */

    /* Bloom test on t: bt r32, r32 masks eax mod 32 cleanly! */
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_bloom0 = e_jcc_rel32(c, MJIT_CC_AE);		/* jnc (CF=0) => absent from t! */

    /* Polymorphic hash probe on t (any hmask, handles collision chains). */
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_tgets_sh = e_jcc_rel32(c, MJIT_CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_found_t = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_miss_t = e_jmp_rel32(c);

    e_patch_here(c, j_found_t);
    e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);
    e_cmp_ri(c, X_R10, -1);
    j_t_nil = e_jcc_rel32(c, MJIT_CC_E);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Absent from t -> check metatable (OOP method lookup + prop-proxy + negative nil!). */
    e_patch_here(c, j_ic_to_absent);
    e_patch_here(c, j_tic_to_absent);
    e_patch_here(c, j_bloom0);
    e_patch_here(c, j_miss_t);
    e_patch_here(c, j_t_nil);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_R8, X_R8);
    j_nomt = e_jcc_rel32(c, MJIT_CC_E);
    e_test8_mi(c, X_R8, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
    j_nomm = e_jcc_rel32(c, MJIT_CC_NE);
    e_test8_mi(c, X_R8, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
    j_selfidx = e_jcc_rel32(c, MJIT_CC_NE);

    /* Tier-1.5 Prop-Proxy pure-x64 fast path (when mt has SJ_TAB_PROP_PROXY_BIT)! */
    e_test8_mi(c, X_R8, OFS_TAB_NOMM, (uint8_t)SJ_TAB_PROP_PROXY_BIT);
    j_noprop = e_jcc_rel32(c, MJIT_CC_E);
    e_test8_mi(c, R_DISP, OFS_DISP_HOOKMASK,
               (uint8_t)(LUA_MASKCALL|LUA_MASKRET|LUA_MASKLINE|LUA_MASKCOUNT));
    j_pp_s1 = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp8_mi(c, R_DISP, OFS_DISP_PROP_OK, 0);
    j_pp_s2 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_rm(c, X_R10, R_DISP, OFS_DISP_PROP_PKEY);
    e_test_rr(c, X_R10, X_R10);
    j_pp_s3 = e_jcc_rel32(c, MJIT_CC_E);
    /* Lookup ptab = rawget(t, pkey) (r10 = pkey, rcx = t). */
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_pp_sh = e_jcc_rel32(c, MJIT_CC_L);
    e_mov32_rm(c, X_R11, X_R10, OFS_STR_SID);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, R_KBASE, X_R11);
    e_mul3_reg(c, R_KBASE);
    e_shl_ri(c, R_KBASE, 3);
    e_add_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R11, X_R10);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R11, R_KBASE, OFS_NODE_KEY);
      j_pp_gotpt = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, R_KBASE, R_KBASE, OFS_NODE_NEXT);
      e_test_rr(c, R_KBASE, R_KBASE);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_pp_nopt = e_jmp_rel32(c);
    e_patch_here(c, j_pp_gotpt);
    e_mov_rm(c, R_KBASE, R_KBASE, OFS_NODE_VAL);
    j_pp_pt_notab = e_check_tp_clear(c, R_KBASE, X_R11, LJ_TTAB);
    e_cmp64_mi32(c, R_KBASE, OFS_TAB_MT, 0);
    j_pp_pt_mt = e_jcc_rel32(c, MJIT_CC_NE);
    /* 2-insn bloom check on ptab[key]! */
    e_mov32_rm(c, X_R10, R_KBASE, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_pp_pt_bl = e_jcc_rel32(c, MJIT_CC_B);		/* jc (CF=1) => property might exist! */
    /* Guard mt has no __metatable key via mt->sj_str_bloom! */
    e_mov_rm(c, X_R10, R_DISP, OFS_DISP_MM_METATABLE);
    e_mov32_rm(c, X_R10, X_R10, OFS_STR_SID);
    e_mov32_rm(c, X_R11, X_R8, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R11, X_R10);
    j_pp_mt_bl = e_jcc_rel32(c, MJIT_CC_B);		/* jc (CF=1) => might have __metatable! */

    /* Self-indexing OOP class (or verified prop-proxy): multi-hop bloom + hash probe on mt chain! */
    e_patch_here(c, j_selfidx);
    e_mov_ri32(c, R_KBASE, 8);			/* Max 8 hops before C IDXLOOP fallback */
    {
      uint32_t lp_mt = (uint32_t)c->len;
      uint32_t j_mt_end, j_mt_nomm, j_mt_depth;
      e_mov32_rm(c, X_R10, X_R8, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_mt_bloom0 = e_jcc_rel32(c, MJIT_CC_AE);

      e_mov32_rm(c, X_R10, X_R8, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_R8, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_found_mt = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_mt_miss = e_jmp_rel32(c);

      e_patch_here(c, j_found_mt);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);
      e_cmp_ri(c, X_R10, -1);
      j_mt_nil = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Walk parent class metatable chain (e.g. SubClass -> BehaviourNode -> nil)! */
      e_patch_here(c, j_mt_bloom0);
      e_patch_here(c, j_mt_miss);
      e_patch_here(c, j_mt_nil);
      e_mov_rm(c, X_R10, X_R8, OFS_TAB_MT);
      e_test_rr(c, X_R10, X_R10);
      j_mt_end = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      j_mt_nomm = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rr(c, X_R8, X_R10);
      e_test8_mi(c, X_R8, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_mt_parent = e_jcc_rel32(c, MJIT_CC_E);
      e_sub32_ri(c, R_KBASE, 1);
      j_mt_depth = e_jcc_rel32(c, MJIT_CC_E);
      { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp_mt); }

      e_patch_here(c, j_mt_nomm);
      {
        uint32_t j_already, j_dirty;
        e_test8_mi(c, X_R8, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        j_already = e_jcc_rel32(c, MJIT_CC_NE);
        e_cmp8_mi(c, R_DISP, OFS_DISP_MT2_EPOCH, 0);
        j_dirty = e_jcc_rel32(c, MJIT_CC_NE);
        e_or8_mi(c, X_R10, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_IS_MT2);
        e_or8_mi(c, X_R8, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        e_patch_here(c, j_already);
        e_patch_here(c, j_dirty);
      }
      e_patch_here(c, j_mt_end);
      e_patch_here(c, j_nomt);
      e_patch_here(c, j_nomm);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Slow path -> mjit_h_tgets(L, BASE, ra|(rb<<8)|(is_gget<<16), key, pc_next). */
      e_patch_here(c, j_mt_depth);
    }
    e_patch_here(c, j_notab);
    e_patch_here(c, j_ic_sh);
    e_patch_here(c, j_tgets_sh);
    e_patch_here(c, j_pp_sh);
    e_patch_here(c, j_tic_to_notab);
    e_patch_here(c, j_noprop);
    e_patch_here(c, j_pp_s1);
    e_patch_here(c, j_pp_s2);
    e_patch_here(c, j_pp_s3);
    e_patch_here(c, j_pp_nopt);
    e_patch_here(c, j_pp_pt_notab);
    e_patch_here(c, j_pp_pt_mt);
    e_patch_here(c, j_pp_pt_bl);
    e_patch_here(c, j_pp_mt_bl);
    e_patch_here(c, j_mt_parent);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);			/* eax = pc_idx + 1 */
    e_compute_pc_ptr(c, R_ARG5, X_RAX);		/* r8 = pc_next */
    e_mov_rr(c, R_ARG4, X_RDX);			/* rcx = key */
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_or32_rr(c, R_ARG3, X_RSI);		/* edx = ra | (rb<<8) | (is_gget<<16) */
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tgets);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_GSET & STUB_TSETS                                                */
  /*   STUB_GSET:  rdx=GCstr*, edi=ra | ((pc+1)<<16)                       */
  /*   STUB_TSETS: rcx=TValue, rdx=GCstr*, edi=ra | (rb<<8) | ((pc+1)<<16) */
  /*   Tier-1.5: Inline overwrite + tombstone reuse + empty/collision      */
  /*   insert for plain, no-__newindex, AND verified prop-proxy tables!    */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_to_body, j_notab, j_bloom0, j_found, j_miss, j_tomb, j_noblack;
    uint32_t j_tsic_to_notab, j_tsic_to_found, j_tsic_to_miss, j_tsic_to_tomb;
    uint32_t j_ts_sh, j_pp_t_sh, j_pp_pt_sh, j_sh_pr_slow;
    uint32_t j_black_ins, j_nomt, j_nonimm, j_noprop;
    uint32_t j_pp_s1, j_pp_s2, j_pp_s3;
    uint32_t j_pp_gotpt, j_pp_nopt, j_pp_pt_notab, j_pp_pt_mt, j_pp_pt_bl;
    uint32_t j_newkey, j_nilnoop, j_hmask0, j_isreg, j_occ_mp, j_key_nonnil;
    uint32_t j_col_notstr, j_col_diffmp, j_col_full;

    e_align16(c);
    a->stubs[STUB_GSET] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RCX, R_BASE, -16);
    e_cleartp(c, X_RCX);
    e_mov_rm(c, X_RCX, X_RCX, OFS_FN_ENV);
    e_mov_ri32(c, X_RSI, 1u << 16);
    e_xor32_rr(c, X_R8, X_R8);			/* no IC ptr when entered via STUB_GSET */
    j_to_body = e_jmp_rel32(c);

    e_align16(c);
    a->stubs[STUB_TSETS_IC] = (uint32_t)(a->used + c->len);
    /* Zero-push per-site monomorphic field write & skeleton tombstone fill IC!
    ** r8=SJMjitIC*, rcx=TValue t, rdx=GCstr*, edi=ra|(rb<<8)|((pc+1)<<16) */
    {
      uint32_t j_nt, j_m1, j_m2, j_m3, j_m4, j_m5, j_ic_tomb, j_ic_blk;
      uint32_t j_p_bl0, j_p_found, j_p_miss;
      uint32_t j_sh_ic_blk, j_sh_tb1, j_sh_tb2, j_shm1;

      j_nt = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_check_prop_env_inval(c, X_RCX, X_RDX);
      e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R9, X_RDX);

      e_mov32_rm(c, X_R10, X_R8, OFS_TIC_HMASK);
      e_test32_rr(c, X_R10, X_R10);
      j_m1 = e_jcc_rel32(c, MJIT_CC_E);
      {
        uint32_t j_sh_ts_ic = e_jcc_rel32(c, MJIT_CC_S);
        e_cmp32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
        j_m2 = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
        e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_m3 = e_jcc_rel32(c, MJIT_CC_NE);
        e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
        j_ic_tomb = e_jcc_rel32(c, MJIT_CC_E);

        /* Existing key overwrite (0 push/pop, 0 sid, 0 bloom, 0 hash!). */
        e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_rm_sib(c, X_R11, R_BASE, X_RAX, 3, 0);
        e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R11);
        e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
        j_ic_blk = e_jcc_rel32(c, MJIT_CC_NE);
        e_ret(c);

        /* Shaped table own-field write IC hit (0 push/pop, 0 hash, 0 key cmp!). */
        e_patch_here(c, j_sh_ts_ic);
        e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_FREETOP_OFS);
        e_and32_ri(c, X_RAX, 0x8000ffffu);
        e_cmp32_rr(c, X_R10, X_RAX);
        {
          uint32_t j_sh_tomb;
          j_shm1 = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
          e_add_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
          e_cmp64_mi32(c, X_R10, 0, -1);
          j_sh_tomb = e_jcc_rel32(c, MJIT_CC_E);
          e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
          e_mov32_rr(c, X_RAX, X_RDI);
          e_and32_ri(c, X_RAX, 0xffu);
          e_mov_rm_sib(c, X_R11, R_BASE, X_RAX, 3, 0);
          e_mov_mr(c, X_R10, 0, X_R11);
          e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
          j_sh_ic_blk = e_jcc_rel32(c, MJIT_CC_NE);
          e_ret(c);

          /* Shaped tombstone fill: non-black && (mt==NULL || no __newindex) -> direct write! */
          e_patch_here(c, j_sh_tomb);
          e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
          j_sh_tb1 = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
          e_test_rr(c, X_R11, X_R11);
          {
            uint32_t j_ok = e_jcc_rel32(c, MJIT_CC_E);
            e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
            j_sh_tb2 = e_jcc_rel32(c, MJIT_CC_E);
            e_patch_here(c, j_ok);
          }
          e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
          e_mov32_rr(c, X_RAX, X_RDI);
          e_and32_ri(c, X_RAX, 0xffu);
          e_mov_rm_sib(c, X_R11, R_BASE, X_RAX, 3, 0);
          e_mov_mr(c, X_R10, 0, X_R11);
          e_ret(c);
        }
      }

      /* Skeleton template tombstone fill (non-black, mt==NULL or no __newindex: 0 push/pop!). */
      e_patch_here(c, j_ic_tomb);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      j_m4 = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R11, X_R11);
      {
        uint32_t j_mt_ok = e_jcc_rel32(c, MJIT_CC_E);
        e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
        j_m5 = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_mt_ok);
      }
      e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_rm_sib(c, X_R11, R_BASE, X_RAX, 3, 0);
      e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R11);
      e_ret(c);

      /* Tombstone already matched in r10, needs black/prop-proxy handling in STUB_TSETS (skip re-hash!). */
      e_patch_here(c, j_m4);
      e_patch_here(c, j_m5);
      e_patch_here(c, j_sh_tb2);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
      j_tsic_to_tomb = e_jmp_rel32(c);

      /* Rare GC-black barrier on IC hit (skip C call for non-GC values: num/bool/nil/lightud!). */
      e_patch_here(c, j_ic_blk);
      e_patch_here(c, j_sh_ic_blk);
      e_sar_ri(c, X_R11, 47);
      e_add32_ri(c, X_R11, 13);
      e_cmp32_ri(c, X_R11, 8);
      {
        uint32_t j_ngc = e_jcc_rel32(c, MJIT_CC_A);
        e_push(c, R_KBASE);
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_RCX);
        e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
        e_call_c(c, (const void *)mjit_h_barriert);
        e_pop(c, R_KBASE);
        e_patch_here(c, j_ngc);
      }
      e_ret(c);

      /* IC miss: probe t, populate *ic (r8) on key hit, delegate write/insert to STUB_TSETS! */
      e_patch_here(c, j_m1);
      e_patch_here(c, j_m2);
      e_patch_here(c, j_m3);
      e_patch_here(c, j_shm1);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_p_bl0 = e_jcc_rel32(c, MJIT_CC_AE);
      {
        uint32_t j_sh_pr, j_sh_empty, j_sh_miss, j_sh_found, j_sh_tomb;
        e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
        j_sh_pr = e_jcc_rel32(c, MJIT_CC_L);
        e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
        e_and32_rr(c, X_R10, X_RAX);
        e_mul3_reg(c, X_R10);
        e_shl_ri(c, X_R10, 3);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_add_rr(c, X_R10, X_R11);
        {
          uint32_t lp = (uint32_t)c->len;
          e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
          j_p_found = e_jcc_rel32(c, MJIT_CC_E);
          e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
          e_test_rr(c, X_R10, X_R10);
          { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
        }
        j_p_miss = e_jmp_rel32(c);

        /* Shaped table write probe + IC population! */
        e_patch_here(c, j_sh_pr);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);		/* r11 = SJShape *sh */
        e_movzx8_rm(c, X_R10, X_R11, OFS_SHAPE_HMASK);
        e_test32_rr(c, X_R10, X_R10);
        j_sh_empty = e_jcc_rel32(c, MJIT_CC_E);
        e_mov32_rr(c, X_RSI, X_RAX);
        e_and32_rr(c, X_RSI, X_R10);
        e_mov_rm(c, R_KBASE, X_R11, OFS_SHAPE_SLOTHASH);
        e_mov_rm(c, X_R11, X_R11, OFS_SHAPE_KEYS);
        {
          uint32_t lp = (uint32_t)c->len;
          e_movzx8_rm_sib(c, X_R9, R_KBASE, X_RSI, 0, 0);
          e_test32_rr(c, X_R9, X_R9);
          j_sh_miss = e_jcc_rel32(c, MJIT_CC_E);
          e_sub32_ri(c, X_R9, 1);
          e_cmp_rm_sib(c, X_RDX, X_R11, X_R9, 3, 0);
          j_sh_found = e_jcc_rel32(c, MJIT_CC_E);
          e_add32_ri(c, X_RSI, 1);
          e_and32_rr(c, X_RSI, X_R10);
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        }
        e_patch_here(c, j_sh_found);
        e_mov_ri32(c, X_RSI, 0);
        e_shl_ri(c, X_R9, 3);
        e_mov32_mr(c, X_R8, OFS_TIC_OFS, X_R9);
        e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_FREETOP_OFS);
        e_and32_ri(c, X_R11, 0x8000ffffu);
        e_mov32_mr(c, X_R8, OFS_TIC_HMASK, X_R11);
        e_mov_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
        e_add_rr(c, X_R10, X_R9);				/* r10 = &slots[slot] */
        e_cmp64_mi32(c, X_R10, 0, -1);
        j_sh_tomb = e_jcc_rel32(c, MJIT_CC_E);
        /* Non-nil shaped slot overwrite: O(1) share with j_tsic_to_found! */
        {
          uint32_t j_to_f = e_jmp_rel32(c);
          e_patch_here(c, j_sh_tomb);
          j_sh_pr_slow = e_jmp_rel32(c);		/* -> j_tsic_to_tomb (r10=&slots[slot], rsi=0!) */
          e_patch_here(c, j_sh_empty);
          e_patch_here(c, j_sh_miss);
          e_mov_ri32(c, X_RSI, 0);
          { uint32_t j_to_m = e_jmp_rel32(c); e_patch_here(c, j_p_found);
            e_mov_rr(c, R_KBASE, X_R10);
            e_sub_rr(c, R_KBASE, X_R11);
            e_mov32_mr(c, X_R8, OFS_TIC_OFS, R_KBASE);
            e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
            e_mov32_mr(c, X_R8, OFS_TIC_HMASK, R_KBASE);
            e_patch_here(c, j_to_f);
            j_tsic_to_found = e_jmp_rel32(c);
            e_patch_here(c, j_to_m);
          }
        }
      }

      e_patch_here(c, j_p_bl0);
      e_patch_here(c, j_p_miss);
      j_tsic_to_miss = e_jmp_rel32(c);

      e_patch_here(c, j_nt);
      e_patch_here(c, j_sh_tb1);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      j_tsic_to_notab = e_jmp_rel32(c);
    }

    e_align16(c);
    a->stubs[STUB_TSETS] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_ri32(c, X_RSI, 0);
    e_mov_ri32(c, X_R8, 0);			/* no IC ptr when entered via STUB_TSETS */
    j_notab = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);

    e_patch_here(c, j_to_body);
    e_check_prop_env_inval(c, X_RCX, X_RDX);
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_bloom0 = e_jcc_rel32(c, MJIT_CC_AE);

    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_ts_sh = e_jcc_rel32(c, MJIT_CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_found = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_miss = e_jmp_rel32(c);

    e_patch_here(c, j_found);
    e_patch_here(c, j_tsic_to_found);
    e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
    j_tomb = e_jcc_rel32(c, MJIT_CC_E);

    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_R8, R_BASE, X_RAX, 3, 0);
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);

    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_noblack = e_jcc_rel32(c, MJIT_CC_E);
    e_sar_ri(c, X_R8, 47);
    e_add32_ri(c, X_R8, 13);
    e_cmp32_ri(c, X_R8, 8);
    {
      uint32_t j_ngc = e_jcc_rel32(c, MJIT_CC_A);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RCX);
      e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
      e_call_c(c, (const void *)mjit_h_barriert);
      e_patch_here(c, j_ngc);
    }
    e_patch_here(c, j_noblack);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Key absent (r10=NULL) or tombstone (r10=Node*): try inline write/insert! */
    e_patch_here(c, j_bloom0);
    e_patch_here(c, j_miss);
    e_patch_here(c, j_tsic_to_miss);
    e_mov_ri32(c, X_R10, 0);			/* r10 = NULL => new key insert */
    e_patch_here(c, j_tomb);
    e_patch_here(c, j_tsic_to_tomb);
    e_patch_here(c, j_sh_pr_slow);
    /* If table is GC-black, delegate to C (handles key + val barriers safely). */
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_black_ins = e_jcc_rel32(c, MJIT_CC_NE);
    /* Check metatable: NULL, nomm(MM_newindex), or verified SJ_TAB_PROP_PROXY_BIT!
    ** Note: preserve X_R8 = SJMjitIC* (or NULL) across prop-proxy lookup for R31A-P3d pkey IC! */
    e_mov_rm(c, X_R9, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_R9, X_R9);
    j_nomt = e_jcc_rel32(c, MJIT_CC_E);
    e_test8_mi(c, X_R9, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
    j_nonimm = e_jcc_rel32(c, MJIT_CC_NE);
    e_test8_mi(c, X_R9, OFS_TAB_NOMM, (uint8_t)SJ_TAB_PROP_PROXY_BIT);
    j_noprop = e_jcc_rel32(c, MJIT_CC_E);
    e_test8_mi(c, R_DISP, OFS_DISP_HOOKMASK,
               (uint8_t)(LUA_MASKCALL|LUA_MASKRET|LUA_MASKLINE|LUA_MASKCOUNT));
    j_pp_s1 = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp8_mi(c, R_DISP, OFS_DISP_PROP_OK, 0);
    j_pp_s2 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_rm(c, X_R9, R_DISP, OFS_DISP_PROP_PKEY);
    e_test_rr(c, X_R9, X_R9);
    j_pp_s3 = e_jcc_rel32(c, MJIT_CC_E);
    /* Lookup ptab = rawget(t, pkey) (r9 = pkey, rcx = t, r8 = ic|0, preserve r10!). */
    {
      uint32_t j_pp_sh_gotval = 0, j_pp_t_sh_m1 = 0, j_pp_t_sh_m2 = 0, j_pp_t_sh_big = 0;
      e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
      j_pp_t_sh = e_jcc_rel32(c, MJIT_CC_L);
      e_mov_ri64(c, X_R11, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R11, X_R9);			/* r11 = tagged pkey */
      /* R31A-P3d: Fast pkey ("_") IC check using unused ic->mt_hmask / ic->mt_node_ofs! */
      {
        uint32_t j_pic_miss1, j_pic_miss2, j_pic_miss3, j_pic_hit, j_noic;
        e_test_rr(c, X_R8, X_R8);
        j_pic_miss1 = e_jcc_rel32(c, MJIT_CC_E);
        e_mov32_rm(c, R_KBASE, X_R8, OFS_TIC_MT_HMASK);
        e_test32_rr(c, R_KBASE, R_KBASE);
        j_pic_miss2 = e_jcc_rel32(c, MJIT_CC_E);
        e_cmp32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
        j_pic_miss3 = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov32_rm(c, R_KBASE, X_R8, OFS_TIC_MT_OFS);
        e_add_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
        e_cmp_rm(c, X_R11, R_KBASE, OFS_NODE_KEY);
        j_pic_hit = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_pic_miss1);
        e_patch_here(c, j_pic_miss2);
        e_patch_here(c, j_pic_miss3);
        /* Slow pkey hash probe on t. */
        e_mov32_rm(c, X_R9, X_R9, OFS_STR_SID);
        e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
        e_and32_rr(c, R_KBASE, X_R9);
        e_mul3_reg(c, R_KBASE);
        e_shl_ri(c, R_KBASE, 3);
        e_add_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
        {
          uint32_t lp = (uint32_t)c->len;
          e_cmp_rm(c, X_R11, R_KBASE, OFS_NODE_KEY);
          j_pp_gotpt = e_jcc_rel32(c, MJIT_CC_E);
          e_mov_rm(c, R_KBASE, R_KBASE, OFS_NODE_NEXT);
          e_test_rr(c, R_KBASE, R_KBASE);
          { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
        }
        j_pp_nopt = e_jmp_rel32(c);
        e_patch_here(c, j_pp_gotpt);
        /* Populate pkey IC if ic != NULL. */
        e_test_rr(c, X_R8, X_R8);
        j_noic = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_mov_rr(c, X_R9, R_KBASE);
        e_sub_rr(c, X_R9, X_R11);
        e_mov32_mr(c, X_R8, OFS_TIC_MT_OFS, X_R9);
        e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_HMASK);
        e_mov32_mr(c, X_R8, OFS_TIC_MT_HMASK, X_R9);
        e_patch_here(c, j_noic);
        e_patch_here(c, j_pic_hit);
      }
      e_mov_rm(c, R_KBASE, R_KBASE, OFS_NODE_VAL);
      j_pp_sh_gotval = e_jmp_rel32(c);

      /* R34A: Shaped table t -> O(1) inline_keys[0..7] lookup for pkey! */
      e_patch_here(c, j_pp_t_sh);
      e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
      e_movzx8_rm(c, X_R11, R_KBASE, OFS_SHAPE_HMASK);
      e_test32_rr(c, X_R11, X_R11);
      j_pp_t_sh_m1 = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rm(c, X_R8, X_R9, OFS_STR_SID);
      e_and32_rr(c, X_R8, X_R11);
      {
        uint32_t lp = (uint32_t)c->len;
        uint32_t j_hit;
        e_mov_rm(c, X_R11, R_KBASE, OFS_SHAPE_SLOTHASH);
        e_movzx8_rm_sib(c, X_R11, X_R11, X_R8, 0, 0);
        e_test32_rr(c, X_R11, X_R11);
        j_pp_t_sh_m2 = e_jcc_rel32(c, MJIT_CC_E);
        e_sub32_ri(c, X_R11, 1);
        e_cmp32_ri(c, X_R11, 8);
        j_pp_t_sh_big = e_jcc_rel32(c, MJIT_CC_AE);
        e_cmp_rm_sib(c, X_R9, R_KBASE, X_R11, 3, OFS_SHAPE_INLINE0);
        j_hit = e_jcc_rel32(c, MJIT_CC_E);
        e_add32_ri(c, X_R8, 1);
        e_movzx8_rm(c, X_R11, R_KBASE, OFS_SHAPE_HMASK);
        e_and32_rr(c, X_R8, X_R11);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        e_patch_here(c, j_hit);
      }
      e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_ARRAY);
      e_mov_rm_sib(c, R_KBASE, R_KBASE, X_R11, 3, 0);
      e_patch_here(c, j_pp_sh_gotval);
      /* Reuse j_pp_t_sh as combined slow-bail jump for shaped pkey miss/slot>=8! */
      {
        uint32_t j_ok = e_jmp_rel32(c);
        e_patch_here(c, j_pp_t_sh_m1);
        e_patch_here(c, j_pp_t_sh_m2);
        e_patch_here(c, j_pp_t_sh_big);
        j_pp_t_sh = e_jmp_rel32(c);
        e_patch_here(c, j_ok);
      }
    }
    j_pp_pt_notab = e_check_tp_clear(c, R_KBASE, X_R11, LJ_TTAB);
    e_cmp64_mi32(c, R_KBASE, OFS_TAB_MT, 0);
    j_pp_pt_mt = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov32_rm(c, X_R11, R_KBASE, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R11, X_RAX);
    {
      /* R31A-P3d + R34A: Inline ptab[key] probe (hash OR shaped) on bloom bit hit! */
      uint32_t j_pp_bl0 = e_jcc_rel32(c, MJIT_CC_AE);	/* jnc => definitely no setter! */
      uint32_t j_pp_h0, j_pp_kfound, j_pp_notfound;
      uint32_t j_pp_pt_sh_empty, j_pp_pt_sh_miss, j_pp_pt_sh_big, j_pp_pt_sh_setter;
      e_cmp32_mi(c, R_KBASE, OFS_TAB_FREETOP_OFS, 0);
      j_pp_pt_sh = e_jcc_rel32(c, MJIT_CC_L);
      e_mov32_rm(c, X_R8, R_KBASE, OFS_TAB_HMASK);
      e_test32_rr(c, X_R8, X_R8);
      j_pp_h0 = e_jcc_rel32(c, MJIT_CC_E);
      e_and32_rr(c, X_R8, X_RAX);
      e_mul3_reg(c, X_R8);
      e_shl_ri(c, X_R8, 3);
      e_add_rm(c, X_R8, R_KBASE, OFS_TAB_NODE);
      e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R9, X_RDX);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R8, OFS_NODE_KEY);
        j_pp_kfound = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R8, X_R8, OFS_NODE_NEXT);
        e_test_rr(c, X_R8, X_R8);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_pp_notfound = e_jmp_rel32(c);		/* bloom FP: absent in ptab! */
      e_patch_here(c, j_pp_kfound);
      e_cmp64_mi32(c, X_R8, OFS_NODE_VAL, -1);	/* tombstone nil => no setter! */
      j_pp_pt_bl = e_jcc_rel32(c, MJIT_CC_NE);	/* real setter exists => C slow path */
      {
        uint32_t j_pp_skip_sh = e_jmp_rel32(c);
        e_patch_here(c, j_pp_pt_sh);
        e_mov_rm(c, X_R9, R_KBASE, OFS_TAB_NODE);
        e_movzx8_rm(c, X_R8, X_R9, OFS_SHAPE_HMASK);
        e_test32_rr(c, X_R8, X_R8);
        j_pp_pt_sh_empty = e_jcc_rel32(c, MJIT_CC_E);
        e_mov32_rr(c, X_R11, X_RAX);
        e_and32_rr(c, X_R11, X_R8);
        {
          uint32_t lp = (uint32_t)c->len;
          uint32_t j_hit;
          e_mov_rm(c, X_R8, X_R9, OFS_SHAPE_SLOTHASH);
          e_movzx8_rm_sib(c, X_R8, X_R8, X_R11, 0, 0);
          e_test32_rr(c, X_R8, X_R8);
          j_pp_pt_sh_miss = e_jcc_rel32(c, MJIT_CC_E);
          e_sub32_ri(c, X_R8, 1);
          e_cmp32_ri(c, X_R8, 8);
          j_pp_pt_sh_big = e_jcc_rel32(c, MJIT_CC_AE);
          e_cmp_rm_sib(c, X_RDX, X_R9, X_R8, 3, OFS_SHAPE_INLINE0);
          j_hit = e_jcc_rel32(c, MJIT_CC_E);
          e_add32_ri(c, X_R11, 1);
          e_movzx8_rm(c, X_R8, X_R9, OFS_SHAPE_HMASK);
          e_and32_rr(c, X_R11, X_R8);
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
          e_patch_here(c, j_hit);
        }
        e_mov_rm(c, X_R9, R_KBASE, OFS_TAB_ARRAY);
        e_cmp64_mi32_sib(c, X_R9, X_R8, 3, 0, -1);
        j_pp_pt_sh_setter = e_jcc_rel32(c, MJIT_CC_NE);
        {
          uint32_t j_pp_sh_ok = e_jmp_rel32(c);
          e_patch_here(c, j_pp_pt_sh_big);
          e_patch_here(c, j_pp_pt_sh_setter);
          j_pp_pt_sh = e_jmp_rel32(c);		/* real setter / slot>=8 -> C slow */
          e_patch_here(c, j_pp_sh_ok);
        }
        e_patch_here(c, j_pp_skip_sh);
      }
      e_patch_here(c, j_pp_bl0);
      e_patch_here(c, j_pp_h0);
      e_patch_here(c, j_pp_notfound);
      e_patch_here(c, j_pp_pt_sh_empty);
      e_patch_here(c, j_pp_pt_sh_miss);
    }

    /* Raw write/insert authorized! Load val into r8. */
    e_patch_here(c, j_nomt);
    e_patch_here(c, j_nonimm);
    e_mov32_rr(c, X_R8, X_RDI);
    e_and32_ri(c, X_R8, 0xffu);
    e_mov_rm_sib(c, X_R8, R_BASE, X_R8, 3, 0);	/* r8 = value to store */
    e_test_rr(c, X_R10, X_R10);
    j_newkey = e_jcc_rel32(c, MJIT_CC_E);
    /* Tombstone reuse: key already present & bloom bit already set! */
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Brand-new string key insert into non-black table! */
    e_patch_here(c, j_newkey);
    e_cmp_ri(c, X_R8, -1);			/* storing nil to missing key = no-op! */
    j_nilnoop = e_jcc_rel32(c, MJIT_CC_E);
    e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
    e_test32_rr(c, X_R11, X_R11);
    j_hmask0 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_rm(c, R_KBASE, R_DISP, OFS_DISP_REGISTRY);
    e_cleartp(c, R_KBASE);
    e_cmp_rr(c, R_KBASE, X_RCX);
    j_isreg = e_jcc_rel32(c, MJIT_CC_E);
    /* Compute mainpos r11 = &t->node[sid & hmask]. */
    e_and32_rr(c, X_R11, X_RAX);
    e_mul3_reg(c, X_R11);
    e_shl_ri(c, X_R11, 3);
    e_add_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
    e_cmp64_mi32(c, X_R11, OFS_NODE_VAL, -1);
    j_occ_mp = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp64_mi32(c, X_R11, OFS_NODE_KEY, -1);
    j_key_nonnil = e_jcc_rel32(c, MJIT_CC_NE);
    /* Empty mainpos slot: write key, val, bloom, nomm=0! */
    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);
    e_mov_mr(c, X_R11, OFS_NODE_KEY, X_R9);
    e_mov_mr(c, X_R11, OFS_NODE_VAL, X_R8);
    e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_BLOOM);
    e_bts32_rr(c, X_R9, X_RAX);
    e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, X_R9);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_patch_here(c, j_nilnoop);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Occupied mainpos: non-evicting same-mainpos string collision fast-path! */
    e_patch_here(c, j_occ_mp);
    e_mov_rm(c, X_R9, X_R11, OFS_NODE_KEY);
    e_mov_rr(c, R_KBASE, X_R9);
    e_sar_ri(c, R_KBASE, 47);
    e_cmp32_ri(c, R_KBASE, (int32_t)LJ_TSTR);
    j_col_notstr = e_jcc_rel32(c, MJIT_CC_NE);
    e_cleartp(c, X_R9);
    e_mov32_rm(c, X_R9, X_R9, OFS_STR_SID);
    e_xor32_rr(c, X_R9, X_RAX);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
    e_test32_rr(c, X_R9, R_KBASE);
    j_col_diffmp = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_FREETOP_OFS);
    e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_test32_rr(c, X_R9, X_R9);
      j_col_full = e_jcc_rel32(c, MJIT_CC_E);
      e_sub32_ri(c, X_R9, (int32_t)sizeof(Node));
      e_cmp64_mi32_sib(c, R_KBASE, X_R9, 0, OFS_NODE_KEY, -1);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_mov32_mr(c, X_RCX, OFS_TAB_FREETOP_OFS, X_R9);
    e_add_rr(c, X_R9, R_KBASE);			/* r9 = freenode */
    e_mov_rm(c, R_KBASE, X_R11, OFS_NODE_NEXT);
    e_mov_mr(c, X_R9, OFS_NODE_NEXT, R_KBASE);
    e_mov_mr(c, X_R11, OFS_NODE_NEXT, X_R9);
    e_mov_ri64(c, R_KBASE, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, R_KBASE, X_RDX);
    e_mov_mr(c, X_R9, OFS_NODE_KEY, R_KBASE);
    e_mov_mr(c, X_R9, OFS_NODE_VAL, X_R8);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_BLOOM);
    e_bts32_rr(c, R_KBASE, X_RAX);
    e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, R_KBASE);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* R31A-P3d: Direct Brent/rehash fast insert for authorized raw string key writes
    ** (skips full mjit_h_tsets re-decode + metatable/prop-proxy re-validation!).
    ** Save val in callee-saved R_KBASE (already pushed on entry) to keep exact CFA = rsp+16! */
    e_patch_here(c, j_hmask0);
    e_patch_here(c, j_key_nonnil);
    e_patch_here(c, j_col_notstr);
    e_patch_here(c, j_col_diffmp);
    e_patch_here(c, j_col_full);
    e_mov_rr(c, R_KBASE, X_R8);			/* callee-saved rbp = TValue val */
    e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, X_RCX);
    e_mov_rr(c, R_ARG3, X_RDX);
    e_call_c(c, (const void *)lj_tab_setstr);
    e_mov_mr(c, X_RAX, 0, R_KBASE);
    e_pop(c, R_KBASE);
    e_ret(c);

    e_patch_here(c, j_notab);
    e_patch_here(c, j_ts_sh);
    e_patch_here(c, j_pp_t_sh);
    e_patch_here(c, j_pp_pt_sh);
    e_patch_here(c, j_tsic_to_notab);
    e_patch_here(c, j_black_ins);
    e_patch_here(c, j_noprop);
    e_patch_here(c, j_pp_s1);
    e_patch_here(c, j_pp_s2);
    e_patch_here(c, j_pp_s3);
    e_patch_here(c, j_pp_nopt);
    e_patch_here(c, j_pp_pt_notab);
    e_patch_here(c, j_pp_pt_mt);
    e_patch_here(c, j_pp_pt_bl);
    e_patch_here(c, j_isreg);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG5, X_RAX);
    e_mov_rr(c, R_ARG4, X_RDX);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_or32_rr(c, R_ARG3, X_RSI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tsets);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TGETV: edi = ins, esi = pc_idx + 1                               */
  /*   Handles BOTH integer array keys AND dynamic string keys natively!  */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_s1, j_not_num, j_s3, j_s4, j_s5, j_s6, j_tgetv_sh;
    uint32_t j_not_str, j_bloom0, j_found, j_miss, j_val_nil, j_has_mt;
    e_align16(c);
    a->stubs[STUB_TGETV] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    /* rb = ins >> 24, rc = (ins >> 16) & 0xff, ra = (ins >> 8) & 0xff */
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 24);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RAX, 3, 0);
    j_s1 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_RDX, R_BASE, X_RAX, 3, 0);
    j_not_num = e_check_num_reg(c, X_RDX, X_R11);
    /* Fast path 1: Integer array lookup. */
    e_movq_xr(c, 0, X_RDX);
    e_cvttsd2si32_rx(c, X_RDX, 0);
    e_cvtsi2sd32_xr(c, 1, X_RDX);
    e_ucomisd_xx(c, 0, 1);
    j_s3 = e_jcc_rel32(c, MJIT_CC_NE);
    e_test32_rr(c, X_RDX, X_RDX);
    j_s4 = e_jcc_rel32(c, MJIT_CC_E);
    e_cmp32_rm(c, X_RDX, X_RCX, OFS_TAB_ASIZE);
    j_s5 = e_jcc_rel32(c, MJIT_CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_R8, X_R8, X_RDX, 3, 0);
    e_cmp_ri(c, X_R8, -1);
    j_s6 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Fast path 2: Dynamic string key lookup (t[name], listeners[event]!). */
    e_patch_here(c, j_not_num);
    /* R11 already holds (int64_t)RDX >> 47 from e_check_num_reg! */
    e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
    j_not_str = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rr(c, X_R9, X_RDX);			/* r9 = tagged LJ_TSTR|GCstr* */
    e_cleartp(c, X_RDX);			/* rdx = GCstr* */
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_bloom0 = e_jcc_rel32(c, MJIT_CC_AE);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_tgetv_sh = e_jcc_rel32(c, MJIT_CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_found = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_miss = e_jmp_rel32(c);

    e_patch_here(c, j_found);
    e_mov_rm(c, X_R8, X_R10, OFS_NODE_VAL);
    e_cmp_ri(c, X_R8, -1);
    j_val_nil = e_jcc_rel32(c, MJIT_CC_E);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* String miss/nil: walk multi-hop self-indexing OOP metatable chain in pure x64! */
    e_patch_here(c, j_bloom0);
    e_patch_here(c, j_miss);
    e_patch_here(c, j_val_nil);
    e_mov_ri32(c, R_KBASE, 8);
    {
      uint32_t lp_mt = (uint32_t)c->len;
      uint32_t j_mt_null, j_mt_nomm, j_mt_depth, j_mt_bl0, j_mt_hit, j_mt_miss, j_mt_nil;
      e_mov_rm(c, X_RCX, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_RCX, X_RCX);
      j_mt_null = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_RCX, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      j_mt_nomm = e_jcc_rel32(c, MJIT_CC_NE);
      e_test8_mi(c, X_RCX, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_has_mt = e_jcc_rel32(c, MJIT_CC_E);
      e_sub32_ri(c, R_KBASE, 1);
      j_mt_depth = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_mt_bl0 = e_jcc_rel32(c, MJIT_CC_AE);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_mt_hit = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_mt_miss = e_jmp_rel32(c);
      e_patch_here(c, j_mt_hit);
      e_mov_rm(c, X_R8, X_R10, OFS_NODE_VAL);
      e_cmp_ri(c, X_R8, -1);
      j_mt_nil = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_shr32_ri(c, X_RAX, 8);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
      e_pop(c, R_KBASE);
      e_ret(c);
      e_patch_here(c, j_mt_bl0);
      e_patch_here(c, j_mt_miss);
      e_patch_here(c, j_mt_nil);
      { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp_mt); }

      e_patch_here(c, j_mt_null);
      e_patch_here(c, j_mt_nomm);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_shr32_ri(c, X_RAX, 8);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_mt_depth);
    }

    /* Fast path 3: Dynamic GC-object key lookup (t[inst], listeners[self]!). */
    e_patch_here(c, j_not_str);
    {
      uint32_t j_gc_s1, j_gc_s2, j_gc_s3, j_gc_empty, j_gc_found, j_gc_nil, j_gc_ret_nil;
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TUDATA);
      j_gc_s1 = e_jcc_rel32(c, MJIT_CC_L);
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
      j_gc_s2 = e_jcc_rel32(c, MJIT_CC_GE);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_test32_rr(c, X_R10, X_R10);
      j_gc_empty = e_jcc_rel32(c, MJIT_CC_E);
      /* Exact hashgcref / hashrot(lo=r9d, hi=eax) matching lj_tab.h */
      e_mov32_rr(c, X_R9, X_RDX);
      e_mov_rr(c, X_RAX, X_RDX);
      e_shr_ri(c, X_RAX, 32);
      e_xor32_rr(c, X_R9, X_RAX);
      e_rol32_ri(c, X_RAX, 14);
      e_sub32_rr(c, X_R9, X_RAX);
      e_rol32_ri(c, X_RAX, 5);
      e_xor32_rr(c, X_RAX, X_R9);
      e_rol32_ri(c, X_R9, 13);
      e_sub32_rr(c, X_RAX, X_R9);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_RDX, X_R10, OFS_NODE_KEY);
        j_gc_found = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_gc_nil = e_jmp_rel32(c);

      e_patch_here(c, j_gc_found);
      e_mov_rm(c, X_R8, X_R10, OFS_NODE_VAL);
      e_cmp_ri(c, X_R8, -1);
      {
        uint32_t j_val_ok = e_jcc_rel32(c, MJIT_CC_NE);
        uint32_t j_go_empty = e_jmp_rel32(c);
        e_patch_here(c, j_val_ok);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_shr32_ri(c, X_RAX, 8);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
        e_pop(c, R_KBASE);
        e_ret(c);
        e_patch_here(c, j_go_empty);
      }

      e_patch_here(c, j_gc_empty);
      e_patch_here(c, j_gc_nil);
      e_mov_rm(c, X_R10, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R10, X_R10);
      j_gc_ret_nil = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      j_gc_s3 = e_jcc_rel32(c, MJIT_CC_E);
      e_patch_here(c, j_gc_ret_nil);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_shr32_ri(c, X_RAX, 8);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_gc_s1);
      e_patch_here(c, j_gc_s2);
      e_patch_here(c, j_gc_s3);
    }

    e_patch_here(c, j_s1);
    e_patch_here(c, j_tgetv_sh);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_patch_here(c, j_s6);
    e_patch_here(c, j_has_mt);
    e_compute_pc_ptr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tget);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TSETV: edi = ins, esi = pc_idx + 1                               */
  /*   Handles integer array overwrite + string overwrite/tombstone/insert*/
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_s1, j_not_num, j_s3, j_s4, j_s5, j_s6, j_noblack, j_tsetv_sh;
    uint32_t j_not_str, j_bloom0, j_found, j_miss, j_tomb, j_noblack2;
    uint32_t j_tv_hasmt, j_tv_black, j_tv_newkey, j_tv_nilnoop, j_tv_hmask0;
    uint32_t j_tv_isreg, j_tv_occ_mp, j_tv_keynn, j_tv_cnotstr, j_tv_cdiffmp, j_tv_cfull;
    e_align16(c);
    a->stubs[STUB_TSETV] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 24);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RAX, 3, 0);
    j_s1 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_RDX, R_BASE, X_RAX, 3, 0);
    j_not_num = e_check_num_reg(c, X_RDX, X_R11);
    /* Fast path 1: Integer array overwrite. */
    e_movq_xr(c, 0, X_RDX);
    e_cvttsd2si32_rx(c, X_RDX, 0);
    e_cvtsi2sd32_xr(c, 1, X_RDX);
    e_ucomisd_xx(c, 0, 1);
    j_s3 = e_jcc_rel32(c, MJIT_CC_NE);
    e_test32_rr(c, X_RDX, X_RDX);
    j_s4 = e_jcc_rel32(c, MJIT_CC_E);
    e_cmp32_rm(c, X_RDX, X_RCX, OFS_TAB_ASIZE);
    j_s5 = e_jcc_rel32(c, MJIT_CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_RAX, X_R8, X_RDX, 3, 0);
    e_cmp_ri(c, X_RAX, -1);
    {
      uint32_t j_arr_nonnil = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R11, X_R11);
      {
        uint32_t j_arr_nomt = e_jcc_rel32(c, MJIT_CC_E);
        e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
        j_s6 = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_arr_nomt);
      }
      e_patch_here(c, j_arr_nonnil);
    }
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_R9, R_BASE, X_RAX, 3, 0);
    e_mov_mr_sib(c, X_R8, X_RDX, 3, 0, X_R9);
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_noblack = e_jcc_rel32(c, MJIT_CC_E);
    e_sar_ri(c, X_R9, 47);
    e_add32_ri(c, X_R9, 13);
    e_cmp32_ri(c, X_R9, 8);
    {
      uint32_t j_ngc = e_jcc_rel32(c, MJIT_CC_A);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RCX);
      e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
      e_call_c(c, (const void *)mjit_h_barriert);
      e_patch_here(c, j_ngc);
    }
    e_patch_here(c, j_noblack);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Fast path 2: Dynamic string key overwrite / tombstone / new-key insert! */
    e_patch_here(c, j_not_num);
    e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
    j_not_str = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rr(c, X_R9, X_RDX);
    e_cleartp(c, X_RDX);
    e_check_prop_env_inval(c, X_RCX, X_RDX);
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_bloom0 = e_jcc_rel32(c, MJIT_CC_AE);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_tsetv_sh = e_jcc_rel32(c, MJIT_CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_found = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_miss = e_jmp_rel32(c);

    e_patch_here(c, j_found);
    e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
    j_tomb = e_jcc_rel32(c, MJIT_CC_E);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_R8, R_BASE, X_RAX, 3, 0);
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_noblack2 = e_jcc_rel32(c, MJIT_CC_E);
    e_sar_ri(c, X_R8, 47);
    e_add32_ri(c, X_R8, 13);
    e_cmp32_ri(c, X_R8, 8);
    {
      uint32_t j_ngc = e_jcc_rel32(c, MJIT_CC_A);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RCX);
      e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
      e_call_c(c, (const void *)mjit_h_barriert);
      e_patch_here(c, j_ngc);
    }
    e_patch_here(c, j_noblack2);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Plain / no-__newindex table inline tombstone reuse & new string key insert! */
    e_patch_here(c, j_bloom0);
    e_patch_here(c, j_miss);
    e_mov_ri32(c, X_R10, 0);
    e_patch_here(c, j_tomb);
    e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_R11, X_R11);
    {
      uint32_t j_tv_nomt = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
      j_tv_hasmt = e_jcc_rel32(c, MJIT_CC_E);
      e_patch_here(c, j_tv_nomt);
    }
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_tv_black = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov32_rr(c, X_R8, X_RDI);
    e_shr32_ri(c, X_R8, 8);
    e_and32_ri(c, X_R8, 0xffu);
    e_mov_rm_sib(c, X_R8, R_BASE, X_R8, 3, 0);
    e_test_rr(c, X_R10, X_R10);
    j_tv_newkey = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    e_patch_here(c, j_tv_newkey);
    e_cmp_ri(c, X_R8, -1);
    j_tv_nilnoop = e_jcc_rel32(c, MJIT_CC_E);
    e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
    e_test32_rr(c, X_R11, X_R11);
    j_tv_hmask0 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov_rm(c, R_KBASE, R_DISP, OFS_DISP_REGISTRY);
    e_cleartp(c, R_KBASE);
    e_cmp_rr(c, R_KBASE, X_RCX);
    j_tv_isreg = e_jcc_rel32(c, MJIT_CC_E);
    e_and32_rr(c, X_R11, X_RAX);
    e_mul3_reg(c, X_R11);
    e_shl_ri(c, X_R11, 3);
    e_add_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
    e_cmp64_mi32(c, X_R11, OFS_NODE_VAL, -1);
    j_tv_occ_mp = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp64_mi32(c, X_R11, OFS_NODE_KEY, -1);
    j_tv_keynn = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_mr(c, X_R11, OFS_NODE_KEY, X_R9);
    e_mov_mr(c, X_R11, OFS_NODE_VAL, X_R8);
    e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_BLOOM);
    e_bts32_rr(c, X_R9, X_RAX);
    e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, X_R9);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_patch_here(c, j_tv_nilnoop);
    e_pop(c, R_KBASE);
    e_ret(c);

    e_patch_here(c, j_tv_occ_mp);
    e_mov_rm(c, X_R10, X_R11, OFS_NODE_KEY);
    e_mov_rr(c, R_KBASE, X_R10);
    e_sar_ri(c, R_KBASE, 47);
    e_cmp32_ri(c, R_KBASE, (int32_t)LJ_TSTR);
    j_tv_cnotstr = e_jcc_rel32(c, MJIT_CC_NE);
    e_cleartp(c, X_R10);
    e_mov32_rm(c, X_R10, X_R10, OFS_STR_SID);
    e_xor32_rr(c, X_R10, X_RAX);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
    e_test32_rr(c, X_R10, R_KBASE);
    j_tv_cdiffmp = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_FREETOP_OFS);
    e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_test32_rr(c, X_R10, X_R10);
      j_tv_cfull = e_jcc_rel32(c, MJIT_CC_E);
      e_sub32_ri(c, X_R10, (int32_t)sizeof(Node));
      e_cmp64_mi32_sib(c, R_KBASE, X_R10, 0, OFS_NODE_KEY, -1);
      { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_mov32_mr(c, X_RCX, OFS_TAB_FREETOP_OFS, X_R10);
    e_add_rr(c, X_R10, R_KBASE);
    e_mov_rm(c, R_KBASE, X_R11, OFS_NODE_NEXT);
    e_mov_mr(c, X_R10, OFS_NODE_NEXT, R_KBASE);
    e_mov_mr(c, X_R11, OFS_NODE_NEXT, X_R10);
    e_mov_mr(c, X_R10, OFS_NODE_KEY, X_R9);
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_BLOOM);
    e_bts32_rr(c, R_KBASE, X_RAX);
    e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, R_KBASE);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Fast path 3: Dynamic GC-object key overwrite / nil-delete / empty-mainpos insert! */
    e_patch_here(c, j_not_str);
    {
      uint32_t j_g_s1, j_g_s2, j_g_h0, j_g_found, j_g_miss, j_g_tomb;
      uint32_t j_g_hasmt, j_g_newkey, j_g_nilnoop, j_g_isreg, j_g_occ, j_g_knn;
      uint32_t j_g_noblack, j_g_bar_tail1, j_g_bar_tail2;
      uint32_t j_g_cns1, j_g_cns2, j_g_cdiffmp, j_g_cfull;
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TUDATA);
      j_g_s1 = e_jcc_rel32(c, MJIT_CC_L);
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
      j_g_s2 = e_jcc_rel32(c, MJIT_CC_GE);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_test32_rr(c, X_R10, X_R10);
      j_g_h0 = e_jcc_rel32(c, MJIT_CC_E);
      /* Exact hashgcref / hashrot(lo=r9d, hi=eax) */
      e_mov32_rr(c, X_R9, X_RDX);
      e_mov_rr(c, X_RAX, X_RDX);
      e_shr_ri(c, X_RAX, 32);
      e_xor32_rr(c, X_R9, X_RAX);
      e_rol32_ri(c, X_RAX, 14);
      e_sub32_rr(c, X_R9, X_RAX);
      e_rol32_ri(c, X_RAX, 5);
      e_xor32_rr(c, X_RAX, X_R9);
      e_rol32_ri(c, X_R9, 13);
      e_sub32_rr(c, X_RAX, X_R9);			/* eax = hash */
      e_mov_rr(c, X_R9, X_RDX);				/* r9 = tagged key */
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      e_mov_rr(c, X_R11, X_R10);			/* r11 = mainpos */
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_g_found = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_g_miss = e_jmp_rel32(c);

      /* Existing key overwrite (e.g. listeners[self] = nil in RemoveAllEventCallbacks!). */
      e_patch_here(c, j_g_found);
      e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
      j_g_tomb = e_jcc_rel32(c, MJIT_CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_shr32_ri(c, X_RAX, 8);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_rm_sib(c, X_R8, R_BASE, X_RAX, 3, 0);
      e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      j_g_noblack = e_jcc_rel32(c, MJIT_CC_E);
      e_sar_ri(c, X_R8, 47);
      e_add32_ri(c, X_R8, 13);
      e_cmp32_ri(c, X_R8, 8);
      {
        uint32_t j_nb = e_jcc_rel32(c, MJIT_CC_A);
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_RCX);
        e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
        e_call_c(c, (const void *)mjit_h_barriert);
        e_patch_here(c, j_nb);
      }
      e_patch_here(c, j_g_noblack);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Tombstone reuse, empty-mainpos, or collision-chain GC-key insert (with black barrier!). */
      e_patch_here(c, j_g_miss);
      e_mov_ri32(c, X_R10, 0);
      e_patch_here(c, j_g_tomb);
      e_mov_rm(c, X_RDX, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_RDX, X_RDX);
      {
        uint32_t j_nm = e_jcc_rel32(c, MJIT_CC_E);
        e_test8_mi(c, X_RDX, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
        j_g_hasmt = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_nm);
      }
      e_mov32_rr(c, X_R8, X_RDI);
      e_shr32_ri(c, X_R8, 8);
      e_and32_ri(c, X_R8, 0xffu);
      e_mov_rm_sib(c, X_R8, R_BASE, X_R8, 3, 0);
      e_test_rr(c, X_R10, X_R10);
      j_g_newkey = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
      e_cmp_ri(c, X_R8, -1);
      j_g_bar_tail1 = e_jcc_rel32(c, MJIT_CC_NE);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_g_newkey);
      e_cmp_ri(c, X_R8, -1);
      j_g_nilnoop = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, R_KBASE, R_DISP, OFS_DISP_REGISTRY);
      e_cleartp(c, R_KBASE);
      e_cmp_rr(c, R_KBASE, X_RCX);
      j_g_isreg = e_jcc_rel32(c, MJIT_CC_E);
      /* r11 still holds mainpos, eax holds hashgcref(key), r9 holds tagged key! */
      e_cmp64_mi32(c, X_R11, OFS_NODE_VAL, -1);
      j_g_occ = e_jcc_rel32(c, MJIT_CC_NE);
      e_cmp64_mi32(c, X_R11, OFS_NODE_KEY, -1);
      j_g_knn = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_mr(c, X_R11, OFS_NODE_KEY, X_R9);
      e_mov_mr(c, X_R11, OFS_NODE_VAL, X_R8);
      j_g_bar_tail2 = e_jmp_rel32(c);

      /* R30A-P4.2: GC-key collision-chain insert when occupant shares mainpos! */
      e_patch_here(c, j_g_occ);
      e_mov_rm(c, X_R10, X_R11, OFS_NODE_KEY);
      e_mov_rr(c, R_KBASE, X_R10);
      e_sar_ri(c, R_KBASE, 47);
      e_cmp32_ri(c, R_KBASE, (int32_t)LJ_TUDATA);
      j_g_cns1 = e_jcc_rel32(c, MJIT_CC_L);
      e_cmp32_ri(c, R_KBASE, (int32_t)LJ_TSTR);
      j_g_cns2 = e_jcc_rel32(c, MJIT_CC_GE);
      /* hashgcref(occ_key) -> edx */
      e_mov_rr(c, X_RDX, X_R10);
      e_shr_ri(c, X_RDX, 32);
      e_mov32_rr(c, X_R10, X_R10);
      e_xor32_rr(c, X_R10, X_RDX);
      e_rol32_ri(c, X_RDX, 14);
      e_sub32_rr(c, X_R10, X_RDX);
      e_rol32_ri(c, X_RDX, 5);
      e_xor32_rr(c, X_RDX, X_R10);
      e_rol32_ri(c, X_R10, 13);
      e_sub32_rr(c, X_RDX, X_R10);
      e_xor32_rr(c, X_RDX, X_RAX);
      e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
      e_test32_rr(c, X_RDX, R_KBASE);
      j_g_cdiffmp = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_FREETOP_OFS);
      e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_test32_rr(c, X_R10, X_R10);
        j_g_cfull = e_jcc_rel32(c, MJIT_CC_E);
        e_sub32_ri(c, X_R10, (int32_t)sizeof(Node));
        e_cmp64_mi32_sib(c, R_KBASE, X_R10, 0, OFS_NODE_KEY, -1);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      e_mov32_mr(c, X_RCX, OFS_TAB_FREETOP_OFS, X_R10);
      e_add_rr(c, X_R10, R_KBASE);
      e_mov_rm(c, R_KBASE, X_R11, OFS_NODE_NEXT);
      e_mov_mr(c, X_R10, OFS_NODE_NEXT, R_KBASE);
      e_mov_mr(c, X_R11, OFS_NODE_NEXT, X_R10);
      e_mov_mr(c, X_R10, OFS_NODE_KEY, X_R9);
      e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);

      e_patch_here(c, j_g_bar_tail1);
      e_patch_here(c, j_g_bar_tail2);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      {
        uint32_t j_nb = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_RCX);
        e_call_c(c, (const void *)mjit_h_anybarriert);
        e_patch_here(c, j_nb);
      }
      e_patch_here(c, j_g_nilnoop);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_g_s1);
      e_patch_here(c, j_g_s2);
      e_patch_here(c, j_g_h0);
      e_patch_here(c, j_g_hasmt);
      e_patch_here(c, j_g_isreg);
      e_patch_here(c, j_g_knn);
      e_patch_here(c, j_g_cns1);
      e_patch_here(c, j_g_cns2);
      e_patch_here(c, j_g_cdiffmp);
      e_patch_here(c, j_g_cfull);
    }

    e_patch_here(c, j_s1);
    e_patch_here(c, j_tsetv_sh);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_patch_here(c, j_s6);
    e_patch_here(c, j_tv_hasmt);
    e_patch_here(c, j_tv_black);
    e_patch_here(c, j_tv_hmask0);
    e_patch_here(c, j_tv_isreg);
    e_patch_here(c, j_tv_keynn);
    e_patch_here(c, j_tv_cnotstr);
    e_patch_here(c, j_tv_cdiffmp);
    e_patch_here(c, j_tv_cfull);
    e_compute_pc_ptr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tset);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TGETB: edi = ins, esi = pc_idx + 1 (zero-push fast path!)        */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_s1, j_s2, j_s3, j_s4, j_s5;
    e_align16(c);
    a->stubs[STUB_TGETB] = (uint32_t)(a->used + c->len);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 24);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RAX, 3, 0);
    j_s1 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_shr32_ri(c, X_RDX, 16);
    e_and32_ri(c, X_RDX, 0xffu);
    e_test32_rr(c, X_RDX, X_RDX);
    j_s2 = e_jcc_rel32(c, MJIT_CC_E);
    e_cmp32_rm(c, X_RDX, X_RCX, OFS_TAB_ASIZE);
    j_s3 = e_jcc_rel32(c, MJIT_CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_R8, X_R8, X_RDX, 3, 0);
    e_cmp_ri(c, X_R8, -1);
    {
      uint32_t j_hit = e_jcc_rel32(c, MJIT_CC_NE);
      /* Nil slot in array: return nil directly if no __index metamethod! */
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R11, X_R11);
      {
        uint32_t j_nomt = e_jcc_rel32(c, MJIT_CC_E);
        e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
        j_s4 = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_nomt);
      }
      e_patch_here(c, j_hit);
    }
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
    e_ret(c);

    /* Out of array bounds: if hmask == 0 and no __index, return nil directly! */
    e_patch_here(c, j_s3);
    e_cmp32_mi(c, X_RCX, OFS_TAB_HMASK, 0);
    j_s5 = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_R11, X_R11);
    {
      uint32_t j_nomt2 = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      {
        uint32_t j_hasmm2 = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_nomt2);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_shr32_ri(c, X_RAX, 8);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
        e_ret(c);
        e_patch_here(c, j_hasmm2);
      }
    }

    e_patch_here(c, j_s1);
    e_patch_here(c, j_s2);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_push(c, R_KBASE);
    e_compute_pc_ptr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tget);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TSETB: edi = ins, esi = pc_idx + 1 (zero-push + nil-slot write!) */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_s1, j_s2, j_s3, j_s4, j_black;
    e_align16(c);
    a->stubs[STUB_TSETB] = (uint32_t)(a->used + c->len);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 24);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RAX, 3, 0);
    j_s1 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_shr32_ri(c, X_RDX, 16);
    e_and32_ri(c, X_RDX, 0xffu);
    e_test32_rr(c, X_RDX, X_RDX);
    j_s2 = e_jcc_rel32(c, MJIT_CC_E);
    e_cmp32_rm(c, X_RDX, X_RCX, OFS_TAB_ASIZE);
    j_s3 = e_jcc_rel32(c, MJIT_CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_RAX, X_R8, X_RDX, 3, 0);
    e_cmp_ri(c, X_RAX, -1);
    {
      uint32_t j_nonnil = e_jcc_rel32(c, MJIT_CC_NE);
      /* Nil slot in array (e.g. `{ nil, v }` in class.lua!): safe iff no __newindex! */
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R11, X_R11);
      {
        uint32_t j_nomt = e_jcc_rel32(c, MJIT_CC_E);
        e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
        j_s4 = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_nomt);
      }
      e_patch_here(c, j_nonnil);
    }
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_R9, R_BASE, X_RAX, 3, 0);
    e_mov_mr_sib(c, X_R8, X_RDX, 3, 0, X_R9);
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_black = e_jcc_rel32(c, MJIT_CC_NE);
    e_ret(c);

    e_patch_here(c, j_black);
    e_sar_ri(c, X_R9, 47);
    e_add32_ri(c, X_R9, 13);
    e_cmp32_ri(c, X_R9, 8);
    {
      uint32_t j_ngc = e_jcc_rel32(c, MJIT_CC_A);
      e_push(c, R_KBASE);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RCX);
      e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
      e_call_c(c, (const void *)mjit_h_barriert);
      e_pop(c, R_KBASE);
      e_patch_here(c, j_ngc);
    }
    e_ret(c);

    e_patch_here(c, j_s1);
    e_patch_here(c, j_s2);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_push(c, R_KBASE);
    e_compute_pc_ptr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tset);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_ARITH / STUB_BITOP / STUB_CAT: edi = ins, esi = pc_idx + 1       */
  /* -------------------------------------------------------------------- */
  e_align16(c);
  a->stubs[STUB_ARITH] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_compute_pc_ptr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_arith);
  e_stub_ret_osr(c);

  e_align16(c);
  a->stubs[STUB_BITOP] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_compute_pc_ptr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_bitop);
  e_stub_ret_reload(c);

  e_align16(c);
  a->stubs[STUB_CAT] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_compute_pc_ptr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_cat);
  e_stub_ret_osr(c);

  /* STUB_LEN_SLOW: edi = ra | (rd<<8) | ((pc+1)<<16) */
  e_align16(c);
  a->stubs[STUB_LEN_SLOW] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_mov32_rr(c, X_RAX, X_RDI);
  e_shr32_ri(c, X_RAX, 16);
  e_compute_pc_ptr(c, R_ARG5, X_RAX);
  e_mov32_rr(c, R_ARG4, X_RDI);
  e_shr32_ri(c, R_ARG4, 8);
  e_and32_ri(c, R_ARG4, 0xffu);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_and32_ri(c, R_ARG3, 0xffu);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_len);
  e_stub_ret_osr(c);

