/*
** Userdata handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_udata_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_udata.h"
#ifdef STARVEJIT
#include "lj_trace.h"
#include "sj_profiler.h"
#endif

GCudata *lj_udata_new(lua_State *L, MSize sz, GCtab *env)
{
  GCudata *ud = lj_mem_newt_t(L, sizeof(GCudata) + sz, GCudata, SJ_PROF_ALLOC_UDATA);
  global_State *g = G(L);
  newwhite(g, ud);  /* Not finalized. */
  ud->gct = ~LJ_TUDATA;
  ud->udtype = UDTYPE_USERDATA;
  ud->len = sz;
  /* NOBARRIER: The GCudata is new (marked white). */
  setgcrefnull(ud->metatable);
  setgcref(ud->env, obj2gco(env));
  /* Chain to userdata list (after main thread). */
  setgcrefr(ud->nextgc, mainthread(g)->nextgc);
  setgcref(mainthread(g)->nextgc, obj2gco(ud));
  g->gcgen.young_objs++;
  if (LJ_UNLIKELY(g->gc.state == GCSseparate &&
                  mref(g->gcgen.sep_p, GCRef) == &mainthread(g)->nextgc)) {
    /* Keep GCSseparate cursor past newly allocated live userdata (S_new). */
    setmref(g->gcgen.sep_p, &ud->nextgc);
  }
  return ud;
}

#ifdef STARVEJIT
GCudata *lj_udata_new_nothrow(lua_State *L, MSize sz, GCtab *mt, GCtab *env)
{
  global_State *g = G(L);
  GCSize totalsz = (GCSize)(sizeof(GCudata) + sz);
  GCudata *ud;
  if (LJ_UNLIKELY(totalsz < sizeof(GCudata)))
    return NULL;
#ifdef SJ_USE_SLAB
  if (LJ_LIKELY((GCSize)(totalsz - 1u) < (GCSize)SJ_SLAB_MAX_SIZE))
    ud = (GCudata *)sj_slab_alloc_fast(g, totalsz);
  else
#endif
    ud = (GCudata *)g->allocf(g->allocd, NULL, 0, totalsz);
  if (LJ_UNLIKELY(ud == NULL))
    return NULL;
  lj_assertG(checkptrGC(ud),
             "allocated memory address %p outside required range", ud);
  g->gc.total += totalsz;
  if (LJ_UNLIKELY(sj_prof_alloc_flag))
    sj_prof_on_alloc(L, (size_t)totalsz, SJ_PROF_ALLOC_UDATA);
  newwhite(g, ud);  /* Not finalized. */
  ud->gct = ~LJ_TUDATA;
  ud->udtype = UDTYPE_USERDATA;
  ud->len = sz;
  /* NOBARRIER: The GCudata is new (marked white). */
  if (mt)
    setgcref(ud->metatable, obj2gco(mt));
  else
    setgcrefnull(ud->metatable);
  setgcref(ud->env, obj2gco(env));
  /* Chain to userdata list (after main thread). */
  setgcrefr(ud->nextgc, mainthread(g)->nextgc);
  setgcref(mainthread(g)->nextgc, obj2gco(ud));
  g->gcgen.young_objs++;
  if (LJ_UNLIKELY(g->gc.state == GCSsweep &&
                  mref(g->gc.sweep, GCRef) == &mainthread(g)->nextgc)) {
    setmref(g->gc.sweep, &ud->nextgc);
  }
  if (LJ_UNLIKELY(g->gc.state == GCSseparate &&
                  mref(g->gcgen.sep_p, GCRef) == &mainthread(g)->nextgc)) {
    /* Keep GCSseparate cursor past newly allocated live userdata (S_new). */
    setmref(g->gcgen.sep_p, &ud->nextgc);
  }
  return ud;
}
#endif

void LJ_FASTCALL lj_udata_free(global_State *g, GCudata *ud)
{
  lj_mem_free(g, ud, sizeudata(ud));
}

#if LJ_64
void *lj_lightud_intern(lua_State *L, void *p)
{
  global_State *g = G(L);
  uint64_t u = (uint64_t)p;
  uint32_t up = lightudup(u);
  uint32_t *segmap = mref(g->gc.lightudseg, uint32_t);
  MSize segnum = g->gc.lightudnum;
  if (segmap) {
    MSize seg;
    for (seg = 0; seg <= segnum; seg++)
      if (segmap[seg] == up)  /* Fast path. */
	return (void *)(((uint64_t)seg << LJ_LIGHTUD_BITS_LO) | lightudlo(u));
    segnum++;
    /* Leave last segment unused to avoid clash with ITERN key. */
    if (segnum >= (1 << LJ_LIGHTUD_BITS_SEG)-1) lj_err_msg(L, LJ_ERR_BADLU);
  }
  if (!((segnum-1) & segnum) && segnum != 1) {
    lj_mem_reallocvec(L, segmap, segnum, segnum ? 2*segnum : 2u, uint32_t);
    setmref(g->gc.lightudseg, segmap);
  }
  g->gc.lightudnum = segnum;
  segmap[segnum] = up;
  return (void *)(((uint64_t)segnum << LJ_LIGHTUD_BITS_LO) | lightudlo(u));
}
#endif

