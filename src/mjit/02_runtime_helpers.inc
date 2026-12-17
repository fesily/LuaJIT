/* ======================================================================== */
/* == Section 2: Runtime C Helpers (All OSR helpers return const BCIns*)  == */
/* ======================================================================== */

static LJ_AINLINE void mjit_sync(lua_State *L, TValue *base, const BCIns *pc_next)
{
  L->base = base;
  L->top = curr_topL(L);
  setcframe_pc(cframe_raw(L->cframe), pc_next);
}

/* Execute a metamethod prepared by lj_meta_* at mm_base (nargs=2 or 3, nres1=1 or 2).
** Returns NULL if ok, or target BCIns* PC to OSR-exit to interpreter. */
static const BCIns *mjit_run_mm(lua_State *L, TValue *mm_base, int nargs, int nres1,
                                int dst_slot, int *cond_out, int want_false,
                                const BCIns *pc_next)
{
  if (cframe_canyield(L->cframe)) {
    L->top = curr_topL(L);
    return pc_next - 1;
  }
  L->top = mm_base + nargs;
  G(L)->sj_mjit_cdepth++;
  lj_vm_call_mjit(L, mm_base, nres1);
  if (G(L)->sj_mjit_cdepth > 0) G(L)->sj_mjit_cdepth--;
  setvmstate(G(L), INTERP);
  if (nres1 == 2) {
    TValue *res = L->top - 1;
    if (cond_out) {
      int truthy = tvistruecond(res);
      *cond_out = want_false ? !truthy : truthy;
    } else if (dst_slot >= 0) {
      copyTV(L, L->base + dst_slot, res);
    }
  }
  L->top = curr_topL(L);
  return G(L)->sj_mjit_active ? NULL : pc_next;
}

/* Stack grow helper called from prologue if BASE + framesize > L->maxstack or budget < 0. */
static TValue *mjit_h_growstack(lua_State *L, TValue *base, uint32_t nargs1,
                                uint32_t framesize, const BCIns *pc_first)
{
  L->base = base;
  L->top = base + (nargs1 > 0 ? nargs1 - 1u : 0u);
  setcframe_pc(cframe_raw(L->cframe), pc_first);
  if (LJ_UNLIKELY(L->sj_call_budget < 0))
    sj_refill_call_budget(L);
  if (L->base + framesize > tvref(L->maxstack))
    lj_state_growstack(L, (int)framesize);
  return L->base;
}

/* Tier-1 -> Tier-2 adaptive function promotion trigger (called when sj_mjit_t2_cnt hits 0). */
static const BCIns *mjit_h_promote_t2(lua_State *L, TValue *base)
{
#if LJ_HASJIT
  global_State *g = G(L);
  jit_State *J = G2J(g);
  GCfunc *fn;
  GCproto *pt;
  const BCIns *bc;
  L->base = base;
  fn = curr_func(L);
  pt = funcproto(fn);
  bc = proto_bc(pt);
  if (!g->sj_mjit_active || J->state != LJ_TRACE_IDLE ||
      g->sj_ccall_depth > 0 ||
      (g->hookmask & (HOOK_GC | HOOK_VMEVENT))) {
    /* Transient busy/GC state: re-arm briefly so promotion is deterministic. */
    if (g->sj_mjit_active && pt->sj_mjit_t2_tries > 0)
      pt->sj_mjit_t2_cnt = 8u;
    return NULL;
  }
  if (bc_op(bc[0]) != BC_FUNCF || (pt->flags & PROTO_NOJIT) ||
      (pt->sj_mjit_flags & SJ_MJIT_F_NO_T2_FUNC) ||
      ((pt->flags & 0xe0u) >= PROTO_CLC_POLY)) {
    pt->sj_mjit_t2_cnt = 0;
    pt->sj_mjit_t2_tries = 0;
    return NULL;
  }
  /* Prologue already padded missing params up to pt->numparams! */
  L->top = base + pt->numparams;
  setcframe_pc(cframe_raw(L->cframe), bc + 1);
  J->L = L;
  lj_trace_hot(J, bc + 1);
  if (J->state != LJ_TRACE_IDLE) {
    /* Allow 1 retry later if this first trace attempt hits a transient abort. */
    if (pt->sj_mjit_t2_tries > 1u) {
      pt->sj_mjit_t2_tries--;
      pt->sj_mjit_t2_cnt = 64u;
    } else {
      pt->sj_mjit_t2_tries = 0;
      pt->sj_mjit_t2_cnt = 0;
    }
    /* OSR-exit at bc + 1 so interpreter records instruction 1..RET into Tier-2! */
    return bc + 1;
  }
  /* Frame compile budget exceeded: re-arm briefly and keep running in Tier-1. */
  if (pt->sj_mjit_t2_tries > 0)
    pt->sj_mjit_t2_cnt = 16u;
#else
  UNUSED(L); UNUSED(base);
#endif
  return NULL;
}

static void mjit_h_prune_tc(lua_State *L, TValue *base)
{
  uint32_t old_len = L->sj_tc_len;
  int32_t slot = (int32_t)((base - 1) - tvref(L->stack));
  while (L->sj_tc_len > 0 && L->sj_tc[L->sj_tc_len - 1].frame_slot >= slot)
    L->sj_tc_len--;
  if (L->sj_tc_len != old_len)
    sj_tc_sync_top(L);
}

static void mjit_h_barrieruv(lua_State *L, TValue *tv)
{
  lj_gc_barrieruv(G(L), tv);
}

static void mjit_h_barriert(lua_State *L, GCtab *t, const TValue *val)
{
  lj_gc_barriert(L, t, val);
}

static void mjit_h_anybarriert(lua_State *L, GCtab *t)
{
  lj_gc_anybarriert(L, t);
}

static void mjit_h_fnew(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t rd, const BCIns *pc_next)
{
  GCproto *child_pt;
  GCfunc *fn;
  mjit_sync(L, base, pc_next);
  child_pt = gco2pt(proto_kgc(curr_proto(L), ~(ptrdiff_t)rd));
  fn = lj_func_newL_gc(L, child_pt, &curr_func(L)->l);
  setfuncV(L, L->base + ra, fn);
}

static void mjit_h_tnew(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t d, const BCIns *pc_next)
{
  GCtab *t;
  mjit_sync(L, base, pc_next);
  lj_gc_check_fixtop(L);
  if (d == 0 || (!G(L)->sj_no_shape && G(L)->sj_tnew_presize &&
                 (d & 0x7ffu) == 0u && (d >> 11) >= 1u && (d >> 11) <= 4u)) {
    t = lj_tab_new_fb(L, pc_next);
  } else {
    uint32_t a = d & 0x7ffu;
    uint32_t h = d >> 11;
    t = lj_tab_new(L, a == 0x7ffu ? 0x801u : a, h);
  }
  settabV(L, L->base + ra, t);
}

static void mjit_h_tdup(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t rd, const BCIns *pc_next)
{
  const GCtab *kt;
  GCtab *t;
  mjit_sync(L, base, pc_next);
  lj_gc_check_fixtop(L);
  kt = gco2tab(proto_kgc(curr_proto(L), ~(ptrdiff_t)rd));
  t = lj_tab_dup(L, kt);
  settabV(L, L->base + ra, t);
}

/* BC_TGETS / BC_GGET slow path (non-table, __index function/chain, or inheritance). */
static const BCIns *mjit_h_tgets(lua_State *L, TValue *base, uint32_t ra_rb_isgget,
                                 GCstr *key, const BCIns *pc_next)
{
  uint32_t ra = ra_rb_isgget & 0xffu;
  uint32_t rb = (ra_rb_isgget >> 8) & 0xffu;
  uint32_t is_gget = (ra_rb_isgget >> 16) & 1u;
  TValue ttmp, ktmp;
  cTValue *to, *tv;
  mjit_sync(L, base, pc_next);
  setstrV(L, &ktmp, key);
  if (is_gget) {
    settabV(L, &ttmp, tabref(curr_func(L)->l.env));
    to = &ttmp;
  } else {
    to = L->base + rb;
  }
  tv = lj_meta_tget(L, to, &ktmp);
  if (tv != NULL) {
    copyTV(L, L->base + ra, tv);
    return NULL;
  }
  return mjit_run_mm(L, L->top, 2, 2, (int)ra, NULL, 0, pc_next);
}

/* BC_TSETS / BC_GSET slow path (new key, tombstone, non-table, or __newindex). */
static const BCIns *mjit_h_tsets(lua_State *L, TValue *base, uint32_t ra_rb_isgset,
                                 GCstr *key, const BCIns *pc_next)
{
  uint32_t ra = ra_rb_isgset & 0xffu;
  uint32_t rb = (ra_rb_isgset >> 8) & 0xffu;
  uint32_t is_gset = (ra_rb_isgset >> 16) & 1u;
  TValue ttmp, ktmp;
  cTValue *to;
  TValue *slot;
  mjit_sync(L, base, pc_next);
  setstrV(L, &ktmp, key);
  if (is_gset) {
    settabV(L, &ttmp, tabref(curr_func(L)->l.env));
    to = &ttmp;
  } else {
    to = L->base + rb;
  }
  int setter_prep = 0;
  slot = sj_meta_tsetv_prop(L, to, &ktmp, L->base + ra,
                            cframe_canyield(L->cframe) ? NULL : &setter_prep);
  if (slot != NULL) {
    copyTV(L, slot, L->base + ra);
    return NULL;
  }
  if (!setter_prep)
    copyTV(L, L->top + 2, L->base + ra);
  return mjit_run_mm(L, L->top, 3, 1, -1, NULL, 0, pc_next);
}

/* BC_TGETB / BC_TGETV / BC_TGETR slow path. */
static const BCIns *mjit_h_tget(lua_State *L, TValue *base, uint32_t ins,
                                const BCIns *pc_next)
{
  BCOp op = bc_op(ins);
  uint32_t ra = bc_a(ins);
  uint32_t rb = bc_b(ins);
  uint32_t rc = bc_c(ins);
  TValue ktmp;
  cTValue *tk, *tv;
  mjit_sync(L, base, pc_next);
  if (op == BC_TGETR) {
    GCtab *t = tabV(L->base + rb);
    int32_t k = lj_num2int(numV(L->base + rc));
    tv = lj_tab_getint(t, k);
    if (tv) copyTV(L, L->base + ra, tv);
    else setnilV(L->base + ra);
    return NULL;
  }
  if (op == BC_TGETB) {
    setnumV(&ktmp, (lua_Number)rc);
    tk = &ktmp;
  } else {
    tk = L->base + rc;
  }
  tv = lj_meta_tget(L, L->base + rb, tk);
  if (tv != NULL) {
    copyTV(L, L->base + ra, tv);
    return NULL;
  }
  return mjit_run_mm(L, L->top, 2, 2, (int)ra, NULL, 0, pc_next);
}

/* BC_TSETB / BC_TSETV / BC_TSETR slow path. */
static const BCIns *mjit_h_tset(lua_State *L, TValue *base, uint32_t ins,
                                const BCIns *pc_next)
{
  BCOp op = bc_op(ins);
  uint32_t ra = bc_a(ins);
  uint32_t rb = bc_b(ins);
  uint32_t rc = bc_c(ins);
  TValue ktmp;
  cTValue *tk;
  TValue *slot;
  mjit_sync(L, base, pc_next);
  if (op == BC_TSETR) {
    GCtab *t = tabV(L->base + rb);
    int32_t k = lj_num2int(numV(L->base + rc));
    slot = lj_tab_setint(L, t, k);
    copyTV(L, slot, L->base + ra);
    lj_gc_barriert(L, t, L->base + ra);
    return NULL;
  }
  if (op == BC_TSETB) {
    setnumV(&ktmp, (lua_Number)rc);
    tk = &ktmp;
  } else {
    tk = L->base + rc;
  }
  int setter_prep = 0;
  slot = sj_meta_tsetv_prop(L, L->base + rb, tk, L->base + ra,
                            cframe_canyield(L->cframe) ? NULL : &setter_prep);
  if (slot != NULL) {
    copyTV(L, slot, L->base + ra);
    return NULL;
  }
  if (!setter_prep)
    copyTV(L, L->top + 2, L->base + ra);
  return mjit_run_mm(L, L->top, 3, 1, -1, NULL, 0, pc_next);
}

static void mjit_h_tsetm(lua_State *L, TValue *base, uint32_t ra,
                         uint32_t d, const BCIns *pc_next)
{
  void *cf = cframe_raw(L->cframe);
  uint32_t multres = cframe_multres_n(cf);
  uint32_t n = multres > 0 ? multres - 1u : 0u;
  GCtab *t;
  uint32_t idx, i;
  L->base = base;
  L->top = curr_topL(L);
  if (base + ra + n > L->top) L->top = base + ra + n;
  setcframe_pc(cf, pc_next);
  if (n == 0) return;
  idx = proto_knumtv(curr_proto(L), d)->u32.lo;
  t = tabV(L->base + ra - 1);
  if (idx + n > t->asize) {
    lj_tab_reasize(L, t, idx + n - 1u);
    t = tabV(L->base + ra - 1);
  }
  {
    TValue *arr = tvref(t->array);
    TValue *src = L->base + ra;
    for (i = 0; i < n; i++)
      copyTV(L, &arr[idx + i], &src[i]);
    lj_gc_anybarriert(L, t);
  }
  L->top = curr_topL(L);
}

static const BCIns *mjit_h_arith(lua_State *L, TValue *base, uint32_t ins,
                                 const BCIns *pc_next)
{
  BCOp op = bc_op(ins);
  uint32_t ra = bc_a(ins);
  cTValue *rb, *rc;
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  if (op >= BC_ADDVN && op <= BC_MODVN) {
    rb = L->base + bc_b(ins);
    rc = proto_knumtv(curr_proto(L), bc_c(ins));
  } else if (op >= BC_ADDNV && op <= BC_MODNV) {
    rb = proto_knumtv(curr_proto(L), bc_c(ins));
    rc = L->base + bc_b(ins);
  } else if (op == BC_UNM) {
    rb = rc = L->base + bc_d(ins);
  } else {
    rb = L->base + bc_b(ins);
    rc = L->base + bc_c(ins);
  }
  mm_base = lj_meta_arith(L, L->base + ra, rb, rc, (BCReg)op);
  if (mm_base == NULL)
    return NULL;
  return mjit_run_mm(L, mm_base, 2, 2, (int)ra, NULL, 0, pc_next);
}

static void mjit_h_bitop(lua_State *L, TValue *base, uint32_t ins,
                         const BCIns *pc_next)
{
  BCOp op = bc_op(ins);
  uint32_t ra = bc_a(ins);
  cTValue *rb, *rc;
  mjit_sync(L, base, pc_next);
  if (op == BC_BNOT) {
    rb = rc = L->base + bc_d(ins);
  } else {
    rb = L->base + bc_b(ins);
    rc = L->base + bc_c(ins);
  }
  lj_meta_bitop(L, L->base + ra, rb, rc, (BCReg)op);
}

static const BCIns *mjit_h_len(lua_State *L, TValue *base, uint32_t ra,
                               uint32_t rd, const BCIns *pc_next)
{
  cTValue *o;
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  o = L->base + rd;
  if (tvisstr(o)) {
    setnumV(L->base + ra, (lua_Number)strV(o)->len);
    return NULL;
  }
  if (tvistab(o)) {
    setnumV(L->base + ra, (lua_Number)lj_tab_len(tabV(o)));
    return NULL;
  }
  mm_base = lj_meta_len(L, o);
  if (mm_base == NULL) {
    setnumV(L->base + ra, (lua_Number)lj_tab_len(tabV(L->base + rd)));
    return NULL;
  }
  return mjit_run_mm(L, mm_base, 2, 2, (int)ra, NULL, 0, pc_next);
}

static const BCIns *mjit_h_cat(lua_State *L, TValue *base, uint32_t ins,
                               const BCIns *pc_next)
{
  uint32_t ra = bc_a(ins);
  uint32_t rb = bc_b(ins);
  uint32_t rc = bc_c(ins);
  int32_t left = (int32_t)(rc - rb);
  mjit_sync(L, base, pc_next);
  while (left > 0) {
    TValue *top = L->base + rb + left;
    TValue *mm_base = lj_meta_cat(L, top, left);
    if (mm_base == NULL) {
      copyTV(L, L->base + ra, L->base + rb);
      return NULL;
    }
    if (cframe_canyield(L->cframe)) {
      L->top = curr_topL(L);
      return pc_next - 1;
    }
    {
      ptrdiff_t cur_slot = (mm_base - 4) - L->base;
      L->top = mm_base + 2;
      G(L)->sj_mjit_cdepth++;
      lj_vm_call_mjit(L, mm_base, 2);
      if (G(L)->sj_mjit_cdepth > 0) G(L)->sj_mjit_cdepth--;
      copyTV(L, L->base + cur_slot, L->top - 1);
      L->top = curr_topL(L);
      left = (int32_t)(cur_slot - (ptrdiff_t)rb);
    }
  }
  copyTV(L, L->base + ra, L->base + rb);
  return G(L)->sj_mjit_active ? NULL : pc_next;
}

/* Returns: 0=fall, 1=jump, 2=OSR_CUR, 3=OSR_NEXT(fall), 4=OSR_NEXT(jump). */
static int mjit_h_equal(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t rd, uint32_t ne, const BCIns *pc_next)
{
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  mm_base = lj_meta_equal(L, gcV(L->base + ra), gcV(L->base + rd), (int)ne);
  if ((uintptr_t)mm_base <= 1u)
    return (int)(uintptr_t)mm_base;
  {
    int want_false = (frame_contf(mm_base - 1) == lj_cont_condf);
    int take = 0;
    const BCIns *osr = mjit_run_mm(L, mm_base, 2, 2, -1, &take, want_false, pc_next);
    if (osr == pc_next - 1) return 2;
    if (osr != NULL) return take ? 4 : 3;
    return take ? 1 : 0;
  }
}

#if LJ_HASFFI
/* Returns: 0=fall, 1=jump, 2=OSR_CUR, 3=OSR_NEXT(fall), 4=OSR_NEXT(jump). */
static int mjit_h_equal_cd(lua_State *L, TValue *base, uint32_t ins,
                           const BCIns *pc_next)
{
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  mm_base = lj_meta_equal_cd(L, (BCIns)ins);
  if ((uintptr_t)mm_base <= 1u)
    return (int)(uintptr_t)mm_base;
  {
    int want_false = (frame_contf(mm_base - 1) == lj_cont_condf);
    int take = 0;
    const BCIns *osr = mjit_run_mm(L, mm_base, 2, 2, -1, &take, want_false, pc_next);
    if (osr == pc_next - 1) return 2;
    if (osr != NULL) return take ? 4 : 3;
    return take ? 1 : 0;
  }
}
#endif

static int mjit_h_comp(lua_State *L, TValue *base, uint32_t ra,
                       uint32_t rd, uint32_t op, const BCIns *pc_next)
{
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  mm_base = lj_meta_comp(L, L->base + ra, L->base + rd, (int)op);
  if ((uintptr_t)mm_base <= 1u)
    return (int)(uintptr_t)mm_base;
  {
    int want_false = (frame_contf(mm_base - 1) == lj_cont_condf);
    int take = 0;
    const BCIns *osr = mjit_run_mm(L, mm_base, 2, 2, -1, &take, want_false, pc_next);
    if (osr == pc_next - 1) return 2;
    if (osr != NULL) return take ? 4 : 3;
    return take ? 1 : 0;
  }
}

static void mjit_h_istype(lua_State *L, TValue *base, uint32_t ra,
                          uint32_t rd, const BCIns *pc_next)
{
  mjit_sync(L, base, pc_next);
  lj_meta_istype(L, (BCReg)ra, (BCReg)rd);
}

static void mjit_h_fori(lua_State *L, TValue *base, uint32_t ra,
                        const BCIns *pc_next)
{
  mjit_sync(L, base, pc_next);
  lj_meta_for(L, L->base + ra);
}

static void mjit_h_varg(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t nres1, uint32_t numparams, const BCIns *pc_next)
{
  void *cf = cframe_raw(L->cframe);
  ptrdiff_t delta = frame_ftsz(base - 1) - FRAME_VARG;
  TValue *src = (TValue *)((char *)base - delta) + numparams;
  TValue *src_end = base - 2;
  ptrdiff_t nvarg = src_end > src ? (src_end - src) : 0;
  L->base = base;
  setcframe_pc(cf, pc_next);
  if (nres1 == 0) {
    cframe_multres(cf) = (uint32_t)(nvarg + 1);
    if (base + ra + nvarg > tvref(L->maxstack)) {
      L->top = base + ra;
      lj_state_growstack(L, (int)nvarg);
      base = L->base;
      src_end = base - 2;
      src = src_end - nvarg;
    }
    {
      ptrdiff_t i;
      for (i = 0; i < nvarg; i++)
        copyTV(L, base + ra + i, src + i);
    }
    L->top = curr_topL(L);
    if (base + ra + nvarg > L->top) L->top = base + ra + nvarg;
  } else {
    ptrdiff_t want = (ptrdiff_t)nres1 - 1;
    ptrdiff_t ncopy = nvarg < want ? nvarg : want;
    ptrdiff_t i;
    for (i = 0; i < ncopy; i++)
      copyTV(L, base + ra + i, src + i);
    for (; i < want; i++)
      setnilV(base + ra + i);
    L->top = curr_topL(L);
  }
}

/* Helper to store nret results (from `src[0..nret-1]`) into caller slots `dst[0..]`,
** honoring nres1 (0 = MULTRET, >0 = fixed nres1-1 slots with nil-fill). */
static LJ_AINLINE void mjit_store_res(lua_State *L, TValue *base, TValue *dst,
                                      uint32_t nres1, const TValue *src, uint32_t nret)
{
  uint32_t i;
  if (nres1 == 0) {
    void *cf = cframe_raw(L->cframe);
    cframe_multres(cf) = nret + 1u;
    for (i = 0; i < nret; i++)
      copyTV(L, dst + i, src + i);
    L->base = base;
    L->top = curr_topL(L);
    if (dst + nret > L->top) L->top = dst + nret;
  } else {
    uint32_t want = nres1 - 1u;
    uint32_t ncopy = nret < want ? nret : want;
    for (i = 0; i < ncopy; i++)
      copyTV(L, dst + i, src + i);
    for (; i < want; i++)
      setnilV(dst + i);
    L->base = base;
  }
}

/* Direct-Bridge per-site IC arg-marshalling signature IDs (0 = uninit/unsupported). */
enum {
  CIC_ARG_NONE = 1,
  CIC_ARG_OUT3 = 2,
  CIC_ARG_NUM1 = 3,
  CIC_ARG_NUM3 = 4,
  CIC_ARG_INT32_1 = 5,
  CIC_ARG_SBOOL_1 = 6,
  CIC_ARG_STR_1 = 7,
  CIC_ARG_STRLEN_1 = 8,
  CIC_ARG_STRHASH_1 = 9,
  CIC_ARG_NUM_OR_STRHASH_1 = 10
};

static uint8_t mjit_classify_direct_ic(const SJDirectEntry *de, uint8_t *out_min_args)
{
  uint8_t sig = 0, req = 1;
  if (!de || !de->native_fn) return 0;
  switch (de->ret_kind) {
  case SJ_DRET_NUM:
  case SJ_DRET_VOID:
  case SJ_DRET_BOOL:
  case SJ_DRET_OPT_BOOL:
  case SJ_DRET_OPT_NUM:
  case SJ_DRET_NUM3:
  case SJ_DRET_NUM2:
    break;
  default:
    return 0;
  }
  if (de->nnative_args < 1 || de->arg_kinds[0] != SJ_DARG_SELF_THIS ||
      de->arg_lua_idx[0] != 0)
    return 0;
  if (de->nnative_args == 1) {
    sig = CIC_ARG_NONE;
    req = 1;
  } else if (de->nnative_args == 2) {
    uint8_t k1 = de->arg_kinds[1];
    if (k1 == SJ_DARG_OUT3_PTR) {
      sig = CIC_ARG_OUT3;
      req = 1;
    } else if (de->arg_lua_idx[1] == 1) {
      req = 2;
      if (k1 == SJ_DARG_NUM) sig = CIC_ARG_NUM1;
      else if (k1 == SJ_DARG_INT32) sig = CIC_ARG_INT32_1;
      else if (k1 == SJ_DARG_STRICT_BOOL) sig = CIC_ARG_SBOOL_1;
      else if (k1 == SJ_DARG_STR_PTR) sig = CIC_ARG_STR_1;
      else if (k1 == SJ_DARG_STR_HASH && de->str_hash_fn) sig = CIC_ARG_STRHASH_1;
      else if (k1 == SJ_DARG_NUM_OR_STRHASH && de->str_hash_fn) sig = CIC_ARG_NUM_OR_STRHASH_1;
    }
  } else if (de->nnative_args == 3) {
    if (de->arg_kinds[1] == SJ_DARG_STR_PTR && de->arg_lua_idx[1] == 1 &&
        de->arg_kinds[2] == SJ_DARG_STR_LEN && de->arg_lua_idx[2] == 1) {
      sig = CIC_ARG_STRLEN_1;
      req = 2;
    }
  } else if (de->nnative_args == 4) {
    if (de->arg_kinds[1] == SJ_DARG_NUM && de->arg_lua_idx[1] == 1 &&
        de->arg_kinds[2] == SJ_DARG_NUM && de->arg_lua_idx[2] == 2 &&
        de->arg_kinds[3] == SJ_DARG_NUM && de->arg_lua_idx[3] == 3) {
      sig = CIC_ARG_NUM3;
      req = 4;
    }
  }
  if (!sig) return 0;
  if ((de->ret_kind == SJ_DRET_NUM3 || de->ret_kind == SJ_DRET_NUM2 ||
       de->ret_kind == SJ_DRET_OPT_NUM) && sig != CIC_ARG_OUT3)
    return 0;
  *out_min_args = (de->min_lua_args > req) ? de->min_lua_args : req;
  return sig;
}

static LJ_AINLINE uint32_t mjit_num_to_u32(double d)
{
#if defined(__x86_64__) || defined(_M_X64)
  /* Hardware 64-bit truncating CVTTSD2SI: matches STUB_CALL_IC bit-for-bit
  ** (preserving uint32_t hashes >= 0x80000000) without C float-cast UB. */
  return (uint32_t)_mm_cvttsd_si64(_mm_set_sd(d));
#else
  if (!(d >= -9223372036854775808.0 && d < 9223372036854775808.0))
    return 0u;
  return (uint32_t)(int64_t)d;
#endif
}

/* Resolve the current registry binding on a Direct-Bridge cache miss. */
static int mjit_try_direct_call(lua_State *L, TValue *base, GCfunc *fn, TValue *args,
                                uint32_t nargs, TValue *dst, uint32_t nres1,
                                const BCIns *pc_next, SJMjitCallIC *ic)
{
  global_State *g = G(L);
  SJMjitState *ms = (SJMjitState *)g->sj_mjit_state;
  const SJDirectEntry *de = NULL;
  GCtab *exp_mt = NULL;
  uint32_t nwant = nres1 > 0 ? nres1 - 1u : 0u;
  uint64_t gpr[4] = { 0, 0, 0, 0 };
  double fpr[4] = { 0.0, 0.0, 0.0, 0.0 };
  double out3[3] = { 0.0, 0.0, 0.0 };
#if LJ_ABI_WIN
  uint32_t fp_mask = 0, i;
#define DC_SET_GPR(v)	do { gpr[i] = (v); } while (0)
#define DC_SET_FPR(v)	do { fpr[i] = (v); fp_mask |= (1u << i); } while (0)
#else
  uint32_t ngpr = 0, nfpr = 0, i;
#define DC_SET_GPR(v)	do { gpr[ngpr++] = (v); } while (0)
#define DC_SET_FPR(v)	do { fpr[nfpr++] = (v); } while (0)
#endif

  if (nres1 == 0 || nwant > 3u || !ms) return 0;

  if (LJ_UNLIKELY(ms->dcache_direct_count != g->sj_direct_count)) {
    memset(ms->dcache, 0, sizeof(ms->dcache));
    ms->dcache_direct_count = g->sj_direct_count;
  }

  /* Fast 256-slot direct cache keyed by (fn->c.f, uv0_key) covering both plain
  ** C functions and DST Luna thunks (match_uv0_lud == 1)! */
  {
    uint64_t uv0_key = (fn->c.nupvalues >= 1 && tvislightud(&fn->c.upvalue[0]))
                       ? fn->c.upvalue[0].u64 : 0ULL;
    uintptr_t h = (uintptr_t)fn->c.f ^ (uintptr_t)(uv0_key * 0x9e3779b97f4a7c15ULL);
    uint32_t slot = (uint32_t)((h >> 4) ^ (h >> 12) ^ (h >> 21)) & MJIT_DCACHE_MASK;
    SJMjitDirectCache *dc = &ms->dcache[slot];
    if (LJ_LIKELY(dc->cfunc == fn->c.f && dc->uv0_key == uv0_key)) {
      de = dc->de;
      if (!de) {
        if (ic && ic->arg_sig == 0 && uv0_key == 0) {
          ic->cfunc = fn->c.f;
          ic->direct_count = g->sj_direct_count;
          ic->arg_sig = 0xffu;
        }
        return 0;	/* Cached negative hit! */
      }
    } else {
      de = sj_direct_lookup(g, fn);
      dc->cfunc = fn->c.f;
      dc->uv0_key = uv0_key;
      dc->de = de;
      if (!de) {
        if (ic && ic->arg_sig == 0 && uv0_key == 0) {
          ic->cfunc = fn->c.f;
          ic->direct_count = g->sj_direct_count;
          ic->arg_sig = 0xffu;
        }
        return 0;
      }
    }
  }

  if (de->ud_mt_len) {
    GCstr *key;
    GCtab *reg;
    cTValue *tv;
    L->base = base;
    L->top = curr_topL(L);
    setcframe_pc(cframe_raw(L->cframe), pc_next);
    key = lj_str_new(L, de->ud_mt_name, de->ud_mt_len);
    reg = tabV(&g->registrytv);
    tv = lj_tab_getstr(reg, key);
    if (!tv || !tvistab(tv)) return 0;
    exp_mt = tabV(tv);
    if (ic) {
      size_t ofs = (const char *)tv - offsetof(Node, val) -
                   (const char *)noderef(reg->node);
      ic->arg_sig = 0;
      if (ofs > UINT32_MAX) {
        ic = NULL;
      } else {
        TValue k;
        setstrV(L, &k, key);
        ic->mt_key = k.u64;
        ic->mt_value = tv->u64;
        ic->mt_hmask = reg->hmask;
        ic->mt_offset = (uint32_t)ofs;
      }
    }
  }
  if (nargs < de->min_lua_args || nargs > de->nlua_args) return 0;
  if (de->nnative_args > 4 || de->ret_kind == SJ_DRET_TAB) return 0;

  for (i = 0; i < de->nnative_args; i++) {
    uint8_t kind = de->arg_kinds[i];
    uint8_t lidx = de->arg_lua_idx[i];
    cTValue *av = (lidx < nargs) ? &args[lidx] : NULL;
    switch (kind) {
    case SJ_DARG_SELF_THIS: {
      GCudata *ud;
      const char *pay;
      void *tp;
      if (!av || !tvisudata(av)) return 0;
      ud = udataV(av);
      if (tabref(ud->metatable) != exp_mt || ud->len < de->min_ud_len) return 0;
      pay = (const char *)uddata(ud);
      if (de->expected_tag &&
          *(void *const *)(pay + de->tag_ofs) != de->expected_tag) return 0;
      tp = *(void *const *)(pay + de->this_ofs);
      if (!tp) return 0;
      DC_SET_GPR((uint64_t)(uintptr_t)tp);
      break;
    }
    case SJ_DARG_NUM:
      if (!av || !tvisnum(av)) return 0;
      DC_SET_FPR(numV(av));
      break;
    case SJ_DARG_INT32:
      if (!av || !tvisnum(av)) return 0;
      DC_SET_GPR((uint64_t)mjit_num_to_u32(numV(av)));
      break;
    case SJ_DARG_BOOL:
      DC_SET_GPR((av && tvistruecond(av)) ? 1u : 0u);
      break;
    case SJ_DARG_STRICT_BOOL:
      if (!av || !tvisbool(av)) return 0;
      DC_SET_GPR(tvistrue(av) ? 1u : 0u);
      break;
    case SJ_DARG_STR_PTR:
      if (!av || !tvisstr(av)) return 0;
      DC_SET_GPR((uint64_t)(uintptr_t)strVdata(av));
      break;
    case SJ_DARG_STR_LEN:
      if (!av || !tvisstr(av)) return 0;
      DC_SET_GPR((uint64_t)strV(av)->len);
      break;
    case SJ_DARG_OPT_STR_PTR:
      if (!av || tvisnil(av)) DC_SET_GPR(0);
      else if (tvisstr(av)) DC_SET_GPR((uint64_t)(uintptr_t)strVdata(av));
      else return 0;
      break;
    case SJ_DARG_TAB_PTR:
      if (!av || !tvistab(av)) return 0;
      DC_SET_GPR((uint64_t)(uintptr_t)tabV(av));
      break;
    case SJ_DARG_OPT_TAB_PTR:
      if (!av || tvisnil(av) || tvisfalse(av)) DC_SET_GPR(0);
      else if (tvistab(av)) DC_SET_GPR((uint64_t)(uintptr_t)tabV(av));
      else return 0;
      break;
    case SJ_DARG_STR_HASH:
      if (!av || !tvisstr(av) || !de->str_hash_fn) return 0;
      DC_SET_GPR((uint64_t)de->str_hash_fn(strVdata(av), strV(av)->len));
      break;
    case SJ_DARG_NUM_OR_STRHASH:
      if (!av) return 0;
      if (tvisnum(av)) DC_SET_GPR((uint64_t)mjit_num_to_u32(numV(av)));
      else if (tvisstr(av) && de->str_hash_fn)
        DC_SET_GPR((uint64_t)de->str_hash_fn(strVdata(av), strV(av)->len));
      else return 0;
      break;
    case SJ_DARG_OUT3_PTR:
      DC_SET_GPR((uint64_t)(uintptr_t)out3);
      break;
    case SJ_DARG_LUA_STATE:
      DC_SET_GPR((uint64_t)(uintptr_t)L);
      break;
    default:
      return 0;
    }
  }
#undef DC_SET_GPR
#undef DC_SET_FPR

  {
    ptrdiff_t base_ofs = (char *)base - (char *)tvref(L->stack);
    ptrdiff_t dst_ofs = (char *)dst - (char *)base;
    L->base = base;
    L->top = curr_topL(L);
    setcframe_pc(cframe_raw(L->cframe), pc_next);

    /* Populate per-site pure-x64 Direct-Bridge IC on first successful match! */
    if (ic) {
      uint8_t eff_min = 1;
      uint8_t asig = mjit_classify_direct_ic(de, &eff_min);
      if (asig != 0 && (!de->match_uv0_lud ||
                        (fn->c.nupvalues >= 1 && tvislightud(&fn->c.upvalue[0])))) {
        ic->arg_sig = 0;	/* Clear first so partial write is never observed. */
        ic->cfunc = fn->c.f;
        ic->native_fn = de->native_fn;
        ic->str_hash_fn = de->str_hash_fn;
        ic->exp_mt = exp_mt;
        ic->expected_tag = de->expected_tag;
        ic->expected_uv0_tv = de->match_uv0_lud ? fn->c.upvalue[0].u64 : 0ULL;
        ic->epoch = g->sj_mjit_gc_epoch;
        ic->direct_count = g->sj_direct_count;
        ic->min_ud_len = de->min_ud_len;
        ic->tag_ofs = de->tag_ofs;
        ic->this_ofs = de->this_ofs;
        ic->ret_kind = de->ret_kind;
        ic->min_lua_args = eff_min;
        ic->max_lua_args = de->nlua_args;
        ic->arg_sig = asig;
      }
    }

#if LJ_ABI_WIN
#define MJIT_WIN64_DCALL(RET, fn, mask, g, f) \
  (((mask) == 0x0u) ? ((RET (*)(uint64_t,uint64_t,uint64_t,uint64_t))(fn))((g)[0],(g)[1],(g)[2],(g)[3]) : \
   ((mask) == 0x1u) ? ((RET (*)(double,uint64_t,uint64_t,uint64_t))(fn))((f)[0],(g)[1],(g)[2],(g)[3]) : \
   ((mask) == 0x2u) ? ((RET (*)(uint64_t,double,uint64_t,uint64_t))(fn))((g)[0],(f)[1],(g)[2],(g)[3]) : \
   ((mask) == 0x3u) ? ((RET (*)(double,double,uint64_t,uint64_t))(fn))((f)[0],(f)[1],(g)[2],(g)[3]) : \
   ((mask) == 0x4u) ? ((RET (*)(uint64_t,uint64_t,double,uint64_t))(fn))((g)[0],(g)[1],(f)[2],(g)[3]) : \
   ((mask) == 0x5u) ? ((RET (*)(double,uint64_t,double,uint64_t))(fn))((f)[0],(g)[1],(f)[2],(g)[3]) : \
   ((mask) == 0x6u) ? ((RET (*)(uint64_t,double,double,uint64_t))(fn))((g)[0],(f)[1],(f)[2],(g)[3]) : \
   ((mask) == 0x7u) ? ((RET (*)(double,double,double,uint64_t))(fn))((f)[0],(f)[1],(f)[2],(g)[3]) : \
   ((mask) == 0x8u) ? ((RET (*)(uint64_t,uint64_t,uint64_t,double))(fn))((g)[0],(g)[1],(g)[2],(f)[3]) : \
   ((mask) == 0x9u) ? ((RET (*)(double,uint64_t,uint64_t,double))(fn))((f)[0],(g)[1],(g)[2],(f)[3]) : \
   ((mask) == 0xau) ? ((RET (*)(uint64_t,double,uint64_t,double))(fn))((g)[0],(f)[1],(g)[2],(f)[3]) : \
   ((mask) == 0xbu) ? ((RET (*)(double,double,uint64_t,double))(fn))((f)[0],(f)[1],(g)[2],(f)[3]) : \
   ((mask) == 0xcu) ? ((RET (*)(uint64_t,uint64_t,double,double))(fn))((g)[0],(g)[1],(f)[2],(f)[3]) : \
   ((mask) == 0xdu) ? ((RET (*)(double,uint64_t,double,double))(fn))((f)[0],(g)[1],(f)[2],(f)[3]) : \
   ((mask) == 0xeu) ? ((RET (*)(uint64_t,double,double,double))(fn))((g)[0],(f)[1],(f)[2],(f)[3]) : \
                      ((RET (*)(double,double,double,double))(fn))((f)[0],(f)[1],(f)[2],(f)[3]))
#endif

    if (de->ret_kind == SJ_DRET_NUM) {
#if LJ_ABI_WIN
      double r = MJIT_WIN64_DCALL(double, de->native_fn, fp_mask, gpr, fpr);
#else
      typedef double (*DFn)(uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double);
      double r = ((DFn)de->native_fn)(gpr[0], gpr[1], gpr[2], gpr[3], fpr[0], fpr[1], fpr[2], fpr[3]);
#endif
      base = (TValue *)((char *)tvref(L->stack) + base_ofs);
      L->base = base;
      L->top = curr_topL(L);
      dst = (TValue *)((char *)base + dst_ofs);
      if (nwant >= 1u) setnumV(&dst[0], r);
      for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
      return 1;
    } else if (de->ret_kind == SJ_DRET_UDATA) {
#if LJ_ABI_WIN
      void *r = MJIT_WIN64_DCALL(void *, de->native_fn, fp_mask, gpr, fpr);
#else
      typedef void *(*PFn)(uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double);
      void *r = ((PFn)de->native_fn)(gpr[0], gpr[1], gpr[2], gpr[3], fpr[0], fpr[1], fpr[2], fpr[3]);
#endif
      base = (TValue *)((char *)tvref(L->stack) + base_ofs);
      L->base = base;
      L->top = curr_topL(L);
      dst = (TValue *)((char *)base + dst_ofs);
      if (!r) return 0;
      if (nwant >= 1u) setudataV(L, &dst[0], (GCudata *)r);
      for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
      return 1;
    } else {
#if LJ_ABI_WIN
      int32_t rc = MJIT_WIN64_DCALL(int32_t, de->native_fn, fp_mask, gpr, fpr);
#else
      typedef int32_t (*IFn)(uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double);
      int32_t rc = ((IFn)de->native_fn)(gpr[0], gpr[1], gpr[2], gpr[3], fpr[0], fpr[1], fpr[2], fpr[3]);
#endif
#if LJ_ABI_WIN
#undef MJIT_WIN64_DCALL
#endif
      base = (TValue *)((char *)tvref(L->stack) + base_ofs);
      L->base = base;
      L->top = curr_topL(L);
      dst = (TValue *)((char *)base + dst_ofs);
      if (rc < 0) return 0;
      switch (de->ret_kind) {
      case SJ_DRET_VOID:
        for (i = 0; i < nwant; i++) setnilV(&dst[i]);
        return 1;
      case SJ_DRET_OPT_NUM:
        if (nwant >= 1u) {
          if (rc > 0) setnumV(&dst[0], out3[0]);
          else setnilV(&dst[0]);
        }
        for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
        return 1;
      case SJ_DRET_BOOL:
        if (nwant >= 1u) setboolV(&dst[0], rc ? 1 : 0);
        for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
        return 1;
      case SJ_DRET_OPT_BOOL:
        if (nwant >= 1u) {
          if (rc == 2) setnilV(&dst[0]);
          else setboolV(&dst[0], rc ? 1 : 0);
        }
        for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
        return 1;
      case SJ_DRET_NUM3:
        for (i = 0; i < nwant; i++) {
          if (i < 3u) setnumV(&dst[i], out3[i]);
          else setnilV(&dst[i]);
        }
        return 1;
      case SJ_DRET_NUM2:
        for (i = 0; i < nwant; i++) {
          if (i < 2u) setnumV(&dst[i], out3[i]);
          else setnilV(&dst[i]);
        }
        return 1;
      default:
        return 0;
      }
    }
  }
}

/* Fast-path dispatcher for the 16+ hottest FF_* builtins (zero C-frame / lj_vm_call!).
** Returns 1 if handled directly, 0 to fall back cleanly to C/lj_vm_call. */
static int mjit_try_ff_fast(lua_State *L, TValue *base, GCfunc *fn, TValue *args,
                            uint32_t nargs, TValue *dst, uint32_t nres1,
                            const BCIns *pc_next)
{
  global_State *g = G(L);
  TValue res[3];
  switch (fn->c.ffid) {
  case FF_table_insert:
    /* Ultra-fast 2-arg table.insert(t, v) inline append (top DST hotspot!). */
    if (nargs == 2u && tvistab(&args[0])) {
      GCtab *t = tabV(&args[0]);
      int32_t idx = (int32_t)lj_tab_len(t) + 1;
      TValue *slot;
      L->base = base;
      L->top = curr_topL(L);
      setcframe_pc(cframe_raw(L->cframe), pc_next);
      slot = lj_tab_setint(L, t, idx);
      copyTV(L, slot, &args[1]);
      if (!tvisnil(slot)) lj_gc_barriert(L, t, slot);
      mjit_store_res(L, base, dst, nres1, NULL, 0u);
      return 1;
    }
    return 0;

  case FF_pairs:
    if (nargs >= 1u && tvistab(&args[0])) {
      /* pairs closure upvalue[0] holds raw untagged GCRef to next(). */
      setfuncV(L, &res[0], &gcref(fn->c.upvalue[0].gcr)->fn);
      copyTV(L, &res[1], &args[0]);
      setnilV(&res[2]);
      mjit_store_res(L, base, dst, nres1, res, 3u);
      return 1;
    }
    return 0;

  case FF_ipairs:
    if (nargs >= 1u && tvistab(&args[0])) {
      setfuncV(L, &res[0], &gcref(fn->c.upvalue[0].gcr)->fn);
      copyTV(L, &res[1], &args[0]);
      setnumV(&res[2], 0.0);
      mjit_store_res(L, base, dst, nres1, res, 3u);
      return 1;
    }
    return 0;

  case FF_ipairs_aux:
    if (nargs >= 2u && tvistab(&args[0]) && tvisnum(&args[1])) {
      int32_t idx = lj_num2int(numV(&args[1])) + 1;
      cTValue *tv = lj_tab_getint(tabV(&args[0]), idx);
      if (tv && !tvisnil(tv)) {
        setnumV(&res[0], (lua_Number)idx);
        copyTV(L, &res[1], tv);
        mjit_store_res(L, base, dst, nres1, res, 2u);
      } else {
        mjit_store_res(L, base, dst, nres1, res, 0u);
      }
      return 1;
    }
    return 0;

  case FF_next:
    if (nargs >= 1u && tvistab(&args[0])) {
      GCtab *t = tabV(&args[0]);
      /* O(1) strided emptiness fast-path for `if next(t) == nil` / `next(t) ~= nil`! */
      if ((nargs == 1u || tvisnil(&args[1])) && nres1 == 2u) {
        uint32_t ra_dst = (uint32_t)(dst - base);
        BCIns cmpins = pc_next[0];
        BCOp cmpop = bc_op(cmpins);
        int is_nil_cmp = ((cmpop == BC_ISEQP || cmpop == BC_ISNEP) &&
                          bc_a(cmpins) == ra_dst && bc_d(cmpins) == 0);
        int is_bool_cmp = ((cmpop == BC_IST || cmpop == BC_ISF) &&
                           bc_d(cmpins) == ra_dst);
        if ((is_nil_cmp || is_bool_cmp) &&
            bc_op(pc_next[1]) == BC_JMP && bc_a(pc_next[1]) <= ra_dst) {
          int ok = 1;
          if (is_bool_cmp) {
            TValue fkey;
            setboolV(&fkey, 0);
            if (!tvisnil(lj_tab_get(L, t, &fkey))) ok = 0;
          }
          if (ok) {
            if (lj_tab_isempty(t)) setnilV(&res[0]);
            else setboolV(&res[0], 1);
            mjit_store_res(L, base, dst, nres1, res, 1u);
            return 1;
          }
        }
      }
      {
        TValue nkey;
        cTValue *kp = (nargs >= 2u) ? &args[1] : (setnilV(&nkey), &nkey);
        int rc = lj_tab_next(t, kp, res);
        if (rc > 0) {
          mjit_store_res(L, base, dst, nres1, res, 2u);
          return 1;
        }
        if (rc == 0) {
          setnilV(&res[0]);
          mjit_store_res(L, base, dst, nres1, res, 1u);
          return 1;
        }
      }
    }
    return 0;

  case FF_table_remove:
    if (nargs >= 1u && nargs <= 2u && tvistab(&args[0])) {
      GCtab *t = tabV(&args[0]);
      int32_t len = (int32_t)lj_tab_len(t);
      int32_t pos = len;
      if (nargs == 2u && !tvisnil(&args[1])) {
        double dp;
        if (!tvisnum(&args[1])) return 0;
        dp = numV(&args[1]);
        if (!(dp >= -2147483648.0 && dp <= 2147483647.0)) return 0;
        pos = lj_num2int(dp);
      }
      if (pos < 1 || pos > len) {
        mjit_store_res(L, base, dst, nres1, res, 0u);
        return 1;
      }
      if ((uint32_t)len < t->asize) {
        TValue *array = tvref(t->array);
        copyTV(L, &res[0], &array[pos]);
        if (pos < len)
          memmove(&array[pos], &array[pos + 1],
                  (size_t)(len - pos) * sizeof(TValue));
        setnilV(&array[len]);
        mjit_store_res(L, base, dst, nres1, res, 1u);
        return 1;
      }
    }
    return 0;

  case FF_type:
    if (nargs >= 1u) {
      uint32_t it = itype(&args[0]);
      if (it < LJ_TISNUM) it = LJ_TISNUM;
      setstrV(L, &res[0], &gcref(fn->c.upvalue[~it].gcr)->str);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_rawget:
    if (nargs >= 2u && tvistab(&args[0])) {
      cTValue *tv = lj_tab_get(L, tabV(&args[0]), &args[1]);
      copyTV(L, &res[0], tv);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_rawset:
    if (nargs >= 3u && tvistab(&args[0]) && !tvisnil(&args[1]) &&
        !(tvisnum(&args[1]) && tvisnan(&args[1]))) {
      GCtab *t = tabV(&args[0]);
      TValue *slot;
      L->base = base;
      L->top = curr_topL(L);
      setcframe_pc(cframe_raw(L->cframe), pc_next);
      slot = lj_tab_set(L, t, &args[1]);
      /* Note: lj_tab_set may trigger GC/rehash, never reallocates L->stack. */
      copyTV(L, slot, &args[2]);
      if (!tvisnil(slot)) {
        lj_gc_barriert(L, t, &args[1]);
        lj_gc_barriert(L, t, slot);
      }
      copyTV(L, &res[0], &args[0]);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_rawequal:
    if (nargs >= 2u) {
      setboolV(&res[0], lj_obj_equal(&args[0], &args[1]));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_getmetatable:
    if (nargs >= 1u) {
      GCtab *mt;
      if (tvistab(&args[0])) mt = tabref(tabV(&args[0])->metatable);
      else if (tvisudata(&args[0])) mt = tabref(udataV(&args[0])->metatable);
      else mt = tabref(basemt_obj(g, &args[0]));
      if (!mt) {
        setnilV(&res[0]);
      } else {
        cTValue *mm = lj_tab_getstr(mt, mmname_str(g, MM_metatable));
        if (mm && !tvisnil(mm)) copyTV(L, &res[0], mm);
        else settabV(L, &res[0], mt);
      }
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_setmetatable:
    if (nargs >= 2u && tvistab(&args[0]) && (tvistab(&args[1]) || tvisnil(&args[1]))) {
      GCtab *t = tabV(&args[0]);
      GCtab *oldmt = tabref(t->metatable);
      if (oldmt) {
        cTValue *mm = lj_tab_getstr(oldmt, mmname_str(g, MM_metatable));
        if (mm && !tvisnil(mm)) return 0;	/* Protected metatable -> throw via lj_vm_call! */
      }
      if (tvistab(&args[1])) {
        GCtab *nmt = tabV(&args[1]);
#if LJ_GC64
        if (sj_tab_is_shaped(nmt)) return 0;
        sj_tab_mark_ever_mt(g, nmt);
        if (sj_tab_is_shaped(t) && !(nmt->sj_fb_voted & SJ_TAB_NO_WEAK_MT)) return 0;
#else
        sj_tab_mark_ever_mt(g, nmt);
#endif
        setgcref(t->metatable, obj2gco(nmt));
        sj_tab_clear_nometa_index(t);
        sj_tab_mark_oop_inst(g, t, nmt);
        lj_gc_objbarriert(L, t, nmt);
      } else {
        setgcrefnull(t->metatable);
        sj_tab_clear_nometa_index(t);
      }
      copyTV(L, &res[0], &args[0]);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_select:
    if (nargs >= 1u) {
      if (tvisstr(&args[0]) && strVdata(&args[0])[0] == '#') {
        setnumV(&res[0], (lua_Number)(nargs - 1u));
        mjit_store_res(L, base, dst, nres1, res, 1u);
        return 1;
      }
      if (tvisnum(&args[0])) {
        int32_t k = lj_num2int(numV(&args[0]));
        if (k < 0) k += (int32_t)nargs;
        if (k >= 1) {
          uint32_t nret = (uint32_t)k < nargs ? (nargs - (uint32_t)k) : 0u;
          /* Copy from args + k to dst (dst <= args, non-overlapping forward!). */
          mjit_store_res(L, base, dst, nres1, &args[k], nret);
          return 1;
        }
      }
    }
    return 0;

  case FF_assert:
    if (nargs >= 1u && tvistruecond(&args[0])) {
      mjit_store_res(L, base, dst, nres1, args, nargs);
      return 1;
    }
    return 0;

  case FF_math_abs:
    if (nargs >= 1u && tvisnum(&args[0])) {
      setnumV(&res[0], fabs(numV(&args[0])));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_math_floor:
    if (nargs >= 1u && tvisnum(&args[0])) {
      setnumV(&res[0], floor(numV(&args[0])));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_math_ceil:
    if (nargs >= 1u && tvisnum(&args[0])) {
      setnumV(&res[0], ceil(numV(&args[0])));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_math_sqrt:
    if (nargs >= 1u && tvisnum(&args[0])) {
      setnumV(&res[0], sqrt(numV(&args[0])));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_math_min:
  case FF_math_max:
    if (nargs >= 1u && tvisnum(&args[0])) {
      double m = numV(&args[0]);
      uint32_t i;
      int is_max = (fn->c.ffid == FF_math_max);
      for (i = 1u; i < nargs; i++) {
        double v;
        if (!tvisnum(&args[i])) return 0;
        v = numV(&args[i]);
        if (is_max ? (v > m) : (v < m)) m = v;
      }
      setnumV(&res[0], m);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_string_lower:
  case FF_string_upper:
    if (nargs >= 1u && tvisstr(&args[0])) {
      GCstr *s;
      L->base = base;
      L->top = curr_topL(L);
      setcframe_pc(cframe_raw(L->cframe), pc_next);
      s = (fn->c.ffid == FF_string_lower)
            ? lj_str_lower_fast(L, strV(&args[0]))
            : lj_str_upper_fast(L, strV(&args[0]));
      setstrV(L, &res[0], s);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  default:
    return 0;
  }
}

/* Non-Tier-1 Call Helper:
**   1. Coroutines -> OSR exit (100% yield/resume parity)
**   2. FF_table_insert (2-arg fast append!) + all 15+ hot FF_* fast paths
**   3. Direct-Bridge C++ leaf intrinsic (cached!)
**   4. Direct C function call for BOTH user C closures (&bc_cfunc_ext) AND
**      all 120+ stdlib LJLIB_CF functions (&bc_cfunc_int) — ZERO lj_vm_call!
**   5. Tier-1 compile trigger for warm Lua callees
**   6. Generic lj_vm_call for Tier-2 BC_JFUNCF / vararg Lua / pcall / __call.
** Returns NULL if OK, or target BCIns* PC for OSR exit. */
static const BCIns *mjit_h_call(lua_State *L, TValue *base, uint32_t ra_nres1,
                                uint32_t nargs1, const BCIns *pc_next,
                                SJMjitCallIC *ic)
{
  uint32_t ra = ra_nres1 & 0xffu;
  uint32_t nres1 = (ra_nres1 >> 8) & 0xffu;
  uint32_t nargs = nargs1 > 0 ? nargs1 - 1u : 0u;
  global_State *g = G(L);
  void *cf = cframe_raw(L->cframe);
  TValue *fn_tv = base + ra;
  TValue *new_base = base + ra + 2;

  if (cframe_canyield(L->cframe)) {
    L->base = base;
    L->top = curr_topL(L);
    return pc_next - 1;
  }

  if (LJ_LIKELY(tvisfunc(fn_tv))) {
    GCfunc *fn = funcV(fn_tv);
    const BCIns *fpc = mref(fn->c.pc, const BCIns);

    /* Fast Path 1: Non-Lua functions (FF_* fast paths, Direct-Bridge, C/LJLIB_CF). */
    if (!isluafunc(fn)) {
      if (LJ_UNLIKELY(L->sj_call_budget < 0)) {
        setframe_pc(new_base - 1, pc_next);
        L->base = new_base;
        L->top = new_base + nargs;
        setcframe_pc(cf, pc_next);
        sj_refill_call_budget(L);
        L->base = base;
        L->top = curr_topL(L);
      }
      /* Hot FF_* builtins (table.insert, pairs, ipairs, ipairs_aux, rawget/set,
      ** get/setmetatable, type, select, rawequal, assert, math.*) — zero C-frame! */
      if (fn->c.ffid != FF_C) {
        if (mjit_try_ff_fast(L, base, fn, new_base, nargs, base + ra, nres1, pc_next))
          return NULL;
      }

      /* Fast Path 2: Any C function (user C closure or stdlib LJLIB_CF like table.remove,
      ** string.find/format/gsub, table.concat, etc.) without lj_vm_call! */
      if (fpc == &g->bc_cfunc_int ||
          (fpc == &g->bc_cfunc_ext && bc_op(g->bc_cfunc_ext) == BC_FUNCC)) {
        int nres;
        ptrdiff_t base_ofs = (char *)base - (char *)tvref(L->stack);
        if (fpc == &g->bc_cfunc_ext && LJ_UNLIKELY(g->sj_direct_count > 0)) {
          if (mjit_try_direct_call(L, base, fn, new_base, nargs, base + ra, nres1, pc_next, ic))
            return g->sj_mjit_active ? NULL : pc_next;
          base = (TValue *)((char *)tvref(L->stack) + base_ofs);
          new_base = base + ra + 2;
          fn = funcV(base + ra);
        }
        setframe_pc(new_base - 1, pc_next);
        L->base = new_base;
        L->top = new_base + nargs;
        setcframe_pc(cf, pc_next);
        if (LJ_UNLIKELY(L->top + LUA_MINSTACK > tvref(L->maxstack))) {
          lj_state_growstack(L, LUA_MINSTACK);
          base = (TValue *)((char *)tvref(L->stack) + base_ofs);
          new_base = base + ra + 2;
          fn = funcV(base + ra);
        }
        setvmstate(g, C);
        nres = fn->c.f(L);
        setgcref(g->cur_L, obj2gco(L));
        setvmstate(g, INTERP);
        new_base = L->base;
        base = new_base - (ra + 2);
        {
          uint32_t nret = (nres > 0) ? (uint32_t)nres : 0u;
          mjit_store_res(L, base, base + ra, nres1, L->top - nret, nret);
          if (nres1 != 0) L->top = curr_topL(L);
        }
        return g->sj_mjit_active ? NULL : pc_next;
      }
    } else if (g->sj_mjit_active) {
      /* Warm Lua callee: compile to Tier-1 if not already compiled/promoted! */
      GCproto *cpt = funcproto(fn);
      if ((bc_op(*fpc) != BC_JFUNCF || (cpt->sj_mjit_flags & SJ_MJIT_F_BRIDGE_ME)) &&
          !cpt->sj_mjit_entry &&
          !(cpt->sj_mjit_flags & SJ_MJIT_F_NO_COMPILE)) {
        if (++cpt->sj_mjit_calls >= g->sj_mjit_hotfunc) {
          L->base = base;
          L->top = curr_topL(L);
          setcframe_pc(cf, pc_next);
          (void)lj_mjit_compile(L, cpt);
        }
      }
    }
  }

  /* Generic Path: Tier-2 BC_JFUNCF traces, vararg/uncompiled Lua, pcall/xpcall, __call. */
  L->base = base;
  L->top = new_base + nargs;
  setcframe_pc(cf, pc_next);
  if (nres1 == 0) {
    ptrdiff_t base_ofs = (char *)base - (char *)tvref(L->stack);
    g->sj_mjit_cdepth++;
    lj_vm_call_mjit(L, new_base, 0);
    if (g->sj_mjit_cdepth > 0) g->sj_mjit_cdepth--;
    setvmstate(g, INTERP);
    base = (TValue *)((char *)tvref(L->stack) + base_ofs);
    {
      TValue *dst = base + ra;
      ptrdiff_t nret = L->top - dst;
      cframe_multres(cf) = (uint32_t)((nret > 0 ? nret : 0) + 1);
    }
    L->base = base;
    if (curr_topL(L) > L->top) L->top = curr_topL(L);
  } else {
    g->sj_mjit_cdepth++;
    lj_vm_call_mjit(L, new_base, (int)nres1);
    if (g->sj_mjit_cdepth > 0) g->sj_mjit_cdepth--;
    setvmstate(g, INTERP);
    L->top = curr_topL(L);
  }
  return g->sj_mjit_active ? NULL : pc_next;
}

static const BCIns *mjit_h_iterc(lua_State *L, TValue *base, uint32_t ra_nres1,
                                 const BCIns *pc_next)
{
  uint32_t ra = ra_nres1 & 0xffu;
  copyTV(L, base + ra, base + ra - 3);
  copyTV(L, base + ra + 2, base + ra - 2);
  copyTV(L, base + ra + 3, base + ra - 1);
  return mjit_h_call(L, base, ra_nres1, 3u, pc_next, NULL);
}

