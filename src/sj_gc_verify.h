/*
** StarveJIT Verifier #5: Heap & GC Write-Barrier Graph Verifier
**
** Strictly compiled under #ifdef SJ_VERIFIER (zero production overhead).
** Hooks at:
**   1. End of atomic2() in lj_gc.c (after gc_clearweak, before white flip)
**   2. End of gc_minor() in lj_gc.c (after gc_clearweak, before minor sweep)
**   3. Start of close_state() in lj_state.c (before lj_func_closeuv / freeall)
**
** Verifies:
**   - Tri-color invariant: NO black (or surviving non-white at atomic/minor
**     safepoint) object may point to any white/dead child (excluding strempty
**     and weak GCROOT_FFI_FIN cdata keys).
**   - Root integrity: mainthread, vmthread, registry, g->gcroot[],
**     ctype_ctsG(g)->miscmap & ->L, SJShape key strings, template pool.
**   - Live trace & SJPIC integrity: every active trace in J->trace[1..N-1]
**     is marked non-white and all IR_KGC, startpt, link/nextroot/nextside,
**     and SJPIC hubs/anchors/entry_tr targets are valid and non-white.
**
** Environment knobs:
**   SJ_GC_VERIFY=0      disable verifier (default: 1 in SJ_VERIFIER builds)
**   SJ_GC_VERIFY_LOG=1  print summary counters at process exit
*/

#ifndef SJ_GC_VERIFY_H
#define SJ_GC_VERIFY_H

#ifdef SJ_VERIFIER

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum {
  SJ_GCV_POST_ATOMIC = 1,
  SJ_GCV_POST_MINOR  = 2,
  SJ_GCV_CLOSE_STATE = 3,
  SJ_GCV_MANUAL      = 4
};

typedef struct SJGCVerifyStats {
  uint64_t checks;
  uint64_t objs_walked;
  uint64_t edges_checked;
  uint64_t traces_checked;
  uint64_t failures;
} SJGCVerifyStats;

static SJGCVerifyStats g_sj_gcv_stats;
static int g_sj_gcv_inited = 0;
static int g_sj_gcv_enabled = 1;
static int g_sj_gcv_log = 0;
static int g_sj_gcv_nonfatal = 0;
static uint64_t g_sj_gcv_nonfatal_hits = 0;

static void sj_gcv_atexit(void)
{
  if (g_sj_gcv_log || g_sj_gcv_stats.failures > 0) {
    fprintf(stderr,
            "[SJ-GC-VERIFY] checks=%llu objs=%llu edges=%llu traces=%llu failures=%llu\n",
            (unsigned long long)g_sj_gcv_stats.checks,
            (unsigned long long)g_sj_gcv_stats.objs_walked,
            (unsigned long long)g_sj_gcv_stats.edges_checked,
            (unsigned long long)g_sj_gcv_stats.traces_checked,
            (unsigned long long)g_sj_gcv_stats.failures);
  }
}

static void sj_gcv_init_once(void)
{
  if (g_sj_gcv_inited) return;
  g_sj_gcv_inited = 1;
  {
    const char *e = getenv("SJ_GC_VERIFY");
    if (e && e[0] == '0' && e[1] == '\0') g_sj_gcv_enabled = 0;
    const char *l = getenv("SJ_GC_VERIFY_LOG");
    if (l && l[0] && l[0] != '0') g_sj_gcv_log = 1;
  }
  atexit(sj_gcv_atexit);
}

static const char *sj_gcv_mode_name(int mode)
{
  switch (mode) {
  case SJ_GCV_POST_ATOMIC: return "post_atomic";
  case SJ_GCV_POST_MINOR:  return "post_minor";
  case SJ_GCV_CLOSE_STATE: return "close_state";
  case SJ_GCV_MANUAL:      return "manual";
  default:                 return "unknown";
  }
}

static const char *sj_gcv_gct_name(uint8_t gct)
{
  switch (gct) {
  case (uint8_t)~LJ_TSTR:    return "str";
  case (uint8_t)~LJ_TUPVAL:  return "upval";
  case (uint8_t)~LJ_TTHREAD: return "thread";
  case (uint8_t)~LJ_TPROTO:  return "proto";
  case (uint8_t)~LJ_TFUNC:   return "func";
  case (uint8_t)~LJ_TTRACE:  return "trace";
  case (uint8_t)~LJ_TCDATA:  return "cdata";
  case (uint8_t)~LJ_TTAB:    return "tab";
  case (uint8_t)~LJ_TUDATA:  return "udata";
  default:                   return "INVALID";
  }
}

static int sj_gcv_valid_gct(uint8_t gct)
{
  return gct >= (uint8_t)~LJ_TSTR && gct <= (uint8_t)~LJ_TUDATA;
}

static void sj_gcv_fail(int mode, const char *kind,
                        const void *parent, uint8_t pgct, uint8_t pmark,
                        const char *edge,
                        const void *child, uint8_t cgct, uint8_t cmark)
{
  if (g_sj_gcv_nonfatal) {
    g_sj_gcv_nonfatal_hits++;
    return;
  }
  g_sj_gcv_stats.failures++;
  fprintf(stderr,
          "[SJ-GC-VERIFY FAIL] mode=%s kind=%s parent=%p(%s,m=0x%02x) "
          "edge=%s child=%p(%s,m=0x%02x)\n",
          sj_gcv_mode_name(mode), kind,
          parent, sj_gcv_gct_name(pgct), (unsigned)pmark,
          edge,
          child, sj_gcv_gct_name(cgct), (unsigned)cmark);
  fflush(stderr);
  abort();
}

static void sj_gcv_check_edge(global_State *g, int mode,
                              const void *parent, uint8_t pgct, uint8_t pmark,
                              const char *edge, GCobj *child)
{
  if (!child) return;
  g_sj_gcv_stats.edges_checked++;
  if (!sj_gcv_valid_gct(child->gch.gct)) {
    sj_gcv_fail(mode, "INVALID_CHILD_GCT",
                parent, pgct, pmark, edge,
                child, child->gch.gct, child->gch.marked);
    return;
  }
  if (child == obj2gco(&g->strempty))
    return;
  if (iswhite(child)) {
    sj_gcv_fail(mode, "TRICOLOR_WHITE_CHILD",
                parent, pgct, pmark, edge,
                child, child->gch.gct, child->gch.marked);
  }
}

static void sj_gcv_check_tv(global_State *g, int mode,
                            const void *parent, uint8_t pgct, uint8_t pmark,
                            const char *edge, cTValue *tv)
{
  if (tvisgcv(tv))
    sj_gcv_check_edge(g, mode, parent, pgct, pmark, edge, gcV(tv));
}

#if LJ_HASJIT
static void sj_gcv_check_trace(global_State *g, int mode, GCtrace *T,
                               int check_self_white, int check_children_white)
{
  jit_State *J = G2J(g);
  GCobj *to = obj2gco(T);
  IRRef ref;
  int check_tr_child;
  if (!T || T->traceno == 0) return;
  /* While LJ_GC_GEN_DEFERTRACE is set during GCSpropagate, lj_gc_barriertrace
  ** intentionally defers marking newly linked/stitched child traces until
  ** atomic1() clears DEFERTRACE and marks all surviving traces. A parent trace
  ** may still be black (e.g., reached from a yielded coroutine's stitched
  ** stack slot), so skip trace->trace white checks while DEFERTRACE is active.
  ** At POST_ATOMIC and POST_MINOR DEFERTRACE is always 0 -> full strict check.
  */
#ifdef STARVEJIT
  check_tr_child = check_children_white && !(g->gc.genflags & LJ_GC_GEN_DEFERTRACE);
#else
  check_tr_child = check_children_white;
#endif
  g_sj_gcv_stats.traces_checked++;
  if (!sj_gcv_valid_gct(to->gch.gct) || to->gch.gct != (uint8_t)~LJ_TTRACE) {
    sj_gcv_fail(mode, "CORRUPT_TRACE_GCT", T, to->gch.gct, to->gch.marked,
                "self", T, to->gch.gct, to->gch.marked);
    return;
  }
  if (check_self_white && iswhite(to)) {
    sj_gcv_fail(mode, "UNMARKED_LIVE_TRACE", NULL, 0, 0,
                "J->trace[]", T, to->gch.gct, to->gch.marked);
  }
  if (check_children_white) {
    for (ref = T->nk; ref < REF_TRUE; ref++) {
      IRIns *ir = &T->ir[ref];
      if (ir->o == IR_KGC) {
        sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                          "trace.IR_KGC", ir_kgc(ir));
      }
      if (irt_is64(ir->t) && ir->o != IR_KNULL)
        ref++;
    }
    if (gcref(T->startpt)) {
      sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                        "trace.startpt", gcref(T->startpt));
    }
#ifdef STARVEJIT
    if (gcref(T->sj_pic_anchor)) {
      sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                        "trace.sj_pic_anchor", gcref(T->sj_pic_anchor));
    }
#endif
  }
  if (T->link) {
    GCtrace *lt = (T->link < J->sizetrace) ? traceref(J, T->link) : NULL;
    if (!lt)
      sj_gcv_fail(mode, "DANGLING_TRACE_LINK", T, to->gch.gct, to->gch.marked,
                  "trace.link", (void *)(uintptr_t)T->link, 0, 0);
    else if (check_tr_child)
      sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                        "trace.link", obj2gco(lt));
  }
  if (T->nextroot) {
    GCtrace *nr = (T->nextroot < J->sizetrace) ? traceref(J, T->nextroot) : NULL;
    if (!nr)
      sj_gcv_fail(mode, "DANGLING_TRACE_NEXTROOT", T, to->gch.gct, to->gch.marked,
                  "trace.nextroot", (void *)(uintptr_t)T->nextroot, 0, 0);
    else if (check_tr_child)
      sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                        "trace.nextroot", obj2gco(nr));
  }
  if (T->nextside) {
    GCtrace *ns = (T->nextside < J->sizetrace) ? traceref(J, T->nextside) : NULL;
    if (!ns)
      sj_gcv_fail(mode, "DANGLING_TRACE_NEXTSIDE", T, to->gch.gct, to->gch.marked,
                  "trace.nextside", (void *)(uintptr_t)T->nextside, 0, 0);
    else if (check_tr_child)
      sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                        "trace.nextside", obj2gco(ns));
  }
#ifdef STARVEJIT
  {
    SJPIC *pic;
    for (pic = T->sj_pic; pic; pic = pic->next) {
      if (check_children_white && gcref(pic->first_anchor)) {
        sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                          "pic.first_anchor", gcref(pic->first_anchor));
      }
      if (pic->first_tr) {
        GCtrace *ft = (pic->first_tr < J->sizetrace) ? traceref(J, pic->first_tr) : NULL;
        if (!ft) {
          sj_gcv_fail(mode, "DANGLING_PIC_FIRST_TR", T, to->gch.gct, to->gch.marked,
                      "pic.first_tr", (void *)(uintptr_t)pic->first_tr, 0, 0);
        } else if (check_tr_child) {
          sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                            "pic.first_tr", obj2gco(ft));
        }
      }
      if (pic->bits) {
        uint32_t i, sz = 1u << pic->bits;
        for (i = 0; i < sz; i++) {
          if (check_children_white && pic->anchors && gcref(pic->anchors[i])) {
            sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                              "pic.anchors[]", gcref(pic->anchors[i]));
          }
          if (pic->entry_tr && pic->entry_tr[i]) {
            TraceNo tr = pic->entry_tr[i];
            GCtrace *et = (tr < J->sizetrace) ? traceref(J, tr) : NULL;
            if (!et) {
              sj_gcv_fail(mode, "DANGLING_PIC_ENTRY_TR", T, to->gch.gct, to->gch.marked,
                          "pic.entry_tr[]", (void *)(uintptr_t)tr, 0, 0);
            } else {
              if (check_tr_child) {
                sj_gcv_check_edge(g, mode, T, to->gch.gct, to->gch.marked,
                                  "pic.entry_tr[]", obj2gco(et));
              }
              if (pic->entries && pic->entries[i].target &&
                  pic->entries[i].target != et->mcode) {
                sj_gcv_fail(mode, "PIC_MCODE_MISMATCH", T, to->gch.gct, to->gch.marked,
                            "pic.entries[].target", et, obj2gco(et)->gch.gct,
                            obj2gco(et)->gch.marked);
              }
            }
          }
        }
      }
    }
  }
#endif
}
#endif

static void sj_gcv_check_object(global_State *g, int mode, GCobj *o,
                                int strict_all_nonwhite, int check_black)
{
  uint8_t gct = o->gch.gct;
  uint8_t mark = o->gch.marked;
  int check_edges;
  g_sj_gcv_stats.objs_walked++;
  if (!sj_gcv_valid_gct(gct)) {
    sj_gcv_fail(mode, "INVALID_OBJ_GCT", o, gct, mark, "self", o, gct, mark);
    return;
  }
  if (strict_all_nonwhite) {
    check_edges = !iswhite(o);
  } else {
    check_edges = check_black && isblack(o);
  }
  if (!check_edges) return;

  if (gct == (uint8_t)~LJ_TTAB) {
    GCtab *t = gco2tab(o);
    GCtab *mt = tabref(t->metatable);
#if LJ_HASFFI
    int is_ffi_fin = (gcref(g->gcroot[GCROOT_FFI_FIN]) == o);
#else
    int is_ffi_fin = 0;
#endif
    if (mt)
      sj_gcv_check_edge(g, mode, o, gct, mark, "tab.metatable", obj2gco(mt));
    /* Weak tables are kept gray (never black) during normal marking, and at
    ** post_atomic/post_minor gc_clearweak has already cleared dead entries
    ** (except GCROOT_FFI_FIN weak cdata keys whose values remain strong). */
#if defined(STARVEJIT) && LJ_GC64
    if (sj_tab_is_shaped(t)) {
      SJShape *sh = sj_tab_shape(t);
      TValue *slots = tvref(t->array);
      uint32_t i, nk = sh->nkeys;
      for (i = 0; i < nk; i++)
        sj_gcv_check_tv(g, mode, o, gct, mark, "tab.shaped_slot", &slots[i]);
      return;
    }
#endif
    {
      MSize i, asize = t->asize;
      for (i = 0; i < asize; i++)
        sj_gcv_check_tv(g, mode, o, gct, mark, "tab.array", arrayslot(t, i));
    }
    if (t->hmask > 0) {
      Node *node = noderef(t->node);
      MSize i, hmask = t->hmask;
      for (i = 0; i <= hmask; i++) {
        Node *n = &node[i];
        if (!tvisnil(&n->val)) {
          if (tvisnil(&n->key))
            sj_gcv_fail(mode, "NIL_KEY_NONNIL_VAL", o, gct, mark,
                        "tab.hash.key", NULL, 0, 0);
          if (!is_ffi_fin)
            sj_gcv_check_tv(g, mode, o, gct, mark, "tab.hash.key", &n->key);
          sj_gcv_check_tv(g, mode, o, gct, mark, "tab.hash.val", &n->val);
        }
      }
    }
  } else if (gct == (uint8_t)~LJ_TUPVAL) {
    GCupval *uv = gco2uv(o);
    if (uv->closed) {
      sj_gcv_check_tv(g, mode, o, gct, mark, "upval.closed_tv", &uv->tv);
    } else if (strict_all_nonwhite && isgray(o)) {
      sj_gcv_check_tv(g, mode, o, gct, mark, "upval.open_tv", uvval(uv));
    }
  } else if (gct == (uint8_t)~LJ_TFUNC) {
    GCfunc *fn = gco2func(o);
    if (tabref(fn->c.env))
      sj_gcv_check_edge(g, mode, o, gct, mark, "func.env", obj2gco(tabref(fn->c.env)));
    if (isluafunc(fn)) {
      GCproto *pt = funcproto(fn);
      uint32_t i;
      sj_gcv_check_edge(g, mode, o, gct, mark, "func.proto", obj2gco(pt));
      for (i = 0; i < fn->l.nupvalues; i++) {
        GCobj *uvo = gcref(fn->l.uvptr[i]);
        if (!uvo) {
          sj_gcv_fail(mode, "NULL_FUNC_UV", o, gct, mark, "func.l.uvptr[]", NULL, 0, 0);
        } else {
          sj_gcv_check_edge(g, mode, o, gct, mark, "func.l.uvptr[]", uvo);
        }
      }
    } else {
      uint32_t i;
      for (i = 0; i < fn->c.nupvalues; i++)
        sj_gcv_check_tv(g, mode, o, gct, mark, "func.c.upvalue[]", &fn->c.upvalue[i]);
    }
  } else if (gct == (uint8_t)~LJ_TPROTO) {
    GCproto *pt = gco2pt(o);
    ptrdiff_t i;
    sj_gcv_check_edge(g, mode, o, gct, mark, "proto.chunkname",
                      obj2gco(proto_chunkname(pt)));
    for (i = -(ptrdiff_t)pt->sizekgc; i < 0; i++)
      sj_gcv_check_edge(g, mode, o, gct, mark, "proto.kgc[]", proto_kgc(pt, i));
#ifdef STARVEJIT
    if (pt->kext) {
      MSize k;
      for (k = 0; k < pt->sizekext; k++)
        sj_gcv_check_tv(g, mode, o, gct, mark, "proto.kext[]", &pt->kext[k]);
    }
#endif
#if LJ_HASJIT
    if (pt->trace) {
      jit_State *J = G2J(g);
      GCtrace *T = (pt->trace < J->sizetrace) ? traceref(J, pt->trace) : NULL;
      if (!T) {
        sj_gcv_fail(mode, "DANGLING_PROTO_TRACE", o, gct, mark,
                    "proto.trace", (void *)(uintptr_t)pt->trace, 0, 0);
#ifdef STARVEJIT
      } else if (!(g->gc.genflags & LJ_GC_GEN_DEFERTRACE)) {
#else
      } else {
#endif
        sj_gcv_check_edge(g, mode, o, gct, mark, "proto.trace", obj2gco(T));
      }
    }
#endif
  } else if (gct == (uint8_t)~LJ_TUDATA) {
    GCudata *ud = gco2ud(o);
    if (tabref(ud->metatable))
      sj_gcv_check_edge(g, mode, o, gct, mark, "udata.metatable",
                        obj2gco(tabref(ud->metatable)));
    if (tabref(ud->env))
      sj_gcv_check_edge(g, mode, o, gct, mark, "udata.env",
                        obj2gco(tabref(ud->env)));
  } else if (gct == (uint8_t)~LJ_TTHREAD) {
    if (strict_all_nonwhite) {
      lua_State *th = gco2th(o);
      TValue *tv, *top = th->top;
      if (tabref(th->env))
        sj_gcv_check_edge(g, mode, o, gct, mark, "thread.env",
                          obj2gco(tabref(th->env)));
      for (tv = tvref(th->stack) + 1 + LJ_FR2; tv < top; tv++)
        sj_gcv_check_tv(g, mode, o, gct, mark, "thread.stack", tv);
    }
  } else if (gct == (uint8_t)~LJ_TTRACE) {
#if LJ_HASJIT
    sj_gcv_check_trace(g, mode, gco2trace(o), strict_all_nonwhite, 1);
#endif
  }
}

static void sj_gc_verify_graph(global_State *g, int mode)
{
  GCobj *o;
  int strict_all_nonwhite;
  int check_black;

  sj_gcv_init_once();
  if (!g_sj_gcv_enabled && !g_sj_gcv_nonfatal) return;

  g_sj_gcv_stats.checks++;
  strict_all_nonwhite = (mode == SJ_GCV_POST_ATOMIC || mode == SJ_GCV_POST_MINOR);
  check_black = strict_all_nonwhite ||
                (g->gc.state == GCSpropagate || g->gc.state == GCStrmark ||
                 g->gc.state == GCSseparate ||
                 (g->gc.state == GCSpause && (g->gc.genflags & LJ_GC_GEN_ACTIVE)));

  /* 1. Verify global roots at atomic/minor safepoints. */
  if (strict_all_nonwhite) {
    uint32_t i;
    sj_gcv_check_edge(g, mode, g, 0, 0, "mainthread", obj2gco(mainthread(g)));
    sj_gcv_check_edge(g, mode, g, 0, 0, "mainthread.env",
                      obj2gco(tabref(mainthread(g)->env)));
    sj_gcv_check_edge(g, mode, g, 0, 0, "vmthread", obj2gco(vmthread(g)));
    sj_gcv_check_tv(g, mode, g, 0, 0, "registrytv", &g->registrytv);
    for (i = 0; i < GCROOT_MAX; i++) {
      if (gcref(g->gcroot[i]))
        sj_gcv_check_edge(g, mode, g, 0, 0, "gcroot[]", gcref(g->gcroot[i]));
    }
#if LJ_HASFFI
    if (ctype_ctsG(g)) {
      if (ctype_ctsG(g)->L)
        sj_gcv_check_edge(g, mode, g, 0, 0, "cts.L", obj2gco(ctype_ctsG(g)->L));
      if (ctype_ctsG(g)->miscmap)
        sj_gcv_check_edge(g, mode, g, 0, 0, "cts.miscmap",
                          obj2gco(ctype_ctsG(g)->miscmap));
    }
#endif
#if defined(STARVEJIT) && LJ_GC64
    if (g->sj_tpl_pool) {
      for (i = 0; i < g->sj_tpl_count; i++) {
        if (g->sj_tpl_pool[i].gc_tpl)
          sj_gcv_check_edge(g, mode, g, 0, 0, "sj_tpl_pool.gc_tpl",
                            obj2gco(g->sj_tpl_pool[i].gc_tpl));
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
            sj_gcv_check_edge(g, mode, g, 0, 0, "sj_shape.keys[]",
                              obj2gco(sh->keys[k]));
          for (k = 0; k < sh->trans_cap; k++) {
            if (sh->trans[k].key)
              sj_gcv_check_edge(g, mode, g, 0, 0, "sj_shape.trans[].key",
                                obj2gco(sh->trans[k].key));
          }
        }
      }
    }
#endif
  }

  /* 2. Walk main GC object list (g->gc.root). */
  for (o = gcref(g->gc.root); o != NULL; o = gcnext(o))
    sj_gcv_check_object(g, mode, o, strict_all_nonwhite, check_black);

  /* 3. Walk userdata list (mainthread->nextgc). */
  for (o = gcref(mainthread(g)->nextgc); o != NULL; o = gcnext(o))
    sj_gcv_check_object(g, mode, o, strict_all_nonwhite, check_black);

  /* 4. Walk mmudata circular list (pending finalizers). */
  {
    GCobj *mmroot = gcref(g->gc.mmudata);
    if (mmroot) {
      GCobj *u = mmroot;
      do {
        u = gcnext(u);
        sj_gcv_check_object(g, mode, u, strict_all_nonwhite, check_black);
      } while (u != mmroot);
    }
  }

  /* 5. Walk open upvalue doubly-linked chain (g->uvhead). */
  {
    GCupval *uv;
    for (uv = uvnext(&g->uvhead); uv != &g->uvhead; uv = uvnext(uv)) {
      if (uvprev(uvnext(uv)) != uv || uvnext(uvprev(uv)) != uv) {
        sj_gcv_fail(mode, "BROKEN_UVHEAD_CHAIN", uv, (uint8_t)~LJ_TUPVAL,
                    uv->marked, "uvhead", uvnext(uv), 0, 0);
        break;
      }
      sj_gcv_check_object(g, mode, obj2gco(uv), strict_all_nonwhite, check_black);
    }
  }

  /* 6. Walk active trace array J->trace[1..sizetrace-1]. */
#if LJ_HASJIT
  {
    jit_State *J = G2J(g);
    TraceNo i, N = J->sizetrace;
    for (i = 1; i < N; i++) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        int check_ch = strict_all_nonwhite ||
                       (check_black && isblack(obj2gco(T)));
        sj_gcv_check_trace(g, mode, T, strict_all_nonwhite, check_ch);
      }
    }
  }
#endif
}

void sj_gc_verify_close(global_State *g)
{
  sj_gc_verify_graph(g, SJ_GCV_CLOSE_STATE);
}

/* Verifier-only C API entrypoint for deterministic self-tests. */
int sj_gc_verify_run(lua_State *L, int nonfatal)
{
  global_State *g = G(L);
  int prev_nf = g_sj_gcv_nonfatal;
  uint64_t hits;
  g_sj_gcv_nonfatal = nonfatal ? 1 : 0;
  g_sj_gcv_nonfatal_hits = 0;
  sj_gc_verify_graph(g, SJ_GCV_MANUAL);
  hits = g_sj_gcv_nonfatal_hits;
  g_sj_gcv_nonfatal = prev_nf;
  return (int)hits;
}

#endif /* SJ_VERIFIER */
#endif /* SJ_GC_VERIFY_H */
