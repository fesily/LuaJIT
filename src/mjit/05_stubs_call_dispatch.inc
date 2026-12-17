  /* -------------------------------------------------------------------- */
  /* STUB_CALLM / STUB_CALL / STUB_CALL_IC / STUB_ITERC                   */
  /*   STUB_CALLM:   edi = ra | (nres1<<8) | ((pc+1)<<16), esi = extra    */
  /*   STUB_CALL:    edi = ra | (nres1<<8) | ((pc+1)<<16), esi = nargs1   */
  /*   STUB_CALL_IC: same + r8 = SJMjitCallIC *ic                         */
  /*   Pure-x64 fast paths: 8 FF_* builtins, Direct-Bridge IC,            */
  /*   LJ_TTAB.__call metamethod, and fixed-arg + PROTO_VARARG Lua calls! */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_not_fn, j_ff_lua, j_ff_c;
    uint32_t j_chk_ipairs, j_chk_type, j_chk_getmt, j_chk_setmt, j_chk_rawget, j_chk_rawset, j_chk_tins;
    uint32_t j_slow[192];
    uint32_t j_dc_bail[24];
    int nslow = 0, nbail = 0;

    /* STUB_CALLM: write genuine FRAME_LUA pc_next, compute nargs1 = extra + multres, fall into STUB_CALL! */
    e_align16(c);
    a->stubs[STUB_CALLM] = (uint32_t)(a->used + c->len);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, X_RCX, X_RAX);			/* rcx = pc_next (FRAME_LUA) */
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);			/* edx = ra */
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 8, X_RCX);	/* BASE[ra+1] = pc_next */
    e_mov_rm(c, X_R10, R_L, OFS_L_CFRAME);
    e_alu64_ri(c, 4, X_R10, (int32_t)CFRAME_RAWMASK);
    e_mov32_rm(c, X_RAX, X_R10, CFRAME_OFS_MULTRES);
    e_add32_rr(c, X_RSI, X_RAX);			/* esi = extra + cframe_multres_n(cf) */

    e_align16(c);
    a->stubs[STUB_CALL] = (uint32_t)(a->used + c->len);
    e_xor32_rr(c, X_R8, X_R8);
    a->stubs[STUB_CALL_IC] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rr(c, R_KBASE, X_R8);			/* R_KBASE = SJMjitCallIC *ic (or NULL) */

    /* Lua 5.1 call-frame budget check (read-only zero-write fast path when stacksize < 32768). */
    {
      uint32_t j_no_guard;
      e_test32_mi(c, R_L, OFS_L_STACKSIZE, -32768);
      j_no_guard = e_branch8(c, MJIT_CC_E);
      e_sub32_mi(c, R_L, OFS_L_CALL_BUDGET, 1);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_S);
      e_patch8_here(c, j_no_guard);
    }

    /* r8d = ra, r9 = [BASE + ra*8] (callee TValue) */
    e_mov32_rr(c, X_R8, X_RDI);
    e_and32_ri(c, X_R8, 0xffu);
    e_mov_rm_sib(c, X_R9, R_BASE, X_R8, 3, 0);
    j_not_fn = e_check_tp_clear(c, X_R9, X_R11, LJ_TFUNC);
    e_movzx8_rm(c, X_RAX, X_R9, OFS_FN_FFID);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_LUA);
    j_ff_lua = e_jcc_rel32(c, MJIT_CC_E);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_C);
    j_ff_c = e_jcc_rel32(c, MJIT_CC_E);

    /* r10d = nres1 = (edi >> 8) & 0xff */
    e_mov32_rr(c, X_R10, X_RDI);
    e_shr32_ri(c, X_R10, 8);
    e_and32_ri(c, X_R10, 0xffu);

    /* ---- 1. FF_pairs(t) -> next, t, nil (nargs1 >= 2, nres1 == 4) ---- */
    e_cmp32_ri(c, X_RAX, (int32_t)FF_pairs);
    j_chk_ipairs = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp32_ri(c, X_RSI, 2);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
    e_cmp32_ri(c, X_R10, 4);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);	/* args[0] */
    e_mov_rr(c, X_R11, X_RCX);
    e_sar_ri(c, X_R11, 47);
    e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm(c, X_RDX, X_R9, OFS_CFN_UPVALUE0);		/* raw GCRef next */
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TFUNC << 47);
    e_or_rr(c, X_RDX, X_R11);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RDX);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 8, X_RCX);
    e_mov64_mi32_sib(c, R_BASE, X_R8, 3, 16, -1);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 2. FF_ipairs(t) -> ipairs_aux, t, 0.0 (nargs1 >= 2, nres1 == 4) ---- */
    e_patch_here(c, j_chk_ipairs);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_ipairs);
    j_chk_type = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp32_ri(c, X_RSI, 2);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
    e_cmp32_ri(c, X_R10, 4);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    e_mov_rr(c, X_R11, X_RCX);
    e_sar_ri(c, X_R11, 47);
    e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm(c, X_RDX, X_R9, OFS_CFN_UPVALUE0);
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TFUNC << 47);
    e_or_rr(c, X_RDX, X_R11);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RDX);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 8, X_RCX);
    e_mov64_mi32_sib(c, R_BASE, X_R8, 3, 16, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 3. FF_type(x) -> str (nargs1 >= 2, nres1 == 2) ---- */
    e_patch_here(c, j_chk_type);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_type);
    j_chk_getmt = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp32_ri(c, X_RSI, 2);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
    e_cmp32_ri(c, X_R10, 2);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    e_sar_ri(c, X_RCX, 47);
    e_cmp32_ri(c, X_RCX, (int32_t)LJ_TISNUM);
    {
      uint32_t j_nonum = e_jcc_rel32(c, MJIT_CC_AE);
      e_mov_ri32(c, X_RCX, LJ_TISNUM);
      e_patch_here(c, j_nonum);
    }
    e_not32_r(c, X_RCX);				/* rcx = ~it (0..13) */
    e_mov_rm_sib(c, X_RDX, X_R9, X_RCX, 3, OFS_CFN_UPVALUE0);
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_RDX, X_R11);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RDX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 4. FF_getmetatable(t) -> mt or nil (plain table, bloom-verified no __metatable) ---- */
    e_patch_here(c, j_chk_getmt);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_getmetatable);
    j_chk_setmt = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp32_ri(c, X_RSI, 2);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
    e_cmp32_ri(c, X_R10, 2);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov_rm(c, X_RCX, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_RCX, X_RCX);
    {
      uint32_t j_has_mt = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov64_mi32_sib(c, R_BASE, X_R8, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);
      e_patch_here(c, j_has_mt);
    }
    e_mov_rm(c, X_RDX, R_DISP, OFS_DISP_MM_METATABLE);
    e_mov32_rm(c, X_RDX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R11, X_RDX);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);		/* CF=1 -> might have __metatable */
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RCX, X_R11);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RCX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 5. FF_setmetatable(t, mt) (oldmt==NULL, mt==table, non-black or non-white) ---- */
    e_patch_here(c, j_chk_setmt);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_setmetatable);
    j_chk_rawget = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp32_ri(c, X_RSI, 3);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
    e_cmp32_ri(c, X_R10, 1);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);		/* nres1 == 0 (multret) -> slow */
    e_cmp32_ri(c, X_R10, 2);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);		/* nres1 > 2 -> slow */
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    e_mov_rr(c, X_R9, X_RCX);				/* r9 = tagged t */
    j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_cmp64_mi32(c, X_RCX, OFS_TAB_MT, 0);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);		/* old mt exists -> slow */
    e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 24);
    j_slow[nslow++] = e_check_tp_clear(c, X_RDX, X_R11, LJ_TTAB);
    e_test8_mi(c, X_RDX, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_EVER_MT);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    {
      uint32_t j_notsh = e_jcc_rel32(c, MJIT_CC_GE);
      e_test8_mi(c, X_RDX, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NO_WEAK_MT);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
      e_patch_here(c, j_notsh);
    }
    e_test8_mi(c, X_RCX, OFS_TAB_FBSLOT + 1, (uint8_t)(SJ_TAB_UNMARKED_OOP >> 8));
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);		/* unmarked OOP keys -> slow */
    /* If isblack(t) && iswhite(nmt), defer to C barrier before writing! */
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    {
      uint32_t j_nobar = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_RDX, OFS_TAB_MARKED, (uint8_t)LJ_GC_WHITES);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_patch_here(c, j_nobar);
    }
    e_mov_mr(c, X_RCX, OFS_TAB_MT, X_RDX);
    e_cmp32_ri(c, X_R10, 2);
    {
      uint32_t j_nores = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_R9);
      e_patch_here(c, j_nores);
    }
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 6. FF_rawget(t, str_key) (nargs1 >= 3, nres1 == 2) ---- */
    e_patch_here(c, j_chk_rawget);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_rawget);
    j_chk_rawset = e_jcc_rel32(c, MJIT_CC_NE);
    e_cmp32_ri(c, X_RSI, 3);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
    e_cmp32_ri(c, X_R10, 2);
    j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 24);
    e_mov_rr(c, X_R9, X_RDX);				/* r9 = tagged LJ_TSTR|GCstr* */
    j_slow[nslow++] = e_check_tp_clear(c, X_RDX, X_R11, LJ_TSTR);
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    {
      uint32_t j_bloom0 = e_jcc_rel32(c, MJIT_CC_AE);
      uint32_t j_found, j_rg_sh, j_rg_sh_nil1, j_rg_sh_nil2, j_rg_sh_hit;
      e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
      j_rg_sh = e_jcc_rel32(c, MJIT_CC_L);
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
      {
        uint32_t j_nil = e_jmp_rel32(c);
        /* R34A: Shaped rawget(t, str_key) — 0 C calls! */
        e_patch_here(c, j_rg_sh);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_movzx8_rm(c, X_R10, X_R11, OFS_SHAPE_HMASK);
        e_test32_rr(c, X_R10, X_R10);
        j_rg_sh_nil1 = e_jcc_rel32(c, MJIT_CC_E);
        e_and32_rr(c, X_RAX, X_R10);
        e_mov_rm(c, R_KBASE, X_R11, OFS_SHAPE_SLOTHASH);
        e_mov_rm(c, X_R11, X_R11, OFS_SHAPE_KEYS);
        {
          uint32_t lp = (uint32_t)c->len;
          e_movzx8_rm_sib(c, X_R9, R_KBASE, X_RAX, 0, 0);
          e_test32_rr(c, X_R9, X_R9);
          j_rg_sh_nil2 = e_jcc_rel32(c, MJIT_CC_E);
          e_sub32_ri(c, X_R9, 1);
          e_cmp_rm_sib(c, X_RDX, X_R11, X_R9, 3, 0);
          j_rg_sh_hit = e_jcc_rel32(c, MJIT_CC_E);
          e_add32_ri(c, X_RAX, 1);
          e_and32_rr(c, X_RAX, X_R10);
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        }
        e_patch_here(c, j_rg_sh_hit);
        e_mov_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
        e_mov_rm_sib(c, X_RAX, X_R10, X_R9, 3, 0);
        e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RAX);
        e_pop(c, R_KBASE);
        e_ret(c);
        e_patch_here(c, j_nil);
      }
      e_patch_here(c, j_bloom0);
      e_patch_here(c, j_rg_sh_nil1);
      e_patch_here(c, j_rg_sh_nil2);
      e_mov64_mi32_sib(c, R_BASE, X_R8, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);
      e_patch_here(c, j_found);
      e_mov_rm(c, X_RAX, X_R10, OFS_NODE_VAL);
      e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RAX);
      e_pop(c, R_KBASE);
      e_ret(c);
    }

    /* ---- 6b. FF_rawset(t, str_key, val) (nargs1 >= 4, nres1 == 1 || 2; R_KBASE preserved!) ---- */
    e_patch_here(c, j_chk_rawset);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_rawset);
    j_chk_tins = e_jcc_rel32(c, MJIT_CC_NE);
    {
      uint32_t j_rs_bl0, j_rs_found, j_rs_miss, j_rs_ret1, j_rs_ret2;
      uint32_t j_rs_sh, j_rs_sh_hit;
      e_cmp32_ri(c, X_RSI, 4);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
      e_cmp32_ri(c, X_R10, 1);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
      e_cmp32_ri(c, X_R10, 2);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
      e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);		/* rcx = tagged t */
      j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 24);		/* rdx = tagged k */
      e_mov_rr(c, X_R9, X_RDX);					/* r9 = tagged LJ_TSTR|GCstr* */
      j_slow[nslow++] = e_check_tp_clear(c, X_RDX, X_R11, LJ_TSTR);
      e_check_prop_env_inval(c, X_RCX, X_RDX);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);			/* eax = sid */
      e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R11, X_RAX);
      j_rs_bl0 = e_jcc_rel32(c, MJIT_CC_AE);
      e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
      j_rs_sh = e_jcc_rel32(c, MJIT_CC_L);
      e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
      e_and32_rr(c, X_R11, X_RAX);
      e_mul3_reg(c, X_R11);
      e_shl_ri(c, X_R11, 3);
      e_add_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R11, OFS_NODE_KEY);
        j_rs_found = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R11, X_R11, OFS_NODE_NEXT);
        e_test_rr(c, X_R11, X_R11);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_rs_miss = e_jmp_rel32(c);

      /* R34A: Shaped rawset(t, str_key, val) for existing slots (preserves R_KBASE/RSI/RDI!) */
      e_patch_here(c, j_rs_sh);
      e_mov_rm(c, X_R9, X_RCX, OFS_TAB_NODE);
      e_movzx8_rm(c, X_R11, X_R9, OFS_SHAPE_HMASK);
      e_test32_rr(c, X_R11, X_R11);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
      e_and32_rr(c, X_RAX, X_R11);
      {
        uint32_t lp = (uint32_t)c->len;
        e_mov_rm(c, X_R11, X_R9, OFS_SHAPE_SLOTHASH);
        e_movzx8_rm_sib(c, X_R11, X_R11, X_RAX, 0, 0);
        e_test32_rr(c, X_R11, X_R11);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
        e_sub32_ri(c, X_R11, 1);
        e_cmp32_ri(c, X_R11, 8);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_AE);
        e_cmp_rm_sib(c, X_RDX, X_R9, X_R11, 3, OFS_SHAPE_INLINE0);
        j_rs_sh_hit = e_jcc_rel32(c, MJIT_CC_E);
        e_add32_ri(c, X_RAX, 1);
        e_movzx8_rm(c, X_R11, X_R9, OFS_SHAPE_HMASK);
        e_and32_rr(c, X_RAX, X_R11);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
      }
      e_patch_here(c, j_rs_sh_hit);
      e_mov_rm(c, X_R9, X_RCX, OFS_TAB_ARRAY);
      e_lea_sib(c, X_R11, X_R9, X_R11, 3, 0);		/* r11 = &slots[slot] (OFS_NODE_VAL == 0) */

      /* Existing key or tombstone overwrite! */
      e_patch_here(c, j_rs_found);
      e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 32);		/* rdx = val (arg3) */
      e_mov_mr(c, X_R11, OFS_NODE_VAL, X_RDX);
      e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      j_rs_ret1 = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp_ri(c, X_RDX, -1);
      {
        uint32_t j_ngc = e_jcc_rel32(c, MJIT_CC_E);
        e_push(c, X_R8);
        e_push(c, X_R10);
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_RCX);
        e_call_c(c, (const void *)mjit_h_anybarriert);
        e_pop(c, X_R10);
        e_pop(c, X_R8);
        e_patch_here(c, j_ngc);
      }
      j_rs_ret2 = e_jmp_rel32(c);

      /* Miss: empty-mainpos new-key insert on non-black, non-registry, hmask != 0 table. */
      e_patch_here(c, j_rs_bl0);
      e_patch_here(c, j_rs_miss);
      e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 32);		/* rdx = val */
      e_cmp_ri(c, X_RDX, -1);
      {
        uint32_t j_rs_nil = e_jcc_rel32(c, MJIT_CC_E);
        e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
        e_test32_rr(c, X_R11, X_R11);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R9, R_DISP, OFS_DISP_REGISTRY);
        e_cleartp(c, X_R9);
        e_cmp_rr(c, X_R9, X_RCX);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm_sib(c, X_R9, R_BASE, X_R8, 3, 24);		/* reload tagged k */
        e_and32_rr(c, X_R11, X_RAX);
        e_mul3_reg(c, X_R11);
        e_shl_ri(c, X_R11, 3);
        e_add_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_cmp64_mi32(c, X_R11, OFS_NODE_VAL, -1);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_cmp64_mi32(c, X_R11, OFS_NODE_KEY, -1);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov_mr(c, X_R11, OFS_NODE_KEY, X_R9);
        e_mov_mr(c, X_R11, OFS_NODE_VAL, X_RDX);
        e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_BLOOM);
        e_bts32_rr(c, X_R9, X_RAX);
        e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, X_R9);
        e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
        e_patch_here(c, j_rs_nil);
      }

      e_patch_here(c, j_rs_ret1);
      e_patch_here(c, j_rs_ret2);
      e_cmp32_ri(c, X_R10, 2);
      {
        uint32_t j_nores = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov_rm_sib(c, X_RAX, R_BASE, X_R8, 3, 16);		/* reload tagged t */
        e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RAX);
        e_patch_here(c, j_nores);
      }
      e_pop(c, R_KBASE);
      e_ret(c);
    }

    /* ---- 7. FF_table_insert(t, v) (2-arg dense small-array append, nres1 == 1) ---- */
    e_patch_here(c, j_chk_tins);
    {
      uint32_t j_chk_assert;
      e_cmp32_ri(c, X_RAX, (int32_t)FF_table_insert);
      j_chk_assert = e_jcc_rel32(c, MJIT_CC_NE);
      e_cmp32_ri(c, X_RSI, 3);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_cmp32_ri(c, X_R10, 1);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
      j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_cmp32_mi(c, X_RCX, OFS_TAB_HMASK, 0);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_ASIZE);
      e_cmp32_ri(c, X_RAX, 2);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
      e_cmp32_ri(c, X_RAX, 33);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
      e_mov_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
      /* Find first nil slot edx in [1..asize-1]. */
      e_mov_ri32(c, X_RDX, 1);
      {
        uint32_t lp = (uint32_t)c->len;
        uint32_t j_found_nil;
        e_cmp32_rr(c, X_RDX, X_RAX);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_AE);
        e_cmp64_mi32_sib(c, X_R10, X_RDX, 3, 0, -1);
        j_found_nil = e_jcc_rel32(c, MJIT_CC_E);
        e_add32_ri(c, X_RDX, 1);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        e_patch_here(c, j_found_nil);
      }
      /* Verify all trailing slots [edx+1..asize-1] are nil (100% sparse-array parity). */
      e_mov32_rr(c, X_R11, X_RDX);
      {
        uint32_t lp2 = (uint32_t)c->len;
        uint32_t j_dense_ok;
        e_add32_ri(c, X_R11, 1);
        e_cmp32_rr(c, X_R11, X_RAX);
        j_dense_ok = e_jcc_rel32(c, MJIT_CC_AE);
        e_cmp64_mi32_sib(c, X_R10, X_R11, 3, 0, -1);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp2); }
        e_patch_here(c, j_dense_ok);
      }
      e_mov_rm_sib(c, X_R9, R_BASE, X_R8, 3, 24);
      e_mov_mr_sib(c, X_R10, X_RDX, 3, 0, X_R9);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      {
        uint32_t j_nb = e_jcc_rel32(c, MJIT_CC_E);
        e_sar_ri(c, X_R9, 47);
        e_add32_ri(c, X_R9, 13);
        e_cmp32_ri(c, X_R9, 8);
        {
          uint32_t j_ngc = e_jcc_rel32(c, MJIT_CC_A);
          e_mov_rr(c, R_ARG1, R_L);
          e_mov_rr(c, R_ARG2, X_RCX);
          e_lea_sib(c, R_ARG3, R_BASE, X_R8, 3, 24);
          e_call_c(c, (const void *)mjit_h_barriert);
          e_patch_here(c, j_ngc);
        }
        e_patch_here(c, j_nb);
      }
      e_pop(c, R_KBASE);
      e_ret(c);

      /* ---- 7b. FF_assert(cond, ...) (nargs1 >= 2, nres1 == 1 || 2) ---- */
      e_patch_here(c, j_chk_assert);
      {
        uint32_t j_chk_next;
        e_cmp32_ri(c, X_RAX, (int32_t)FF_assert);
        j_chk_next = e_jcc_rel32(c, MJIT_CC_NE);
        e_cmp32_ri(c, X_RSI, 2);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
        e_cmp32_ri(c, X_R10, 1);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
        e_cmp32_ri(c, X_R10, 2);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
        e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
        e_mov_rr(c, X_R11, X_RCX);
        e_sar_ri(c, X_R11, 47);
        e_cmp32_ri(c, X_R11, (int32_t)LJ_TISTRUECOND);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_AE);
        {
          uint32_t j_a_nres1;
          e_cmp32_ri(c, X_R10, 1);
          j_a_nres1 = e_jcc_rel32(c, MJIT_CC_E);
          e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RCX);
          e_patch_here(c, j_a_nres1);
        }
        e_pop(c, R_KBASE);
        e_ret(c);

        /* ---- 7c. FF_next(t) / FF_next(t, nil) (nres1 == 2 || 3) ---- */
        e_patch_here(c, j_chk_next);
        {
          uint32_t j_chk_slower, j_chk_trem;
          e_cmp32_ri(c, X_RAX, (int32_t)FF_next);
          j_chk_slower = e_jcc_rel32(c, MJIT_CC_NE);
          e_cmp32_ri(c, X_RSI, 2);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
          e_cmp32_ri(c, X_R10, 2);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
          e_cmp32_ri(c, X_R10, 3);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
          e_cmp32_ri(c, X_RSI, 2);
          {
            uint32_t j_nxt_1arg = e_jcc_rel32(c, MJIT_CC_E);
            e_cmp64_mi32_sib(c, R_BASE, X_R8, 3, 24, -1);
            j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
            e_patch_here(c, j_nxt_1arg);
          }
          e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
          j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
          /* Scan array[0 .. asize-1]. */
          e_mov_ri32(c, X_RDX, 0);
          e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_ASIZE);
          e_mov_rm(c, X_R9, X_RCX, OFS_TAB_ARRAY);
          {
            uint32_t j_nxt_hash, j_nxt_empty;
            uint32_t arr_lp = (uint32_t)c->len;
            uint32_t j_an;
            e_cmp32_rr(c, X_RDX, X_R11);
            j_nxt_hash = e_jcc_rel32(c, MJIT_CC_AE);
            e_mov_rm_sib(c, X_RAX, X_R9, X_RDX, 3, 0);
            e_cmp_ri(c, X_RAX, -1);
            j_an = e_jcc_rel32(c, MJIT_CC_E);
            e_cvtsi2sd32_xr(c, 0, X_RDX);
            e_lea_sib(c, X_R11, R_BASE, X_R8, 3, 0);
            e_movsd_mx(c, X_R11, 0, 0);
            e_cmp32_ri(c, X_R10, 2);
            {
              uint32_t j_r1 = e_jcc_rel32(c, MJIT_CC_E);
              e_mov_mr(c, X_R11, 8, X_RAX);
              e_patch_here(c, j_r1);
            }
            e_pop(c, R_KBASE);
            e_ret(c);
            e_patch_here(c, j_an);
            e_add32_ri(c, X_RDX, 1);
            { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, arr_lp); }

            /* Scan hash node[0 .. hmask]. */
            e_patch_here(c, j_nxt_hash);
            e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
            j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_L);
            e_mov_ri32(c, X_RDX, 0);
            e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
            e_mov_rm(c, X_R9, X_RCX, OFS_TAB_NODE);
            {
              uint32_t hash_lp = (uint32_t)c->len;
              uint32_t j_hn;
              e_cmp32_rr(c, X_RDX, X_R11);
              j_nxt_empty = e_jcc_rel32(c, MJIT_CC_A);
              e_mov32_rr(c, X_RAX, X_RDX);
              e_mul3_reg(c, X_RAX);
              e_shl_ri(c, X_RAX, 3);
              e_add_rr(c, X_RAX, X_R9);
              e_mov_rm(c, X_RCX, X_RAX, OFS_NODE_VAL);
              e_cmp_ri(c, X_RCX, -1);
              j_hn = e_jcc_rel32(c, MJIT_CC_E);
              e_mov_rm(c, X_RDX, X_RAX, OFS_NODE_KEY);
              e_lea_sib(c, X_R11, R_BASE, X_R8, 3, 0);
              e_mov_mr(c, X_R11, 0, X_RDX);
              e_cmp32_ri(c, X_R10, 2);
              {
                uint32_t j_r2 = e_jcc_rel32(c, MJIT_CC_E);
                e_mov_mr(c, X_R11, 8, X_RCX);
                e_patch_here(c, j_r2);
              }
              e_pop(c, R_KBASE);
              e_ret(c);
              e_patch_here(c, j_hn);
              e_add32_ri(c, X_RDX, 1);
              { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, hash_lp); }
            }

            /* Empty table -> return nil (, nil). */
            e_patch_here(c, j_nxt_empty);
            e_lea_sib(c, X_R11, R_BASE, X_R8, 3, 0);
            e_mov64_mi32(c, X_R11, 0, -1);
            e_cmp32_ri(c, X_R10, 2);
            {
              uint32_t j_r3 = e_jcc_rel32(c, MJIT_CC_E);
              e_mov64_mi32(c, X_R11, 8, -1);
              e_patch_here(c, j_r3);
            }
            e_pop(c, R_KBASE);
            e_ret(c);
          }

          /* ---- 7d. FF_string_lower(s) already-lowercase zero-alloc fast path! ---- */
          e_patch_here(c, j_chk_slower);
          e_cmp32_ri(c, X_RAX, (int32_t)FF_string_lower);
          j_chk_trem = e_jcc_rel32(c, MJIT_CC_NE);
          e_cmp32_ri(c, X_RSI, 2);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
          e_cmp32_ri(c, X_R10, 2);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
          e_mov_rr(c, X_R9, X_RCX);			/* r9 = tagged LJ_TSTR|GCstr* */
          j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TSTR);
          e_mov32_rm(c, X_RDX, X_RCX, OFS_STR_LEN);
          e_test32_rr(c, X_RDX, X_RDX);
          {
            uint32_t j_sl_ok = e_jcc_rel32(c, MJIT_CC_E);
            e_lea(c, X_R10, X_RCX, (int32_t)sizeof(GCstr));
            {
              uint32_t lp = (uint32_t)c->len;
              e_movzx8_rm(c, X_RAX, X_R10, 0);
              e_sub32_ri(c, X_RAX, (int32_t)'A');
              e_cmp32_ri(c, X_RAX, 26);
              j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
              e_add_ri(c, X_R10, 1);
              e_sub32_ri(c, X_RDX, 1);
              { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
            }
            e_patch_here(c, j_sl_ok);
          }
          e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_R9);
          e_pop(c, R_KBASE);
          e_ret(c);

          /* ---- 7e. FF_table_remove(t [, pos]) small dense array pop/shift! ---- */
          e_patch_here(c, j_chk_trem);
          e_cmp32_ri(c, X_RAX, (int32_t)FF_table_remove);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
          e_cmp32_ri(c, X_RSI, 2);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
          e_cmp32_ri(c, X_RSI, 3);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
          e_cmp32_ri(c, X_R10, 1);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
          e_cmp32_ri(c, X_R10, 2);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
          e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
          j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
          e_cmp32_mi(c, X_RCX, OFS_TAB_HMASK, 0);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
          /* NOBARRIER: shifting existing elements + writing nil cannot violate GC invariant! */
          e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_ASIZE);
          e_cmp32_ri(c, X_RAX, 2);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
          e_cmp32_ri(c, X_RAX, 17);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
          e_mov_rm(c, X_R9, X_RCX, OFS_TAB_ARRAY);
          /* Find dense len: first nil slot r11 in [1..asize-1], verify trailing nil. */
          e_mov_ri32(c, X_R11, 1);
          {
            uint32_t lp = (uint32_t)c->len;
            uint32_t j_end, j_fnil;
            e_cmp32_rr(c, X_R11, X_RAX);
            j_end = e_jcc_rel32(c, MJIT_CC_AE);
            e_cmp64_mi32_sib(c, X_R9, X_R11, 3, 0, -1);
            j_fnil = e_jcc_rel32(c, MJIT_CC_E);
            e_add32_ri(c, X_R11, 1);
            { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_fnil);
            /* Verify trailing [r11+1..asize-1] are all nil. */
            e_mov32_rr(c, X_RDX, X_R11);
            {
              uint32_t lp2 = (uint32_t)c->len;
              uint32_t j_dok;
              e_add32_ri(c, X_RDX, 1);
              e_cmp32_rr(c, X_RDX, X_RAX);
              j_dok = e_jcc_rel32(c, MJIT_CC_AE);
              e_cmp64_mi32_sib(c, X_R9, X_RDX, 3, 0, -1);
              j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
              { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp2); }
              e_patch_here(c, j_dok);
            }
            e_patch_here(c, j_end);
          }
          e_sub32_ri(c, X_R11, 1);			/* r11d = len */
          e_test32_rr(c, X_R11, X_R11);
          j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);	/* empty -> slow */
          /* Determine pos in edx (default len; or validated integer arg2 in [1..len]). */
          e_mov32_rr(c, X_RDX, X_R11);
          e_cmp32_ri(c, X_RSI, 2);
          {
            uint32_t j_pos_ready = e_jcc_rel32(c, MJIT_CC_E);
            e_mov_rm_sib(c, X_RAX, R_BASE, X_R8, 3, 24);
            e_cmp_ri(c, X_RAX, -1);
            {
              uint32_t j_pos_nil = e_jcc_rel32(c, MJIT_CC_E);
              j_slow[nslow++] = e_check_num_reg(c, X_RAX, X_RCX);
              e_movq_xr(c, 0, X_RAX);
              e_cvttsd2si32_rx(c, X_RDX, 0);
              e_cvtsi2sd32_xr(c, 1, X_RDX);
              e_ucomisd_xx(c, 0, 1);
              j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
              e_cmp32_ri(c, X_RDX, 1);
              j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_L);
              e_cmp32_rr(c, X_RDX, X_R11);
              j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_G);
              e_patch_here(c, j_pos_nil);
            }
            e_patch_here(c, j_pos_ready);
          }
          /* Save removed element rax = array[pos], shift [pos..len-1], clear array[len]! */
          e_mov_rm_sib(c, X_RAX, X_R9, X_RDX, 3, 0);
          {
            uint32_t lp = (uint32_t)c->len;
            uint32_t j_sh_done;
            e_cmp32_rr(c, X_RDX, X_R11);
            j_sh_done = e_jcc_rel32(c, MJIT_CC_AE);
            e_mov_rm_sib(c, X_RCX, X_R9, X_RDX, 3, 8);
            e_mov_mr_sib(c, X_R9, X_RDX, 3, 0, X_RCX);
            e_add32_ri(c, X_RDX, 1);
            { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_sh_done);
          }
          e_mov64_mi32_sib(c, X_R9, X_R11, 3, 0, -1);
          e_cmp32_ri(c, X_R10, 2);
          {
            uint32_t j_nores = e_jcc_rel32(c, MJIT_CC_NE);
            e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RAX);
            e_patch_here(c, j_nores);
          }
          e_pop(c, R_KBASE);
          e_ret(c);
        }
      }
    }

    /* ---- 8. Pure-x64 Direct-Bridge Per-Site IC + Generic FF_C Direct Dispatch! ---- */
    e_patch_here(c, j_ff_c);
    {
      uint32_t j_do_call[16];
      uint32_t j_dc_done[12];
      uint32_t j_store1[8];
      uint32_t j_ret_void, j_ret_bool, j_ret_obool, j_ret_onum, j_ret_num3;
      uint32_t j_chk_a[10];
      uint32_t j_try_gen_c1, j_try_gen_c2, j_try_gen_c3, j_try_gen_c4;
      int ndoc = 0, ndone = 0, nst1 = 0;

      /* Stdlib LJLIB_CF (&bc_cfunc_int) or no registered native bindings: go straight to generic FF_C! */
      e_lea(c, X_RAX, R_DISP, OFS_DISP_BC_CFUNC_INT);
      e_cmp_rm(c, X_RAX, X_R9, OFS_FN_PC);
      j_try_gen_c1 = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp32_mi(c, R_DISP, OFS_DISP_DIRECT_CNT, 0);
      j_try_gen_c2 = e_jcc_rel32(c, MJIT_CC_E);
      e_test_rr(c, R_KBASE, R_KBASE);
      j_try_gen_c3 = e_jcc_rel32(c, MJIT_CC_E);
      /* Uninitialized IC (0) -> mjit_h_call once to probe Direct-Bridge; 0xff -> negative-cached generic FF_C! */
      e_cmp8_mi(c, R_KBASE, OFS_CIC_ARGSIG, 0);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
      e_cmp8_mi(c, R_KBASE, OFS_CIC_ARGSIG, 0xffu);
      j_try_gen_c4 = e_jcc_rel32(c, MJIT_CC_E);
      /* Pre-stack Direct-Bridge IC guards (failure jumps straight to j_slow with edi/esi/R_KBASE intact!) */
      e_mov_rm(c, X_RAX, X_R9, OFS_CFN_F);
      e_cmp_rm(c, X_RAX, R_KBASE, OFS_CIC_CFUNC);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_lea(c, X_RAX, R_DISP, OFS_DISP_BC_CFUNC_EXT);
      e_cmp_rm(c, X_RAX, X_R9, OFS_FN_PC);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_cmp8_mi(c, X_RAX, 0, (uint8_t)BC_FUNCC);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov32_rm(c, X_RAX, R_DISP, OFS_DISP_DIRECT_CNT);
      e_cmp32_rm(c, X_RAX, R_KBASE, OFS_CIC_DCNT);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_EPOCH);
      e_cmp_rm(c, X_RAX, R_KBASE, OFS_CIC_EPOCH);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      /* A registry resize can move every node, and a plain assignment
      ** can change the value without any change to the table's shape. */
      e_mov_rm(c, X_RCX, R_DISP, GG_DISP2G + (int32_t)offsetof(global_State, registrytv));
      j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_mov32_rm(c, X_RAX, R_KBASE, (int32_t)offsetof(SJMjitCallIC, mt_hmask));
      e_cmp32_rm(c, X_RAX, X_RCX, OFS_TAB_HMASK);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov32_rm(c, X_RAX, R_KBASE, (int32_t)offsetof(SJMjitCallIC, mt_offset));
      e_add_rm(c, X_RAX, X_RCX, OFS_TAB_NODE);
      e_mov_rm(c, X_RCX, R_KBASE, (int32_t)offsetof(SJMjitCallIC, mt_key));
      e_cmp_rm(c, X_RCX, X_RAX, OFS_NODE_KEY);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RCX, R_KBASE, (int32_t)offsetof(SJMjitCallIC, mt_value));
      e_cmp_rm(c, X_RCX, X_RAX, OFS_NODE_VAL);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      /* Optional uv0 lightuserdata check (for Lunar/tolua++ member thunks). */
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_UV0TV);
      e_test_rr(c, X_RAX, X_RAX);
      {
        uint32_t j_nouv0 = e_jcc_rel32(c, MJIT_CC_E);
        e_cmp8_mi(c, X_R9, OFS_CFN_NUPVALS, 1);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
        e_cmp_rm(c, X_RAX, X_R9, OFS_CFN_UPVALUE0);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_patch_here(c, j_nouv0);
      }
      /* Bail if inside yieldable coroutine cframe. */
      e_test8_mi(c, R_L, OFS_L_CFRAME, (uint8_t)CFRAME_RESUME);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      /* Validate nargs = nargs1 - 1 in [min_lua_args .. max_lua_args]. */
      e_lea(c, X_RAX, X_RSI, -1);
      e_movzx8_rm(c, X_RCX, R_KBASE, OFS_CIC_MINARGS);
      e_cmp32_rr(c, X_RAX, X_RCX);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
      e_movzx8_rm(c, X_RCX, R_KBASE, OFS_CIC_MAXARGS);
      e_cmp32_rr(c, X_RAX, X_RCX);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
      /* Validate self = args[0] = BASE[ra + 2] userdata, metatable, len, tag, this! */
      e_lea_sib(c, X_R10, R_BASE, X_R8, 3, 16);		/* r10 = &args[0] */
      e_mov_rm(c, X_RCX, X_R10, 0);
      j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TUDATA);
      e_mov_rm(c, X_RAX, X_RCX, OFS_UD_MT);
      e_cmp_rm(c, X_RAX, R_KBASE, OFS_CIC_EXPMT);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov32_rm(c, X_RAX, X_RCX, OFS_UD_LEN);
      e_cmp32_rm(c, X_RAX, R_KBASE, OFS_CIC_MINUDLEN);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_B);
      e_add_ri(c, X_RCX, (int32_t)sizeof(GCudata));	/* rcx = uddata(ud) */
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_EXPTAG);
      e_test_rr(c, X_RAX, X_RAX);
      {
        uint32_t j_notag = e_jcc_rel32(c, MJIT_CC_E);
        e_movzx16_rm(c, X_RDX, R_KBASE, OFS_CIC_TAGOFS);
        e_mov_rm_sib(c, X_R11, X_RCX, X_RDX, 0, 0);
        e_cmp_rr(c, X_RAX, X_R11);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_patch_here(c, j_notag);
      }
      e_movzx16_rm(c, X_RDX, R_KBASE, OFS_CIC_THISOFS);
      e_mov_rm_sib(c, X_RCX, X_RCX, X_RDX, 0, 0);	/* rcx = void *this */
      e_test_rr(c, X_RCX, X_RCX);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);

#if LJ_ABI_WIN
      /* Win64 scratch frame (80B, 16B aligned): [rsp+0..31]=32B shadow,
      ** [rsp+32..55]=out3[0..2], +56=rdi, +64=rsi, +72=this.
      ** Positional register slots: arg0=rcx/xmm0, arg1=rdx/xmm1, arg2=r8/xmm2, arg3=r9/xmm3. */
#define DC_FRAME_SZ	80
#define DC_OFS_OUT3	32
#define DC_OFS_RDI	56
#define DC_OFS_RSI	64
#define DC_OFS_THIS	72
#define NAT_ARG1	X_RCX
#define NAT_ARG2	X_RDX
#define NAT_ARG3	X_R8
#define NAT_FARG1	1
#else
      /* SysV scratch frame (48B, 16B aligned): [rsp+0..23]=out3, +24=rdi, +32=rsi, +40=this. */
#define DC_FRAME_SZ	48
#define DC_OFS_OUT3	0
#define DC_OFS_RDI	24
#define DC_OFS_RSI	32
#define DC_OFS_THIS	40
#define NAT_ARG1	X_RDI
#define NAT_ARG2	X_RSI
#define NAT_ARG3	X_RDX
#define NAT_FARG1	0
#endif
      e_sub_ri(c, X_RSP, DC_FRAME_SZ);
#if LJ_ABI_WIN
      a->win64_dc_start = (uint32_t)(a->used + c->len);
#else
      a->sysv_dc_start = (uint32_t)(a->used + c->len);
#endif
      e_mov_mr(c, X_RSP, DC_OFS_RDI, X_RDI);
      e_mov_mr(c, X_RSP, DC_OFS_RSI, X_RSI);
      e_mov_mr(c, X_RSP, DC_OFS_THIS, X_RCX);
      e_mov_rr(c, NAT_ARG1, X_RCX);			/* arg0 = this */

      /* Dispatch on ic->arg_sig (1..10). */
      e_movzx8_rm(c, X_RAX, R_KBASE, OFS_CIC_ARGSIG);
      /* 1: CIC_ARG_NONE */
      e_cmp32_ri(c, X_RAX, CIC_ARG_NONE);
      j_do_call[ndoc++] = e_jcc_rel32(c, MJIT_CC_E);
      /* 2: CIC_ARG_OUT3 */
      e_cmp32_ri(c, X_RAX, CIC_ARG_OUT3);
      j_chk_a[0] = e_jcc_rel32(c, MJIT_CC_NE);
      e_lea(c, NAT_ARG2, X_RSP, DC_OFS_OUT3);		/* arg1 = &out3[0] */
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 3: CIC_ARG_NUM1 */
      e_patch_here(c, j_chk_a[0]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_NUM1);
      j_chk_a[1] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, NAT_FARG1, X_RDX);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 4: CIC_ARG_NUM3 */
      e_patch_here(c, j_chk_a[1]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_NUM3);
      j_chk_a[2] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, NAT_FARG1 + 0, X_RDX);
      e_mov_rm(c, X_RDX, X_R10, 16);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, NAT_FARG1 + 1, X_RDX);
      e_mov_rm(c, X_RDX, X_R10, 24);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, NAT_FARG1 + 2, X_RDX);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 5: CIC_ARG_INT32_1 */
      e_patch_here(c, j_chk_a[2]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_INT32_1);
      j_chk_a[3] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, 0, X_RDX);
      e_cvttsd2si64_rx(c, NAT_ARG2, 0);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 6: CIC_ARG_SBOOL_1 */
      e_patch_here(c, j_chk_a[3]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_SBOOL_1);
      j_chk_a[4] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      e_sar_ri(c, X_RDX, 47);
      e_cmp32_ri(c, X_RDX, (int32_t)LJ_TFALSE);
      {
        uint32_t j_notf = e_jcc_rel32(c, MJIT_CC_NE);
        e_xor32_rr(c, NAT_ARG2, NAT_ARG2);
        j_do_call[ndoc++] = e_jmp_rel32(c);
        e_patch_here(c, j_notf);
      }
      e_cmp32_ri(c, X_RDX, (int32_t)LJ_TTRUE);
      j_dc_bail[nbail++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_ri32(c, NAT_ARG2, 1);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 7: CIC_ARG_STR_1 */
      e_patch_here(c, j_chk_a[4]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_STR_1);
      j_chk_a[5] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, NAT_ARG2, X_R10, 8);
      j_dc_bail[nbail++] = e_check_tp_clear(c, NAT_ARG2, X_R11, LJ_TSTR);
      e_add_ri(c, NAT_ARG2, (int32_t)sizeof(GCstr));
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 8: CIC_ARG_STRLEN_1 */
      e_patch_here(c, j_chk_a[5]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_STRLEN_1);
      j_chk_a[6] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, NAT_ARG2, X_R10, 8);
      j_dc_bail[nbail++] = e_check_tp_clear(c, NAT_ARG2, X_R11, LJ_TSTR);
      e_mov32_rm(c, NAT_ARG3, NAT_ARG2, OFS_STR_LEN);
      e_add_ri(c, NAT_ARG2, (int32_t)sizeof(GCstr));
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 9: CIC_ARG_STRHASH_1 */
      e_patch_here(c, j_chk_a[6]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_STRHASH_1);
      j_chk_a[7] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, NAT_ARG1, X_R10, 8);
      j_dc_bail[nbail++] = e_check_tp_clear(c, NAT_ARG1, X_R11, LJ_TSTR);
      e_mov32_rm(c, NAT_ARG2, NAT_ARG1, OFS_STR_LEN);
      e_add_ri(c, NAT_ARG1, (int32_t)sizeof(GCstr));
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_STRHASH);
      e_call_reg(c, X_RAX);
      e_mov32_rr(c, NAT_ARG2, X_RAX);
      e_mov_rm(c, NAT_ARG1, X_RSP, DC_OFS_THIS);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 10: CIC_ARG_NUM_OR_STRHASH_1 */
      e_patch_here(c, j_chk_a[7]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_NUM_OR_STRHASH_1);
      j_dc_bail[nbail++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      e_mov_rr(c, X_R11, X_RDX);
      e_sar_ri(c, X_R11, 47);
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TISNUM);
      {
        uint32_t j_notn = e_jcc_rel32(c, MJIT_CC_AE);
        e_movq_xr(c, 0, X_RDX);
        e_cvttsd2si64_rx(c, NAT_ARG2, 0);
        j_do_call[ndoc++] = e_jmp_rel32(c);
        e_patch_here(c, j_notn);
      }
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
      j_dc_bail[nbail++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rr(c, NAT_ARG1, X_RDX);
      e_cleartp(c, NAT_ARG1);
      e_mov32_rm(c, NAT_ARG2, NAT_ARG1, OFS_STR_LEN);
      e_add_ri(c, NAT_ARG1, (int32_t)sizeof(GCstr));
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_STRHASH);
      e_call_reg(c, X_RAX);
      e_mov32_rr(c, NAT_ARG2, X_RAX);
      e_mov_rm(c, NAT_ARG1, X_RSP, DC_OFS_THIS);

      /* Invoke native C++ leaf function directly! */
      {
        int di;
        lj_assertX(ndoc <= 16, "STUB_CALL_IC ndoc overflow");
        for (di = 0; di < ndoc; di++)
          e_patch_here(c, j_do_call[di]);
      }
      /* Sync L->base and L->top = R_BASE + pt->framesize so SIGPROF and any
      ** unexpected Lua C-API re-entry never clobber the active Tier-1.5 frame!
      ** (r10/r11/rax are free scratch regs on both SysV x64 and Win64.) */
      e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
      e_mov_rm(c, X_R10, R_BASE, -16);
      e_cleartp(c, X_R10);
      e_mov_rm(c, X_R10, X_R10, OFS_FN_PC);
      e_movzx8_rm(c, X_R11, X_R10, OFS_PC2PT_FSZ);
      e_lea_sib(c, X_R10, R_BASE, X_R11, 3, 0);
      e_mov_mr(c, R_L, OFS_L_TOP, X_R10);
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_NATFN);
      e_call_reg(c, X_RAX);
      e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);		/* Reload R_BASE in case re-entry grew L->stack */

      /* Decode saved ra (r8d) and nwant = nres1 - 1 (r9d in 0..3), dst = r10 = &BASE[ra]. */
      e_mov32_rm(c, X_RCX, X_RSP, DC_OFS_RDI);
      e_mov32_rr(c, X_R8, X_RCX);
      e_and32_ri(c, X_R8, 0xffu);
      e_mov32_rr(c, X_R9, X_RCX);
      e_shr32_ri(c, X_R9, 8);
      e_and32_ri(c, X_R9, 0xffu);
      e_sub32_ri(c, X_R9, 1);				/* r9d = nwant (0..3) */
      e_lea_sib(c, X_R10, R_BASE, X_R8, 3, 0);		/* r10 = &BASE[ra] */

      e_movzx8_rm(c, X_RDX, R_KBASE, OFS_CIC_RETKIND);
      /* SJ_DRET_NUM: double return in xmm0 (never returns rc < 0). */
      e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_NUM);
      j_ret_void = e_jcc_rel32(c, MJIT_CC_NE);
      e_test32_rr(c, X_R9, X_R9);
      j_dc_done[ndone++] = e_jcc_rel32(c, MJIT_CC_E);
      e_movsd_mx(c, X_R10, 0, 0);
      e_cmp32_ri(c, X_R9, 1);
      j_dc_done[ndone++] = e_jcc_rel32(c, MJIT_CC_BE);
      e_mov64_mi32(c, X_R10, 8, -1);
      e_cmp32_ri(c, X_R9, 2);
      j_dc_done[ndone++] = e_jcc_rel32(c, MJIT_CC_BE);
      e_mov64_mi32(c, X_R10, 16, -1);
      j_dc_done[ndone++] = e_jmp_rel32(c);

      /* All remaining return kinds return int32_t rc in eax; rc < 0 bails to full C func! */
      e_patch_here(c, j_ret_void);
      e_test32_rr(c, X_RAX, X_RAX);
      j_dc_bail[nbail++] = e_jcc_rel32(c, MJIT_CC_S);

      /* SJ_DRET_VOID: nil-fill nwant slots (0 writes for nwant == 0!). */
      e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_VOID);
      j_ret_bool = e_jcc_rel32(c, MJIT_CC_NE);
      e_test32_rr(c, X_R9, X_R9);
      j_dc_done[ndone++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov64_mi32(c, X_R10, 0, -1);
      e_cmp32_ri(c, X_R9, 1);
      j_dc_done[ndone++] = e_jcc_rel32(c, MJIT_CC_BE);
      e_mov64_mi32(c, X_R10, 8, -1);
      e_cmp32_ri(c, X_R9, 2);
      {
        uint32_t j_d2 = e_jcc_rel32(c, MJIT_CC_BE);
        e_mov64_mi32(c, X_R10, 16, -1);
        e_patch_here(c, j_d2);
      }
      j_dc_done[ndone++] = e_jmp_rel32(c);

      /* SJ_DRET_BOOL */
      e_patch_here(c, j_ret_bool);
      e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_BOOL);
      j_ret_obool = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_ri64(c, X_R11, (uint64_t)~((uint64_t)1 << 47));	/* false */
      e_test32_rr(c, X_RAX, X_RAX);
      j_store1[nst1++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_ri64(c, X_R11, (uint64_t)~((uint64_t)2 << 47));	/* true */
      j_store1[nst1++] = e_jmp_rel32(c);

      /* SJ_DRET_OPT_BOOL (rc == 2 -> nil, else bool) */
      e_patch_here(c, j_ret_obool);
      e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_OPT_BOOL);
      j_ret_onum = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_ri64(c, X_R11, (uint64_t)-1);			/* nil */
      e_cmp32_ri(c, X_RAX, 2);
      j_store1[nst1++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_ri64(c, X_R11, (uint64_t)~((uint64_t)1 << 47));	/* false */
      e_test32_rr(c, X_RAX, X_RAX);
      j_store1[nst1++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_ri64(c, X_R11, (uint64_t)~((uint64_t)2 << 47));	/* true */
      {
        uint32_t j_st = e_jmp_rel32(c);
        /* SJ_DRET_OPT_NUM (rc > 0 -> out3[0], else nil) */
        e_patch_here(c, j_ret_onum);
        e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_OPT_NUM);
        j_ret_num3 = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov_ri64(c, X_R11, (uint64_t)-1);
        e_test32_rr(c, X_RAX, X_RAX);
        {
          uint32_t j_le0 = e_jcc_rel32(c, MJIT_CC_LE);
          e_mov_rm(c, X_R11, X_RSP, DC_OFS_OUT3);
          e_patch_here(c, j_le0);
        }
        e_patch_here(c, j_st);
      }
      /* Common 1-value store (r11) + nil-fill 1..nwant-1 */
      {
        int si;
        lj_assertX(nst1 <= 4, "STUB_CALL_IC nst1 overflow");
        for (si = 0; si < nst1; si++)
          e_patch_here(c, j_store1[si]);
      }
      e_test32_rr(c, X_R9, X_R9);
      {
        uint32_t j_nw0 = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_mr(c, X_R10, 0, X_R11);
        e_cmp32_ri(c, X_R9, 1);
        {
          uint32_t j_nw1 = e_jcc_rel32(c, MJIT_CC_BE);
          e_mov64_mi32(c, X_R10, 8, -1);
          e_cmp32_ri(c, X_R9, 2);
          {
            uint32_t j_nw2 = e_jcc_rel32(c, MJIT_CC_BE);
            e_mov64_mi32(c, X_R10, 16, -1);
            e_patch_here(c, j_nw2);
          }
          e_patch_here(c, j_nw1);
        }
        e_patch_here(c, j_nw0);
      }
      j_dc_done[ndone++] = e_jmp_rel32(c);

      /* SJ_DRET_NUM3 / SJ_DRET_NUM2: copy out[0..1] (and out[2] or nil if NUM2). */
      e_patch_here(c, j_ret_num3);
      e_cmp32_ri(c, X_R9, 1);
      {
        uint32_t j_0 = e_jcc_rel32(c, MJIT_CC_B);
        e_mov_rm(c, X_R11, X_RSP, DC_OFS_OUT3);
        e_mov_mr(c, X_R10, 0, X_R11);
        e_cmp32_ri(c, X_R9, 2);
        {
          uint32_t j_1 = e_jcc_rel32(c, MJIT_CC_B);
          e_mov_rm(c, X_R11, X_RSP, DC_OFS_OUT3 + 8);
          e_mov_mr(c, X_R10, 8, X_R11);
          e_cmp32_ri(c, X_R9, 3);
          {
            uint32_t j_2 = e_jcc_rel32(c, MJIT_CC_B);
            e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_NUM2);
            {
              uint32_t j_is_n3 = e_jcc_rel32(c, MJIT_CC_NE);
              e_mov64_mi32(c, X_R10, 16, -1);
              j_dc_done[ndone++] = e_jmp_rel32(c);
              e_patch_here(c, j_is_n3);
            }
            e_mov_rm(c, X_R11, X_RSP, DC_OFS_OUT3 + 16);
            e_mov_mr(c, X_R10, 16, X_R11);
            e_patch_here(c, j_2);
          }
          e_patch_here(c, j_1);
        }
        e_patch_here(c, j_0);
      }
      {
        int di;
        lj_assertX(ndone <= 12, "STUB_CALL_IC ndone overflow");
        for (di = 0; di < ndone; di++)
          e_patch_here(c, j_dc_done[di]);
      }
#if LJ_ABI_WIN
      a->win64_dc_end = (uint32_t)(a->used + c->len);
#endif
      e_add_ri(c, X_RSP, DC_FRAME_SZ);
#if !LJ_ABI_WIN
      a->sysv_dc_end = (uint32_t)(a->used + c->len);
#endif
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Bail after stack allocation: restore rdi/rsi, pop frame, fall into mjit_h_call! */
      {
        int bi;
        lj_assertX(nbail <= 24, "STUB_CALL_IC nbail overflow");
        for (bi = 0; bi < nbail; bi++)
          e_patch_here(c, j_dc_bail[bi]);
      }
      e_mov_rm(c, X_RDI, X_RSP, DC_OFS_RDI);
      e_mov_rm(c, X_RSI, X_RSP, DC_OFS_RSI);
      e_add_ri(c, X_RSP, DC_FRAME_SZ);
      j_slow[nslow++] = e_jmp_rel32(c);
#undef DC_FRAME_SZ
#undef DC_OFS_OUT3
#undef DC_OFS_RDI
#undef DC_OFS_RSI
#undef DC_OFS_THIS
#undef NAT_ARG1
#undef NAT_ARG2
#undef NAT_ARG3
#undef NAT_FARG1

      /* ---- 8b. Pure-x64 Generic FF_C Direct Call (bc_cfunc_int + non-direct bc_cfunc_ext)! ---- */
      /* Preserves CFA = rsp + 16 across `call fn->c.f(L)` by storing packed edi in R_KBASE! */
      {
        uint32_t j_c_ok;
        e_patch_here(c, j_try_gen_c4);
        /* Verify negative-cached IC still matches fn->c.f & direct_count; else let mjit_h_call re-probe! */
        e_mov_rm(c, X_RAX, X_R9, OFS_CFN_F);
        e_cmp_rm(c, X_RAX, R_KBASE, OFS_CIC_CFUNC);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov32_rm(c, X_RAX, R_DISP, OFS_DISP_DIRECT_CNT);
        e_cmp32_rm(c, X_RAX, R_KBASE, OFS_CIC_DCNT);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);

        e_patch_here(c, j_try_gen_c2);
        e_patch_here(c, j_try_gen_c3);
        /* Verify bc_cfunc_ext && bc_op(bc_cfunc_ext) == BC_FUNCC (respects C hooks / wrappers!). */
        e_lea(c, X_RAX, R_DISP, OFS_DISP_BC_CFUNC_EXT);
        e_cmp_rm(c, X_RAX, X_R9, OFS_FN_PC);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_cmp8_mi(c, X_RAX, 0, (uint8_t)BC_FUNCC);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        j_c_ok = e_jmp_rel32(c);

        e_patch_here(c, j_try_gen_c1);
        e_patch_here(c, j_c_ok);
        /* Bail if Tier-1.5 inactive (hooks/jit.off) or inside yieldable coroutine cframe. */
        e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
        e_test8_mi(c, R_L, OFS_L_CFRAME, (uint8_t)CFRAME_RESUME);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        /* Compute new_base = &BASE[ra+2], new_top = new_base + (nargs1-1)*8, check LUA_MINSTACK! */
        e_lea_sib(c, X_RDX, R_BASE, X_R8, 3, 16);		/* rdx = new_base */
        e_lea_sib(c, X_R10, X_RDX, X_RSI, 3, -8);		/* r10 = new_top */
        e_lea(c, X_R11, X_R10, (int32_t)(LUA_MINSTACK * 8));
        e_cmp_rm(c, X_R11, R_L, OFS_L_MAXSTACK);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);

        /* Sync L->base, L->top, setcframe_pc(cf, pc_next) from BASE[ra+1]. */
        e_mov_mr(c, R_L, OFS_L_BASE, X_RDX);
        e_mov_mr(c, R_L, OFS_L_TOP, X_R10);
        e_mov_rm_sib(c, X_R11, R_BASE, X_R8, 3, 8);		/* pc_next */
        e_mov_rm(c, X_RCX, R_L, OFS_L_CFRAME);
        e_alu64_ri(c, 4, X_RCX, (int32_t)CFRAME_RAWMASK);
        e_mov_mr(c, X_RCX, CFRAME_OFS_PC, X_R11);
        e_mov32_rr(c, R_KBASE, X_RDI);				/* callee-saved rbp = packed edi! */
        e_mov32_mi(c, R_DISP, OFS_DISP_VMSTATE, (uint32_t)~LJ_VMST_C);
        e_mov_rm(c, X_RAX, X_R9, OFS_CFN_F);
        e_mov_rr(c, R_ARG1, R_L);
        e_call_c_rax(c);
        e_mov_mr(c, R_DISP, OFS_DISP_CUR_L, R_L);
        e_mov32_mi(c, R_DISP, OFS_DISP_VMSTATE, (uint32_t)~LJ_VMST_INTERP);

        /* Clamp nret = (nres > 0 ? nres : 0), compute src = L->top - nret, restore R_BASE & L->base! */
        e_test32_rr(c, X_RAX, X_RAX);
        {
          uint32_t j_pos = e_jcc_rel32(c, MJIT_CC_G);
          e_xor32_rr(c, X_RAX, X_RAX);
          e_patch_here(c, j_pos);
        }
        e_mov_rm(c, X_R8, R_L, OFS_L_TOP);
        e_mov32_rr(c, X_R11, X_RAX);
        e_shl_ri(c, X_R11, 3);
        e_sub_rr(c, X_R8, X_R11);				/* r8 = src = L->top - nret */
        e_mov32_rr(c, X_RCX, R_KBASE);
        e_and32_ri(c, X_RCX, 0xffu);				/* ecx = ra */
        e_mov32_rr(c, X_R11, X_RCX);
        e_shl_ri(c, X_R11, 3);
        e_add_ri(c, X_R11, 16);					/* r11 = (ra+2)*8 */
        e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
        e_sub_rr(c, R_BASE, X_R11);				/* R_BASE = caller_base */
        e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
        e_lea_sib(c, X_R9, R_BASE, X_RCX, 3, 0);		/* r9 = dst = &caller_base[ra] */

        /* Decode nres1 in edx. */
        e_mov32_rr(c, X_RDX, R_KBASE);
        e_shr32_ri(c, X_RDX, 8);
        e_and32_ri(c, X_RDX, 0xffu);
        {
          uint32_t j_cn2, j_cn0, j_cnm, j_c_sync[3], j_c_act, j_c_act_ok;
          /* nres1 == 1 (void call — 0 copies!) */
          e_cmp32_ri(c, X_RDX, 1);
          j_cn2 = e_jcc_rel32(c, MJIT_CC_NE);
          j_c_sync[0] = e_jmp_rel32(c);

          /* nres1 == 2 (1 result wanted) */
          e_patch_here(c, j_cn2);
          e_cmp32_ri(c, X_RDX, 2);
          j_cn0 = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov_ri64(c, X_R11, (uint64_t)-1);
          e_test32_rr(c, X_RAX, X_RAX);
          {
            uint32_t j_cz = e_jcc_rel32(c, MJIT_CC_E);
            e_mov_rm(c, X_R11, X_R8, 0);
            e_patch_here(c, j_cz);
          }
          e_mov_mr(c, X_R9, 0, X_R11);
          j_c_sync[1] = e_jmp_rel32(c);

          /* nres1 == 0 (MULTRET) */
          e_patch_here(c, j_cn0);
          e_test32_rr(c, X_RDX, X_RDX);
          j_cnm = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov_rm(c, X_R10, R_L, OFS_L_CFRAME);
          e_alu64_ri(c, 4, X_R10, (int32_t)CFRAME_RAWMASK);
          e_lea(c, X_R11, X_RAX, 1);
          e_mov32_mr(c, X_R10, CFRAME_OFS_MULTRES, X_R11);
          e_test32_rr(c, X_RAX, X_RAX);
          {
            uint32_t j_cm0 = e_jcc_rel32(c, MJIT_CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov_rm(c, X_R11, X_R8, 0);
            e_mov_mr(c, X_R9, 0, X_R11);
            e_add_ri(c, X_R8, 8);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RAX, 1);
            { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_cm0);
          }
          /* L->top = max(curr_topL(L), dst + nret). */
          e_mov_rm(c, X_R10, R_BASE, -16);
          e_cleartp(c, X_R10);
          e_mov_rm(c, X_R10, X_R10, OFS_FN_PC);
          e_movzx8_rm(c, X_R11, X_R10, OFS_PC2PT_FSZ);
          e_lea_sib(c, X_R10, R_BASE, X_R11, 3, 0);
          e_cmp_rr(c, X_R9, X_R10);
          {
            uint32_t j_le = e_jcc_rel32(c, MJIT_CC_BE);
            e_mov_rr(c, X_R10, X_R9);
            e_patch_here(c, j_le);
          }
          e_mov_mr(c, R_L, OFS_L_TOP, X_R10);
          j_c_act = e_jmp_rel32(c);

          /* nres1 > 2 (fixed multi-result + nil-fill) */
          e_patch_here(c, j_cnm);
          e_sub32_ri(c, X_RDX, 1);				/* want = nres1 - 1 */
          e_cmp32_rr(c, X_RAX, X_RDX);
          {
            uint32_t j_le = e_jcc_rel32(c, MJIT_CC_BE);
            e_mov32_rr(c, X_RAX, X_RDX);
            e_patch_here(c, j_le);
          }
          e_sub32_rr(c, X_RDX, X_RAX);				/* nfill */
          e_test32_rr(c, X_RAX, X_RAX);
          {
            uint32_t j_cd = e_jcc_rel32(c, MJIT_CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov_rm(c, X_R11, X_R8, 0);
            e_mov_mr(c, X_R9, 0, X_R11);
            e_add_ri(c, X_R8, 8);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RAX, 1);
            { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_cd);
          }
          e_test32_rr(c, X_RDX, X_RDX);
          {
            uint32_t j_fd = e_jcc_rel32(c, MJIT_CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov64_mi32(c, X_R9, 0, -1);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RDX, 1);
            { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_fd);
          }
          j_c_sync[2] = e_jmp_rel32(c);

          /* Sync L->top = curr_topL(L) for fixed nres1 != 0. */
          e_patch_here(c, j_c_sync[0]);
          e_patch_here(c, j_c_sync[1]);
          e_patch_here(c, j_c_sync[2]);
          e_mov_rm(c, X_R10, R_BASE, -16);
          e_cleartp(c, X_R10);
          e_mov_rm(c, X_R10, X_R10, OFS_FN_PC);
          e_movzx8_rm(c, X_R11, X_R10, OFS_PC2PT_FSZ);
          e_lea_sib(c, X_R10, R_BASE, X_R11, 3, 0);
          e_mov_mr(c, R_L, OFS_L_TOP, X_R10);

          e_patch_here(c, j_c_act);
          e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
          j_c_act_ok = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov32_rr(c, X_RDX, R_KBASE);
          e_shr32_ri(c, X_RDX, 16);
          e_compute_pc_ptr(c, X_RAX, X_RDX);
          e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
          e_jmp_reg(c, X_RCX);

          e_patch_here(c, j_c_act_ok);
          e_pop(c, R_KBASE);
          e_ret(c);
        }
      }
    }

    /* ---- 9. Pure-x64 LJ_TTAB.__call Metamethod Dispatch (class instantiation!) ---- */
    /* On entry: r8d = ra, r9 = cleartp(BASE[ra]), r11d = sar47(BASE[ra]), edi/esi intact. */
    e_patch_here(c, j_not_fn);
    {
      uint32_t j_mc_found, j_mc_varg, j_mc_shift, j_mc_go;
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RCX, X_R9, OFS_TAB_MT);
      e_test_rr(c, X_RCX, X_RCX);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
      e_test8_mi(c, X_RCX, OFS_TAB_NOMM, (uint8_t)(1u << MM_call));
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_mov_rm(c, X_RDX, R_DISP, OFS_DISP_MM_CALL);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_AE);		/* CF=0 -> no __call */
      e_mov_ri64(c, X_R11, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R11, X_RDX);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R11, X_R10, OFS_NODE_KEY);
        j_mc_found = e_jcc_rel32(c, MJIT_CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_slow[nslow++] = e_jmp_rel32(c);

      e_patch_here(c, j_mc_found);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);		/* r10 = tagged mo */
      e_mov_rr(c, X_R9, X_R10);
      j_slow[nslow++] = e_check_tp_clear(c, X_R9, X_R11, LJ_TFUNC);
      e_cmp8_mi(c, X_R9, OFS_FN_FFID, (uint8_t)FF_LUA);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, X_RCX, X_R9, OFS_FN_PC);		/* rcx = fpc */
      e_mov_rm(c, X_RAX, X_RCX, OFS_PC2PT_ENTRY);
      e_test_rr(c, X_RAX, X_RAX);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
      /* Check BC_JFUNCF / BC_JFUNCV promotion flags. */
      e_movzx8_rm(c, X_R11, X_RCX, 0);
      e_cmp32_ri(c, X_R11, (int32_t)BC_JFUNCF);
      {
        uint32_t j_njf = e_jcc_rel32(c, MJIT_CC_NE);
        e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_njf);
      }
      e_cmp32_ri(c, X_R11, (int32_t)BC_JFUNCV);
      {
        uint32_t j_njv = e_jcc_rel32(c, MJIT_CC_NE);
        e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
        e_patch_here(c, j_njv);
      }
      /* Verify stack headroom BEFORE mutating BASE[] or esi (0-bailout guarantee!). */
      e_lea_sib(c, X_RDX, R_BASE, X_R8, 3, 16);		/* rdx = call_base = &BASE[ra+2] */
      e_test8_mi(c, X_RCX, OFS_PC2PT_FLAGS, (uint8_t)PROTO_VARARG);
      j_mc_varg = e_jcc_rel32(c, MJIT_CC_NE);
      /* Fixed-arg: need call_base + new_nargs*8 == call_base + esi*8 <= maxstack. */
      e_lea_sib(c, X_R11, X_RDX, X_RSI, 3, 0);
      e_cmp_rm(c, X_R11, R_L, OFS_L_MAXSTACK);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);
      j_mc_shift = e_jmp_rel32(c);

      /* Vararg: require !SJ_PROTO_NEEDSARG AND varg_base + framesize*8 <= maxstack. */
      e_patch_here(c, j_mc_varg);
      e_test8_mi(c, X_RCX, OFS_PC2PT_SJFLAGS, (uint8_t)SJ_PROTO_NEEDSARG);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
      e_movzx8_rm(c, X_RAX, X_RCX, OFS_PC2PT_FSZ);
      e_lea_sib(c, X_R11, X_RDX, X_RSI, 3, 16);		/* varg_base after esi++ */
      e_lea_sib(c, X_R11, X_R11, X_RAX, 3, 0);		/* varg_base + framesize*8 */
      e_cmp_rm(c, X_R11, R_L, OFS_L_MAXSTACK);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);

      /* Shift args up by 1 (identical to lj_meta_call): BASE[ra+2]=tab, BASE[ra]=mo, esi++! */
      e_patch_here(c, j_mc_shift);
      e_lea_sib(c, X_RDX, R_BASE, X_R8, 3, 0);		/* rdx = &BASE[ra] */
      e_lea(c, X_RCX, X_RSI, -1);			/* ecx = old_nargs */
      e_test32_rr(c, X_RCX, X_RCX);
      {
        uint32_t j_sh_done = e_jcc_rel32(c, MJIT_CC_E);
        uint32_t lp = (uint32_t)c->len;
        e_mov_rm_sib(c, X_R11, X_RDX, X_RCX, 3, 8);
        e_mov_mr_sib(c, X_RDX, X_RCX, 3, 16, X_R11);
        e_sub32_ri(c, X_RCX, 1);
        { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
        e_patch_here(c, j_sh_done);
      }
      e_mov_rm(c, X_R11, X_RDX, 0);			/* callee_tab */
      e_mov_mr(c, X_RDX, 16, X_R11);			/* BASE[ra+2] = callee_tab */
      e_mov_mr(c, X_RDX, 0, X_R10);			/* BASE[ra] = tagged mo */
      e_add32_ri(c, X_RSI, 1);				/* esi = new nargs1 */
      e_mov_rm(c, X_RCX, X_R9, OFS_FN_PC);		/* reload rcx = fpc */
      e_mov_rm(c, X_RAX, X_RCX, OFS_PC2PT_ENTRY);	/* reload rax = entry */
      j_mc_go = e_jmp_rel32(c);

      /* ---- 10. Pure-x64 Lua Dispatch (STUB_CALLM / PROTO_VARARG / __call / BC_JFUNCF)! ---- */
      /* Preserves CFA = rsp + 16 across `call` by saving packed edi in callee-saved R_KBASE! */
      e_patch_here(c, j_ff_lua);
      e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);
      e_mov_rm(c, X_RCX, X_R9, OFS_FN_PC);
      e_movzx8_rm(c, X_R11, X_RCX, 0);
      e_cmp32_ri(c, X_R11, (int32_t)BC_JFUNCF);
      {
        uint32_t j_is_jf = e_jcc_rel32(c, MJIT_CC_E);
        uint32_t j_njf2, j_keep_t15;
        e_cmp32_ri(c, X_R11, (int32_t)BC_JFUNCV);
        j_njf2 = e_jcc_rel32(c, MJIT_CC_NE);
        e_patch_here(c, j_is_jf);
        e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
        j_keep_t15 = e_jcc_rel32(c, MJIT_CC_NE);
        /* Direct lj_vm_call to Tier-2 BC_JFUNCF / BC_JFUNCV (fixed nres1 > 0, non-coroutine — skips mjit_h_call!). */
        e_test8_mi(c, R_L, OFS_L_CFRAME, (uint8_t)CFRAME_RESUME);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_mov32_rr(c, X_RDX, X_RDI);
        e_shr32_ri(c, X_RDX, 8);
        e_and32_ri(c, X_RDX, 0xffu);				/* edx = nres1 */
        e_test32_rr(c, X_RDX, X_RDX);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);			/* nres1 == 0 -> mjit_h_call */
        e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
        e_lea_sib(c, X_R10, R_BASE, X_R8, 3, 16);		/* r10 = new_base */
        e_lea_sib(c, X_R11, X_R10, X_RSI, 3, -8);		/* r11 = new_base + nargs */
        e_mov_mr(c, R_L, OFS_L_TOP, X_R11);
        e_mov_rm_sib(c, X_R11, R_BASE, X_R8, 3, 8);		/* pc_next from BASE[ra+1] */
        e_mov_rm(c, X_RAX, R_L, OFS_L_CFRAME);
        e_alu64_ri(c, 4, X_RAX, (int32_t)CFRAME_RAWMASK);
        e_mov_mr(c, X_RAX, CFRAME_OFS_PC, X_R11);
        e_mov32_rr(c, R_KBASE, X_RDI);				/* callee-saved rbp = packed edi! */
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_R10);				/* rsi = new_base; edx = nres1 */
        e_call_c(c, (const void *)lj_vm_call);
        e_mov32_mi(c, R_DISP, OFS_DISP_VMSTATE, (uint32_t)~LJ_VMST_INTERP);
        e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
        e_mov_rm(c, X_R10, R_BASE, -16);
        e_cleartp(c, X_R10);
        e_mov_rm(c, X_R10, X_R10, OFS_FN_PC);
        e_movzx8_rm(c, X_R11, X_R10, OFS_PC2PT_FSZ);
        e_lea_sib(c, X_R10, R_BASE, X_R11, 3, 0);
        e_mov_mr(c, R_L, OFS_L_TOP, X_R10);
        e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
        {
          uint32_t j_t2_ok = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov32_rr(c, X_RDX, R_KBASE);
          e_shr32_ri(c, X_RDX, 16);
          e_compute_pc_ptr(c, X_RAX, X_RDX);
          e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
          e_jmp_reg(c, X_RCX);
          e_patch_here(c, j_t2_ok);
        }
        e_pop(c, R_KBASE);
        e_ret(c);
        e_patch_here(c, j_keep_t15);
        e_patch_here(c, j_njf2);
      }
      e_mov_rm(c, X_RAX, X_RCX, OFS_PC2PT_ENTRY);
      e_test_rr(c, X_RAX, X_RAX);
      j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_E);

      e_patch_here(c, j_mc_go);
      {
        uint32_t j_varg_call, j_lua_ret;
        e_test8_mi(c, X_RCX, OFS_PC2PT_FLAGS, (uint8_t)PROTO_VARARG);
        j_varg_call = e_jcc_rel32(c, MJIT_CC_NE);

        /* Fixed-arg Tier-1.5 Lua call (e.g., STUB_CALLM -> c._ctor(obj, ...)!) */
        e_mov32_rr(c, R_KBASE, X_RDI);			/* callee-saved rbp = packed edi! */
        e_lea_sib(c, R_BASE, R_BASE, X_R8, 3, 16);	/* R_BASE = call_base */
        e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
        e_mov32_rr(c, X_RDX, X_RSI);			/* edx = nargs1 */
        e_call_reg(c, X_RAX);
        j_lua_ret = e_jmp_rel32(c);

        /* Vararg Tier-1.5 Lua call (exact BC_IFUNCV FRAME_VARG layout!) */
        e_patch_here(c, j_varg_call);
        e_test8_mi(c, X_RCX, OFS_PC2PT_SJFLAGS, (uint8_t)SJ_PROTO_NEEDSARG);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_NE);
        e_lea_sib(c, X_R10, R_BASE, X_R8, 3, 16);	/* r10 = call_base */
        e_lea_sib(c, X_R11, X_R10, X_RSI, 3, 8);	/* r11 = varg_base = call_base + (nargs1+1)*8 */
        e_movzx8_rm(c, X_RDX, X_RCX, OFS_PC2PT_FSZ);
        e_lea_sib(c, X_RDX, X_R11, X_RDX, 3, 0);
        e_cmp_rm(c, X_RDX, R_L, OFS_L_MAXSTACK);
        j_slow[nslow++] = e_jcc_rel32(c, MJIT_CC_A);

        e_mov32_rr(c, R_KBASE, X_RDI);			/* callee-saved rbp = packed edi! */
        e_mov32_rr(c, X_RDX, X_RSI);
        e_shl_ri(c, X_RDX, 3);
        e_add_ri(c, X_RDX, (int32_t)(FRAME_VARG + 8));	/* rdx = delta | FRAME_VARG */
        e_mov_mr(c, X_R11, -8, X_RDX);
        e_mov_rm(c, X_RDX, X_R10, -16);			/* tagged LFUNC */
        e_mov_mr(c, X_R11, -16, X_RDX);
        e_movzx8_rm(c, X_RDI, X_RCX, OFS_PC2PT_NUMPARAMS);
        e_test32_rr(c, X_RDI, X_RDI);
        {
          uint32_t j_vp_done = e_jcc_rel32(c, MJIT_CC_E);
          uint32_t j_vp_nil, j_vp_end;
          e_mov_rr(c, X_R8, X_R11);			/* dst = varg_base */
          e_lea(c, X_R9, X_R11, -16);			/* src_end = call_base + nargs*8 */
          {
            uint32_t lp = (uint32_t)c->len;
            e_cmp_rr(c, X_R10, X_R9);
            j_vp_nil = e_jcc_rel32(c, MJIT_CC_AE);
            e_mov_rm(c, X_RDX, X_R10, 0);
            e_mov_mr(c, X_R8, 0, X_RDX);
            e_mov64_mi32(c, X_R10, 0, -1);		/* clear old fixarg slot for GC */
            e_add_ri(c, X_R10, 8);
            e_add_ri(c, X_R8, 8);
            e_sub32_ri(c, X_RDI, 1);
            { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
          }
          j_vp_end = e_jmp_rel32(c);
          e_patch_here(c, j_vp_nil);
          {
            uint32_t lp2 = (uint32_t)c->len;
            e_mov64_mi32(c, X_R8, 0, -1);
            e_add_ri(c, X_R8, 8);
            e_sub32_ri(c, X_RDI, 1);
            { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp2); }
          }
          e_patch_here(c, j_vp_end);
          e_patch_here(c, j_vp_done);
        }
        /* Lua 5.1 SJ_PROTO_HASARG (without NEEDSARG): nil-init implicit local 'arg' slot! */
        e_test8_mi(c, X_RCX, OFS_PC2PT_SJFLAGS, (uint8_t)SJ_PROTO_HASARG);
        {
          uint32_t j_noarg = e_jcc_rel32(c, MJIT_CC_E);
          e_movzx8_rm(c, X_RDX, X_RCX, OFS_PC2PT_NUMPARAMS);
          e_mov64_mi32_sib(c, X_R11, X_RDX, 3, 0, -1);
          e_patch_here(c, j_noarg);
        }
        e_mov_rr(c, R_BASE, X_R11);
        e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
        e_mov_ri32(c, X_RDX, 256);
        e_call_reg(c, X_RAX);

        /* Common return handling for BOTH fixed-arg and vararg Lua callees! */
        /* R_BASE = call_base, X_RCX = ret_ofs, X_RAX = nret+1, R_KBASE = packed edi. */
        e_patch_here(c, j_lua_ret);
        {
          uint32_t j_nr1, j_nr2, j_nr0, j_ret_act[4], j_act_ok;
          int nra = 0, ai;
          e_mov32_rr(c, X_R8, R_KBASE);
          e_and32_ri(c, X_R8, 0xffu);			/* r8d = ra */
          e_mov32_rr(c, X_R9, X_R8);
          e_shl_ri(c, X_R9, 3);
          e_add_ri(c, X_R9, 16);			/* r9 = frame_delta = (ra+2)*8 */
          e_mov_rr(c, X_R10, R_BASE);
          e_sub_rr(c, X_R10, X_R9);			/* r10 = caller_base */
          e_mov_mr(c, R_L, OFS_L_BASE, X_R10);		/* Restore L->base BEFORE writing results! */
          e_mov32_rr(c, X_RDX, R_KBASE);
          e_shr32_ri(c, X_RDX, 8);
          e_and32_ri(c, X_RDX, 0xffu);			/* edx = nres1 */

          /* nres1 == 2 (1 result wanted — hottest case!) */
          e_cmp32_ri(c, X_RDX, 2);
          j_nr1 = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov_ri64(c, X_R11, (uint64_t)-1);
          e_cmp32_ri(c, X_RAX, 1);
          {
            uint32_t j_z = e_jcc_rel32(c, MJIT_CC_BE);
            e_mov_rm_sib(c, X_R11, R_BASE, X_RCX, 0, 0);
            e_patch_here(c, j_z);
          }
          e_mov_rr(c, R_BASE, X_R10);
          e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_R11);
          j_ret_act[nra++] = e_jmp_rel32(c);

          /* nres1 == 1 (0 results wanted) */
          e_patch_here(c, j_nr1);
          e_cmp32_ri(c, X_RDX, 1);
          j_nr0 = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov_rr(c, R_BASE, X_R10);
          j_ret_act[nra++] = e_jmp_rel32(c);

          /* nres1 == 0 (MULTRET) */
          e_patch_here(c, j_nr0);
          e_test32_rr(c, X_RDX, X_RDX);
          j_nr2 = e_jcc_rel32(c, MJIT_CC_NE);
          e_mov_rm(c, X_R11, R_L, OFS_L_CFRAME);
          e_alu64_ri(c, 4, X_R11, (int32_t)CFRAME_RAWMASK);
          e_mov32_mr(c, X_R11, CFRAME_OFS_MULTRES, X_RAX);
          e_mov_rr(c, X_R8, R_BASE);
          e_add_rr(c, X_R8, X_RCX);			/* src */
          e_lea(c, X_R9, R_BASE, -16);			/* dst = &caller_base[ra] */
          e_mov_rr(c, R_BASE, X_R10);
          e_sub32_ri(c, X_RAX, 1);
          j_ret_act[nra++] = e_jcc_rel32(c, MJIT_CC_E);
          {
            uint32_t lp = (uint32_t)c->len;
            e_mov_rm(c, X_R11, X_R8, 0);
            e_mov_mr(c, X_R9, 0, X_R11);
            e_add_ri(c, X_R8, 8);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RAX, 1);
            { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
          }
          j_ret_act[nra++] = e_jmp_rel32(c);

          /* nres1 > 2 (fixed multi-result with nil-fill) */
          e_patch_here(c, j_nr2);
          e_mov_rr(c, X_R8, R_BASE);
          e_add_rr(c, X_R8, X_RCX);			/* src */
          e_lea(c, X_R9, R_BASE, -16);			/* dst */
          e_mov_rr(c, R_BASE, X_R10);
          e_sub32_ri(c, X_RDX, 1);			/* want = nres1 - 1 */
          e_sub32_ri(c, X_RAX, 1);			/* nret */
          e_cmp32_rr(c, X_RAX, X_RDX);
          {
            uint32_t j_le = e_jcc_rel32(c, MJIT_CC_BE);
            e_mov32_rr(c, X_RAX, X_RDX);
            e_patch_here(c, j_le);
          }
          e_sub32_rr(c, X_RDX, X_RAX);			/* nfill = want - ncopy */
          e_test32_rr(c, X_RAX, X_RAX);
          {
            uint32_t j_cd = e_jcc_rel32(c, MJIT_CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov_rm(c, X_R11, X_R8, 0);
            e_mov_mr(c, X_R9, 0, X_R11);
            e_add_ri(c, X_R8, 8);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RAX, 1);
            { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_cd);
          }
          e_test32_rr(c, X_RDX, X_RDX);
          {
            uint32_t j_fd = e_jcc_rel32(c, MJIT_CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov64_mi32(c, X_R9, 0, -1);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RDX, 1);
            { uint32_t j = e_jcc_rel32(c, MJIT_CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_fd);
          }

          for (ai = 0; ai < nra; ai++)
            e_patch_here(c, j_ret_act[ai]);
          e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
          j_act_ok = e_jcc_rel32(c, MJIT_CC_NE);
          /* Tier-1.5 deactivated inside callee -> OSR exit to pc_next! */
          e_mov32_rr(c, X_RDX, R_KBASE);
          e_shr32_ri(c, X_RDX, 16);
          e_compute_pc_ptr(c, X_RAX, X_RDX);
          e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
          e_jmp_reg(c, X_RCX);

          e_patch_here(c, j_act_ok);
          e_pop(c, R_KBASE);
          e_ret(c);
        }
      }
    }

    /* Slow path -> mjit_h_call(L, BASE, ra|(nres1<<8), nargs1, pc_next, ic) */
    {
      int si;
      lj_assertX(nslow <= 160, "STUB_CALL j_slow overflow");
      for (si = 0; si < nslow; si++)
        e_patch_here(c, j_slow[si]);
    }
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG5, X_RAX);
    e_mov_rr(c, R_ARG6, R_KBASE);
    e_mov32_rr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_call);
    e_stub_ret_osr(c);
  }

