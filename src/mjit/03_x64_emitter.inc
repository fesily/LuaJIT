/* ======================================================================== */
/* == Section 3: Compact x86-64 Machine-Code Emitter                      == */
/* ======================================================================== */

enum {
  X_RAX = 0, X_RCX = 1, X_RDX = 2, X_RBX = 3,
  X_RSP = 4, X_RBP = 5, X_RSI = 6, X_RDI = 7,
  X_R8  = 8, X_R9  = 9, X_R10 = 10, X_R11 = 11,
  X_R12 = 12, X_R13 = 13, X_R14 = 14, X_R15 = 15
};

enum {
  MJIT_CC_O  = 0x0, MJIT_CC_NO = 0x1,
  MJIT_CC_B  = 0x2, MJIT_CC_AE = 0x3,
  MJIT_CC_E  = 0x4, MJIT_CC_NE = 0x5,
  MJIT_CC_BE = 0x6, MJIT_CC_A  = 0x7,
  MJIT_CC_S  = 0x8, MJIT_CC_NS = 0x9,
  MJIT_CC_P  = 0xa, MJIT_CC_NP = 0xb,
  MJIT_CC_L  = 0xc, MJIT_CC_GE = 0xd,
  MJIT_CC_LE = 0xe, MJIT_CC_G  = 0xf
};

#define R_DISP		X_R14	/* GG->dispatch */
#define R_L		X_R15	/* lua_State *L */
#define R_BASE		X_RBX	/* TValue *BASE */
#define R_KBASE		X_RBP	/* pt->k */

#define R_ARG1		X_RDI
#define R_ARG2		X_RSI
#define R_ARG3		X_RDX
#define R_ARG4		X_RCX
#define R_ARG5		X_R8
#define R_ARG6		X_R9

#define OFS_L_BASE	((int32_t)offsetof(lua_State, base))
#define OFS_L_TOP	((int32_t)offsetof(lua_State, top))
#define OFS_L_MAXSTACK	((int32_t)offsetof(lua_State, maxstack))
#define OFS_L_STACK	((int32_t)offsetof(lua_State, stack))
#define OFS_L_OPENUV	((int32_t)offsetof(lua_State, openupval))
#define OFS_L_CFRAME	((int32_t)offsetof(lua_State, cframe))
#define OFS_L_SJTC	((int32_t)offsetof(lua_State, sj_tc))
#define OFS_L_SJTC_LEN	((int32_t)offsetof(lua_State, sj_tc_len))
#define OFS_L_SJTC_CAP	((int32_t)offsetof(lua_State, sj_tc_cap))
#define OFS_L_SJTC_TOP	((int32_t)offsetof(lua_State, sj_tc_top))
#define OFS_L_STACKSIZE	((int32_t)offsetof(lua_State, stacksize))
#define OFS_L_CALL_BUDGET ((int32_t)offsetof(lua_State, sj_call_budget))
LJ_STATIC_ASSERT(sizeof(SJTailCall) == 8 &&
                 offsetof(SJTailCall, frame_slot) == 0 &&
                 offsetof(SJTailCall, count) == 4);
LJ_STATIC_ASSERT(GG_DISP2HOT >= -128 && GG_DISP2HOT + (int32_t)HOTCOUNT_PCMASK <= 127);

#define OFS_FN_FFID	((int32_t)offsetof(GCfuncL, ffid))
#define OFS_FN_ENV	((int32_t)offsetof(GCfuncL, env))
#define OFS_FN_PC	((int32_t)offsetof(GCfuncL, pc))
#define OFS_FN_TNEWSLOT	((int32_t)offsetof(GCfuncL, sj_tnew_slot))
#define OFS_FN_TNEWPC	((int32_t)offsetof(GCfuncL, sj_tnew_pcoffs))
#define OFS_FN_UVPTR	((int32_t)offsetof(GCfuncL, uvptr))
#define OFS_CFN_NUPVALS	((int32_t)offsetof(GCfuncC, nupvalues))
#define OFS_CFN_F	((int32_t)offsetof(GCfuncC, f))
#define OFS_CFN_UPVALUE0 ((int32_t)offsetof(GCfuncC, upvalue[0]))

#define OFS_UD_LEN	((int32_t)offsetof(GCudata, len))
#define OFS_UD_MT	((int32_t)offsetof(GCudata, metatable))

#define OFS_UV_CLOSED	((int32_t)offsetof(GCupval, closed))
#define OFS_UV_V	((int32_t)offsetof(GCupval, v))

#define OFS_TAB_MARKED	((int32_t)offsetof(GCtab, marked))
#define OFS_TAB_NOMM	((int32_t)offsetof(GCtab, nomm))
#define OFS_TAB_SJFLAGS	((int32_t)offsetof(GCtab, sj_fb_voted))
#define OFS_TAB_FBSLOT	((int32_t)offsetof(GCtab, sj_fb_slot))
#define OFS_TAB_FBGEN	((int32_t)offsetof(GCtab, sj_fb_gen))
#define OFS_TAB_ARRAY	((int32_t)offsetof(GCtab, array))
#define OFS_TAB_MT	((int32_t)offsetof(GCtab, metatable))
#define OFS_TAB_NODE	((int32_t)offsetof(GCtab, node))
#define OFS_TAB_ASIZE	((int32_t)offsetof(GCtab, asize))
#define OFS_TAB_HMASK	((int32_t)offsetof(GCtab, hmask))
#define OFS_TAB_FREETOP_OFS ((int32_t)offsetof(GCtab, sj_freetop_ofs))
#define OFS_TAB_BLOOM	((int32_t)offsetof(GCtab, sj_str_bloom))

#define OFS_SHAPE_NKEYS	((int32_t)offsetof(SJShape, nkeys))
#define OFS_SHAPE_HMASK	((int32_t)offsetof(SJShape, hash_mask))
#define OFS_SHAPE_KEYS	((int32_t)offsetof(SJShape, keys))
#define OFS_SHAPE_SLOTHASH ((int32_t)offsetof(SJShape, slot_hash))
#define OFS_SHAPE_INLINE0 ((int32_t)offsetof(SJShape, inline_keys))

#define OFS_FB_TAG	((int32_t)offsetof(SJTNewFB, tag))
#define OFS_FB_TPL_ID	((int32_t)offsetof(SJTNewFB, tpl_id))
#define OFS_FB_HBITS	((int32_t)offsetof(SJTNewFB, hbits))
#define OFS_FB_AIDX	((int32_t)offsetof(SJTNewFB, asize_idx))
#define OFS_FB_GEN	((int32_t)offsetof(SJTNewFB, gen))
#define OFS_FB_TPL_ST	((int32_t)offsetof(SJTNewFB, tpl_state))
LJ_STATIC_ASSERT(sizeof(SJTNewFB) == 32);

#define OFS_GGETIC_ENV	((int32_t)offsetof(SJMjitGGetIC, env))
#define OFS_GGETIC_NODE	((int32_t)offsetof(SJMjitGGetIC, node_base))
#define OFS_GGETIC_HMASK ((int32_t)offsetof(SJMjitGGetIC, hmask))
#define OFS_GGETIC_OFS	((int32_t)offsetof(SJMjitGGetIC, node_ofs))

#define OFS_TIC_HMASK	((int32_t)offsetof(SJMjitIC, hmask))
#define OFS_TIC_OFS	((int32_t)offsetof(SJMjitIC, node_ofs))
#define OFS_TIC_MT	((int32_t)offsetof(SJMjitIC, mt))
#define OFS_TIC_MT_HMASK ((int32_t)offsetof(SJMjitIC, mt_hmask))
#define OFS_TIC_MT_OFS	((int32_t)offsetof(SJMjitIC, mt_node_ofs))

#define OFS_CIC_CFUNC	((int32_t)offsetof(SJMjitCallIC, cfunc))
#define OFS_CIC_NATFN	((int32_t)offsetof(SJMjitCallIC, native_fn))
#define OFS_CIC_STRHASH	((int32_t)offsetof(SJMjitCallIC, str_hash_fn))
#define OFS_CIC_EXPMT	((int32_t)offsetof(SJMjitCallIC, exp_mt))
#define OFS_CIC_EXPTAG	((int32_t)offsetof(SJMjitCallIC, expected_tag))
#define OFS_CIC_UV0TV	((int32_t)offsetof(SJMjitCallIC, expected_uv0_tv))
#define OFS_CIC_EPOCH	((int32_t)offsetof(SJMjitCallIC, epoch))
#define OFS_CIC_DCNT	((int32_t)offsetof(SJMjitCallIC, direct_count))
#define OFS_CIC_MINUDLEN ((int32_t)offsetof(SJMjitCallIC, min_ud_len))
#define OFS_CIC_TAGOFS	((int32_t)offsetof(SJMjitCallIC, tag_ofs))
#define OFS_CIC_THISOFS	((int32_t)offsetof(SJMjitCallIC, this_ofs))
#define OFS_CIC_ARGSIG	((int32_t)offsetof(SJMjitCallIC, arg_sig))
#define OFS_CIC_RETKIND	((int32_t)offsetof(SJMjitCallIC, ret_kind))
#define OFS_CIC_MINARGS	((int32_t)offsetof(SJMjitCallIC, min_lua_args))
#define OFS_CIC_MAXARGS	((int32_t)offsetof(SJMjitCallIC, max_lua_args))

#define OFS_NODE_VAL	((int32_t)offsetof(Node, val))
#define OFS_NODE_KEY	((int32_t)offsetof(Node, key))
#define OFS_NODE_NEXT	((int32_t)offsetof(Node, next))
LJ_STATIC_ASSERT(sizeof(Node) == 24);

#define OFS_STR_SID	((int32_t)offsetof(GCstr, sid))
#define OFS_STR_LEN	((int32_t)offsetof(GCstr, len))
#define OFS_STR_HASHALG	((int32_t)offsetof(GCstr, hashalg))
#define OFS_GCH_NEXTGC	((int32_t)offsetof(GChead, nextgc))
#define OFS_GCH_MARKED	((int32_t)offsetof(GChead, marked))
#define OFS_PT_FLAGS	((int32_t)offsetof(GCproto, flags))
#define OFS_PT_SIZEUV	((int32_t)offsetof(GCproto, sizeuv))
#define OFS_PT_UV	((int32_t)offsetof(GCproto, uv))
#define OFS_UV_IMMUTABLE ((int32_t)offsetof(GCupval, immutable))
#define OFS_UV_DHASH	((int32_t)offsetof(GCupval, dhash))
#define OFS_UV_PREV	((int32_t)offsetof(GCupval, prev))
#define OFS_UV_NEXT	((int32_t)offsetof(GCupval, next))
#define OFS_UV_TV	((int32_t)offsetof(GCupval, tv))
#define OFS_DISP_UVHEAD \
  (GG_DISP2G + (int32_t)offsetof(global_State, uvhead))
LJ_STATIC_ASSERT(sizeof(GCupval) == 48);
LJ_STATIC_ASSERT(offsetof(GCupval, immutable) == offsetof(GChead, marked) + 3);
#define OFS_DISP_GC_ROOT \
  (GG_DISP2G + (int32_t)offsetof(global_State, gc.root))
#define OFS_DISP_GC_WHITE \
  (GG_DISP2G + (int32_t)offsetof(global_State, gc.currentwhite))
#define OFS_DISP_YOUNG_OBJS \
  (GG_DISP2G + (int32_t)offsetof(global_State, gcgen.young_objs))
#define OFS_DISP_PROF_ALLOC \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prof_alloc_on))
#ifdef SJ_USE_SLAB
#define OFS_DISP_SLAB_BINS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_slab.bins))
#define OFS_SBIN_FREECNT ((int32_t)offsetof(SJSlabBin, free_cnt))
#define OFS_SBIN_BUMP	 ((int32_t)offsetof(SJSlabBin, bump))
#define OFS_SBIN_BUMPEND ((int32_t)offsetof(SJSlabBin, bump_end))
LJ_STATIC_ASSERT(sizeof(SJSlabBin) == 32);
#endif

#define OFS_PC2PT_NUMPARAMS ((int32_t)offsetof(GCproto, numparams) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_SJFLAGS ((int32_t)offsetof(GCproto, sj_flags) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_FLAGS	((int32_t)offsetof(GCproto, flags) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_FSZ	((int32_t)offsetof(GCproto, framesize) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_ENTRY	((int32_t)offsetof(GCproto, sj_mjit_entry) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_MFLAGS ((int32_t)offsetof(GCproto, sj_mjit_flags) - (int32_t)sizeof(GCproto))

#define OFS_DISP_ACTIVE	(GG_DISP2G + (int32_t)offsetof(global_State, sj_mjit_active))
#define OFS_DISP_BC_CFUNC_INT \
  (GG_DISP2G + (int32_t)offsetof(global_State, bc_cfunc_int))
#define OFS_DISP_BC_CFUNC_EXT \
  (GG_DISP2G + (int32_t)offsetof(global_State, bc_cfunc_ext))
#define OFS_DISP_CUR_L \
  (GG_DISP2G + (int32_t)offsetof(global_State, cur_L))
#define OFS_DISP_VMSTATE \
  (GG_DISP2G + (int32_t)offsetof(global_State, vmstate))
#define OFS_DISP_DIRECT_CNT \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_direct_count))
#define OFS_DISP_GC_EPOCH \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_mjit_gc_epoch))
#define OFS_DISP_HOT	GG_DISP2HOT
#define OFS_DISP_HOOKMASK \
  (GG_DISP2G + (int32_t)offsetof(global_State, hookmask))
#define OFS_DISP_REGISTRY \
  (GG_DISP2G + (int32_t)offsetof(global_State, registrytv))
#define OFS_DISP_MM_METATABLE \
  (GG_DISP2G + (int32_t)offsetof(global_State, gcroot[GCROOT_MMNAME + MM_metatable]))
#define OFS_DISP_MM_CALL \
  (GG_DISP2G + (int32_t)offsetof(global_State, gcroot[GCROOT_MMNAME + MM_call]))
#define OFS_DISP_MM_MODE \
  (GG_DISP2G + (int32_t)offsetof(global_State, gcroot[GCROOT_MMNAME + MM_mode]))
#define OFS_DISP_TNEW_PRESIZE \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tnew_presize))
#define OFS_DISP_TNEW_TPL_DIS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tnew_tpl_disabled))
#define OFS_DISP_TNEW_FB \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tnew_fb))
#define OFS_DISP_TPL_POOL \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tpl_pool))
#define OFS_DISP_TPL_CLOCK \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tpl_clock))
#define OFS_DISP_PROP_OK \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_builtins_ok))
#define OFS_DISP_MT2_EPOCH \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_mt2_index_epoch))
#define OFS_DISP_G_STD_ENV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_g_std_env))
#define OFS_DISP_G_STD_EPOCH \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_g_std_epoch))
#define OFS_DISP_PROP_PKEY \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_pkey))
#define OFS_DISP_PROP_SRG \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_s_rg))
#define OFS_DISP_PROP_SRS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_s_rs))
#define OFS_DISP_PROP_SGM \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_s_gm))
#define OFS_DISP_PROP_ENV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_env))
#define OFS_DISP_PROP_ENVNODE \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_env_node))
#define OFS_DISP_PROP_ENVHMASK \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_env_hmask))
#define OFS_DISP_PROP_RGOFS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_rawget_ofs))
#define OFS_DISP_PROP_RSOFS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_rawset_ofs))
#define OFS_DISP_PROP_GMOFS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_getmt_ofs))
#define OFS_DISP_PROP_RGTV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_rawget_tv))
#define OFS_DISP_PROP_RSTV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_rawset_tv))
#define OFS_DISP_PROP_GMTV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_getmt_tv))
#define OFS_DISP_GC_TOTAL \
  (GG_DISP2G + (int32_t)offsetof(global_State, gc.total))
#define OFS_DISP_GC_THRESH \
  (GG_DISP2G + (int32_t)offsetof(global_State, gc.threshold))

typedef struct MjitFixup {
  uint32_t patch_pos;
  uint32_t target_bc;
} MjitFixup;

typedef struct MjitStubFixup {
  uint32_t patch_pos;
  uint8_t stub_id;
} MjitStubFixup;

typedef struct MjitColdJmp {
  uint32_t patch_pos;
  uint32_t target_off;
} MjitColdJmp;

typedef struct MjitCtx {
  lua_State *L;
  GCproto *pt;
  const BCIns *bc;
  uint32_t sizebc;
  uint8_t *buf;
  size_t len;
  size_t cap;
  int oom;
  int32_t *bc_off;
  uint8_t *is_target;
  MjitFixup *fixups;
  uint32_t nfixups;
  uint32_t capfixups;
  MjitStubFixup *sfixups;
  uint32_t nsfixups;
  uint32_t capsfixups;
  /* Per-function cold tail section (appended after hot bytecode stream). */
  uint8_t *cold_buf;
  size_t cold_len;
  size_t cold_cap;
  MjitStubFixup *cold_sfixups;
  uint32_t ncold_sfixups;
  uint32_t capcold_sfixups;
  MjitColdJmp *h2c_fixups;
  uint32_t nh2c;
  uint32_t caph2c;
  MjitColdJmp *c2h_fixups;
  uint32_t nc2h;
  uint32_t capc2h;
  int use_cold;		/* Outline rel32 slow paths to cold_buf only for looping protos. */
#if LJ_ABI_WIN
  int in_stubs;		/* 1 while emitting shared arena stubs (direct rel32 to STUB_WIN64_CCALL). */
  uint32_t win64_ccall_off;
#endif
  int rax_slot;		/* Basic-block slot carry: slot currently live in X_RAX (-1 = none). */
  SJMjitGGetIC *gget_ics;
  uint32_t gget_ic_next;
  SJMjitCallIC *call_ics;
  uint32_t call_ic_next;
  SJMjitIC *tab_ics;
  uint32_t tab_ic_next;
} MjitCtx;

static void m_grow(MjitCtx *c, size_t need)
{
  size_t ncap = c->cap ? c->cap * 2u : 2048u;
  uint8_t *nb;
  while (ncap < c->len + need) ncap *= 2u;
  nb = (uint8_t *)realloc(c->buf, ncap);
  if (!nb) { c->oom = 1; return; }
  c->buf = nb;
  c->cap = ncap;
}

static LJ_AINLINE void m_u8(MjitCtx *c, uint8_t b)
{
  if (LJ_UNLIKELY(c->len + 1 > c->cap)) { m_grow(c, 1); if (c->oom) return; }
  c->buf[c->len++] = b;
}

static LJ_AINLINE void m_u16(MjitCtx *c, uint16_t v)
{
  if (LJ_UNLIKELY(c->len + 2 > c->cap)) { m_grow(c, 2); if (c->oom) return; }
  memcpy(c->buf + c->len, &v, 2);
  c->len += 2;
}

static LJ_AINLINE void m_u32(MjitCtx *c, uint32_t v)
{
  if (LJ_UNLIKELY(c->len + 4 > c->cap)) { m_grow(c, 4); if (c->oom) return; }
  memcpy(c->buf + c->len, &v, 4);
  c->len += 4;
}

static LJ_AINLINE void m_u64(MjitCtx *c, uint64_t v)
{
  if (LJ_UNLIKELY(c->len + 8 > c->cap)) { m_grow(c, 8); if (c->oom) return; }
  memcpy(c->buf + c->len, &v, 8);
  c->len += 8;
}

static LJ_AINLINE void m_rex(MjitCtx *c, int w, int r, int x, int b)
{
  uint8_t rex = (uint8_t)(0x40u | ((w ? 1u : 0u) << 3) |
                          (((r >> 3) & 1u) << 2) |
                          (((x >> 3) & 1u) << 1) |
                          ((b >> 3) & 1u));
  if (rex != 0x40u) m_u8(c, rex);
}

static void m_modrm_disp(MjitCtx *c, int reg, int base, int32_t disp)
{
  int r = reg & 7;
  int b = base & 7;
  if (disp == 0 && b != 5) {
    m_u8(c, (uint8_t)((0 << 6) | (r << 3) | b));
    if (b == 4) m_u8(c, 0x24);
  } else if (disp >= -128 && disp <= 127) {
    m_u8(c, (uint8_t)((1 << 6) | (r << 3) | b));
    if (b == 4) m_u8(c, 0x24);
    m_u8(c, (uint8_t)(int8_t)disp);
  } else {
    m_u8(c, (uint8_t)((2 << 6) | (r << 3) | b));
    if (b == 4) m_u8(c, 0x24);
    m_u32(c, (uint32_t)disp);
  }
}

static void m_modrm_sib(MjitCtx *c, int reg, int base, int idx, int scale, int32_t disp)
{
  int r = reg & 7;
  int b = base & 7;
  int x = idx & 7;
  uint8_t sib = (uint8_t)((scale << 6) | (x << 3) | b);
  if (disp == 0 && b != 5) {
    m_u8(c, (uint8_t)((0 << 6) | (r << 3) | 4));
    m_u8(c, sib);
  } else if (disp >= -128 && disp <= 127) {
    m_u8(c, (uint8_t)((1 << 6) | (r << 3) | 4));
    m_u8(c, sib);
    m_u8(c, (uint8_t)(int8_t)disp);
  } else {
    m_u8(c, (uint8_t)((2 << 6) | (r << 3) | 4));
    m_u8(c, sib);
    m_u32(c, (uint32_t)disp);
  }
}

static LJ_AINLINE void m_modrm_rr(MjitCtx *c, int reg, int rm)
{
  m_u8(c, (uint8_t)(0xc0u | ((reg & 7) << 3) | (rm & 7)));
}

static void e_push(MjitCtx *c, int r) { if (r >= 8) m_u8(c, 0x41); m_u8(c, (uint8_t)(0x50 + (r & 7))); }
static void e_pop(MjitCtx *c, int r)  { if (r >= 8) m_u8(c, 0x41); m_u8(c, (uint8_t)(0x58 + (r & 7))); }
static void e_ret(MjitCtx *c)         { m_u8(c, 0xc3); }

static void e_mov_rr(MjitCtx *c, int dst, int src)
{
  if (dst == src) return;
  m_rex(c, 1, src, 0, dst); m_u8(c, 0x89); m_modrm_rr(c, src, dst);
}

static void e_mov32_rr(MjitCtx *c, int dst, int src)
{
  m_rex(c, 0, src, 0, dst); m_u8(c, 0x89); m_modrm_rr(c, src, dst);
}

static void e_mov_ri32(MjitCtx *c, int dst, uint32_t imm)
{
  if (imm == 0) {
    m_rex(c, 0, dst, 0, dst); m_u8(c, 0x31); m_modrm_rr(c, dst, dst);
  } else {
    m_rex(c, 0, 0, 0, dst); m_u8(c, (uint8_t)(0xb8 + (dst & 7))); m_u32(c, imm);
  }
}

static void e_mov_ri64(MjitCtx *c, int dst, uint64_t imm)
{
  if (imm == 0) {
    e_mov_ri32(c, dst, 0);
  } else if (imm <= 0x7fffffffULL) {
    e_mov_ri32(c, dst, (uint32_t)imm);
  } else if ((int64_t)imm >= -0x80000000LL && (int64_t)imm < 0) {
    m_rex(c, 1, 0, 0, dst); m_u8(c, 0xc7); m_modrm_rr(c, 0, dst); m_u32(c, (uint32_t)(int32_t)(int64_t)imm);
  } else {
    m_rex(c, 1, 0, 0, dst); m_u8(c, (uint8_t)(0xb8 + (dst & 7))); m_u64(c, imm);
  }
}

static void e_mov_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 1, dst, 0, base); m_u8(c, 0x8b); m_modrm_disp(c, dst, base, disp);
}

static void e_not32_r(MjitCtx *c, int r)
{
  m_rex(c, 0, 0, 0, r); m_u8(c, 0xf7); m_modrm_rr(c, 2, r);
}

static void e_cmp64_mi32_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int32_t imm)
{
  m_rex(c, 1, 0, idx, base); m_u8(c, 0x81); m_modrm_sib(c, 7, base, idx, scale, disp);
  m_u32(c, (uint32_t)imm);
}

static void e_mov_rm_sib(MjitCtx *c, int dst, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 1, dst, idx, base); m_u8(c, 0x8b); m_modrm_sib(c, dst, base, idx, scale, disp);
}

static void e_mov32_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 0, dst, 0, base); m_u8(c, 0x8b); m_modrm_disp(c, dst, base, disp);
}

static void e_mov32_rm_sib(MjitCtx *c, int dst, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 0, dst, idx, base); m_u8(c, 0x8b); m_modrm_sib(c, dst, base, idx, scale, disp);
}

static void e_movzx8_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 0, dst, 0, base); m_u8(c, 0x0f); m_u8(c, 0xb6); m_modrm_disp(c, dst, base, disp);
}

static void e_movzx8_rm_sib(MjitCtx *c, int dst, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 0, dst, idx, base); m_u8(c, 0x0f); m_u8(c, 0xb6); m_modrm_sib(c, dst, base, idx, scale, disp);
}

static void e_movzx16_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 0, dst, 0, base); m_u8(c, 0x0f); m_u8(c, 0xb7); m_modrm_disp(c, dst, base, disp);
}

static void e_prefetch_t0(MjitCtx *c, int base)
{
  /* prefetcht0 [base] (0F 18 /1); never faults on NULL. */
  m_rex(c, 0, 0, 0, base);
  m_u8(c, 0x0f); m_u8(c, 0x18);
  m_modrm_disp(c, 1, base, 0);
}

static void e_mov_mr(MjitCtx *c, int base, int32_t disp, int src)
{
  m_rex(c, 1, src, 0, base); m_u8(c, 0x89); m_modrm_disp(c, src, base, disp);
}

static void e_mov_mr_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int src)
{
  m_rex(c, 1, src, idx, base); m_u8(c, 0x89); m_modrm_sib(c, src, base, idx, scale, disp);
}

static void e_mov32_mr(MjitCtx *c, int base, int32_t disp, int src)
{
  m_rex(c, 0, src, 0, base); m_u8(c, 0x89); m_modrm_disp(c, src, base, disp);
}

static void e_mov32_mr_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int src)
{
  m_rex(c, 0, src, idx, base); m_u8(c, 0x89); m_modrm_sib(c, src, base, idx, scale, disp);
}

static void e_mov64_mi32(MjitCtx *c, int base, int32_t disp, int32_t imm)
{
  m_rex(c, 1, 0, 0, base); m_u8(c, 0xc7); m_modrm_disp(c, 0, base, disp); m_u32(c, (uint32_t)imm);
}

static void e_mov32_mi(MjitCtx *c, int base, int32_t disp, uint32_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0xc7); m_modrm_disp(c, 0, base, disp); m_u32(c, imm);
}

static void e_mov32_mi_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, uint32_t imm)
{
  m_rex(c, 0, 0, idx, base); m_u8(c, 0xc7); m_modrm_sib(c, 0, base, idx, scale, disp); m_u32(c, imm);
}

static void e_add32_mi_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int8_t imm)
{
  m_rex(c, 0, 0, idx, base); m_u8(c, 0x83); m_modrm_sib(c, 0, base, idx, scale, disp); m_u8(c, (uint8_t)imm);
}

static void e_mov64_mi32_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int32_t imm)
{
  m_rex(c, 1, 0, idx, base); m_u8(c, 0xc7); m_modrm_sib(c, 0, base, idx, scale, disp); m_u32(c, (uint32_t)imm);
}

static void e_mov8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0xc6); m_modrm_disp(c, 0, base, disp); m_u8(c, imm);
}

static void e_mov8_mr(MjitCtx *c, int base, int32_t disp, int src)
{
  if (src >= 4 || base >= 8) m_rex(c, 0, src, 0, base);
  m_u8(c, 0x88); m_modrm_disp(c, src, base, disp);
}

static void e_or8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0x80); m_modrm_disp(c, 1, base, disp); m_u8(c, imm);
}

static void e_and8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0x80); m_modrm_disp(c, 4, base, disp); m_u8(c, imm);
}

static void e_lea(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 1, dst, 0, base); m_u8(c, 0x8d); m_modrm_disp(c, dst, base, disp);
}

static void e_lea_sib(MjitCtx *c, int dst, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 1, dst, idx, base); m_u8(c, 0x8d); m_modrm_sib(c, dst, base, idx, scale, disp);
}

static void e_alu64_ri(MjitCtx *c, int ext, int dst, int32_t imm)
{
  m_rex(c, 1, 0, 0, dst);
  if (imm >= -128 && imm <= 127) {
    m_u8(c, 0x83); m_modrm_rr(c, ext, dst); m_u8(c, (uint8_t)(int8_t)imm);
  } else {
    m_u8(c, 0x81); m_modrm_rr(c, ext, dst); m_u32(c, (uint32_t)imm);
  }
}

static void e_alu32_ri(MjitCtx *c, int ext, int dst, int32_t imm)
{
  m_rex(c, 0, 0, 0, dst);
  if (imm >= -128 && imm <= 127) {
    m_u8(c, 0x83); m_modrm_rr(c, ext, dst); m_u8(c, (uint8_t)(int8_t)imm);
  } else {
    m_u8(c, 0x81); m_modrm_rr(c, ext, dst); m_u32(c, (uint32_t)imm);
  }
}

static void e_add_ri(MjitCtx *c, int r, int32_t imm)   { if (imm) e_alu64_ri(c, 0, r, imm); }
static void e_sub_ri(MjitCtx *c, int r, int32_t imm)   { if (imm) e_alu64_ri(c, 5, r, imm); }
static void e_cmp_ri(MjitCtx *c, int r, int32_t imm)   { e_alu64_ri(c, 7, r, imm); }
static void e_add32_ri(MjitCtx *c, int r, int32_t imm) { if (imm) e_alu32_ri(c, 0, r, imm); }
static void e_sub32_ri(MjitCtx *c, int r, int32_t imm) { if (imm) e_alu32_ri(c, 5, r, imm); }
static void e_cmp32_ri(MjitCtx *c, int r, int32_t imm) { e_alu32_ri(c, 7, r, imm); }
static void e_and32_ri(MjitCtx *c, int r, uint32_t imm)
{
  m_rex(c, 0, 0, 0, r); m_u8(c, 0x81); m_modrm_rr(c, 4, r); m_u32(c, imm);
}

static void e_mul3_reg(MjitCtx *c, int r)
{
  m_rex(c, 1, r, r, r); m_u8(c, 0x8d); m_modrm_sib(c, r, r, r, 1, 0);
}

static void e_add_rr(MjitCtx *c, int dst, int src)   { m_rex(c, 1, src, 0, dst); m_u8(c, 0x01); m_modrm_rr(c, src, dst); }
static void e_sub_rr(MjitCtx *c, int dst, int src)   { m_rex(c, 1, src, 0, dst); m_u8(c, 0x29); m_modrm_rr(c, src, dst); }
static void e_add32_rr(MjitCtx *c, int dst, int src) { m_rex(c, 0, src, 0, dst); m_u8(c, 0x01); m_modrm_rr(c, src, dst); }
static void e_sub32_rr(MjitCtx *c, int dst, int src) { m_rex(c, 0, src, 0, dst); m_u8(c, 0x29); m_modrm_rr(c, src, dst); }
static void e_and32_rr(MjitCtx *c, int dst, int src) { m_rex(c, 0, src, 0, dst); m_u8(c, 0x21); m_modrm_rr(c, src, dst); }
static void e_or_rr(MjitCtx *c, int dst, int src)    { m_rex(c, 1, src, 0, dst); m_u8(c, 0x09); m_modrm_rr(c, src, dst); }
static void e_or32_rr(MjitCtx *c, int dst, int src)  { m_rex(c, 0, src, 0, dst); m_u8(c, 0x09); m_modrm_rr(c, src, dst); }
static void e_cmp_rr(MjitCtx *c, int r1, int r2)     { m_rex(c, 1, r2, 0, r1); m_u8(c, 0x39); m_modrm_rr(c, r2, r1); }
static void e_cmp32_rr(MjitCtx *c, int r1, int r2)   { m_rex(c, 0, r2, 0, r1); m_u8(c, 0x39); m_modrm_rr(c, r2, r1); }
static void e_test_rr(MjitCtx *c, int r1, int r2)    { m_rex(c, 1, r2, 0, r1); m_u8(c, 0x85); m_modrm_rr(c, r2, r1); }
static void e_test32_rr(MjitCtx *c, int r1, int r2)  { m_rex(c, 0, r2, 0, r1); m_u8(c, 0x85); m_modrm_rr(c, r2, r1); }
static void e_xor_rr(MjitCtx *c, int dst, int src)   { m_rex(c, 1, src, 0, dst); m_u8(c, 0x31); m_modrm_rr(c, src, dst); }
static void e_xor32_rr(MjitCtx *c, int dst, int src) { m_rex(c, 0, src, 0, dst); m_u8(c, 0x31); m_modrm_rr(c, src, dst); }
static void e_rol32_ri(MjitCtx *c, int r, uint8_t imm) { m_rex(c, 0, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 0, r); m_u8(c, imm); }

/* Register-register 32-bit BT/BTS: bit_reg is masked mod 32 cleanly! */
static void e_bt32_rr(MjitCtx *c, int val_reg, int bit_reg)
{
  m_rex(c, 0, bit_reg, 0, val_reg); m_u8(c, 0x0f); m_u8(c, 0xa3); m_modrm_rr(c, bit_reg, val_reg);
}

static void e_bts32_rr(MjitCtx *c, int val_reg, int bit_reg)
{
  m_rex(c, 0, bit_reg, 0, val_reg); m_u8(c, 0x0f); m_u8(c, 0xab); m_modrm_rr(c, bit_reg, val_reg);
}

static void e_add_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 1, dst, 0, base); m_u8(c, 0x03); m_modrm_disp(c, dst, base, disp);
}

static void e_sub_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 1, dst, 0, base); m_u8(c, 0x2b); m_modrm_disp(c, dst, base, disp);
}

static void e_cmp_rm(MjitCtx *c, int reg, int base, int32_t disp)
{
  m_rex(c, 1, reg, 0, base); m_u8(c, 0x3b); m_modrm_disp(c, reg, base, disp);
}

static void e_cmp_rm_sib(MjitCtx *c, int reg, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 1, reg, idx, base); m_u8(c, 0x3b); m_modrm_sib(c, reg, base, idx, scale, disp);
}

static void e_cmp32_rm(MjitCtx *c, int reg, int base, int32_t disp)
{
  m_rex(c, 0, reg, 0, base); m_u8(c, 0x3b); m_modrm_disp(c, reg, base, disp);
}

static void e_cmp64_mi32(MjitCtx *c, int base, int32_t disp, int32_t imm)
{
  m_rex(c, 1, 0, 0, base);
  if (imm >= -128 && imm <= 127) {
    m_u8(c, 0x83); m_modrm_disp(c, 7, base, disp); m_u8(c, (uint8_t)(int8_t)imm);
  } else {
    m_u8(c, 0x81); m_modrm_disp(c, 7, base, disp); m_u32(c, (uint32_t)imm);
  }
}

static void e_cmp32_mi(MjitCtx *c, int base, int32_t disp, int32_t imm)
{
  m_rex(c, 0, 0, 0, base);
  if (imm >= -128 && imm <= 127) {
    m_u8(c, 0x83); m_modrm_disp(c, 7, base, disp); m_u8(c, (uint8_t)(int8_t)imm);
  } else {
    m_u8(c, 0x81); m_modrm_disp(c, 7, base, disp); m_u32(c, (uint32_t)imm);
  }
}

static void e_cmp16_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_u8(c, 0x66); m_rex(c, 0, 0, 0, base); m_u8(c, 0x83);
  m_modrm_disp(c, 7, base, disp); m_u8(c, imm);
}

static void e_sub16_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_u8(c, 0x66); m_rex(c, 0, 0, 0, base); m_u8(c, 0x83);
  m_modrm_disp(c, 5, base, disp); m_u8(c, imm);
}

static void e_sub32_mi(MjitCtx *c, int base, int32_t disp, int8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0x83);
  m_modrm_disp(c, 5, base, disp); m_u8(c, (uint8_t)imm);
}

static void e_test32_mi(MjitCtx *c, int base, int32_t disp, int32_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0xf7);
  m_modrm_disp(c, 0, base, disp); m_u32(c, (uint32_t)imm);
}

static void e_mov16_mi_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, uint16_t imm)
{
  m_u8(c, 0x66); m_rex(c, 0, 0, idx, base); m_u8(c, 0xc7);
  m_modrm_sib(c, 0, base, idx, scale, disp); m_u16(c, imm);
}

static void e_cmp8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0x80); m_modrm_disp(c, 7, base, disp); m_u8(c, imm);
}

static void e_test8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0xf6); m_modrm_disp(c, 0, base, disp); m_u8(c, imm);
}

static void e_shl_ri(MjitCtx *c, int r, uint8_t cnt)   { m_rex(c, 1, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 4, r); m_u8(c, cnt); }
static void e_shr_ri(MjitCtx *c, int r, uint8_t cnt)   { m_rex(c, 1, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 5, r); m_u8(c, cnt); }
static void e_sar_ri(MjitCtx *c, int r, uint8_t cnt)   { m_rex(c, 1, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 7, r); m_u8(c, cnt); }
static void e_shr32_ri(MjitCtx *c, int r, uint8_t cnt) { m_rex(c, 0, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 5, r); m_u8(c, cnt); }

static void e_cleartp(MjitCtx *c, int r) { e_shl_ri(c, r, 17); e_shr_ri(c, r, 17); }

/* Use short branches in bounded straight-line sequences. If an emitter
** grows past the limit, reject the method instead of truncating a jump. */
static uint32_t e_branch8(MjitCtx *c, int cc)
{
  m_u8(c, (uint8_t)(cc < 0 ? 0xeb : 0x70 + cc));
  m_u8(c, 0);
  return (uint32_t)c->len;
}

static void e_patch8_here(MjitCtx *c, uint32_t pos)
{
  if (c->len - pos > 127u) c->oom = 1;
  if (!c->oom) c->buf[pos-1] = (uint8_t)(c->len-pos);
}

static uint32_t e_jmp_rel32(MjitCtx *c)
{
  m_u8(c, 0xe9);
  { uint32_t pos = (uint32_t)c->len; m_u32(c, 0); return pos; }
}

static uint32_t e_jcc_rel32(MjitCtx *c, int cc)
{
  m_u8(c, 0x0f); m_u8(c, (uint8_t)(0x80 + cc));
  { uint32_t pos = (uint32_t)c->len; m_u32(c, 0); return pos; }
}

static void e_patch_rel32(MjitCtx *c, uint32_t pos, uint32_t target)
{
  int32_t rel = (int32_t)target - (int32_t)(pos + 4u);
  if (!c->oom) memcpy(c->buf + pos, &rel, 4);
}

static void e_patch_here(MjitCtx *c, uint32_t pos)
{
  e_patch_rel32(c, pos, (uint32_t)c->len);
}

static void e_call_reg(MjitCtx *c, int r) { m_rex(c, 0, 0, 0, r); m_u8(c, 0xff); m_modrm_rr(c, 2, r); }
static void e_jmp_reg(MjitCtx *c, int r)  { m_rex(c, 0, 0, 0, r); m_u8(c, 0xff); m_modrm_rr(c, 4, r); }

static void e_call_stub(MjitCtx *c, uint8_t stub_id);

/* Unified C-helper call boundary:
** - POSIX SysV: direct `call rax` (R_ARG1..R_ARG6 already in rdi..r9).
** - Win64: 5B `call rel32` to shared per-arena STUB_WIN64_CCALL, which adapts
**   R_ARG1..R_ARG6 -> Win64 rcx/rdx/r8/r9/[rsp+32]/[rsp+40] with 32B shadow space,
**   16B stack alignment, and full Win64 SEH RUNTIME_FUNCTION unwind metadata. */
static void e_call_c_rax(MjitCtx *c)
{
#if LJ_ABI_WIN
  if (c->in_stubs) {
    int32_t rel;
    m_u8(c, 0xe8);
    rel = (int32_t)c->win64_ccall_off - (int32_t)(c->len + 4u);
    m_u32(c, (uint32_t)rel);
  } else {
    e_call_stub(c, STUB_WIN64_CCALL);
  }
#else
  e_call_reg(c, X_RAX);
#endif
}

static void e_call_c(MjitCtx *c, const void *fn)
{
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)fn);
  e_call_c_rax(c);
}

#if defined(SJ_USE_SLAB) && LJ_HASJIT
/* Call vm_x64.dasc slab fast allocators (non-throwing, preserve rbp/rdi/rsi/r14/r15).
** On Win64, vm_x64.dasc expects DISPATCH in rbx whereas MJIT holds R_DISP in r14
** and R_BASE in rbx; save R_BASE in callee-saved R_KBASE (already pushed by stub). */
static void e_call_vm_slab(MjitCtx *c, const void *fn)
{
#if LJ_ABI_WIN
  e_mov_rr(c, R_KBASE, R_BASE);
  e_mov_rr(c, X_RBX, R_DISP);
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)fn);
  e_call_reg(c, X_RAX);
  e_mov_rr(c, R_BASE, R_KBASE);
#else
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)fn);
  e_call_reg(c, X_RAX);
#endif
}
#endif

static void e_movsd_xm(MjitCtx *c, int xmm, int base, int32_t disp)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, xmm, 0, base); m_u8(c, 0x0f); m_u8(c, 0x10);
  m_modrm_disp(c, xmm, base, disp);
}

static void e_movsd_mx(MjitCtx *c, int base, int32_t disp, int xmm)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, xmm, 0, base); m_u8(c, 0x0f); m_u8(c, 0x11);
  m_modrm_disp(c, xmm, base, disp);
}

static void e_sd_op_xm(MjitCtx *c, uint8_t op, int xmm, int base, int32_t disp)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, xmm, 0, base); m_u8(c, 0x0f); m_u8(c, op);
  m_modrm_disp(c, xmm, base, disp);
}

static void e_ucomisd_xm(MjitCtx *c, int xmm, int base, int32_t disp)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0x66); m_rex(c, 0, xmm, 0, base); m_u8(c, 0x0f); m_u8(c, 0x2e);
  m_modrm_disp(c, xmm, base, disp);
}

static void e_ucomisd_xx(MjitCtx *c, int x1, int x2)
{
  lj_assertX(x1 >= 0 && x1 < 6 && x2 >= 0 && x2 < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0x66); m_rex(c, 0, x1, 0, x2); m_u8(c, 0x0f); m_u8(c, 0x2e);
  m_modrm_rr(c, x1, x2);
}

static void e_cvttsd2si32_rx(MjitCtx *c, int gpr, int xmm)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, gpr, 0, xmm); m_u8(c, 0x0f); m_u8(c, 0x2c);
  m_modrm_rr(c, gpr, xmm);
}

static void e_cvttsd2si64_rx(MjitCtx *c, int gpr, int xmm)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 1, gpr, 0, xmm); m_u8(c, 0x0f); m_u8(c, 0x2c);
  m_modrm_rr(c, gpr, xmm);
}

static void e_cvtsi2sd32_xr(MjitCtx *c, int xmm, int gpr)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, xmm, 0, gpr); m_u8(c, 0x0f); m_u8(c, 0x2a);
  m_modrm_rr(c, xmm, gpr);
}

static void e_movq_xr(MjitCtx *c, int xmm, int gpr)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0x66); m_rex(c, 1, xmm, 0, gpr); m_u8(c, 0x0f); m_u8(c, 0x6e);
  m_modrm_rr(c, xmm, gpr);
}

/* ======================================================================== */
/* == Section 4: Out-of-Line Shared Stub Generator (1x per 2 MB Arena!)   == */
/* ======================================================================== */

static uint32_t e_check_num_reg(MjitCtx *c, int reg, int tmp)
{
  e_mov_rr(c, tmp, reg);
  e_sar_ri(c, tmp, 47);
  e_cmp32_ri(c, tmp, (int32_t)LJ_TISNUM);
  return e_jcc_rel32(c, MJIT_CC_AE);
}

static uint32_t e_check_num_slot(MjitCtx *c, uint32_t slot, int tmp)
{
  e_mov_rm(c, tmp, R_BASE, (int32_t)(slot * 8u));
  e_sar_ri(c, tmp, 47);
  e_cmp32_ri(c, tmp, (int32_t)LJ_TISNUM);
  return e_jcc_rel32(c, MJIT_CC_AE);
}

static uint32_t e_check_tp_clear(MjitCtx *c, int reg, int tmp, uint32_t tp)
{
  e_mov_rr(c, tmp, reg);
  e_cleartp(c, reg);
  e_sar_ri(c, tmp, 47);
  e_cmp32_ri(c, tmp, (int32_t)tp);
  return e_jcc_rel32(c, MJIT_CC_NE);
}

/* Compute `dst = cleartp([R_BASE-16])->pc + (pc_idx_reg * 4)` where pc_idx_reg is 32-bit zero-ext! */
static void e_compute_pc_ptr(MjitCtx *c, int dst, int pc_idx_reg)
{
  e_mov_rm(c, dst, R_BASE, -16);
  e_cleartp(c, dst);
  e_mov_rm(c, dst, dst, OFS_FN_PC);
  e_lea_sib(c, dst, dst, pc_idx_reg, 2, 0);	/* dst = bc + pc_idx_reg*4 */
}

/* Common stub epilogue after calling a C helper returning `const BCIns *osr_pc` in RAX. */
static void e_stub_ret_osr(MjitCtx *c)
{
  uint32_t j_osr;
  e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
  e_test_rr(c, X_RAX, X_RAX);
  j_osr = e_jcc_rel32(c, MJIT_CC_NE);
  e_pop(c, R_KBASE);
  e_ret(c);
  e_patch_here(c, j_osr);
  e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
  e_jmp_reg(c, X_RCX);
}

/* Common stub epilogue after calling a void C helper that may grow L->stack. */
static void e_stub_ret_reload(MjitCtx *c)
{
  e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
  e_pop(c, R_KBASE);
  e_ret(c);
}

static void e_align16(MjitCtx *c)
{
  while ((c->len & 15u) != 0) m_u8(c, 0x90);
}

/* 2-insn fast-path (cmp+jne) to invalidate g->sj_prop_builtins_ok when writing
** rawget/rawset/getmetatable on _G from Tier-1 STUB_GSET / STUB_TSETS / STUB_TSETV. */
static void e_check_prop_env_inval(MjitCtx *c, int tab_reg, int str_reg)
{
  uint32_t j_notenv, j_m1, j_m2, j_nomatch, j_nomt;
  e_test8_mi(c, tab_reg, OFS_TAB_SJFLAGS, (uint8_t)(SJ_TAB_IS_MT2 | SJ_TAB_EVER_MT));
  j_nomt = e_jcc_rel32(c, MJIT_CC_E);
  {
    uint32_t j_no_mt2, j_no_emt;
    e_test8_mi(c, tab_reg, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_IS_MT2);
    j_no_mt2 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov8_mi(c, R_DISP, OFS_DISP_MT2_EPOCH, 1);
    e_patch_here(c, j_no_mt2);
    e_test8_mi(c, tab_reg, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_EVER_MT);
    j_no_emt = e_jcc_rel32(c, MJIT_CC_E);
    e_or8_mi(c, str_reg, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_MT);
    e_cmp_rm(c, str_reg, R_DISP, OFS_DISP_MM_MODE);
    {
      uint32_t j_not_mode = e_jcc_rel32(c, MJIT_CC_NE);
      e_and8_mi(c, tab_reg, OFS_TAB_SJFLAGS, (uint8_t)~SJ_TAB_NO_WEAK_MT);
      e_patch_here(c, j_not_mode);
    }
    e_patch_here(c, j_no_emt);
  }
  e_patch_here(c, j_nomt);
  {
    uint32_t j_already_oop, j_no_meta, j_no_oop, j_done;
    e_test8_mi(c, str_reg, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_OOP_INST);
    j_already_oop = e_jcc_rel32(c, MJIT_CC_NE);
    e_mov_rm(c, X_R11, tab_reg, OFS_TAB_MT);
    e_test_rr(c, X_R11, X_R11);
    j_no_meta = e_jcc_rel32(c, MJIT_CC_E);
    e_movzx8_rm(c, X_R11, X_R11, OFS_TAB_SJFLAGS);
    e_and32_ri(c, X_R11, (int32_t)(SJ_TAB_EVER_MT | SJ_TAB_OOP_MT));
    e_cmp32_ri(c, X_R11, (int32_t)(SJ_TAB_EVER_MT | SJ_TAB_OOP_MT));
    j_no_oop = e_jcc_rel32(c, MJIT_CC_NE);
    e_or8_mi(c, str_reg, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_OOP_INST);
    j_done = e_jmp_rel32(c);
    e_patch_here(c, j_no_meta);
    e_patch_here(c, j_no_oop);
    e_or8_mi(c, tab_reg, OFS_TAB_FBSLOT + 1, (uint8_t)(SJ_TAB_UNMARKED_OOP >> 8));
    e_patch_here(c, j_already_oop);
    e_patch_here(c, j_done);
  }
  e_cmp_rm(c, tab_reg, R_DISP, OFS_DISP_PROP_ENV);
  j_notenv = e_jcc_rel32(c, MJIT_CC_NE);
  e_cmp_rm(c, str_reg, R_DISP, OFS_DISP_PROP_SRG);
  j_m1 = e_jcc_rel32(c, MJIT_CC_E);
  e_cmp_rm(c, str_reg, R_DISP, OFS_DISP_PROP_SRS);
  j_m2 = e_jcc_rel32(c, MJIT_CC_E);
  e_cmp_rm(c, str_reg, R_DISP, OFS_DISP_PROP_SGM);
  j_nomatch = e_jcc_rel32(c, MJIT_CC_NE);
  e_patch_here(c, j_m1);
  e_patch_here(c, j_m2);
  e_mov8_mi(c, R_DISP, OFS_DISP_PROP_OK, 0);
  e_patch_here(c, j_notenv);
  e_patch_here(c, j_nomatch);
  {
    /* R31A-P5b: Invalidate sj_g_std_epoch when writing a watched stdlib key on _G. */
    uint32_t j_ng1, j_ng2;
    e_cmp_rm(c, tab_reg, R_DISP, OFS_DISP_G_STD_ENV);
    j_ng1 = e_jcc_rel32(c, MJIT_CC_NE);
    e_test8_mi(c, str_reg, OFS_STR_HASHALG, (uint8_t)SJ_STR_STD_GKEY);
    j_ng2 = e_jcc_rel32(c, MJIT_CC_E);
    e_mov8_mi(c, R_DISP, OFS_DISP_G_STD_EPOCH, 1);
    e_patch_here(c, j_ng1);
    e_patch_here(c, j_ng2);
  }
}

/* Leaf predicates with exactly one result can return straight to the
** caller. Ordinary C functions may yield, mutate or return any number
** of values. Leave their tail-call semantics entirely to the VM. */
static const BCIns *mjit_h_predicate(lua_State *L, TValue *base, const BCIns *pc)
{
  uint32_t ra = bc_a(*pc);
  global_State *g = G(L);
  GCfunc *fn = funcV(&base[ra]);
  const SJDirectEntry *de;
  cTValue *mt;
  GCudata *ud;
  GCstr *key;
  const char *pay;
  void *tp;
  int32_t rc;
  if (!g->sj_mjit_active || g->hookmask || !L->cframe ||
      cframe_canyield(L->cframe) || gcref(L->openupval) ||
      mref(fn->c.pc, const BCIns) != &g->bc_cfunc_ext ||
      bc_op(g->bc_cfunc_ext) != BC_FUNCC || !tvisudata(&base[ra+2]))
    return pc;
  de = sj_direct_lookup(g, fn);
  if (!de || de->ret_kind != SJ_DRET_BOOL || !(de->flags & SJ_DCALL_PURE_READ) ||
      de->nlua_args != 1 || de->nnative_args != 1 ||
      de->arg_kinds[0] != SJ_DARG_SELF_THIS)
    return pc;
  mjit_sync(L, base, pc+1);
  ud = udataV(&base[ra+2]);
  key = lj_str_new(L, de->ud_mt_name, de->ud_mt_len);
  mt = lj_tab_getstr(tabV(&g->registrytv), key);
  if (!mt || !tvistab(mt) || tabref(ud->metatable) != tabV(mt) ||
      ud->len < de->min_ud_len)
    return pc;
  pay = (const char *)uddata(ud);
  if (de->expected_tag &&
      memcmp(pay + de->tag_ofs, &de->expected_tag, sizeof(void *)) != 0)
    return pc;
  memcpy(&tp, pay + de->this_ofs, sizeof(tp));
  if (!tp) return pc;
  rc = ((int32_t (*)(void *))de->native_fn)(tp);
  if (rc < 0) return pc;
  setboolV(base, rc != 0);
  return NULL;
}

static void e_emit_return(MjitCtx *c, int is_vararg);

