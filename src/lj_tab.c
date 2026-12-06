/*
** Table handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Major portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#define lj_tab_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_tab.h"
#ifdef STARVEJIT
#include "lj_frame.h"
#include "lj_state.h"
#include "lj_str.h"
#include "lj_trace.h"
#include "sj_profiler.h"
#endif

/* -- Object hashing ------------------------------------------------------ */

/* Hash an arbitrary key and return its anchor position in the hash table. */
static Node *hashkey(const GCtab *t, cTValue *key)
{
  lj_assertX(!tvisint(key), "attempt to hash integer");
  if (tvisstr(key))
    return hashstr(t, strV(key));
  else if (tvisnum(key))
    return hashnum(t, key);
  else if (tvisbool(key))
    return hashmask(t, boolV(key));
  else
    return hashgcref(t, key->gcr);
  /* Only hash 32 bits of lightuserdata on a 64 bit CPU. Good enough? */
}

/* -- Table creation and destruction -------------------------------------- */

/* Create new hash part for table. */
static LJ_AINLINE void newhpart(lua_State *L, GCtab *t, uint32_t hbits)
{
  uint32_t hsize;
  Node *node;
  lj_assertL(hbits != 0, "zero hash size");
  if (hbits > LJ_MAX_HBITS)
    lj_err_msg(L, LJ_ERR_TABOV);
  hsize = 1u << hbits;
  node = lj_mem_newvec_t(L, hsize, Node, SJ_PROF_ALLOC_TAB_DATA);
  setmref(t->node, node);
  setfreetop(t, node, &node[hsize]);
  t->hmask = hsize-1;
}

/*
** Q: Why all of these copies of t->hmask, t->node etc. to local variables?
** A: Because alias analysis for C is _really_ tough.
**    Even state-of-the-art C compilers won't produce good code without this.
*/

/* Clear hash part of table. */
static LJ_AINLINE void clearhpart(GCtab *t)
{
  uint32_t i, hmask = t->hmask;
  Node *node = noderef(t->node);
  lj_assertX(t->hmask != 0, "empty hash part");
  for (i = 0; i <= hmask; i++) {
    Node *n = &node[i];
    setmref(n->next, NULL);
    setnilV(&n->key);
    setnilV(&n->val);
  }
}

/* Clear array part of table. */
static LJ_AINLINE void clearapart(GCtab *t)
{
  uint32_t i, asize = t->asize;
  TValue *array = tvref(t->array);
  for (i = 0; i < asize; i++)
    setnilV(&array[i]);
}

/* Create a new table. Note: the slots are not initialized (yet). */
static GCtab *newtab(lua_State *L, uint32_t asize, uint32_t hbits)
{
  GCtab *t;
  /* First try to colocate the array part. */
  if (LJ_MAX_COLOSIZE != 0 && asize > 0 && asize <= LJ_MAX_COLOSIZE) {
    Node *nilnode;
    lj_assertL((sizeof(GCtab) & 7) == 0, "bad GCtab size");
    t = (GCtab *)lj_mem_newgco_t(L, sizetabcolo(asize), SJ_PROF_ALLOC_TAB);
    t->gct = ~LJ_TTAB;
    t->nomm = (uint8_t)~0;
    t->colo = (int8_t)asize;
#if defined(STARVEJIT) && LJ_GC64
    t->sj_fb_slot = 0;
    t->sj_fb_gen = 0;
    t->sj_fb_voted = 0;
#endif
    setmref(t->array, (TValue *)((char *)t + sizeof(GCtab)));
    setgcrefnull(t->metatable);
    t->asize = asize;
    t->hmask = 0;
    nilnode = &G(L)->nilnode;
    setmref(t->node, nilnode);
#if LJ_GC64
    setmref(t->freetop, nilnode);
#endif
  } else {  /* Otherwise separately allocate the array part. */
    Node *nilnode;
    t = lj_mem_newobj_t(L, GCtab, SJ_PROF_ALLOC_TAB);
    t->gct = ~LJ_TTAB;
    t->nomm = (uint8_t)~0;
    t->colo = 0;
#if defined(STARVEJIT) && LJ_GC64
    t->sj_fb_slot = 0;
    t->sj_fb_gen = 0;
    t->sj_fb_voted = 0;
#endif
    setmref(t->array, NULL);
    setgcrefnull(t->metatable);
    t->asize = 0;  /* In case the array allocation fails. */
    t->hmask = 0;
    nilnode = &G(L)->nilnode;
    setmref(t->node, nilnode);
#if LJ_GC64
    setmref(t->freetop, nilnode);
#endif
    if (asize > 0) {
      if (asize > LJ_MAX_ASIZE)
	lj_err_msg(L, LJ_ERR_TABOV);
      setmref(t->array, lj_mem_newvec_t(L, asize, TValue, SJ_PROF_ALLOC_TAB_DATA));
      t->asize = asize;
    }
  }
  if (hbits)
    newhpart(L, t, hbits);
  return t;
}

/* Create a new table.
**
** IMPORTANT NOTE: The API differs from lua_createtable()!
**
** The array size is non-inclusive. E.g. asize=128 creates array slots
** for 0..127, but not for 128. If you need slots 1..128, pass asize=129
** (slot 0 is wasted in this case).
**
** The hash size is given in hash bits. hbits=0 means no hash part.
** hbits=1 creates 2 hash slots, hbits=2 creates 4 hash slots and so on.
*/
GCtab *lj_tab_new(lua_State *L, uint32_t asize, uint32_t hbits)
{
  GCtab *t = newtab(L, asize, hbits);
  clearapart(t);
  if (t->hmask > 0) clearhpart(t);
  return t;
}

#if defined(STARVEJIT) && LJ_GC64
/* Adaptive TNEW(0,0) array pre-sizing levels (all colocated <= LJ_MAX_COLOSIZE). */
static const uint8_t sj_tnew_asizes[SJ_TNEW_FB_MAX_AIDX + 1] = {
  0, 2, 4, 8, 16
};

static LJ_AINLINE uint64_t sj_tnew_fb_key(const GCfunc *fn, const BCIns *pc)
{
  return (uint64_t)(uintptr_t)fn * U64x(9e3779b9,7f4a7c15) ^
         (uint64_t)(uintptr_t)pc * U64x(bf58476d,1ce4e5b9);
}

GCtab * LJ_FASTCALL lj_tab_dup_skel(lua_State *L, const SJProtoTpl *ptpl)
{
  global_State *g = G(L);
  GCtab *t = lj_mem_newobj_t(L, GCtab, SJ_PROF_ALLOC_TAB);
  Node *nilnode = &g->nilnode;
  Node *node;
  uint32_t i, nchains;
  t->gct = ~LJ_TTAB;
  t->nomm = ptpl->nomm_safe ? (uint8_t)~0 : 0;
  t->colo = 0;
  t->sj_fb_slot = 0;
  t->sj_fb_gen = 0;
  t->sj_fb_voted = 0;
  setmref(t->array, NULL);
  setgcrefnull(t->metatable);
  t->asize = 0;
  t->hmask = 0;
  setmref(t->node, nilnode);
  setmref(t->freetop, nilnode);
  node = lj_mem_newvec_t(L, ptpl->hsize, Node, SJ_PROF_ALLOC_TAB_DATA);
  setmref(t->node, node);
  t->hmask = (uint32_t)ptpl->hsize - 1u;
  setfreetop(t, node, &node[ptpl->freetop_i]);
  memcpy(node, ptpl->raw_nodes, (size_t)ptpl->hsize * sizeof(Node));
  nchains = ptpl->nchains;
  for (i = 0; i < nchains; i++)
    setmref(node[ptpl->chain_src[i]].next, &node[ptpl->chain_dst[i]]);
  return t;
}

static LJ_AINLINE void sj_tpl_clear_probe(global_State *g)
{
  g->sj_tpl_probe_tab = NULL;
  g->sj_tpl_k1_cnt = 0;
  g->sj_tpl_probe_age = 0;
}

static void sj_tpl_build(lua_State *L, global_State *g, SJTNewFB *fb,
                         GCstr **keys, uint32_t nkeys)
{
  uint32_t hbits = fb->hbits;
  uint32_t hsize = 1u << hbits;
  GCtab *gc_tpl;
  Node *gnode, *raw_nodes;
  uint8_t csrc[SJ_PROTO_TPL_MAX_CHAINS];
  uint8_t cdst[SJ_PROTO_TPL_MAX_CHAINS];
  uint8_t nchains = 0, nomm_safe = 1;
  uint32_t i, idx;
  uint16_t tpl_idx;
  SJProtoTpl *ptpl;
  if (g->sj_tpl_count >= SJ_PROTO_TPL_MAX) {
    fb->tpl_state = 4;
    fb->tpl_id = 0xffffu;
    sj_tpl_clear_probe(g);
    return;
  }
  if (g->sj_tpl_pool == NULL) {
    g->sj_tpl_pool = (SJProtoTpl *)g->allocf(g->allocd, NULL, 0,
                                             SJ_PROTO_TPL_MAX * sizeof(SJProtoTpl));
    if (g->sj_tpl_pool == NULL) {
      fb->tpl_state = 0;
      sj_tpl_clear_probe(g);
      return;
    }
    memset(g->sj_tpl_pool, 0, SJ_PROTO_TPL_MAX * sizeof(SJProtoTpl));
  }
  gc_tpl = lj_tab_new(L, 0, hbits);
  for (i = 0; i < nkeys; i++) {
    GCstr *s = keys[i];
    TValue *tv = lj_tab_setstr(L, gc_tpl, s);
    settabV(L, tv, gc_tpl);
    if (nomm_safe) {
      uint32_t mm;
      for (mm = 0; mm <= MM_FAST; mm++) {
        if (mmname_str(g, mm) == s) {
          nomm_safe = 0;
          break;
        }
      }
    }
  }
  if (gc_tpl->asize != 0 || gc_tpl->hmask != hsize - 1u) {
    fb->tpl_state = 4;
    fb->tpl_id = 0xffffu;
    sj_tpl_clear_probe(g);
    return;
  }
  gnode = noderef(gc_tpl->node);
  for (i = 0; i < hsize; i++) {
    Node *nx = nextnode(&gnode[i]);
    if (nx != NULL) {
      if (nchains >= SJ_PROTO_TPL_MAX_CHAINS) {
        fb->tpl_state = 4;
        fb->tpl_id = 0xffffu;
        sj_tpl_clear_probe(g);
        return;
      }
      csrc[nchains] = (uint8_t)i;
      cdst[nchains] = (uint8_t)(nx - gnode);
      nchains++;
    }
  }
  raw_nodes = (Node *)g->allocf(g->allocd, NULL, 0, (size_t)hsize * sizeof(Node));
  if (raw_nodes == NULL) {
    fb->tpl_state = 0;
    sj_tpl_clear_probe(g);
    return;
  }
  memcpy(raw_nodes, gnode, (size_t)hsize * sizeof(Node));
  for (i = 0; i < hsize; i++) {
    setnilV(&raw_nodes[i].val);
    setmref(raw_nodes[i].next, NULL);
  }
  idx = g->sj_tpl_count;
  tpl_idx = (uint16_t)(idx + 1u);
  ptpl = &g->sj_tpl_pool[idx];
  ptpl->gc_tpl = gc_tpl;
  ptpl->raw_nodes = raw_nodes;
  ptpl->hsize = (uint16_t)hsize;
  ptpl->freetop_i = (uint16_t)(getfreetop(gc_tpl, gnode) - gnode);
  ptpl->hbits = (uint8_t)hbits;
  ptpl->nchains = nchains;
  ptpl->nomm_safe = nomm_safe;
  ptpl->pad = 0;
  if (nchains > 0) {
    memcpy(ptpl->chain_src, csrc, nchains);
    memcpy(ptpl->chain_dst, cdst, nchains);
  }
  gc_tpl->sj_fb_slot = (uint16_t)(0x8000u | tpl_idx);
  g->sj_tpl_count = (uint16_t)(idx + 1u);
  fb->tpl_id = tpl_idx;
  fb->tpl_state = 3;
  sj_tpl_clear_probe(g);
}

GCtab *lj_tab_new_fb(lua_State *L, const BCIns *pc)
{
  global_State *g = G(L);
  SJTNewFB *fb;
  uint64_t key, tag;
  uint32_t slot, asize, hbits;
  GCtab *t;
  if (!g->sj_tnew_presize)
    return lj_tab_new(L, 0, 0);
  if (LJ_UNLIKELY(g->sj_tnew_fb == NULL)) {
    g->sj_tnew_fb = (SJTNewFB *)g->allocf(g->allocd, NULL, 0,
                                          SJ_TNEW_FB_SLOTS * sizeof(SJTNewFB));
    if (LJ_UNLIKELY(g->sj_tnew_fb == NULL))
      return lj_tab_new(L, 0, 0);
    memset(g->sj_tnew_fb, 0, SJ_TNEW_FB_SLOTS * sizeof(SJTNewFB));
  }
  key = sj_tnew_fb_key(curr_func(L), pc);
  tag = key ? key : 1ULL;
  slot = (uint32_t)((key ^ (key >> 32)) & SJ_TNEW_FB_MASK);
  fb = &g->sj_tnew_fb[slot];
  if (LJ_UNLIKELY(g->sj_tpl_probe_tab != NULL) && g->sj_tpl_probe_slot != slot) {
    if (++g->sj_tpl_probe_age >= SJ_PROTO_TPL_PROBE_TIMEOUT) {
      SJTNewFB *pfb = &g->sj_tnew_fb[g->sj_tpl_probe_slot];
      if (pfb->gen == g->sj_tpl_probe_gen &&
          (pfb->tpl_state == 1u || pfb->tpl_state == 2u))
        pfb->tpl_state = 0;
      sj_tpl_clear_probe(g);
    }
  }
  if (LJ_UNLIKELY(fb->tag != tag)) {
    if (g->sj_tpl_probe_tab != NULL && g->sj_tpl_probe_slot == slot)
      sj_tpl_clear_probe(g);
    fb->tag = tag;
    fb->tpl_id = 0;
    fb->hbits = 0;
    fb->asize_idx = 0;
    fb->h_votes = 0;
    fb->a_votes = 0;
    fb->gen++;
    fb->decay_cnt = 0;
    fb->tpl_state = 0;
    fb->alloc_cnt = 0;
  } else {
    if (LJ_LIKELY(fb->tpl_state == 3u) && !g->sj_tnew_tpl_disabled && fb->tpl_id >= 1u)
      return lj_tab_dup_skel(L, &g->sj_tpl_pool[fb->tpl_id - 1u]);
    if (LJ_UNLIKELY(++fb->decay_cnt >= 64u)) {
      fb->decay_cnt = 0;
      if (fb->h_votes > 0) fb->h_votes--;
      if (fb->a_votes > 0) fb->a_votes--;
    }
    if (fb->alloc_cnt < 255u)
      fb->alloc_cnt++;
    if (!g->sj_tnew_tpl_disabled) {
      if (LJ_UNLIKELY(fb->tpl_state == 1u)) {
        if (g->sj_tpl_probe_tab != NULL && g->sj_tpl_probe_slot == slot &&
            g->sj_tpl_probe_gen == fb->gen) {
          GCtab *t1 = g->sj_tpl_probe_tab;
          if (fb->asize_idx != 0 || t1->asize != 0 ||
              t1->hmask > (1u << SJ_TNEW_FB_MAX_HBITS) - 1u) {
            fb->tpl_state = 4;
            fb->tpl_id = 0xffffu;
            sj_tpl_clear_probe(g);
          } else if (fb->hbits < 2u || fb->hbits > SJ_TNEW_FB_MAX_HBITS ||
                     t1->hmask != (1u << fb->hbits) - 1u || fb->h_votes != 0) {
            fb->tpl_state = 0;
            sj_tpl_clear_probe(g);
          } else {
            Node *node = noderef(t1->node);
            uint32_t i, hmask = t1->hmask, cnt = 0;
            int bad = 0;
            for (i = 0; i <= hmask; i++) {
              if (!tvisnil(&node[i].val)) {
                if (!tvisstr(&node[i].key) || cnt >= SJ_PROTO_TPL_MAX_KEYS) {
                  bad = 1;
                  break;
                }
                g->sj_tpl_k1[cnt++] = strV(&node[i].key);
              }
            }
            if (bad || cnt < 3u) {
              fb->tpl_state = 4;
              fb->tpl_id = 0xffffu;
              sj_tpl_clear_probe(g);
            } else {
              g->sj_tpl_k1_cnt = (uint8_t)cnt;
              t = lj_tab_new(L, 0, fb->hbits);
              if (fb->hbits < SJ_TNEW_FB_MAX_HBITS || fb->asize_idx < SJ_TNEW_FB_MAX_AIDX) {
                t->sj_fb_slot = (uint16_t)(slot + 1u);
                t->sj_fb_gen = fb->gen;
                t->sj_fb_voted = 0;
              }
              g->sj_tpl_probe_tab = t;
              g->sj_tpl_probe_age = 0;
              fb->tpl_state = 2;
              return t;
            }
          }
        } else {
          fb->tpl_state = 0;
        }
      } else if (LJ_UNLIKELY(fb->tpl_state == 2u)) {
        if (g->sj_tpl_probe_tab != NULL && g->sj_tpl_probe_slot == slot &&
            g->sj_tpl_probe_gen == fb->gen) {
          GCtab *t2 = g->sj_tpl_probe_tab;
          if (fb->asize_idx != 0 || t2->asize != 0 ||
              t2->hmask > (1u << SJ_TNEW_FB_MAX_HBITS) - 1u) {
            fb->tpl_state = 4;
            fb->tpl_id = 0xffffu;
            sj_tpl_clear_probe(g);
          } else if (fb->hbits < 2u || fb->hbits > SJ_TNEW_FB_MAX_HBITS ||
                     t2->hmask != (1u << fb->hbits) - 1u || fb->h_votes != 0) {
            fb->tpl_state = 0;
            sj_tpl_clear_probe(g);
          } else {
            Node *node = noderef(t2->node);
            uint32_t i, hmask = t2->hmask, ncommon = 0;
            int bad = 0;
            GCstr *k_common[SJ_PROTO_TPL_MAX_KEYS];
            for (i = 0; i <= hmask; i++) {
              if (!tvisnil(&node[i].val) && !tvisstr(&node[i].key)) {
                bad = 1;
                break;
              }
            }
            if (!bad) {
              for (i = 0; i < g->sj_tpl_k1_cnt; i++) {
                cTValue *tv = lj_tab_getstr(t2, g->sj_tpl_k1[i]);
                if (tv != NULL && !tvisnil(tv))
                  k_common[ncommon++] = g->sj_tpl_k1[i];
              }
            }
            if (!bad && ncommon >= 3u && ncommon <= (1u << fb->hbits)) {
              sj_tpl_build(L, g, fb, k_common, ncommon);
            } else {
              fb->tpl_state = 4;
              fb->tpl_id = 0xffffu;
              sj_tpl_clear_probe(g);
            }
          }
        } else {
          fb->tpl_state = 0;
        }
      } else if (fb->tpl_state == 0u && fb->asize_idx == 0u &&
                 fb->hbits >= 2u && fb->hbits <= SJ_TNEW_FB_MAX_HBITS &&
                 fb->alloc_cnt >= 16u && fb->h_votes == 0u &&
                 g->sj_tpl_probe_tab == NULL &&
                 g->sj_tpl_count < SJ_PROTO_TPL_MAX) {
        t = lj_tab_new(L, 0, fb->hbits);
        if (fb->hbits < SJ_TNEW_FB_MAX_HBITS || fb->asize_idx < SJ_TNEW_FB_MAX_AIDX) {
          t->sj_fb_slot = (uint16_t)(slot + 1u);
          t->sj_fb_gen = fb->gen;
          t->sj_fb_voted = 0;
        }
        g->sj_tpl_probe_tab = t;
        g->sj_tpl_probe_slot = (uint16_t)slot;
        g->sj_tpl_probe_gen = fb->gen;
        g->sj_tpl_probe_age = 0;
        g->sj_tpl_k1_cnt = 0;
        fb->tpl_state = 1;
        return t;
      }
    }
  }
  asize = sj_tnew_asizes[fb->asize_idx];
  hbits = fb->hbits;
  t = lj_tab_new(L, asize, hbits);
  if (hbits < SJ_TNEW_FB_MAX_HBITS || fb->asize_idx < SJ_TNEW_FB_MAX_AIDX) {
    t->sj_fb_slot = (uint16_t)(slot + 1u);
    t->sj_fb_gen = fb->gen;
    t->sj_fb_voted = 0;
  }
  return t;
}

#if LJ_HASJIT
GCtab *lj_tab_tnew_fb_hint(global_State *g, GCfunc *fn, const BCIns *pc,
                           uint32_t *asize, uint32_t *hbits)
{
  uint64_t key = sj_tnew_fb_key(fn, pc);
  uint64_t tag = key ? key : 1ULL;
  uint32_t slot = (uint32_t)((key ^ (key >> 32)) & SJ_TNEW_FB_MASK);
  const SJTNewFB *fb = &g->sj_tnew_fb[slot];
  if (fb->tag == tag) {
    if (fb->tpl_state == 3u && !g->sj_tnew_tpl_disabled &&
        fb->tpl_id >= 1u && g->sj_tpl_pool != NULL)
      return g->sj_tpl_pool[fb->tpl_id - 1u].gc_tpl;
    *asize = sj_tnew_asizes[fb->asize_idx];
    *hbits = fb->hbits;
  }
  return NULL;
}
#endif
#endif

/* The API of this function conforms to lua_createtable(). */
GCtab *lj_tab_new_ah(lua_State *L, uint32_t a, uint32_t h)
{
  return lj_tab_new(L, a ? a+1 : 0, hsize2hbits(h));
}

#ifdef STARVEJIT
/* Build Lua 5.1 implicit 'arg' table ({ [1..n], n = n }) into BASE[numparams]. */
void LJ_FASTCALL lj_tab_new_arg(lua_State *L)
{
  TValue *base = L->base;
  TValue *frame = base - 1;
  GCfunc *fn = frame_func(frame);
  GCproto *pt = funcproto(fn);
  ptrdiff_t ftsz = frame_ftsz(frame);
  TValue *vframe = (TValue *)((char *)base - (ftsz & ~(ptrdiff_t)FRAME_TYPEP));
  TValue *vstart = vframe + pt->numparams;
  TValue *vend = base - (1 + LJ_FR2);
  int32_t nvararg = (vend > vstart) ? (int32_t)(vend - vstart) : 0;
  ptrdiff_t base_off = savestack(L, base);
  ptrdiff_t vstart_off = savestack(L, vstart);
  GCtab *t;
  GCstr *nkey;
  int32_t i;

  /* Ensure GC sees only initialized fixed params in current frame. */
  L->top = base + pt->numparams;
  lj_gc_check(L);
  t = lj_tab_new(L, nvararg > 0 ? (uint32_t)(nvararg + 1) : 0u, 1);
  /* Anchor table on stack during population. */
  base = restorestack(L, base_off);
  L->top = base + pt->numparams;
  settabV(L, L->top++, t);

  for (i = 0; i < nvararg; i++) {
    TValue *src = restorestack(L, vstart_off) + i;
    if (!tvisnil(src)) {
      TValue *dst = lj_tab_setint(L, t, i + 1);
      copyTV(L, dst, src);
      lj_gc_barriert(L, t, dst);
    }
  }
  nkey = lj_str_newlit(L, "n");
  {
    TValue *dst = lj_tab_setstr(L, t, nkey);
    setnumV(dst, (lua_Number)nvararg);
    lj_gc_objbarriert(L, t, nkey);
  }
  base = restorestack(L, base_off);
  settabV(L, base + pt->numparams, t);
  L->base = base;
  L->top = base + pt->framesize;
}
#endif

#if LJ_HASJIT
GCtab * LJ_FASTCALL lj_tab_new1(lua_State *L, uint32_t ahsize)
{
  GCtab *t = newtab(L, ahsize & 0xffffff, ahsize >> 24);
  clearapart(t);
  if (t->hmask > 0) clearhpart(t);
  return t;
}

#if defined(SJ_USE_SLAB) && LJ_GC64 && LJ_TARGET_X64
/* Non-throwing slow path for JIT-inlined IR_TNEW (hbits == 0, asize <= 16).
** Returns NULL on OOM so JIT mcode exits cleanly to the interpreter.
*/
GCtab * LJ_FASTCALL lj_tab_new1_slab_slow(lua_State *L, uint32_t asize)
{
  global_State *g = G(L);
  GCSize size = asize > 0 ? sizetabcolo(asize) : (GCSize)sizeof(GCtab);
  GCtab *t = (GCtab *)sj_slab_alloc_nothrow(g, size);
  Node *nilnode;
  if (LJ_UNLIKELY(t == NULL))
    return NULL;
  lj_assertG(checkptrGC(t),
             "allocated memory address %p outside required range", t);
  g->gc.total += size;
  setgcrefr(t->nextgc, g->gc.root);
  setgcref(g->gc.root, obj2gco(t));
  g->gcgen.young_objs++;
  newwhite(g, t);
  t->gct = ~LJ_TTAB;
  t->nomm = (uint8_t)~0;
  t->colo = (int8_t)asize;
  t->sj_fb_slot = 0;
  t->sj_fb_gen = 0;
  t->sj_fb_voted = 0;
  setmref(t->array, asize > 0 ? (TValue *)((char *)t + sizeof(GCtab)) : NULL);
  setgcrefnull(t->metatable);
  t->asize = asize;
  t->hmask = 0;
  nilnode = &g->nilnode;
  setmref(t->node, nilnode);
  setmref(t->freetop, nilnode);
  if (asize > 0)
    clearapart(t);
  sj_prof_on_alloc(L, (size_t)size, SJ_PROF_ALLOC_TAB);
  return t;
}
#endif
#endif

/* Duplicate a table. */
GCtab * LJ_FASTCALL lj_tab_dup(lua_State *L, const GCtab *kt)
{
  GCtab *t;
  uint32_t asize, hmask;
#if defined(STARVEJIT) && LJ_GC64
  if (LJ_UNLIKELY(kt->sj_fb_slot & 0x8000u)) {
    global_State *g = G(L);
    uint32_t tidx = (uint32_t)(kt->sj_fb_slot & 0x7fffu);
    lj_assertL(tidx >= 1u && tidx <= g->sj_tpl_count && g->sj_tpl_pool != NULL,
               "bad proto-table template index %u", tidx);
    return lj_tab_dup_skel(L, &g->sj_tpl_pool[tidx - 1u]);
  }
#endif
  t = newtab(L, kt->asize, kt->hmask > 0 ? lj_fls(kt->hmask)+1 : 0);
  lj_assertL(kt->asize == t->asize && kt->hmask == t->hmask,
	     "mismatched size of table and template");
  t->nomm = 0;  /* Keys with metamethod names may be present. */
  asize = kt->asize;
  if (asize > 0) {
    TValue *array = tvref(t->array);
    TValue *karray = tvref(kt->array);
    if (asize < 64) {  /* An inlined loop beats memcpy for < 512 bytes. */
      uint32_t i;
      for (i = 0; i < asize; i++)
	copyTV(L, &array[i], &karray[i]);
    } else {
      memcpy(array, karray, asize*sizeof(TValue));
    }
  }
  hmask = kt->hmask;
  if (hmask > 0) {
    uint32_t i;
    Node *node = noderef(t->node);
    Node *knode = noderef(kt->node);
    ptrdiff_t d = (char *)node - (char *)knode;
    setfreetop(t, node, (Node *)((char *)getfreetop(kt, knode) + d));
    for (i = 0; i <= hmask; i++) {
      Node *kn = &knode[i];
      Node *n = &node[i];
      Node *next = nextnode(kn);
      /* Don't use copyTV here, since it asserts on a copy of a dead key. */
      n->val = kn->val; n->key = kn->key;
      if (tvistab(&n->val)) setnilV(&n->val); /* Replace nil value marker. */
      setmref(n->next, next == NULL? next : (Node *)((char *)next + d));
    }
  }
  return t;
}

/* Clear a table. */
void LJ_FASTCALL lj_tab_clear(GCtab *t)
{
  clearapart(t);
  if (t->hmask > 0) {
    Node *node = noderef(t->node);
    setfreetop(t, node, &node[t->hmask+1]);
    clearhpart(t);
  }
}

/* Free a table. */
void LJ_FASTCALL lj_tab_free(global_State *g, GCtab *t)
{
  if (t->hmask > 0)
    lj_mem_freevec(g, noderef(t->node), t->hmask+1, Node);
  if (t->asize > 0 && LJ_MAX_COLOSIZE != 0 && t->colo <= 0)
    lj_mem_freevec(g, tvref(t->array), t->asize, TValue);
  if (LJ_MAX_COLOSIZE != 0 && t->colo)
    lj_mem_free(g, t, sizetabcolo((uint32_t)t->colo & 0x7f));
  else
    lj_mem_freet(g, t);
}

/* -- Table resizing ------------------------------------------------------ */

/* Resize a table to fit the new array/hash part sizes. */
void lj_tab_resize(lua_State *L, GCtab *t, uint32_t asize, uint32_t hbits)
{
  Node *oldnode = noderef(t->node);
  uint32_t oldasize = t->asize;
  uint32_t oldhmask = t->hmask;
#ifdef STARVEJIT
  {
    global_State *g = G(L);
    if (LJ_UNLIKELY(tvistab(&g->registrytv) && t == tabV(&g->registrytv)))
      memset(g->sj_udmt_cache, 0, sizeof(g->sj_udmt_cache));
  }
#endif
  if (asize > oldasize) {  /* Array part grows? */
    TValue *array;
    uint32_t i;
    if (asize > LJ_MAX_ASIZE)
      lj_err_msg(L, LJ_ERR_TABOV);
    if (LJ_MAX_COLOSIZE != 0 && t->colo > 0) {
      /* A colocated array must be separated and copied. */
      TValue *oarray = tvref(t->array);
      array = lj_mem_newvec_t(L, asize, TValue, SJ_PROF_ALLOC_TAB_DATA);
      t->colo = (int8_t)(t->colo | 0x80);  /* Mark as separated (colo < 0). */
      for (i = 0; i < oldasize; i++)
	copyTV(L, &array[i], &oarray[i]);
    } else {
      array = (TValue *)lj_mem_realloc_t(L, tvref(t->array),
			  oldasize*sizeof(TValue), asize*sizeof(TValue),
			  SJ_PROF_ALLOC_TAB_DATA);
    }
    setmref(t->array, array);
    t->asize = asize;
    for (i = oldasize; i < asize; i++)  /* Clear newly allocated slots. */
      setnilV(&array[i]);
  }
  /* Create new (empty) hash part. */
  if (hbits) {
    newhpart(L, t, hbits);
    clearhpart(t);
  } else {
    global_State *g = G(L);
    setmref(t->node, &g->nilnode);
#if LJ_GC64
    setmref(t->freetop, &g->nilnode);
#endif
    t->hmask = 0;
  }
  if (asize < oldasize) {  /* Array part shrinks? */
    TValue *array = tvref(t->array);
    uint32_t i;
    t->asize = asize;  /* Note: This 'shrinks' even colocated arrays. */
#ifdef STARVEJIT
    for (i = asize ? asize : 1; i < oldasize; i++)  /* Reinsert old array values (1-based). */
#else
    for (i = asize; i < oldasize; i++)  /* Reinsert old array values. */
#endif
      if (!tvisnil(&array[i]))
	copyTV(L, lj_tab_setinth(L, t, (int32_t)i), &array[i]);
    /* Physically shrink only separated arrays. */
    if (LJ_MAX_COLOSIZE != 0 && t->colo <= 0)
      setmref(t->array, lj_mem_realloc(L, array,
	      oldasize*sizeof(TValue), asize*sizeof(TValue)));
  }
  if (oldhmask > 0) {  /* Reinsert pairs from old hash part. */
    global_State *g;
    uint32_t i;
#ifdef STARVEJIT
    /* PUC-Rio Lua 5.1 reinserts old hash nodes in reverse order. */
    for (i = oldhmask + 1; i-- > 0; ) {
      Node *n = &oldnode[i];
      if (!tvisnil(&n->val))
	copyTV(L, lj_tab_set(L, t, &n->key), &n->val);
    }
#else
    for (i = 0; i <= oldhmask; i++) {
      Node *n = &oldnode[i];
      if (!tvisnil(&n->val))
	copyTV(L, lj_tab_set(L, t, &n->key), &n->val);
    }
#endif
    g = G(L);
    lj_mem_freevec(g, oldnode, oldhmask+1, Node);
  }
}

static uint32_t countint(cTValue *key, uint32_t *bins)
{
  lj_assertX(!tvisint(key), "bad integer key");
  if (tvisnum(key)) {
    int64_t i64;
    int32_t k;
#ifdef STARVEJIT
    if (lj_num2int_cond(numV(key), i64, k, (uint32_t)(i64 - 1) < LJ_MAX_ASIZE - 1)) {
      bins[(k == 1 ? 0 : 1 + lj_fls((uint32_t)(k - 1)))]++;
      return 1;
    }
#else
    if (lj_num2int_cond(numV(key), i64, k, (uint32_t)i64 < LJ_MAX_ASIZE)) {
      bins[(k > 2 ? lj_fls((uint32_t)(k-1)) : 0)]++;
      return 1;
    }
#endif
  }
  return 0;
}

static uint32_t countarray(const GCtab *t, uint32_t *bins)
{
  uint32_t na, b, i;
  if (t->asize == 0) return 0;
#ifdef STARVEJIT
  for (na = 0, i = 1, b = 0; b < LJ_MAX_ABITS; b++) {
    uint32_t n, top = 1u << b;
    TValue *array;
    if (top >= t->asize) {
      top = t->asize - 1;
      if (i > top)
	break;
    }
    array = tvref(t->array);
    for (n = 0; i <= top; i++)
      if (!tvisnil(&array[i]))
	n++;
    bins[b] += n;
    na += n;
  }
#else
  for (na = i = b = 0; b < LJ_MAX_ABITS; b++) {
    uint32_t n, top = 2u << b;
    TValue *array;
    if (top >= t->asize) {
      top = t->asize-1;
      if (i > top)
	break;
    }
    array = tvref(t->array);
    for (n = 0; i <= top; i++)
      if (!tvisnil(&array[i]))
	n++;
    bins[b] += n;
    na += n;
  }
#endif
  return na;
}

static uint32_t counthash(const GCtab *t, uint32_t *bins, uint32_t *narray)
{
  uint32_t total, na, i, hmask = t->hmask;
  Node *node = noderef(t->node);
  for (total = na = 0, i = 0; i <= hmask; i++) {
    Node *n = &node[i];
    if (!tvisnil(&n->val)) {
      na += countint(&n->key, bins);
      total++;
    }
  }
  *narray += na;
  return total;
}

static uint32_t bestasize(uint32_t bins[], uint32_t *narray)
{
  uint32_t b, sum, na = 0, sz = 0, nn = *narray;
#ifdef STARVEJIT
  for (b = 0, sum = 0; 2*nn > (1u<<b) && sum != nn; b++)
    if (bins[b] > 0 && 2*(sum += bins[b]) > (1u<<b)) {
      sz = (1u<<b) + 1;
      na = sum;
    }
#else
  for (b = 0, sum = 0; 2*nn > (1u<<b) && sum != nn; b++)
    if (bins[b] > 0 && 2*(sum += bins[b]) > (1u<<b)) {
      sz = (2u<<b)+1;
      na = sum;
    }
#endif
  *narray = sz;
  return na;
}

static void rehashtab(lua_State *L, GCtab *t, cTValue *ek)
{
  uint32_t bins[LJ_MAX_ABITS];
  uint32_t total, asize, na, i, hbits;
  for (i = 0; i < LJ_MAX_ABITS; i++) bins[i] = 0;
  asize = countarray(t, bins);
  total = 1 + asize;
  total += counthash(t, bins, &asize);
  asize += countint(ek, bins);
  na = bestasize(bins, &asize);
  total -= na;
  hbits = hsize2hbits(total);
#if defined(STARVEJIT) && LJ_GC64
  if (t->sj_fb_slot && !(t->sj_fb_slot & 0x8000u)) {
    global_State *g = G(L);
    if (g->sj_tnew_presize && g->sj_tnew_fb) {
      SJTNewFB *fb = &g->sj_tnew_fb[t->sj_fb_slot - 1u];
      if (t->sj_fb_gen == fb->gen) {
	uint8_t voted_h = t->sj_fb_voted & 0x0fu;
	uint8_t voted_a = (t->sj_fb_voted >> 4) & 0x0fu;
	if (fb->hbits < SJ_TNEW_FB_MAX_HBITS && hbits > fb->hbits &&
	    voted_h <= fb->hbits) {
	  voted_h = (uint8_t)(fb->hbits + 1u);
	  if (++fb->h_votes >= 3u) {
	    fb->hbits++;
	    fb->h_votes = 0;
	  }
	}
	if (fb->asize_idx < SJ_TNEW_FB_MAX_AIDX &&
	    asize > sj_tnew_asizes[fb->asize_idx] &&
	    voted_a <= fb->asize_idx) {
	  voted_a = (uint8_t)(fb->asize_idx + 1u);
	  if (++fb->a_votes >= 3u) {
	    fb->asize_idx++;
	    fb->a_votes = 0;
	  }
	}
	t->sj_fb_voted = (uint8_t)((voted_a << 4) | voted_h);
      } else {
	t->sj_fb_slot = 0;
      }
    }
  }
#endif
  lj_tab_resize(L, t, asize, hbits);
}

void lj_tab_reasize(lua_State *L, GCtab *t, uint32_t nasize)
{
#ifdef STARVEJIT
  if (nasize >= t->asize)
    lj_tab_resize(L, t, nasize+1, t->hmask > 0 ? lj_fls(t->hmask)+1 : 0);
#else
  lj_tab_resize(L, t, nasize+1, t->hmask > 0 ? lj_fls(t->hmask)+1 : 0);
#endif
}

/* -- Table getters ------------------------------------------------------- */

cTValue * LJ_FASTCALL lj_tab_getinth(GCtab *t, int32_t key)
{
  TValue k;
  Node *n;
  k.n = (lua_Number)key;
  n = hashnum(t, &k);
  do {
    if (tvisnum(&n->key) && n->key.n == k.n)
      return &n->val;
  } while ((n = nextnode(n)));
  return NULL;
}

cTValue *lj_tab_getstr(GCtab *t, const GCstr *key)
{
  Node *n = hashstr(t, key);
#if LJ_GC64
  uint64_t ktv = ((uint64_t)LJ_TSTR << 47) | (uint64_t)(uintptr_t)key;
  do {
    if (n->key.u64 == ktv)
      return &n->val;
  } while ((n = nextnode(n)));
#else
  do {
    if (tvisstr(&n->key) && strV(&n->key) == key)
      return &n->val;
  } while ((n = nextnode(n)));
#endif
  return NULL;
}

cTValue *lj_tab_get(lua_State *L, GCtab *t, cTValue *key)
{
  if (tvisstr(key)) {
    cTValue *tv = lj_tab_getstr(t, strV(key));
    if (tv)
      return tv;
  } else if (tvisint(key)) {
    cTValue *tv = lj_tab_getint(t, intV(key));
    if (tv)
      return tv;
  } else if (tvisnum(key)) {
    int64_t i64;
    int32_t k;
    if (lj_num2int_check(numV(key), i64, k)) {
      cTValue *tv = lj_tab_getint(t, k);
      if (tv)
	return tv;
    } else {
      goto genlookup;  /* Else use the generic lookup. */
    }
  } else if (!tvisnil(key)) {
    Node *n;
  genlookup:
    n = hashkey(t, key);
    do {
      if (lj_obj_equal(&n->key, key))
	return &n->val;
    } while ((n = nextnode(n)));
  }
  return niltv(L);
}

/* -- Table setters ------------------------------------------------------- */

/* Insert new key. Use Brent's variation to optimize the chain length. */
TValue *lj_tab_newkey(lua_State *L, GCtab *t, cTValue *key)
{
  Node *n;
#ifdef STARVEJIT
  {
    global_State *g = G(L);
    if (LJ_UNLIKELY(tvistab(&g->registrytv) && t == tabV(&g->registrytv)))
      memset(g->sj_udmt_cache, 0, sizeof(g->sj_udmt_cache));
  }
#endif
  n = hashkey(t, key);
  if (!tvisnil(&n->val) || t->hmask == 0) {
    Node *nodebase = noderef(t->node);
    Node *collide, *freenode = getfreetop(t, nodebase);
    lj_assertL(freenode >= nodebase && freenode <= nodebase+t->hmask+1,
	       "bad freenode");
    do {
      if (freenode == nodebase) {  /* No free node found? */
	rehashtab(L, t, key);  /* Rehash table. */
	return lj_tab_set(L, t, key);  /* Retry key insertion. */
      }
    } while (!tvisnil(&(--freenode)->key));
    setfreetop(t, nodebase, freenode);
    lj_assertL(freenode != &G(L)->nilnode, "store to fallback hash");
    collide = hashkey(t, &n->key);
    if (collide != n) {  /* Colliding node not the main node? */
      while (noderef(collide->next) != n)  /* Find predecessor. */
	collide = nextnode(collide);
      setmref(collide->next, freenode);  /* Relink chain. */
      /* Copy colliding node into free node and free main node. */
      freenode->val = n->val;
      freenode->key = n->key;
      freenode->next = n->next;
      setmref(n->next, NULL);
      setnilV(&n->val);
      /* Rechain pseudo-resurrected string keys with colliding hashes. */
      while (nextnode(freenode)) {
	Node *nn = nextnode(freenode);
	if (!tvisnil(&nn->val) && hashkey(t, &nn->key) == n) {
	  freenode->next = nn->next;
	  nn->next = n->next;
	  setmref(n->next, nn);
	  /*
	  ** Rechaining a resurrected string key creates a new dilemma:
	  ** Another string key may have originally been resurrected via
	  ** _any_ of the previous nodes as a chain anchor. Including
	  ** a node that had to be moved, which makes them unreachable.
	  ** It's not feasible to check for all previous nodes, so rechain
	  ** any string key that's currently in a non-main positions.
	  */
	  while ((nn = nextnode(freenode))) {
	    if (!tvisnil(&nn->val)) {
	      Node *mn = hashkey(t, &nn->key);
	      if (mn != freenode && mn != nn) {
		freenode->next = nn->next;
		nn->next = mn->next;
		setmref(mn->next, nn);
	      } else {
		freenode = nn;
	      }
	    } else {
	      freenode = nn;
	    }
	  }
	  break;
	} else {
	  freenode = nn;
	}
      }
    } else {  /* Otherwise use free node. */
      setmrefr(freenode->next, n->next);  /* Insert into chain. */
      setmref(n->next, freenode);
      n = freenode;
    }
  }
  n->key.u64 = key->u64;
  if (LJ_UNLIKELY(tvismzero(&n->key)))
    n->key.u64 = 0;
  lj_gc_barriert(L, t, key);
  lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
  return &n->val;
}

TValue *lj_tab_setinth(lua_State *L, GCtab *t, int32_t key)
{
  TValue k;
  Node *n;
  k.n = (lua_Number)key;
  n = hashnum(t, &k);
  do {
    if (tvisnum(&n->key) && n->key.n == k.n)
      return &n->val;
  } while ((n = nextnode(n)));
  return lj_tab_newkey(L, t, &k);
}

TValue *lj_tab_setstr(lua_State *L, GCtab *t, const GCstr *key)
{
  TValue k;
  Node *n = hashstr(t, key);
#if LJ_GC64
  uint64_t ktv = ((uint64_t)LJ_TSTR << 47) | (uint64_t)(uintptr_t)key;
  do {
    if (n->key.u64 == ktv)
      return &n->val;
  } while ((n = nextnode(n)));
#else
  do {
    if (tvisstr(&n->key) && strV(&n->key) == key)
      return &n->val;
  } while ((n = nextnode(n)));
#endif
  setstrV(L, &k, key);
  return lj_tab_newkey(L, t, &k);
}

TValue *lj_tab_set(lua_State *L, GCtab *t, cTValue *key)
{
  Node *n;
  t->nomm = 0;  /* Invalidate negative metamethod cache. */
  if (tvisstr(key)) {
    return lj_tab_setstr(L, t, strV(key));
  } else if (tvisint(key)) {
    return lj_tab_setint(L, t, intV(key));
  } else if (tvisnum(key)) {
    int64_t i64;
    int32_t k;
    if (lj_num2int_check(numV(key), i64, k))
      return lj_tab_setint(L, t, k);
    if (tvisnan(key))
      lj_err_msg(L, LJ_ERR_NANIDX);
    /* Else use the generic lookup. */
  } else if (tvisnil(key)) {
    lj_err_msg(L, LJ_ERR_NILIDX);
  }
  n = hashkey(t, key);
  do {
    if (lj_obj_equal(&n->key, key))
      return &n->val;
  } while ((n = nextnode(n)));
  return lj_tab_newkey(L, t, key);
}

/* -- Table traversal ----------------------------------------------------- */

/* Table traversal indexes:
**
** Array key index: [0 .. t->asize-1]
** Hash key index:  [t->asize .. t->asize+t->hmask]
** Invalid key:     ~0
*/

/* Get the successor traversal index of a key. */
uint32_t LJ_FASTCALL lj_tab_keyindex(GCtab *t, cTValue *key)
{
  TValue tmp;
  if (tvisint(key)) {
    int32_t k = intV(key);
    if (inarray(t, k))
      return (uint32_t)k + 1;
    setnumV(&tmp, (lua_Number)k);
    key = &tmp;
  } else if (tvisnum(key)) {
    int64_t i64;
    int32_t k;
#ifdef STARVEJIT
    if (lj_num2int_cond(numV(key), i64, k, i64 > 0 && (uint32_t)i64 < t->asize))
#else
    if (lj_num2int_cond(numV(key), i64, k, (uint32_t)i64 < t->asize))
#endif
      return (uint32_t)k + 1;
  }
  if (!tvisnil(key)) {
    Node *n = hashkey(t, key);
    do {
      if (lj_obj_equal(&n->key, key))
	return t->asize + (uint32_t)((n+1) - noderef(t->node));
    } while ((n = nextnode(n)));
    if (key->u32.hi == LJ_KEYINDEX)  /* Despecialized ITERN while running. */
      return key->u32.lo;
    return ~0u;  /* Invalid key to next. */
  }
  return 0;  /* A nil key starts the traversal. */
}

/* Get the next key/value pair of a table traversal. */
int lj_tab_next(GCtab *t, cTValue *key, TValue *o)
{
  uint32_t idx = lj_tab_keyindex(t, key);  /* Find successor index of key. */
  /* First traverse the array part. */
  for (; idx < t->asize; idx++) {
    cTValue *a = arrayslot(t, idx);
    if (LJ_LIKELY(!tvisnil(a))) {
      setintV(o, idx);
      o[1] = *a;
      return 1;
    }
  }
  idx -= t->asize;
  /* Then traverse the hash part. */
  for (; idx <= t->hmask; idx++) {
    Node *n = &noderef(t->node)[idx];
    if (!tvisnil(&n->val)) {
      o[0] = n->key;
      o[1] = n->val;
      return 1;
    }
  }
  return (int32_t)idx < 0 ? -1 : 0;  /* Invalid key or end of traversal. */
}

/* -- Table length calculation -------------------------------------------- */

/* Compute table length. Slow path with mixed array/hash lookups. */
LJ_NOINLINE static MSize tab_len_slow(GCtab *t, size_t hi)
{
  cTValue *tv;
  size_t lo = hi;
  hi++;
  /* Widening search for an upper bound. */
  while ((tv = lj_tab_getint(t, (int32_t)hi)) && !tvisnil(tv)) {
    lo = hi;
    hi += hi;
    if (hi > (size_t)(0x7fffffff - 2)) {  /* Punt and do a linear search. */
      lo = 1;
      while ((tv = lj_tab_getint(t, (int32_t)lo)) && !tvisnil(tv)) lo++;
      return (MSize)(lo - 1);
    }
  }
  /* Binary search to find a non-nil to nil transition. */
  while (hi - lo > 1) {
    size_t mid = (lo+hi) >> 1;
    cTValue *tvb = lj_tab_getint(t, (int32_t)mid);
    if (tvb && !tvisnil(tvb)) lo = mid; else hi = mid;
  }
  return (MSize)lo;
}

/* Compute table length. Fast path. */
MSize LJ_FASTCALL lj_tab_len(GCtab *t)
{
  size_t hi = (size_t)t->asize;
  if (hi) hi--;
  /* In a growing array the last array element is very likely nil. */
  if (hi > 0 && LJ_LIKELY(tvisnil(arrayslot(t, hi)))) {
    /* Binary search to find a non-nil to nil transition in the array. */
    size_t lo = 0;
    while (hi - lo > 1) {
      size_t mid = (lo+hi) >> 1;
      if (tvisnil(arrayslot(t, mid))) hi = mid; else lo = mid;
    }
    return (MSize)lo;
  }
  /* Without a hash part, there's an implicit nil after the last element. */
  return t->hmask ? tab_len_slow(t, hi) : (MSize)hi;
}

#if LJ_HASJIT
/* Verify hinted table length or compute it. */
MSize LJ_FASTCALL lj_tab_len_hint(GCtab *t, size_t hint)
{
  size_t asize = (size_t)t->asize;
  cTValue *tv = arrayslot(t, hint);
  if (LJ_LIKELY(hint+1 < asize)) {
    if (LJ_LIKELY(!tvisnil(tv) && tvisnil(tv+1))) return (MSize)hint;
  } else if (hint+1 <= asize && LJ_LIKELY(t->hmask == 0) && !tvisnil(tv)) {
    return (MSize)hint;
  }
  return lj_tab_len(t);
}
#endif

