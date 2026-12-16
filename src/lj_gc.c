/*
** Garbage collector.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Major portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#define lj_gc_c
#define LUA_CORE

#include "lj_obj.h"
#include "sj_page_policy.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_buf.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_func.h"
#include "lj_udata.h"
#include "lj_meta.h"
#include "lj_state.h"
#include "lj_frame.h"
#if LJ_HASFFI
#include "lj_ctype.h"
#include "lj_cdata.h"
#endif
#include "lj_trace.h"
#include "lj_dispatch.h"
#include "lj_vm.h"
#include "lj_vmevent.h"
#ifdef STARVEJIT
#include "sj_profiler.h"
#endif
#if defined(SJ_USE_SLAB) && LJ_TARGET_LINUX
#include <stdlib.h>
#include <sys/mman.h>
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
#define SJ_SLAB_RESERVE_BLK    65536u
#define SJ_SLAB_RESERVE_SUPER  (32u * 1024u * 1024u)
#define SJ_SLAB_RESERVE_REFILL (4u * 1024u * 1024u)
#define SJ_SLAB_RESERVE_MAXREQ (128u * 1024u * 1024u)
#define SJ_SLAB_HUGE_ALIGN     (2u * 1024u * 1024u)
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#define SJ_SLAB_CHUNK_RESERVE  0x80000000u
#else
#define SJ_SLAB_CHUNK_RESERVE  0u
#endif

#define GCSTEPSIZE	1024u
#define GCSWEEPMAX	40
#define GCSWEEPCOST	10
#define GCFINALIZECOST	100
#if defined(STARVEJIT) && LJ_HASJIT
#define GCTRMARKMAX	64u
#endif
#define GC_MINOR_MIN		(128u * 1024u)
#define GC_MINOR_MAX		(8u * 1024u * 1024u)
#define GC_MINOR_BACKOFF_MAX	(16u * 1024u * 1024u)

/* Macros to set GCobj colors and flags. */
#define white2gray(x)		((x)->gch.marked &= (uint8_t)~LJ_GC_WHITES)
#define gray2black(x)		((x)->gch.marked |= LJ_GC_BLACK)
#define isfinalized(u)		((u)->marked & LJ_GC_FINALIZED)

#ifdef SJ_VERIFIER
#include "sj_gc_verify.h"
#endif

/* -- Mark phase ---------------------------------------------------------- */

/* Mark a TValue (if needed). */
#define gc_marktv(g, tv) \
  { lj_assertG(!tvisgcv(tv) || (~itype(tv) == gcval(tv)->gch.gct), \
	       "TValue and GC type mismatch"); \
    if (tviswhite(tv)) gc_mark(g, gcV(tv)); }

/* Mark a GCobj (if needed). */
#define gc_markobj(g, o) \
  { if (iswhite(obj2gco(o))) gc_mark(g, obj2gco(o)); }

/* Mark a string object. */
#define gc_mark_str(s)		((s)->marked &= (uint8_t)~LJ_GC_WHITES)

/* Forward declaration for gc_mark_udata_children. */
static void gc_mark(global_State *g, GCobj *o);

/* Mark children of a userdata object. */
static void gc_mark_udata_children(global_State *g, GCudata *ud)
{
  GCtab *mt = tabref(ud->metatable);
  if (mt) gc_markobj(g, mt);
  gc_markobj(g, tabref(ud->env));
  if (LJ_HASBUFFER && ud->udtype == UDTYPE_BUFFER) {
    SBufExt *sbx = (SBufExt *)uddata(ud);
    if (sbufiscow(sbx) && gcref(sbx->cowref))
      gc_markobj(g, gcref(sbx->cowref));
    if (gcref(sbx->dict_str))
      gc_markobj(g, gcref(sbx->dict_str));
    if (gcref(sbx->dict_mt))
      gc_markobj(g, gcref(sbx->dict_mt));
  }
}

/* Mark a white GCobj. */
static void gc_mark(global_State *g, GCobj *o)
{
  int gct = o->gch.gct;
  lj_assertG(iswhite(o), "mark of non-white object");
  lj_assertG(!isdead(g, o), "mark of dead object");
  white2gray(o);
  if (LJ_UNLIKELY(gct == ~LJ_TUDATA)) {
    gray2black(o);  /* Userdata are never gray. */
    gc_mark_udata_children(g, gco2ud(o));
  } else if (LJ_UNLIKELY(gct == ~LJ_TUPVAL)) {
    GCupval *uv = gco2uv(o);
    gc_marktv(g, uvval(uv));
    if (uv->closed)
      gray2black(o);  /* Closed upvalues are never gray. */
  } else if (gct != ~LJ_TSTR && gct != ~LJ_TCDATA) {
    lj_assertG(gct == ~LJ_TFUNC || gct == ~LJ_TTAB ||
	       gct == ~LJ_TTHREAD || gct == ~LJ_TPROTO || gct == ~LJ_TTRACE,
	       "bad GC type %d", gct);
    setgcrefr(o->gch.gclist, g->gc.gray);
    setgcref(g->gc.gray, o);
  }
}

/* Mark GC roots. */
static void gc_mark_gcroot(global_State *g)
{
  ptrdiff_t i;
  for (i = 0; i < GCROOT_MAX; i++)
    if (gcref(g->gcroot[i]) != NULL)
      gc_markobj(g, gcref(g->gcroot[i]));
#ifdef STARVEJIT
  if (LJ_UNLIKELY(g->sj_ccall_poly_flag)) {
    uint32_t j, n = g->sj_ccall_poly_nwant;
    TValue *src = (n <= SJ_CCALL_MAXRES) ? g->sj_ccall_poly : g->sj_ccall_poly_ext;
    if (src) {
      for (j = 0; j < n; j++)
        gc_marktv(g, &src[j]);
    }
  }
#if LJ_GC64
  if (LJ_UNLIKELY(g->sj_tpl_active_probes && g->sj_tpl_probes)) {
    uint32_t pi;
    for (pi = 0; pi < SJ_PROTO_TPL_MAX_PROBES; pi++) {
      SJTplProbe *pr = &g->sj_tpl_probes[pi];
      if (pr->tab) {
        uint32_t j;
        gc_markobj(g, pr->tab);
        for (j = 0; j < pr->k1_cnt; j++)
          gc_markobj(g, pr->k1[j]);
      }
    }
  }
  if (g->sj_tpl_pool) {
    uint32_t j, n = g->sj_tpl_count;
    for (j = 0; j < n; j++) {
      if (g->sj_tpl_pool[j].gc_tpl)
        gc_markobj(g, g->sj_tpl_pool[j].gc_tpl);
    }
  }
  {
    GG_State *GG = G2GG(g);
    if (GG->sj_shapes) {
      uint32_t j, n = GG->sj_shape_count;
      for (j = 1u; j <= n; j++) {
        SJShape *sh = GG->sj_shapes[j];
        uint32_t k;
        if (!sh) continue;
        for (k = 0; k < sh->nkeys; k++)
          gc_mark_str(sh->keys[k]);
        for (k = 0; k < sh->trans_cap; k++) {
          if (sh->trans[k].key)
            gc_mark_str(sh->trans[k].key);
        }
      }
    }
  }
#endif
#if LJ_HASFFI
  if (ctype_ctsG(g) && ctype_ctsG(g)->miscmap)
    gc_markobj(g, ctype_ctsG(g)->miscmap);
#endif
#endif
}

/* Start a GC cycle and mark the root set. */
static void gc_mark_start(global_State *g)
{
  setgcrefnull(g->gc.gray);
  setgcrefnull(g->gc.grayagain);
  setgcrefnull(g->gc.weak);
  gc_markobj(g, mainthread(g));
  gc_markobj(g, tabref(mainthread(g)->env));
  gc_markobj(g, vmthread(g));
  gc_marktv(g, &g->registrytv);
  gc_mark_gcroot(g);
#if defined(STARVEJIT) && LJ_HASJIT
  g->gc.genflags |= LJ_GC_GEN_DEFERTRACE;
  g->gcgen.trmark_idx = 1;
  g->gcgen.trmark_nsuspect = 0;
  g->gcgen.trmark_overflow = 0;
#endif
  g->gc.state = GCSpropagate;
}

/* Mark open upvalues. */
static void gc_mark_uv(global_State *g)
{
  GCupval *uv;
  for (uv = uvnext(&g->uvhead); uv != &g->uvhead; uv = uvnext(uv)) {
    lj_assertG(uvprev(uvnext(uv)) == uv && uvnext(uvprev(uv)) == uv,
	       "broken upvalue chain");
    if (isgray(obj2gco(uv)))
      gc_marktv(g, uvval(uv));
  }
}

/* Pass 1 of mmudata marking: mark children of freshly-separated white udata
** while keeping the udata itself white, so gc_propagate_gray detects any
** cross-reference from another mmudata object's env/metatable/closures. */
static void gc_mark_mmudata_pre(global_State *g)
{
  GCobj *root = gcref(g->gc.mmudata);
  GCobj *u = root;
  if (u) {
    do {
      u = gcnext(u);
      if (u->gch.gct == ~LJ_TUDATA && iswhite(u) && !isdead(g, u)) {
	gc_mark_udata_children(g, gco2ud(u));
      } else {
	if (u->gch.gct == ~LJ_TUDATA)
	  u->gch.marked |= LJ_GC_NOIMMFREE;
	makewhite(g, u);  /* Could be from previous GC. */
	gc_mark(g, u);
      }
    } while (u != root);
  }
}

/* Pass 2 of mmudata marking (after gc_propagate_gray): any udata that turned
** non-white during propagation is reachable from another mmudata object and
** must NOT be immediately freed; remaining white udata are isolated. */
static void gc_mark_mmudata_post(global_State *g)
{
  GCobj *root = gcref(g->gc.mmudata);
  GCobj *u = root;
  if (u) {
    do {
      u = gcnext(u);
      if (u->gch.gct == ~LJ_TUDATA) {
	if (!iswhite(u)) {
	  u->gch.marked |= LJ_GC_NOIMMFREE;
	} else {
	  white2gray(u);
	  gray2black(u);
	}
      }
    } while (u != root);
  }
}

/* Separate userdata objects to be finalized to mmudata list (up to stop). */
static size_t gc_separateudata_range(global_State *g, int all, GCobj *stop)
{
  size_t m = 0;
  GCRef *p = &mainthread(g)->nextgc;
  GCobj *o;
  while ((o = gcref(*p)) != stop) {
    if (!(iswhite(o) || all) || isfinalized(gco2ud(o))) {
      p = &o->gch.nextgc;  /* Nothing to do. */
    } else if (!lj_meta_fastg(g, tabref(gco2ud(o)->metatable), MM_gc)) {
      markfinalized(o);  /* Done, as there's no __gc metamethod. */
      p = &o->gch.nextgc;
    } else {  /* Otherwise move userdata to be finalized to mmudata list. */
      m += sizeudata(gco2ud(o));
      markfinalized(o);
      if (all)  /* Shutdown: live peers may reference each other; never immfree. */
	o->gch.marked |= LJ_GC_NOIMMFREE;
      *p = o->gch.nextgc;
      if (gcref(g->gc.mmudata)) {  /* Link to end of mmudata list. */
	GCobj *root = gcref(g->gc.mmudata);
	setgcrefr(o->gch.nextgc, root->gch.nextgc);
	setgcref(root->gch.nextgc, o);
	setgcref(g->gc.mmudata, o);
      } else {  /* Create circular list. */
	setgcref(o->gch.nextgc, o);
	setgcref(g->gc.mmudata, o);
      }
    }
  }
  return m;
}

/* Incremental userdata separation step (during GCSseparate). */
static void gc_separateudata_step(global_State *g, uint32_t lim)
{
  GCRef *p = mref(g->gcgen.sep_p, GCRef);
  GCobj *o;
  while ((o = gcref(*p)) != NULL && lim-- > 0) {
    if (!iswhite(o) || isfinalized(gco2ud(o))) {
      p = &o->gch.nextgc;  /* Live or already finalized. */
    } else if (!lj_meta_fastg(g, tabref(gco2ud(o)->metatable), MM_gc)) {
      markfinalized(o);  /* Dead without __gc metamethod. */
      p = &o->gch.nextgc;
    } else {  /* Move dead __gc userdata to mmudata circular list. */
      g->gcgen.sep_udsize += sizeudata(gco2ud(o));
      markfinalized(o);
      *p = o->gch.nextgc;
      if (o == gcref(g->gcgen.sep_head))
	setgcrefr(g->gcgen.sep_head, o->gch.nextgc);
      if (gcref(g->gc.mmudata)) {
	GCobj *root = gcref(g->gc.mmudata);
	setgcrefr(o->gch.nextgc, root->gch.nextgc);
	setgcref(root->gch.nextgc, o);
	setgcref(g->gc.mmudata, o);
      } else {
	setgcref(o->gch.nextgc, o);
	setgcref(g->gc.mmudata, o);
      }
    }
  }
  setmref(g->gcgen.sep_p, p);
}

/* Separate userdata objects to be finalized to mmudata list. */
size_t lj_gc_separateudata(global_State *g, int all)
{
  return gc_separateudata_range(g, all, NULL);
}

/* -- Propagation phase --------------------------------------------------- */

/* Traverse a table. */
static int gc_traverse_tab(global_State *g, GCtab *t)
{
  int weak = 0;
  GCtab *mt = tabref(t->metatable);
  if (mt) {
    cTValue *mode;
    gc_markobj(g, mt);
    mode = lj_meta_fastg(g, mt, MM_mode);
    if (mode && tvisstr(mode)) {  /* Valid __mode field? */
      const char *modestr = strVdata(mode);
      int c;
      while ((c = *modestr++)) {
	if (c == 'k') weak |= LJ_GC_WEAKKEY;
	else if (c == 'v') weak |= LJ_GC_WEAKVAL;
      }
      if (weak) {  /* Weak tables are cleared in the atomic phase. */
#if LJ_HASFFI
	if (gcref(g->gcroot[GCROOT_FFI_FIN]) == obj2gco(t)) {
	  weak = (int)(~0u & ~LJ_GC_WEAKVAL);
	} else
#endif
	{
	  t->marked = (uint8_t)((t->marked & ~LJ_GC_WEAK) | weak);
	  setgcrefr(t->gclist, g->gc.weak);
	  setgcref(g->gc.weak, obj2gco(t));
	}
      }
    }
  }
  if (LJ_LIKELY(weak == 0)) {  /* Fast path: non-weak table pointer-stride scan. */
#if defined(STARVEJIT) && LJ_GC64
    if (sj_tab_is_shaped(t)) {
      SJShape *sh = sj_tab_shape(t);
      uint32_t nk = sh->nkeys;
      if (nk > 0) {
        TValue *tv = tvref(t->array);
        TValue *tvend = tv + nk;
        do {
          gc_marktv(g, tv);
        } while (++tv < tvend);
      }
      return 0;
    }
#endif
    MSize asize = t->asize;
    if (asize > 0) {
      TValue *tv = tvref(t->array);
      TValue *tvend = tv + asize;
      do {
	gc_marktv(g, tv);
      } while (++tv < tvend);
    }
    if (t->hmask > 0) {
      Node *n = noderef(t->node);
      Node *nend = n + t->hmask + 1;
      do {
	if (!tvisnil(&n->val)) {
	  lj_assertG(!tvisnil(&n->key), "mark of nil key in non-empty slot");
	  gc_marktv(g, &n->key);
	  gc_marktv(g, &n->val);
	}
      } while (++n < nend);
    }
    return 0;
  }
  if (weak == LJ_GC_WEAK)  /* Nothing to mark if both keys/values are weak. */
    return 1;
  if (!(weak & LJ_GC_WEAKVAL)) {  /* Mark array part. */
#if defined(STARVEJIT) && LJ_GC64
    if (sj_tab_is_shaped(t)) {
      SJShape *sh = sj_tab_shape(t);
      uint32_t nk = sh->nkeys;
      if (nk > 0) {
        TValue *tv = tvref(t->array);
        TValue *tvend = tv + nk;
        do {
          gc_marktv(g, tv);
        } while (++tv < tvend);
      }
      return weak;
    }
#endif
    MSize i, asize = t->asize;
    for (i = 0; i < asize; i++)
      gc_marktv(g, arrayslot(t, i));
  }
  if (t->hmask > 0) {  /* Mark hash part. */
    Node *node = noderef(t->node);
    MSize i, hmask = t->hmask;
    for (i = 0; i <= hmask; i++) {
      Node *n = &node[i];
      if (!tvisnil(&n->val)) {  /* Mark non-empty slot. */
	lj_assertG(!tvisnil(&n->key), "mark of nil key in non-empty slot");
	if (!(weak & LJ_GC_WEAKKEY)) gc_marktv(g, &n->key);
	if (!(weak & LJ_GC_WEAKVAL)) gc_marktv(g, &n->val);
      }
    }
  }
  return weak;
}

/* Traverse a function. */
static void gc_traverse_func(global_State *g, GCfunc *fn)
{
  gc_markobj(g, tabref(fn->c.env));
  if (isluafunc(fn)) {
    uint32_t i;
    lj_assertG(fn->l.nupvalues <= funcproto(fn)->sizeuv,
	       "function upvalues out of range");
    gc_markobj(g, funcproto(fn));
    for (i = 0; i < fn->l.nupvalues; i++)  /* Mark Lua function upvalues. */
      gc_markobj(g, &gcref(fn->l.uvptr[i])->uv);
  } else {
    uint32_t i;
    for (i = 0; i < fn->c.nupvalues; i++)  /* Mark C function upvalues. */
      gc_marktv(g, &fn->c.upvalue[i]);
  }
}

#if LJ_HASJIT
/* Mark a trace. */
static void gc_marktrace(global_State *g, TraceNo traceno)
{
  GCtrace *T = traceref(G2J(g), traceno);
  GCobj *o;
  lj_assertG(T != NULL, "dangling traceno %u", traceno);
  if (!T) return;
  o = obj2gco(T);
  lj_assertG(traceno != G2J(g)->cur.traceno, "active trace escaped");
  if (iswhite(o)) {
    white2gray(o);
    setgcrefr(o->gch.gclist, g->gc.gray);
    setgcref(g->gc.gray, o);
  }
}

/* Traverse a trace's own GC refs (IR_KGC, startpt, SJPIC anchors) without
** following link/nextroot/nextside chains. Used during incremental GCStrmark. */
#ifdef STARVEJIT
static void gc_traverse_trace_own(global_State *g, GCtrace *T)
{
  IRRef ref;
  SJPIC *pic;
  if (T->traceno == 0) return;
  for (ref = T->nk; ref < REF_TRUE; ref++) {
    IRIns *ir = &T->ir[ref];
    if (ir->o == IR_KGC)
      gc_markobj(g, ir_kgc(ir));
    if (irt_is64(ir->t) && ir->o != IR_KNULL)
      ref++;
  }
  gc_markobj(g, gcref(T->startpt));
  if (gcref(T->sj_pic_anchor))
    gc_markobj(g, gcref(T->sj_pic_anchor));
  for (pic = T->sj_pic; pic; pic = pic->next) {
    if (gcref(pic->first_anchor))
      gc_markobj(g, gcref(pic->first_anchor));
    if (pic->anchors && pic->bits) {
      uint32_t i, sz = 1u << pic->bits;
      for (i = 0; i < sz; i++) {
        if (gcref(pic->anchors[i]))
          gc_markobj(g, gcref(pic->anchors[i]));
      }
    }
  }
}

static void gc_trmark_add_suspect(global_State *g, TraceNo traceno)
{
  if (g->gcgen.trmark_overflow)
    return;
  if (g->gcgen.trmark_nsuspect >= g->gcgen.trmark_capsuspect) {
    MSize old_cap = g->gcgen.trmark_capsuspect;
    MSize new_cap = old_cap ? (old_cap << 1) : 64u;
    uint16_t *np = (uint16_t *)g->allocf(g->allocd, g->gcgen.trmark_suspect,
                                         (size_t)old_cap * sizeof(uint16_t),
                                         (size_t)new_cap * sizeof(uint16_t));
    if (LJ_UNLIKELY(!np)) {
      g->gcgen.trmark_overflow = 1;
      return;
    }
    g->gcgen.trmark_suspect = np;
    g->gcgen.trmark_capsuspect = new_cap;
  }
  g->gcgen.trmark_suspect[g->gcgen.trmark_nsuspect++] = (uint16_t)traceno;
}

/* Incremental budgeted trace mark/classification step (during GCStrmark). */
static size_t gc_trmark_step(global_State *g)
{
  jit_State *J = G2J(g);
  MSize i = g->gcgen.trmark_idx;
  MSize N = J->sizetrace;
  uint32_t lim = GCTRMARKMAX;
  size_t cost = 0;
  if (i < 1u) i = 1u;
  while (i < N && lim-- > 0) {
    GCtrace *T = traceref(J, i);
    if (T && T != &J->cur && iswhite(obj2gco(T))) {
      if (lj_trace_is_clean_live(g, T)) {
        GCobj *o = obj2gco(T);
        white2gray(o);
        gray2black(o);
        gc_traverse_trace_own(g, T);
        cost += 64u;
      } else {
        gc_trmark_add_suspect(g, (TraceNo)i);
        cost += 16u;
      }
    } else {
      cost += 8u;
    }
    i++;
  }
  g->gcgen.trmark_idx = i;
  if (i >= N && gcref(g->gc.gray) == NULL)
    g->gc.state = GCSatomic;
  return cost ? cost : GCSWEEPCOST;
}
#endif

/* Traverse a trace. */
static void gc_traverse_trace(global_State *g, GCtrace *T)
{
  IRRef ref;
  if (T->traceno == 0) return;
  for (ref = T->nk; ref < REF_TRUE; ref++) {
    IRIns *ir = &T->ir[ref];
    if (ir->o == IR_KGC)
      gc_markobj(g, ir_kgc(ir));
    if (irt_is64(ir->t) && ir->o != IR_KNULL)
      ref++;
  }
  if (T->link) gc_marktrace(g, T->link);
  if (T->nextroot) gc_marktrace(g, T->nextroot);
  if (T->nextside) gc_marktrace(g, T->nextside);
  gc_markobj(g, gcref(T->startpt));
#ifdef STARVEJIT
  if (gcref(T->sj_pic_anchor))
    gc_markobj(g, gcref(T->sj_pic_anchor));
  {
    SJPIC *pic;
    for (pic = T->sj_pic; pic; pic = pic->next) {
      if (gcref(pic->first_anchor))
        gc_markobj(g, gcref(pic->first_anchor));
      if (pic->anchors && pic->bits) {
        uint32_t i, sz = 1u << pic->bits;
        for (i = 0; i < sz; i++) {
          if (gcref(pic->anchors[i]))
            gc_markobj(g, gcref(pic->anchors[i]));
        }
      }
    }
  }
#endif
}

/* The current trace is a GC root while not anchored in the prototype (yet). */
#define gc_traverse_curtrace(g)	gc_traverse_trace(g, &G2J(g)->cur)
#else
#define gc_traverse_curtrace(g)	UNUSED(g)
#endif

/* Traverse a prototype. */
static void gc_traverse_proto(global_State *g, GCproto *pt)
{
  ptrdiff_t i;
  gc_mark_str(proto_chunkname(pt));
  for (i = -(ptrdiff_t)pt->sizekgc; i < 0; i++)  /* Mark collectable consts. */
    gc_markobj(g, proto_kgc(pt, i));
#ifdef STARVEJIT
  if (pt->kext) {
    MSize k;
    for (k = 0; k < pt->sizekext; k++)
      gc_marktv(g, &pt->kext[k]);
  }
#endif
#if LJ_HASJIT
#ifdef STARVEJIT
  if (pt->trace && !(g->gc.genflags & LJ_GC_GEN_DEFERTRACE))
    gc_marktrace(g, pt->trace);
#else
  if (pt->trace) gc_marktrace(g, pt->trace);
#endif
#endif
}

/* Traverse the frame structure of a stack. */
static MSize gc_traverse_frames(global_State *g, lua_State *th)
{
  TValue *frame, *top = th->top-1, *bot = tvref(th->stack);
  /* Note: extra vararg frame not skipped, marks function twice (harmless). */
  for (frame = th->base-1; frame > bot+LJ_FR2; frame = frame_prev(frame)) {
    GCfunc *fn = frame_func(frame);
    TValue *ftop = frame;
    if (isluafunc(fn)) ftop += funcproto(fn)->framesize;
    if (ftop > top) top = ftop;
    if (!LJ_FR2) gc_markobj(g, fn);  /* Need to mark hidden function (or L). */
  }
  top++;  /* Correct bias of -1 (frame == base-1). */
  if (top > tvref(th->maxstack)) top = tvref(th->maxstack);
  return (MSize)(top - bot);  /* Return minimum needed stack size. */
}

/* Traverse a thread object. */
static void gc_traverse_thread(global_State *g, lua_State *th)
{
  TValue *o, *top = th->top;
  for (o = tvref(th->stack)+1+LJ_FR2; o < top; o++)
    gc_marktv(g, o);
  if (g->gc.state == GCSatomic || g->gc.state == GCSatomic2) {
    top = tvref(th->stack) + th->stacksize;
    for (; o < top; o++)  /* Clear unmarked slots. */
      setnilV(o);
  }
  gc_markobj(g, tabref(th->env));
  lj_state_shrinkstack(th, gc_traverse_frames(g, th));
}

/* Propagate one gray object. Traverse it and turn it black. */
static size_t propagatemark(global_State *g)
{
  GCobj *o = gcref(g->gc.gray);
  int gct = o->gch.gct;
  lj_assertG(isgray(o), "propagation of non-gray object");
  gray2black(o);
  setgcrefr(g->gc.gray, o->gch.gclist);  /* Remove from gray list. */
  if (LJ_LIKELY(gct == ~LJ_TTAB)) {
    GCtab *t = gco2tab(o);
    if (gc_traverse_tab(g, t) > 0)
      black2gray(o);  /* Keep weak tables gray. */
#if defined(STARVEJIT) && LJ_GC64
    if (sj_tab_is_shaped(t))
      return sizeof(GCtab) + sizeof(TValue) * sj_tab_shape(t)->nkeys;
#endif
    return sizeof(GCtab) + sizeof(TValue) * t->asize +
			   (t->hmask ? sizeof(Node) * (t->hmask + 1) : 0);
  } else if (LJ_LIKELY(gct == ~LJ_TFUNC)) {
    GCfunc *fn = gco2func(o);
    gc_traverse_func(g, fn);
    return isluafunc(fn) ? sizeLfunc((MSize)fn->l.nupvalues) :
			   sizeCfunc((MSize)fn->c.nupvalues);
  } else if (LJ_LIKELY(gct == ~LJ_TPROTO)) {
    GCproto *pt = gco2pt(o);
    gc_traverse_proto(g, pt);
    return pt->sizept;
  } else if (LJ_LIKELY(gct == ~LJ_TTHREAD)) {
    lua_State *th = gco2th(o);
    setgcrefr(th->gclist, g->gc.grayagain);
    setgcref(g->gc.grayagain, o);
    black2gray(o);  /* Threads are never black. */
    gc_traverse_thread(g, th);
    return sizeof(lua_State) + sizeof(TValue) * th->stacksize;
  } else {
#if LJ_HASJIT
    GCtrace *T = gco2trace(o);
    gc_traverse_trace(g, T);
    return ((sizeof(GCtrace)+7)&~7) + (T->nins-T->nk)*sizeof(IRIns) +
	   T->nsnap*sizeof(SnapShot) + T->nsnapmap*sizeof(SnapEntry)
#ifdef STARVEJIT
	   + T->sj_tc_ovf_len*sizeof(SJSnapTcOvf)
#endif
	   ;
#else
    lj_assertG(0, "bad GC type %d", gct);
    return 0;
#endif
  }
}

/* Propagate all gray objects. */
static size_t gc_propagate_gray(global_State *g)
{
  size_t m = 0;
  while (gcref(g->gc.gray) != NULL)
    m += propagatemark(g);
  return m;
}

/* -- Sweep phase --------------------------------------------------------- */

/* Type of GC free functions. */
typedef void (LJ_FASTCALL *GCFreeFunc)(global_State *g, GCobj *o);

/* GC free functions for LJ_TSTR .. LJ_TUDATA. ORDER LJ_T */
static const GCFreeFunc gc_freefunc[] = {
  (GCFreeFunc)lj_str_free,
  (GCFreeFunc)lj_func_freeuv,
  (GCFreeFunc)lj_state_free,
  (GCFreeFunc)lj_func_freeproto,
  (GCFreeFunc)lj_func_free,
#if LJ_HASJIT
  (GCFreeFunc)lj_trace_free,
#else
  (GCFreeFunc)0,
#endif
#if LJ_HASFFI
  (GCFreeFunc)lj_cdata_free,
#else
  (GCFreeFunc)0,
#endif
  (GCFreeFunc)lj_tab_free,
  (GCFreeFunc)lj_udata_free
};

/* Full sweep of a GC list. */
#define gc_fullsweep(g, p)	gc_sweep(g, (p), ~(uint32_t)0)

/* Partial sweep of a GC list. */
static GCRef *gc_sweep(global_State *g, GCRef *p, uint32_t lim)
{
  /* Mask with other white and LJ_GC_FIXED. Or LJ_GC_SFIXED on shutdown. */
  int ow = otherwhite(g);
  int sweep2gen = (g->gc.genflags & LJ_GC_GEN_SWEEP2GEN);
  GCobj *o;
  while ((o = gcref(*p)) != NULL && lim-- > 0) {
    if (o->gch.gct == ~LJ_TTHREAD)  /* Need to sweep open upvalues, too. */
      gc_fullsweep(g, &gco2th(o)->openupval);
    if (((o->gch.marked ^ LJ_GC_WHITES) & ow)) {  /* Black or current white? */
      lj_assertG(!isdead(g, o) || (o->gch.marked & LJ_GC_FIXED),
		 "sweep of undead object");
      if (sweep2gen) {
	if (o->gch.gct == ~LJ_TCDATA && isgray(o))
	  gray2black(o);  /* Promote surviving cdata to old. */
      } else {
	makewhite(g, o);  /* Value is alive, change to the current white. */
      }
      if (o->gch.gct == ~LJ_TUDATA && !isfinalized(gco2ud(o)))
	o->gch.marked &= (uint8_t)~LJ_GC_NOIMMFREE;
      p = &o->gch.nextgc;
    } else {  /* Otherwise value is dead, free it. */
      lj_assertG(isdead(g, o) || ow == LJ_GC_SFIXED,
		 "sweep of unlive object");
      setgcrefr(*p, o->gch.nextgc);
      if (o == gcref(g->gc.root))
	setgcrefr(g->gc.root, o->gch.nextgc);  /* Adjust list anchor. */
      if (sweep2gen) {
	if (o == gcref(g->gcgen.oldroot))
	  setgcrefr(g->gcgen.oldroot, o->gch.nextgc);
	if (o == gcref(g->gcgen.oldudata))
	  setgcrefr(g->gcgen.oldudata, o->gch.nextgc);
      }
      if (LJ_LIKELY(o->gch.gct == ~LJ_TTAB))
	lj_tab_free(g, gco2tab(o));
      else
	gc_freefunc[o->gch.gct - ~LJ_TSTR](g, o);
    }
  }
  return p;
}

/* Sweep one string interning table chain. Preserves hashalg bit. */
static void gc_sweepstr(global_State *g, GCRef *chain)
{
  /* Mask with other white and LJ_GC_FIXED. Or LJ_GC_SFIXED on shutdown. */
  int ow = otherwhite(g);
  int sweep2gen = (g->gc.genflags & LJ_GC_GEN_SWEEP2GEN);
  uintptr_t u = gcrefu(*chain);
  GCRef q;
  GCRef *p = &q;
  GCobj *o;
  setgcrefp(q, (u & ~(uintptr_t)1));
  while ((o = gcref(*p)) != NULL) {
    if (((o->gch.marked ^ LJ_GC_WHITES) & ow)) {  /* Black or current white? */
      lj_assertG(!isdead(g, o) || (o->gch.marked & LJ_GC_FIXED),
		 "sweep of undead string");
      if (sweep2gen) {
	if (!iswhite(o)) {
	  gray2black(o);  /* Promote surviving old string. */
	} else if (o->gch.marked & LJ_GC_FIXED) {
	  white2gray(o);
	  gray2black(o);
	}
	/* Newly allocated curwhite strings stay curwhite (young). */
      } else {
	makewhite(g, o);  /* String is alive, change to the current white. */
      }
      p = &o->gch.nextgc;
    } else {  /* Otherwise string is dead, free it. */
      lj_assertG(isdead(g, o) || ow == LJ_GC_SFIXED,
		 "sweep of unlive string");
      setgcrefr(*p, o->gch.nextgc);
      lj_str_free(g, gco2str(o));
    }
  }
  setgcrefp(*chain, (gcrefu(q) | (u & 1)));
}

/* -- Minor (generational) sweep helpers ---------------------------------- */

#ifdef STARVEJIT
static size_t sj_gc_obj_size(GCobj *o)
{
  int gct = o->gch.gct;
  if (gct == ~LJ_TTAB) {
    GCtab *t = gco2tab(o);
#if LJ_GC64
    if (t->colo & SJ_TAB_COLO_SHAPE) {
      size_t sz = sizetabcoloshape((uint32_t)t->colo & 0x1fu);
      if (sj_tab_is_shaped(t)) {
        if (t->colo < 0)
          sz += (size_t)sj_shape_caps[sj_tab_shape_capcls(t)] * sizeof(TValue);
      } else {
        if (t->asize > 0)
          sz += (size_t)t->asize * sizeof(TValue);
        if (t->hmask > 0)
          sz += (size_t)(t->hmask + 1u) * sizeof(Node);
      }
      return sz;
    }
    if (sj_tab_is_shaped(t)) {
      return sizeof(GCtab) +
             (size_t)sj_shape_caps[sj_tab_shape_capcls(t)] * sizeof(TValue);
    }
    if (t->colo & SJ_TAB_COLO_HASH) {
      size_t sz = sizetabcolohash((uint32_t)t->colo & 0x3fu);
      if (t->asize > 0)
        sz += (size_t)t->asize * sizeof(TValue);
      if (t->hmask > 0 && t->colo < 0)
        sz += (size_t)(t->hmask + 1u) * sizeof(Node);
      return sz;
    }
#endif
    size_t sz = (LJ_MAX_COLOSIZE != 0 && t->colo)
                  ? sizetabcolo((uint32_t)t->colo & 0x7fu) : sizeof(GCtab);
    if (t->asize > 0 && (LJ_MAX_COLOSIZE == 0 || t->colo <= 0))
      sz += (size_t)t->asize * sizeof(TValue);
    if (t->hmask > 0)
      sz += (size_t)(t->hmask + 1u) * sizeof(Node);
    return sz;
  } else if (gct == ~LJ_TFUNC) {
    GCfunc *fn = gco2func(o);
    return isluafunc(fn) ? sizeLfunc((MSize)fn->l.nupvalues)
                         : sizeCfunc((MSize)fn->c.nupvalues);
  } else if (gct == ~LJ_TSTR) {
    return lj_str_size(gco2str(o)->len);
  } else if (gct == ~LJ_TUDATA) {
    return sizeudata(gco2ud(o));
  } else if (gct == ~LJ_TUPVAL) {
    return sizeof(GCupval);
  } else if (gct == ~LJ_TTHREAD) {
    lua_State *th = gco2th(o);
    return sizeof(lua_State) + (size_t)th->stacksize * sizeof(TValue);
  } else if (gct == ~LJ_TPROTO) {
    GCproto *pt = gco2pt(o);
    size_t sz = pt->sizept;
    if (pt->kext) sz += (size_t)pt->sizekext * sizeof(TValue);
    if (pt->sj_luac51) sz += pt->sj_luac51->bytes / pt->sj_luac51->refs;
    return sz;
  }
#if LJ_HASJIT
  else if (gct == ~LJ_TTRACE) {
    GCtrace *T = gco2trace(o);
    return ((sizeof(GCtrace) + 7u) & ~(size_t)7u) +
           (size_t)(T->nins - T->nk) * sizeof(IRIns) +
           (size_t)T->nsnap * sizeof(SnapShot) +
           (size_t)T->nsnapmap * sizeof(SnapEntry) +
           (size_t)T->sj_tc_ovf_len * sizeof(SJSnapTcOvf);
  }
#endif
#if LJ_HASFFI
  else if (gct == ~LJ_TCDATA) {
    return sizeof(GCcdata);
  }
#endif
  return 0;
}
#endif

/* Sweep open upvalues of a thread during minor GC. */
static void gc_minor_sweep_uv(global_State *g, GCRef *p
#ifdef STARVEJIT
                              , SJProfMinorGCStats *pstats
#endif
                              )
{
  GCobj *o;
  while ((o = gcref(*p)) != NULL) {
    lj_assertG(o->gch.gct == ~LJ_TUPVAL && !gco2uv(o)->closed,
	       "bad open upvalue in minor sweep");
    if (iswhite(o)) {
      setgcrefr(*p, o->gch.nextgc);
      lj_func_freeuv(g, gco2uv(o));
#ifdef STARVEJIT
      if (LJ_UNLIKELY(pstats != NULL)) {
	pstats->nursery_scanned++;
	pstats->freed_objs++;
	pstats->freed_bytes += sizeof(GCupval);
      }
#endif
    } else {
      lj_assertG(isgray(o), "open upvalue turned black");
      p = &o->gch.nextgc;
    }
  }
}

/* Sweep young objects in a GC list up to the old-gen boundary sentinel. */
static void gc_minor_sweep(global_State *g, GCRef *p, GCobj *stop
#ifdef STARVEJIT
                           , SJProfMinorGCStats *pstats
#endif
                           )
{
  GCobj *o;
  while ((o = gcref(*p)) != stop) {
    if (iswhite(o) && !(o->gch.marked & LJ_GC_FIXED)) {
      if (o->gch.gct == ~LJ_TTHREAD)
	gc_minor_sweep_uv(g, &gco2th(o)->openupval
#ifdef STARVEJIT
			  , pstats
#endif
			  );
      setgcrefr(*p, o->gch.nextgc);
      if (o == gcref(g->gc.root))
	setgcrefr(g->gc.root, o->gch.nextgc);
#ifdef STARVEJIT
      if (LJ_UNLIKELY(pstats != NULL)) {
	GCSize before = g->gc.total;
	if (LJ_LIKELY(o->gch.gct == ~LJ_TTAB))
	  lj_tab_free(g, gco2tab(o));
	else
	  gc_freefunc[o->gch.gct - ~LJ_TSTR](g, o);
	pstats->nursery_scanned++;
	pstats->freed_objs++;
	if (before > g->gc.total)
	  pstats->freed_bytes += (uint64_t)(before - g->gc.total);
      } else
#endif
      {
	if (LJ_LIKELY(o->gch.gct == ~LJ_TTAB))
	  lj_tab_free(g, gco2tab(o));
	else
	  gc_freefunc[o->gch.gct - ~LJ_TSTR](g, o);
      }
    } else {
      if (o->gch.gct == ~LJ_TCDATA) {
	white2gray(o);
	gray2black(o);
      } else if (o->gch.marked & LJ_GC_FIXED) {
	white2gray(o);
	if (o->gch.gct != ~LJ_TTHREAD) gray2black(o);
      }
      lj_assertG(isblack(o) ||
		 (o->gch.gct == ~LJ_TTHREAD && isgray(o)) ||
		 (o->gch.gct == ~LJ_TTAB && isgray(o) &&
		  (o->gch.marked & LJ_GC_WEAK)),
		 "bad color on surviving young object");
#ifdef STARVEJIT
      if (LJ_UNLIKELY(pstats != NULL)) {
	pstats->nursery_scanned++;
	pstats->promoted_objs++;
	pstats->promoted_bytes += (uint64_t)sj_gc_obj_size(o);
      }
#endif
      p = &o->gch.nextgc;
    }
  }
}

/* Sweep one dirty string hash chain during minor GC. */
static void gc_minor_sweepstr(global_State *g, GCRef *chain
#ifdef STARVEJIT
                              , SJProfMinorGCStats *pstats
#endif
                              )
{
  uintptr_t u = gcrefu(*chain);
  GCRef q;
  GCRef *p = &q;
  GCobj *o;
  setgcrefp(q, (u & ~(uintptr_t)1));
  while ((o = gcref(*p)) != NULL) {
    if (iswhite(o) && !(o->gch.marked & LJ_GC_FIXED)) {
#ifdef STARVEJIT
      size_t ssz = LJ_UNLIKELY(pstats != NULL) ? lj_str_size(gco2str(o)->len) : 0;
#endif
      setgcrefr(*p, o->gch.nextgc);
      lj_str_free(g, gco2str(o));
#ifdef STARVEJIT
      if (LJ_UNLIKELY(pstats != NULL)) {
	pstats->nursery_scanned++;
	pstats->freed_objs++;
	pstats->freed_bytes += (uint64_t)ssz;
      }
#endif
    } else {
      if (!isblack(o)) {
	white2gray(o);
	gray2black(o);
#ifdef STARVEJIT
	if (LJ_UNLIKELY(pstats != NULL)) {
	  pstats->nursery_scanned++;
	  pstats->promoted_objs++;
	  pstats->promoted_bytes += (uint64_t)lj_str_size(gco2str(o)->len);
	}
#endif
      }
      p = &o->gch.nextgc;
    }
  }
  setgcrefp(*chain, (gcrefu(q) | (u & 1)));
}

/* Sweep only string hash buckets touched since the last GC. */
static void gc_minor_sweepstr_all(global_State *g
#ifdef STARVEJIT
                                  , SJProfMinorGCStats *pstats
#endif
                                  )
{
  if (g->gcgen.strdirty && g->str.mask != ~(MSize)0) {
    MSize w, nwords = (g->str.mask >> 5) + 1;
    uint32_t *dirty = g->gcgen.strdirty;
    GCRef *tab = g->str.tab;
    for (w = 0; w < nwords; w++) {
      uint32_t bits = dirty[w];
      if (bits) {
	dirty[w] = 0;
	do {
	  uint32_t b = lj_ffs(bits);
	  bits &= bits - 1;
#ifdef STARVEJIT
	  if (LJ_UNLIKELY(pstats != NULL))
	    pstats->str_dirty_buckets++;
	  gc_minor_sweepstr(g, &tab[(w << 5) + b], pstats);
#else
	  gc_minor_sweepstr(g, &tab[(w << 5) + b]);
#endif
	} while (bits);
      }
    }
  }
}

/* Check whether we can clear a key or a value slot from a table. */
static int gc_mayclear(cTValue *o, int val)
{
  if (tvisgcv(o)) {  /* Only collectable objects can be weak references. */
    if (tvisstr(o)) {  /* But strings cannot be used as weak references. */
      gc_mark_str(strV(o));  /* And need to be marked. */
      return 0;
    }
    if (iswhite(gcV(o)))
      return 1;  /* Object is about to be collected. */
    if (tvisudata(o) && val && isfinalized(udataV(o)))
      return 1;  /* Finalized userdata is dropped only from values. */
  }
  return 0;  /* Cannot clear. */
}

/* Pre-separation weak table cleanup (runs in atomic1 before mutator resumes
** for GCSseparate). Clears dead weak values and dead non-__gc weak keys so
** mutator cannot resurrect dead white objects out of weak tables mid-GCSseparate.
** Dead unfinalized __gc userdata keys in weak-key tables are kept (per Lua 5.1)
** and tagged LJ_GC_NOIMMFREE. */
static void gc_clearweak_presep(global_State *g, GCobj *o)
{
  while (o) {
    GCtab *t = gco2tab(o);
    lj_assertG((t->marked & LJ_GC_WEAK), "clear of non-weak table");
    if ((t->marked & LJ_GC_WEAKVAL)) {
      MSize i, asize = t->asize;
      for (i = 0; i < asize; i++) {
	TValue *tv = arrayslot(t, i);
	if (gc_mayclear(tv, 1))
	  setnilV(tv);
      }
#if defined(STARVEJIT) && LJ_GC64
      if (sj_tab_is_shaped(t)) {
        SJShape *sh = sj_tab_shape(t);
        TValue *slots = tvref(t->array);
        MSize nk = sh->nkeys;
        for (i = 0; i < nk; i++) {
          if (gc_mayclear(&slots[i], 1))
            setnilV(&slots[i]);
        }
      }
#endif
    }
    if (t->hmask > 0) {
      Node *node = noderef(t->node);
      MSize i, hmask = t->hmask;
      for (i = 0; i <= hmask; i++) {
	Node *n = &node[i];
	if (tvisnil(&n->val)) continue;
	if ((t->marked & LJ_GC_WEAKVAL) && gc_mayclear(&n->val, 1)) {
	  setnilV(&n->val);
	  continue;
	}
	if ((t->marked & LJ_GC_WEAKKEY) && tvisgcv(&n->key)) {
	  if (tvisstr(&n->key)) {
	    gc_mark_str(strV(&n->key));
	  } else if (iswhite(gcV(&n->key))) {
	    if (tvisudata(&n->key) && !isfinalized(udataV(&n->key)) &&
		lj_meta_fastg(g, tabref(udataV(&n->key)->metatable), MM_gc)) {
	      udataV(&n->key)->marked |= LJ_GC_NOIMMFREE;
	    } else {
	      setnilV(&n->val);
	    }
	  }
	}
      }
    }
    o = gcref(t->gclist);
  }
}

/* Clear collected entries from weak tables. */
static void gc_clearweak(global_State *g, GCobj *o)
{
  UNUSED(g);
  while (o) {
    GCtab *t = gco2tab(o);
    lj_assertG((t->marked & LJ_GC_WEAK), "clear of non-weak table");
    if ((t->marked & LJ_GC_WEAKVAL)) {
      MSize i, asize = t->asize;
      for (i = 0; i < asize; i++) {
	/* Clear array slot when value is about to be collected. */
	TValue *tv = arrayslot(t, i);
	if (gc_mayclear(tv, 1))
	  setnilV(tv);
      }
#if defined(STARVEJIT) && LJ_GC64
      if (sj_tab_is_shaped(t)) {
        SJShape *sh = sj_tab_shape(t);
        TValue *slots = tvref(t->array);
        MSize nk = sh->nkeys;
        for (i = 0; i < nk; i++) {
          if (gc_mayclear(&slots[i], 1))
            setnilV(&slots[i]);
        }
      }
#endif
    }
    if (t->hmask > 0) {
      Node *node = noderef(t->node);
      MSize i, hmask = t->hmask;
      for (i = 0; i <= hmask; i++) {
	Node *n = &node[i];
	/* Clear hash slot when key or value is about to be collected. */
	if (!tvisnil(&n->val)) {
	  if (gc_mayclear(&n->key, 0) || gc_mayclear(&n->val, 1)) {
	    setnilV(&n->val);
	  } else if ((t->marked & LJ_GC_WEAKKEY) && tvisudata(&n->key) &&
		     isfinalized(udataV(&n->key))) {
	    udataV(&n->key)->marked |= LJ_GC_NOIMMFREE;
	  }
	}
      }
    }
    o = gcref(t->gclist);
  }
}

/* Call a userdata or cdata finalizer. Returns lj_vm_pcall error code. */
static int gc_call_finalizer(global_State *g, lua_State *L,
			     cTValue *mo, GCobj *o)
{
  /* Save and restore lots of state around the __gc callback. */
  uint8_t oldh = hook_save(g);
  GCSize oldt = g->gc.threshold;
  int errcode;
  lua_State *VL = vmthread(g);
  TValue *top;
  lj_trace_abort(g);
  hook_entergc(g);  /* Disable hooks and new traces during __gc. */
  if (LJ_HASPROFILE && (oldh & HOOK_PROFILE)) lj_dispatch_update(g, 0);
  g->gc.threshold = LJ_MAX_MEM;  /* Prevent GC steps. */
  top = VL->top;
  copyTV(VL, top++, mo);
  if (LJ_FR2) setnilV(top++);
  setgcV(VL, top, o, ~o->gch.gct);
  VL->top = top+1;
  errcode = lj_vm_pcall(VL, top, 1+0, -1);  /* Stack: |mo|o| -> | */
  setgcref(g->cur_L, obj2gco(L));
  hook_restore(g, oldh);
  if (LJ_HASPROFILE && (oldh & HOOK_PROFILE)) lj_dispatch_update(g, 0);
  g->gc.threshold = oldt;  /* Restore GC threshold. */
  if (errcode) {
    TValue tmp;
    copyTV(VL, &tmp, VL->top-1);
    VL->top--;
    lj_vmevent_send(g, ERRFIN,
      copyTV(V, V->top++, &tmp);
    );
  }
  return errcode;
}

/* Finalize one userdata or cdata object from the mmudata list. */
static void gc_finalize(lua_State *L)
{
  global_State *g = G(L);
  GCobj *o = gcnext(gcref(g->gc.mmudata));
  cTValue *mo;
  lj_assertG(tvref(g->jit_base) == NULL, "finalizer called on trace");
  /* Unchain from list of userdata to be finalized. */
  if (o == gcref(g->gc.mmudata))
    setgcrefnull(g->gc.mmudata);
  else
    setgcrefr(gcref(g->gc.mmudata)->gch.nextgc, o->gch.nextgc);
#if LJ_HASFFI
  if (o->gch.gct == ~LJ_TCDATA) {
    TValue tmp, *tv;
    /* Add cdata back to the GC list and make it white. */
    setgcrefr(o->gch.nextgc, g->gc.root);
    setgcref(g->gc.root, o);
    g->gcgen.young_objs++;
    makewhite(g, o);
    o->gch.marked &= (uint8_t)~LJ_GC_CDATA_FIN;
    /* Resolve finalizer. */
    setcdataV(L, &tmp, gco2cd(o));
    tv = lj_tab_set(L, tabref(g->gcroot[GCROOT_FFI_FIN]), &tmp);
    if (!tvisnil(tv)) {
      copyTV(L, &tmp, tv);
      setnilV(tv);  /* Clear entry in finalizer table. */
      gc_call_finalizer(g, L, &tmp, o);
    }
    return;
  }
#endif
  /* Add userdata back to the main userdata list and make it white. */
  setgcrefr(o->gch.nextgc, mainthread(g)->nextgc);
  setgcref(mainthread(g)->nextgc, o);
  g->gcgen.young_objs++;
  makewhite(g, o);
  /* Resolve the __gc metamethod. */
  mo = lj_meta_fastg(g, tabref(gco2ud(o)->metatable), MM_gc);
  if (mo) {
    int try_immfree = (tvisfunc(mo) && iscfunc(funcV(mo)) &&
		       !(o->gch.marked & LJ_GC_NOIMMFREE) &&
		       !g->gcgen.in_finalizer &&
		       g->gc.state == GCSfinalize);
    int errcode;
    if (try_immfree) {
      g->gcgen.in_finalizer = 1;
      g->gcgen.fin_dirty = 0;
    }
    errcode = gc_call_finalizer(g, L, mo, o);
    if (try_immfree) {
      int dirty = g->gcgen.fin_dirty;
      g->gcgen.in_finalizer = 0;
      if (errcode == 0 && !dirty &&
	  gcref(mainthread(g)->nextgc) == o) {
	/* Pure non-mutating C finalizer on isolated userdata: free now! */
	setgcrefr(mainthread(g)->nextgc, o->gch.nextgc);
	if (gcref(g->gcgen.oldudata) == o)
	  setgcrefr(g->gcgen.oldudata, o->gch.nextgc);
	if (g->gcgen.young_objs > 0) g->gcgen.young_objs--;
	lj_udata_free(g, gco2ud(o));
      }
    }
  } else if (!(o->gch.marked & LJ_GC_NOIMMFREE) &&
	     g->gc.state == GCSfinalize &&
	     gcref(mainthread(g)->nextgc) == o) {
    setgcrefr(mainthread(g)->nextgc, o->gch.nextgc);
    if (gcref(g->gcgen.oldudata) == o)
      setgcrefr(g->gcgen.oldudata, o->gch.nextgc);
    if (g->gcgen.young_objs > 0) g->gcgen.young_objs--;
    lj_udata_free(g, gco2ud(o));
  }
}

/* Finalize all userdata objects from mmudata list. */
void lj_gc_finalize_udata(lua_State *L)
{
  while (gcref(G(L)->gc.mmudata) != NULL)
    gc_finalize(L);
}

#if LJ_HASFFI
/* Finalize all cdata objects from finalizer table. */
void lj_gc_finalize_cdata(lua_State *L)
{
  global_State *g = G(L);
  GCtab *t = tabref(g->gcroot[GCROOT_FFI_FIN]);
  Node *node = noderef(t->node);
  ptrdiff_t i;
  setgcrefnull(t->metatable);  /* Mark finalizer table as disabled. */
  for (i = (ptrdiff_t)t->hmask; i >= 0; i--)
    if (!tvisnil(&node[i].val) && tviscdata(&node[i].key)) {
      GCobj *o = gcV(&node[i].key);
      TValue tmp;
      makewhite(g, o);
      o->gch.marked &= (uint8_t)~LJ_GC_CDATA_FIN;
      copyTV(L, &tmp, &node[i].val);
      setnilV(&node[i].val);
      gc_call_finalizer(g, L, &tmp, o);
    }
}
#endif

/* Free all remaining GC objects. */
void lj_gc_freeall(global_State *g)
{
  MSize i;
  /* Free everything, except super-fixed objects (the main thread). */
  g->gc.genflags = 0;
  g->gc.currentwhite = LJ_GC_WHITES | LJ_GC_SFIXED;
  gc_fullsweep(g, &g->gc.root);
  for (i = g->str.mask; i != ~(MSize)0; i--)  /* Free all string hash chains. */
    gc_sweepstr(g, &g->str.tab[i]);
}

/* -- Generational pacing and minor collector ----------------------------- */

/* Compute adaptive minor nursery budget (without modifying threshold). */
GCSize lj_gc_minor_budget(global_State *g)
{
  GCSize nursery;
  if (g->gc.pause <= 100) {
    nursery = GCSTEPSIZE * 4;
  } else {
    GCSize base = g->gc.total >> 4;
    GCSize max_for_heap = (g->gc.total / 100) * (g->gc.pause - 100);
    GCSize cap = GC_MINOR_MAX;
    if (base < GC_MINOR_MIN) base = GC_MINOR_MIN;
    if (base > GC_MINOR_MAX) base = GC_MINOR_MAX;
    nursery = (base / 100) * (g->gc.pause - 100);
    if (g->gcgen.minor_backoff > 0) {
      nursery <<= g->gcgen.minor_backoff;
      cap = GC_MINOR_BACKOFF_MAX;
    }
    if (nursery > max_for_heap) nursery = max_for_heap;
    if (nursery < GCSTEPSIZE * 4) nursery = GCSTEPSIZE * 4;
    if (nursery > cap) nursery = cap;
  }
  return nursery;
}

/* Compute next GC threshold (minor nursery budget or major pause). */
static void gc_set_threshold(global_State *g)
{
  if (g->gcgen.auto_gc_disabled) {
    g->gc.threshold = LJ_MAX_MEM;
    return;
  }
  if (g->gc.genflags & LJ_GC_GEN_ACTIVE) {
    GCSize nursery = lj_gc_minor_budget(g);
    g->gc.threshold = g->gc.total + nursery;
    if (g->gc.threshold < g->gc.total)
      g->gc.threshold = LJ_MAX_MEM - 1;
  } else {
    g->gc.threshold = (g->gc.estimate/100) * g->gc.pause;
  }
}

/* Compute old-generation growth threshold that triggers an incremental major GC. */
static GCSize gc_major_threshold(global_State *g)
{
  GCSize base = g->gcgen.old_bytes;
  MSize p = g->gc.pause;
  GCSize mt;
  if (p <= 100) {
    mt = base + (GCSTEPSIZE * 64);
  } else {
    mt = (base / 100) * p;
    if (mt < base + (512u * 1024u))
      mt = base + (512u * 1024u);
  }
  return mt < base ? LJ_MAX_MEM - 1 : mt;
}

/* Transition from generational mode into an incremental major GC cycle. */
static void gc_enter_major(global_State *g)
{
  g->gc.genflags = (uint8_t)(LJ_GC_GEN_WHITENING | LJ_GC_GEN_MAJOR2GEN);
  setgcrefnull(g->gc.gray);
  setgcrefnull(g->gc.grayagain);
  setgcrefnull(g->gc.weak);
  setgcrefnull(g->gcgen.oldweak);
  setgcrefnull(g->gcgen.oldthreads);
  setgcrefnull(g->gcgen.sep_head);
  setmref(g->gcgen.sep_p, NULL);
  g->gcgen.sep_udsize = 0;
#if defined(STARVEJIT) && LJ_HASJIT
  g->gcgen.trmark_idx = 1;
  g->gcgen.trmark_nsuspect = 0;
  g->gcgen.trmark_overflow = 0;
#endif
  setmref(g->gc.sweep, &g->gc.root);
  g->gc.sweepstr = 0;
  g->strempty.marked = g->gc.currentwhite;
  g->gc.state = GCSsweepstring;
}

/* Perform an atomic minor (young-generation) collection. */
static void gc_minor(lua_State *L)
{
  global_State *g = G(L);
  GCobj *o;
  size_t udsize;
  GCSize total_before = g->gc.total;
  GCSize young_alloc = total_before > g->gcgen.last_minor_after
			 ? (total_before - g->gcgen.last_minor_after) : 0;
#ifdef STARVEJIT
  uint64_t sj_t0 = 0, sj_c0 = 0;
  size_t sj_b0 = 0;
  SJProfMinorGCStats sj_mstats;
  SJProfMinorGCStats *sj_mp = NULL;
  if (LJ_UNLIKELY(sj_prof_vm_flag)) {
    memset(&sj_mstats, 0, sizeof(sj_mstats));
    sj_b0 = (size_t)g->gc.total;
    sj_t0 = sj_prof_gc_begin(g, SJ_PROF_GC_MINOR);
    if (sj_t0) {
      sj_c0 = sj_prof_fast_cpu_ns();
      sj_mp = &sj_mstats;
    }
  }
#endif

  lj_assertG(tvref(g->jit_base) == NULL, "minor GC on trace");
  lj_assertG((g->gc.genflags & LJ_GC_GEN_ACTIVE) && g->gc.state == GCSpause,
	     "bad state for minor GC");

  g->gc.state = GCSatomic;  /* Clear dead stack slots during thread traversal. */

  /* 1. Mark global roots (any white roots are pushed to g->gc.gray). */
  gc_markobj(g, tabref(mainthread(g)->env));
  gc_marktv(g, &g->registrytv);
  gc_mark_gcroot(g);
  gc_traverse_curtrace(g);
  gc_markobj(g, L);
#if LJ_HASFFI
  if (ctype_ctsG(g) && ctype_ctsG(g)->L)
    gc_markobj(g, ctype_ctsG(g)->L);
#endif

  /* 2. Traverse all live old threads (mainthread, vmthread, old coroutines). */
  for (o = gcref(g->gcgen.oldthreads); o != NULL; o = gcref(o->gch.gclist)) {
    lj_assertG(o->gch.gct == ~LJ_TTHREAD && isgray(o), "bad old thread");
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_mp != NULL)) sj_mp->oldthreads_scanned++;
#endif
    gc_traverse_thread(g, gco2th(o));
  }

  /* 3. Drain g->gc.grayagain (dirty old tables touched by barrierback/TBAR). */
  {
    GCobj *ga = gcref(g->gc.grayagain);
    setgcrefnull(g->gc.grayagain);
    while (ga != NULL) {
      GCobj *next = gcref(ga->gch.gclist);
      GCtab *gt = gco2tab(ga);
      lj_assertG(isgray(ga) && ga->gch.gct == ~LJ_TTAB,
		 "unexpected object on grayagain in minor GC");
#ifdef STARVEJIT
      if (LJ_UNLIKELY(sj_mp != NULL)) {
	sj_mp->remset_scanned++;
	sj_mp->remset_bytes += (uint64_t)(sizeof(GCtab) +
	  sizeof(TValue) * gt->asize +
	  (gt->hmask ? sizeof(Node) * (gt->hmask + 1u) : 0u));
      }
#endif
      gray2black(ga);
      if (gc_traverse_tab(g, gt) > 0)
	black2gray(ga);  /* Became weak -> linked onto g->gc.weak. */
      ga = next;
    }
  }

  /* 4. Traverse all live old weak tables. */
  {
    GCobj *ow = gcref(g->gcgen.oldweak);
    setgcrefnull(g->gcgen.oldweak);
    while (ow != NULL) {
      GCobj *next = gcref(ow->gch.gclist);
      lj_assertG(ow->gch.gct == ~LJ_TTAB && isgray(ow), "bad old weak table");
#ifdef STARVEJIT
      if (LJ_UNLIKELY(sj_mp != NULL)) sj_mp->oldweak_scanned++;
#endif
      gray2black(ow);
      if (gc_traverse_tab(g, gco2tab(ow)) > 0)
	black2gray(ow);  /* Still weak -> linked onto g->gc.weak. */
      ow = next;
    }
  }

  /* 5. Mark open upvalues (gray open upvalues may reference young values). */
  gc_mark_uv(g);

  /* 6. Propagate all gray objects (including forward-barriered young objects). */
  gc_propagate_gray(g);

  /* 7. Promote any newly discovered young threads (pushed to grayagain by
  ** propagatemark) into g->gcgen.oldthreads and re-propagate. */
  while (gcref(g->gc.grayagain) != NULL) {
    GCobj *ga = gcref(g->gc.grayagain);
    setgcrefnull(g->gc.grayagain);
    while (ga != NULL) {
      GCobj *next = gcref(ga->gch.gclist);
      lj_assertG(ga->gch.gct == ~LJ_TTHREAD && isgray(ga),
		 "unexpected non-thread on grayagain after propagation");
      gc_traverse_thread(g, gco2th(ga));
      setgcrefr(ga->gch.gclist, g->gcgen.oldthreads);
      setgcref(g->gcgen.oldthreads, ga);
      ga = next;
    }
    gc_propagate_gray(g);
  }

  /* 8. Separate dead young userdata with __gc finalizers, mark mmudata. */
  udsize = gc_separateudata_range(g, 0, gcref(g->gcgen.oldudata));
  gc_mark_mmudata_pre(g);
  udsize += gc_propagate_gray(g);
  while (gcref(g->gc.grayagain) != NULL) {
    GCobj *ga = gcref(g->gc.grayagain);
    setgcrefnull(g->gc.grayagain);
    while (ga != NULL) {
      GCobj *next = gcref(ga->gch.gclist);
      lj_assertG(ga->gch.gct == ~LJ_TTHREAD && isgray(ga),
		 "unexpected non-thread on grayagain after mmudata");
      gc_traverse_thread(g, gco2th(ga));
      setgcrefr(ga->gch.gclist, g->gcgen.oldthreads);
      setgcref(g->gcgen.oldthreads, ga);
      ga = next;
    }
    udsize += gc_propagate_gray(g);
  }
  gc_mark_mmudata_post(g);

  /* 9. All marking done: clear weak tables and preserve them in oldweak. */
  gc_clearweak(g, gcref(g->gc.weak));
  setgcrefr(g->gcgen.oldweak, g->gc.weak);
  setgcrefnull(g->gc.weak);

#ifdef SJ_VERIFIER
  sj_gc_verify_graph(g, SJ_GCV_POST_MINOR);
#endif

  lj_buf_shrink(L, &g->tmpbuf);

  /* 10. Sweep ONLY the young generation! */
#ifdef STARVEJIT
  gc_minor_sweepstr_all(g, sj_mp);
  for (o = gcref(g->gcgen.oldthreads); o != NULL; o = gcref(o->gch.gclist))
    gc_minor_sweep_uv(g, &gco2th(o)->openupval, sj_mp);
  gc_minor_sweep(g, &g->gc.root, gcref(g->gcgen.oldroot), sj_mp);
  setgcrefr(g->gcgen.oldroot, g->gc.root);
  gc_minor_sweep(g, &mainthread(g)->nextgc, gcref(g->gcgen.oldudata), sj_mp);
  setgcrefr(g->gcgen.oldudata, mainthread(g)->nextgc);
#else
  gc_minor_sweepstr_all(g);
  for (o = gcref(g->gcgen.oldthreads); o != NULL; o = gcref(o->gch.gclist))
    gc_minor_sweep_uv(g, &gco2th(o)->openupval);
  gc_minor_sweep(g, &g->gc.root, gcref(g->gcgen.oldroot));
  setgcrefr(g->gcgen.oldroot, g->gc.root);
  gc_minor_sweep(g, &mainthread(g)->nextgc, gcref(g->gcgen.oldudata));
  setgcrefr(g->gcgen.oldudata, mainthread(g)->nextgc);
#endif
  g->gcgen.young_objs = 0;

  if (g->str.num <= (g->str.mask >> 2) && g->str.mask > LJ_MIN_STRTAB*2-1)
    lj_str_resize(L, g->str.mask >> 1);

  /* 11. Adaptive nursery survival feedback, estimate, and next state. */
  {
    GCSize total_after = g->gc.total;
    if (young_alloc >= GC_MINOR_MIN) {
      GCSize freed = total_before > total_after ? (total_before - total_after) : 0;
      GCSize survived = young_alloc > freed ? (young_alloc - freed) : 0;
      if (survived * 4u > young_alloc * 3u) {
	if (g->gcgen.minor_backoff < 2) g->gcgen.minor_backoff++;
      } else if (survived * 2u < young_alloc) {
	g->gcgen.minor_backoff = 0;
      }
    }
    g->gcgen.last_minor_after = total_after;
  }
  g->gc.estimate = g->gc.total > (GCSize)udsize ? g->gc.total - (GCSize)udsize : 0;
  if (gcref(g->gc.mmudata) != NULL) {
    g->gc.state = GCSfinalize;
  } else {
    g->gc.state = GCSpause;
    g->gc.debt = 0;
  }
#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_t0))
    sj_prof_gc_minor_end(g, sj_t0, sj_c0, sj_b0, sj_mp);
#endif
}

/* -- Collector ----------------------------------------------------------- */

/* Atomic part 1: finish mark propagation and pre-clear weak tables before
** yielding to incremental GCSseparate. */
static void atomic1(global_State *g, lua_State *L)
{
#ifdef STARVEJIT
  uint64_t sj_t0 = 0, sj_c0 = 0;
  size_t sj_b0 = 0;
  if (LJ_UNLIKELY(sj_prof_vm_flag)) {
    sj_b0 = (size_t)g->gc.total;
    sj_t0 = sj_prof_gc_begin(g, SJ_PROF_GC_ATOMIC);
    if (sj_t0) sj_c0 = sj_prof_fast_cpu_ns();
  }
#endif

  gc_mark_uv(g);  /* Need to remark open upvalues (the thread may be dead). */
  gc_propagate_gray(g);  /* Propagate any left-overs. */

  setgcrefr(g->gc.gray, g->gc.weak);  /* Empty the list of weak tables. */
  setgcrefnull(g->gc.weak);
  lj_assertG(!iswhite(obj2gco(mainthread(g))), "main thread turned white");
  gc_markobj(g, L);  /* Mark running thread. */
#if LJ_HASFFI
  if (ctype_ctsG(g) && ctype_ctsG(g)->L)  /* Mark cts->L thread. */
    gc_markobj(g, ctype_ctsG(g)->L);
#endif
  gc_traverse_curtrace(g);  /* Traverse current trace. */
  gc_mark_gcroot(g);  /* Mark GC roots (again). */
  gc_propagate_gray(g);  /* Propagate all of the above. */

  setgcrefr(g->gc.gray, g->gc.grayagain);  /* Empty the 2nd chance list. */
  setgcrefnull(g->gc.grayagain);
  gc_propagate_gray(g);  /* Propagate it. */

#if defined(STARVEJIT) && LJ_HASJIT
  if (g->gc.genflags & LJ_GC_GEN_DEFERTRACE) {
    /* All non-trace Lua objects are now marked. Most traces were already
    ** classified and marked incrementally during GCStrmark; atomic1 only
    ** inspects newly compiled slots and the tiny suspect list, triggering
    ** full lj_trace_gc_evict_dead() only when a genuinely dead/detached trace
    ** exists (or a flush/overflow occurred).
    */
    jit_State *J = G2J(g);
    int skipped = (J->state != LJ_TRACE_IDLE || g->sj_ccall_depth > 0 ||
                   tvref(g->jit_base) != NULL);
    MSize i, N = J->sizetrace;
    int need_evict = (g->gcgen.trmark_overflow || g->gcgen.trmark_had_flush) ? 1 : 0;

    for (i = g->gcgen.trmark_idx < 1u ? 1u : g->gcgen.trmark_idx; i < N; i++) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur && iswhite(obj2gco(T)))
        gc_trmark_add_suspect(g, (TraceNo)i);
    }
    g->gcgen.trmark_idx = N;

    if (g->gcgen.trmark_overflow) {
      need_evict = 1;
    } else if (!need_evict && g->gcgen.trmark_nsuspect > 0) {
      MSize k;
      for (k = 0; k < g->gcgen.trmark_nsuspect; k++) {
        TraceNo tno = (TraceNo)g->gcgen.trmark_suspect[k];
        GCtrace *T = (tno < N) ? traceref(J, tno) : NULL;
        if (T && T != &J->cur && !lj_trace_is_clean_live(g, T)) {
          need_evict = 1;
          break;
        }
      }
    }

    if (need_evict && !skipped) {
      lj_trace_gc_evict_dead(g);
      g->gcgen.trmark_had_flush = 0;
    }
    g->gc.genflags &= (uint8_t)~LJ_GC_GEN_DEFERTRACE;

    if (g->gcgen.trmark_overflow || need_evict) {
      for (i = 1; i < N; i++) {
        GCtrace *T = traceref(J, i);
        if (T && T != &J->cur && iswhite(obj2gco(T)))
          gc_marktrace(g, (TraceNo)i);
      }
    } else if (g->gcgen.trmark_nsuspect > 0) {
      MSize k;
      for (k = 0; k < g->gcgen.trmark_nsuspect; k++) {
        TraceNo tno = (TraceNo)g->gcgen.trmark_suspect[k];
        GCtrace *T = (tno < N) ? traceref(J, tno) : NULL;
        if (T && T != &J->cur && iswhite(obj2gco(T)))
          gc_marktrace(g, tno);
      }
    }
    g->gcgen.trmark_nsuspect = 0;
    g->gcgen.trmark_overflow = 0;
    if (gcref(g->gc.gray) != NULL)
      gc_propagate_gray(g);
    if (gcref(g->gc.grayagain) != NULL) {
      setgcrefr(g->gc.gray, g->gc.grayagain);
      setgcrefnull(g->gc.grayagain);
      gc_propagate_gray(g);
    }
#ifdef LUA_USE_ASSERT
    for (i = 1; i < N; i++) {
      GCtrace *T = traceref(J, i);
      lj_assertG(!T || T == &J->cur || !iswhite(obj2gco(T)),
                 "live trace %u remained white after atomic1", i);
    }
#endif
  }
#endif

  /* Clear dead weak values and dead non-__gc weak keys BEFORE resuming the
  ** mutator during GCSseparate, preventing resurrection of dead white objects. */
  gc_clearweak_presep(g, gcref(g->gc.weak));

#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_t0))
    sj_prof_gc_end(g, SJ_PROF_GC_ATOMIC, sj_t0, sj_c0, sj_b0);
#endif
}

/* Atomic part 2: finish objects dirtied during GCSseparate, separate S_new
** userdata, mark mmudata (2-pass), clear weak tables, flip white. */
static void atomic2(global_State *g, lua_State *L)
{
  size_t udsize;
#ifdef STARVEJIT
  uint64_t sj_t0 = 0, sj_c0 = 0;
  size_t sj_b0 = 0;
  if (LJ_UNLIKELY(sj_prof_vm_flag)) {
    sj_b0 = (size_t)g->gc.total;
    sj_t0 = sj_prof_gc_begin(g, SJ_PROF_GC_ATOMIC);
    if (sj_t0) sj_c0 = sj_prof_fast_cpu_ns();
  }
#endif

  gc_mark_uv(g);
  gc_propagate_gray(g);

  setgcrefr(g->gc.gray, g->gc.weak);
  setgcrefnull(g->gc.weak);
  lj_assertG(!iswhite(obj2gco(mainthread(g))), "main thread turned white");
  gc_markobj(g, L);
#if LJ_HASFFI
  if (ctype_ctsG(g) && ctype_ctsG(g)->L)
    gc_markobj(g, ctype_ctsG(g)->L);
#endif
  gc_traverse_curtrace(g);
  gc_mark_gcroot(g);
  gc_propagate_gray(g);

  setgcrefr(g->gc.gray, g->gc.grayagain);
  setgcrefnull(g->gc.grayagain);
  gc_propagate_gray(g);

  /* Separate only userdata newly allocated during GCSseparate (S_new). */
  udsize = g->gcgen.sep_udsize +
	   gc_separateudata_range(g, 0, gcref(g->gcgen.sep_head));
  setgcrefnull(g->gcgen.sep_head);
  setmref(g->gcgen.sep_p, NULL);
  g->gcgen.sep_udsize = 0;

  /* Mark mmudata (2-pass to detect cross-references between mmudata peers). */
  gc_mark_mmudata_pre(g);
  udsize += gc_propagate_gray(g);
  gc_mark_mmudata_post(g);

  /* All marking done, clear weak tables. */
  gc_clearweak(g, gcref(g->gc.weak));

#ifdef SJ_VERIFIER
  sj_gc_verify_graph(g, SJ_GCV_POST_ATOMIC);
#endif

  lj_buf_shrink(L, &g->tmpbuf);  /* Shrink temp buffer. */

  /* Prepare for sweep phase. */
  g->gc.currentwhite = (uint8_t)otherwhite(g);  /* Flip current white. */
  g->strempty.marked = g->gc.currentwhite;
  setmref(g->gc.sweep, &g->gc.root);
  g->gc.estimate = g->gc.total > (GCSize)udsize ? g->gc.total - (GCSize)udsize : 0;

  if (g->gc.genflags & LJ_GC_GEN_MAJOR2GEN) {
    g->gc.genflags = (uint8_t)((g->gc.genflags & ~LJ_GC_GEN_MAJOR2GEN) |
			       LJ_GC_GEN_SWEEP2GEN);
    setgcrefr(g->gcgen.oldweak, g->gc.weak);
    setgcrefnull(g->gc.weak);
    setgcrefr(g->gcgen.oldthreads, g->gc.grayagain);
    setgcrefnull(g->gc.grayagain);
    setgcrefr(g->gcgen.oldroot, g->gc.root);
    setgcrefr(g->gcgen.oldudata, mainthread(g)->nextgc);
    g->gcgen.young_objs = 0;
    if (g->gcgen.strdirty)
      memset(g->gcgen.strdirty, 0, g->gcgen.strdirty_words * sizeof(uint32_t));
  }
#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_t0))
    sj_prof_gc_end(g, SJ_PROF_GC_ATOMIC, sj_t0, sj_c0, sj_b0);
#endif
}

/* GC state machine. Returns a cost estimate for each step performed. */
static size_t gc_onestep(lua_State *L)
{
  global_State *g = G(L);
  switch (g->gc.state) {
  case GCSpause:
    gc_mark_start(g);  /* Start a new GC cycle by marking all GC roots. */
    return 0;
  case GCSpropagate:
    if (gcref(g->gc.gray) != NULL)
      return propagatemark(g);  /* Propagate one gray object. */
#if defined(STARVEJIT) && LJ_HASJIT
    if ((g->gc.genflags & LJ_GC_GEN_DEFERTRACE) && G2J(g)->sizetrace > 1u) {
      g->gcgen.trmark_idx = 1;
      g->gcgen.trmark_nsuspect = 0;
      g->gcgen.trmark_overflow = 0;
      g->gc.state = GCStrmark;  /* Incremental trace mark/classification. */
      return 0;
    }
#endif
    g->gc.state = GCSatomic;  /* End of mark phase. */
    return 0;
#if defined(STARVEJIT) && LJ_HASJIT
  case GCStrmark:
    if (gcref(g->gc.gray) != NULL)
      return propagatemark(g);
    return gc_trmark_step(g);
#endif
  case GCSatomic:
    if (tvref(g->jit_base))  /* Don't run atomic phase on trace. */
      return LJ_MAX_MEM;
    atomic1(g, L);
    if (gcref(mainthread(g)->nextgc) == NULL) {
      /* No userdata to separate: finish atomic2 immediately. */
      setgcrefnull(g->gcgen.sep_head);
      setmref(g->gcgen.sep_p, NULL);
      g->gcgen.sep_udsize = 0;
      g->gc.state = GCSatomic2;
      atomic2(g, L);
      g->gc.state = GCSsweepstring;
      g->gc.sweepstr = 0;
      return 0;
    }
    setgcrefr(g->gcgen.sep_head, mainthread(g)->nextgc);
    setmref(g->gcgen.sep_p, &mainthread(g)->nextgc);
    g->gcgen.sep_udsize = 0;
    g->gc.state = GCSseparate;
    return 0;
  case GCSseparate:
    if (gcref(g->gc.gray) != NULL)
      return propagatemark(g);
    gc_separateudata_step(g, GCSWEEPMAX * 4);
    if (gcref(*mref(g->gcgen.sep_p, GCRef)) == NULL)
      g->gc.state = GCSatomic2;
    return GCSWEEPMAX * GCSWEEPCOST;
  case GCSatomic2:
    if (tvref(g->jit_base))  /* Don't run atomic2 on trace. */
      return LJ_MAX_MEM;
    atomic2(g, L);
    g->gc.state = GCSsweepstring;  /* Start of sweep phase. */
    g->gc.sweepstr = 0;
    return 0;
  case GCSsweepstring: {
    GCSize old = g->gc.total;
    if (g->gc.genflags & LJ_GC_GEN_WHITENING) {
      /* Whitening never frees strings: batch buckets for smoother major pacing. */
      MSize batch = 16;
      while (batch-- > 0 && g->gc.sweepstr <= g->str.mask)
	gc_sweepstr(g, &g->str.tab[g->gc.sweepstr++]);
    } else {
      gc_sweepstr(g, &g->str.tab[g->gc.sweepstr++]);  /* Sweep one chain. */
    }
    if (g->gc.sweepstr > g->str.mask)
      g->gc.state = GCSsweep;  /* All string hash chains sweeped. */
    lj_assertG(old >= g->gc.total, "sweep increased memory");
    g->gc.estimate -= old - g->gc.total;
    return GCSWEEPCOST;
    }
  case GCSsweep: {
    GCSize old = g->gc.total;
    uint32_t maxsweep = (g->gc.genflags & LJ_GC_GEN_WHITENING)
			  ? (GCSWEEPMAX * 4) : GCSWEEPMAX;
    setmref(g->gc.sweep, gc_sweep(g, mref(g->gc.sweep, GCRef), maxsweep));
    lj_assertG(old >= g->gc.total, "sweep increased memory");
    g->gc.estimate -= old - g->gc.total;
    if (gcref(*mref(g->gc.sweep, GCRef)) == NULL) {
      if (g->gc.genflags & LJ_GC_GEN_WHITENING) {
	g->gc.genflags &= (uint8_t)~LJ_GC_GEN_WHITENING;
	gc_mark_start(g);  /* Immediately begin major mark phase. */
	return GCSWEEPMAX*GCSWEEPCOST;
      }
      if (g->str.num <= (g->str.mask >> 2) && g->str.mask > LJ_MIN_STRTAB*2-1)
	lj_str_resize(L, g->str.mask >> 1);  /* Shrink string table. */
      if (g->gc.genflags & LJ_GC_GEN_SWEEP2GEN) {
	g->gc.genflags = (uint8_t)((g->gc.genflags & ~LJ_GC_GEN_SWEEP2GEN) |
				   LJ_GC_GEN_ACTIVE);
	g->gcgen.old_bytes = g->gc.total;
	g->gcgen.last_minor_after = g->gc.total;
	g->gcgen.minor_backoff = 0;
	g->gcgen.budget_skip_frames = 0;
	g->strempty.marked = LJ_GC_BLACK;
	if (gcref(g->gc.mmudata))
	  g->gc.genflags |= LJ_GC_GEN_SNAPOLD;
      }
      if (gcref(g->gc.mmudata)) {  /* Need any finalizations? */
	g->gc.state = GCSfinalize;
      } else {  /* Otherwise skip this phase to help the JIT. */
	g->gc.state = GCSpause;  /* End of GC cycle. */
	g->gc.debt = 0;
      }
    }
    return GCSWEEPMAX*GCSWEEPCOST;
    }
  case GCSfinalize:
    if (gcref(g->gc.mmudata) != NULL) {
      GCSize old = g->gc.total;
      if (tvref(g->jit_base))  /* Don't call finalizers on trace. */
	return LJ_MAX_MEM;
      gc_finalize(L);  /* Finalize one userdata object. */
      if (old >= g->gc.total && g->gc.estimate > old - g->gc.total)
	g->gc.estimate -= old - g->gc.total;
      if (g->gc.estimate > GCFINALIZECOST)
	g->gc.estimate -= GCFINALIZECOST;
      return GCFINALIZECOST;
    }
    if (g->gc.genflags & LJ_GC_GEN_SNAPOLD) {
      g->gc.genflags &= (uint8_t)~LJ_GC_GEN_SNAPOLD;
      g->gcgen.old_bytes = g->gc.total;
      g->gcgen.last_minor_after = g->gc.total;
    }
    g->gc.state = GCSpause;  /* End of GC cycle. */
    g->gc.debt = 0;
    return 0;
  default:
    lj_assertG(0, "bad GC state");
    return 0;
  }
}

/* Perform a limited amount of incremental GC steps. */
int LJ_FASTCALL lj_gc_step(lua_State *L)
{
  global_State *g = G(L);
  GCSize lim;
  int32_t ostate = g->vmstate;
  setvmstate(g, GC);
  lim = (GCSTEPSIZE/100) * g->gc.stepmul;
  if (lim == 0)
    lim = LJ_MAX_MEM;
  if ((g->gc.genflags & LJ_GC_GEN_ACTIVE) && g->gc.state == GCSpause) {
    if (tvref(g->jit_base)) {
      /* Cannot run atomic minor GC on trace: force a trace exit. */
      g->gc.genflags |= LJ_GC_GEN_MINORPEND;
      g->gc.threshold = g->gc.total;
      g->vmstate = ostate;
      return -1;
    }
    g->gc.genflags &= (uint8_t)~LJ_GC_GEN_MINORPEND;
    /* Tiny standalone heaps have a nursery as large as the live heap.
       At the normal pause threshold, collect unreachable traces instead
       of promoting them through multiple nursery cycles. */
    if ((g->gc.genflags & LJ_GC_GEN_NEEDMAJOR) ||
        (!g->gcgen.auto_gc_disabled && g->gcgen.old_bytes < GC_MINOR_MIN &&
         g->gc.total >= (g->gcgen.old_bytes / 100) * g->gc.pause)) {
      g->gc.genflags &= (uint8_t)~LJ_GC_GEN_NEEDMAJOR;
      gc_enter_major(g);
    } else {
      gc_minor(L);
      if (g->gc.total >= gc_major_threshold(g)) {
	if (g->gc.state == GCSpause) {
	  gc_enter_major(g);
	} else {
	  g->gc.genflags |= LJ_GC_GEN_NEEDMAJOR;
	  g->gc.threshold = g->gc.total + GCSTEPSIZE;
	  g->vmstate = ostate;
	  return -1;
	}
      } else if (g->gc.state == GCSpause) {
	gc_set_threshold(g);
	g->vmstate = ostate;
	return 1;  /* Finished a minor GC cycle. */
      }
    }
  }
  if (g->gc.total > g->gc.threshold)
    g->gc.debt += g->gc.total - g->gc.threshold;
#ifdef STARVEJIT
  {
    uint64_t sj_t0 = 0, sj_c0 = 0;
    size_t sj_b0 = 0;
    if (LJ_UNLIKELY(sj_prof_vm_flag)) {
      sj_b0 = (size_t)g->gc.total;
      sj_t0 = sj_prof_gc_begin(g, SJ_PROF_GC_MAJOR_STEP);
      if (sj_t0) sj_c0 = sj_prof_fast_cpu_ns();
    }
#endif
  do {
    lim -= (GCSize)gc_onestep(L);
    if (g->gc.state == GCSpause) {
#ifdef STARVEJIT
      if (LJ_UNLIKELY(sj_t0))
        sj_prof_gc_end(g, SJ_PROF_GC_MAJOR_STEP, sj_t0, sj_c0, sj_b0);
#endif
      gc_set_threshold(g);
      g->vmstate = ostate;
      return 1;  /* Finished a GC cycle. */
    }
  } while (sizeof(lim) == 8 ? ((int64_t)lim > 0) : ((int32_t)lim > 0));
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_t0))
      sj_prof_gc_end(g, SJ_PROF_GC_MAJOR_STEP, sj_t0, sj_c0, sj_b0);
  }
#endif
  if (g->gc.debt < GCSTEPSIZE) {
    g->gc.threshold = g->gc.total + GCSTEPSIZE;
    g->vmstate = ostate;
    return -1;
  } else {
    g->gc.debt -= GCSTEPSIZE;
    g->gc.threshold = g->gc.total;
    g->vmstate = ostate;
    return 0;
  }
}

/* Ditto, but fix the stack top first. */
void LJ_FASTCALL lj_gc_step_fixtop(lua_State *L)
{
  if (curr_funcisL(L)) L->top = curr_topL(L);
  lj_gc_step(L);
}

#if LJ_HASJIT
/* Perform multiple GC steps. Called from JIT-compiled code. */
int LJ_FASTCALL lj_gc_step_jit(global_State *g, MSize steps)
{
  lua_State *L = gco2th(gcref(g->cur_L));
  L->base = tvref(G(L)->jit_base);
  L->top = curr_topL(L);
  while (steps-- > 0 && lj_gc_step(L) == 0)
    ;
  /* Return 1 to force a trace exit. */
  return (G(L)->gc.state == GCSatomic || G(L)->gc.state == GCSatomic2 ||
	  G(L)->gc.state == GCSfinalize ||
	  (G(L)->gc.genflags & LJ_GC_GEN_MINORPEND));
}
#endif

/* Perform a full GC cycle. */
void lj_gc_fullgc(lua_State *L)
{
  global_State *g = G(L);
  int32_t ostate = g->vmstate;
#ifdef STARVEJIT
  uint64_t sj_t0 = 0, sj_c0 = 0;
  size_t sj_b0 = 0;
  if (LJ_UNLIKELY(sj_prof_vm_flag)) {
    sj_b0 = (size_t)g->gc.total;
    sj_t0 = sj_prof_gc_begin(g, SJ_PROF_GC_FULL);
    if (sj_t0) sj_c0 = sj_prof_fast_cpu_ns();
  }
#endif
  setvmstate(g, GC);
  g->gc.genflags &= (uint8_t)~(LJ_GC_GEN_MINORPEND | LJ_GC_GEN_WHITENING |
			       LJ_GC_GEN_NEEDMAJOR | LJ_GC_GEN_SNAPOLD
#if defined(STARVEJIT) && LJ_HASJIT
			       | LJ_GC_GEN_DEFERTRACE
#endif
			       );
  setgcrefnull(g->gcgen.sep_head);
  setmref(g->gcgen.sep_p, NULL);
  g->gcgen.sep_udsize = 0;
#if defined(STARVEJIT) && LJ_HASJIT
  g->gcgen.trmark_idx = 1;
  g->gcgen.trmark_nsuspect = 0;
  g->gcgen.trmark_overflow = 0;
#endif
  if (g->gc.genflags & (LJ_GC_GEN_ACTIVE | LJ_GC_GEN_SWEEP2GEN)) {
    g->gc.genflags &= (uint8_t)~(LJ_GC_GEN_ACTIVE | LJ_GC_GEN_SWEEP2GEN);
    setmref(g->gc.sweep, &g->gc.root);  /* Whiten everything (and finish any dead sweep). */
    setgcrefnull(g->gc.gray);
    setgcrefnull(g->gc.grayagain);
    setgcrefnull(g->gc.weak);
    setgcrefnull(g->gcgen.oldweak);
    setgcrefnull(g->gcgen.oldthreads);
    g->strempty.marked = g->gc.currentwhite;
    g->gc.state = GCSsweepstring;
    g->gc.sweepstr = 0;
  } else if (g->gc.state <= GCSatomic2) {  /* Caught somewhere in the middle. */
    setmref(g->gc.sweep, &g->gc.root);  /* Sweep everything (preserving it). */
    setgcrefnull(g->gc.gray);  /* Reset lists from partial propagation. */
    setgcrefnull(g->gc.grayagain);
    setgcrefnull(g->gc.weak);
    g->gc.state = GCSsweepstring;  /* Fast forward to the sweep phase. */
    g->gc.sweepstr = 0;
  }
  while (g->gc.state == GCSsweepstring || g->gc.state == GCSsweep)
    gc_onestep(L);  /* Finish sweep. */
  lj_assertG(g->gc.state == GCSfinalize || g->gc.state == GCSpause,
	     "bad GC state");
  /* Now perform a full major GC and re-enter generational mode. */
  g->gc.state = GCSpause;
  g->gc.genflags |= LJ_GC_GEN_MAJOR2GEN;
  do { gc_onestep(L); } while (g->gc.state != GCSpause);
#ifdef SJ_USE_SLAB
  sj_slab_trim(g);
#endif
  gc_set_threshold(g);
#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_t0))
    sj_prof_gc_end(g, SJ_PROF_GC_FULL, sj_t0, sj_c0, sj_b0);
#endif
  g->vmstate = ostate;
}

#ifdef STARVEJIT
/* -- DST Time-Budgeted GC Pacing & Persistent Auto-GC Gate (L+0xc0) ------ */

LUA_API void starvejit_gc_set_auto(lua_State *L, int enabled)
{
  global_State *g = G(L);
  if (enabled) {
    g->gcgen.auto_gc_disabled = 0;
    g->gcgen.step_accum = 0;
    gc_set_threshold(g);
  } else {
    g->gcgen.auto_gc_disabled = 1;
    g->gc.threshold = LJ_MAX_MEM;
    g->gc.genflags &= (uint8_t)~LJ_GC_GEN_MINORPEND;
  }
}

LUA_API int starvejit_gc_get_auto(lua_State *L)
{
  return G(L)->gcgen.auto_gc_disabled ? 0 : 1;
}

LUA_API int starvejit_gc_step_budget(lua_State *L, float budget_sec)
{
  global_State *g = G(L);
  int32_t ostate;
  int res = 0;
  uint64_t base_ns, budget_ns;
  uint64_t now_cpu_ns, cpu_delta, ratio_pct;
  GCSize old, frame_net_growth;
  int burst_frame = 0;

#ifdef STARVEJIT
  if (tvref(g->jit_base) || g->sj_ccall_depth > 0)
    return 0;
#else
  if (tvref(g->jit_base))
    return 0;
#endif

#if LJ_HASJIT
  /* Adaptive heavy-frame GC deferral: when frame-paced and the current frame
  ** has already exceeded the deferral threshold (default 10ms), defer GC to
  ** the next idle frame. Do not skip an active cycle or let deferred
  ** allocation exceed 4 MiB between budget calls.
  */
  {
    jit_State *J = G2J(g);
    if (J->sj_frame_start_ns != 0 && g->sj_gc_defer_frame_us > 0) {
      uint64_t now_ns = sj_prof_wall_ns();
      uint64_t elapsed_ns = (now_ns > J->sj_frame_start_ns)
                              ? (now_ns - J->sj_frame_start_ns) : 0ULL;
      uint64_t thresh_ns = (uint64_t)g->sj_gc_defer_frame_us * 1000ULL;
      if (elapsed_ns > thresh_ns &&
          g->gc.state == GCSpause && g->gcgen.last_budget_total &&
          g->gc.total <= g->gcgen.last_budget_total + 4u * 1024u * 1024u &&
          g->sj_gc_defer_streak < 12u) {
        g->sj_gc_defer_streak++;
        return 0;
      }
      g->sj_gc_defer_streak = 0;
    } else {
      g->sj_gc_defer_streak = 0;
    }
  }
#endif

  if (!(budget_sec > 0.0f)) budget_sec = 0.001f;
  if (budget_sec < 0.00025f) budget_sec = 0.00025f;
  if (budget_sec > 0.010f) budget_sec = 0.010f;
  base_ns = (uint64_t)((double)budget_sec * 1e9);

  ostate = g->vmstate;
  setvmstate(g, GC);
  old = g->gcgen.old_bytes;

  /* Burst-frame GC budget throttling: defer minor GC and cap major step
  ** budget to 250us for up to 3 consecutive heavy frames when heap < 1.8x old. */
  now_cpu_ns = sj_prof_fast_cpu_ns();
  cpu_delta = (g->gcgen.last_budget_cpu_ns != 0 &&
               now_cpu_ns > g->gcgen.last_budget_cpu_ns)
                ? (now_cpu_ns - g->gcgen.last_budget_cpu_ns) : 0ULL;
  frame_net_growth = (g->gcgen.last_budget_total != 0 &&
                      g->gc.total > g->gcgen.last_budget_total)
                       ? (g->gc.total - g->gcgen.last_budget_total) : 0;
  ratio_pct = (old > 0) ? ((uint64_t)g->gc.total * 100u) / (uint64_t)old : 100u;
  if ((cpu_delta >= 15000000ULL || frame_net_growth >= (4u * 1024u * 1024u)) &&
      ratio_pct < 180u && g->gcgen.burst_defer_cnt < 3u) {
    burst_frame = 1;
    g->gcgen.burst_defer_cnt++;
  } else if (cpu_delta < 15000000ULL && frame_net_growth < (4u * 1024u * 1024u)) {
    g->gcgen.burst_defer_cnt = 0;
  }

  /* 1. Generational pause mode: trigger incremental major GC early (1.18x old)
  **    or run minor GC only when enough young allocations accumulated. */
  if ((g->gc.genflags & LJ_GC_GEN_ACTIVE) && g->gc.state == GCSpause) {
    GCSize major_trig = old >= (1024u * 1024u)
			  ? (old + (old / 100u) * 18u)
			  : gc_major_threshold(g);
    GCSize young = g->gc.total > g->gcgen.last_minor_after
		     ? (g->gc.total - g->gcgen.last_minor_after) : 0;
    if (burst_frame) {
      if (g->gcgen.young_objs >= 50000u || young >= (12u * 1024u * 1024u)) {
	g->gcgen.budget_skip_frames = 0;
	gc_enter_major(g);
      } else {
	goto done;  /* Defer minor GC on burst frame. */
      }
    } else if (g->gc.genflags & LJ_GC_GEN_NEEDMAJOR) {
      g->gc.genflags &= (uint8_t)~LJ_GC_GEN_NEEDMAJOR;
      gc_enter_major(g);
    } else if (g->gc.total >= major_trig) {
      /* Enter incremental major GC directly (avoids atomic minor GC right before major). */
      gc_enter_major(g);
    } else {
      if (g->gcgen.young_objs >= 50000u || young >= (12u * 1024u * 1024u)) {
	/* Massive burst (e.g., synchronous spawn or post-sweep surge): avoid a
	** 60-125ms stop-the-world minor GC; escalate directly to budgeted major GC. */
	g->gcgen.budget_skip_frames = 0;
	gc_enter_major(g);
      } else {
	GCSize floor_bytes = old >> 7;  /* ~0.78% of old_bytes: ~1MB Client, ~2MB Server */
	GCSize nursery = lj_gc_minor_budget(g);
	if (floor_bytes < (1024u * 1024u)) floor_bytes = 1024u * 1024u;
	if (floor_bytes > (2u * 1024u * 1024u)) floor_bytes = 2u * 1024u * 1024u;
	if (floor_bytes > nursery) floor_bytes = nursery;
	g->gcgen.budget_skip_frames++;
	if (young >= floor_bytes || g->gcgen.young_objs >= 16000u ||
	    (g->gcgen.budget_skip_frames >= 20u && young >= (256u * 1024u))) {
	  g->gcgen.budget_skip_frames = 0;
	  gc_minor(L);
	  if (g->gc.total >= major_trig) {
	    if (g->gc.state == GCSpause) {
	      gc_enter_major(g);
	    } else {
	      g->gc.genflags |= LJ_GC_GEN_NEEDMAJOR;
	    }
	  } else if (g->gc.state == GCSpause) {
	    res = 1;
	    goto done;
	  }
	} else {
	  goto done;  /* Keep short-lived objects in nursery to die young! */
	}
      }
    }
  }

  /* 2. Incremental major GC (or GCSfinalize): step up to dynamic wall budget. */
  {
    uint64_t t0, deadline;
    int steps = 0;
    uint64_t sj_t0 = 0, sj_c0 = 0;
    size_t sj_b0 = 0;

    ratio_pct = (old > 0) ? ((uint64_t)g->gc.total * 100u) / (uint64_t)old : 100u;
    {
      uint64_t low_ns = (base_ns < 750000ULL) ? base_ns : 750000ULL;
      if (ratio_pct <= 125u) {
	/* Moderate heap pressure (< 1.25x old): smoothly cap at 0.75ms to keep
	** non-idle tick latency low while still finishing major GC steadily. */
	budget_ns = low_ns;
      } else if (ratio_pct < 140u) {
	uint64_t hi_ns = base_ns * 2u;
	if (hi_ns < low_ns) hi_ns = low_ns;
	budget_ns = low_ns + ((hi_ns - low_ns) * (ratio_pct - 125u)) / 15u;
      } else {
	budget_ns = (base_ns * 7u) / 2u;
      }
    }
    if (budget_ns > 4000000ULL && base_ns <= 1500000ULL)
      budget_ns = 4000000ULL;
    if (burst_frame && budget_ns > 250000ULL)
      budget_ns = 250000ULL;

    if (LJ_UNLIKELY(sj_prof_vm_flag)) {
      sj_b0 = (size_t)g->gc.total;
      sj_t0 = sj_prof_gc_begin(g, SJ_PROF_GC_MAJOR_STEP);
      if (sj_t0) sj_c0 = sj_prof_fast_cpu_ns();
    }

    t0 = sj_prof_wall_ns();
    deadline = t0 + budget_ns;
    for (;;) {
      gc_onestep(L);
      if (g->gc.state == GCSpause) {
	res = 1;
	break;
      }
      if ((++steps & 3) == 0 ||
	  g->gc.state == GCSatomic || g->gc.state == GCSatomic2) {
	if (sj_prof_wall_ns() >= deadline)
	  break;
      }
    }

    if (LJ_UNLIKELY(sj_t0))
      sj_prof_gc_end(g, SJ_PROF_GC_MAJOR_STEP, sj_t0, sj_c0, sj_b0);
  }

done:
  g->gcgen.last_budget_cpu_ns = sj_prof_fast_cpu_ns();
  g->gcgen.last_budget_total = g->gc.total;
  if (g->gcgen.auto_gc_disabled) {
    g->gc.threshold = LJ_MAX_MEM;
  } else if (g->gc.state == GCSpause) {
    gc_set_threshold(g);
  } else {
    g->gc.threshold = g->gc.total + GCSTEPSIZE;
  }
  g->vmstate = ostate;
  return res;
}

LUA_API int starvejit_gc_update_collect_guard(lua_State *L, float budget_sec)
{
  global_State *g = G(L);
  GCSize old = g->gcgen.old_bytes;
  /* Allow initial full GC at startup (old == 0) and hard OOM fallback (>= 2.2x old). */
  if (old == 0)
    return 0;
  if (g->gc.total >= old + old + (old / 5u))
    return 0;
  if ((g->gc.genflags & LJ_GC_GEN_ACTIVE) && g->gc.state == GCSpause)
    gc_enter_major(g);
  (void)starvejit_gc_step_budget(L, budget_sec > 0.0f ? budget_sec : 0.001f);
  return 1;
}
#endif

/* -- Write barriers ------------------------------------------------------ */

/* Move the GC propagation frontier forward. */
void lj_gc_barrierf(global_State *g, GCobj *o, GCobj *v)
{
  lj_assertG(isblack(o) && iswhite(v) && !isdead(g, v) && !isdead(g, o),
	     "bad object states for forward barrier");
  lj_assertG((g->gc.state != GCSfinalize && g->gc.state != GCSpause) ||
	     (g->gc.genflags & LJ_GC_GEN_ACTIVE),
	     "bad GC state");
  lj_assertG(o->gch.gct != ~LJ_TTAB, "barrier object is not a table");
  /* Preserve invariant during propagation/separation or in generational mode. */
  if ((g->gc.state >= GCSpropagate && g->gc.state <= GCSatomic2) ||
      (g->gc.genflags & (LJ_GC_GEN_ACTIVE | LJ_GC_GEN_SWEEP2GEN)))
    gc_mark(g, v);  /* Move frontier forward. */
  else
    makewhite(g, o);  /* Make it white to avoid the following barrier. */
}

/* Specialized barrier for closed upvalue. Pass &uv->tv. */
void LJ_FASTCALL lj_gc_barrieruv(global_State *g, TValue *tv)
{
#define TV2MARKED(x) \
  (*((uint8_t *)(x) - offsetof(GCupval, tv) + offsetof(GCupval, marked)))
  if ((g->gc.state >= GCSpropagate && g->gc.state <= GCSatomic2) ||
      (g->gc.genflags & (LJ_GC_GEN_ACTIVE | LJ_GC_GEN_SWEEP2GEN)))
    gc_mark(g, gcV(tv));
  else
    TV2MARKED(tv) = (TV2MARKED(tv) & (uint8_t)~LJ_GC_COLORS) | curwhite(g);
#undef TV2MARKED
}

/* Close upvalue. Also needs a write barrier. */
void lj_gc_closeuv(global_State *g, GCupval *uv)
{
  GCobj *o = obj2gco(uv);
  /* Copy stack slot to upvalue itself and point to the copy. */
  copyTV(mainthread(g), &uv->tv, uvval(uv));
  setmref(uv->v, &uv->tv);
  uv->closed = 1;
  setgcrefr(o->gch.nextgc, g->gc.root);
  setgcref(g->gc.root, o);
  g->gcgen.young_objs++;
  if (isgray(o)) {  /* A closed upvalue is never gray, so fix this. */
    if ((g->gc.state >= GCSpropagate && g->gc.state <= GCSatomic2) ||
	(g->gc.genflags & (LJ_GC_GEN_ACTIVE | LJ_GC_GEN_SWEEP2GEN))) {
      gray2black(o);  /* Make it black and preserve invariant. */
      if (tviswhite(&uv->tv))
	lj_gc_barrierf(g, o, gcV(&uv->tv));
    } else {
      makewhite(g, o);  /* Make it white, i.e. sweep the upvalue. */
      lj_assertG(g->gc.state != GCSfinalize && g->gc.state != GCSpause,
		 "bad GC state");
    }
  }
}

#if LJ_HASJIT
/* Mark a trace if it's saved during the propagation phase or gen mode. */
void lj_gc_barriertrace(global_State *g, uint32_t traceno)
{
  if (g->gc.state >= GCSpropagate && g->gc.state <= GCSatomic2) {
#ifdef STARVEJIT
    if (g->gc.genflags & LJ_GC_GEN_DEFERTRACE) {
      if (g->gc.state >= GCStrmark && traceno < g->gcgen.trmark_idx)
        gc_trmark_add_suspect(g, (TraceNo)traceno);
      return;
    }
#endif
    gc_marktrace(g, traceno);
  } else if (g->gc.genflags & (LJ_GC_GEN_ACTIVE | LJ_GC_GEN_SWEEP2GEN)) {
    gc_marktrace(g, traceno);
  }
}
#endif

/* -- Allocator ----------------------------------------------------------- */

#ifdef SJ_USE_SLAB
/* 25-class segregated slab allocator with intrusive freelists (<= 1600B).
** Includes exact 448B (hbits=4), 832B (hbits=5), and 1600B (hbits=6) colocated bins. */
LJ_DATADEF const uint16_t sj_slab_cls2sz[SJ_SLAB_NCLASSES] = {
  16, 24, 32, 40, 48, 56, 64, 72, 80, 88, 96,
  112, 128, 160, 192, 256, 320, 384, 448, 512, 768, 832, 1024, 1536, 1600
};

LJ_DATADEF const uint8_t sj_slab_sz2cls[(SJ_SLAB_MAX_SIZE >> 3) + 1] = {
  /* 0..12 (0..96B) */
  0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
  /* 13..14 (97..112B) */
  11, 11,
  /* 15..16 (113..128B) */
  12, 12,
  /* 17..20 (129..160B) */
  13, 13, 13, 13,
  /* 21..24 (161..192B) */
  14, 14, 14, 14,
  /* 25..32 (193..256B) */
  15, 15, 15, 15, 15, 15, 15, 15,
  /* 33..40 (257..320B) */
  16, 16, 16, 16, 16, 16, 16, 16,
  /* 41..48 (321..384B) */
  17, 17, 17, 17, 17, 17, 17, 17,
  /* 49..56 (385..448B) */
  18, 18, 18, 18, 18, 18, 18, 18,
  /* 57..64 (449..512B) */
  19, 19, 19, 19, 19, 19, 19, 19,
  /* 65..96 (513..768B) */
  20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20,
  20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20,
  /* 97..104 (769..832B) */
  21, 21, 21, 21, 21, 21, 21, 21,
  /* 105..128 (833..1024B) */
  22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22, 22,
  22, 22, 22, 22, 22, 22, 22, 22,
  /* 129..192 (1025..1536B) */
  23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23,
  23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23,
  23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23,
  23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23, 23,
  /* 193..200 (1537..1600B) */
  24, 24, 24, 24, 24, 24, 24, 24
};

#if LJ_TARGET_LINUX
void sj_slab_enable_reserve(global_State *g)
{
  GG_State *GG = G2GG(g);
  const char *env = getenv("STARVEJIT_SLAB_RESERVE_MB");
  uint32_t mb = SJ_SLAB_RESERVE_SUPER / (1024u * 1024u);
  if (env && env[0] != '\0') {
    char *endp = NULL;
    unsigned long v = strtoul(env, &endp, 10);
    if (endp && endp != env) {
      if (v > 128ul) v = 128ul;
      mb = (uint32_t)v;
    }
  }
  GG->sj_slab_res_target_blks = mb * 16u; /* 16 x 64 KB = 1 MB */
  GG->sj_slab_res_enabled = (mb > 0u) ? 1u : 0u;
}

static uint32_t sj_slab_reserve_grow(global_State *g, size_t nbytes, int allow_thp)
{
  GG_State *GG = G2GG(g);
  size_t sz;
  uint32_t nblks, i;
  void *p = MAP_FAILED;
  SJSlabSuper *sb;
  if (nbytes < SJ_SLAB_RESERVE_REFILL)
    nbytes = SJ_SLAB_RESERVE_REFILL;
  if (nbytes > SJ_SLAB_RESERVE_MAXREQ)
    nbytes = SJ_SLAB_RESERVE_MAXREQ;
  sz = (nbytes + (SJ_SLAB_RESERVE_BLK - 1u)) & ~(size_t)(SJ_SLAB_RESERVE_BLK - 1u);
  /* R34A: Boot-only 2 MB THP superblock backing for the initial slab reserve
  ** (eliminates millions of dTLB misses on Lua tables; NEVER used mid-run!). */
  if (allow_thp && sj_eager_thp() && sz >= SJ_SLAB_HUGE_ALIGN && (sz & (SJ_SLAB_HUGE_ALIGN - 1u)) == 0) {
    size_t extra = sz + SJ_SLAB_HUGE_ALIGN;
    char *raw = (char *)mmap(NULL, extra, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw != MAP_FAILED) {
      uintptr_t raddr = (uintptr_t)raw;
      uintptr_t aaddr = (raddr + (SJ_SLAB_HUGE_ALIGN - 1u)) &
                        ~(uintptr_t)(SJ_SLAB_HUGE_ALIGN - 1u);
      size_t head = (size_t)(aaddr - raddr);
      size_t tail = extra - head - sz;
      char *aligned = (char *)aaddr;
      if (head) munmap(raw, head);
      if (tail) munmap(aligned + sz, tail);
      if (LJ_LIKELY(checkptrGC(aligned) && checkptrGC(aligned + sz - 1u))) {
        (void)madvise(aligned, sz, MADV_HUGEPAGE);
        p = (void *)aligned;
      } else {
        munmap(aligned, sz);
      }
    }
  }
  if (p == MAP_FAILED) {
    p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (LJ_UNLIKELY(p == MAP_FAILED))
      return 0;
    if (LJ_UNLIKELY(!checkptrGC(p) || !checkptrGC((char *)p + sz - 1u))) {
      munmap(p, sz);
      return 0;
    }
    sj_base_pages(p, sz);
  }
  if (madvise(p, sz, MADV_POPULATE_WRITE) != 0) {
    volatile char *vp = (volatile char *)p;
    size_t o;
    for (o = 0; o < sz; o += 4096u)
      vp[o] = 0;
  }
  sb = (SJSlabSuper *)g->allocf(g->allocd, NULL, 0, sizeof(SJSlabSuper));
  if (LJ_UNLIKELY(sb == NULL)) {
    munmap(p, sz);
    return 0;
  }
  sb->base = p;
  sb->size = sz;
  sb->next = GG->sj_slab_res_supers;
  GG->sj_slab_res_supers = sb;
  nblks = (uint32_t)(sz / SJ_SLAB_RESERVE_BLK);
  for (i = nblks; i > 0; i--) {
    void *blk = (char *)p + (size_t)(i - 1u) * SJ_SLAB_RESERVE_BLK;
    *(void **)blk = GG->sj_slab_res_free;
    GG->sj_slab_res_free = blk;
  }
  GG->sj_slab_res_avail += nblks;
  GG->sj_slab_res_total += nblks;
  return nblks;
}
#endif

LJ_NOINLINE void *sj_slab_refill(global_State *g, uint32_t cls)
{
  SJSlabBin *bin = &g->sj_slab.bins[cls];
  uint32_t slot_sz = sj_slab_cls2sz[cls];
  uint32_t csz, min_csz, nslots;
  uint32_t chunk_flags = 0;
  SJSlabChunk *chunk = NULL;
  char *slots;
  lj_assertG(bin->freelist == NULL && bin->bump == bin->bump_end,
             "slab refill on non-empty bin");
  if (bin->nchunks == 0)
    csz = 4064u;
  else if (bin->nchunks == 1)
    csz = 16352u;
  else
    csz = 65504u;
  min_csz = (uint32_t)sizeof(SJSlabChunk) + 4u * slot_sz;
  if (csz < min_csz) csz = min_csz;
  nslots = (csz - (uint32_t)sizeof(SJSlabChunk)) / slot_sz;
  csz = (uint32_t)sizeof(SJSlabChunk) + nslots * slot_sz;
#if LJ_TARGET_LINUX
  if (bin->nchunks >= 2u && csz <= SJ_SLAB_RESERVE_BLK &&
      G2GG(g)->sj_slab_res_enabled) {
    GG_State *GG = G2GG(g);
    if (LJ_UNLIKELY(GG->sj_slab_res_free == NULL)) {
      int boot_thp = (GG->sj_slab_res_total == 0);
      size_t grow = (boot_thp && GG->sj_slab_res_target_blks > 0)
                      ? (size_t)GG->sj_slab_res_target_blks * SJ_SLAB_RESERVE_BLK
                      : SJ_SLAB_RESERVE_REFILL;
      sj_slab_reserve_grow(g, grow, boot_thp);
    }
    if (LJ_LIKELY(GG->sj_slab_res_free != NULL)) {
      chunk = (SJSlabChunk *)GG->sj_slab_res_free;
      GG->sj_slab_res_free = *(void **)chunk;
      GG->sj_slab_res_avail--;
      chunk_flags = SJ_SLAB_CHUNK_RESERVE;
    }
  }
#endif
  if (chunk == NULL) {
    chunk = (SJSlabChunk *)g->allocf(g->allocd, NULL, 0, csz);
    if (LJ_UNLIKELY(chunk == NULL)) {
      /* OOM fallback: try minimal 1-slot chunk. */
      nslots = 1u;
      csz = (uint32_t)sizeof(SJSlabChunk) + slot_sz;
      chunk = (SJSlabChunk *)g->allocf(g->allocd, NULL, 0, csz);
      if (chunk == NULL)
        return NULL;
    }
    if (LJ_UNLIKELY(!checkptrGC(chunk) || !checkptrGC((char *)chunk + csz - 1))) {
      g->allocf(g->allocd, chunk, csz, 0);
      return NULL;
    }
  }
  chunk->next = G2GG(g)->sj_slab_chunks[cls];
  chunk->chunk_size = csz | chunk_flags;
  chunk->total_slots = nslots;
  G2GG(g)->sj_slab_chunks[cls] = chunk;
  bin->nchunks++;
  slots = (char *)chunk + sizeof(SJSlabChunk);
  bin->bump = slots + slot_sz;
  bin->bump_end = slots + (size_t)nslots * slot_sz;
  return (void *)slots;
}

#if LJ_GC64 && LJ_TARGET_X64 && LJ_HASJIT
void *sj_slab_alloc_nothrow(global_State *g, GCSize sz)
{
  return sj_slab_alloc_fast(g, sz);
}
#endif

#define SJ_SLAB_TRIM_STACK 512u

typedef struct SJSlabTrimEnt {
  uintptr_t lo;
  uintptr_t hi;
  SJSlabChunk *chunk;
  uint32_t free_seen;
  uint8_t is_bump;
  uint8_t empty;
} SJSlabTrimEnt;

static int32_t sj_slab_trim_find(const SJSlabTrimEnt *ents, uint32_t n,
                                 uintptr_t addr)
{
  uint32_t lo = 0, hi = n;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    if (ents[mid].lo <= addr)
      lo = mid + 1u;
    else
      hi = mid;
  }
  if (lo > 0) {
    uint32_t idx = lo - 1u;
    if (addr < ents[idx].hi)
      return (int32_t)idx;
  }
  return -1;
}

/* In-place bottom-up merge sort of a singly-linked freelist by ascending address.
** O(N log N) worst-case, zero heap allocation; keeps consecutive slab allocations
** streaming linearly forward for hardware prefetchers and dTLB locality. */
static void *sj_slab_sort_list(void *head)
{
  void *bins[32];
  uint32_t maxb = 0, i;
  void *p = head;
  if (!head || !*(void **)head)
    return head;
  while (p != NULL) {
    void *next = *(void **)p;
    void *cur = p;
    *(void **)cur = NULL;
    for (i = 0; i < maxb && bins[i] != NULL; i++) {
      void *a = bins[i], *b = cur;
      void *mhead = NULL, **tail = &mhead;
      bins[i] = NULL;
      while (a && b) {
        if ((uintptr_t)a < (uintptr_t)b) {
          *tail = a; tail = (void **)a; a = *(void **)a;
        } else {
          *tail = b; tail = (void **)b; b = *(void **)b;
        }
      }
      *tail = a ? a : b;
      cur = mhead;
    }
    if (i < 32u) {
      bins[i] = cur;
      if (i == maxb) maxb++;
    } else {
      void *a = bins[31], *b = cur;
      void *mhead = NULL, **tail = &mhead;
      while (a && b) {
        if ((uintptr_t)a < (uintptr_t)b) {
          *tail = a; tail = (void **)a; a = *(void **)a;
        } else {
          *tail = b; tail = (void **)b; b = *(void **)b;
        }
      }
      *tail = a ? a : b;
      bins[31] = mhead;
    }
    p = next;
  }
  {
    void *res = NULL;
    for (i = 0; i < maxb; i++) {
      void *a = bins[i], *b = res;
      void *mhead = NULL, **tail = &mhead;
      if (!a) continue;
      while (a && b) {
        if ((uintptr_t)a < (uintptr_t)b) {
          *tail = a; tail = (void **)a; a = *(void **)a;
        } else {
          *tail = b; tail = (void **)b; b = *(void **)b;
        }
      }
      *tail = a ? a : b;
      res = mhead;
    }
    return res;
  }
}

/* Cold slab trim: return 100%-empty chunks back to g->allocf, keeping >= 1 warm chunk,
** and sort surviving freelists in ascending address order. */
void sj_slab_trim(global_State *g)
{
  SJSlabTrimEnt stack_ents[SJ_SLAB_TRIM_STACK];
  SJSlabTrimEnt *heap_ents = NULL;
  uint32_t heap_cap = 0;
  uint32_t cls;
  for (cls = 0; cls < SJ_SLAB_NCLASSES; cls++) {
    SJSlabBin *bin = &g->sj_slab.bins[cls];
    uint32_t slot_sz = sj_slab_cls2sz[cls];
    uint32_t trig = (65504u / slot_sz) * 2u;
    SJSlabTrimEnt *ents;
    uint32_t cap;
    SJSlabChunk *ch;
    uint32_t n = 0, i, j, gap, n_empty = 0;
    uintptr_t bump_addr = (bin->bump < bin->bump_end) ? (uintptr_t)bin->bump : 0;
    void *p, *new_head;
    uint32_t new_free;
    SJSlabChunk **pp;
#ifdef LUA_USE_ASSERT
    uint32_t expected_dropped = 0;
    uint32_t old_free_cnt = bin->free_cnt;
#endif
    if (bin->nchunks <= 1u || bin->free_cnt < trig) {
      if (bin->free_cnt >= 32u)
        bin->freelist = sj_slab_sort_list(bin->freelist);
      continue;
    }
    if (bin->nchunks <= SJ_SLAB_TRIM_STACK) {
      ents = stack_ents;
      cap = SJ_SLAB_TRIM_STACK;
    } else {
      if (bin->nchunks > heap_cap) {
        size_t old_bytes = (size_t)heap_cap * sizeof(SJSlabTrimEnt);
        size_t new_bytes = (size_t)bin->nchunks * sizeof(SJSlabTrimEnt);
        SJSlabTrimEnt *nb = (SJSlabTrimEnt *)g->allocf(g->allocd, heap_ents,
                                                       old_bytes, new_bytes);
        if (nb) {
          heap_ents = nb;
          heap_cap = bin->nchunks;
        }
      }
      if (heap_ents && heap_cap >= bin->nchunks) {
        ents = heap_ents;
        cap = heap_cap;
      } else {
        ents = stack_ents;
        cap = SJ_SLAB_TRIM_STACK;
      }
    }
    for (ch = G2GG(g)->sj_slab_chunks[cls]; ch != NULL && n < cap; ch = ch->next) {
      uintptr_t lo = (uintptr_t)((char *)ch + sizeof(SJSlabChunk));
      uintptr_t hi = lo + (uintptr_t)ch->total_slots * slot_sz;
      ents[n].lo = lo;
      ents[n].hi = hi;
      ents[n].chunk = ch;
      ents[n].free_seen = 0;
      ents[n].is_bump = (bump_addr >= lo && bump_addr < hi) ? 1u : 0u;
      ents[n].empty = 0;
      n++;
    }
    if (n <= 1u)
      continue;
    /* Shell sort (Knuth 3h+1 gaps) by lo address ascending. */
    gap = 1u;
    while (gap < n / 3u)
      gap = gap * 3u + 1u;
    for (; gap > 0; gap /= 3u) {
      for (i = gap; i < n; i++) {
        SJSlabTrimEnt tmp = ents[i];
        for (j = i; j >= gap && ents[j - gap].lo > tmp.lo; j -= gap)
          ents[j] = ents[j - gap];
        ents[j] = tmp;
      }
    }
    /* Pass 1: count free slots per chunk. */
    for (p = bin->freelist; p != NULL; p = *(void **)p) {
      int32_t idx = sj_slab_trim_find(ents, n, (uintptr_t)p);
      if (idx >= 0)
        ents[idx].free_seen++;
    }
    for (i = 0; i < n; i++) {
      if (!ents[i].is_bump && ents[i].free_seen == ents[i].chunk->total_slots) {
        ents[i].empty = 1;
        n_empty++;
      }
    }
    if (n_empty == 0) {
      if (bin->free_cnt >= 32u)
        bin->freelist = sj_slab_sort_list(bin->freelist);
      continue;
    }
    /* Always keep at least 1 warm chunk in this size class. */
    if (n_empty >= bin->nchunks) {
      uint32_t keep = 0;
      uint32_t best_sz = 0;
      for (i = 0; i < n; i++) {
        uint32_t rsz = ents[i].chunk->chunk_size & ~SJ_SLAB_CHUNK_RESERVE;
        if (ents[i].empty && rsz >= best_sz) {
          best_sz = rsz;
          keep = i;
        }
      }
      ents[keep].empty = 0;
      n_empty--;
      if (n_empty == 0) {
        if (bin->free_cnt >= 32u)
          bin->freelist = sj_slab_sort_list(bin->freelist);
        continue;
      }
    }
#ifdef LUA_USE_ASSERT
    for (i = 0; i < n; i++) {
      if (ents[i].empty)
        expected_dropped += ents[i].chunk->total_slots;
    }
#endif
    /* Pass 2: rebuild freelist dropping all slots in empty chunks. */
    new_head = NULL;
    new_free = 0;
    p = bin->freelist;
    while (p != NULL) {
      void *next = *(void **)p;
      int32_t idx = sj_slab_trim_find(ents, n, (uintptr_t)p);
      if (idx >= 0 && ents[idx].empty) {
        /* Drop slot: its owning chunk is about to be freed. */
      } else {
        *(void **)p = new_head;
        new_head = p;
        new_free++;
      }
      p = next;
    }
    lj_assertG(old_free_cnt - new_free == expected_dropped,
               "slab trim slot count mismatch");
    bin->freelist = (new_free >= 32u) ? sj_slab_sort_list(new_head) : new_head;
    bin->free_cnt = new_free;
    /* Mark empty chunks with total_slots = 0 for O(N) unlink & free. */
    for (i = 0; i < n; i++) {
      if (ents[i].empty)
        ents[i].chunk->total_slots = 0;
    }
    pp = &G2GG(g)->sj_slab_chunks[cls];
    while ((ch = *pp) != NULL) {
      if (ch->total_slots == 0) {
        *pp = ch->next;
        bin->nchunks--;
#if LJ_TARGET_LINUX
        if (ch->chunk_size & SJ_SLAB_CHUNK_RESERVE) {
          GG_State *GG = G2GG(g);
          *(void **)ch = GG->sj_slab_res_free;
          GG->sj_slab_res_free = (void *)ch;
          GG->sj_slab_res_avail++;
        } else
#endif
        {
          g->allocf(g->allocd, ch, ch->chunk_size, 0);
        }
      } else {
        pp = &ch->next;
      }
    }
  }
#if LJ_TARGET_LINUX
  {
    GG_State *GG = G2GG(g);
    uint32_t target = GG->sj_slab_res_target_blks ? GG->sj_slab_res_target_blks : 64u;
    if (GG->sj_slab_res_total > 0 && GG->sj_slab_res_avail < target)
      sj_slab_reserve_grow(g, (size_t)(target - GG->sj_slab_res_avail) * SJ_SLAB_RESERVE_BLK, 0);
    if (GG->sj_slab_res_avail >= 4u)
      GG->sj_slab_res_free = sj_slab_sort_list(GG->sj_slab_res_free);
  }
#endif
  if (heap_ents)
    g->allocf(g->allocd, heap_ents, (size_t)heap_cap * sizeof(SJSlabTrimEnt), 0);
}

/* Free all slab chunks on state close; verify exact slot accounting under assert. */
void sj_slab_destroy(global_State *g)
{
  uint32_t cls;
  for (cls = 0; cls < SJ_SLAB_NCLASSES; cls++) {
    SJSlabBin *bin = &g->sj_slab.bins[cls];
    SJSlabChunk *ch = G2GG(g)->sj_slab_chunks[cls];
#ifdef LUA_USE_ASSERT
    {
      uint32_t slot_sz = sj_slab_cls2sz[cls];
      uint64_t total_slots = 0;
      uint64_t unbumped = (bin->bump_end > bin->bump)
                            ? (uint64_t)(bin->bump_end - bin->bump) / slot_sz
                            : 0;
      uint32_t counted_chunks = 0;
      SJSlabChunk *c;
      for (c = ch; c != NULL; c = c->next) {
        total_slots += c->total_slots;
        counted_chunks++;
      }
      lj_assertG(counted_chunks == bin->nchunks,
                 "slab class %u chunk count mismatch: %u vs %u",
                 cls, counted_chunks, bin->nchunks);
      lj_assertG((uint64_t)bin->free_cnt + unbumped == total_slots,
                 "slab class %u slot leak: free=%u unbumped=%llu total=%llu",
                 cls, bin->free_cnt, (unsigned long long)unbumped,
                 (unsigned long long)total_slots);
    }
#endif
    while (ch != NULL) {
      SJSlabChunk *next = ch->next;
      if (!(ch->chunk_size & SJ_SLAB_CHUNK_RESERVE))
        g->allocf(g->allocd, ch, ch->chunk_size, 0);
      ch = next;
    }
    G2GG(g)->sj_slab_chunks[cls] = NULL;
    bin->freelist = NULL;
    bin->bump = NULL;
    bin->bump_end = NULL;
    bin->free_cnt = 0;
    bin->nchunks = 0;
  }
#if LJ_TARGET_LINUX
  {
    GG_State *GG = G2GG(g);
    SJSlabSuper *sb = GG->sj_slab_res_supers;
    GG->sj_slab_res_supers = NULL;
    GG->sj_slab_res_free = NULL;
    GG->sj_slab_res_avail = 0;
    GG->sj_slab_res_total = 0;
    GG->sj_slab_res_enabled = 0;
    while (sb != NULL) {
      SJSlabSuper *next = sb->next;
      munmap(sb->base, sb->size);
      g->allocf(g->allocd, sb, sizeof(SJSlabSuper), 0);
      sb = next;
    }
  }
#endif
}
#endif

#ifdef STARVEJIT
LUA_API size_t starvejit_prefault_reserve(lua_State *L, size_t target_bytes)
{
#if defined(SJ_USE_SLAB) && LJ_TARGET_LINUX
  global_State *g;
  GG_State *GG;
  size_t avail_bytes;
  if (LJ_UNLIKELY(!L))
    return 0;
  g = G(L);
  GG = G2GG(g);
  GG->sj_slab_res_enabled = 1u;
  avail_bytes = (size_t)GG->sj_slab_res_avail * SJ_SLAB_RESERVE_BLK;
  if (target_bytes > avail_bytes) {
    size_t need = target_bytes - avail_bytes;
    while (need > 0) {
      size_t step = (need > SJ_SLAB_RESERVE_MAXREQ) ? SJ_SLAB_RESERVE_MAXREQ : need;
      uint32_t added = sj_slab_reserve_grow(g, step, (GG->sj_slab_res_total == 0));
      if (added == 0)
        break;
      {
        size_t got = (size_t)added * SJ_SLAB_RESERVE_BLK;
        need = (got >= need) ? 0 : (need - got);
      }
    }
  }
  return (size_t)GG->sj_slab_res_avail * SJ_SLAB_RESERVE_BLK;
#else
  UNUSED(L); UNUSED(target_bytes);
  return 0;
#endif
}
#endif

#ifdef STARVEJIT
static LJ_AINLINE void *mem_realloc_core(lua_State *L, void *p,
                                         GCSize osz, GCSize nsz,
                                         uint8_t atype, int do_sample)
{
  global_State *g = G(L);
  lj_assertG((osz == 0) == (p == NULL), "realloc API violation");
#ifdef SJ_USE_SLAB
  if (LJ_LIKELY(osz == 0)) {
    if (LJ_LIKELY((GCSize)(nsz - 1u) < (GCSize)SJ_SLAB_MAX_SIZE)) {
      p = sj_slab_alloc_fast(g, nsz);
      if (LJ_UNLIKELY(p == NULL))
        lj_err_mem(L);
    } else if (nsz > 0) {
      p = g->allocf(g->allocd, NULL, 0, nsz);
      if (LJ_UNLIKELY(p == NULL))
        lj_err_mem(L);
    }
  } else {
    int o_slab = ((GCSize)(osz - 1u) < (GCSize)SJ_SLAB_MAX_SIZE);
    int n_slab = ((GCSize)(nsz - 1u) < (GCSize)SJ_SLAB_MAX_SIZE);
    if (o_slab) {
      uint32_t ocls = sj_slab_sz2cls[(osz + 7u) >> 3];
      if (n_slab) {
        uint32_t ncls = sj_slab_sz2cls[(nsz + 7u) >> 3];
        if (ocls != ncls) {
          void *np = sj_slab_alloc_fast(g, nsz);
          SJSlabBin *obin = &g->sj_slab.bins[ocls];
          if (LJ_UNLIKELY(np == NULL))
            lj_err_mem(L);
          memcpy(np, p, (size_t)(osz < nsz ? osz : nsz));
          *(void **)p = obin->freelist;
          obin->freelist = p;
          obin->free_cnt++;
          p = np;
        }
      } else if (nsz == 0) {
        SJSlabBin *obin = &g->sj_slab.bins[ocls];
        *(void **)p = obin->freelist;
        obin->freelist = p;
        obin->free_cnt++;
        p = NULL;
      } else {
        void *np = g->allocf(g->allocd, NULL, 0, nsz);
        SJSlabBin *obin = &g->sj_slab.bins[ocls];
        if (LJ_UNLIKELY(np == NULL))
          lj_err_mem(L);
        memcpy(np, p, (size_t)osz);
        *(void **)p = obin->freelist;
        obin->freelist = p;
        obin->free_cnt++;
        p = np;
      }
    } else if (n_slab) {
      void *np = sj_slab_alloc_fast(g, nsz);
      if (LJ_UNLIKELY(np == NULL))
        lj_err_mem(L);
      memcpy(np, p, (size_t)nsz);
      g->allocf(g->allocd, p, osz, 0);
      p = np;
    } else {
      p = g->allocf(g->allocd, p, osz, nsz);
      if (LJ_UNLIKELY(p == NULL && nsz > 0))
        lj_err_mem(L);
    }
  }
#else
  p = g->allocf(g->allocd, p, osz, nsz);
  if (p == NULL && nsz > 0)
    lj_err_mem(L);
#endif
  lj_assertG((nsz == 0) == (p == NULL), "allocf API violation");
  lj_assertG(checkptrGC(p),
	     "allocated memory address %p outside required range", p);
  g->gc.total = (g->gc.total - osz) + nsz;
  if (do_sample && LJ_UNLIKELY(sj_prof_alloc_flag)) {
    if (nsz > osz)
      sj_prof_on_alloc(L, (size_t)(nsz - osz), atype);
  }
  return p;
}

void *lj_mem_realloc_t(lua_State *L, void *p, GCSize osz, GCSize nsz,
                       uint8_t atype)
{
  return mem_realloc_core(L, p, osz, nsz, atype, 1);
}

void *lj_mem_realloc_nosample(lua_State *L, void *p, GCSize osz, GCSize nsz)
{
  return mem_realloc_core(L, p, osz, nsz, SJ_PROF_ALLOC_OTHER, 0);
}

/* Call pluggable memory allocator to allocate or resize a fragment. */
void *lj_mem_realloc(lua_State *L, void *p, GCSize osz, GCSize nsz)
{
  return mem_realloc_core(L, p, osz, nsz, SJ_PROF_ALLOC_OTHER, 1);
}

void * LJ_FASTCALL lj_mem_newgco_t(lua_State *L, GCSize size, uint8_t atype)
{
  global_State *g = G(L);
  GCobj *o;
#ifdef SJ_USE_SLAB
  if (LJ_LIKELY((GCSize)(size - 1u) < (GCSize)SJ_SLAB_MAX_SIZE))
    o = (GCobj *)sj_slab_alloc_fast(g, size);
  else
#endif
    o = (GCobj *)g->allocf(g->allocd, NULL, 0, size);
  if (LJ_UNLIKELY(o == NULL))
    lj_err_mem(L);
  lj_assertG(checkptrGC(o),
	     "allocated memory address %p outside required range", o);
  g->gc.total += size;
  setgcrefr(o->gch.nextgc, g->gc.root);
  setgcref(g->gc.root, o);
  g->gcgen.young_objs++;
  newwhite(g, o);
  sj_prof_on_alloc(L, (size_t)size, atype);
  return o;
}

/* Allocate new GC object and link it to the root set. */
void * LJ_FASTCALL lj_mem_newgco(lua_State *L, GCSize size)
{
  return lj_mem_newgco_t(L, size, SJ_PROF_ALLOC_OTHER);
}
#else
/* Call pluggable memory allocator to allocate or resize a fragment. */
void *lj_mem_realloc(lua_State *L, void *p, GCSize osz, GCSize nsz)
{
  global_State *g = G(L);
  lj_assertG((osz == 0) == (p == NULL), "realloc API violation");
  p = g->allocf(g->allocd, p, osz, nsz);
  if (p == NULL && nsz > 0)
    lj_err_mem(L);
  lj_assertG((nsz == 0) == (p == NULL), "allocf API violation");
  lj_assertG(checkptrGC(p),
	     "allocated memory address %p outside required range", p);
  g->gc.total = (g->gc.total - osz) + nsz;
  return p;
}

/* Allocate new GC object and link it to the root set. */
void * LJ_FASTCALL lj_mem_newgco(lua_State *L, GCSize size)
{
  global_State *g = G(L);
  GCobj *o = (GCobj *)g->allocf(g->allocd, NULL, 0, size);
  if (o == NULL)
    lj_err_mem(L);
  lj_assertG(checkptrGC(o),
	     "allocated memory address %p outside required range", o);
  g->gc.total += size;
  setgcrefr(o->gch.nextgc, g->gc.root);
  setgcref(g->gc.root, o);
  g->gcgen.young_objs++;
  newwhite(g, o);
  return o;
}
#endif

/* Resize growable vector. */
void *lj_mem_grow(lua_State *L, void *p, MSize *szp, MSize lim, MSize esz)
{
  MSize sz = (*szp) << 1;
  if (sz < LJ_MIN_VECSZ)
    sz = LJ_MIN_VECSZ;
  if (sz > lim)
    sz = lim;
  p = lj_mem_realloc(L, p, (*szp)*esz, sz*esz);
  *szp = sz;
  return p;
}

