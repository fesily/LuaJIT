/*
** Metamethod handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#define lj_meta_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_buf.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_meta.h"
#include "lj_frame.h"
#include "lj_bc.h"
#include "lj_vm.h"
#include "lj_strscan.h"
#include "lj_strfmt.h"
#include "lj_lib.h"
#ifdef STARVEJIT
#include "lj_dispatch.h"
#include "lj_ff.h"
#include "lj_mjit.h"
#endif
#if LJ_HASFFI
#include "lj_ctype.h"
#include "lj_cdata.h"
#include "lj_carith.h"
#endif

/* -- Metamethod handling ------------------------------------------------- */

/* String interning of metamethod names for fast indexing. */
void lj_meta_init(lua_State *L)
{
#define MMNAME(name)	"__" #name
  const char *metanames = MMDEF(MMNAME);
#undef MMNAME
  global_State *g = G(L);
  const char *p, *q;
  uint32_t mm;
  for (mm = 0, p = metanames; *p; mm++, p = q) {
    GCstr *s;
    for (q = p+2; *q && *q != '_'; q++) ;
    s = lj_str_new(L, p, (size_t)(q-p));
    /* NOBARRIER: g->gcroot[] is a GC root. */
    setgcref(g->gcroot[GCROOT_MMNAME+mm], obj2gco(s));
  }
}

/* Negative caching of a few fast metamethods. See the lj_meta_fast() macro. */
cTValue *lj_meta_cache(GCtab *mt, MMS mm, GCstr *name)
{
  cTValue *mo = lj_tab_getstr(mt, name);
  lj_assertX(mm <= MM_FAST, "bad metamethod %d", mm);
  if (!mo || tvisnil(mo)) {  /* No metamethod? */
    mt->nomm |= (uint8_t)(1u<<mm);  /* Set negative cache flag. */
    return NULL;
  }
#if defined(STARVEJIT) && LJ_GC64
  /* Invariant I2: SJ_TAB_SELFIDX_BIT strictly implies SJ_TAB_EVER_MT|SJ_TAB_OOP_MT
  ** so Tier-2 OOP dispatch can elide redundant IRFL_TAB_SJFLAGS checks! */
  if (mm == MM_index && tvistab(mo) && tabV(mo) == mt &&
      (mt->sj_fb_voted & (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT)) ==
      (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT))
    mt->nomm |= SJ_TAB_SELFIDX_BIT;
#elif defined(STARVEJIT)
  if (mm == MM_index && tvistab(mo) && tabV(mo) == mt)
    mt->nomm |= SJ_TAB_SELFIDX_BIT;
#endif
  return mo;
}

/* Lookup metamethod for object. */
cTValue *lj_meta_lookup(lua_State *L, cTValue *o, MMS mm)
{
  GCtab *mt;
  if (tvistab(o))
    mt = tabref(tabV(o)->metatable);
  else if (tvisudata(o))
    mt = tabref(udataV(o)->metatable);
  else
    mt = tabref(basemt_obj(G(L), o));
  if (mt) {
    cTValue *mo = lj_tab_getstr(mt, mmname_str(G(L), mm));
    if (mo)
      return mo;
  }
  return niltv(L);
}

#if LJ_HASFFI
/* Tailcall from C function. */
int lj_meta_tailcall(lua_State *L, cTValue *tv)
{
  TValue *base = L->base;
  TValue *top = L->top;
  const BCIns *pc = frame_pc(base-1);  /* Preserve old PC from frame. */
  copyTV(L, base-1-LJ_FR2, tv);  /* Replace frame with new object. */
  if (LJ_FR2)
    (top++)->u64 = LJ_CONT_TAILCALL;
  else
    top->u32.lo = LJ_CONT_TAILCALL;
  setframe_pc(top++, pc);
  setframe_gc(top, obj2gco(L), LJ_TTHREAD);  /* Dummy frame object. */
  if (LJ_FR2) top++;
  setframe_ftsz(top, ((char *)(top+1) - (char *)base) + FRAME_CONT);
  L->base = L->top = top+1;
  /*
  ** before:   [old_mo|PC]    [... ...]
  **                         ^base     ^top
  ** after:    [new_mo|itype] [... ...] [NULL|PC] [dummy|delta]
  **                                                           ^base/top
  ** tailcall: [new_mo|PC]    [... ...]
  **                         ^base     ^top
  */
  return 0;
}
#endif

/* Setup call to metamethod to be run by Assembler VM. */
static TValue *mmcall(lua_State *L, ASMFunction cont, cTValue *mo,
		    cTValue *a, cTValue *b)
{
  /*
  **           |-- framesize -> top       top+1       top+2 top+3
  ** before:   [func slots ...]
  ** mm setup: [func slots ...] [cont|?]  [mo|tmtype] [a]   [b]
  ** in asm:   [func slots ...] [cont|PC] [mo|delta]  [a]   [b]
  **           ^-- func base                          ^-- mm base
  ** after mm: [func slots ...]           [result]
  **                ^-- copy to base[PC_RA] --/     for lj_cont_ra
  **                          istruecond + branch   for lj_cont_cond*
  **                                       ignore   for lj_cont_nop
  ** next PC:  [func slots ...]
  */
  TValue *top = L->top;
  if (curr_funcisL(L)) top = curr_topL(L);
  setcont(top++, cont);  /* Assembler VM stores PC in upper word or FR2. */
  if (LJ_FR2) setnilV(top++);
  copyTV(L, top++, mo);  /* Store metamethod and two arguments. */
  if (LJ_FR2) setnilV(top++);
  copyTV(L, top, a);
  copyTV(L, top+1, b);
  return top;  /* Return new base. */
}

/* -- C helpers for some instructions, called from assembler VM ----------- */

#if defined(STARVEJIT) && LJ_FR2
/* Generic, 100%-sound property-proxy metatable fast-path.
** Detects the standard Lua OOP proxy pattern purely from GCproto bytecode:
**   __index(t, k):    local p = rawget(t, K)[k]; if p ~= nil then return p[1] end; return getmetatable(t)[k]
**   __newindex(t,k,v): local p = rawget(t, K)[k]; if p == nil then rawset(t, k, v) else ... end
** Completely generic (works for any backing key K, zero app hardcoding),
** verifies live env builtins (rawget/rawset/getmetatable), checks live t[K]
** via sj_str_bloom, and falls back to exact Lua execution whenever a real
** setter exists, debug hooks are active, or any assumption does not hold.
*/
static LJ_AINLINE int sj_kgc_is_lit(const GCproto *pt, uint32_t d,
				    const char *lit, MSize len)
{
  GCobj *o;
  if (d >= pt->sizekgc) return 0;
  o = proto_kgc(pt, ~(ptrdiff_t)d);
  if (o->gch.gct != ~LJ_TSTR) return 0;
  return gco2str(o)->len == len && memcmp(strdata(gco2str(o)), lit, len) == 0;
}

static LJ_AINLINE int sj_kgc_is_str(const GCproto *pt, uint32_t d)
{
  return d < pt->sizekgc && proto_kgc(pt, ~(ptrdiff_t)d)->gch.gct == ~LJ_TSTR;
}

static LJ_NOINLINE void sj_meta_classify_prop_proto(GCproto *pt)
{
  const BCIns *bc = proto_bc(pt);
  pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_PROP_CHECKED;
  if ((pt->flags & PROTO_VARARG)) return;

  if (pt->numparams == 2 && pt->sizebc == 15 && pt->sizekgc >= 3) {
    if (bc_op(bc[1])  == BC_GGET  && bc_a(bc[1])  == 2 && sj_kgc_is_lit(pt, bc_d(bc[1]), "rawget", 6) &&
	bc_op(bc[2])  == BC_MOV   && bc_a(bc[2])  == 4 && bc_d(bc[2]) == 0 &&
	bc_op(bc[3])  == BC_KSTR  && bc_a(bc[3])  == 5 && sj_kgc_is_str(pt, bc_d(bc[3])) &&
	bc_op(bc[4])  == BC_CALL  && bc_a(bc[4])  == 2 && bc_b(bc[4]) == 2 && bc_c(bc[4]) == 3 &&
	bc_op(bc[5])  == BC_TGETV && bc_a(bc[5])  == 2 && bc_b(bc[5]) == 2 && bc_c(bc[5]) == 1 &&
	bc_op(bc[6])  == BC_ISEQP && bc_a(bc[6])  == 2 && bc_d(bc[6]) == 0 &&
	bc_op(bc[7])  == BC_JMP   && bc_d(bc[7])  == BCBIAS_J + 2 &&
	bc_op(bc[8])  == BC_TGETB && bc_a(bc[8])  == 3 && bc_b(bc[8]) == 2 && bc_c(bc[8]) == 1 &&
	bc_op(bc[9])  == BC_RET1  && bc_a(bc[9])  == 3 && bc_d(bc[9]) == 2 &&
	bc_op(bc[10]) == BC_GGET  && bc_a(bc[10]) == 3 && sj_kgc_is_lit(pt, bc_d(bc[10]), "getmetatable", 12) &&
	bc_op(bc[11]) == BC_MOV   && bc_a(bc[11]) == 5 && bc_d(bc[11]) == 0 &&
	bc_op(bc[12]) == BC_CALL  && bc_a(bc[12]) == 3 && bc_b(bc[12]) == 2 && bc_c(bc[12]) == 2 &&
	bc_op(bc[13]) == BC_TGETV && bc_a(bc[13]) == 3 && bc_b(bc[13]) == 3 && bc_c(bc[13]) == 1 &&
	bc_op(bc[14]) == BC_RET1  && bc_a(bc[14]) == 3 && bc_d(bc[14]) == 2) {
      pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_PROP_INDEX;
    }
    return;
  }

  if (pt->numparams == 3 && pt->sizebc == 22 && pt->sizekgc >= 3) {
    if (bc_op(bc[1])  == BC_GGET  && bc_a(bc[1])  == 3 && sj_kgc_is_lit(pt, bc_d(bc[1]), "rawget", 6) &&
	bc_op(bc[2])  == BC_MOV   && bc_a(bc[2])  == 5 && bc_d(bc[2]) == 0 &&
	bc_op(bc[3])  == BC_KSTR  && bc_a(bc[3])  == 6 && sj_kgc_is_str(pt, bc_d(bc[3])) &&
	bc_op(bc[4])  == BC_CALL  && bc_a(bc[4])  == 3 && bc_b(bc[4]) == 2 && bc_c(bc[4]) == 3 &&
	bc_op(bc[5])  == BC_TGETV && bc_a(bc[5])  == 3 && bc_b(bc[5]) == 3 && bc_c(bc[5]) == 1 &&
	bc_op(bc[6])  == BC_ISNEP && bc_a(bc[6])  == 3 && bc_d(bc[6]) == 0 &&
	bc_op(bc[7])  == BC_JMP   && bc_d(bc[7])  == BCBIAS_J + 6 &&
	bc_op(bc[8])  == BC_GGET  && bc_a(bc[8])  == 4 && sj_kgc_is_lit(pt, bc_d(bc[8]), "rawset", 6) &&
	bc_op(bc[9])  == BC_MOV   && bc_a(bc[9])  == 6 && bc_d(bc[9]) == 0 &&
	bc_op(bc[10]) == BC_MOV   && bc_a(bc[10]) == 7 && bc_d(bc[10]) == 1 &&
	bc_op(bc[11]) == BC_MOV   && bc_a(bc[11]) == 8 && bc_d(bc[11]) == 2 &&
	bc_op(bc[12]) == BC_CALL  && bc_a(bc[12]) == 4 && bc_b(bc[12]) == 1 && bc_c(bc[12]) == 4 &&
	bc_op(bc[13]) == BC_JMP   && bc_d(bc[13]) == BCBIAS_J + 7 &&
	bc_op(bc[14]) == BC_TGETB && bc_a(bc[14]) == 4 && bc_b(bc[14]) == 3 && bc_c(bc[14]) == 1 &&
	bc_op(bc[15]) == BC_TSETB && bc_a(bc[15]) == 2 && bc_b(bc[15]) == 3 && bc_c(bc[15]) == 1 &&
	bc_op(bc[16]) == BC_TGETB && bc_a(bc[16]) == 5 && bc_b(bc[16]) == 3 && bc_c(bc[16]) == 2 &&
	bc_op(bc[17]) == BC_MOV   && bc_a(bc[17]) == 7 && bc_d(bc[17]) == 0 &&
	bc_op(bc[18]) == BC_MOV   && bc_a(bc[18]) == 8 && bc_d(bc[18]) == 2 &&
	bc_op(bc[19]) == BC_MOV   && bc_a(bc[19]) == 9 && bc_d(bc[19]) == 4 &&
	bc_op(bc[20]) == BC_CALL  && bc_a(bc[20]) == 5 && bc_b(bc[20]) == 1 && bc_c(bc[20]) == 4 &&
	bc_op(bc[21]) == BC_RET0) {
      pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_PROP_NEWINDEX;
    }
  }
}

int sj_meta_is_prop_proto(GCproto *pt, int is_newindex,
			  GCstr **pkey_out, GCstr **g1_out, GCstr **g2_out)
{
  const BCIns *bc;
  uint16_t want = is_newindex ? (uint16_t)SJ_MJIT_F_PROP_NEWINDEX
			      : (uint16_t)SJ_MJIT_F_PROP_INDEX;
  if (LJ_UNLIKELY(!(pt->sj_mjit_flags & SJ_MJIT_F_PROP_CHECKED)))
    sj_meta_classify_prop_proto(pt);
  if (!(pt->sj_mjit_flags & want)) return 0;
  bc = proto_bc(pt);
  if (pkey_out) *pkey_out = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_d(bc[3])));
  if (g1_out)   *g1_out   = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_d(bc[1])));
  if (g2_out)   *g2_out   = gco2str(proto_kgc(pt, ~(ptrdiff_t)bc_d(bc[is_newindex ? 8 : 10])));
  return 1;
}

static LJ_AINLINE cTValue *sj_env_get_ff(GCtab *env, const GCstr *name, uint8_t ffid)
{
  cTValue *tv = lj_tab_getstr(env, name);
  return (tv && tvisfunc(tv) && funcV(tv)->c.ffid == ffid) ? tv : NULL;
}

/* Verify that mainthread _G has unmodified rawget/rawset/getmetatable and set
** g->sj_prop_builtins_ok = 1 (invalidated on any write to those 3 keys on _G). */
int sj_meta_verify_prop_builtins(lua_State *L, GCtab *env,
				 GCstr *s_rg, GCstr *s_rs, GCstr *s_gm)
{
  global_State *g = G(L);
  cTValue *tv_rg, *tv_rs, *tv_gm;
  if (env != tabref(mainthread(g)->env) || env->hmask == 0) return 0;
  if (LJ_LIKELY(g->sj_prop_builtins_ok && g->sj_prop_env == env))
    return 1;
  if (!s_rg) s_rg = g->sj_prop_s_rg ? g->sj_prop_s_rg : lj_str_newlit(L, "rawget");
  if (!s_rs) s_rs = g->sj_prop_s_rs ? g->sj_prop_s_rs : lj_str_newlit(L, "rawset");
  if (!s_gm) s_gm = g->sj_prop_s_gm ? g->sj_prop_s_gm : lj_str_newlit(L, "getmetatable");
  tv_rg = sj_env_get_ff(env, s_rg, FF_rawget);
  tv_rs = sj_env_get_ff(env, s_rs, FF_rawset);
  tv_gm = sj_env_get_ff(env, s_gm, FF_getmetatable);
  if (!tv_rg || !tv_rs || !tv_gm) {
    g->sj_prop_builtins_ok = 0;
    return 0;
  }
  g->sj_prop_env = env;
  g->sj_prop_s_rg = s_rg;
  g->sj_prop_s_rs = s_rs;
  g->sj_prop_s_gm = s_gm;
  g->sj_prop_env_node = noderef(env->node);
  g->sj_prop_env_hmask = env->hmask;
  g->sj_prop_rawget_ofs = (uint32_t)((const char *)tv_rg - (const char *)g->sj_prop_env_node);
  g->sj_prop_rawget_tv = tv_rg->u64;
  g->sj_prop_rawset_ofs = (uint32_t)((const char *)tv_rs - (const char *)g->sj_prop_env_node);
  g->sj_prop_rawset_tv = tv_rs->u64;
  g->sj_prop_getmt_ofs = (uint32_t)((const char *)tv_gm - (const char *)g->sj_prop_env_node);
  g->sj_prop_getmt_tv = tv_gm->u64;
  g->sj_prop_builtins_ok = 1;
  return 1;
}

/* Populate verified _G builtin flag and mark mt with SJ_TAB_PROP_PROXY_BIT
** ONLY when BOTH mt.__index and mt.__newindex match the same env & pkey! */
static void sj_meta_maybe_mark_prop_mt(lua_State *L, GCtab *mt, GCtab *env,
				       GCstr *pkey, GCstr *s_rg,
				       GCstr *s_rs, GCstr *s_gm)
{
  global_State *g = G(L);
  cTValue *mo_idx, *mo_nidx;
  GCstr *pk1 = NULL, *pk2 = NULL;
  if (!sj_meta_verify_prop_builtins(L, env, s_rg, s_rs, s_gm)) return;
  if ((mt->nomm & SJ_TAB_PROP_PROXY_BIT)) return;
  if (g->sj_prop_pkey == NULL) g->sj_prop_pkey = pkey;
  if (g->sj_prop_pkey != pkey) return;
  /* Require BOTH __index AND __newindex on mt to match the same prop-proxy pkey & env! */
  mo_idx = lj_tab_getstr(mt, mmname_str(g, MM_index));
  mo_nidx = lj_tab_getstr(mt, mmname_str(g, MM_newindex));
  if (!mo_idx || !tvisfunc(mo_idx) || !isluafunc(funcV(mo_idx)) ||
      tabref(funcV(mo_idx)->l.env) != env ||
      !sj_meta_is_prop_proto(funcproto(funcV(mo_idx)), 0, &pk1, NULL, NULL) ||
      pk1 != pkey)
    return;
  if (!mo_nidx || !tvisfunc(mo_nidx) || !isluafunc(funcV(mo_nidx)) ||
      tabref(funcV(mo_nidx)->l.env) != env ||
      !sj_meta_is_prop_proto(funcproto(funcV(mo_nidx)), 1, &pk2, NULL, NULL) ||
      pk2 != pkey)
    return;
#if LJ_GC64
  if ((mt->sj_fb_voted & (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT)) !=
      (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT))
    return;
#endif
  mt->nomm |= (uint8_t)SJ_TAB_PROP_PROXY_BIT;
}

/* Returns:
**   1: resolved directly into *res_out (skip Lua __index call!).
**   2: prop_tab[k] was nil AND mt has its own metatable -> caller should chain o = mt.
**   0: fallback to exact Lua __index execution.
*/
static int sj_meta_try_prop_index(lua_State *L, GCtab *t, GCtab *mt,
				  GCfunc *fn, cTValue *k, cTValue **res_out)
{
  global_State *g = G(L);
  GCproto *pt;
  GCtab *env, *ptab;
  GCstr *pkey = NULL, *s_rg = NULL, *s_gm = NULL;
  cTValue *tv_rg, *tv_gm, *ptv, *pv, *pmt, *mtv;

  if (!isluafunc(fn)) return 0;
  if (LJ_UNLIKELY(g->hookmask & (LUA_MASKCALL|LUA_MASKRET|LUA_MASKLINE|LUA_MASKCOUNT)))
    return 0;
#if LJ_HASJIT
  if (LJ_UNLIKELY(G2J(g)->state != LJ_TRACE_IDLE)) {
    if (!g->sj_rec_prop_bypass) return 0;
    g->sj_rec_prop_bypass--;
  }
#endif
  pt = funcproto(fn);
  if (!sj_meta_is_prop_proto(pt, 0, &pkey, &s_rg, &s_gm)) return 0;

  env = tabref(fn->l.env);
  tv_rg = sj_env_get_ff(env, s_rg, FF_rawget);
  tv_gm = sj_env_get_ff(env, s_gm, FF_getmetatable);
  if (LJ_UNLIKELY(!tv_rg || !tv_gm)) return 0;

  ptv = lj_tab_getstr(t, pkey);
  if (LJ_UNLIKELY(!ptv || !tvistab(ptv))) return 0;
  ptab = tabV(ptv);
  if (LJ_UNLIKELY(tabref(ptab->metatable) != NULL)) return 0;

  /* 2-instruction bloom fast-path: 100% of method lookups & 95% of fields skip ptab probe! */
  pv = NULL;
  if (tvisstr(k)) {
    GCstr *ks = strV(k);
#if LJ_GC64
    if (LJ_UNLIKELY((ptab->sj_str_bloom & (1u << (ks->sid & 31u))) != 0))
      pv = lj_tab_getstr(ptab, ks);
#else
    pv = lj_tab_getstr(ptab, ks);
#endif
  } else {
    pv = lj_tab_get(L, ptab, k);
  }

  if (pv && !tvisnil(pv)) {
    /* Actual property hit: return p[1] directly when p is a plain table! */
    if (LJ_LIKELY(tvistab(pv) && tabref(tabV(pv)->metatable) == NULL)) {
      cTValue *v1 = lj_tab_getint(tabV(pv), 1);
      *res_out = v1 ? v1 : niltv(L);
      return 1;
    }
    return 0;
  }

  /* prop_tab[k] is nil -> return getmetatable(t)[k]. Guard against __metatable! */
  pmt = lj_tab_getstr(mt, mmname_str(g, MM_metatable));
  if (LJ_UNLIKELY(pmt && !tvisnil(pmt))) return 0;

  sj_meta_maybe_mark_prop_mt(L, mt, env, pkey, s_rg, NULL, s_gm);
  mtv = tvisstr(k) ? lj_tab_getstr(mt, strV(k)) : lj_tab_get(L, mt, k);
  if (mtv && !tvisnil(mtv)) {
    *res_out = mtv;
    return 1;
  }
  if (tabref(mt->metatable) == NULL) {
    *res_out = niltv(L);
    return 1;
  }
  return 2;  /* Chain lookup into mt's metatable. */
}

/* Returns:
**   1: prop_tab[k] is provably nil (caller should rawset(t, k, v)).
**   2: prop_tab[k] is a real plain property table AND v != NULL AND setter_out != NULL:
**      p[1] was updated to *v, *old_out = old p[1], *setter_out = p[2] (direct tail-call!).
**   0: invoke exact Lua __newindex function.
*/
static int sj_meta_try_prop_newindex(lua_State *L, GCtab *t, GCtab *mt,
				     GCfunc *fn, cTValue *k, cTValue *v,
				     cTValue **setter_out, TValue *old_out)
{
  global_State *g = G(L);
  GCproto *pt;
  GCtab *env, *ptab;
  GCstr *pkey = NULL, *s_rg = NULL, *s_rs = NULL;
  cTValue *tv_rg, *tv_rs, *ptv, *pv;

  if (!isluafunc(fn)) return 0;
  if (LJ_UNLIKELY(g->hookmask & (LUA_MASKCALL|LUA_MASKRET|LUA_MASKLINE|LUA_MASKCOUNT)))
    return 0;
#if LJ_HASJIT
  if (LJ_UNLIKELY(G2J(g)->state != LJ_TRACE_IDLE)) {
    if (!g->sj_rec_prop_bypass) return 0;
    g->sj_rec_prop_bypass--;
  }
#endif
  if (LJ_UNLIKELY(tvisnil(k) || (tvisnum(k) && tvisnan(k)))) return 0;
  pt = funcproto(fn);
  if (!sj_meta_is_prop_proto(pt, 1, &pkey, &s_rg, &s_rs)) return 0;

  env = tabref(fn->l.env);
  tv_rg = sj_env_get_ff(env, s_rg, FF_rawget);
  tv_rs = sj_env_get_ff(env, s_rs, FF_rawset);
  if (LJ_UNLIKELY(!tv_rg || !tv_rs)) return 0;

  ptv = lj_tab_getstr(t, pkey);
  if (LJ_UNLIKELY(!ptv || !tvistab(ptv))) return 0;
  ptab = tabV(ptv);
  if (LJ_UNLIKELY(tabref(ptab->metatable) != NULL)) return 0;

  /* 2-instruction bloom fast-path: 95% of _ctor field writes skip ptab probe! */
  pv = NULL;
  if (tvisstr(k)) {
    GCstr *ks = strV(k);
#if LJ_GC64
    if (LJ_UNLIKELY((ptab->sj_str_bloom & (1u << (ks->sid & 31u))) != 0))
      pv = lj_tab_getstr(ptab, ks);
#else
    pv = lj_tab_getstr(ptab, ks);
#endif
  } else {
    pv = lj_tab_get(L, ptab, k);
  }
  if (pv && !tvisnil(pv)) {
    /* Direct setter tail-call when caller supplied v and p is a plain {old, fn} table! */
    if (v != NULL && setter_out != NULL && tvistab(pv)) {
      GCtab *p = tabV(pv);
      if (LJ_LIKELY(tabref(p->metatable) == NULL && inarray(p, 1))) {
	cTValue *p2 = lj_tab_getint(p, 2);
	if (LJ_LIKELY(p2 != NULL && tvisfunc(p2))) {
	  TValue *p1 = arrayslot(p, 1);
	  copyTV(L, old_out, p1);
	  copyTV(L, p1, v);
	  if (!tvisnil(v)) lj_gc_barriert(L, p, v);
	  *setter_out = p2;
	  return 2;
	}
      }
    }
    return 0;  /* Fallback to exact Lua __newindex! */
  }

  sj_meta_maybe_mark_prop_mt(L, mt, env, pkey, s_rg, s_rs, NULL);
  return 1;
}
#endif

/* Helper for TGET*. __index chain and metamethod. */
cTValue *lj_meta_tget(lua_State *L, cTValue *o, cTValue *k)
{
  int loop;
#if defined(STARVEJIT) && LJ_FR2
  TValue tmp_mt;
#endif
  for (loop = 0; loop < LJ_MAX_IDXCHAIN; loop++) {
    cTValue *mo;
    if (LJ_LIKELY(tvistab(o))) {
      GCtab *t = tabV(o);
      cTValue *tv = lj_tab_get(L, t, k);
      if (!tvisnil(tv))
	return tv;
      if (!(mo = lj_meta_fast(L, tabref(t->metatable), MM_index))) {
#if defined(STARVEJIT) && LJ_GC64
	GCtab *mt2 = tabref(t->metatable);
	if (mt2 != NULL && G(L)->sj_mt2_index_epoch == 0) {
	  mt2->sj_fb_voted |= (uint8_t)SJ_TAB_IS_MT2;
	  t->sj_fb_voted |= (uint8_t)SJ_TAB_NOMETA_INDEX;
	}
#endif
	return tv;
      }
#if defined(STARVEJIT) && LJ_FR2
      if (tvisfunc(mo)) {
	GCtab *mt = tabref(t->metatable);
	cTValue *pres = NULL;
	int pr = sj_meta_try_prop_index(L, t, mt, funcV(mo), k, &pres);
	if (pr == 1) return pres;
	if (pr == 2) {
	  settabV(L, &tmp_mt, mt);
	  o = &tmp_mt;
	  continue;
	}
      }
#endif
    } else if (tvisnil(mo = lj_meta_lookup(L, o, MM_index))) {
      lj_err_optype(L, o, LJ_ERR_OPINDEX);
      return NULL;  /* unreachable */
    }
    if (tvisfunc(mo)) {
      L->top = mmcall(L, lj_cont_ra, mo, o, k);
      return NULL;  /* Trigger metamethod call. */
    }
    o = mo;
  }
  lj_err_msg(L, LJ_ERR_GETLOOP);
  return NULL;  /* unreachable */
}

/* Helper for TSET*. __newindex chain and metamethod (with checked barrier). */
static TValue *sj_meta_tsetv_core(lua_State *L, cTValue *o, cTValue *k,
				  cTValue *v, int *setter_prepared)
{
  TValue tmp;
  int loop;
  if (setter_prepared) *setter_prepared = 0;
  for (loop = 0; loop < LJ_MAX_IDXCHAIN; loop++) {
    cTValue *mo;
    if (LJ_LIKELY(tvistab(o))) {
      GCtab *t = tabV(o);
      cTValue *tv = lj_tab_get(L, t, k);
      if (LJ_LIKELY(!tvisnil(tv))) {
	t->nomm = 0;  /* Invalidate negative metamethod cache. */
	sj_tab_check_mt2_write(G(L), t);
#ifdef STARVEJIT
	if (LJ_UNLIKELY(t == G(L)->sj_prop_env && tvisstr(k))) {
	  GCstr *ks = strV(k);
	  if (ks == G(L)->sj_prop_s_rg || ks == G(L)->sj_prop_s_rs || ks == G(L)->sj_prop_s_gm)
	    G(L)->sj_prop_builtins_ok = 0;
	}
	if (LJ_UNLIKELY(t == G(L)->sj_g_std_env && tvisstr(k) &&
	                (strV(k)->hashalg & SJ_STR_STD_GKEY)))
	  G(L)->sj_g_std_epoch = 1;
#endif
	if (v) { lj_gc_barriert(L, t, v); }
	else { lj_gc_anybarriert(L, t); }
	return (TValue *)tv;
      } else {
	mo = lj_meta_fast(L, tabref(t->metatable), MM_newindex);
#if defined(STARVEJIT) && LJ_FR2
	if (mo && tvisfunc(mo)) {
	  cTValue *sfn = NULL;
	  TValue oldv;
	  int pr = sj_meta_try_prop_newindex(L, t, tabref(t->metatable),
					     funcV(mo), k, v,
					     setter_prepared ? &sfn : NULL, &oldv);
	  if (pr == 1) {
	    mo = NULL;  /* Direct rawset(t, k, v)! */
	  } else if (pr == 2) {
	    L->top = mmcall(L, lj_cont_nop, sfn, o, v);
	    copyTV(L, L->top + 2, &oldv);
	    *setter_prepared = 1;
	    return NULL;
	  }
	}
#endif
	if (!mo) {
	  t->nomm = 0;  /* Invalidate negative metamethod cache. */
	  sj_tab_check_mt2_write(G(L), t);
	  if (tv != niltv(L)) {
	    /* Recycled nil slot (may be hash tombstone with GC key). */
	    if (v) {
	      if (!tvisnil(v)) {
		lj_gc_barriert(L, t, k);
		lj_gc_barriert(L, t, v);
	      }
	    } else {
	      lj_gc_anybarriert(L, t);
	    }
	    return (TValue *)tv;
	  }
	  if (tvisnil(k)) lj_err_msg(L, LJ_ERR_NILIDX);
	  else if (tvisint(k)) { setnumV(&tmp, (lua_Number)intV(k)); k = &tmp; }
	  else if (tvisnum(k) && tvisnan(k)) lj_err_msg(L, LJ_ERR_NANIDX);
	  {
	    TValue *res = lj_tab_newkey(L, t, k);
	    if (v) { lj_gc_barriert(L, t, v); }
	    else { lj_gc_anybarriert(L, t); }
	    return res;
	  }
	}
      }
    } else if (tvisnil(mo = lj_meta_lookup(L, o, MM_newindex))) {
      lj_err_optype(L, o, LJ_ERR_OPINDEX);
      return NULL;  /* unreachable */
    }
    if (tvisfunc(mo)) {
      L->top = mmcall(L, lj_cont_nop, mo, o, k);
      /* L->top+2 = v filled in by caller. */
      return NULL;  /* Trigger metamethod call. */
    }
    copyTV(L, &tmp, mo);
    o = &tmp;
  }
  lj_err_msg(L, LJ_ERR_SETLOOP);
  return NULL;  /* unreachable */
}

TValue *lj_meta_tsetv(lua_State *L, cTValue *o, cTValue *k, cTValue *v)
{
  return sj_meta_tsetv_core(L, o, k, v, NULL);
}

#if defined(STARVEJIT) && LJ_FR2
TValue *sj_meta_tsetv_prop(lua_State *L, cTValue *o, cTValue *k,
			   cTValue *v, int *setter_prepared)
{
  return sj_meta_tsetv_core(L, o, k, v, setter_prepared);
}
#endif

TValue *lj_meta_tset(lua_State *L, cTValue *o, cTValue *k)
{
  return lj_meta_tsetv(L, o, k, NULL);
}

static cTValue *str2num(lua_State *L, cTValue *o, TValue *n)
{
  if (tvisnum(o))
    return o;
  else if (tvisint(o))
    return (setnumV(n, (lua_Number)intV(o)), n);
  else if (tvisstr(o) && lj_strscan_numL(L, strV(o), n))
    return n;
  else
    return NULL;
}

/* Helper for arithmetic instructions. Coercion, metamethod. */
TValue *lj_meta_arith(lua_State *L, TValue *ra, cTValue *rb, cTValue *rc,
		      BCReg op)
{
  MMS mm = bcmode_mm(op);
  TValue tempb, tempc;
  cTValue *b, *c;
  if ((b = str2num(L, rb, &tempb)) != NULL &&
      (c = str2num(L, rc, &tempc)) != NULL) {  /* Try coercion first. */
    setnumV(ra, lj_vm_foldarith(numV(b), numV(c), (int)mm-MM_add));
    return NULL;
  } else {
    cTValue *mo = lj_meta_lookup(L, rb, mm);
    if (tvisnil(mo)) {
      mo = lj_meta_lookup(L, rc, mm);
      if (tvisnil(mo)) {
	if (str2num(L, rb, &tempb) == NULL) rc = rb;
	lj_err_optype(L, rc, LJ_ERR_OPARITH);
	return NULL;  /* unreachable */
      }
    }
    return mmcall(L, lj_cont_ra, mo, rb, rc);
  }
}

/* Helper for bit operators. No bitop metamethods in v2.1. */
void lj_meta_bitop(lua_State *L, TValue *ra, cTValue *rb, cTValue *rc, BCReg op)
{
#if LJ_HASFFI
  CTypeID id = 0, id_ignore = 0;
  uint64_t b = lj_carith_checkbit64(L, rb, &id);
  uint64_t c = lj_carith_checkbit64(L, rc, op >= BC_BSHL ? &id_ignore : &id);
  if (id) {
    if (tvisnum(rb)) {
      b = id == CTID_UINT64 ? lj_num2u64(numV(rb)) : (uint64_t)lj_num2i64(numV(rb));
    }
    if (tvisnum(rc)) {
      c = id == CTID_UINT64 ? lj_num2u64(numV(rc)) : (uint64_t)lj_num2i64(numV(rc));
    }
  }
  switch (op) {
  case BC_BNOT: b = ~b; break;
  case BC_BAND: b &= c; break;
  case BC_BOR: b |= c; break;
  case BC_BXOR: b ^= c; break;
  default:
    if (id) {
      b = lj_carith_shift64(b, (int32_t)c, op-BC_BSHL);
    } else if (op == BC_BSHL) {
      b = (uint64_t)((uint32_t)b << ((uint32_t)c & 31));
    } else if (op == BC_BSHR) {
      b = (uint64_t)((uint32_t)b >> ((uint32_t)c & 31));
    } else {
      lj_assertL(op == BC_BSAR, "bad bytecode op %d", op);
      b = (uint64_t)(uint32_t)((int32_t)b >> ((uint32_t)c & 31));
    }
    break;
  }
  if (id) {
    GCcdata *cd = lj_cdata_new_(L, id, 8);
    *(uint64_t *)cdataptr(cd) = b;
    setcdataV(L, ra, cd);
  } else {
    setintV(ra, (int32_t)b);
  }
#else
#if LJ_DUALNUM
  uint32_t b = 0, c = 0;
  if (tvisint(rb)) b = (uint32_t)intV(rb);
  else if (tvisnum(rb)) b = (uint32_t)lj_num2bit(numV(rb));
  else goto err;
  if (tvisint(rc)) c = (uint32_t)intV(rc);
  else if (tvisnum(rc)) c = (uint32_t)lj_num2bit(numV(rc));
  else goto err;
  switch (op) {
  case BC_BNOT: b = ~b; break;
  case BC_BAND: b &= c; break;
  case BC_BOR: b |= c; break;
  case BC_BXOR: b ^= c; break;
  case BC_BSHL: b <<= (c & 31); break;
  case BC_BSHR: b >>= (c & 31); break;
  case BC_BSAR: b = (uint32_t)((int32_t)b >> (c & 31)); break;
  default:
    lj_assertL(0, "bad bytecode op %d", op);
    break;
  }
  setintV(ra, (int32_t)b);
  return;
err:
#endif
  UNUSED(ra); UNUSED(op);
  lj_err_optype(L, tvisnumber(rb) ? rc : rb, LJ_ERR_OPARITH);
#endif
}

/* Helper for CAT. Coercion, iterative concat, __concat metamethod. */
TValue *lj_meta_cat(lua_State *L, TValue *top, int left)
{
  int fromc = 0;
  if (left < 0) { left = -left; fromc = 1; }
  do {
    if (!(tvisstr(top) || tvisnumber(top) || tvisbuf(top)) ||
	!(tvisstr(top-1) || tvisnumber(top-1) || tvisbuf(top-1))) {
      cTValue *mo = lj_meta_lookup(L, top-1, MM_concat);
      if (tvisnil(mo)) {
	mo = lj_meta_lookup(L, top, MM_concat);
	if (tvisnil(mo)) {
	  if (tvisstr(top-1) || tvisnumber(top-1)) top++;
	  lj_err_optype(L, top-1, LJ_ERR_OPCAT);
	  return NULL;  /* unreachable */
	}
      }
      /* One of the top two elements is not a string, call __cat metamethod:
      **
      ** before:    [...][CAT stack .........................]
      **                                 top-1     top         top+1 top+2
      ** pick two:  [...][CAT stack ...] [o1]      [o2]
      ** setup mm:  [...][CAT stack ...] [cont|?]  [mo|tmtype] [o1]  [o2]
      ** in asm:    [...][CAT stack ...] [cont|PC] [mo|delta]  [o1]  [o2]
      **            ^-- func base                              ^-- mm base
      ** after mm:  [...][CAT stack ...] <--push-- [result]
      ** next step: [...][CAT stack .............]
      */
      copyTV(L, top+2*LJ_FR2+2, top);  /* Carefully ordered stack copies! */
      copyTV(L, top+2*LJ_FR2+1, top-1);
      copyTV(L, top+LJ_FR2, mo);
      setcont(top-1, lj_cont_cat);
      if (LJ_FR2) { setnilV(top); setnilV(top+2); top += 2; }
      return top+1;  /* Trigger metamethod call. */
    } else {
      /* Pick as many strings as possible from the top and concatenate them:
      **
      ** before:    [...][CAT stack ...........................]
      ** pick str:  [...][CAT stack ...] [...... strings ......]
      ** concat:    [...][CAT stack ...] [result]
      ** next step: [...][CAT stack ............]
      */
      TValue *e, *o = top;
      uint64_t tlen = tvisstr(o) ? strV(o)->len :
		      tvisbuf(o) ? sbufxlen(bufV(o)) : STRFMT_MAXBUF_NUM;
      SBuf *sb;
      do {
	o--; tlen += tvisstr(o) ? strV(o)->len :
		     tvisbuf(o) ? sbufxlen(bufV(o)) : STRFMT_MAXBUF_NUM;
      } while (--left > 0 && (tvisstr(o-1) || tvisnumber(o-1)));
      if (tlen >= LJ_MAX_STR) lj_err_msg(L, LJ_ERR_STROV);
      sb = lj_buf_tmp_(L);
      lj_buf_more(sb, (MSize)tlen);
      for (e = top, top = o; o <= e; o++) {
	if (tvisstr(o)) {
	  GCstr *s = strV(o);
	  MSize len = s->len;
	  lj_buf_putmem(sb, strdata(s), len);
	} else if (tvisbuf(o)) {
	  SBufExt *sbx = bufV(o);
	  lj_buf_putmem(sb, sbx->r, sbufxlen(sbx));
	} else if (tvisint(o)) {
	  lj_strfmt_putint(sb, intV(o));
	} else {
	  lj_strfmt_putfnum(sb, STRFMT_G14, numV(o));
	}
      }
      setstrV(L, top, lj_buf_str(L, sb));
    }
  } while (left >= 1);
  if (LJ_UNLIKELY(G(L)->gc.total >= G(L)->gc.threshold)) {
    if (!fromc) L->top = curr_topL(L);
    lj_gc_step(L);
  }
  return NULL;
}

/* Helper for LEN. __len metamethod. */
TValue * LJ_FASTCALL lj_meta_len(lua_State *L, cTValue *o)
{
  cTValue *mo = lj_meta_lookup(L, o, MM_len);
  if (tvisnil(mo)) {
    if (LJ_52 && tvistab(o))
      tabref(tabV(o)->metatable)->nomm |= (uint8_t)(1u<<MM_len);
    else
      lj_err_optype(L, o, LJ_ERR_OPLEN);
    return NULL;
  }
  return mmcall(L, lj_cont_ra, mo, o, LJ_52 ? o : niltv(L));
}

/* Helper for equality comparisons. __eq metamethod. */
TValue *lj_meta_equal(lua_State *L, GCobj *o1, GCobj *o2, int ne)
{
  /* Field metatable must be at same offset for GCtab and GCudata! */
  cTValue *mo = lj_meta_fast(L, tabref(o1->gch.metatable), MM_eq);
  if (mo) {
    TValue *top;
    uint32_t it;
    if (tabref(o1->gch.metatable) != tabref(o2->gch.metatable)) {
      cTValue *mo2 = lj_meta_fast(L, tabref(o2->gch.metatable), MM_eq);
      if (mo2 == NULL || !lj_obj_equal(mo, mo2))
	return (TValue *)(intptr_t)ne;
    }
    top = curr_top(L);
    setcont(top++, ne ? lj_cont_condf : lj_cont_condt);
    if (LJ_FR2) setnilV(top++);
    copyTV(L, top++, mo);
    if (LJ_FR2) setnilV(top++);
    it = ~(uint32_t)o1->gch.gct;
    setgcV(L, top, o1, it);
    setgcV(L, top+1, o2, it);
    return top;  /* Trigger metamethod call. */
  }
  return (TValue *)(intptr_t)ne;
}

#if LJ_HASFFI
TValue * LJ_FASTCALL lj_meta_equal_cd(lua_State *L, BCIns ins)
{
  ASMFunction cont = (bc_op(ins) & 1) ? lj_cont_condf : lj_cont_condt;
  int op = (int)bc_op(ins) & ~1;
  TValue tv;
  cTValue *mo, *o2, *o1 = &L->base[bc_a(ins)];
  cTValue *o1mm = o1;
  if (op == BC_ISEQV) {
    o2 = &L->base[bc_d(ins)];
    if (!tviscdata(o1mm)) o1mm = o2;
  } else if (op == BC_ISEQS) {
    setstrV(L, &tv, gco2str(proto_kgc(curr_proto(L), ~(ptrdiff_t)bc_d(ins))));
    o2 = &tv;
  } else if (op == BC_ISEQN) {
    o2 = &mref(curr_proto(L)->k, cTValue)[bc_d(ins)];
  } else {
    lj_assertL(op == BC_ISEQP, "bad bytecode op %d", op);
    setpriV(&tv, ~bc_d(ins));
    o2 = &tv;
  }
  mo = lj_meta_lookup(L, o1mm, MM_eq);
  if (LJ_LIKELY(!tvisnil(mo)))
    return mmcall(L, cont, mo, o1, o2);
  else
    return (TValue *)(intptr_t)(bc_op(ins) & 1);
}
#endif

/* Helper for ordered comparisons. String compare, __lt/__le metamethods. */
TValue *lj_meta_comp(lua_State *L, cTValue *o1, cTValue *o2, int op)
{
  if (LJ_HASFFI && (tviscdata(o1) || tviscdata(o2))) {
    ASMFunction cont = (op & 1) ? lj_cont_condf : lj_cont_condt;
    MMS mm = (op & 2) ? MM_le : MM_lt;
    cTValue *mo = lj_meta_lookup(L, tviscdata(o1) ? o1 : o2, mm);
    if (LJ_UNLIKELY(tvisnil(mo))) goto err;
    return mmcall(L, cont, mo, o1, o2);
  } else if (LJ_52 || itype(o1) == itype(o2)) {
    /* Never called with two numbers. */
    if (tvisstr(o1) && tvisstr(o2)) {
      int32_t res = lj_str_cmp(strV(o1), strV(o2));
      return (TValue *)(intptr_t)(((op&2) ? res <= 0 : res < 0) ^ (op&1));
    } else {
    trymt:
      while (1) {
	ASMFunction cont = (op & 1) ? lj_cont_condf : lj_cont_condt;
	MMS mm = (op & 2) ? MM_le : MM_lt;
	cTValue *mo = lj_meta_lookup(L, o1, mm);
#if LJ_52
	if (tvisnil(mo) && tvisnil((mo = lj_meta_lookup(L, o2, mm))))
#else
	cTValue *mo2 = lj_meta_lookup(L, o2, mm);
	if (tvisnil(mo) || !lj_obj_equal(mo, mo2))
#endif
	{
	  if (op & 2) {  /* MM_le not found: retry with MM_lt. */
	    cTValue *ot = o1; o1 = o2; o2 = ot;  /* Swap operands. */
	    op ^= 3;  /* Use LT and flip condition. */
	    continue;
	  }
	  goto err;
	}
	return mmcall(L, cont, mo, o1, o2);
      }
    }
  } else if (tvisbool(o1) && tvisbool(o2)) {
    goto trymt;
  } else {
  err:
    lj_err_comp(L, o1, o2);
    return NULL;
  }
}

/* Helper for ISTYPE and ISNUM. Implicit coercion or error. */
void lj_meta_istype(lua_State *L, BCReg ra, BCReg tp)
{
  L->top = curr_topL(L);
  ra++; tp--;
  lj_assertL(LJ_DUALNUM || tp != ~LJ_TNUMX, "bad type for ISTYPE");
  if (LJ_DUALNUM && tp == ~LJ_TNUMX) lj_lib_checkint(L, ra);
  else if (tp == ~LJ_TNUMX+1) lj_lib_checknum(L, ra);
  else if (tp == ~LJ_TSTR) lj_lib_checkstr(L, ra);
  else lj_err_argtype(L, ra, lj_obj_itypename[tp]);
}

/* Helper for calls. __call metamethod. */
void lj_meta_call(lua_State *L, TValue *func, TValue *top)
{
  cTValue *mo = lj_meta_lookup(L, func, MM_call);
  TValue *p;
  if (!tvisfunc(mo))
    lj_err_optype_call(L, func);
  for (p = top; p > func+2*LJ_FR2; p--) copyTV(L, p, p-1);
  if (LJ_FR2) copyTV(L, func+2, func);
  copyTV(L, func, mo);
}

/* Helper for FORI. Coercion. */
void LJ_FASTCALL lj_meta_for(lua_State *L, TValue *o)
{
  if (!lj_strscan_numberobjL(L, o)) lj_err_msg(L, LJ_ERR_FORINIT);
  if (!lj_strscan_numberobjL(L, o+1)) lj_err_msg(L, LJ_ERR_FORLIM);
  if (!lj_strscan_numberobjL(L, o+2)) lj_err_msg(L, LJ_ERR_FORSTEP);
  if (LJ_DUALNUM) {
    /* Ensure all slots are integers or all slots are numbers. */
    int32_t k[3];
    int nint = 0;
    ptrdiff_t i;
    for (i = 0; i <= 2; i++) {
      if (tvisint(o+i)) {
	k[i] = intV(o+i); nint++;
      } else {
	int64_t i64;
	if (lj_num2int_check(numV(o+i), i64, k[i])) nint++;
      }
    }
    if (nint == 3) {  /* Narrow to integers. */
      setintV(o, k[0]);
      setintV(o+1, k[1]);
      setintV(o+2, k[2]);
    } else if (nint != 0) {  /* Widen to numbers. */
      if (tvisint(o)) setnumV(o, (lua_Number)intV(o));
      if (tvisint(o+1)) setnumV(o+1, (lua_Number)intV(o+1));
      if (tvisint(o+2)) setnumV(o+2, (lua_Number)intV(o+2));
    }
  }
}

