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
#include "lj_meta.h"
#include "lj_state.h"
#include "lj_str.h"
#include "lj_trace.h"
#include "sj_profiler.h"
#endif

/* -- Object hashing ------------------------------------------------------ */

/* Hash an arbitrary key and return its anchor position in the hash table. */
static LJ_AINLINE Node *hashkey(const GCtab *t, cTValue *key)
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
#if defined(STARVEJIT) && LJ_GC64
  t->sj_str_bloom = 0;
#endif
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
#if defined(STARVEJIT) && defined(SJ_USE_SLAB) && LJ_GC64
  global_State *g = G(L);
  if (LJ_LIKELY(!g->sj_prof_alloc_on && asize <= LJ_MAX_COLOSIZE &&
                hbits <= SJ_SLAB_MAX_HBITS)) {
    if (asize == 0 && hbits >= 1u && hbits <= SJ_TAB_COLO_HASH_MAX) {
      uint32_t hsize = 1u << hbits;
      GCSize totalsz = (GCSize)sizetabcolohash(hbits);
      Node *node;
      t = (GCtab *)sj_slab_alloc_fast(g, totalsz);
      if (LJ_UNLIKELY(t == NULL))
        lj_err_mem(L);
      lj_assertG(checkptrGC(t),
                 "allocated memory address %p outside required range", t);
      g->gc.total += totalsz;
      setgcrefr(t->nextgc, g->gc.root);
      setgcref(g->gc.root, obj2gco(t));
      g->gcgen.young_objs++;
      newwhite(g, t);
      t->gct = ~LJ_TTAB;
      t->nomm = SJ_TAB_NOMM_INIT;
      t->colo = (int8_t)(SJ_TAB_COLO_HASH | hbits);
      t->sj_fb_slot = 0;
      t->sj_fb_gen = 0;
      t->sj_fb_voted = 0;
      setmref(t->array, NULL);
      setgcrefnull(t->metatable);
      t->asize = 0;
      t->hmask = hsize - 1u;
      node = (Node *)((char *)t + sizeof(GCtab));
      setmref(t->node, node);
      setfreetop(t, node, &node[hsize]);
      t->sj_str_bloom = 0;
      return t;
    }
    GCSize tsz = (LJ_MAX_COLOSIZE != 0 && asize > 0)
                   ? sizetabcolo(asize)
                   : (GCSize)sizeof(GCtab);
    t = (GCtab *)sj_slab_alloc_fast(g, tsz);
    if (LJ_UNLIKELY(t == NULL))
      lj_err_mem(L);
    lj_assertG(checkptrGC(t),
               "allocated memory address %p outside required range", t);
    if (hbits > 0) {
      uint32_t hsize = 1u << hbits;
      GCSize nsz = (GCSize)hsize * (GCSize)sizeof(Node);
      Node *node = (Node *)sj_slab_alloc_fast(g, nsz);
      if (LJ_UNLIKELY(node == NULL)) {
        sj_slab_free_raw(g, t, tsz);
        lj_err_mem(L);
      }
      g->gc.total += tsz + nsz;
      setgcrefr(t->nextgc, g->gc.root);
      setgcref(g->gc.root, obj2gco(t));
      g->gcgen.young_objs++;
      newwhite(g, t);
      t->gct = ~LJ_TTAB;
      t->nomm = SJ_TAB_NOMM_INIT;
      t->colo = (int8_t)asize;
      t->sj_fb_slot = 0;
      t->sj_fb_gen = 0;
      t->sj_fb_voted = 0;
      setmref(t->array, asize > 0 ? (TValue *)((char *)t + sizeof(GCtab)) : NULL);
      setgcrefnull(t->metatable);
      t->asize = asize;
      t->hmask = hsize - 1u;
      setmref(t->node, node);
      setfreetop(t, node, &node[hsize]);
      t->sj_str_bloom = 0;
      return t;
    } else {
      Node *nilnode = &g->nilnode;
      g->gc.total += tsz;
      setgcrefr(t->nextgc, g->gc.root);
      setgcref(g->gc.root, obj2gco(t));
      g->gcgen.young_objs++;
      newwhite(g, t);
      t->gct = ~LJ_TTAB;
      t->nomm = SJ_TAB_NOMM_INIT;
      t->colo = (int8_t)asize;
      t->sj_fb_slot = 0;
      t->sj_fb_gen = 0;
      t->sj_fb_voted = 0;
      setmref(t->array, asize > 0 ? (TValue *)((char *)t + sizeof(GCtab)) : NULL);
      setgcrefnull(t->metatable);
      t->asize = asize;
      t->hmask = 0;
      setmref(t->node, nilnode);
      t->sj_freetop_ofs = 0;
      t->sj_str_bloom = 0;
      return t;
    }
  }
#endif
  /* First try to colocate small hash-only tables (hbits 1..3 -> 112/160/256B). */
#if defined(STARVEJIT) && LJ_GC64
  if (asize == 0 && hbits >= 1u && hbits <= SJ_TAB_COLO_HASH_MAX) {
    uint32_t hsize = 1u << hbits;
    Node *node;
    lj_assertL((sizeof(GCtab) & 7) == 0, "bad GCtab size");
    t = (GCtab *)lj_mem_newgco_t(L, (GCSize)sizetabcolohash(hbits), SJ_PROF_ALLOC_TAB);
    t->gct = ~LJ_TTAB;
    t->nomm = SJ_TAB_NOMM_INIT;
    t->colo = (int8_t)(SJ_TAB_COLO_HASH | hbits);
    t->sj_fb_slot = 0;
    t->sj_fb_gen = 0;
    t->sj_fb_voted = 0;
    setmref(t->array, NULL);
    setgcrefnull(t->metatable);
    t->asize = 0;
    t->hmask = hsize - 1u;
    node = (Node *)((char *)t + sizeof(GCtab));
    setmref(t->node, node);
    setfreetop(t, node, &node[hsize]);
    t->sj_str_bloom = 0;
    return t;
  }
#endif
  /* First try to colocate the array part. */
  if (LJ_MAX_COLOSIZE != 0 && asize > 0 && asize <= LJ_MAX_COLOSIZE) {
    Node *nilnode;
    lj_assertL((sizeof(GCtab) & 7) == 0, "bad GCtab size");
    t = (GCtab *)lj_mem_newgco_t(L, sizetabcolo(asize), SJ_PROF_ALLOC_TAB);
    t->gct = ~LJ_TTAB;
    t->nomm = SJ_TAB_NOMM_INIT;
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
#if defined(STARVEJIT) && LJ_GC64
    t->sj_freetop_ofs = 0;
    t->sj_str_bloom = 0;
#elif LJ_GC64
    setmref(t->freetop, nilnode);
#endif
  } else {  /* Otherwise separately allocate the array part. */
    Node *nilnode;
    t = lj_mem_newobj_t(L, GCtab, SJ_PROF_ALLOC_TAB);
    t->gct = ~LJ_TTAB;
    t->nomm = SJ_TAB_NOMM_INIT;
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
#if defined(STARVEJIT) && LJ_GC64
    t->sj_freetop_ofs = 0;
    t->sj_str_bloom = 0;
#elif LJ_GC64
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
  GCtab *t;
  Node *node;
  uint32_t i, nchains;
  size_t node_sz;
  int colo_hash;
  if (LJ_UNLIKELY(ptpl->retired)) {
    while (ptpl->retired && ptpl->upgrade_id >= 1u &&
           ptpl->upgrade_id <= g->sj_tpl_count && g->sj_tpl_pool != NULL) {
      ptpl = &g->sj_tpl_pool[ptpl->upgrade_id - 1u];
    }
    if (ptpl->retired && ptpl->upgrade_hbits >= 1u &&
        ptpl->upgrade_hbits <= SJ_SLAB_MAX_HBITS) {
      t = lj_tab_new(L, 0, ptpl->upgrade_hbits);
      if (ptpl->upgrade_hbits < SJ_TNEW_FB_MAX_HBITS) {
        t->sj_fb_slot = (uint16_t)(ptpl->fb_slot & SJ_TAB_FB_SLOT_MASK);
        t->sj_fb_gen = ptpl->fb_gen;
        t->sj_fb_voted = 0;
      }
      return t;
    }
  }
  node_sz = (size_t)ptpl->hsize * sizeof(Node);
  colo_hash = (ptpl->hbits >= 1u && ptpl->hbits <= SJ_TAB_COLO_HASH_MAX);
#ifdef SJ_USE_SLAB
  if (LJ_LIKELY(!g->sj_prof_alloc_on)) {
    if (colo_hash) {
      GCSize totalsz = (GCSize)(sizeof(GCtab) + node_sz);
      t = (GCtab *)sj_slab_alloc_fast(g, totalsz);
      if (LJ_UNLIKELY(t == NULL))
        lj_err_mem(L);
      lj_assertG(checkptrGC(t),
                 "allocated memory address %p outside required range", t);
      node = (Node *)((char *)t + sizeof(GCtab));
      g->gc.total += totalsz;
    } else {
      t = (GCtab *)sj_slab_alloc_fast(g, (GCSize)sizeof(GCtab));
      if (LJ_UNLIKELY(t == NULL))
        lj_err_mem(L);
      lj_assertG(checkptrGC(t),
                 "allocated memory address %p outside required range", t);
      node = (Node *)sj_slab_alloc_fast(g, (GCSize)node_sz);
      if (LJ_UNLIKELY(node == NULL)) {
        sj_slab_free_raw(g, t, (GCSize)sizeof(GCtab));
        lj_err_mem(L);
      }
      g->gc.total += (GCSize)sizeof(GCtab) + (GCSize)node_sz;
    }
    setgcrefr(t->nextgc, g->gc.root);
    setgcref(g->gc.root, obj2gco(t));
    g->gcgen.young_objs++;
    newwhite(g, t);
    t->gct = ~LJ_TTAB;
    t->nomm = ptpl->nomm_safe ? SJ_TAB_NOMM_INIT : 0;
    t->colo = colo_hash ? (int8_t)(SJ_TAB_COLO_HASH | ptpl->hbits) : 0;
    t->sj_fb_slot = ptpl->fb_slot;
    t->sj_fb_gen = ptpl->fb_gen;
    t->sj_fb_voted = 0;
    setmref(t->array, NULL);
    setgcrefnull(t->metatable);
    t->asize = 0;
    setmref(t->node, node);
    t->hmask = (uint32_t)ptpl->hsize - 1u;
    setfreetop(t, node, &node[ptpl->freetop_i]);
    t->sj_str_bloom = ptpl->str_bloom;
  } else
#endif
  {
    if (colo_hash) {
      t = (GCtab *)lj_mem_newgco_t(L, (GCSize)(sizeof(GCtab) + node_sz), SJ_PROF_ALLOC_TAB);
      node = (Node *)((char *)t + sizeof(GCtab));
      t->gct = ~LJ_TTAB;
      t->nomm = ptpl->nomm_safe ? SJ_TAB_NOMM_INIT : 0;
      t->colo = (int8_t)(SJ_TAB_COLO_HASH | ptpl->hbits);
      t->sj_fb_slot = ptpl->fb_slot;
      t->sj_fb_gen = ptpl->fb_gen;
      t->sj_fb_voted = 0;
      setmref(t->array, NULL);
      setgcrefnull(t->metatable);
      t->asize = 0;
      setmref(t->node, node);
      t->hmask = (uint32_t)ptpl->hsize - 1u;
      setfreetop(t, node, &node[ptpl->freetop_i]);
      t->sj_str_bloom = ptpl->str_bloom;
    } else {
      Node *nilnode = &g->nilnode;
      t = lj_mem_newobj_t(L, GCtab, SJ_PROF_ALLOC_TAB);
      t->gct = ~LJ_TTAB;
      t->nomm = ptpl->nomm_safe ? SJ_TAB_NOMM_INIT : 0;
      t->colo = 0;
      t->sj_fb_slot = ptpl->fb_slot;
      t->sj_fb_gen = ptpl->fb_gen;
      t->sj_fb_voted = 0;
      setmref(t->array, NULL);
      setgcrefnull(t->metatable);
      t->asize = 0;
      t->hmask = 0;
      setmref(t->node, nilnode);
      t->sj_freetop_ofs = 0;
      t->sj_str_bloom = 0;
      node = lj_mem_newvec_t(L, ptpl->hsize, Node, SJ_PROF_ALLOC_TAB_DATA);
      setmref(t->node, node);
      t->hmask = (uint32_t)ptpl->hsize - 1u;
      setfreetop(t, node, &node[ptpl->freetop_i]);
      t->sj_str_bloom = ptpl->str_bloom;
    }
  }
  memcpy(node, ptpl->raw_nodes, node_sz);
  nchains = ptpl->nchains;
  for (i = 0; i < nchains; i++)
    setmref(node[ptpl->chain_src[i]].next, &node[ptpl->chain_dst[i]]);
  return t;
}

static LJ_AINLINE void sj_tpl_release_probe(global_State *g, uint32_t pidx)
{
  if (g->sj_tpl_probes != NULL && pidx < SJ_PROTO_TPL_MAX_PROBES) {
    SJTplProbe *pr = &g->sj_tpl_probes[pidx];
    if (pr->tab != NULL) {
      pr->tab = NULL;
      pr->k1_cnt = 0;
      if (g->sj_tpl_active_probes > 0)
        g->sj_tpl_active_probes--;
    }
  }
}

static int sj_tpl_alloc_probe(global_State *g)
{
  uint32_t i;
  uint32_t now = g->sj_tpl_clock;
  if (LJ_UNLIKELY(g->sj_tpl_probes == NULL)) {
    g->sj_tpl_probes = (SJTplProbe *)g->allocf(g->allocd, NULL, 0,
                                               SJ_PROTO_TPL_MAX_PROBES * sizeof(SJTplProbe));
    if (LJ_UNLIKELY(g->sj_tpl_probes == NULL))
      return -1;
    memset(g->sj_tpl_probes, 0, SJ_PROTO_TPL_MAX_PROBES * sizeof(SJTplProbe));
  }
  for (i = 0; i < SJ_PROTO_TPL_MAX_PROBES; i++) {
    SJTplProbe *pr = &g->sj_tpl_probes[i];
    if (pr->tab == NULL)
      return (int)i;
    if ((uint32_t)(now - pr->start_tick) >= SJ_PROTO_TPL_PROBE_TIMEOUT) {
      SJTNewFB *pfb = &g->sj_tnew_fb[pr->slot];
      if (pfb->gen == pr->gen && pfb->probe_idx == (uint8_t)(i + 1u)) {
        if (pfb->tpl_state == 1u || pfb->tpl_state == 2u)
          pfb->tpl_state = 0;
        pfb->probe_idx = 0;
      }
      sj_tpl_release_probe(g, i);
      return (int)i;
    }
  }
  return -1;
}

static void sj_tpl_build(lua_State *L, global_State *g, SJTNewFB *fb,
                         uint32_t fb_slot_idx, GCstr **keys, uint32_t nkeys)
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
    return;
  }
  if (g->sj_tpl_count >= g->sj_tpl_cap) {
    uint32_t old_cap = g->sj_tpl_cap;
    uint32_t new_cap = old_cap ? (old_cap << 1) : SJ_PROTO_TPL_INIT_CAP;
    SJProtoTpl *new_pool;
    if (new_cap > SJ_PROTO_TPL_MAX)
      new_cap = SJ_PROTO_TPL_MAX;
    new_pool = (SJProtoTpl *)g->allocf(g->allocd, g->sj_tpl_pool,
                                       old_cap * sizeof(SJProtoTpl),
                                       new_cap * sizeof(SJProtoTpl));
    if (new_pool == NULL) {
      fb->tpl_state = 0;
      return;
    }
    memset(new_pool + old_cap, 0, (new_cap - old_cap) * sizeof(SJProtoTpl));
    g->sj_tpl_pool = new_pool;
    g->sj_tpl_cap = (uint16_t)new_cap;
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
    return;
  }
  gnode = noderef(gc_tpl->node);
  for (i = 0; i < hsize; i++) {
    Node *nx = nextnode(&gnode[i]);
    if (nx != NULL) {
      if (nchains >= SJ_PROTO_TPL_MAX_CHAINS) {
        fb->tpl_state = 4;
        fb->tpl_id = 0xffffu;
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
  ptpl->str_bloom = gc_tpl->sj_str_bloom;
  ptpl->hbits = (uint8_t)hbits;
#ifdef SJ_USE_SLAB
  {
    size_t bsz = (size_t)hsize * sizeof(Node);
    if (hbits <= SJ_TAB_COLO_HASH_MAX) bsz += sizeof(GCtab);
    ptpl->slab_cls = sj_slab_sz2cls[(bsz + 7u) >> 3];
  }
#else
  ptpl->slab_cls = 0;
#endif
  ptpl->nchains = nchains;
  ptpl->nomm_safe = nomm_safe;
  ptpl->fb_gen = fb->gen;
  ptpl->retired = 0;
  ptpl->upgrade_id = 0;
  ptpl->upgrade_hbits = 0;
  ptpl->pad_ = 0;
  {
    uint16_t fbs = (uint16_t)(fb_slot_idx + 1u);
    for (i = 0; i < hsize; i++) {
      if (tvisstr(&raw_nodes[i].key) &&
          !(strV(&raw_nodes[i].key)->hashalg & SJ_STR_IN_OOP_INST)) {
        fbs |= (uint16_t)SJ_TAB_UNMARKED_OOP;
        break;
      }
    }
    ptpl->fb_slot = fbs;
  }
  if (nchains > 0) {
    memcpy(ptpl->chain_src, csrc, nchains);
    memcpy(ptpl->chain_dst, cdst, nchains);
  }
  gc_tpl->sj_fb_slot = (uint16_t)(0x8000u | tpl_idx);
  g->sj_tpl_count = (uint16_t)(idx + 1u);
  /* R31A-P2: Link retired predecessor skeleton to this upgraded replacement. */
  if (fb->tpl_id >= 1u && fb->tpl_id <= idx && g->sj_tpl_pool != NULL) {
    SJProtoTpl *old_tpl = &g->sj_tpl_pool[fb->tpl_id - 1u];
    old_tpl->upgrade_id = tpl_idx;
    old_tpl->upgrade_hbits = (uint8_t)hbits;
  }
  fb->tpl_id = tpl_idx;
  fb->tpl_state = 3;
}

GCtab *lj_tab_new_fb_jit(lua_State *L, GCfunc *fn, const BCIns *pc)
{
  global_State *g = G(L);
  SJTNewFB *fb;
  uint64_t key, tag;
  uint32_t slot, asize, hbits, pcoffs = 0u;
  GCtab *t;
  if (!g->sj_tnew_presize)
    return lj_tab_new(L, 0, 0);
  if (LJ_LIKELY(fn != NULL && isluafunc(fn)))
    pcoffs = (uint32_t)(pc - proto_bc(funcproto(fn)));
  if (LJ_LIKELY(fn != NULL && fn->l.sj_tnew_slot != 0 &&
                pcoffs > 0u && pcoffs <= 0xffffu &&
                fn->l.sj_tnew_pcoffs == (uint16_t)pcoffs &&
                !g->sj_tnew_tpl_disabled && g->sj_tpl_pool != NULL)) {
    SJProtoTpl *ptpl = &g->sj_tpl_pool[fn->l.sj_tnew_slot - 1u];
    if (LJ_LIKELY(!ptpl->retired)) {
      g->sj_tpl_clock++;
      return lj_tab_dup_skel(L, ptpl);
    }
    fn->l.sj_tnew_slot = 0;
  }
  if (LJ_UNLIKELY(g->sj_tnew_fb == NULL)) {
    g->sj_tnew_fb = (SJTNewFB *)g->allocf(g->allocd, NULL, 0,
                                          SJ_TNEW_FB_SLOTS * sizeof(SJTNewFB));
    if (LJ_UNLIKELY(g->sj_tnew_fb == NULL))
      return lj_tab_new(L, 0, 0);
    memset(g->sj_tnew_fb, 0, SJ_TNEW_FB_SLOTS * sizeof(SJTNewFB));
  }
  g->sj_tpl_clock++;
  key = sj_tnew_fb_key(fn, pc);
  tag = key ? key : 1ULL;
  slot = (uint32_t)((key ^ (key >> 32)) & SJ_TNEW_FB_MASK);
  fb = &g->sj_tnew_fb[slot];
  if (LJ_UNLIKELY(fb->tag != tag)) {
    if (fb->probe_idx != 0 && g->sj_tpl_probes != NULL) {
      uint32_t pidx = (uint32_t)fb->probe_idx - 1u;
      if (pidx < SJ_PROTO_TPL_MAX_PROBES) {
        SJTplProbe *pr = &g->sj_tpl_probes[pidx];
        if (pr->tab != NULL && pr->slot == slot && pr->gen == fb->gen)
          sj_tpl_release_probe(g, pidx);
      }
    }
    fb->tag = tag;
    fb->tpl_id = 0;
    fb->hbits = 0;
    fb->asize_idx = 0;
    fb->probe_idx = 0;
    fb->a_votes = 0;
    fb->gen++;
    fb->decay_cnt = 0;
    fb->tpl_state = 0;
    fb->alloc_cnt = 0;
    memset(fb->h_lvl_votes, 0, sizeof(fb->h_lvl_votes));
  } else {
    if (LJ_LIKELY(fb->tpl_state == 3u) && !g->sj_tnew_tpl_disabled && fb->tpl_id >= 1u) {
      if (fn != NULL && pcoffs > 0u && pcoffs <= 0xffffu && fn->l.sj_tnew_slot == 0) {
        fn->l.sj_tnew_slot = fb->tpl_id;
        fn->l.sj_tnew_pcoffs = (uint16_t)pcoffs;
      }
      return lj_tab_dup_skel(L, &g->sj_tpl_pool[fb->tpl_id - 1u]);
    }
    if (LJ_UNLIKELY(++fb->decay_cnt >= 32u)) {
      uint32_t lv;
      fb->decay_cnt = 0;
      for (lv = fb->hbits; lv < SJ_TNEW_FB_MAX_HBITS; lv++) {
        fb->h_lvl_votes[lv] >>= 1;
      }
      fb->a_votes >>= 1;
    }
    if (fb->alloc_cnt < 255u)
      fb->alloc_cnt++;
    if (!g->sj_tnew_tpl_disabled) {
      if (LJ_UNLIKELY(fb->tpl_state == 1u)) {
        uint32_t pidx = (uint32_t)fb->probe_idx - 1u;
        if (fb->probe_idx >= 1u && pidx < SJ_PROTO_TPL_MAX_PROBES &&
            g->sj_tpl_probes != NULL &&
            g->sj_tpl_probes[pidx].tab != NULL &&
            g->sj_tpl_probes[pidx].slot == slot &&
            g->sj_tpl_probes[pidx].gen == fb->gen) {
          SJTplProbe *pr = &g->sj_tpl_probes[pidx];
          GCtab *t1 = pr->tab;
          if (fb->asize_idx != 0 || t1->asize != 0 ||
              t1->hmask > (1u << SJ_SLAB_MAX_HBITS) - 1u) {
            fb->tpl_state = 4;
            fb->tpl_id = 0xffffu;
            fb->probe_idx = 0;
            sj_tpl_release_probe(g, pidx);
          } else if (fb->hbits < 1u || fb->hbits > SJ_SLAB_MAX_HBITS ||
                     t1->hmask != (1u << fb->hbits) - 1u) {
            fb->tpl_state = 0;
            fb->probe_idx = 0;
            sj_tpl_release_probe(g, pidx);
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
                pr->k1[cnt++] = strV(&node[i].key);
              }
            }
            if (bad || cnt < 1u) {
              fb->tpl_state = 4;
              fb->tpl_id = 0xffffu;
              fb->probe_idx = 0;
              sj_tpl_release_probe(g, pidx);
            } else {
              pr->k1_cnt = (uint8_t)cnt;
              t = lj_tab_new(L, 0, fb->hbits);
              if (fb->hbits < SJ_TNEW_FB_MAX_HBITS || fb->asize_idx < SJ_TNEW_FB_MAX_AIDX) {
                t->sj_fb_slot = (uint16_t)(slot + 1u);
                t->sj_fb_gen = fb->gen;
                t->sj_fb_voted = 0;
              }
              pr->tab = t;
              pr->start_tick = g->sj_tpl_clock;
              fb->tpl_state = 2;
              return t;
            }
          }
        } else {
          fb->tpl_state = 0;
          fb->probe_idx = 0;
        }
      } else if (LJ_UNLIKELY(fb->tpl_state == 2u)) {
        uint32_t pidx = (uint32_t)fb->probe_idx - 1u;
        if (fb->probe_idx >= 1u && pidx < SJ_PROTO_TPL_MAX_PROBES &&
            g->sj_tpl_probes != NULL &&
            g->sj_tpl_probes[pidx].tab != NULL &&
            g->sj_tpl_probes[pidx].slot == slot &&
            g->sj_tpl_probes[pidx].gen == fb->gen) {
          SJTplProbe *pr = &g->sj_tpl_probes[pidx];
          GCtab *t2 = pr->tab;
          if (fb->asize_idx != 0 || t2->asize != 0 ||
              t2->hmask > (1u << SJ_SLAB_MAX_HBITS) - 1u) {
            fb->tpl_state = 4;
            fb->tpl_id = 0xffffu;
            fb->probe_idx = 0;
            sj_tpl_release_probe(g, pidx);
          } else if (fb->hbits < 1u || fb->hbits > SJ_SLAB_MAX_HBITS ||
                     t2->hmask != (1u << fb->hbits) - 1u) {
            fb->tpl_state = 0;
            fb->probe_idx = 0;
            sj_tpl_release_probe(g, pidx);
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
              for (i = 0; i < pr->k1_cnt; i++) {
                cTValue *tv = lj_tab_getstr(t2, pr->k1[i]);
                if (tv != NULL && !tvisnil(tv))
                  k_common[ncommon++] = pr->k1[i];
              }
            }
            if (!bad && ncommon >= 1u && ncommon <= (1u << fb->hbits)) {
              sj_tpl_build(L, g, fb, slot, k_common, ncommon);
              fb->probe_idx = 0;
              sj_tpl_release_probe(g, pidx);
              if (fb->tpl_state == 3u && fb->tpl_id >= 1u) {
                if (fn != NULL && pcoffs > 0u && pcoffs <= 0xffffu && fn->l.sj_tnew_slot == 0) {
                  fn->l.sj_tnew_slot = fb->tpl_id;
                  fn->l.sj_tnew_pcoffs = (uint16_t)pcoffs;
                }
                return lj_tab_dup_skel(L, &g->sj_tpl_pool[fb->tpl_id - 1u]);
              }
            } else {
              fb->tpl_state = 4;
              fb->tpl_id = 0xffffu;
              fb->probe_idx = 0;
              sj_tpl_release_probe(g, pidx);
            }
          }
        } else {
          fb->tpl_state = 0;
          fb->probe_idx = 0;
        }
      } else if (fb->tpl_state == 0u && fb->asize_idx == 0u &&
                 fb->hbits >= 1u && fb->hbits <= SJ_SLAB_MAX_HBITS &&
                 fb->alloc_cnt >= 4u &&
                 g->sj_tpl_count < SJ_PROTO_TPL_MAX) {
        int pidx = sj_tpl_alloc_probe(g);
        if (pidx >= 0) {
          SJTplProbe *pr = &g->sj_tpl_probes[pidx];
          t = lj_tab_new(L, 0, fb->hbits);
          if (fb->hbits < SJ_TNEW_FB_MAX_HBITS || fb->asize_idx < SJ_TNEW_FB_MAX_AIDX) {
            t->sj_fb_slot = (uint16_t)(slot + 1u);
            t->sj_fb_gen = fb->gen;
            t->sj_fb_voted = 0;
          }
          pr->tab = t;
          pr->start_tick = g->sj_tpl_clock;
          pr->slot = (uint16_t)slot;
          pr->gen = fb->gen;
          pr->k1_cnt = 0;
          g->sj_tpl_active_probes++;
          fb->probe_idx = (uint8_t)(pidx + 1u);
          fb->tpl_state = 1;
          return t;
        }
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

GCtab *lj_tab_new_fb(lua_State *L, const BCIns *pc)
{
  return lj_tab_new_fb_jit(L, curr_func(L), pc);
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
#elif defined(STARVEJIT)
GCtab *lj_tab_new_fb_jit(lua_State *L, GCfunc *fn, const BCIns *pc)
{
  UNUSED(fn); UNUSED(pc);
  return lj_tab_new(L, 0, 0);
}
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
/* Non-throwing slow path for JIT slab IR_TNEW (hbits == 0 && asize <= 16,
** OR asize == 0 && hbits in 1..SJ_TNEW_FB_MAX_HBITS).
** Returns NULL on OOM so JIT mcode exits cleanly to the interpreter.
*/
GCtab * LJ_FASTCALL lj_tab_new1_slab_slow(lua_State *L, uint32_t ahsize)
{
  global_State *g = G(L);
  uint32_t asize = ahsize & 0xffffffu;
  uint32_t hbits = ahsize >> 24;
  if (asize == 0 && hbits >= 1u && hbits <= SJ_TAB_COLO_HASH_MAX) {
    uint32_t hsize = 1u << hbits;
    GCSize totalsz = (GCSize)sizetabcolohash(hbits);
    GCtab *t = (GCtab *)sj_slab_alloc_nothrow(g, totalsz);
    Node *node;
    if (LJ_UNLIKELY(t == NULL))
      return NULL;
    lj_assertG(checkptrGC(t),
               "allocated memory address %p outside required range", t);
    g->gc.total += totalsz;
    setgcrefr(t->nextgc, g->gc.root);
    setgcref(g->gc.root, obj2gco(t));
    g->gcgen.young_objs++;
    newwhite(g, t);
    t->gct = ~LJ_TTAB;
    t->nomm = SJ_TAB_NOMM_INIT;
    t->colo = (int8_t)(SJ_TAB_COLO_HASH | hbits);
    t->sj_fb_slot = 0;
    t->sj_fb_gen = 0;
    t->sj_fb_voted = 0;
    setmref(t->array, NULL);
    setgcrefnull(t->metatable);
    t->asize = 0;
    t->hmask = hsize - 1u;
    node = (Node *)((char *)t + sizeof(GCtab));
    setmref(t->node, node);
    setfreetop(t, node, &node[hsize]);
    t->sj_str_bloom = 0;
    clearhpart(t);
    sj_prof_on_alloc(L, (size_t)totalsz, SJ_PROF_ALLOC_TAB);
    return t;
  }
  {
  GCSize tsz = asize > 0 ? sizetabcolo(asize) : (GCSize)sizeof(GCtab);
  GCtab *t = (GCtab *)sj_slab_alloc_nothrow(g, tsz);
  Node *nilnode;
  if (LJ_UNLIKELY(t == NULL))
    return NULL;
  lj_assertG(checkptrGC(t),
             "allocated memory address %p outside required range", t);
  if (hbits > 0) {
    uint32_t hsize = 1u << hbits;
    GCSize nsz = (GCSize)hsize * (GCSize)sizeof(Node);
    Node *node = (Node *)sj_slab_alloc_nothrow(g, nsz);
    if (LJ_UNLIKELY(node == NULL)) {
      sj_slab_free_raw(g, t, tsz);
      return NULL;
    }
    g->gc.total += tsz + nsz;
    setgcrefr(t->nextgc, g->gc.root);
    setgcref(g->gc.root, obj2gco(t));
    g->gcgen.young_objs++;
    newwhite(g, t);
    t->gct = ~LJ_TTAB;
    t->nomm = SJ_TAB_NOMM_INIT;
    t->colo = (int8_t)asize;
    t->sj_fb_slot = 0;
    t->sj_fb_gen = 0;
    t->sj_fb_voted = 0;
    setmref(t->array, asize > 0 ? (TValue *)((char *)t + sizeof(GCtab)) : NULL);
    setgcrefnull(t->metatable);
    t->asize = asize;
    t->hmask = hsize - 1u;
    setmref(t->node, node);
    setfreetop(t, node, &node[hsize]);
    t->sj_str_bloom = 0;
    if (asize > 0) clearapart(t);
    clearhpart(t);
    sj_prof_on_alloc(L, (size_t)(tsz + nsz), SJ_PROF_ALLOC_TAB);
    return t;
  }
  g->gc.total += tsz;
  setgcrefr(t->nextgc, g->gc.root);
  setgcref(g->gc.root, obj2gco(t));
  g->gcgen.young_objs++;
  newwhite(g, t);
  t->gct = ~LJ_TTAB;
  t->nomm = SJ_TAB_NOMM_INIT;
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
  t->sj_freetop_ofs = 0;
  t->sj_str_bloom = 0;
  if (asize > 0)
    clearapart(t);
  sj_prof_on_alloc(L, (size_t)tsz, SJ_PROF_ALLOC_TAB);
  return t;
  }
}

/* Non-throwing slow path for JIT slab IR_TDUP (small array-only or hash-only
** templates fitting in slab classes). Returns NULL on OOM for clean side exit.
*/
GCtab * LJ_FASTCALL lj_tab_dup_slab_slow(lua_State *L, const GCtab *kt)
{
  global_State *g = G(L);
  uint32_t asize = kt->asize;
  uint32_t hmask = kt->hmask;
  GCSize tsz = asize > 0 ? sizetabcolo(asize) : (GCSize)sizeof(GCtab);
  GCtab *t;
  lj_assertL((asize <= LJ_MAX_COLOSIZE && hmask == 0) ||
             (asize == 0 && hmask > 0 && hmask <= ((1u << SJ_SLAB_MAX_HBITS) - 1u)),
             "bad lj_tab_dup_slab_slow template");
  if (hmask > 0) {
    uint32_t hsize = hmask + 1u;
    uint32_t hbits = lj_fls(hmask) + 1u;
    GCSize nsz = (GCSize)hsize * (GCSize)sizeof(Node);
    int colo_hash = (hbits <= SJ_TAB_COLO_HASH_MAX);
    Node *node, *knode;
    ptrdiff_t d;
    uint32_t i;
    if (colo_hash) {
      GCSize totalsz = (GCSize)sizeof(GCtab) + nsz;
      t = (GCtab *)sj_slab_alloc_nothrow(g, totalsz);
      if (LJ_UNLIKELY(t == NULL))
        return NULL;
      lj_assertG(checkptrGC(t),
                 "allocated memory address %p outside required range", t);
      node = (Node *)((char *)t + sizeof(GCtab));
      g->gc.total += totalsz;
    } else {
      t = (GCtab *)sj_slab_alloc_nothrow(g, tsz);
      if (LJ_UNLIKELY(t == NULL))
        return NULL;
      lj_assertG(checkptrGC(t),
                 "allocated memory address %p outside required range", t);
      node = (Node *)sj_slab_alloc_nothrow(g, nsz);
      if (LJ_UNLIKELY(node == NULL)) {
        sj_slab_free_raw(g, t, tsz);
        return NULL;
      }
      g->gc.total += tsz + nsz;
    }
    setgcrefr(t->nextgc, g->gc.root);
    setgcref(g->gc.root, obj2gco(t));
    g->gcgen.young_objs++;
    newwhite(g, t);
    t->gct = ~LJ_TTAB;
    t->nomm = 0;
    t->colo = colo_hash ? (int8_t)(SJ_TAB_COLO_HASH | hbits) : 0;
    t->sj_fb_slot = kt->sj_fb_slot;
    t->sj_fb_gen = 0;
    t->sj_fb_voted = 0;
    setmref(t->array, NULL);
    setgcrefnull(t->metatable);
    t->asize = 0;
    t->hmask = hmask;
    setmref(t->node, node);
    knode = noderef(kt->node);
    d = (char *)node - (char *)knode;
    t->sj_freetop_ofs = kt->sj_freetop_ofs;
    t->sj_str_bloom = kt->sj_str_bloom;
    if (kt->sj_fb_slot & SJ_TAB_UNMARKED_OOP)
      t->sj_fb_slot |= (uint16_t)SJ_TAB_UNMARKED_OOP;
    for (i = 0; i <= hmask; i++) {
      Node *kn = &knode[i];
      Node *n = &node[i];
      Node *next = nextnode(kn);
      n->val = kn->val;
      n->key = kn->key;
      if (tvistab(&n->val)) setnilV(&n->val);
      setmref(n->next, next == NULL ? next : (Node *)((char *)next + d));
    }
    sj_prof_on_alloc(L, (size_t)(sizeof(GCtab) + nsz), SJ_PROF_ALLOC_TAB);
    return t;
  } else {
    Node *nilnode = &g->nilnode;
    t = (GCtab *)sj_slab_alloc_nothrow(g, tsz);
    if (LJ_UNLIKELY(t == NULL))
      return NULL;
    lj_assertG(checkptrGC(t),
               "allocated memory address %p outside required range", t);
    g->gc.total += tsz;
    setgcrefr(t->nextgc, g->gc.root);
    setgcref(g->gc.root, obj2gco(t));
    g->gcgen.young_objs++;
    newwhite(g, t);
    t->gct = ~LJ_TTAB;
    t->nomm = SJ_TAB_NOMM_INIT;
    t->colo = (int8_t)asize;
    t->sj_fb_slot = 0;
    t->sj_fb_gen = 0;
    t->sj_fb_voted = 0;
    setmref(t->array, asize > 0 ? (TValue *)((char *)t + sizeof(GCtab)) : NULL);
    setgcrefnull(t->metatable);
    t->asize = asize;
    t->hmask = 0;
    setmref(t->node, nilnode);
    t->sj_freetop_ofs = 0;
    t->sj_str_bloom = 0;
    if (asize > 0) {
      TValue *array = tvref(t->array);
      TValue *karray = tvref(kt->array);
      uint32_t i;
      for (i = 0; i < asize; i++)
        copyTV(L, &array[i], &karray[i]);
    }
    sj_prof_on_alloc(L, (size_t)tsz, SJ_PROF_ALLOC_TAB);
    return t;
  }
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
#if defined(STARVEJIT) && LJ_GC64
    t->sj_freetop_ofs = kt->sj_freetop_ofs;
    t->sj_str_bloom = kt->sj_str_bloom;
    if (kt->sj_fb_slot & SJ_TAB_UNMARKED_OOP)
      t->sj_fb_slot |= (uint16_t)SJ_TAB_UNMARKED_OOP;
#else
    setfreetop(t, node, (Node *)((char *)getfreetop(kt, knode) + d));
#endif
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
#ifdef STARVEJIT
  t->nomm = SJ_TAB_NOMM_INIT;
#if LJ_GC64
  t->sj_str_bloom = 0;
  t->sj_fb_slot &= (uint16_t)~SJ_TAB_UNMARKED_OOP;
#endif
#endif
}

/* Free a table. */
void LJ_FASTCALL lj_tab_free(global_State *g, GCtab *t)
{
#ifdef STARVEJIT
  g->sj_mjit_gc_epoch++;
#endif
#if defined(STARVEJIT) && LJ_GC64
  if (t->colo & SJ_TAB_COLO_HASH) {
    if (t->hmask > 0 && t->colo < 0)
      lj_mem_freevec(g, noderef(t->node), t->hmask+1, Node);
    if (t->asize > 0)
      lj_mem_freevec(g, tvref(t->array), t->asize, TValue);
    lj_mem_free(g, t, sizetabcolohash((uint32_t)t->colo & 0x3fu));
    return;
  }
#endif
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

#ifdef STARVEJIT
static LJ_AINLINE void sj_check_invalidate_udmt(global_State *g, const GCtab *t)
{
#if LJ_GC64
  if (LJ_UNLIKELY(g->registrytv.u64 == ((((uint64_t)LJ_TTAB) << 47) | (uint64_t)(uintptr_t)t)))
    memset(g->sj_udmt_cache, 0, sizeof(g->sj_udmt_cache));
#else
  if (LJ_UNLIKELY(tvistab(&g->registrytv) && t == tabV(&g->registrytv)))
    memset(g->sj_udmt_cache, 0, sizeof(g->sj_udmt_cache));
#endif
}

static LJ_AINLINE void sj_check_invalidate_prop_env(global_State *g, const GCtab *t, const GCstr *s)
{
  if (LJ_UNLIKELY(t == g->sj_prop_env &&
                  (s == g->sj_prop_s_rg || s == g->sj_prop_s_rs || s == g->sj_prop_s_gm)))
    g->sj_prop_builtins_ok = 0;
  if (LJ_UNLIKELY(t == g->sj_g_std_env && (s->hashalg & SJ_STR_STD_GKEY)))
    g->sj_g_std_epoch = 1;
}

/* Direct rehash insertion for guaranteed-unique string keys into a fresh hash part. */
static LJ_AINLINE int tab_rehash_insert_str(GCtab *t, cTValue *key, cTValue *val)
{
  uint32_t hmask = t->hmask;
  Node *nodebase, *n;
  if (LJ_UNLIKELY(hmask == 0))
    return 0;
  nodebase = noderef(t->node);
  n = &nodebase[strV(key)->sid & hmask];
  if (LJ_LIKELY(tvisnil(&n->val))) {
    n->key.u64 = key->u64;
    n->val.u64 = val->u64;
#if LJ_GC64
    sj_tab_bloom_add(t, strV(key));
#endif
    return 1;
  } else {
    Node *collide, *freenode = getfreetop(t, nodebase);
    do {
      if (LJ_UNLIKELY(freenode == nodebase))
        return 0;
    } while (!tvisnil(&(--freenode)->key));
    setfreetop(t, nodebase, freenode);
    collide = hashkey(t, &n->key);
    if (collide != n) {
      while (noderef(collide->next) != n)
        collide = nextnode(collide);
      setmref(collide->next, freenode);
      freenode->val = n->val;
      freenode->key = n->key;
      freenode->next = n->next;
      setmref(n->next, NULL);
      n->key.u64 = key->u64;
      n->val.u64 = val->u64;
    } else {
      setmrefr(freenode->next, n->next);
      setmref(n->next, freenode);
      freenode->key.u64 = key->u64;
      freenode->val.u64 = val->u64;
    }
#if LJ_GC64
    sj_tab_bloom_add(t, strV(key));
#endif
    return 1;
  }
}
#endif

/* Resize a table to fit the new array/hash part sizes. */
void lj_tab_resize(lua_State *L, GCtab *t, uint32_t asize, uint32_t hbits)
{
  Node *oldnode = noderef(t->node);
  uint32_t oldasize = t->asize;
  uint32_t oldhmask = t->hmask;
#if defined(STARVEJIT) && LJ_GC64
  int old_colo_hash = (t->colo > 0 && (t->colo & SJ_TAB_COLO_HASH));
#endif
#ifdef STARVEJIT
  sj_check_invalidate_udmt(G(L), t);
#endif
  if (asize > oldasize) {  /* Array part grows? */
    TValue *array;
    uint32_t i;
    if (asize > LJ_MAX_ASIZE)
      lj_err_msg(L, LJ_ERR_TABOV);
    if (LJ_MAX_COLOSIZE != 0 && t->colo > 0
#if defined(STARVEJIT) && LJ_GC64
        && !(t->colo & SJ_TAB_COLO_HASH)
#endif
       ) {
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
#if defined(STARVEJIT) && LJ_GC64
    t->sj_freetop_ofs = 0;
    t->sj_str_bloom = 0;
#elif LJ_GC64
    setmref(t->freetop, &g->nilnode);
#endif
    t->hmask = 0;
  }
#if defined(STARVEJIT) && LJ_GC64
  if (old_colo_hash)
    t->colo = (int8_t)(t->colo | (int8_t)0x80);  /* Mark colocated hash separated. */
#endif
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
    /* Physically shrink only separated arrays (or hash-colocated tables). */
    if (LJ_MAX_COLOSIZE != 0 && (t->colo <= 0
#if defined(STARVEJIT) && LJ_GC64
        || (t->colo & SJ_TAB_COLO_HASH)
#endif
       ))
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
      if (!tvisnil(&n->val)) {
        if (LJ_LIKELY(tvisstr(&n->key)) && tab_rehash_insert_str(t, &n->key, &n->val))
          continue;
        copyTV(L, lj_tab_set(L, t, &n->key), &n->val);
      }
    }
#else
    for (i = 0; i <= oldhmask; i++) {
      Node *n = &oldnode[i];
      if (!tvisnil(&n->val))
	copyTV(L, lj_tab_set(L, t, &n->key), &n->val);
    }
#endif
    g = G(L);
#if defined(STARVEJIT) && LJ_GC64
    if (!old_colo_hash)
#endif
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

#if defined(STARVEJIT) && LJ_GC64
static void sj_tab_rehash_vote(lua_State *L, GCtab *t, uint32_t asize, uint32_t hbits)
{
  uint16_t hi_flags = (uint16_t)(t->sj_fb_slot & ~SJ_TAB_FB_SLOT_MASK);
  uint32_t fb_slot = (uint32_t)(t->sj_fb_slot & SJ_TAB_FB_SLOT_MASK);
  if (fb_slot != 0 || (hi_flags & SJ_TAB_IS_TPL)) {
    global_State *g = G(L);
    if (g->sj_tnew_presize && g->sj_tnew_fb) {
      uint8_t fb_gen = t->sj_fb_gen;
      SJTNewFB *fb;
      if (LJ_UNLIKELY(hi_flags & SJ_TAB_IS_TPL)) {
        uint32_t tidx = (uint32_t)(t->sj_fb_slot & 0x7fffu);
        if (tidx >= 1u && tidx <= g->sj_tpl_count && g->sj_tpl_pool != NULL) {
          SJProtoTpl *ptpl = &g->sj_tpl_pool[tidx - 1u];
          uint32_t pslot = (uint32_t)(ptpl->fb_slot & SJ_TAB_FB_SLOT_MASK);
          if (pslot >= 1u && pslot <= SJ_TNEW_FB_SLOTS) {
            fb_slot = pslot;
            fb_gen = ptpl->fb_gen;
            t->sj_fb_slot = (uint16_t)((hi_flags & (uint16_t)~SJ_TAB_IS_TPL) | fb_slot);
            t->sj_fb_gen = fb_gen;
          } else {
            t->sj_fb_slot = (uint16_t)(hi_flags & (uint16_t)~SJ_TAB_IS_TPL);
            return;
          }
        } else {
          t->sj_fb_slot = (uint16_t)(hi_flags & (uint16_t)~SJ_TAB_IS_TPL);
          return;
        }
      }
      if (fb_slot == 0 || fb_slot > SJ_TNEW_FB_SLOTS)
        return;
      fb = &g->sj_tnew_fb[fb_slot - 1u];
      if (fb_gen == fb->gen) {
	uint8_t flags = t->sj_fb_voted & (uint8_t)SJ_TAB_FB_VOTED_FLAGS;
	uint8_t voted_h = t->sj_fb_voted & 0x07u;
	uint8_t voted_a = (t->sj_fb_voted >> 4) & 0x03u;
	uint8_t h_thresh = (fb->tpl_state == 3u) ? 8u : (fb->hbits == 0u ? 1u : 3u);
	uint8_t a_thresh = (fb->tpl_state == 3u) ? 10u : (fb->asize_idx == 0u ? 1u : 5u);
	if (fb->tpl_state == 3u && fb->hbits >= SJ_TNEW_FB_MAX_HBITS)
	  return;  /* Max-size skeleton never retires on occasional array/rehash writes. */
	if (fb->hbits < SJ_TNEW_FB_MAX_HBITS && hbits > fb->hbits &&
	    hbits > voted_h) {
	  uint32_t top = hbits > SJ_TNEW_FB_MAX_HBITS ? SJ_TNEW_FB_MAX_HBITS : hbits;
	  uint32_t lvl = voted_h > fb->hbits ? (uint32_t)voted_h + 1u : (uint32_t)fb->hbits + 1u;
	  for (; lvl <= top; lvl++) {
	    if (++fb->h_lvl_votes[lvl - 1u] >= h_thresh) {
	      fb->hbits = (uint8_t)lvl;
	      fb->h_lvl_votes[lvl - 1u] = 0;
	      if (fb->tpl_state == 3u) {
	        /* Upgrade proto-template to larger hbits: re-probe once at new size
	        ** (or disable template if hbits > SJ_SLAB_MAX_HBITS). Keep fb->tpl_id
	        ** pointing at the retired skeleton so sj_tpl_build links upgrade_id! */
	        if (fb->tpl_id >= 1u && fb->tpl_id <= g->sj_tpl_count && g->sj_tpl_pool != NULL) {
	          SJProtoTpl *old_tpl = &g->sj_tpl_pool[fb->tpl_id - 1u];
	          old_tpl->retired = 1;
	          old_tpl->upgrade_hbits = fb->hbits;
	        }
	        fb->tpl_state = (fb->hbits <= SJ_SLAB_MAX_HBITS) ? 0u : 4u;
	        if (fb->hbits > SJ_SLAB_MAX_HBITS)
	          fb->tpl_id = 0xffffu;
	        fb->probe_idx = 0;
	      } else if (fb->tpl_state < 3u && fb->tpl_id >= 1u &&
	                 fb->tpl_id <= g->sj_tpl_count && g->sj_tpl_pool != NULL) {
	        g->sj_tpl_pool[fb->tpl_id - 1u].upgrade_hbits = fb->hbits;
	      }
	    }
	  }
	  voted_h = (uint8_t)top;
	}
	if (fb->asize_idx < SJ_TNEW_FB_MAX_AIDX &&
	    asize > sj_tnew_asizes[fb->asize_idx] &&
	    (fb->asize_idx < 3u ? (voted_a <= fb->asize_idx) : (t->asize <= 8u))) {
	  if (fb->asize_idx < 3u)
	    voted_a = (uint8_t)(fb->asize_idx + 1u);
	  if (++fb->a_votes >= a_thresh) {
	    fb->asize_idx++;
	    fb->a_votes = 0;
	    if (fb->tpl_state == 3u) {
	      if (fb->tpl_id >= 1u && fb->tpl_id <= g->sj_tpl_count && g->sj_tpl_pool != NULL) {
	        g->sj_tpl_pool[fb->tpl_id - 1u].retired = 1;
	        g->sj_tpl_pool[fb->tpl_id - 1u].upgrade_hbits = 0;
	      }
	      fb->tpl_state = 4;
	      fb->tpl_id = 0xffffu;
	      fb->probe_idx = 0;
	    }
	  }
	}
	t->sj_fb_voted = (uint8_t)(flags | ((voted_a & 0x03u) << 4) | (voted_h & 0x07u));
      } else {
	t->sj_fb_slot &= (uint16_t)~SJ_TAB_FB_SLOT_MASK;
      }
    }
  }
}
#endif

#if defined(STARVEJIT) && LJ_GC64
static SJProtoTpl *sj_tab_match_skel(global_State *g, GCtab *t)
{
  uint32_t fb_slot = (uint32_t)(t->sj_fb_slot & SJ_TAB_FB_SLOT_MASK);
  if (fb_slot >= 1u && fb_slot <= SJ_TNEW_FB_SLOTS &&
      g->sj_tnew_fb != NULL && g->sj_tpl_pool != NULL) {
    SJTNewFB *fb = &g->sj_tnew_fb[fb_slot - 1u];
    if (fb->gen == t->sj_fb_gen && fb->tpl_state == 3u &&
        fb->tpl_id >= 1u && fb->tpl_id <= g->sj_tpl_count) {
      SJProtoTpl *ptpl = &g->sj_tpl_pool[fb->tpl_id - 1u];
      if ((uint32_t)ptpl->hsize - 1u == t->hmask && ptpl->raw_nodes != NULL)
        return ptpl;
    }
  }
  return NULL;
}

void LJ_FASTCALL sj_tab_mark_ever_mt(global_State *g, GCtab *t)
{
  int has_str_tombstone = 0;
  int is_oop_mt = 0;
  const SJProtoTpl *ptpl;
  if (t == NULL || (t->sj_fb_voted & SJ_TAB_EVER_MT))
    return;
  ptpl = sj_tab_match_skel(g, t);
  t->sj_fb_slot &= (uint16_t)~SJ_TAB_FB_SLOT_MASK;  /* Metatables do not participate in TNEW(0,0) presize voting. */
  t->sj_fb_voted = (uint8_t)((t->sj_fb_voted & SJ_TAB_FB_VOTED_FLAGS) | SJ_TAB_EVER_MT);
  if (t->hmask > 0) {
    Node *node = noderef(t->node);
    uint32_t i, hmask = t->hmask;
    GCstr *idx_str = mmname_str(g, MM_index);
    for (i = 0; i <= hmask; i++) {
      if (tvisstr(&node[i].key)) {
        if (!tvisnil(&node[i].val)) {
          GCstr *ks = strV(&node[i].key);
          ks->hashalg |= (uint8_t)SJ_STR_IN_MT;
          if (ks == idx_str) {
            if (tvistab(&node[i].val)) {
              GCtab *it = tabV(&node[i].val);
              if (it == t) {
                is_oop_mt = 1;
                t->nomm |= (uint8_t)SJ_TAB_SELFIDX_BIT;
              } else {
                sj_tab_mark_ever_mt(g, it);
              }
            } else if (tvisfunc(&node[i].val) && isluafunc(funcV(&node[i].val))) {
              if (sj_meta_is_prop_proto(funcproto(funcV(&node[i].val)), 0, NULL, NULL, NULL))
                is_oop_mt = 1;
            }
          }
        } else if (ptpl != NULL && node[i].key.u64 == ptpl->raw_nodes[i].key.u64) {
          /* Live GC-rooted skeleton key (identical bit pattern to ptpl->raw_nodes[i].key). */
          strV(&ptpl->raw_nodes[i].key)->hashalg |= (uint8_t)SJ_STR_IN_MT;
        } else {
          /* Tombstone (val == nil): GC does NOT mark node[i].key, so it may
          ** dangle into freed/reused memory — NEVER dereference! And if it is
          ** still a live string without SJ_STR_IN_MT, later tombstone reuse via
          ** HSTORE could revive it, so leave SJ_TAB_EVER_MT unset on t. */
          has_str_tombstone = 1;
        }
      }
    }
  }
  if (tabref(t->metatable) != NULL)
    sj_tab_mark_ever_mt(g, tabref(t->metatable));
  if (has_str_tombstone) {
    t->sj_fb_voted &= (uint8_t)~(SJ_TAB_EVER_MT | SJ_TAB_OOP_MT);
  } else if (is_oop_mt) {
    t->sj_fb_voted |= (uint8_t)SJ_TAB_OOP_MT;
  }
}

void LJ_FASTCALL sj_tab_mark_oop_inst(global_State *g, GCtab *t, GCtab *mt)
{
  SJProtoTpl *ptpl;
  if (LJ_LIKELY(!t || !mt || !(t->sj_fb_slot & SJ_TAB_UNMARKED_OOP) || g->sj_oop_inst_disabled))
    return;
  if ((mt->sj_fb_voted & (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT)) !=
      (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT))
    return;
  if (t->hmask > 0) {
    Node *node = noderef(t->node);
    uint32_t i, hmask = t->hmask;
    ptpl = sj_tab_match_skel(g, t);
    for (i = 0; i <= hmask; i++) {
      if (tvisstr(&node[i].key)) {
        if (!tvisnil(&node[i].val)) {
          strV(&node[i].key)->hashalg |= (uint8_t)SJ_STR_IN_OOP_INST;
        } else if (ptpl != NULL && node[i].key.u64 == ptpl->raw_nodes[i].key.u64) {
          /* Live GC-rooted skeleton key (never a dead tombstone). */
          strV(&ptpl->raw_nodes[i].key)->hashalg |= (uint8_t)SJ_STR_IN_OOP_INST;
        } else {
          g->sj_oop_inst_disabled = 1;
          return;
        }
      }
    }
    if (ptpl != NULL && (ptpl->fb_slot & SJ_TAB_UNMARKED_OOP)) {
      uint32_t j, hsize = ptpl->hsize;
      for (j = 0; j < hsize; j++) {
        if (tvisstr(&ptpl->raw_nodes[j].key))
          strV(&ptpl->raw_nodes[j].key)->hashalg |= (uint8_t)SJ_STR_IN_OOP_INST;
      }
      ptpl->fb_slot &= (uint16_t)~SJ_TAB_UNMARKED_OOP;
    }
  }
  t->sj_fb_slot &= (uint16_t)~SJ_TAB_UNMARKED_OOP;
}

void LJ_FASTCALL sj_tab_mark_oop_inst_jit(lua_State *L, GCtab *t)
{
  if (t != NULL)
    sj_tab_mark_oop_inst(G(L), t, tabref(t->metatable));
}
#endif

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
  sj_tab_rehash_vote(L, t, asize, hbits);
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
#if defined(STARVEJIT) && LJ_GC64
  if (!(t->sj_str_bloom & (1u << (key->sid & 31u)))) {
#ifdef LUA_USE_ASSERT
    Node *an = hashstr(t, key);
    uint64_t aktv = ((uint64_t)LJ_TSTR << 47) | (uint64_t)(uintptr_t)key;
    do {
      lj_assertX(an->key.u64 != aktv, "sj_str_bloom false negative");
    } while ((an = nextnode(an)));
#endif
    return NULL;
  }
#endif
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
  sj_check_invalidate_udmt(G(L), t);
  if (LJ_LIKELY(tvisstr(key))) {
    GCstr *s = strV(key);
    uint32_t hmask = t->hmask;
    sj_check_invalidate_prop_env(G(L), t, s);
    sj_tab_check_mt2_write(G(L), t);
#if LJ_GC64
    if (LJ_UNLIKELY(t->sj_fb_voted & SJ_TAB_EVER_MT))
      s->hashalg |= (uint8_t)SJ_STR_IN_MT;
    sj_tab_on_str_insert(t, s);
#endif
    if (LJ_LIKELY(hmask != 0)) {
      Node *nodebase = noderef(t->node);
      n = &nodebase[s->sid & hmask];
      if (LJ_LIKELY(tvisnil(&n->val))) {
        n->key.u64 = key->u64;
#if LJ_GC64
        sj_tab_bloom_add(t, s);
#endif
        lj_gc_objbarriert(L, t, s);
        lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
        return &n->val;
      }
      goto collide_path;
    } else {
      rehashtab(L, t, key);
      t->nomm = 0;
      return lj_tab_setstr(L, t, s);
    }
  }
#endif
  n = hashkey(t, key);
  if (!tvisnil(&n->val) || t->hmask == 0) {
#ifdef STARVEJIT
  collide_path:
#endif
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
#if defined(STARVEJIT) && LJ_GC64
  if (tvisstr(key))
    sj_tab_bloom_add(t, strV(key));
#endif
  lj_gc_barriert(L, t, key);
  lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
  return &n->val;
}

#if LJ_HASJIT && defined(SJ_USE_SLAB) && LJ_GC64 && LJ_TARGET_X64
static LJ_AINLINE int tab_rehash_insert_any(GCtab *t, cTValue *key, cTValue *val)
{
  Node *nodebase = noderef(t->node);
  Node *n = hashkey(t, key);
  if (LJ_LIKELY(tvisnil(&n->val))) {
    n->key.u64 = key->u64;
    n->val.u64 = val->u64;
    if (tvisstr(key))
      sj_tab_bloom_add(t, strV(key));
    return 1;
  } else {
    Node *collide, *freenode = getfreetop(t, nodebase);
    do {
      if (LJ_UNLIKELY(freenode == nodebase))
        return 0;
    } while (!tvisnil(&(--freenode)->key));
    setfreetop(t, nodebase, freenode);
    collide = hashkey(t, &n->key);
    if (collide != n) {
      while (noderef(collide->next) != n)
        collide = nextnode(collide);
      setmref(collide->next, freenode);
      freenode->val = n->val;
      freenode->key = n->key;
      freenode->next = n->next;
      setmref(n->next, NULL);
      n->key.u64 = key->u64;
      n->val.u64 = val->u64;
    } else {
      setmrefr(freenode->next, n->next);
      setmref(n->next, freenode);
      freenode->key.u64 = key->u64;
      freenode->val.u64 = val->u64;
    }
    if (tvisstr(key))
      sj_tab_bloom_add(t, strV(key));
    return 1;
  }
}

/* Non-throwing slow path for JIT IR_NEWREF with constant string key.
** Handles black tables, collisions, registry invalidation, and slab-sized
** hash-only growth without throwing. Returns NULL if array resize, >64-node
** hash growth, or OOM occurs (caller exits cleanly to interpreter).
*/
TValue * LJ_FASTCALL lj_tab_newkey_str_slow(lua_State *L, GCtab *t, GCstr *key)
{
  global_State *g = G(L);
  uint32_t hmask = t->hmask;
  TValue ktv;
  setstrV(L, &ktv, key);
  sj_check_invalidate_udmt(g, t);
  sj_check_invalidate_prop_env(g, t, key);
  sj_tab_check_mt2_write(g, t);
  if (LJ_UNLIKELY(t->sj_fb_voted & SJ_TAB_EVER_MT))
    key->hashalg |= (uint8_t)SJ_STR_IN_MT;
  sj_tab_on_str_insert(t, key);
  if (LJ_LIKELY(hmask != 0)) {
    Node *nodebase = noderef(t->node);
    Node *n = &nodebase[key->sid & hmask];
    if (tvisnil(&n->val)) {
      n->key.u64 = ktv.u64;
      sj_tab_bloom_add(t, key);
      lj_gc_objbarriert(L, t, key);
      lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
      return &n->val;
    } else {
      Node *collide, *freenode = getfreetop(t, nodebase);
      lj_assertL(freenode >= nodebase && freenode <= nodebase + hmask + 1,
                 "bad freenode");
      for (;;) {
        if (freenode == nodebase)
          goto need_rehash;
        if (tvisnil(&(--freenode)->key))
          break;
      }
      setfreetop(t, nodebase, freenode);
      lj_assertL(freenode != &g->nilnode, "store to fallback hash");
      collide = hashkey(t, &n->key);
      if (collide != n) {
        while (noderef(collide->next) != n)
          collide = nextnode(collide);
        setmref(collide->next, freenode);
        freenode->val = n->val;
        freenode->key = n->key;
        freenode->next = n->next;
        setmref(n->next, NULL);
        setnilV(&n->val);
        while (nextnode(freenode)) {
          Node *nn = nextnode(freenode);
          if (!tvisnil(&nn->val) && hashkey(t, &nn->key) == n) {
            freenode->next = nn->next;
            nn->next = n->next;
            setmref(n->next, nn);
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
      } else {
        setmrefr(freenode->next, n->next);
        setmref(n->next, freenode);
        n = freenode;
      }
      n->key.u64 = ktv.u64;
      sj_tab_bloom_add(t, key);
      lj_gc_objbarriert(L, t, key);
      lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
      return &n->val;
    }
  }
need_rehash:
  {
    uint32_t bins[LJ_MAX_ABITS];
    uint32_t total, asize, na, i, hbits, hsize;
    GCSize nsz;
    Node *newnode, *oldnode;
    uint32_t oldhmask;
    for (i = 0; i < LJ_MAX_ABITS; i++) bins[i] = 0;
    asize = countarray(t, bins);
    total = 1 + asize;
    total += counthash(t, bins, &asize);
    na = bestasize(bins, &asize);
    total -= na;
    hbits = hsize2hbits(total);
    if (asize != t->asize || hbits == 0 || hbits > SJ_SLAB_MAX_HBITS)
      return NULL;
    hsize = 1u << hbits;
    nsz = (GCSize)hsize * (GCSize)sizeof(Node);
    newnode = (Node *)sj_slab_alloc_nothrow(g, nsz);
    if (LJ_UNLIKELY(newnode == NULL))
      return NULL;
    sj_tab_rehash_vote(L, t, asize, hbits);
    oldnode = noderef(t->node);
    oldhmask = t->hmask;
    {
      int old_colo_hash = (t->colo > 0 && (t->colo & SJ_TAB_COLO_HASH));
      g->gc.total += nsz;
      setmref(t->node, newnode);
      t->hmask = hsize - 1u;
      setfreetop(t, newnode, &newnode[hsize]);
      t->sj_str_bloom = 0;
      if (old_colo_hash)
        t->colo = (int8_t)(t->colo | (int8_t)0x80);
      clearhpart(t);
      t->nomm = 0;
      if (oldhmask > 0) {
        for (i = oldhmask + 1u; i-- > 0; ) {
          Node *on = &oldnode[i];
          if (!tvisnil(&on->val)) {
            int ok = tab_rehash_insert_any(t, &on->key, &on->val);
            lj_assertL(ok, "slab rehash insert failed");
            UNUSED(ok);
          }
        }
        if (!old_colo_hash)
          lj_mem_freevec(g, oldnode, oldhmask + 1u, Node);
      }
    }
    sj_prof_on_alloc(L, (size_t)nsz, SJ_PROF_ALLOC_TAB_DATA);
    /* Insert the new string key into the freshly grown hash part. */
    {
      Node *n = &newnode[key->sid & t->hmask];
      if (!tvisnil(&n->val)) {
        Node *collide, *freenode = getfreetop(t, newnode);
        do {
          lj_assertL(freenode != newnode, "freshly rehashed table full");
        } while (!tvisnil(&(--freenode)->key));
        setfreetop(t, newnode, freenode);
        collide = hashkey(t, &n->key);
        if (collide != n) {
          while (noderef(collide->next) != n)
            collide = nextnode(collide);
          setmref(collide->next, freenode);
          freenode->val = n->val;
          freenode->key = n->key;
          freenode->next = n->next;
          setmref(n->next, NULL);
          setnilV(&n->val);
        } else {
          setmrefr(freenode->next, n->next);
          setmref(n->next, freenode);
          n = freenode;
        }
      }
      n->key.u64 = ktv.u64;
      sj_tab_bloom_add(t, key);
      lj_gc_objbarriert(L, t, key);
      lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
      return &n->val;
    }
  }
}

/* Non-throwing slow path for JIT IR_NEWREF with GCtab/GCudata/GCfunc key.
** Returns &slot->val on success, or NULL so JIT side-exits cleanly to interpreter.
*/
TValue * LJ_FASTCALL lj_tab_newkey_gc_slow(lua_State *L, GCtab *t, GCobj *key)
{
  LJ_STATIC_ASSERT(HASH_ROT1 == 14 && HASH_ROT2 == 5 && HASH_ROT3 == 13);
  LJ_STATIC_ASSERT(sizeof(GCtab) == 64 && sizeof(Node) == 24);
  global_State *g = G(L);
  uint32_t hmask = t->hmask;
  TValue ktv;
  setgcV(L, &ktv, key, (uint32_t)~key->gch.gct);
  sj_check_invalidate_udmt(g, t);
  if (LJ_LIKELY(hmask != 0)) {
    Node *nodebase = noderef(t->node);
    Node *n = hashgcref(t, ktv.gcr);
    if (tvisnil(&n->val)) {
      n->key.u64 = ktv.u64;
      lj_gc_objbarriert(L, t, key);
      lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
      return &n->val;
    } else {
      Node *collide, *freenode = getfreetop(t, nodebase);
      lj_assertL(freenode >= nodebase && freenode <= nodebase + hmask + 1,
                 "bad freenode");
      for (;;) {
        if (freenode == nodebase)
          goto need_rehash;
        if (tvisnil(&(--freenode)->key))
          break;
      }
      setfreetop(t, nodebase, freenode);
      lj_assertL(freenode != &g->nilnode, "store to fallback hash");
      collide = hashkey(t, &n->key);
      if (collide != n) {
        while (noderef(collide->next) != n)
          collide = nextnode(collide);
        setmref(collide->next, freenode);
        freenode->val = n->val;
        freenode->key = n->key;
        freenode->next = n->next;
        setmref(n->next, NULL);
        setnilV(&n->val);
        while (nextnode(freenode)) {
          Node *nn = nextnode(freenode);
          if (!tvisnil(&nn->val) && hashkey(t, &nn->key) == n) {
            freenode->next = nn->next;
            nn->next = n->next;
            setmref(n->next, nn);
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
      } else {
        setmrefr(freenode->next, n->next);
        setmref(n->next, freenode);
        n = freenode;
      }
      n->key.u64 = ktv.u64;
      lj_gc_objbarriert(L, t, key);
      lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
      return &n->val;
    }
  }
need_rehash:
  {
    uint32_t bins[LJ_MAX_ABITS];
    uint32_t total, asize, na, i, hbits, hsize;
    GCSize nsz;
    Node *newnode, *oldnode;
    uint32_t oldhmask;
    for (i = 0; i < LJ_MAX_ABITS; i++) bins[i] = 0;
    asize = countarray(t, bins);
    total = 1 + asize;
    total += counthash(t, bins, &asize);
    na = bestasize(bins, &asize);
    total -= na;
    hbits = hsize2hbits(total);
    if (asize != t->asize || hbits == 0 || hbits > SJ_SLAB_MAX_HBITS)
      return NULL;
    hsize = 1u << hbits;
    nsz = (GCSize)hsize * (GCSize)sizeof(Node);
    newnode = (Node *)sj_slab_alloc_nothrow(g, nsz);
    if (LJ_UNLIKELY(newnode == NULL))
      return NULL;
    sj_tab_rehash_vote(L, t, asize, hbits);
    oldnode = noderef(t->node);
    oldhmask = t->hmask;
    {
      int old_colo_hash = (t->colo > 0 && (t->colo & SJ_TAB_COLO_HASH));
      g->gc.total += nsz;
      setmref(t->node, newnode);
      t->hmask = hsize - 1u;
      setfreetop(t, newnode, &newnode[hsize]);
      t->sj_str_bloom = 0;
      if (old_colo_hash)
        t->colo = (int8_t)(t->colo | (int8_t)0x80);
      clearhpart(t);
      t->nomm = 0;
      if (oldhmask > 0) {
        for (i = oldhmask + 1u; i-- > 0; ) {
          Node *on = &oldnode[i];
          if (!tvisnil(&on->val)) {
            int ok = tab_rehash_insert_any(t, &on->key, &on->val);
            lj_assertL(ok, "slab rehash insert failed");
            UNUSED(ok);
          }
        }
        if (!old_colo_hash)
          lj_mem_freevec(g, oldnode, oldhmask + 1u, Node);
      }
    }
    sj_prof_on_alloc(L, (size_t)nsz, SJ_PROF_ALLOC_TAB_DATA);
    {
      Node *n = hashgcref(t, ktv.gcr);
      if (!tvisnil(&n->val)) {
        Node *collide, *freenode = getfreetop(t, newnode);
        do {
          lj_assertL(freenode != newnode, "freshly rehashed table full");
        } while (!tvisnil(&(--freenode)->key));
        setfreetop(t, newnode, freenode);
        collide = hashkey(t, &n->key);
        if (collide != n) {
          while (noderef(collide->next) != n)
            collide = nextnode(collide);
          setmref(collide->next, freenode);
          freenode->val = n->val;
          freenode->key = n->key;
          freenode->next = n->next;
          setmref(n->next, NULL);
          setnilV(&n->val);
          while (nextnode(freenode)) {
            Node *nn = nextnode(freenode);
            if (!tvisnil(&nn->val) && hashkey(t, &nn->key) == n) {
              freenode->next = nn->next;
              nn->next = n->next;
              setmref(n->next, nn);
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
        } else {
          setmrefr(freenode->next, n->next);
          setmref(n->next, freenode);
          n = freenode;
        }
      }
      n->key.u64 = ktv.u64;
      lj_gc_objbarriert(L, t, key);
      lj_assertL(tvisnil(&n->val), "new hash slot is not empty");
      return &n->val;
    }
  }
}
#endif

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
#ifdef STARVEJIT
  t->nomm = 0;  /* Invalidate negative metamethod & self-index cache. */
  sj_check_invalidate_prop_env(G(L), t, key);
  sj_tab_check_mt2_write(G(L), t);
#if LJ_GC64
  if ((t->sj_str_bloom & (1u << (key->sid & 31u))))
#endif
#endif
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
  }
  setstrV(L, &k, key);
  return lj_tab_newkey(L, t, &k);
}

TValue *lj_tab_set(lua_State *L, GCtab *t, cTValue *key)
{
  Node *n;
  t->nomm = 0;  /* Invalidate negative metamethod cache. */
  sj_tab_check_mt2_write(G(L), t);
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

#ifdef STARVEJIT
/* Fast emptiness check for next(t) == nil / next(t) ~= nil.
** Returns 1 if table has zero non-nil entries, 0 otherwise.
*/
int32_t LJ_FASTCALL lj_tab_isempty(GCtab *t)
{
  uint32_t i, asize = t->asize;
  if (asize > 0) {
    cTValue *array = tvref(t->array);
    if (asize > 1u && !tvisnil(&array[1])) return 0;
    if (!tvisnil(&array[asize - 1u])) return 0;
    for (i = 0; i < asize; i++)
      if (!tvisnil(&array[i]))
        return 0;
  }
  if (t->hmask > 0) {
    uint32_t hmask = t->hmask;
    Node *node = noderef(t->node);
    /* O(1) strided quick-probes eliminate O(N^2) front-tombstone scanning
    ** when draining large hash tables (e.g., RemoveListener)! */
    if (!tvisnil(&node[hmask].val)) return 0;
    if (!tvisnil(&node[hmask >> 1].val)) return 0;
    if (hmask >= 7u) {
      uint32_t q = (hmask + 1u) >> 2;
      if (!tvisnil(&node[q].val) || !tvisnil(&node[q * 3u].val)) return 0;
      if (hmask >= 31u) {
        uint32_t e = q >> 1;
        if (!tvisnil(&node[e].val) || !tvisnil(&node[e * 3u].val) ||
            !tvisnil(&node[e * 5u].val) || !tvisnil(&node[e * 7u].val))
          return 0;
      }
    }
    for (i = 0; i + 3u <= hmask; i += 4u) {
      if ((!tvisnil(&node[i].val)) | (!tvisnil(&node[i + 1u].val)) |
          (!tvisnil(&node[i + 2u].val)) | (!tvisnil(&node[i + 3u].val)))
        return 0;
    }
    for (; i <= hmask; i++)
      if (!tvisnil(&node[i].val))
        return 0;
  }
  return 1;
}
#endif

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

#ifdef STARVEJIT
/* Fast array-part shift for table.remove(t, pos) when 1 <= pos < len < t->asize.
** NOBARRIER: only shifts existing references already inside t->array and clears
** the trailing slot to nil.
*/
void lj_tab_remove_shift(GCtab *t, int32_t pos, int32_t len)
{
  TValue *array = tvref(t->array);
  lj_assertX(pos >= 1 && pos < len && (uint32_t)len < t->asize,
             "bad lj_tab_remove_shift bounds");
  memmove(&array[pos], &array[pos + 1],
          (size_t)(len - pos) * sizeof(TValue));
  setnilV(&array[len]);
}

/* -- Zero-throw, no-rehash table primitives for Direct-Bridge (R28) ------ */

static LJ_AINLINE int sj_tab_has_free_node_peek(const GCtab *t)
{
  Node *nodebase = noderef(t->node);
  Node *fn = getfreetop(t, nodebase);
  while (fn > nodebase) {
    if (tvisnil(&(--fn)->key))
      return 1;
  }
  return 0;
}

/* Brent relocation without rehash/throw. Returns target Node* (val==nil) or NULL. */
static Node *sj_tab_brent_alloc_norehash(GCtab *t, Node *n)
{
  Node *nodebase = noderef(t->node);
  Node *collide, *freenode = getfreetop(t, nodebase);
  for (;;) {
    if (freenode == nodebase)
      return NULL;
    if (tvisnil(&(--freenode)->key))
      break;
  }
  setfreetop(t, nodebase, freenode);
  collide = hashkey(t, &n->key);
  if (collide != n) {
    while (noderef(collide->next) != n)
      collide = nextnode(collide);
    setmref(collide->next, freenode);
    freenode->val = n->val;
    freenode->key = n->key;
    freenode->next = n->next;
    setmref(n->next, NULL);
    setnilV(&n->val);
    while (nextnode(freenode)) {
      Node *nn = nextnode(freenode);
      if (!tvisnil(&nn->val) && hashkey(t, &nn->key) == n) {
        freenode->next = nn->next;
        nn->next = n->next;
        setmref(n->next, nn);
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
    return n;
  } else {
    setmrefr(freenode->next, n->next);
    setmref(n->next, freenode);
    return freenode;
  }
}

LUA_API int starvejit_tab_can_setstr_norehash(void *tab_ptr, void *str_ptr)
{
  GCtab *t = (GCtab *)tab_ptr;
  GCstr *s = (GCstr *)str_ptr;
  Node *n;
  if (LJ_UNLIKELY(!t || !s || t->hmask == 0))
    return 0;
  if (lj_tab_getstr(t, s) != NULL)
    return 1;
  n = hashstr(t, s);
  if (tvisnil(&n->val))
    return 1;
  return sj_tab_has_free_node_peek(t);
}

LUA_API int starvejit_tab_setstr_udata_norehash(lua_State *L, void *tab_ptr,
                                                void *str_ptr, void *ud_ptr)
{
  GCtab *t = (GCtab *)tab_ptr;
  GCstr *s = (GCstr *)str_ptr;
  GCudata *ud = (GCudata *)ud_ptr;
  global_State *g;
  TValue *tv;
  Node *n;
  if (LJ_UNLIKELY(!L || !t || !s || !ud))
    return 0;
  g = G(L);
  tv = (TValue *)lj_tab_getstr(t, s);
  if (tv != NULL) {
    t->nomm = 0;
    sj_check_invalidate_udmt(g, t);
    sj_check_invalidate_prop_env(g, t, s);
    sj_tab_check_mt2_write(g, t);
#if LJ_GC64
    if (LJ_UNLIKELY(t->sj_fb_voted & SJ_TAB_EVER_MT))
      s->hashalg |= (uint8_t)SJ_STR_IN_MT;
    sj_tab_on_str_insert(t, s);
#endif
    setudataV(L, tv, ud);
    lj_gc_anybarriert(L, t);
    return 1;
  }
  if (LJ_UNLIKELY(t->hmask == 0))
    return 0;
  n = hashstr(t, s);
  if (!tvisnil(&n->val)) {
    n = sj_tab_brent_alloc_norehash(t, n);
    if (LJ_UNLIKELY(!n))
      return 0;
  }
  t->nomm = 0;
  sj_check_invalidate_udmt(g, t);
  sj_check_invalidate_prop_env(g, t, s);
  sj_tab_check_mt2_write(g, t);
#if LJ_GC64
  if (LJ_UNLIKELY(t->sj_fb_voted & SJ_TAB_EVER_MT))
    s->hashalg |= (uint8_t)SJ_STR_IN_MT;
  {
    GCtab *tmt = tabref(t->metatable);
    if (tmt && (tmt->sj_fb_voted & (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT)) ==
               (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT))
      s->hashalg |= (uint8_t)SJ_STR_IN_OOP_INST;
  }
#endif
  setstrV(L, &n->key, s);
  setudataV(L, &n->val, ud);
#if LJ_GC64
  sj_tab_bloom_add(t, s);
#endif
  lj_gc_anybarriert(L, t);
  return 1;
}

LUA_API int starvejit_tab_setstr_udata_nothrow(lua_State *L, void *tab_ptr,
                                               void *str_ptr, void *ud_ptr)
{
  GCtab *t = (GCtab *)tab_ptr;
  GCstr *s = (GCstr *)str_ptr;
  GCudata *ud = (GCudata *)ud_ptr;
  global_State *g;
  Node *oldnode, *newnode;
  uint32_t oldhmask, live = 1u, hbits = 1u, hsize, i;
  GCSize nodesz;
#if LJ_GC64
  int old_colo_hash;
#endif
  if (LJ_UNLIKELY(!L || !t || !s || !ud))
    return 0;
  if (LJ_LIKELY(starvejit_tab_setstr_udata_norehash(L, tab_ptr, str_ptr, ud_ptr)))
    return 1;
  g = G(L);
  oldnode = noderef(t->node);
  oldhmask = t->hmask;
#if LJ_GC64
  old_colo_hash = (t->colo > 0 && (t->colo & SJ_TAB_COLO_HASH));
#endif
  if (oldhmask > 0) {
    for (i = 0; i <= oldhmask; i++) {
      if (!tvisnil(&oldnode[i].val))
        live++;
    }
  }
  while ((1u << hbits) < live) {
    hbits++;
    if (LJ_UNLIKELY(hbits > LJ_MAX_HBITS))
      return 0;
  }
  hsize = 1u << hbits;
  nodesz = (GCSize)hsize * (GCSize)sizeof(Node);
#if defined(SJ_USE_SLAB) && LJ_GC64 && LJ_TARGET_X64 && LJ_HASJIT
  if (nodesz <= (GCSize)SJ_SLAB_MAX_SIZE)
    newnode = (Node *)sj_slab_alloc_nothrow(g, nodesz);
  else
#endif
    newnode = (Node *)g->allocf(g->allocd, NULL, 0, nodesz);
  if (LJ_UNLIKELY(!newnode))
    return 0;
  if (LJ_UNLIKELY(!checkptrGC(newnode) ||
                  !checkptrGC((char *)newnode + nodesz - 1u))) {
#if defined(SJ_USE_SLAB) && LJ_GC64 && LJ_TARGET_X64 && LJ_HASJIT
    if (nodesz <= (GCSize)SJ_SLAB_MAX_SIZE)
      sj_slab_free_raw(g, newnode, nodesz);
    else
#endif
      g->allocf(g->allocd, newnode, nodesz, 0);
    return 0;
  }
  g->gc.total += nodesz;
  sj_prof_on_alloc(L, (size_t)nodesz, SJ_PROF_ALLOC_TAB_DATA);
  setmref(t->node, newnode);
  t->hmask = hsize - 1u;
  setfreetop(t, newnode, &newnode[hsize]);
#if LJ_GC64
  t->sj_str_bloom = 0;
#endif
  clearhpart(t);
#if LJ_GC64
  if (old_colo_hash)
    t->colo = (int8_t)(t->colo | (int8_t)0x80);
#endif
  if (oldhmask > 0) {
    /* Reinsert surviving entries in PUC-Rio Lua 5.1 reverse order. */
    for (i = oldhmask + 1u; i-- > 0; ) {
      Node *on = &oldnode[i];
      if (!tvisnil(&on->val)) {
        Node *dn = hashkey(t, &on->key);
        if (!tvisnil(&dn->val)) {
          dn = sj_tab_brent_alloc_norehash(t, dn);
          lj_assertG(dn != NULL, "nothrow rehash overflow");
        }
        dn->key = on->key;
        dn->val = on->val;
#if LJ_GC64
        if (tvisstr(&on->key))
          sj_tab_bloom_add(t, strV(&on->key));
#endif
      }
    }
#if LJ_GC64
    if (!old_colo_hash)
#endif
      lj_mem_freevec(g, oldnode, oldhmask + 1u, Node);
  }
  sj_check_invalidate_udmt(g, t);
  sj_tab_check_mt2_write(g, t);
  return starvejit_tab_setstr_udata_norehash(L, tab_ptr, str_ptr, ud_ptr);
}

LUA_API void *starvejit_tab_new_1kv_nothrow(lua_State *L, void *str_ptr,
                                            void *ud_ptr)
{
  global_State *g;
  GCstr *s = (GCstr *)str_ptr;
  GCudata *ud = (GCudata *)ud_ptr;
  GCtab *t;
  Node *node, *n;
  GCSize totalsz;
  if (LJ_UNLIKELY(!L || !s || !ud))
    return NULL;
  g = G(L);
#if LJ_GC64
  totalsz = (GCSize)sizetabcolohash(1u);
#if defined(SJ_USE_SLAB)
  t = (GCtab *)sj_slab_alloc_nothrow(g, totalsz);
#else
  t = (GCtab *)g->allocf(g->allocd, NULL, 0, totalsz);
#endif
  if (LJ_UNLIKELY(!t))
    return NULL;
  lj_assertG(checkptrGC(t),
             "allocated memory address %p outside required range", t);
  g->gc.total += totalsz;
  setgcrefr(t->nextgc, g->gc.root);
  setgcref(g->gc.root, obj2gco(t));
  g->gcgen.young_objs++;
  newwhite(g, t);
  t->gct = ~LJ_TTAB;
  t->nomm = 0;
  t->colo = (int8_t)(SJ_TAB_COLO_HASH | 1u);
  t->sj_fb_slot = (s->hashalg & SJ_STR_IN_OOP_INST) ? 0 : (uint16_t)SJ_TAB_UNMARKED_OOP;
  t->sj_fb_gen = 0;
  t->sj_fb_voted = 0;
  setmref(t->array, NULL);
  setgcrefnull(t->metatable);
  t->asize = 0;
  t->hmask = 1u;
  node = (Node *)((char *)t + sizeof(GCtab));
  setmref(t->node, node);
  setfreetop(t, node, &node[2]);
  t->sj_str_bloom = 0;
  setmref(node[0].next, NULL);
  setnilV(&node[0].key);
  setnilV(&node[0].val);
  setmref(node[1].next, NULL);
  setnilV(&node[1].key);
  setnilV(&node[1].val);
  n = &node[s->sid & 1u];
  setstrV(L, &n->key, s);
  setudataV(L, &n->val, ud);
  sj_tab_bloom_add(t, s);
  sj_prof_on_alloc(L, (size_t)totalsz, SJ_PROF_ALLOC_TAB);
  return (void *)t;
#else
  UNUSED(totalsz); UNUSED(node); UNUSED(n); UNUSED(t); UNUSED(g);
  return NULL;
#endif
}

LUA_API int starvejit_tab_can_setint_norehash(void *tab_ptr, int32_t k)
{
  GCtab *t = (GCtab *)tab_ptr;
  TValue kv;
  Node *n;
  if (LJ_UNLIKELY(!t))
    return 0;
  if ((uint32_t)k < t->asize)
    return 1;
  if (t->hmask == 0)
    return 0;
  if (lj_tab_getinth(t, k) != NULL)
    return 1;
  kv.n = (lua_Number)k;
  n = hashnum(t, &kv);
  if (tvisnil(&n->val))
    return 1;
  return sj_tab_has_free_node_peek(t);
}

LUA_API int starvejit_tab_setint_tab_norehash(lua_State *L, void *tab_ptr,
                                              int32_t k, void *val_tab_ptr)
{
  GCtab *t = (GCtab *)tab_ptr;
  GCtab *vt = (GCtab *)val_tab_ptr;
  global_State *g;
  TValue *tv, kv;
  Node *n;
  if (LJ_UNLIKELY(!L || !t || !vt))
    return 0;
  g = G(L);
  if ((uint32_t)k < t->asize) {
    settabV(L, arrayslot(t, (uint32_t)k), vt);
    lj_gc_anybarriert(L, t);
    return 1;
  }
  tv = (TValue *)lj_tab_getinth(t, k);
  if (tv != NULL) {
    sj_check_invalidate_udmt(g, t);
    sj_tab_check_mt2_write(g, t);
    settabV(L, tv, vt);
    lj_gc_anybarriert(L, t);
    return 1;
  }
  if (LJ_UNLIKELY(t->hmask == 0))
    return 0;
  kv.n = (lua_Number)k;
  n = hashnum(t, &kv);
  if (!tvisnil(&n->val)) {
    n = sj_tab_brent_alloc_norehash(t, n);
    if (LJ_UNLIKELY(!n))
      return 0;
  }
  sj_check_invalidate_udmt(g, t);
  sj_tab_check_mt2_write(g, t);
  n->key.u64 = kv.u64;
  settabV(L, &n->val, vt);
  lj_gc_anybarriert(L, t);
  return 1;
}
#endif

