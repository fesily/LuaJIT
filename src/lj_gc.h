/*
** Garbage collector.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_GC_H
#define _LJ_GC_H

#include "lj_obj.h"

/* Garbage collector states. Order matters. */
enum {
  GCSpause, GCSpropagate,
#if defined(STARVEJIT) && LJ_HASJIT
  GCStrmark,
#endif
  GCSatomic, GCSseparate, GCSatomic2,
  GCSsweepstring, GCSsweep, GCSfinalize
};

/* Bitmasks for marked field of GCobj. */
#define LJ_GC_WHITE0	0x01
#define LJ_GC_WHITE1	0x02
#define LJ_GC_BLACK	0x04
#define LJ_GC_FINALIZED	0x08
#define LJ_GC_WEAKKEY	0x08
#define LJ_GC_WEAKVAL	0x10
#define LJ_GC_CDATA_FIN	0x10
#define LJ_GC_FIXED	0x20
#define LJ_GC_SFIXED	0x40
#define LJ_GC_NOIMMFREE	0x80	/* Udata referenced outside mmudata (weak key / peer). */
#define LJ_GC_WEAKREF	LJ_GC_NOIMMFREE

#define LJ_GC_WHITES	(LJ_GC_WHITE0 | LJ_GC_WHITE1)
#define LJ_GC_COLORS	(LJ_GC_WHITES | LJ_GC_BLACK)
#define LJ_GC_WEAK	(LJ_GC_WEAKKEY | LJ_GC_WEAKVAL)

/* Generational GC flags (stored in g->gc.genflags). */
#define LJ_GC_GEN_ACTIVE	0x01	/* Generational mode active. */
#define LJ_GC_GEN_SWEEP2GEN	0x02	/* Major sweep promoting into gen mode. */
#define LJ_GC_GEN_MAJOR2GEN	0x04	/* Major mark will enter SWEEP2GEN. */
#define LJ_GC_GEN_WHITENING	0x08	/* Incremental whitening before major mark. */
#define LJ_GC_GEN_MINORPEND	0x10	/* Minor GC deferred from JIT trace exit. */
#define LJ_GC_GEN_NEEDMAJOR	0x20	/* Major GC pending after finalizers. */
#define LJ_GC_GEN_SNAPOLD	0x40	/* Snapshot old_bytes after GCSfinalize finishes. */
#ifdef STARVEJIT
#define LJ_GC_GEN_DEFERTRACE	0x80	/* Defer GCtrace marking until atomic1 dead-ref check. */
#endif

/* Mark a string hash bucket as containing a young (non-black) string. */
#define lj_gc_strdirty(g, h) \
  ((g)->gcgen.strdirty[(h) >> 5] |= (1u << ((h) & 31)))

/* Flag any mutating/reentrant Lua API call during a candidate C finalizer. */
#define lj_gc_mark_fin_dirty(g) \
  do { if (LJ_UNLIKELY((g)->gcgen.in_finalizer)) (g)->gcgen.fin_dirty = 1; } while (0)

/* Macros to test and set GCobj colors. */
#define iswhite(x)	((x)->gch.marked & LJ_GC_WHITES)
#define isblack(x)	((x)->gch.marked & LJ_GC_BLACK)
#define isgray(x)	(!((x)->gch.marked & (LJ_GC_BLACK|LJ_GC_WHITES)))
#define tviswhite(x)	(tvisgcv(x) && iswhite(gcV(x)))
#define otherwhite(g)	(g->gc.currentwhite ^ LJ_GC_WHITES)
#define isdead(g, v)	((v)->gch.marked & otherwhite(g) & LJ_GC_WHITES)

#define curwhite(g)	((g)->gc.currentwhite & LJ_GC_WHITES)
#define newwhite(g, x)	(obj2gco(x)->gch.marked = (uint8_t)curwhite(g))
#define makewhite(g, x) \
  ((x)->gch.marked = ((x)->gch.marked & (uint8_t)~LJ_GC_COLORS) | curwhite(g))
#define flipwhite(x)	((x)->gch.marked ^= LJ_GC_WHITES)
#define black2gray(x)	((x)->gch.marked &= (uint8_t)~LJ_GC_BLACK)
#define fixstring(s)	((s)->marked |= LJ_GC_FIXED)
#define markfinalized(x)	((x)->gch.marked |= LJ_GC_FINALIZED)

/* Collector. */
LJ_FUNC size_t lj_gc_separateudata(global_State *g, int all);
LJ_FUNC void lj_gc_finalize_udata(lua_State *L);
#if LJ_HASFFI
LJ_FUNC void lj_gc_finalize_cdata(lua_State *L);
#else
#define lj_gc_finalize_cdata(L)		UNUSED(L)
#endif
LJ_FUNC void lj_gc_freeall(global_State *g);
LJ_FUNCA int LJ_FASTCALL lj_gc_step(lua_State *L);
LJ_FUNCA void LJ_FASTCALL lj_gc_step_fixtop(lua_State *L);
#if LJ_HASJIT
LJ_FUNC int LJ_FASTCALL lj_gc_step_jit(global_State *g, MSize steps);
#endif
LJ_FUNC void lj_gc_fullgc(lua_State *L);
LJ_FUNC GCSize lj_gc_minor_budget(global_State *g);

/* GC check: drive collector forward if the GC threshold has been reached. */
#define lj_gc_check(L) \
  { if (LJ_UNLIKELY(G(L)->gc.total >= G(L)->gc.threshold)) \
      lj_gc_step(L); }
#define lj_gc_check_fixtop(L) \
  { if (LJ_UNLIKELY(G(L)->gc.total >= G(L)->gc.threshold)) \
      lj_gc_step_fixtop(L); }

/* Write barriers. */
LJ_FUNC void lj_gc_barrierf(global_State *g, GCobj *o, GCobj *v);
LJ_FUNCA void LJ_FASTCALL lj_gc_barrieruv(global_State *g, TValue *tv);
LJ_FUNC void lj_gc_closeuv(global_State *g, GCupval *uv);
#if LJ_HASJIT
LJ_FUNC void lj_gc_barriertrace(global_State *g, uint32_t traceno);
#endif

/* Move the GC propagation frontier back for tables (make it gray again). */
static LJ_AINLINE void lj_gc_barrierback(global_State *g, GCtab *t)
{
  GCobj *o = obj2gco(t);
  lj_assertG(isblack(o) && !isdead(g, o),
	     "bad object states for backward barrier");
  lj_assertG((g->gc.state != GCSfinalize && g->gc.state != GCSpause) ||
	     (g->gc.genflags & LJ_GC_GEN_ACTIVE),
	     "bad GC state");
  black2gray(o);
  setgcrefr(t->gclist, g->gc.grayagain);
  setgcref(g->gc.grayagain, o);
}

/* Barrier for stores to table objects. TValue and GCobj variant. */
#define lj_gc_anybarriert(L, t)  \
  { if (LJ_UNLIKELY(isblack(obj2gco(t)))) lj_gc_barrierback(G(L), (t)); }
#define lj_gc_barriert(L, t, tv) \
  { if (tviswhite(tv) && isblack(obj2gco(t))) \
      lj_gc_barrierback(G(L), (t)); }
#define lj_gc_objbarriert(L, t, o)  \
  { if (iswhite(obj2gco(o)) && isblack(obj2gco(t))) \
      lj_gc_barrierback(G(L), (t)); }

/* Barrier for stores to any other object. TValue and GCobj variant. */
#define lj_gc_barrier(L, p, tv) \
  { if (tviswhite(tv) && isblack(obj2gco(p))) \
      lj_gc_barrierf(G(L), obj2gco(p), gcV(tv)); }
#define lj_gc_objbarrier(L, p, o) \
  { if (iswhite(obj2gco(o)) && isblack(obj2gco(p))) \
      lj_gc_barrierf(G(L), obj2gco(p), obj2gco(o)); }

/* Allocator. */
LJ_FUNC void *lj_mem_realloc(lua_State *L, void *p, GCSize osz, GCSize nsz);
LJ_FUNC void * LJ_FASTCALL lj_mem_newgco(lua_State *L, GCSize size);
LJ_FUNC void *lj_mem_grow(lua_State *L, void *p,
			  MSize *szp, MSize lim, MSize esz);
#ifdef STARVEJIT
#ifndef _SJ_ALLOC_TYPES_DEFINED
#define _SJ_ALLOC_TYPES_DEFINED
enum {
  SJ_PROF_ALLOC_OTHER    = 0,
  SJ_PROF_ALLOC_TAB      = 1,
  SJ_PROF_ALLOC_TAB_DATA = 2,
  SJ_PROF_ALLOC_STR      = 3,
  SJ_PROF_ALLOC_FUNC     = 4,
  SJ_PROF_ALLOC_UPVAL    = 5,
  SJ_PROF_ALLOC_UDATA    = 6,
  SJ_PROF_ALLOC_THREAD   = 7,
  SJ_PROF_ALLOC_PROTO    = 8,
  SJ_PROF_ALLOC_BUF      = 9,
  SJ_PROF_ALLOC_TRACE    = 10,
  SJ_PROF_ALLOC_CDATA    = 11,
  SJ_PROF_ALLOC__MAX     = 12
};
#endif
LJ_FUNC void *lj_mem_realloc_t(lua_State *L, void *p, GCSize osz, GCSize nsz,
			       uint8_t atype);
LJ_FUNC void * LJ_FASTCALL lj_mem_newgco_t(lua_State *L, GCSize size,
					  uint8_t atype);
LJ_FUNC void *lj_mem_realloc_nosample(lua_State *L, void *p,
				      GCSize osz, GCSize nsz);
#define lj_mem_new_t(L, s, at)		lj_mem_realloc_t(L, NULL, 0, (s), (at))
#define lj_mem_newvec_t(L, n, t, at)	((t *)lj_mem_new_t(L, (GCSize)((n)*sizeof(t)), (at)))
#define lj_mem_newobj_t(L, t, at)	((t *)lj_mem_newgco_t(L, sizeof(t), (at)))
#define lj_mem_newt_t(L, s, t, at)	((t *)lj_mem_new_t(L, (s), (at)))
#else
#define lj_mem_realloc_t(L, p, osz, nsz, at)	lj_mem_realloc(L, p, osz, nsz)
#define lj_mem_newgco_t(L, size, at)		lj_mem_newgco(L, size)
#define lj_mem_realloc_nosample(L, p, osz, nsz)	lj_mem_realloc(L, p, osz, nsz)
#define lj_mem_new_t(L, s, at)			lj_mem_new(L, s)
#define lj_mem_newvec_t(L, n, t, at)		lj_mem_newvec(L, n, t)
#define lj_mem_newobj_t(L, t, at)		lj_mem_newobj(L, t)
#define lj_mem_newt_t(L, s, t, at)		lj_mem_newt(L, s, t)
#endif

#ifdef SJ_USE_SLAB
LJ_DATA const uint8_t sj_slab_sz2cls[(SJ_SLAB_MAX_SIZE >> 3) + 1];
LJ_DATA const uint16_t sj_slab_cls2sz[SJ_SLAB_NCLASSES];
LJ_FUNC void *sj_slab_refill(global_State *g, uint32_t cls);
static LJ_AINLINE void *sj_slab_alloc_fast(global_State *g, GCSize sz)
{
  uint32_t cls = sj_slab_sz2cls[(sz + 7u) >> 3];
  SJSlabBin *bin = &g->sj_slab.bins[cls];
  void *p = bin->freelist;
  lj_assertG(sz > 0 && sz <= SJ_SLAB_MAX_SIZE && sj_slab_cls2sz[cls] >= sz,
             "bad slab size class");
  if (LJ_LIKELY(p != NULL)) {
    void *nx = *(void **)p;
    bin->freelist = nx;
    bin->free_cnt--;
    __builtin_prefetch(nx, 0, 3);
    return p;
  }
  if (LJ_LIKELY(bin->bump < bin->bump_end)) {
    p = (void *)bin->bump;
    bin->bump += sj_slab_cls2sz[cls];
    return p;
  }
  return sj_slab_refill(g, cls);
}
static LJ_AINLINE void sj_slab_free_raw(global_State *g, void *p, GCSize sz)
{
  uint32_t cls = sj_slab_sz2cls[(sz + 7u) >> 3];
  SJSlabBin *bin = &g->sj_slab.bins[cls];
  lj_assertG(p != NULL && sz > 0 && sz <= SJ_SLAB_MAX_SIZE, "bad slab raw free");
  *(void **)p = bin->freelist;
  bin->freelist = p;
  bin->free_cnt++;
}
#if LJ_GC64 && LJ_TARGET_X64 && LJ_HASJIT
LJ_FUNC void *sj_slab_alloc_nothrow(global_State *g, GCSize sz);
#endif
LJ_FUNC void sj_slab_trim(global_State *g);
LJ_FUNC void sj_slab_destroy(global_State *g);
#if LJ_TARGET_LINUX
LJ_FUNC void sj_slab_enable_reserve(global_State *g);
#endif
#endif

#define lj_mem_new(L, s)	lj_mem_realloc(L, NULL, 0, (s))

static LJ_AINLINE void lj_mem_free(global_State *g, void *p, size_t osize)
{
  g->gc.total -= (GCSize)osize;
#ifdef SJ_USE_SLAB
  if (LJ_LIKELY((GCSize)(osize - 1u) < (GCSize)SJ_SLAB_MAX_SIZE)) {
    uint32_t cls = sj_slab_sz2cls[(osize + 7u) >> 3];
    SJSlabBin *bin = &g->sj_slab.bins[cls];
    lj_assertG(p != NULL, "slab free of NULL pointer");
    *(void **)p = bin->freelist;
    bin->freelist = p;
    bin->free_cnt++;
    return;
  }
#endif
  g->allocf(g->allocd, p, osize, 0);
}

#define lj_mem_newvec(L, n, t)	((t *)lj_mem_new(L, (GCSize)((n)*sizeof(t))))
#define lj_mem_reallocvec(L, p, on, n, t) \
  ((p) = (t *)lj_mem_realloc(L, p, (on)*sizeof(t), (GCSize)((n)*sizeof(t))))
#define lj_mem_growvec(L, p, n, m, t) \
  ((p) = (t *)lj_mem_grow(L, (p), &(n), (m), (MSize)sizeof(t)))
#define lj_mem_freevec(g, p, n, t)	lj_mem_free(g, (p), (n)*sizeof(t))

#define lj_mem_newobj(L, t)	((t *)lj_mem_newgco(L, sizeof(t)))
#define lj_mem_newt(L, s, t)	((t *)lj_mem_new(L, (s)))
#define lj_mem_freet(g, p)	lj_mem_free(g, (p), sizeof(*(p)))

#ifdef SJ_VERIFIER
LJ_FUNC void sj_gc_verify_close(global_State *g);
LJ_FUNC int sj_gc_verify_run(lua_State *L, int nonfatal);
#endif

#endif
