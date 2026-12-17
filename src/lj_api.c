/*
** Public Lua/C API.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Major portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#define lj_api_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_debug.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_func.h"
#include "lj_udata.h"
#include "lj_meta.h"
#include "lj_state.h"
#include "lj_bc.h"
#include "lj_frame.h"
#include "lj_trace.h"
#ifdef STARVEJIT
#include "lj_ffrecord.h"
#endif
#if defined(STARVEJIT) && LJ_HASJIT
#include <stdio.h>
#include "lj_dispatch.h"
#include "lj_mcode.h"
#include "lj_mjit.h"
#include "sj_profiler.h"
#endif
#include "lj_vm.h"
#include "lj_strscan.h"
#include "lj_strfmt.h"
#include "luajit.h"

/* -- Common helper functions --------------------------------------------- */

#define lj_checkapi_slot(idx) \
  lj_checkapi((idx) <= (L->top - L->base), "stack slot %d out of range", (idx))

#if defined(STARVEJIT) && LJ_HASJIT
#if defined(__GNUC__) || defined(__clang__)
#define sj_caller_retaddr()	__builtin_return_address(0)
#elif defined(_MSC_VER)
#define sj_caller_retaddr()	_ReturnAddress()
#else
#define sj_caller_retaddr()	((void *)0)
#endif

/* Cold-path stack-slot protection for unexpected C-API re-entry from a
** Direct-Bridge leaf (IR_CALLXS) while a Tier-2 trace is live
** (jit_base != NULL && !sj_in_jit_ccall). During a trace, L->top can sit
** inside the active frame (e.g. BASE_OnTick + 2), so the first lua_rawgeti /
** lua_push* / lua_pcall would overwrite live SNAP_NORESTORE slots like
** ITERN's (for state) at BASE[3] with callback objects or FRAME_CP (0x25).
** Advance L->top safely above the live frame & trace topslot ceiling on the
** cold path only (zero instructions added to the IR_CALLXS hot path).
*/
static MSize sj_direct_reentry_compute_safe_slots(lua_State *L,
                                                  global_State *g, TValue *jb)
{
  MSize safe_slots = 0;
  /* 1. Active Lua frame at jit_base. */
  if (jb > tvref(L->stack) + LJ_FR2) {
    cTValue *frame = jb - 1;
    GCobj *o = frame_gc(frame);
    if (o && o->gch.gct == ~LJ_TFUNC && isluafunc(&o->fn))
      safe_slots = (MSize)funcproto(&o->fn)->framesize;
  }
  /* 2. Active compiled trace's topslot + all snapshots + startpt framesize. */
  if (g->vmstate > 0) {
    jit_State *J = G2J(g);
    TraceNo tn = (TraceNo)g->vmstate;
    if (tn < J->sizetrace) {
      GCtrace *T = traceref(J, tn);
      if (T) {
        SnapNo s;
        if ((MSize)T->topslot > safe_slots)
          safe_slots = (MSize)T->topslot;
        for (s = 0; s < T->nsnap; s++) {
          if ((MSize)T->snap[s].topslot > safe_slots)
            safe_slots = (MSize)T->snap[s].topslot;
        }
        if (gcref(T->startpt)) {
          MSize sfsz = (MSize)gco2pt(gcref(T->startpt))->framesize;
          if (sfsz > safe_slots)
            safe_slots = sfsz;
        }
      }
    }
  }
  /* Conservative margin above all live frame/trace slots. */
  return safe_slots + 4u;
}

static LJ_NOINLINE void sj_direct_reentry_guard_top_slow(lua_State *L)
{
  global_State *g = G(L);
  TValue *jb;
  TValue *safe_top;
  MSize safe_slots;
  /* Only guard the thread currently executing the trace. */
  if (g->sj_in_jit_ccall || L != gco2th(gcref(g->cur_L)))
    return;
  if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0))
    sj_state_sync_and_relocate_deferred(L);
  jb = tvref(g->jit_base);
  if (!jb)
    return;
  if (L->base != jb && L->top - jb >= LUAI_MAXCSTACK)
    L->top = jb;
  L->base = jb;
  safe_slots = sj_direct_reentry_compute_safe_slots(L, g, jb);
  safe_top = jb + safe_slots;
  g->sj_ccall_need_flush = 1;
  if (L->top < safe_top) {
    /* Ensure stack capacity before advancing L->top (resizestack relocates jb). */
    if (safe_top >= tvref(L->maxstack)) {
      MSize need = (MSize)(safe_top - tvref(L->maxstack)) + LUA_MINSTACK + 4u;
      lj_state_growstack(L, need);
      jb = tvref(g->jit_base);
      L->base = jb;
      safe_top = jb + safe_slots;
    }
    L->top = safe_top;
    if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0))
      sj_state_set_deferred_safe_top(L, (MSize)(safe_top - tvref(L->stack)));
  }
}

static LJ_NOINLINE int sj_direct_reentry_guard_top_cp_slow(lua_State *L)
{
  global_State *g = G(L);
  TValue *jb;
  TValue *safe_top;
  MSize safe_slots;
  if (g->sj_in_jit_ccall || L != gco2th(gcref(g->cur_L)))
    return LUA_OK;
  if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0))
    sj_state_sync_and_relocate_deferred(L);
  jb = tvref(g->jit_base);
  if (!jb)
    return LUA_OK;
  if (L->base != jb && L->top - jb >= LUAI_MAXCSTACK)
    L->top = jb;
  L->base = jb;
  safe_slots = sj_direct_reentry_compute_safe_slots(L, g, jb);
  safe_top = jb + safe_slots;
  g->sj_ccall_need_flush = 1;
  if (L->top < safe_top) {
    if (safe_top >= tvref(L->maxstack)) {
      MSize need = (MSize)(safe_top - tvref(L->maxstack)) + LUA_MINSTACK + 4u;
      int status;
      /* Place L->top at the reserved error slot above maxstack so any OOM/stkov
      ** error pushed by lj_state_cpgrowstack never clobbers live trace slots. */
      if (L->top < tvref(L->maxstack))
        L->top = tvref(L->maxstack);
      status = lj_state_cpgrowstack(L, need);
      if (LJ_UNLIKELY(status != LUA_OK))
        return status;
      jb = tvref(g->jit_base);
      L->base = jb;
      safe_top = jb + safe_slots;
    }
    L->top = safe_top;
    if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0))
      sj_state_set_deferred_safe_top(L, (MSize)(safe_top - tvref(L->stack)));
  }
  return LUA_OK;
}

static LJ_AINLINE int sj_direct_reentry_guard_top_cp(lua_State *L)
{
  global_State *g = G(L);
  if (LJ_UNLIKELY(tvref(g->jit_base) != NULL && !g->sj_in_jit_ccall))
    return sj_direct_reentry_guard_top_cp_slow(L);
  return LUA_OK;
}

static LJ_NOINLINE void sj_push_err_tv_nothrow(lua_State *api_L, cTValue *err_tv)
{
  if (api_L->top >= tvref(api_L->maxstack)) {
    if (lj_state_cpgrowstack(api_L, 1) != LUA_OK) {
      api_L->top--;
      setnilV(api_L->top);
    }
  }
  {
    TValue *stend = tvref(api_L->stack) + api_L->stacksize;
    if (LJ_UNLIKELY(api_L->top >= stend))
      api_L->top = stend - 1;
  }
  copyTV(api_L, api_L->top, err_tv);
  api_L->top++;
}

static LJ_NOINLINE int sj_direct_reentry_prepare_cur_cp(lua_State *api_L,
                                                        int pop_slots)
{
  global_State *g = G(api_L);
  lua_State *cur_L;
  int status;
  if (g->sj_in_jit_ccall || tvref(g->jit_base) == NULL ||
      gcref(g->cur_L) == NULL)
    return LUA_OK;
  cur_L = gco2th(gcref(g->cur_L));
  status = sj_direct_reentry_guard_top_cp_slow(cur_L);
  if (LJ_UNLIKELY(status != LUA_OK)) {
    if (api_L != cur_L) {
      TValue err_tv;
      copyTV(api_L, &err_tv, cur_L->top - 1);
      if (pop_slots >= 0) {
        TValue *dst = api_L->top - pop_slots;
        cur_L->top--;
        setnilV(cur_L->top);
        lj_func_closeuv(api_L, dst);
        copyTV(api_L, dst, &err_tv);
        api_L->top = dst + 1;
      } else {
        sj_push_err_tv_nothrow(api_L, &err_tv);
        cur_L->top--;
        setnilV(cur_L->top);
      }
    }
    return status;
  }
  return LUA_OK;
}

static LJ_AINLINE void sj_direct_reentry_guard_top(lua_State *L)
{
  global_State *g = G(L);
  if (LJ_UNLIKELY(tvref(g->jit_base) != NULL && !g->sj_in_jit_ccall))
    sj_direct_reentry_guard_top_slow(L);
}

static LJ_AINLINE void sj_direct_reentry_guard_top_idx(lua_State *L, int *pidx)
{
  global_State *g = G(L);
  if (LJ_UNLIKELY(tvref(g->jit_base) != NULL && !g->sj_in_jit_ccall)) {
    TValue *base = (gcref(g->cur_L) != NULL && L == gco2th(gcref(g->cur_L)))
                     ? tvref(g->jit_base) : L->base;
    int idx = *pidx;
    if (idx < 0 && idx > LUA_REGISTRYINDEX && -idx <= L->top - base)
      *pidx = idx + (int)(L->top - base) + 1;
    sj_direct_reentry_guard_top_slow(L);
  }
}

static LJ_AINLINE void sj_direct_reentry_guard_top_idx2(lua_State *L,
                                                        int *pidx1, int *pidx2)
{
  global_State *g = G(L);
  if (LJ_UNLIKELY(tvref(g->jit_base) != NULL && !g->sj_in_jit_ccall)) {
    TValue *base = (gcref(g->cur_L) != NULL && L == gco2th(gcref(g->cur_L)))
                     ? tvref(g->jit_base) : L->base;
    ptrdiff_t topn = L->top - base;
    int idx1 = *pidx1, idx2 = *pidx2;
    if (idx1 < 0 && idx1 > LUA_REGISTRYINDEX && -idx1 <= topn)
      *pidx1 = idx1 + (int)topn + 1;
    if (idx2 < 0 && idx2 > LUA_REGISTRYINDEX && -idx2 <= topn)
      *pidx2 = idx2 + (int)topn + 1;
    sj_direct_reentry_guard_top_slow(L);
  }
}

static void sj_ccall_reenter_begin(lua_State *L, SJCCallReenterState *st,
                                   void *retaddr)
{
  global_State *g = G(L);
  st->active = 0;
  if (LJ_UNLIKELY(g->sj_recording_ccall)) {
    g->sj_ccall_reentered = 1;
    sj_ccall_blacklist(L, g->sj_active_ccall_fn);
  }
  if (LJ_UNLIKELY(g->sj_in_jit_ccall || tvref(g->jit_base) != NULL)) {
    jit_State *J = G2J(g);
    SJDirectReentryCB fire_cb = NULL;
    if (!g->sj_in_jit_ccall && gcref(g->cur_L) != NULL) {
      /* Ensure outer trace thread cur_L has raised L->top above live trace
      ** slots BEFORE capturing st->jit_base and st->saved_stack so both come
      ** from the same post-growth stack allocation generation. */
      sj_direct_reentry_guard_top_slow(gco2th(gcref(g->cur_L)));
    } else if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0 &&
                           gcref(g->cur_L) != NULL)) {
      sj_state_sync_and_relocate_deferred(gco2th(gcref(g->cur_L)));
    }
    st->active = 1;
    st->vmstate = g->vmstate;
    st->jit_base = g->jit_base;
    st->jit_flags = J->flags;
    st->prev_ccall_traceno = g->sj_ccall_traceno;
    st->prev_in_ccall = g->sj_in_jit_ccall;
    st->bumped_depth = 0;
    st->saved_force_exit = 0;
    st->safe_top_ofs = 0;
    st->saved_active_fn = NULL;
    if (g->sj_in_jit_ccall) {
      if (g->vmstate > 0)
        g->sj_ccall_traceno = (uint32_t)g->vmstate;
      st->was_direct = 0;
      st->saved_L = gcref(g->sj_active_ccall_L)
                      ? gco2th(gcref(g->sj_active_ccall_L))
                      : gco2th(gcref(g->cur_L));
      st->saved_stack = NULL;
      st->saved_gc_threshold = 0;
      sj_ccall_blacklist(L, g->sj_active_ccall_fn);
      g->sj_ccall_force_exit = 1;
      g->sj_in_jit_ccall = 0;
    } else {
      /* Defensive guard: unexpected Lua C-API re-entry from a direct leaf C call
      ** while a Tier-2 trace is live (jit_base != NULL, sj_in_jit_ccall == 0).
      ** Bump sj_ccall_depth so trace flush/eviction/stitch/GC defer safely until
      ** the outer trace exits, arm deferred flush so the offending trace is
      ** evicted on exit, emit a one-shot diagnostic warning (+ optional host cb),
      ** clear sj_active_ccall_fn so nested API calls cannot blacklist a stale
      ** GCfunc*, and suppress GC across re-entry.
      */
      TValue *jb = tvref(g->jit_base);
      MSize safe_slots;
      TValue *safe_top;
      st->was_direct = 1;
      st->saved_L = gco2th(gcref(g->cur_L));
      if (jb)
        st->saved_L->base = jb;
      st->saved_stack = tvref(st->saved_L->stack);
      safe_slots = sj_direct_reentry_compute_safe_slots(st->saved_L, g, jb);
      safe_top = jb + safe_slots;
      if (safe_top < st->saved_L->base)
        safe_top = st->saved_L->base;
      st->safe_top_ofs = (safe_top > st->saved_stack)
                           ? (MSize)(safe_top - st->saved_stack) : 0;
      st->saved_active_fn = g->sj_active_ccall_fn;
      st->saved_force_exit = g->sj_ccall_force_exit;
      g->sj_active_ccall_fn = NULL;
      g->sj_ccall_need_flush = 1;
      if (LJ_UNLIKELY(!G2GG(g)->sj_direct_reentry_warned)) {
        G2GG(g)->sj_direct_reentry_warned = 1;
        fire_cb = G2GG(g)->sj_direct_reentry_cb;
        fprintf(stderr,
                "[StarveJIT] WARNING: unexpected Lua C-API re-entry from direct leaf "
                "(vmstate=%d, L=%p, cur_L=%p, base=%p, top=%p, jit_base=%p, top_ofs=%ld, ra=%p)\n",
                (int)g->vmstate, (void *)L, (void *)st->saved_L,
                (void *)st->saved_L->base, (void *)st->saved_L->top,
                (void *)jb, (long)(st->saved_L->top - jb), retaddr);
        fflush(stderr);
      }
      if (g->sj_ccall_depth == 0) {
        st->saved_gc_threshold = g->sj_saved_gc_threshold;
        g->sj_saved_gc_threshold = g->gc.threshold;
      } else {
        st->saved_gc_threshold = g->gc.threshold;
      }
      g->gc.threshold = LJ_MAX_MEM;
      if (g->sj_ccall_depth < 255u) {
        g->sj_ccall_depth++;
        st->bumped_depth = 1;
      }
    }
    setvmstate(g, INTERP);
    setmref(g->jit_base, NULL);
    J->flags &= ~JIT_F_ON;
    lj_dispatch_update(g, 0);
    if (LJ_UNLIKELY(fire_cb != NULL))
      fire_cb(L, retaddr);
  }
}

static void sj_ccall_reenter_end(lua_State *L, SJCCallReenterState *st)
{
  if (LJ_UNLIKELY(st->active)) {
    global_State *g = G(L);
    jit_State *J = G2J(g);
    g->vmstate = st->vmstate;
    /* Restore outer cur_L (lj_vm_resume overwrites cur_L with the coroutine)
    ** and relocate jit_base against saved_L->stack in case re-entry grew it.
    */
    setgcref(g->cur_L, obj2gco(st->saved_L));
    {
      TValue *cur_st = tvref(st->saved_L->stack);
      if (st->was_direct) {
        if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0 &&
                        sj_state_has_deferred_for(st->saved_L))) {
          TValue *p = st->saved_L->top;
          TValue *min_p = cur_st + st->safe_top_ofs;
          TValue *pend = cur_st + st->saved_L->stacksize;
          if (p < min_p) p = min_p;
          while (p < pend)
            setnilV(p++);
          sj_state_set_deferred_safe_top(st->saved_L, st->safe_top_ofs);
        }
        setmref(g->jit_base,
                (TValue *)((char *)tvref(st->jit_base) +
                           ((char *)cur_st - (char *)st->saved_stack)));
        if (st->bumped_depth && g->sj_ccall_depth > 0)
          g->sj_ccall_depth--;
        g->sj_active_ccall_fn = st->saved_active_fn;
        if (g->sj_ccall_depth == 0) {
          g->gc.threshold = g->sj_saved_gc_threshold;
          g->sj_saved_gc_threshold = st->saved_gc_threshold;
          g->sj_ccall_force_exit = st->saved_force_exit;
        } else {
          g->gc.threshold = st->saved_gc_threshold;
          g->sj_ccall_force_exit = 1;
        }
        /* Keep g->sj_ccall_need_flush armed because g->jit_base is restored
        ** non-NULL (outer trace is still on the C stack); lj_trace_exit or
        ** vm_exit_interp will flush safely as soon as the trace exits.
        */
      } else {
        setmref(g->jit_base,
                (TValue *)((char *)g->sj_saved_jit_base +
                           ((char *)cur_st - (char *)g->sj_saved_stack)));
      }
    }
    J->flags = st->jit_flags;
    lj_dispatch_update(g, 0);
    g->sj_ccall_traceno = st->prev_ccall_traceno;
    g->sj_in_jit_ccall = st->prev_in_ccall;
  }
}

void lj_api_direct_reentry_guard_top(lua_State *L)
{
  sj_direct_reentry_guard_top(L);
}

void lj_api_ccall_reenter_begin(lua_State *L, SJCCallReenterState *st,
                                void *retaddr)
{
  sj_ccall_reenter_begin(L, st, retaddr);
}

void lj_api_ccall_reenter_end(lua_State *L, SJCCallReenterState *st)
{
  sj_ccall_reenter_end(L, st);
}

static void sj_api_vm_call(lua_State *L, TValue *base, int nresults,
                           void *retaddr)
{
  global_State *g = G(L);
  lj_gc_mark_fin_dirty(g);
  if (LJ_UNLIKELY(g->sj_nccalls >= g->sj_nccalls_lim))
    lj_err_cstkov(L);
  if (LJ_UNLIKELY(g->sj_recording_ccall || g->sj_in_jit_ccall ||
                  tvref(g->jit_base) != NULL)) {
    SJCCallReenterState st;
    ptrdiff_t base_ofs = savestack(L, base);
    sj_ccall_reenter_begin(L, &st, retaddr);
    base = restorestack(L, base_ofs);
    if (st.active) {
      uint32_t prev_ncc = g->sj_nccalls, prev_mjc = g->sj_mjit_cdepth;
      int status;
      g->sj_nccalls = prev_ncc + 1;
      status = lj_vm_pcall(L, base, nresults, 0);
      g->sj_nccalls = prev_ncc;
      g->sj_mjit_cdepth = prev_mjc;
      if (prev_ncc < LUAI_MAXCCALLS) g->sj_nccalls_lim = LUAI_MAXCCALLS;
      sj_ccall_reenter_end(L, &st);
      if (status)
        lj_err_throw(L, status);
      return;
    }
  }
  g->sj_nccalls++;
  lj_vm_call_api(L, base, nresults);
  if (g->sj_nccalls > 0) g->sj_nccalls--;
  if (g->sj_nccalls < LUAI_MAXCCALLS) g->sj_nccalls_lim = LUAI_MAXCCALLS;
}
#else
#define sj_caller_retaddr()		((void *)0)
#define sj_direct_reentry_guard_top(L)			((void)0)
#define sj_direct_reentry_guard_top_idx(L, pidx)	((void)0)
#define sj_direct_reentry_guard_top_idx2(L, p1, p2)	((void)0)
static void sj_api_vm_call(lua_State *L, TValue *base, int nresults,
                           void *retaddr)
{
  UNUSED(retaddr);
  lj_gc_mark_fin_dirty(G(L));
#ifdef STARVEJIT
  {
    global_State *g = G(L);
    if (LJ_UNLIKELY(g->sj_nccalls >= g->sj_nccalls_lim))
      lj_err_cstkov(L);
    g->sj_nccalls++;
    lj_vm_call_api(L, base, nresults);
    if (g->sj_nccalls > 0) g->sj_nccalls--;
    if (g->sj_nccalls < LUAI_MAXCCALLS) g->sj_nccalls_lim = LUAI_MAXCCALLS;
    return;
  }
#endif
  lj_vm_call(L, base, nresults);
}
#endif

static LJ_NOINLINE TValue *index2adr_pseudo(lua_State *L, int idx)
{
  if (idx == LUA_GLOBALSINDEX) {
    TValue *o = &G(L)->tmptv;
    settabV(L, o, tabref(L->env));
    return o;
  } else if (idx == LUA_REGISTRYINDEX) {
    return registry(L);
  } else if (idx == LUA_ENVIRONINDEX) {
    GCfunc *fn = curr_func(L);
    TValue *o = &G(L)->tmptv;
    settabV(L, o, (fn->c.gct == ~LJ_TFUNC && !isluafunc(fn))
                    ? tabref(fn->c.env) : tabref(L->env));
    return o;
  } else {
    GCfunc *fn = curr_func(L);
    lj_checkapi(fn->c.gct == ~LJ_TFUNC && !isluafunc(fn),
		"calling frame is not a C function");
    idx = LUA_GLOBALSINDEX - idx;
    return idx <= fn->c.nupvalues ? &fn->c.upvalue[idx-1] : niltv(L);
  }
}

static LJ_AINLINE TValue *index2adr(lua_State *L, int idx)
{
  if (idx > 0) {
    TValue *o = L->base + (idx - 1);
    return o < L->top ? o : niltv(L);
  } else if (LJ_LIKELY(idx > LUA_REGISTRYINDEX)) {
    lj_checkapi(idx != 0 && -idx <= L->top - L->base,
		"bad stack slot %d", idx);
    return L->top + idx;
  } else {
    return index2adr_pseudo(L, idx);
  }
}

static LJ_AINLINE TValue *index2adr_check(lua_State *L, int idx)
{
  TValue *o = index2adr(L, idx);
  lj_checkapi(o != niltv(L), "invalid stack slot %d", idx);
  return o;
}

static LJ_AINLINE TValue *index2adr_stack(lua_State *L, int idx)
{
  if (idx > 0) {
    TValue *o = L->base + (idx - 1);
    if (LJ_LIKELY(o < L->top)) {
      return o;
    } else {
      lj_checkapi(0, "invalid stack slot %d", idx);
      return niltv(L);
    }
  } else {
    lj_checkapi(idx != 0 && -idx <= L->top - L->base,
		"invalid stack slot %d", idx);
    return L->top + idx;
  }
}

static GCtab *getcurrenv(lua_State *L)
{
  GCfunc *fn = curr_func(L);
  return fn->c.gct == ~LJ_TFUNC ? tabref(fn->c.env) : tabref(L->env);
}

/* -- Miscellaneous API functions ----------------------------------------- */

LUA_API int lua_status(lua_State *L)
{
  return L->status;
}

static LJ_AINLINE int api_checkstack(lua_State *L, int size)
{
  if (size > LUAI_MAXCSTACK)
    return 0;  /* Stack overflow. */
#if defined(STARVEJIT) && LJ_HASJIT
  if (LJ_UNLIKELY(sj_direct_reentry_guard_top_cp(L) != LUA_OK)) {
    L->top--;
    setnilV(L->top);
    return 0;
  }
#else
  sj_direct_reentry_guard_top(L);
#endif
  if ((L->top - L->base + size) > LUAI_MAXCSTACK) {
    return 0;  /* Stack overflow. */
  } else if (size > 0) {
    int avail = (int)(mref(L->maxstack, TValue) - L->top);
    if (LJ_UNLIKELY(size > avail) &&
	lj_state_cpgrowstack(L, (MSize)(size - avail)) != LUA_OK) {
      L->top--;
#ifdef STARVEJIT
      setnilV(L->top);
#endif
      return 0;  /* Out of memory. */
    }
  }
  return 1;
}

LUA_API int lua_checkstack(lua_State *L, int size)
{
  return api_checkstack(L, size);
}

LUALIB_API void luaL_checkstack(lua_State *L, int size, const char *msg)
{
  if (LJ_UNLIKELY(!api_checkstack(L, size)))
    lj_err_callerv(L, LJ_ERR_STKOVM, msg);
}

LUA_API void lua_xmove(lua_State *L, lua_State *to, int n)
{
  TValue *f, *t;
  if (L == to) return;
  lj_gc_mark_fin_dirty(G(L));
  lj_checkapi_slot(n);
  lj_checkapi(G(L) == G(to), "move across global states");
  sj_direct_reentry_guard_top(to);
  lj_state_checkstack(to, (MSize)n);
  f = L->top;
  t = to->top = to->top + n;
  while (--n >= 0) copyTV(to, --t, --f);
  L->top = f;
}

LUA_API const lua_Number *lua_version(lua_State *L)
{
  static const lua_Number version = LUA_VERSION_NUM;
  UNUSED(L);
  return &version;
}

/* -- Stack manipulation -------------------------------------------------- */

LUA_API int lua_gettop(lua_State *L)
{
  sj_direct_reentry_guard_top(L);
  return (int)(L->top - L->base);
}

LUA_API void lua_settop(lua_State *L, int idx)
{
  if (idx >= 0) {
    lj_checkapi(idx <= tvref(L->maxstack) - L->base, "bad stack slot %d", idx);
    if (L->base + idx > L->top) {
      if (L->base + idx >= tvref(L->maxstack))
	lj_state_growstack(L, (MSize)idx - (MSize)(L->top - L->base));
      do { setnilV(L->top++); } while (L->top < L->base + idx);
    } else {
      L->top = L->base + idx;
    }
  } else {
    lj_checkapi(-(idx+1) <= (L->top - L->base), "bad stack slot %d", idx);
    L->top += idx+1;  /* Shrinks top (idx < 0). */
  }
}

LUA_API void lua_remove(lua_State *L, int idx)
{
  TValue *top = L->top;
  TValue *p = (LJ_LIKELY(idx == 1 && L->base < top))
		? L->base : index2adr_stack(L, idx);
  while (++p < top) copyTV(L, p-1, p);
  L->top = top - 1;
}

LUA_API void lua_insert(lua_State *L, int idx)
{
  TValue *top = L->top;
  TValue *q, *p = index2adr_stack(L, idx);
  for (q = top; q > p; q--) copyTV(L, q, q-1);
  copyTV(L, p, top);
}

static void copy_slot(lua_State *L, TValue *f, int idx)
{
  if (idx <= LUA_REGISTRYINDEX)
    lj_gc_mark_fin_dirty(G(L));
  if (idx == LUA_GLOBALSINDEX) {
    lj_checkapi(tvistab(f), "stack slot %d is not a table", idx);
    /* NOBARRIER: A thread (i.e. L) is never black. */
    setgcref(L->env, obj2gco(tabV(f)));
  } else if (idx == LUA_ENVIRONINDEX) {
    GCfunc *fn = curr_func(L);
    if (fn->c.gct != ~LJ_TFUNC)
      lj_err_msg(L, LJ_ERR_NOENV);
    lj_checkapi(tvistab(f), "stack slot %d is not a table", idx);
    setgcref(fn->c.env, obj2gco(tabV(f)));
    lj_gc_barrier(L, fn, f);
  } else {
    TValue *o = index2adr_check(L, idx);
    copyTV(L, o, f);
    if (idx < LUA_GLOBALSINDEX)  /* Need a barrier for upvalues. */
      lj_gc_barrier(L, curr_func(L), f);
  }
}

LUA_API void lua_replace(lua_State *L, int idx)
{
  lj_checkapi_slot(1);
  copy_slot(L, L->top - 1, idx);
  L->top--;
}

LUA_API void lua_copy(lua_State *L, int fromidx, int toidx)
{
  copy_slot(L, index2adr(L, fromidx), toidx);
}

LUA_API void lua_pushvalue(lua_State *L, int idx)
{
  sj_direct_reentry_guard_top_idx(L, &idx);
  copyTV(L, L->top, index2adr(L, idx));
  incr_top(L);
}

/* -- Stack getters ------------------------------------------------------- */

static LJ_AINLINE int api_type(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  if (tvisnumber(o)) {
    return LUA_TNUMBER;
#if LJ_64 && !LJ_GC64
  } else if (tvislightud(o)) {
    return LUA_TLIGHTUSERDATA;
#endif
  } else if (o == niltv(L)) {
    return LUA_TNONE;
  } else {  /* Magic internal/external tag conversion. ORDER LJ_T */
    uint32_t t = ~itype(o);
#if LJ_64
    int tt = (int)((U64x(75a06,98042110) >> 4*t) & 15u);
#else
    int tt = (int)(((t < 8 ? 0x98042110u : 0x75a06u) >> 4*(t&7)) & 15u);
#endif
    lj_assertL(tt != LUA_TNIL || tvisnil(o), "bad tag conversion");
    return tt;
  }
}

LUA_API int lua_type(lua_State *L, int idx)
{
  return api_type(L, idx);
}

LUALIB_API void luaL_checktype(lua_State *L, int idx, int tt)
{
  if (LJ_UNLIKELY(api_type(L, idx) != tt))
    lj_err_argt(L, idx, tt);
}

LUALIB_API void luaL_checkany(lua_State *L, int idx)
{
  if (index2adr(L, idx) == niltv(L))
    lj_err_arg(L, idx, LJ_ERR_NOVAL);
}

LUA_API const char *lua_typename(lua_State *L, int t)
{
  UNUSED(L);
  return lj_obj_typename[t+1];
}

LUA_API int lua_iscfunction(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
#ifdef STARVEJIT
  return tvisfunc(o) && (!isluafunc(funcV(o)) || islibluafunc(funcV(o)));
#else
  return tvisfunc(o) && !isluafunc(funcV(o));
#endif
}

LUA_API int lua_isnumber(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  return (tvisnumber(o) || (tvisstr(o) && lj_strscan_number(strV(o), &tmp)));
}

LUA_API int lua_isstring(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  return (tvisstr(o) || tvisnumber(o));
}

LUA_API int lua_isuserdata(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  return (tvisudata(o) || tvislightud(o));
}

LUA_API int lua_rawequal(lua_State *L, int idx1, int idx2)
{
  cTValue *o1 = index2adr(L, idx1);
  cTValue *o2 = index2adr(L, idx2);
  return (o1 == niltv(L) || o2 == niltv(L)) ? 0 : lj_obj_equal(o1, o2);
}

LUA_API int lua_equal(lua_State *L, int idx1, int idx2)
{
  cTValue *o1 = index2adr(L, idx1);
  cTValue *o2 = index2adr(L, idx2);
  if (tvisint(o1) && tvisint(o2)) {
    return intV(o1) == intV(o2);
  } else if (tvisnumber(o1) && tvisnumber(o2)) {
    return numberVnum(o1) == numberVnum(o2);
  } else if (itype(o1) != itype(o2)) {
    return 0;
  } else if (tvispri(o1)) {
    return o1 != niltv(L) && o2 != niltv(L);
#if LJ_64 && !LJ_GC64
  } else if (tvislightud(o1)) {
    return o1->u64 == o2->u64;
#endif
  } else if (gcrefeq(o1->gcr, o2->gcr)) {
    return 1;
  } else if (!tvistabud(o1)) {
    return 0;
  } else {
    TValue *base;
    sj_direct_reentry_guard_top_idx2(L, &idx1, &idx2);
    o1 = index2adr(L, idx1);
    o2 = index2adr(L, idx2);
    base = lj_meta_equal(L, gcV(o1), gcV(o2), 0);
    if ((uintptr_t)base <= 1) {
      return (int)(uintptr_t)base;
    } else {
      L->top = base+2;
      sj_api_vm_call(L, base, 1+1, sj_caller_retaddr());
      L->top -= 2+LJ_FR2;
      return tvistruecond(L->top+1+LJ_FR2);
    }
  }
}

LUA_API int lua_lessthan(lua_State *L, int idx1, int idx2)
{
  cTValue *o1 = index2adr(L, idx1);
  cTValue *o2 = index2adr(L, idx2);
  if (o1 == niltv(L) || o2 == niltv(L)) {
    return 0;
  } else if (tvisint(o1) && tvisint(o2)) {
    return intV(o1) < intV(o2);
  } else if (tvisnumber(o1) && tvisnumber(o2)) {
    return numberVnum(o1) < numberVnum(o2);
  } else {
    TValue *base;
    sj_direct_reentry_guard_top_idx2(L, &idx1, &idx2);
    o1 = index2adr(L, idx1);
    o2 = index2adr(L, idx2);
    base = lj_meta_comp(L, o1, o2, 0);
    if ((uintptr_t)base <= 1) {
      return (int)(uintptr_t)base;
    } else {
      L->top = base+2;
      sj_api_vm_call(L, base, 1+1, sj_caller_retaddr());
      L->top -= 2+LJ_FR2;
      return tvistruecond(L->top+1+LJ_FR2);
    }
  }
}

LUA_API lua_Number lua_tonumber(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  if (LJ_LIKELY(tvisnumber(o)))
    return numberVnum(o);
  else if (tvisstr(o) && lj_strscan_numL(L, strV(o), &tmp))
    return numV(&tmp);
  else
    return 0;
}

LUA_API lua_Number lua_tonumberx(lua_State *L, int idx, int *ok)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  if (LJ_LIKELY(tvisnumber(o))) {
    if (ok) *ok = 1;
    return numberVnum(o);
  } else if (tvisstr(o) && lj_strscan_numL(L, strV(o), &tmp)) {
    if (ok) *ok = 1;
    return numV(&tmp);
  } else {
    if (ok) *ok = 0;
    return 0;
  }
}

LUALIB_API lua_Number luaL_checknumber(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  if (LJ_LIKELY(tvisnumber(o)))
    return numberVnum(o);
  else if (!(tvisstr(o) && lj_strscan_numL(L, strV(o), &tmp)))
    lj_err_argt(L, idx, LUA_TNUMBER);
  return numV(&tmp);
}

LUALIB_API lua_Number luaL_optnumber(lua_State *L, int idx, lua_Number def)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  if (LJ_LIKELY(tvisnumber(o)))
    return numberVnum(o);
  else if (tvisnil(o))
    return def;
  else if (!(tvisstr(o) && lj_strscan_numL(L, strV(o), &tmp)))
    lj_err_argt(L, idx, LUA_TNUMBER);
  return numV(&tmp);
}

LUA_API lua_Integer lua_tointeger(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  lua_Number n;
  if (LJ_LIKELY(tvisint(o))) {
    return intV(o);
  } else if (LJ_LIKELY(tvisnum(o))) {
    n = numV(o);
  } else {
    if (!(tvisstr(o) && lj_strscan_number(strV(o), &tmp)))
      return 0;
    if (tvisint(&tmp))
      return intV(&tmp);
    n = numV(&tmp);
  }
  return lj_num2int_type(n, lua_Integer);
}

LUA_API lua_Integer lua_tointegerx(lua_State *L, int idx, int *ok)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  lua_Number n;
  if (LJ_LIKELY(tvisint(o))) {
    if (ok) *ok = 1;
    return intV(o);
  } else if (LJ_LIKELY(tvisnum(o))) {
    n = numV(o);
  } else {
    if (!(tvisstr(o) && lj_strscan_number(strV(o), &tmp))) {
      if (ok) *ok = 0;
      return 0;
    }
    if (tvisint(&tmp)) {
      if (ok) *ok = 1;
      return intV(&tmp);
    }
    n = numV(&tmp);
  }
  if (ok) *ok = 1;
  return lj_num2int_type(n, lua_Integer);
}

LUALIB_API lua_Integer luaL_checkinteger(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  lua_Number n;
  if (LJ_LIKELY(tvisint(o))) {
    return intV(o);
  } else if (LJ_LIKELY(tvisnum(o))) {
    n = numV(o);
  } else {
    if (!(tvisstr(o) && lj_strscan_number(strV(o), &tmp)))
      lj_err_argt(L, idx, LUA_TNUMBER);
    if (tvisint(&tmp))
      return (lua_Integer)intV(&tmp);
    n = numV(&tmp);
  }
  return lj_num2int_type(n, lua_Integer);
}

LUALIB_API lua_Integer luaL_optinteger(lua_State *L, int idx, lua_Integer def)
{
  cTValue *o = index2adr(L, idx);
  TValue tmp;
  lua_Number n;
  if (LJ_LIKELY(tvisint(o))) {
    return intV(o);
  } else if (LJ_LIKELY(tvisnum(o))) {
    n = numV(o);
  } else if (tvisnil(o)) {
    return def;
  } else {
    if (!(tvisstr(o) && lj_strscan_number(strV(o), &tmp)))
      lj_err_argt(L, idx, LUA_TNUMBER);
    if (tvisint(&tmp))
      return (lua_Integer)intV(&tmp);
    n = numV(&tmp);
  }
  return lj_num2int_type(n, lua_Integer);
}

LUA_API int lua_toboolean(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  return tvistruecond(o);
}

static LJ_AINLINE const char *api_tolstring(lua_State *L, int idx, size_t *len)
{
  TValue *o = index2adr(L, idx);
  GCstr *s;
  if (LJ_LIKELY(tvisstr(o))) {
    s = strV(o);
  } else if (tvisnumber(o)) {
    lj_gc_check(L);
    o = index2adr(L, idx);  /* GC may move the stack. */
    s = lj_strfmt_number(L, o);
    setstrV(L, o, s);
  } else {
    if (len != NULL) *len = 0;
    return NULL;
  }
  if (len != NULL) *len = s->len;
  return strdata(s);
}

LUA_API const char *lua_tolstring(lua_State *L, int idx, size_t *len)
{
  return api_tolstring(L, idx, len);
}

LUALIB_API const char *luaL_checklstring(lua_State *L, int idx, size_t *len)
{
  TValue *o = index2adr(L, idx);
  GCstr *s;
  if (LJ_LIKELY(tvisstr(o))) {
    s = strV(o);
  } else if (tvisnumber(o)) {
    lj_gc_check(L);
    o = index2adr(L, idx);  /* GC may move the stack. */
    s = lj_strfmt_number(L, o);
    setstrV(L, o, s);
  } else {
    lj_err_argt(L, idx, LUA_TSTRING);
  }
  if (len != NULL) *len = s->len;
  return strdata(s);
}

LUALIB_API const char *luaL_optlstring(lua_State *L, int idx,
				       const char *def, size_t *len)
{
  TValue *o = index2adr(L, idx);
  GCstr *s;
  if (LJ_LIKELY(tvisstr(o))) {
    s = strV(o);
  } else if (tvisnil(o)) {
    if (len != NULL) *len = def ? strlen(def) : 0;
    return def;
  } else if (tvisnumber(o)) {
    lj_gc_check(L);
    o = index2adr(L, idx);  /* GC may move the stack. */
    s = lj_strfmt_number(L, o);
    setstrV(L, o, s);
  } else {
    lj_err_argt(L, idx, LUA_TSTRING);
  }
  if (len != NULL) *len = s->len;
  return strdata(s);
}

LUALIB_API int luaL_checkoption(lua_State *L, int idx, const char *def,
				const char *const lst[])
{
  ptrdiff_t i;
  const char *s = api_tolstring(L, idx, NULL);
  if (s == NULL && (s = def) == NULL)
    lj_err_argt(L, idx, LUA_TSTRING);
  for (i = 0; lst[i]; i++)
    if (strcmp(lst[i], s) == 0)
      return (int)i;
  lj_err_argv(L, idx, LJ_ERR_INVOPTM, s);
}

static LJ_NOINLINE size_t objlen_slow(lua_State *L, int idx)
{
  TValue *o = index2adr(L, idx);
  if (tvistab(o)) {
    return (size_t)lj_tab_len(tabV(o));
  } else if (tvisstr(o)) {
    return strV(o)->len;
  } else if (tvisudata(o)) {
    return udataV(o)->len;
  } else if (tvisnumber(o)) {
    GCstr *s = lj_strfmt_number(L, o);
    setstrV(L, o, s);
    return s->len;
  } else {
    return 0;
  }
}

LUA_API size_t lua_objlen(lua_State *L, int idx)
{
  TValue *o;
  if (idx > 0) {
    o = L->base + (idx - 1);
    if (LJ_UNLIKELY(o >= L->top)) return 0;
  } else if (LJ_LIKELY(idx > LUA_REGISTRYINDEX)) {
    lj_checkapi(idx != 0 && -idx <= L->top - L->base,
		"bad stack slot %d", idx);
    o = L->top + idx;
  } else {
    return objlen_slow(L, idx);
  }
  if (LJ_LIKELY(tvistab(o))) {
    return (size_t)lj_tab_len(tabV(o));
  } else if (tvisstr(o)) {
    return strV(o)->len;
  } else if (tvisudata(o)) {
    return udataV(o)->len;
  } else if (LJ_UNLIKELY(tvisnumber(o))) {
    return objlen_slow(L, idx);
  } else {
    return 0;
  }
}

LUA_API lua_CFunction lua_tocfunction(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  if (tvisfunc(o)) {
    BCOp op = bc_op(*mref(funcV(o)->c.pc, BCIns));
    if (op == BC_FUNCC || op == BC_FUNCCW)
      return funcV(o)->c.f;
  }
  return NULL;
}

LUA_API void *lua_touserdata(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  if (tvisudata(o))
    return uddata(udataV(o));
  else if (tvislightud(o))
    return lightudV(G(L), o);
  else
    return NULL;
}

LUA_API lua_State *lua_tothread(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  return (!tvisthread(o)) ? NULL : threadV(o);
}

LUA_API const void *lua_topointer(lua_State *L, int idx)
{
  return lj_obj_ptr(G(L), index2adr(L, idx));
}

/* -- Stack setters (object creation) ------------------------------------- */

LUA_API void lua_pushnil(lua_State *L)
{
  sj_direct_reentry_guard_top(L);
  setnilV(L->top);
  incr_top(L);
}

LUA_API void lua_pushnumber(lua_State *L, lua_Number n)
{
  sj_direct_reentry_guard_top(L);
  setnumV(L->top, n);
  if (LJ_UNLIKELY(tvisnan(L->top)))
    setnanV(L->top);  /* Canonicalize injected NaNs. */
  incr_top(L);
}

LUA_API void lua_pushinteger(lua_State *L, lua_Integer n)
{
  sj_direct_reentry_guard_top(L);
  setintptrV(L->top, n);
  incr_top(L);
}

LUA_API void lua_pushlstring(lua_State *L, const char *str, size_t len)
{
  GCstr *s;
  sj_direct_reentry_guard_top(L);
  lj_gc_check(L);
  s = lj_str_new(L, str, len);
  setstrV(L, L->top, s);
  incr_top(L);
}

LUA_API void lua_pushstring(lua_State *L, const char *str)
{
  sj_direct_reentry_guard_top(L);
  if (str == NULL) {
    setnilV(L->top);
  } else {
    GCstr *s;
    lj_gc_check(L);
    s = lj_str_newz(L, str);
    setstrV(L, L->top, s);
  }
  incr_top(L);
}

LUA_API const char *lua_pushvfstring(lua_State *L, const char *fmt,
				     va_list argp)
{
  sj_direct_reentry_guard_top(L);
  lj_gc_check(L);
  return lj_strfmt_pushvf(L, fmt, argp);
}

LUA_API const char *lua_pushfstring(lua_State *L, const char *fmt, ...)
{
  const char *ret;
  va_list argp;
  sj_direct_reentry_guard_top(L);
  lj_gc_check(L);
  va_start(argp, fmt);
  ret = lj_strfmt_pushvf(L, fmt, argp);
  va_end(argp);
  return ret;
}

LUA_API void lua_pushcclosure(lua_State *L, lua_CFunction f, int n)
{
  GCfunc *fn;
  if (n == 0) {
    sj_direct_reentry_guard_top(L);
  } else {
    lj_checkapi_slot(n);
#if defined(STARVEJIT) && LJ_HASJIT
    if (LJ_UNLIKELY(tvref(G(L)->jit_base) != NULL && !G(L)->sj_in_jit_ccall))
      G(L)->sj_ccall_need_flush = 1;
#endif
  }
  lj_gc_mark_fin_dirty(G(L));
  lj_gc_check(L);
  lj_checkapi_slot(n);
  fn = lj_func_newC(L, (MSize)n, getcurrenv(L));
  fn->c.f = f;
  L->top -= n;
  while (n--)
    copyTV(L, &fn->c.upvalue[n], L->top+n);
  setfuncV(L, L->top, fn);
  lj_assertL(iswhite(obj2gco(fn)), "new GC object is not white");
  incr_top(L);
}

LUA_API void lua_pushboolean(lua_State *L, int b)
{
  sj_direct_reentry_guard_top(L);
  setboolV(L->top, (b != 0));
  incr_top(L);
}

LUA_API void lua_pushlightuserdata(lua_State *L, void *p)
{
  sj_direct_reentry_guard_top(L);
#if LJ_64
  p = lj_lightud_intern(L, p);
#endif
  setrawlightudV(L->top, p);
  incr_top(L);
}

LUA_API void lua_createtable(lua_State *L, int narray, int nrec)
{
  sj_direct_reentry_guard_top(L);
  lj_gc_check(L);
  settabV(L, L->top, lj_tab_new_ah(L, (uint32_t)narray, (uint32_t)nrec));
  incr_top(L);
}

LUALIB_API int luaL_newmetatable(lua_State *L, const char *tname)
{
  GCtab *regt = tabV(registry(L));
  TValue *tv;
  sj_direct_reentry_guard_top(L);
  lj_gc_mark_fin_dirty(G(L));
  tv = lj_tab_setstr(L, regt, lj_str_newz(L, tname));
  if (tvisnil(tv)) {
    GCtab *mt = lj_tab_new(L, 0, 1);
    settabV(L, tv, mt);
    settabV(L, L->top++, mt);
    lj_gc_anybarriert(L, regt);
    return 1;
  } else {
    copyTV(L, L->top++, tv);
    return 0;
  }
}

LUA_API int lua_pushthread(lua_State *L)
{
  sj_direct_reentry_guard_top(L);
  setthreadV(L, L->top, L);
  incr_top(L);
  return (mainthread(G(L)) == L);
}

LUA_API lua_State *lua_newthread(lua_State *L)
{
  lua_State *L1;
  sj_direct_reentry_guard_top(L);
  lj_gc_mark_fin_dirty(G(L));
  lj_gc_check(L);
  L1 = lj_state_new(L);
  setthreadV(L, L->top, L1);
  incr_top(L);
  return L1;
}

LUA_API void *lua_newuserdata(lua_State *L, size_t size)
{
  GCudata *ud;
  sj_direct_reentry_guard_top(L);
  lj_gc_check(L);
  if (size > LJ_MAX_UDATA)
    lj_err_msg(L, LJ_ERR_UDATAOV);
  ud = lj_udata_new(L, (MSize)size, getcurrenv(L));
  setudataV(L, L->top, ud);
  incr_top(L);
  return uddata(ud);
}

LUA_API void lua_concat(lua_State *L, int n)
{
  lj_checkapi_slot(n);
  if (n >= 2) {
    n--;
    do {
      TValue *top = lj_meta_cat(L, L->top-1, -n);
      if (top == NULL) {
	L->top -= n;
	break;
      }
      n -= (int)(L->top - (top - 2*LJ_FR2));
      L->top = top+2;
      sj_api_vm_call(L, top, 1+1, sj_caller_retaddr());
      L->top -= 1+LJ_FR2;
      copyTV(L, L->top-1, L->top+LJ_FR2);
    } while (--n > 0);
  } else if (n == 0) {  /* Push empty string. */
    sj_direct_reentry_guard_top(L);
    setstrV(L, L->top, &G(L)->strempty);
    incr_top(L);
  }
  /* else n == 1: nothing to do. */
}

/* -- Object getters ------------------------------------------------------ */

LUA_API void lua_gettable(lua_State *L, int idx)
{
  cTValue *t = index2adr_check(L, idx);
  cTValue *v = lj_meta_tget(L, t, L->top-1);
  if (v == NULL) {
    L->top += 2;
    sj_api_vm_call(L, L->top-2, 1+1, sj_caller_retaddr());
    L->top -= 2+LJ_FR2;
    v = L->top+1+LJ_FR2;
  }
  copyTV(L, L->top-1, v);
}

static LJ_AINLINE void api_getfield(lua_State *L, int idx, const char *k)
{
  cTValue *v, *t;
  TValue key;
  sj_direct_reentry_guard_top_idx(L, &idx);
  t = index2adr_check(L, idx);
  setstrV(L, &key, lj_str_newz(L, k));
  v = lj_meta_tget(L, t, &key);
  if (v == NULL) {
    L->top += 2;
    sj_api_vm_call(L, L->top-2, 1+1, sj_caller_retaddr());
    L->top -= 2+LJ_FR2;
    v = L->top+1+LJ_FR2;
  }
  copyTV(L, L->top, v);
  incr_top(L);
}

LUA_API void lua_getfield(lua_State *L, int idx, const char *k)
{
  api_getfield(L, idx, k);
}

LUA_API void lua_rawget(lua_State *L, int idx)
{
  cTValue *t = index2adr(L, idx);
  lj_checkapi(tvistab(t), "stack slot %d is not a table", idx);
  copyTV(L, L->top-1, lj_tab_get(L, tabV(t), L->top-1));
}

LUA_API void lua_rawgeti(lua_State *L, int idx, int n)
{
  cTValue *t;
  GCtab *tb;
  sj_direct_reentry_guard_top_idx(L, &idx);
  if (idx > 0) {
    t = L->base + (idx - 1);
    if (LJ_UNLIKELY(t >= L->top)) t = niltv(L);
  } else if (LJ_LIKELY(idx > LUA_REGISTRYINDEX)) {
    lj_checkapi(idx != 0 && -idx <= L->top - L->base,
		"bad stack slot %d", idx);
    t = L->top + idx;
  } else {
    t = index2adr(L, idx);
  }
  lj_checkapi(tvistab(t), "stack slot %d is not a table", idx);
  tb = tabV(t);
  if (LJ_LIKELY(inarray(tb, n))) {
    copyTV(L, L->top, arrayslot(tb, n));
  } else {
    cTValue *v = lj_tab_getinth(tb, n);
    if (v) {
      copyTV(L, L->top, v);
    } else {
      setnilV(L->top);
    }
  }
  incr_top(L);
}

static LJ_AINLINE GCtab *api_getmetatable(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  if (tvistab(o))
    return tabref(tabV(o)->metatable);
  else if (tvisudata(o))
    return tabref(udataV(o)->metatable);
  else
    return tabref(basemt_obj(G(L), o));
}

LUA_API int lua_getmetatable(lua_State *L, int idx)
{
  GCtab *mt;
  sj_direct_reentry_guard_top_idx(L, &idx);
  mt = api_getmetatable(L, idx);
  if (mt == NULL)
    return 0;
  settabV(L, L->top, mt);
  incr_top(L);
  return 1;
}

static LJ_AINLINE int api_getmetafield(lua_State *L, int idx, const char *field)
{
  GCtab *mt;
  sj_direct_reentry_guard_top_idx(L, &idx);
  mt = api_getmetatable(L, idx);
  if (mt != NULL) {
    cTValue *tv = lj_tab_getstr(mt, lj_str_newz(L, field));
    if (tv && !tvisnil(tv)) {
      copyTV(L, L->top, tv);
      incr_top(L);
      return 1;
    }
  }
  return 0;
}

LUALIB_API int luaL_getmetafield(lua_State *L, int idx, const char *field)
{
  return api_getmetafield(L, idx, field);
}

LUA_API void lua_getfenv(lua_State *L, int idx)
{
  cTValue *o;
  sj_direct_reentry_guard_top_idx(L, &idx);
  o = index2adr_check(L, idx);
  if (tvisfunc(o)) {
    settabV(L, L->top, tabref(funcV(o)->c.env));
  } else if (tvisudata(o)) {
    settabV(L, L->top, tabref(udataV(o)->env));
  } else if (tvisthread(o)) {
    settabV(L, L->top, tabref(threadV(o)->env));
  } else {
    setnilV(L->top);
  }
  incr_top(L);
}

LUA_API int lua_next(lua_State *L, int idx)
{
  cTValue *t = index2adr(L, idx);
  int more;
  lj_checkapi(tvistab(t), "stack slot %d is not a table", idx);
  more = lj_tab_next(tabV(t), L->top-1, L->top-1);
  if (more > 0) {
    incr_top(L);  /* Return new key and value slot. */
  } else if (!more) {  /* End of traversal. */
    L->top--;  /* Remove key slot. */
  } else {
    lj_err_msg(L, LJ_ERR_NEXTIDX);
  }
  return more;
}

LUA_API const char *lua_getupvalue(lua_State *L, int idx, int n)
{
  TValue *val;
  GCobj *o;
  const char *name;
  sj_direct_reentry_guard_top_idx(L, &idx);
  name = lj_debug_uvnamev(index2adr(L, idx), (uint32_t)(n-1), &val, &o);
  if (name) {
    copyTV(L, L->top, val);
    incr_top(L);
  }
  return name;
}

LUA_API void *lua_upvalueid(lua_State *L, int idx, int n)
{
  GCfunc *fn = funcV(index2adr(L, idx));
  n--;
  lj_checkapi((uint32_t)n < fn->l.nupvalues, "bad upvalue %d", n);
  return isluafunc(fn) ? (void *)gcref(fn->l.uvptr[n]) :
			 (void *)&fn->c.upvalue[n];
}

LUA_API void lua_upvaluejoin(lua_State *L, int idx1, int n1, int idx2, int n2)
{
  GCfunc *fn1 = funcV(index2adr(L, idx1));
  GCfunc *fn2 = funcV(index2adr(L, idx2));
  lj_gc_mark_fin_dirty(G(L));
  n1--; n2--;
  lj_checkapi(isluafunc(fn1), "stack slot %d is not a Lua function", idx1);
  lj_checkapi(isluafunc(fn2), "stack slot %d is not a Lua function", idx2);
  lj_checkapi((uint32_t)n1 < fn1->l.nupvalues, "bad upvalue %d", n1+1);
  lj_checkapi((uint32_t)n2 < fn2->l.nupvalues, "bad upvalue %d", n2+1);
  setgcrefr(fn1->l.uvptr[n1], fn2->l.uvptr[n2]);
  lj_gc_objbarrier(L, fn1, gcref(fn1->l.uvptr[n1]));
}

#ifdef STARVEJIT
static LJ_NOINLINE Node *sj_udmt_cache_fill(lua_State *L, const char *tname,
					    SJUdMtCache *ent)
{
  GCtab *regt = tabV(registry(L));
  GCstr *kstr = lj_str_newz(L, tname);
  cTValue *tv = lj_tab_getstr(regt, kstr);
  if (tv != NULL) {
    Node *n = (Node *)(void *)(uintptr_t)tv;
    if (n != &G(L)->nilnode) {
      ent->tname = tname;
      ent->slot = n;
    }
    return n;
  }
  return NULL;
}

static LJ_AINLINE int sj_udmt_name_ok(global_State *g, const char *tname,
				      const Node *n)
{
  if (LJ_LIKELY((uintptr_t)tname - g->sj_ro_start < g->sj_ro_size))
    return 1;
  return tvisstr(&n->key) && strcmp(tname, strdata(strV(&n->key))) == 0;
}

static LJ_AINLINE uint32_t sj_udmt_hash(const char *tname)
{
  return (uint32_t)(((uint64_t)(uintptr_t)tname * U64x(9e3779b9,7f4a7c15)) >> 58);
}

static LJ_AINLINE void *api_testudata(lua_State *L, int idx, const char *tname)
{
  cTValue *o = index2adr(L, idx);
  if (LJ_LIKELY(tvisudata(o))) {
    GCudata *ud = udataV(o);
    GCtab *mt = tabref(ud->metatable);
    if (LJ_LIKELY(mt != NULL)) {
      global_State *g = G(L);
      SJUdMtCache *ent = &g->sj_udmt_cache[sj_udmt_hash(tname)];
      Node *n = ent->slot;
      if (LJ_LIKELY(n != NULL && ent->tname == tname &&
		    sj_udmt_name_ok(g, tname, n))) {
#if LJ_GC64
	if (LJ_LIKELY(n->val.u64 ==
		      (((uint64_t)LJ_TTAB << 47) | (uint64_t)(uintptr_t)mt)))
	  return uddata(ud);
#else
	if (LJ_LIKELY(tvistab(&n->val) && tabV(&n->val) == mt))
	  return uddata(ud);
#endif
	return NULL;
      }
      n = sj_udmt_cache_fill(L, tname, ent);
      if (n != NULL && tvistab(&n->val) && tabV(&n->val) == mt)
	return uddata(ud);
    }
  }
  return NULL;  /* value is not a userdata with a metatable */
}
#else
static LJ_AINLINE void *api_testudata(lua_State *L, int idx, const char *tname)
{
  cTValue *o = index2adr(L, idx);
  if (tvisudata(o)) {
    GCudata *ud = udataV(o);
    cTValue *tv = lj_tab_getstr(tabV(registry(L)), lj_str_newz(L, tname));
    if (tv && tvistab(tv) && tabV(tv) == tabref(ud->metatable))
      return uddata(ud);
  }
  return NULL;  /* value is not a userdata with a metatable */
}
#endif

LUALIB_API void *luaL_testudata(lua_State *L, int idx, const char *tname)
{
  return api_testudata(L, idx, tname);
}

LUALIB_API void *luaL_checkudata(lua_State *L, int idx, const char *tname)
{
  void *p = api_testudata(L, idx, tname);
  if (LJ_UNLIKELY(!p)) lj_err_argtype(L, idx, tname);
  return p;
}

/* -- Object setters ------------------------------------------------------ */

LUA_API void lua_settable(lua_State *L, int idx)
{
  TValue *o;
  cTValue *t = index2adr_check(L, idx);
  lj_checkapi_slot(2);
  lj_gc_mark_fin_dirty(G(L));
  o = lj_meta_tsetv(L, t, L->top-2, L->top-1);
  if (o) {
    /* NOBARRIER: lj_meta_tsetv handled the checked table write barrier. */
    L->top -= 2;
    copyTV(L, o, L->top+1);
  } else {
    TValue *base = L->top;
    copyTV(L, base+2, base-3-2*LJ_FR2);
    L->top = base+3;
    sj_api_vm_call(L, base, 0+1, sj_caller_retaddr());
    L->top -= 3+LJ_FR2;
  }
}

LUA_API void lua_setfield(lua_State *L, int idx, const char *k)
{
  TValue *o;
  TValue key;
  cTValue *t = index2adr_check(L, idx);
  lj_checkapi_slot(1);
  lj_gc_mark_fin_dirty(G(L));
  setstrV(L, &key, lj_str_newz(L, k));
  o = lj_meta_tsetv(L, t, &key, L->top-1);
  if (o) {
    /* NOBARRIER: lj_meta_tsetv handled the checked table write barrier. */
    copyTV(L, o, --L->top);
  } else {
    TValue *base = L->top;
    copyTV(L, base+2, base-3-2*LJ_FR2);
    L->top = base+3;
    sj_api_vm_call(L, base, 0+1, sj_caller_retaddr());
    L->top -= 2+LJ_FR2;
  }
}

LUA_API void lua_rawset(lua_State *L, int idx)
{
  GCtab *t = tabV(index2adr(L, idx));
  TValue *dst, *key;
  lj_checkapi_slot(2);
  lj_gc_mark_fin_dirty(G(L));
  key = L->top-2;
  dst = lj_tab_set(L, t, key);
  copyTV(L, dst, key+1);
  if (!tvisnil(dst)) {
    lj_gc_barriert(L, t, key);
    lj_gc_barriert(L, t, dst);
  }
  L->top = key;
}

LUA_API void lua_rawseti(lua_State *L, int idx, int n)
{
  cTValue *tv;
  GCtab *t;
  TValue *dst, *src;
  lj_checkapi_slot(1);
  if (idx > 0) {
    tv = L->base + (idx - 1);
    if (LJ_UNLIKELY(tv >= L->top)) tv = niltv(L);
  } else if (LJ_LIKELY(idx > LUA_REGISTRYINDEX)) {
    lj_checkapi(idx != 0 && -idx <= L->top - L->base,
		"bad stack slot %d", idx);
    tv = L->top + idx;
  } else {
    tv = index2adr(L, idx);
  }
  lj_checkapi(tvistab(tv), "stack slot %d is not a table", idx);
  t = tabV(tv);
  lj_gc_mark_fin_dirty(G(L));
  src = L->top - 1;
  if (LJ_LIKELY(inarray(t, n))) {
    dst = arrayslot(t, n);
    copyTV(L, dst, src);
    if (LJ_UNLIKELY(isblack(obj2gco(t))))
      lj_gc_barriert(L, t, dst);
  } else {
    dst = lj_tab_setinth(L, t, n);
    copyTV(L, dst, src);
    if (LJ_UNLIKELY(isblack(obj2gco(t))))
      lj_gc_barriert(L, t, dst);
  }
  L->top = src;
}

static int api_setmetatable(lua_State *L, int idx)
{
  global_State *g;
  GCtab *mt;
  cTValue *o = index2adr_check(L, idx);
  lj_checkapi_slot(1);
  lj_gc_mark_fin_dirty(G(L));
  if (tvisnil(L->top-1)) {
    mt = NULL;
  } else {
    lj_checkapi(tvistab(L->top-1), "top stack slot is not a table");
    mt = tabV(L->top-1);
  }
  g = G(L);
#ifdef STARVEJIT
  if (mt) {
#if LJ_GC64
    if (sj_tab_is_shaped(mt))
      sj_tab_unshape(L, mt);
#endif
    sj_tab_mark_ever_mt(g, mt);
  }
#endif
  if (tvistab(o)) {
    GCtab *t = tabV(o);
#if defined(STARVEJIT) && LJ_GC64
    if (mt && sj_tab_is_shaped(t) && lj_meta_fastg(g, mt, MM_mode) != NULL)
      sj_tab_unshape(L, t);
#endif
    setgcref(t->metatable, obj2gco(mt));
    sj_tab_clear_nometa_index(t);
    if (mt) {
#ifdef STARVEJIT
      sj_tab_mark_oop_inst(g, t, mt);
#endif
      lj_gc_objbarriert(L, t, mt);
    }
  } else if (tvisudata(o)) {
    setgcref(udataV(o)->metatable, obj2gco(mt));
    if (mt)
      lj_gc_objbarrier(L, udataV(o), mt);
  } else {
    /* Flush cache, since traces specialize to basemt. But not during __gc. */
#if defined(STARVEJIT) && LJ_HASJIT
    if (LJ_UNLIKELY(g->sj_recording_ccall || g->sj_ccall_depth > 0)) {
      sj_ccall_blacklist(L, g->sj_active_ccall_fn);
      if (g->sj_recording_ccall) g->sj_ccall_reentered = 1;
      if (g->sj_ccall_depth > 0) g->sj_ccall_force_exit = 1;
    }
    if (LJ_UNLIKELY(sj_prof_vm_flag))
      sj_prof_set_flush_reason(G2J(g), SJ_PROF_FLUSH_BASEMT);
#endif
    if (lj_trace_flushall(L))
      lj_err_caller(L, LJ_ERR_NOGCMM);
    o = index2adr(L, idx);  /* Stack may have been reallocated. */
    if (tvisbool(o)) {
      /* NOBARRIER: basemt is a GC root. */
      setgcref(basemt_it(g, LJ_TTRUE), obj2gco(mt));
      setgcref(basemt_it(g, LJ_TFALSE), obj2gco(mt));
    } else {
      /* NOBARRIER: basemt is a GC root. */
      setgcref(basemt_obj(g, o), obj2gco(mt));
    }
  }
  L->top--;
  return 1;
}

LUA_API int lua_setmetatable(lua_State *L, int idx)
{
  return api_setmetatable(L, idx);
}

LUALIB_API void luaL_setmetatable(lua_State *L, const char *tname)
{
#ifdef STARVEJIT
  if (LJ_LIKELY(L->top > L->base)) {
    cTValue *o = L->top - 1;
    if (LJ_LIKELY(tvisudata(o) || tvistab(o))) {
      global_State *g = G(L);
      SJUdMtCache *ent = &g->sj_udmt_cache[sj_udmt_hash(tname)];
      Node *n = ent->slot;
      if (LJ_UNLIKELY(n == NULL || ent->tname != tname ||
		      !sj_udmt_name_ok(g, tname, n)))
	n = sj_udmt_cache_fill(L, tname, ent);
      if (LJ_LIKELY(n != NULL && tvistab(&n->val))) {
	GCtab *mt = tabV(&n->val);
	if (LJ_UNLIKELY(!(mt->sj_fb_voted & SJ_TAB_EVER_MT)))
	  sj_tab_mark_ever_mt(g, mt);
	o = L->top - 1;
	lj_gc_mark_fin_dirty(g);
	if (tvisudata(o)) {
	  setgcref(udataV(o)->metatable, obj2gco(mt));
	  lj_gc_objbarrier(L, udataV(o), mt);
	} else {
	  setgcref(tabV(o)->metatable, obj2gco(mt));
	  sj_tab_clear_nometa_index(tabV(o));
	  sj_tab_mark_oop_inst(g, tabV(o), mt);
	  lj_gc_objbarriert(L, tabV(o), mt);
	}
	return;
      }
    }
  }
#endif
  api_getfield(L, LUA_REGISTRYINDEX, tname);
  api_setmetatable(L, -2);
}

LUA_API int lua_setfenv(lua_State *L, int idx)
{
  cTValue *o = index2adr_check(L, idx);
  GCtab *t;
  lj_checkapi_slot(1);
  lj_gc_mark_fin_dirty(G(L));
  lj_checkapi(tvistab(L->top-1), "top stack slot is not a table");
  t = tabV(L->top-1);
  if (tvisfunc(o)) {
    setgcref(funcV(o)->c.env, obj2gco(t));
  } else if (tvisudata(o)) {
    setgcref(udataV(o)->env, obj2gco(t));
  } else if (tvisthread(o)) {
    setgcref(threadV(o)->env, obj2gco(t));
  } else {
    L->top--;
    return 0;
  }
  lj_gc_objbarrier(L, gcV(o), t);
  L->top--;
  return 1;
}

LUA_API const char *lua_setupvalue(lua_State *L, int idx, int n)
{
  cTValue *f = index2adr(L, idx);
  TValue *val;
  GCobj *o;
  const char *name;
  lj_checkapi_slot(1);
  lj_gc_mark_fin_dirty(G(L));
  name = lj_debug_uvnamev(f, (uint32_t)(n-1), &val, &o);
  if (name) {
    L->top--;
    copyTV(L, val, L->top);
    lj_gc_barrier(L, o, L->top);
#ifdef STARVEJIT
    if (tvisfunc(f) && isluafunc(funcV(f))) {
      GCupval *uv = &gcref(funcV(f)->l.uvptr[(uint32_t)(n-1)])->uv;
      if (uv->immutable) {
        uv->immutable = 0;
#if LJ_HASJIT
        {
          global_State *g = G(L);
          if (LJ_UNLIKELY(g->sj_recording_ccall || g->sj_ccall_depth > 0)) {
            sj_ccall_blacklist(L, g->sj_active_ccall_fn);
            if (g->sj_recording_ccall) g->sj_ccall_reentered = 1;
            if (g->sj_ccall_depth > 0) g->sj_ccall_force_exit = 1;
          }
          if (G2J(g)->sizetrace > 0) {
            if (LJ_UNLIKELY(sj_prof_vm_flag))
              sj_prof_set_flush_reason(G2J(g), SJ_PROF_FLUSH_SETUPVAL);
            lj_trace_flushall(L);  /* Defers safely via sj_ccall_need_flush if in ccall. */
          }
        }
#endif
      }
    }
#endif
  }
  return name;
}

/* -- Calls --------------------------------------------------------------- */

#if LJ_FR2
static TValue *api_call_base(lua_State *L, int nargs)
{
  TValue *o = L->top, *base = o - nargs;
  L->top = o+1;
  for (; o > base; o--) copyTV(L, o, o-1);
  setnilV(o);
  return o+1;
}
#else
#define api_call_base(L, nargs)	(L->top - (nargs))
#endif

LUA_API void lua_call(lua_State *L, int nargs, int nresults)
{
  lj_checkapi(L->status == LUA_OK || L->status == LUA_ERRERR,
	      "thread called in wrong state %d", L->status);
  lj_checkapi_slot(nargs+1);
  sj_api_vm_call(L, api_call_base(L, nargs), nresults+1, sj_caller_retaddr());
}

LUA_API int lua_pcall(lua_State *L, int nargs, int nresults, int errfunc)
{
  global_State *g = G(L);
  uint8_t oldh = hook_save(g);
  ptrdiff_t ef;
  int status;
  lj_gc_mark_fin_dirty(g);
#if defined(STARVEJIT) && LJ_HASJIT
  SJCCallReenterState sj_st;
  sj_st.active = 0;
#endif
  lj_checkapi(L->status == LUA_OK || L->status == LUA_ERRERR,
	      "thread called in wrong state %d", L->status);
  lj_checkapi_slot(nargs+1);
  if (errfunc == 0) {
    ef = 0;
  } else {
    cTValue *o = index2adr_stack(L, errfunc);
    ef = savestack(L, o);
  }
#ifdef STARVEJIT
  if (LJ_UNLIKELY(g->sj_nccalls >= g->sj_nccalls_lim)) {
    TValue *res = L->top - (nargs + 1);
    if (L->status == LUA_ERRERR || g->sj_nccalls >= LUAI_MAXCCALLS_ERR) {
      setstrV(L, res, lj_err_str(L, LJ_ERR_ERRERR));
      L->top = res + 1;
      hook_restore(g, oldh);
      return LUA_ERRERR;
    }
    if (ef == 0) {
      setstrV(L, res, lj_err_str(L, LJ_ERR_CSTKOV));
      L->top = res + 1;
      hook_restore(g, oldh);
      return LUA_ERRRUN;
    } else {
      cTValue *efv = restorestack(L, ef);
      uint8_t prev_st = L->status;
      int estatus;
      if (!tvisfunc(efv)) {
        setstrV(L, res, lj_err_str(L, LJ_ERR_ERRERR));
        L->top = res + 1;
        hook_restore(g, oldh);
        return LUA_ERRERR;
      }
      copyTV(L, res, efv);
      setstrV(L, res + 1, lj_err_str(L, LJ_ERR_CSTKOV));
      L->top = res + 2;
      g->sj_nccalls_lim = LUAI_MAXCCALLS_ERR;
      L->status = LUA_ERRERR;
      estatus = lua_pcall(L, 1, 1, 0);
      L->status = prev_st;
      if (g->sj_nccalls < LUAI_MAXCCALLS) g->sj_nccalls_lim = LUAI_MAXCCALLS;
      if (estatus != LUA_OK) {
        setstrV(L, res, lj_err_str(L, LJ_ERR_ERRERR));
        L->top = res + 1;
        hook_restore(g, oldh);
        return LUA_ERRERR;
      }
      hook_restore(g, oldh);
      return LUA_ERRRUN;
    }
  }
#endif
#if defined(STARVEJIT) && LJ_HASJIT
  if (LJ_UNLIKELY(g->sj_recording_ccall || g->sj_in_jit_ccall ||
                  tvref(g->jit_base) != NULL)) {
    if (tvref(g->jit_base) != NULL && !g->sj_in_jit_ccall) {
      status = sj_direct_reentry_prepare_cur_cp(L, nargs + 1);
      if (LJ_UNLIKELY(status != LUA_OK)) {
        hook_restore(g, oldh);
        return status;
      }
    }
    sj_ccall_reenter_begin(L, &sj_st, sj_caller_retaddr());
  }
#endif
#ifdef STARVEJIT
  {
    uint32_t prev_ncc = g->sj_nccalls, prev_mjc = g->sj_mjit_cdepth;
    g->sj_nccalls = prev_ncc + 1;
    status = lj_vm_pcall(L, api_call_base(L, nargs), nresults+1, ef);
    g->sj_nccalls = prev_ncc;
    g->sj_mjit_cdepth = prev_mjc;
    if (prev_ncc < LUAI_MAXCCALLS) g->sj_nccalls_lim = LUAI_MAXCCALLS;
  }
#else
  status = lj_vm_pcall(L, api_call_base(L, nargs), nresults+1, ef);
#endif
#if defined(STARVEJIT) && LJ_HASJIT
  sj_ccall_reenter_end(L, &sj_st);
#endif
  if (status) hook_restore(g, oldh);
  return status;
}

static TValue *cpcall(lua_State *L, lua_CFunction func, void *ud)
{
  GCfunc *fn = lj_func_newC(L, 0, getcurrenv(L));
  TValue *top = L->top;
  fn->c.f = func;
  setfuncV(L, top++, fn);
  if (LJ_FR2) setnilV(top++);
#if LJ_64
  ud = lj_lightud_intern(L, ud);
#endif
  setrawlightudV(top++, ud);
  cframe_nres(L->cframe) = 1+0;  /* Zero results. */
  L->top = top;
  return top-1;  /* Now call the newly allocated C function. */
}

LUA_API int lua_cpcall(lua_State *L, lua_CFunction func, void *ud)
{
  global_State *g = G(L);
  uint8_t oldh = hook_save(g);
  int status;
  lj_gc_mark_fin_dirty(g);
#if defined(STARVEJIT) && LJ_HASJIT
  SJCCallReenterState sj_st;
  sj_st.active = 0;
#endif
  lj_checkapi(L->status == LUA_OK || L->status == LUA_ERRERR,
	      "thread called in wrong state %d", L->status);
#ifdef STARVEJIT
  if (LJ_UNLIKELY(g->sj_nccalls >= g->sj_nccalls_lim)) {
    int errcode = (L->status == LUA_ERRERR || g->sj_nccalls >= LUAI_MAXCCALLS_ERR)
                  ? LUA_ERRERR : LUA_ERRRUN;
    sj_direct_reentry_guard_top(L);
    setstrV(L, L->top, lj_err_str(L, errcode == LUA_ERRERR ? LJ_ERR_ERRERR : LJ_ERR_CSTKOV));
    incr_top(L);
    hook_restore(g, oldh);
    return errcode;
  }
#endif
#if defined(STARVEJIT) && LJ_HASJIT
  if (LJ_UNLIKELY(g->sj_recording_ccall || g->sj_in_jit_ccall ||
                  tvref(g->jit_base) != NULL)) {
    if (tvref(g->jit_base) != NULL && !g->sj_in_jit_ccall) {
      status = sj_direct_reentry_prepare_cur_cp(L, -1);
      if (LJ_UNLIKELY(status != LUA_OK)) {
        hook_restore(g, oldh);
        return status;
      }
    }
    sj_ccall_reenter_begin(L, &sj_st, sj_caller_retaddr());
  }
#endif
#ifdef STARVEJIT
  {
    uint32_t prev_ncc = g->sj_nccalls, prev_mjc = g->sj_mjit_cdepth;
    g->sj_nccalls = prev_ncc + 1;
    status = lj_vm_cpcall(L, func, ud, cpcall);
    g->sj_nccalls = prev_ncc;
    g->sj_mjit_cdepth = prev_mjc;
    if (prev_ncc < LUAI_MAXCCALLS) g->sj_nccalls_lim = LUAI_MAXCCALLS;
  }
#else
  status = lj_vm_cpcall(L, func, ud, cpcall);
#endif
#if defined(STARVEJIT) && LJ_HASJIT
  sj_ccall_reenter_end(L, &sj_st);
#endif
  if (status) hook_restore(g, oldh);
  return status;
}

LUALIB_API int luaL_callmeta(lua_State *L, int idx, const char *field)
{
  sj_direct_reentry_guard_top_idx(L, &idx);
  if (api_getmetafield(L, idx, field)) {
    TValue *top = L->top--;
    if (LJ_FR2) setnilV(top++);
    copyTV(L, top++, index2adr(L, idx));
    L->top = top;
    sj_api_vm_call(L, top-1, 1+1, sj_caller_retaddr());
    return 1;
  }
  return 0;
}

/* -- Coroutine yield and resume ------------------------------------------ */

LUA_API int lua_isyieldable(lua_State *L)
{
  return cframe_canyield(L->cframe);
}

LUA_API int lua_yield(lua_State *L, int nresults)
{
  void *cf = L->cframe;
  global_State *g = G(L);
#if defined(STARVEJIT) && LJ_HASJIT
  if (LJ_UNLIKELY(g->sj_recording_ccall)) {
    g->sj_ccall_reentered = 1;
    sj_ccall_blacklist(L, g->sj_active_ccall_fn);
  }
  if (LJ_UNLIKELY(g->sj_in_jit_ccall)) {
    sj_ccall_blacklist(L, g->sj_active_ccall_fn);
    lj_err_msg(L, LJ_ERR_CYIELD);
  }
#endif
  if (cframe_canyield(cf)) {
    cf = cframe_raw(cf);
    if (!hook_active(g)) {  /* Regular yield: move results down if needed. */
      cTValue *f = L->top - nresults;
      if (f > L->base) {
	TValue *t = L->base;
	while (--nresults >= 0) copyTV(L, t++, f++);
	L->top = t;
      }
      L->cframe = NULL;
      L->status = LUA_YIELD;
      return -1;
    } else {  /* Yield from hook: add a pseudo-frame. */
      TValue *top = L->top;
      hook_leave(g);
      (top++)->u64 = cframe_multres(cf);
      setcont(top, lj_cont_hook);
      if (LJ_FR2) top++;
      setframe_pc(top, cframe_pc(cf)-1);
      top++;
      setframe_gc(top, obj2gco(L), LJ_TTHREAD);
      if (LJ_FR2) top++;
      setframe_ftsz(top, ((char *)(top+1)-(char *)L->base)+FRAME_CONT);
      L->top = L->base = top+1;
#if ((defined(__GNUC__) || defined(__clang__)) && (LJ_TARGET_X64 || defined(LUAJIT_UNWIND_EXTERNAL)) && !LJ_NO_UNWIND) || LJ_TARGET_WINDOWS
      lj_err_throw(L, LUA_YIELD);
#else
      L->cframe = NULL;
      L->status = LUA_YIELD;
      lj_vm_unwind_c(cf, LUA_YIELD);
#endif
    }
  }
  lj_err_msg(L, LJ_ERR_CYIELD);
  return 0;  /* unreachable */
}

LUA_API int lua_resume(lua_State *L, int nargs)
{
  lj_gc_mark_fin_dirty(G(L));
  if (L->cframe == NULL && L->status <= LUA_YIELD) {
#ifdef STARVEJIT
    global_State *g = G(L);
    uint32_t prev_ncc, prev_mjc;
    int status;
    if (LJ_UNLIKELY(g->sj_nccalls >= g->sj_nccalls_lim)) {
      int errcode = (g->sj_nccalls >= LUAI_MAXCCALLS_ERR) ? LUA_ERRERR : LUA_ERRRUN;
      L->top -= nargs;
      setstrV(L, L->top, lj_err_str(L, errcode == LUA_ERRERR ? LJ_ERR_ERRERR : LJ_ERR_CSTKOV));
      incr_top(L);
      return errcode;
    }
#if LJ_HASJIT
    if (LJ_UNLIKELY(g->sj_recording_ccall || g->sj_in_jit_ccall ||
                    tvref(g->jit_base) != NULL)) {
      SJCCallReenterState sj_st;
      if (tvref(g->jit_base) != NULL && !g->sj_in_jit_ccall) {
        status = sj_direct_reentry_prepare_cur_cp(L, -1);
        if (LJ_UNLIKELY(status != LUA_OK)) {
          L->status = (uint8_t)status;
          return status;
        }
      }
      sj_ccall_reenter_begin(L, &sj_st, sj_caller_retaddr());
      prev_ncc = g->sj_nccalls; prev_mjc = g->sj_mjit_cdepth;
      g->sj_nccalls = prev_ncc + 1;
      status = lj_vm_resume(L,
        L->status == LUA_OK ? api_call_base(L, nargs) : L->top - nargs,
        0, 0);
      g->sj_nccalls = prev_ncc;
      g->sj_mjit_cdepth = prev_mjc;
      if (prev_ncc < LUAI_MAXCCALLS) g->sj_nccalls_lim = LUAI_MAXCCALLS;
      sj_ccall_reenter_end(L, &sj_st);
      return status;
    }
#endif
    prev_ncc = g->sj_nccalls; prev_mjc = g->sj_mjit_cdepth;
    g->sj_nccalls = prev_ncc + 1;
    status = lj_vm_resume(L,
      L->status == LUA_OK ? api_call_base(L, nargs) : L->top - nargs,
      0, 0);
    g->sj_nccalls = prev_ncc;
    g->sj_mjit_cdepth = prev_mjc;
    if (prev_ncc < LUAI_MAXCCALLS) g->sj_nccalls_lim = LUAI_MAXCCALLS;
    return status;
#else
    return lj_vm_resume(L,
      L->status == LUA_OK ? api_call_base(L, nargs) : L->top - nargs,
      0, 0);
#endif
  }
#if defined(STARVEJIT) && LJ_HASJIT
  if (LJ_UNLIKELY(tvref(G(L)->jit_base) != NULL)) {
    TValue err_tv;
    if (!G(L)->sj_in_jit_ccall && gcref(G(L)->cur_L) == obj2gco(L)) {
      int status = sj_direct_reentry_guard_top_cp_slow(L);
      if (LJ_UNLIKELY(status != LUA_OK))
        return status;
    } else {
      L->top = L->base;
    }
    setstrV(L, &err_tv, lj_err_str(L, LJ_ERR_COSUSP));
    sj_push_err_tv_nothrow(L, &err_tv);
    return LUA_ERRRUN;
  }
#endif
  L->top = L->base;
  setstrV(L, L->top, lj_err_str(L, LJ_ERR_COSUSP));
  incr_top(L);
  return LUA_ERRRUN;
}

/* -- GC and memory management -------------------------------------------- */

LUA_API int lua_gc(lua_State *L, int what, int data)
{
  global_State *g = G(L);
  int res = 0;
#if defined(STARVEJIT) && LJ_HASJIT
  if (LJ_UNLIKELY(g->sj_recording_ccall || g->sj_ccall_depth > 0 ||
                  tvref(g->jit_base) != NULL)) {
    if (what == LUA_GCSTOP || what == LUA_GCRESTART ||
        what == LUA_GCCOLLECT || what == LUA_GCSTEP) {
      if (g->sj_recording_ccall || g->sj_in_jit_ccall)
        sj_ccall_blacklist(L, g->sj_active_ccall_fn);
      if (g->sj_recording_ccall)
        g->sj_ccall_reentered = 1;
      if (g->sj_ccall_depth > 0) {
        g->sj_ccall_force_exit = 1;
        if (what == LUA_GCSTOP) {
          g->sj_saved_gc_threshold = LJ_MAX_MEM;
          return 0;
        } else if (what == LUA_GCRESTART) {
          g->sj_saved_gc_threshold = g->gcgen.auto_gc_disabled
            ? LJ_MAX_MEM
            : (data == -1 ? (g->gc.total/100)*g->gc.pause : g->gc.total);
          return 0;
        }
        return 0;  /* Defer collect/step until trace exits; registers hold live objects. */
      }
      if (tvref(g->jit_base) != NULL) {
        g->sj_ccall_need_flush = 1;
        if (what == LUA_GCSTOP) {
          lj_gc_mark_fin_dirty(g);
          g->gc.threshold = LJ_MAX_MEM;
          g->gc.genflags &= (uint8_t)~LJ_GC_GEN_MINORPEND;
          return 0;
        } else if (what == LUA_GCRESTART) {
          lj_gc_mark_fin_dirty(g);
          if (g->gcgen.auto_gc_disabled)
            g->gc.threshold = LJ_MAX_MEM;
          else
            g->gc.threshold = data == -1 ? (g->gc.total/100)*g->gc.pause : g->gc.total;
          return 0;
        }
        return 0;  /* Defer collect/step while trace registers hold unanchored GC objects. */
      }
    }
  }
#endif
  switch (what) {
  case LUA_GCSTOP:
    lj_gc_mark_fin_dirty(g);
    g->gc.threshold = LJ_MAX_MEM;
    g->gc.genflags &= (uint8_t)~LJ_GC_GEN_MINORPEND;
    break;
  case LUA_GCRESTART:
    lj_gc_mark_fin_dirty(g);
    if (g->gcgen.auto_gc_disabled)
      g->gc.threshold = LJ_MAX_MEM;
    else
      g->gc.threshold = data == -1 ? (g->gc.total/100)*g->gc.pause : g->gc.total;
    break;
  case LUA_GCCOLLECT:
    lj_gc_mark_fin_dirty(g);
    lj_gc_fullgc(L);
    break;
  case LUA_GCCOUNT:
    res = (int)(g->gc.total >> 10);
    break;
  case LUA_GCCOUNTB:
    res = (int)(g->gc.total & 0x3ff);
    break;
  case LUA_GCSTEP: {
    GCSize a = (GCSize)data << 10;
    lj_gc_mark_fin_dirty(g);
    if ((g->gc.genflags & LJ_GC_GEN_ACTIVE) && g->gc.state == GCSpause) {
      GCSize step = g->gc.stepmul
		      ? ((GCSize)(1024u / 100u) * g->gc.stepmul)
		      : LJ_MAX_MEM;
      if (step < 1024u) step = 1024u;
      if (a > step) step = a;
      if (g->gcgen.auto_gc_disabled) {
	GCSize budget = lj_gc_minor_budget(g);
	if (step >= budget || g->gcgen.step_accum + step >= budget) {
	  g->gcgen.step_accum = 0;
	  g->gc.threshold = 0;
	  while (g->gc.total >= g->gc.threshold) {
	    if (lj_gc_step(L) > 0) {
	      res = 1;
	      break;
	    }
	  }
	  g->gc.threshold = LJ_MAX_MEM;
	} else {
	  g->gcgen.step_accum += step;
	}
	break;
      }
      if (g->gc.threshold == LJ_MAX_MEM) {
	GCSize budget = lj_gc_minor_budget(g);
	g->gc.threshold = g->gc.total + budget;
	if (g->gc.threshold < g->gc.total) g->gc.threshold = LJ_MAX_MEM - 1;
      }
      if (step >= g->gc.threshold)
	g->gc.threshold = 0;
      else
	g->gc.threshold -= step;
    } else {
      g->gc.threshold = (a <= g->gc.total) ? (g->gc.total - a) : 0;
    }
    while (g->gc.total >= g->gc.threshold)
      if (lj_gc_step(L) > 0) {
	res = 1;
	break;
      }
    if (g->gcgen.auto_gc_disabled)
      g->gc.threshold = LJ_MAX_MEM;
    break;
  }
  case LUA_GCSETPAUSE:
    res = (int)(g->gc.pause);
    g->gc.pause = (MSize)data;
    break;
  case LUA_GCSETSTEPMUL:
    res = (int)(g->gc.stepmul);
    g->gc.stepmul = (MSize)data;
    break;
  case LUA_GCISRUNNING:
    res = (g->gc.threshold != LJ_MAX_MEM);
    break;
  default:
    res = -1;  /* Invalid option. */
  }
  return res;
}

LUA_API lua_Alloc lua_getallocf(lua_State *L, void **ud)
{
  global_State *g = G(L);
  if (ud) *ud = g->allocd;
  return g->allocf;
}

LUA_API void lua_setallocf(lua_State *L, lua_Alloc f, void *ud)
{
  global_State *g = G(L);
  g->allocd = ud;
  g->allocf = f;
}

#ifdef STARVEJIT
static void sj_setprotosource(lua_State *L, GCproto *pt, GCstr *s)
{
  ptrdiff_t i;
  setgcref(pt->chunkname, obj2gco(s));
  lj_gc_objbarrier(L, pt, s);
  for (i = -(ptrdiff_t)pt->sizekgc; i < 0; i++) {
    GCobj *o = proto_kgc(pt, i);
    if (o->gch.gct == ~LJ_TPROTO)
      sj_setprotosource(L, gco2pt(o), s);
  }
}

LUA_API void starvejit_setfuncsource(lua_State *L, int idx, const char *name)
{
  cTValue *o = index2adr(L, idx);
  if (tvisfunc(o) && isluafunc(funcV(o)) && !islibluafunc(funcV(o)) && name) {
    GCstr *s = lj_str_newz(L, name);
    sj_setprotosource(L, funcproto(funcV(o)), s);
  }
}

LUA_API const char *starvejit_getfuncsource(lua_State *L, int idx)
{
  cTValue *o = index2adr(L, idx);
  if (tvisfunc(o) && isluafunc(funcV(o)) && !islibluafunc(funcV(o))) {
    GCproto *pt = funcproto(funcV(o));
    return proto_chunknamestr(pt);
  }
  return NULL;
}

LUA_API void starvejit_set_tnew_presize(lua_State *L, int enabled)
{
#if LJ_GC64
  global_State *g = G(L);
  if (g->sj_tnew_presize_locked) {
    g->sj_tnew_presize = 0;
    return;
  }
  g->sj_tnew_presize = enabled ? 1 : 0;
#else
  UNUSED(L); UNUSED(enabled);
#endif
}

LUA_API void starvejit_set_rodata_range(lua_State *L, uintptr_t base, size_t size)
{
  global_State *g = G(L);
  g->sj_ro_start = base;
  g->sj_ro_size = size;
}

LUA_API void starvejit_jit_frame_reset(lua_State *L)
{
#if LJ_HASJIT
  if (L) {
    jit_State *J = L2J(L);
    uint64_t now = sj_prof_wall_ns();
    if (J->sj_frame_budget_ns && J->sj_frame_start_ns)
      sj_prof_budget_interval(G(L), J->sj_frame_start_ns,
                              J->sj_frame_compile_ns, J->sj_frame_budget_ns);
    J->sj_frame_start_ns = now ? now : 1ULL;
    J->sj_frame_compile_ns = 0;
    J->sj_frame_compiles = 0;
  }
#else
  UNUSED(L);
#endif
}

LUA_API uint64_t starvejit_frame_elapsed_ns(lua_State *L)
{
#if LJ_HASJIT
  if (L) {
    jit_State *J = L2J(L);
    if (J->sj_frame_start_ns != 0) {
      uint64_t now = sj_prof_wall_ns();
      return (now > J->sj_frame_start_ns) ? (now - J->sj_frame_start_ns) : 0ULL;
    }
  }
#else
  UNUSED(L);
#endif
  return 0ULL;
}

LUA_API void starvejit_set_code_range_hook(SJCodeRangeHook cb)
{
#if defined(STARVEJIT) && LJ_HASJIT
  lj_mcode_set_range_hook(cb);
#else
  UNUSED(cb);
#endif
}

LUA_API int starvejit_get_runtime_snapshot(lua_State *L, SJRuntimeSnapshot *out)
{
  global_State *g;
  if (!L || !out) return 0;
  memset(out, 0, sizeof(*out));
  g = G(L);
  out->gc_total_bytes = (uint64_t)g->gc.total;
#if defined(STARVEJIT) && LJ_HASJIT
  {
    GG_State *GG = L2GG(L);
    jit_State *J = L2J(L);
    uint32_t i, live = 0, nr = 0;
    out->mcode_total_bytes = (uint64_t)J->szallmcarea;
    out->mcode_free_bytes = (uint64_t)J->sj_mcfree_bytes;
    out->traces_compiled = GG->sj_diag_traces_compiled;
    out->traces_aborted = GG->sj_diag_traces_aborted;
    out->traces_flushed = GG->sj_diag_traces_flushed;
    out->jit_flags = J->flags;
    out->last_trace_no = GG->sj_diag_last_trace_no;
    out->last_abort_code = GG->sj_diag_last_abort_code;
    memcpy(out->last_trace_loc, GG->sj_diag_last_trace_loc,
           sizeof(out->last_trace_loc));
    out->last_trace_loc[sizeof(out->last_trace_loc) - 1] = '\0';
    for (i = 1; i < J->sizetrace; i++) {
      if (gcref(J->trace[i])) live++;
    }
    out->live_traces = live;
    nr += lj_mcode_get_ranges(J, out->code_ranges + nr, SJ_MAX_CODE_RANGES - nr);
#if SJ_HAS_MJIT
    out->mjit_enabled = g->sj_mjit_enabled;
    out->mjit_active = g->sj_mjit_active;
    {
      SJMjitStats ms;
      lj_mjit_getstats(g, &ms);
      out->mjit_compiled_funcs = ms.compiled_funcs;
      out->mjit_failed_funcs = ms.failed_funcs;
      out->mjit_mcode_bytes = ms.mcode_bytes;
      out->mjit_arenas = ms.arenas_alloc;
    }
    if (nr < SJ_MAX_CODE_RANGES)
      nr += lj_mjit_get_ranges(g, out->code_ranges + nr, SJ_MAX_CODE_RANGES - nr);
#endif
    out->num_code_ranges = nr;
  }
#endif
  return 1;
}

#if defined(STARVEJIT) && LJ_HASJIT
static void sj_fmt_trace_loc_safe(GCtrace *T, char *buf, size_t sz)
{
  GCobj *pto;
  GCproto *pt;
  GCstr *cn;
  const char *name = "?";
  size_t nlen = 1u;
  BCLine line = 0;
  char num[16];
  size_t npos = 0, outpos = 0;
  uint32_t uval;
  if (!buf || sz == 0) return;
  buf[0] = '\0';
  if (sz == 1) return;
  pto = gcref(T->startpt);
  if (!pto || pto->gch.gct != ~LJ_TPROTO) {
    buf[0] = '?';
    buf[1] = '\0';
    return;
  }
  pt = &pto->pt;
  line = pt->firstline;
  {
    const BCIns *startpc = mref(T->startpc, const BCIns);
    const BCIns *bc = proto_bc(pt);
    if (startpc >= bc) {
      uintptr_t bcofs = (uintptr_t)(startpc - bc);
      if (bcofs < (uintptr_t)pt->sizebc && proto_lineinfo(pt))
        line = lj_debug_line(pt, (BCPos)bcofs);
    }
  }
  cn = proto_chunkname(pt);
  if (cn && cn->gct == ~LJ_TSTR) {
    name = strdata(cn);
    nlen = (size_t)cn->len;
  }
  if (line < 0) {
    uval = (uint32_t)(-(int64_t)line);
  } else {
    uval = (uint32_t)line;
  }
  {
    char rev[16];
    size_t rlen = 0;
    do {
      rev[rlen++] = (char)('0' + (uval % 10u));
      uval /= 10u;
    } while (uval != 0 && rlen < sizeof(rev));
    if (line < 0 && npos < sizeof(num))
      num[npos++] = '-';
    while (rlen > 0 && npos < sizeof(num))
      num[npos++] = rev[--rlen];
  }
  if (sz > npos + 2u) {
    size_t max_name = sz - npos - 2u;
    size_t copy_n = nlen < max_name ? nlen : max_name;
    size_t k;
    for (k = 0; k < copy_n; k++)
      buf[outpos++] = name[k];
    buf[outpos++] = ':';
    for (k = 0; k < npos; k++)
      buf[outpos++] = num[k];
    buf[outpos] = '\0';
  } else {
    size_t max_name = sz - 1u;
    size_t copy_n = nlen < max_name ? nlen : max_name;
    size_t k;
    for (k = 0; k < copy_n; k++)
      buf[outpos++] = name[k];
    buf[outpos] = '\0';
  }
}
#endif

LUA_API int luaSJ_find_trace_by_pc(lua_State *L, uintptr_t pc,
                                   uint32_t *traceno,
                                   char *loc_buf, size_t loc_sz)
{
  if (traceno) *traceno = 0;
  if (loc_buf && loc_sz > 0) loc_buf[0] = '\0';
  if (!L || !pc) return 0;
#if defined(STARVEJIT) && LJ_HASJIT
  {
    global_State *g = G(L);
    jit_State *J;
    MSize sizetrace, i;
    GCRef *traces;
    if (!g) return 0;
    J = G2J(g);
    sizetrace = J->sizetrace;
    traces = J->trace;
    if (!traces || sizetrace == 0 || sizetrace > 65536u) return 0;
    for (i = 1; i < sizetrace; i++) {
      GCtrace *T = (GCtrace *)gcref(traces[i]);
      uintptr_t base;
      MSize sz;
      if (!T || T->gct != ~LJ_TTRACE) continue;
      base = (uintptr_t)T->mcode;
      sz = T->sj_mcode_alloc_sz ? T->sj_mcode_alloc_sz : T->szmcode;
      if (base != 0 && sz != 0 && pc >= base && (pc - base) < (uintptr_t)sz) {
        if (traceno) *traceno = T->traceno ? (uint32_t)T->traceno : (uint32_t)i;
        if (loc_buf && loc_sz > 0)
          sj_fmt_trace_loc_safe(T, loc_buf, loc_sz);
        return 1;
      }
    }
  }
#endif
  return 0;
}

LUA_API int luaSJ_in_jit(lua_State *L)
{
#if LJ_HASJIT
  return (L && tvref(G(L)->jit_base) != NULL) ? 1 : 0;
#else
  UNUSED(L);
  return 0;
#endif
}

LUA_API void starvejit_set_direct_reentry_cb(lua_State *L, SJDirectReentryCB cb)
{
  if (L)
    L2GG(L)->sj_direct_reentry_cb = cb;
}

/* -- Generic table gather & child-field probe helpers -------------------- */

static LJ_AINLINE cTValue *sj_tab_rawget_u32(lua_State *L, GCtab *t, uint32_t k)
{
  if (k < t->asize)
    return arrayslot(t, k);
  if (k <= (uint32_t)INT32_MAX)
    return lj_tab_getinth(t, (int32_t)k);
  {
    TValue kv;
    setnumV(&kv, (lua_Number)k);
    return lj_tab_get(L, t, &kv);
  }
}

LUA_API void starvejit_table_gather_ints(lua_State *L, int src_idx,
                                         const uint32_t *keys, int n)
{
  cTValue *src_tv;
  GCtab *src, *out;
  int i;
  lj_gc_check(L);
  src_tv = index2adr(L, src_idx);
  lj_checkapi(tvistab(src_tv), "stack slot %d is not a table", src_idx);
  if (n <= 0 || !keys || !tvistab(src_tv)) {
    out = lj_tab_new_ah(L, 0, 0);
    settabV(L, L->top, out);
    incr_top(L);
    return;
  }
  src = tabV(src_tv);
  {
    uint32_t asz = (uint32_t)n;
    if (asz >= LJ_MAX_ASIZE) asz = LJ_MAX_ASIZE - 1u;
    out = lj_tab_new_ah(L, asz, 0);
  }
  for (i = 0; i < n; i++) {
    cTValue *v = sj_tab_rawget_u32(L, src, keys[i]);
    if (v && !tvisnil(v)) {
      uint32_t dst_idx = (uint32_t)i + 1u;
      if (dst_idx < out->asize)
        copyTV(L, arrayslot(out, dst_idx), v);
      else
        copyTV(L, lj_tab_setint(L, out, i + 1), v);
    }
  }
  lj_gc_anybarriert(L, out);
  settabV(L, L->top, out);
  incr_top(L);
}

/* Probe t[key] through raw table + __index table chain (max depth 16).
** Optionally supports property-class metatables where mt.__index equals
** prop_index_fn: checks rawget(t, key), rawget(t, prop_store_key)[key]
** (if table, slot [1]), and rawget(mt, key).
** Returns: 0 = proven nil, 1 = found non-nil (*out_val set), 2 = indeterminate.
*/
static int sj_probe_table_str_field_ex(GCtab *t, GCstr *key, GCstr *mm_idx,
                                       GCstr *mm_mt,
                                       GCfunc *prop_index_fn,
                                       GCstr *prop_store_key,
                                       cTValue **out_val)
{
  int depth;
  for (depth = 0; depth < 16; depth++) {
    cTValue *v = lj_tab_getstr(t, key);
    if (v && !tvisnil(v)) {
      if (out_val) *out_val = v;
      return 1;
    }
    {
      GCtab *mt = tabref(t->metatable);
      cTValue *idx;
      if (!mt || (mt->nomm & (1u << MM_index)))
        return 0;
      idx = lj_tab_getstr(mt, mm_idx);
      if (!idx || tvisnil(idx))
        return 0;
      if (tvistab(idx)) {
        t = tabV(idx);
        continue;
      }
      if (prop_index_fn && prop_store_key && !out_val &&
          tvisfunc(idx) && funcV(idx) == prop_index_fn) {
        cTValue *mmv = lj_tab_getstr(mt, mm_mt);
        cTValue *pstore;
        cTValue *mtval;
        GCtab *mtmt;
        if (mmv && !tvisnil(mmv))
          return 2;  /* Conservative: __metatable redirects getmetatable(t). */
        pstore = lj_tab_getstr(t, prop_store_key);
        if (!pstore || !tvistab(pstore))
          return 2;  /* Conservative: missing or non-table property store. */
        {
          GCtab *ps = tabV(pstore);
          cTValue *entry;
          if (tabref(ps->metatable))
            return 2;  /* Conservative: property store has metatable. */
          entry = lj_tab_getstr(ps, key);
          if (entry && !tvisnil(entry)) {
            if (!tvistab(entry))
              return 2;  /* Conservative: non-table property entry. */
            {
              GCtab *etab = tabV(entry);
              cTValue *v1;
              if (tabref(etab->metatable))
                return 2;
              v1 = lj_tab_getint(etab, 1);
              if (v1 && !tvisnil(v1))
                return 1;
            }
          }
        }
        mtval = lj_tab_getstr(mt, key);
        if (mtval && !tvisnil(mtval))
          return 1;
        mtmt = tabref(mt->metatable);
        if (mtmt && !(mtmt->nomm & (1u << MM_index))) {
          cTValue *midx = lj_tab_getstr(mtmt, mm_idx);
          if (midx && !tvisnil(midx))
            return 2;  /* Conservative: metatable itself has __index. */
        }
        return 0;  /* Mathematically proven nil. */
      }
      return 2;  /* Non-table __index (e.g. function): indeterminate. */
    }
  }
  return 2;  /* Chain too deep or cyclic: indeterminate. */
}

/* Conservatively probe whether map[key][field] or any child[field] in
** map[key][child_table] exists, with optional property-class __index support.
** Returns:
**   -1 : map[key] is proven nil
**    0 : proven absent (neither inst[field] nor any child[field] exists)
**    1 : present OR indeterminate (metamethod function / non-table / deep chain)
*/
LUA_API int starvejit_has_child_field_ex(lua_State *L, int map_idx,
                                         uint32_t key, const char *field,
                                         const char *child_table,
                                         int prop_index_fn_idx,
                                         const char *prop_store_key)
{
  global_State *g;
  GCstr *mm_idx, *mm_mt, *s_field, *s_child, *s_pstore = NULL;
  GCfunc *prop_fn = NULL;
  cTValue *map_tv, *inst_tv;
  GCtab *map, *inst;

  if (!L || !field) return 1;
  g = G(L);
  mm_idx = mmname_str(g, MM_index);
  mm_mt = mmname_str(g, MM_metatable);
  s_field = lj_str_newz(L, field);
  s_child = child_table ? lj_str_newz(L, child_table) : NULL;

  if (prop_index_fn_idx != 0 && prop_store_key != NULL) {
    cTValue *pfn_tv = index2adr(L, prop_index_fn_idx);
    if (tvisfunc(pfn_tv) && isluafunc(funcV(pfn_tv))) {
      prop_fn = funcV(pfn_tv);
      s_pstore = lj_str_newz(L, prop_store_key);
    }
  }

  map_tv = index2adr(L, map_idx);
  if (!tvistab(map_tv)) return 1;
  map = tabV(map_tv);
  inst_tv = sj_tab_rawget_u32(L, map, key);
  if (!inst_tv || tvisnil(inst_tv)) {
    GCtab *mt = tabref(map->metatable);
    if (mt && !(mt->nomm & (1u << MM_index))) {
      cTValue *idx = lj_tab_getstr(mt, mm_idx);
      if (idx && !tvisnil(idx)) return 1;
    }
    return -1;
  }
  if (!tvistab(inst_tv)) return 1;
  inst = tabV(inst_tv);

  if (sj_probe_table_str_field_ex(inst, s_field, mm_idx, mm_mt, prop_fn, s_pstore, NULL) != 0)
    return 1;

  if (s_child) {
    cTValue *sub_tv = NULL;
    int rc = sj_probe_table_str_field_ex(inst, s_child, mm_idx, mm_mt, NULL, NULL, &sub_tv);
    if (rc == 0) return 0;
    if (rc != 1 || !sub_tv || !tvistab(sub_tv)) return 1;
    {
      GCtab *sub = tabV(sub_tv);
      uint32_t i, asize = sub->asize, hmask = sub->hmask;
#if LJ_GC64
      if (sj_tab_is_shaped(sub)) {
        SJShape *sh = sj_tab_shape(sub);
        const TValue *slots = tvref(sub->array);
        for (i = 0; i < sh->nkeys; i++) {
          if (!tvisnil(&slots[i])) {
            if (!tvistab(&slots[i])) return 1;
            if (sj_probe_table_str_field_ex(tabV(&slots[i]), s_field, mm_idx,
                                            mm_mt, prop_fn, s_pstore, NULL) != 0)
              return 1;
          }
        }
      } else
#endif
      {
      Node *node = noderef(sub->node);
      for (i = 0; i < asize; i++) {
        cTValue *elem = arrayslot(sub, i);
        if (!tvisnil(elem)) {
          if (!tvistab(elem)) return 1;
          if (sj_probe_table_str_field_ex(tabV(elem), s_field, mm_idx,
                                          mm_mt, prop_fn, s_pstore, NULL) != 0)
            return 1;
        }
      }
      for (i = 0; i <= hmask; i++) {
        cTValue *elem = &node[i].val;
        if (!tvisnil(elem)) {
          if (!tvistab(elem)) return 1;
          if (sj_probe_table_str_field_ex(tabV(elem), s_field, mm_idx,
                                          mm_mt, prop_fn, s_pstore, NULL) != 0)
            return 1;
        }
      }
      }
    }
  }
  return 0;
}

LUA_API int starvejit_has_child_field(lua_State *L, int map_idx,
                                      uint32_t key, const char *field,
                                      const char *child_table)
{
  return starvejit_has_child_field_ex(L, map_idx, key, field, child_table, 0, NULL);
}

/* Generic raw table-inspection probes for fast O(1) no-op proof. */

/* Look up t = rawget_int(map, key).
** Returns: -1 if map or t is not a table;
**           1 if any rawget(t, fields[i]) is non-nil;
**           0 if all checked fields are nil.
*/
LUA_API int starvejit_table_has_any_nonzero_field(lua_State *L, int map_idx,
                                                  uint32_t key,
                                                  const char *const *fields,
                                                  int nfields)
{
  cTValue *map_tv, *t_tv;
  GCtab *t;
  int i;
  if (!L) return -1;
  map_tv = index2adr(L, map_idx);
  if (!tvistab(map_tv)) return -1;
  t_tv = sj_tab_rawget_u32(L, tabV(map_tv), key);
  if (!t_tv || !tvistab(t_tv)) return -1;
  t = tabV(t_tv);
  if (!fields || nfields <= 0) return 0;
  for (i = 0; i < nfields; i++) {
    if (fields[i]) {
      cTValue *v = lj_tab_getstr(t, lj_str_newz(L, fields[i]));
      if (v && !tvisnil(v))
        return 1;
    }
  }
  return 0;
}

/* Look up t = rawget_int(map, key), sub = rawget(t, subtable_field).
** Returns: -1 if map or t is not a table;
**           1 if sub is nil or an empty table (array + hash parts all nil);
**           0 if sub is a non-empty table or a non-table value.
*/
LUA_API int starvejit_table_subtable_empty(lua_State *L, int map_idx,
                                           uint32_t key,
                                           const char *subtable_field)
{
  cTValue *map_tv, *t_tv, *sub_tv;
  GCtab *t, *sub;
  uint32_t i, asize, hmask;
  if (!L || !subtable_field) return -1;
  map_tv = index2adr(L, map_idx);
  if (!tvistab(map_tv)) return -1;
  t_tv = sj_tab_rawget_u32(L, tabV(map_tv), key);
  if (!t_tv || !tvistab(t_tv)) return -1;
  t = tabV(t_tv);
  sub_tv = lj_tab_getstr(t, lj_str_newz(L, subtable_field));
  if (!sub_tv || tvisnil(sub_tv)) return 1;
  if (!tvistab(sub_tv)) return 0;
  sub = tabV(sub_tv);
#if LJ_GC64
  if (sj_tab_is_shaped(sub)) {
    SJShape *sh = sj_tab_shape(sub);
    const TValue *slots = tvref(sub->array);
    for (i = 0; i < sh->nkeys; i++) {
      if (!tvisnil(&slots[i]))
        return 0;
    }
    return 1;
  }
#endif
  asize = sub->asize;
  if (asize > 0) {
    const TValue *array = tvref(sub->array);
    for (i = 0; i < asize; i++) {
      if (!tvisnil(&array[i]))
        return 0;
    }
  }
  hmask = sub->hmask;
  {
    const Node *node = noderef(sub->node);
    for (i = 0; i <= hmask; i++) {
      if (!tvisnil(&node[i].val))
        return 0;
    }
  }
  return 1;
}

/* Look up t = rawget_int(map, key), sub = rawget(t, subtable_field).
** Returns: 0 if t is nil/not-table OR sub is nil OR
**            (sub is a plain table with no metatable and
**             rawget(sub, nested_key) is nil);
**          1 otherwise (present or conservative indeterminate).
*/
LUA_API int starvejit_table_nested_has_key(lua_State *L, int map_idx,
                                           uint32_t key,
                                           const char *subtable_field,
                                           const char *nested_key)
{
  cTValue *map_tv, *t_tv, *sub_tv, *val_tv;
  GCtab *t, *sub;
  if (!L || !subtable_field || !nested_key) return 1;
  map_tv = index2adr(L, map_idx);
  if (!tvistab(map_tv)) return 1;
  t_tv = sj_tab_rawget_u32(L, tabV(map_tv), key);
  if (!t_tv || !tvistab(t_tv)) return 0;
  t = tabV(t_tv);
  sub_tv = lj_tab_getstr(t, lj_str_newz(L, subtable_field));
  if (!sub_tv || tvisnil(sub_tv)) return 0;
  if (!tvistab(sub_tv)) return 1;
  sub = tabV(sub_tv);
  if (tabref(sub->metatable) != NULL) return 1;
  val_tv = lj_tab_getstr(sub, lj_str_newz(L, nested_key));
  return (val_tv && !tvisnil(val_tv)) ? 1 : 0;
}

/* Direct non-throwing userdata allocation with registry metatable ref.
** Returns GCudata* (for SJ_DRET_UDATA) or NULL on invalid mt_ref / OOM.
** NEVER reads curr_func(L), NEVER calls lj_gc_check / lj_err_mem (IR_CALLXS-safe).
*/
LUA_API void *starvejit_newuserdata_mt_nothrow(lua_State *L, size_t sz,
                                               int mt_ref, void **payload_out)
{
  cTValue *mt_tv;
  GCudata *ud;
  if (LJ_UNLIKELY(!L || sz > LJ_MAX_UDATA))
    return NULL;
  mt_tv = lj_tab_getint(tabV(registry(L)), (int32_t)mt_ref);
  if (LJ_UNLIKELY(!mt_tv || !tvistab(mt_tv)))
    return NULL;
  ud = lj_udata_new_nothrow(L, (MSize)sz, tabV(mt_tv), tabref(L->env));
  if (LJ_UNLIKELY(ud == NULL))
    return NULL;
  if (payload_out)
    *payload_out = uddata(ud);
  return (void *)ud;
}

/* Allocate userdata with registry metatable ref, push on stack, return payload. */
LUA_API void *starvejit_newuserdata_mt_push(lua_State *L, size_t sz, int mt_ref)
{
  cTValue *mt_tv;
  GCtab *mt;
  GCudata *ud;
  if (LJ_UNLIKELY(!L || sz > LJ_MAX_UDATA))
    return NULL;
  lj_gc_check(L);
  mt_tv = lj_tab_getint(tabV(registry(L)), (int32_t)mt_ref);
  if (LJ_UNLIKELY(!mt_tv || !tvistab(mt_tv)))
    return NULL;
  mt = tabV(mt_tv);
  ud = lj_udata_new(L, (MSize)sz, getcurrenv(L));
  /* NOBARRIER: ud is freshly allocated white. */
  setgcref(ud->metatable, obj2gco(mt));
  setudataV(L, L->top, ud);
  incr_top(L);
  return uddata(ud);
}

#ifndef SJ_COMP_MT_SAFE
#define SJ_COMP_MT_SAFE   1u
#define SJ_COMP_MT_UNSAFE 2u
#define SJ_COMP_MT_PROP   3u
#endif

static int sj_check_one_comp_no_field(cTValue *elem, GCstr *s_field,
                                      GCstr *s_under, GCstr *mm_idx,
                                      GCstr *mm_mt,
                                      const void *class_idx_fn,
                                      const void **mt_ptrs, uint8_t *mt_states,
                                      uint32_t mt_mask)
{
  GCtab *comp, *mt;
  cTValue *v;
  if (!tvistab(elem))
    return 0;
  comp = tabV(elem);
  v = lj_tab_getstr(comp, s_field);
  if (v && !tvisnil(v))
    return 0;
  mt = tabref(comp->metatable);
  if (mt != NULL) {
    uint8_t st = 0u;
    uint32_t slot = 0u;
    int use_cache = (mt_ptrs != NULL && mt_states != NULL);
    if (use_cache) {
      slot = (uint32_t)((((uintptr_t)mt >> 4) ^ ((uintptr_t)mt >> 12)) & mt_mask);
      if (mt_ptrs[slot] == (const void *)mt && mt_states[slot] != 0u)
        st = mt_states[slot];
    }
    if (st == 0u) {
      cTValue *idx_tv = lj_tab_getstr(mt, mm_idx);
      st = SJ_COMP_MT_UNSAFE;
      if (!idx_tv || tvisnil(idx_tv)) {
        st = SJ_COMP_MT_SAFE;
      } else {
        GCtab *mtmt = tabref(mt->metatable);
        int mt_inherits = 0;
        if (mtmt && !(mtmt->nomm & (1u << MM_index))) {
          cTValue *midx = lj_tab_getstr(mtmt, mm_idx);
          if (midx && !tvisnil(midx))
            mt_inherits = 1;
        }
        if (!mt_inherits) {
          if (tvistab(idx_tv) && tabV(idx_tv) == mt) {
            cTValue *mv = lj_tab_getstr(mt, s_field);
            st = (!mv || tvisnil(mv)) ? SJ_COMP_MT_SAFE : SJ_COMP_MT_UNSAFE;
          } else if (class_idx_fn != NULL && tvisfunc(idx_tv) &&
                     (const void *)funcV(idx_tv) == class_idx_fn) {
            cTValue *mtv = lj_tab_getstr(mt, mm_mt);
            if (!mtv || tvisnil(mtv)) {
              cTValue *mv = lj_tab_getstr(mt, s_field);
              st = (!mv || tvisnil(mv)) ? SJ_COMP_MT_PROP : SJ_COMP_MT_UNSAFE;
            }
          }
        }
      }
      if (use_cache) {
        mt_ptrs[slot] = (const void *)mt;
        mt_states[slot] = st;
      }
    }
    if (st != SJ_COMP_MT_SAFE && st != SJ_COMP_MT_PROP)
      return 0;
    if (st == SJ_COMP_MT_PROP) {
      cTValue *utv = lj_tab_getstr(comp, s_under);
      GCtab *ut;
      cTValue *uv;
      if (!utv || !tvistab(utv))
        return -1;
      ut = tabV(utv);
      if (tabref(ut->metatable) != NULL)
        return 0;
      uv = lj_tab_getstr(ut, s_field);
      if (uv && !tvisnil(uv))
        return 0;
    }
  }
  return 1;
}

/* Direct GCtab* scan verifying inst.components has no field_name (with
** caller-supplied per-metatable direct-mapped cache).
** Returns: 1 = proven absent, 0 = present/indeterminate, -1 = fallback.
*/
LUA_API int starvejit_check_components_no_field(lua_State *L, int ents_idx,
                                                uint32_t guid,
                                                const char *field_name,
                                                size_t field_len,
                                                const void *class_idx_fn,
                                                const void **mt_ptrs,
                                                uint8_t *mt_states,
                                                uint32_t mt_mask)
{
  global_State *g;
  cTValue *map_tv, *inst_tv, *comps_tv;
  GCtab *inst, *comps;
  GCstr *s_comps, *s_field, *s_under, *mm_idx, *mm_mt;
  uint32_t i, asize, hmask;

  if (LJ_UNLIKELY(!L || !field_name))
    return -1;
  map_tv = index2adr(L, ents_idx);
  if (!tvistab(map_tv))
    return -1;
  inst_tv = sj_tab_rawget_u32(L, tabV(map_tv), guid);
  if (!inst_tv || !tvistab(inst_tv))
    return -1;
  inst = tabV(inst_tv);

  s_comps = lj_str_new(L, "components", 10);
  comps_tv = lj_tab_getstr(inst, s_comps);
  if (!comps_tv || tvisnil(comps_tv))
    return tabref(inst->metatable) == NULL ? 1 : -1;
  if (!tvistab(comps_tv))
    return -1;
  comps = tabV(comps_tv);
  if (tabref(comps->metatable) != NULL)
    return -1;

  g = G(L);
  s_field = lj_str_new(L, field_name, field_len);
  s_under = lj_str_new(L, "_", 1);
  mm_idx = mmname_str(g, MM_index);
  mm_mt = mmname_str(g, MM_metatable);

  asize = comps->asize;
#if LJ_GC64
  if (sj_tab_is_shaped(comps)) {
    SJShape *sh = sj_tab_shape(comps);
    const TValue *slots = tvref(comps->array);
    for (i = 0; i < sh->nkeys; i++) {
      if (!tvisnil(&slots[i])) {
        int r = sj_check_one_comp_no_field(&slots[i], s_field, s_under, mm_idx,
                                           mm_mt, class_idx_fn, mt_ptrs,
                                           mt_states, mt_mask);
        if (r <= 0)
          return r;
      }
    }
    return 1;
  }
#endif
  if (asize > 0) {
    const TValue *arr = tvref(comps->array);
    for (i = 0; i < asize; i++) {
      if (!tvisnil(&arr[i])) {
        int r = sj_check_one_comp_no_field(&arr[i], s_field, s_under, mm_idx,
                                           mm_mt, class_idx_fn, mt_ptrs,
                                           mt_states, mt_mask);
        if (r <= 0)
          return r;
      }
    }
  }
  hmask = comps->hmask;
  if (hmask > 0) {
    const Node *node = noderef(comps->node);
    for (i = 0; i <= hmask; i++) {
      if (!tvisnil(&node[i].val)) {
        int r = sj_check_one_comp_no_field(&node[i].val, s_field, s_under, mm_idx,
                                           mm_mt, class_idx_fn, mt_ptrs,
                                           mt_states, mt_mask);
        if (r <= 0)
          return r;
      }
    }
  }
  return 1;
}

static int sj_tab_is_completely_empty(const GCtab *t)
{
  uint32_t i, asize = t->asize, hmask = t->hmask;
#if LJ_GC64
  if (sj_tab_is_shaped(t)) {
    SJShape *sh = sj_tab_shape(t);
    const TValue *slots = tvref(t->array);
    for (i = 0; i < sh->nkeys; i++) {
      if (!tvisnil(&slots[i]))
        return 0;
    }
    return 1;
  }
#endif
  if (asize > 0) {
    const TValue *arr = tvref(t->array);
    for (i = 0; i < asize; i++) {
      if (!tvisnil(&arr[i]))
        return 0;
    }
  }
  if (hmask > 0) {
    const Node *node = noderef(t->node);
    for (i = 0; i <= hmask; i++) {
      if (!tvisnil(&node[i].val))
        return 0;
    }
  }
  return 1;
}

/* Zero-allocation, zero-GC, zero-throw interned string probe + stack root pin.
** If (str, len) is currently interned in G(L)->str.tab: resurrects if dead,
** pushes onto L->top (provided L->top < L->maxstack), and returns (const void *)sx.
** If not interned (or stack has 0 free slots): pushes nothing and returns NULL.
*/
LUA_API const void *starvejit_find_interned_str_pin(lua_State *L,
                                                    const char *str,
                                                    size_t len)
{
  GCstr *sx;
  if (LJ_UNLIKELY(!L || (len > 0 && !str)))
    return NULL;
#if defined(STARVEJIT) && LJ_HASJIT
  if (LJ_UNLIKELY(sj_direct_reentry_guard_top_cp(L) != LUA_OK)) {
    L->top--;
    setnilV(L->top);
    return NULL;
  }
#endif
  if (LJ_UNLIKELY(L->top >= tvref(L->maxstack)))
    return NULL;
  sx = lj_str_find_interned(L, str, len);
  if (!sx)
    return NULL;
  setstrV(L, L->top, sx);
  L->top++;
  return (const void *)sx;
}

/* Direct GCtab* dirty-event filter across inst.event_listeners, sg, and brain.
** Returns:
**   -1 : invalid args or Ents[guid] is not a table
**    0 : bailed (override / non-stock sg or brain / metatable -> skip_mask zeroed)
**    1 : filter completed (skip_mask[i] = 1 iff event i proven no-op;
**        for ev_count == 0, returns 1 iff proven safe to skip ALL events).
*/
LUA_API int starvejit_filter_dirty_events_ex(lua_State *L, int ents_idx,
                                             uint32_t guid, int sg_brain_ok,
                                             const void *stock_sg_mt,
                                             const void *stock_sg_islist_fn,
                                             const void *stock_brain_push_fn,
                                             const void **brain_mt_cache,
                                             uint8_t *brain_mt_state,
                                             uint32_t brain_mt_mask,
                                             const char *const *ev_ptrs,
                                             const uint32_t *ev_lens,
                                             size_t ev_count,
                                             uint8_t *skip_mask,
                                             const void *expected_es_mt)
{
  global_State *g;
  cTValue *map_tv, *inst_tv, *tv;
  GCtab *inst;
  GCtab *el = NULL, *cs_ev = NULL, *sg_ev = NULL, *br_ev = NULL;
  GCstr *s_pe, *s_pe_int, *s_sg, *s_br, *s_el, *s_ev, *mm_idx;
  size_t i;

  if (ev_count > 0 && skip_mask)
    memset(skip_mask, 0, ev_count);
  if (LJ_UNLIKELY(!L || (ev_count > 0 && (!ev_ptrs || !skip_mask))))
    return -1;
  map_tv = index2adr(L, ents_idx);
  if (!tvistab(map_tv))
    return -1;
  inst_tv = sj_tab_rawget_u32(L, tabV(map_tv), guid);
  if (!inst_tv || !tvistab(inst_tv))
    return -1;
  inst = tabV(inst_tv);
  if (expected_es_mt != NULL &&
      (const void *)tabref(inst->metatable) != expected_es_mt)
    return 0;
  g = G(L);

  s_pe = lj_str_find_interned(L, "PushEvent", 9);
  tv = s_pe ? lj_tab_getstr(inst, s_pe) : NULL;
  if (tv && !tvisnil(tv))
    return 0;

  s_pe_int = lj_str_find_interned(L, "PushEvent_Internal", 18);
  tv = s_pe_int ? lj_tab_getstr(inst, s_pe_int) : NULL;
  if (tv && !tvisnil(tv))
    return 0;

  mm_idx = mmname_str(g, MM_index);
  s_sg = lj_str_find_interned(L, "sg", 2);
  s_ev = lj_str_find_interned(L, "events", 6);

  /* 1. Validate inst.sg if truthy. */
  tv = s_sg ? lj_tab_getstr(inst, s_sg) : NULL;
  if (tv && tvistruecond(tv)) {
    GCtab *sg, *cs, *sgdef;
    GCstr *s_islist, *s_cs;
    cTValue *v;
    int raw_nil, raw_stock;
    if (!sg_brain_ok || !tvistab(tv) || !s_ev)
      return 0;
    sg = tabV(tv);
    v = s_pe ? lj_tab_getstr(sg, s_pe) : NULL;
    if (v && !tvisnil(v))
      return 0;
    s_islist = lj_str_find_interned(L, "IsListeningForEvent", 19);
    v = s_islist ? lj_tab_getstr(sg, s_islist) : NULL;
    raw_nil = (!v || tvisnil(v));
    raw_stock = (!raw_nil && stock_sg_islist_fn != NULL && tvisfunc(v) &&
                 (const void *)funcV(v) == stock_sg_islist_fn);
    if (!raw_stock) {
      GCtab *mt;
      if (!raw_nil)
        return 0;
      mt = tabref(sg->metatable);
      if (!mt)
        return 0;
      if (stock_sg_mt == NULL || (const void *)mt != stock_sg_mt) {
        cTValue *idx_tv = lj_tab_getstr(mt, mm_idx);
        cTValue *fn_tv;
        if (!idx_tv || !tvistab(idx_tv) || tabV(idx_tv) != mt)
          return 0;
        fn_tv = s_islist ? lj_tab_getstr(mt, s_islist) : NULL;
        if (!fn_tv || !tvisfunc(fn_tv) || stock_sg_islist_fn == NULL ||
            (const void *)funcV(fn_tv) != stock_sg_islist_fn)
          return 0;
      }
    }
    s_cs = lj_str_find_interned(L, "currentstate", 12);
    v = s_cs ? lj_tab_getstr(sg, s_cs) : NULL;
    if (!v || !tvistab(v))
      return 0;
    cs = tabV(v);
    v = lj_tab_getstr(cs, s_ev);
    if (!v || !tvistab(v) || tabref(tabV(v)->metatable) != NULL)
      return 0;
    cs_ev = tabV(v);

    v = lj_tab_getstr(sg, s_sg);
    if (!v || !tvistab(v))
      return 0;
    sgdef = tabV(v);
    v = lj_tab_getstr(sgdef, s_ev);
    if (!v || !tvistab(v) || tabref(tabV(v)->metatable) != NULL)
      return 0;
    sg_ev = tabV(v);
  }

  /* 2. Validate inst.brain if truthy. */
  s_br = lj_str_find_interned(L, "brain", 5);
  tv = s_br ? lj_tab_getstr(inst, s_br) : NULL;
  if (tv && tvistruecond(tv)) {
    GCtab *br;
    cTValue *v;
    int raw_nil, raw_stock;
    if (!sg_brain_ok || !tvistab(tv) || !s_ev)
      return 0;
    br = tabV(tv);
    v = s_pe ? lj_tab_getstr(br, s_pe) : NULL;
    raw_nil = (!v || tvisnil(v));
    raw_stock = (!raw_nil && stock_brain_push_fn != NULL && tvisfunc(v) &&
                 (const void *)funcV(v) == stock_brain_push_fn);
    if (!raw_stock) {
      GCtab *mt;
      uint8_t st = 0u;
      uint32_t slot = 0u;
      int use_cache = (brain_mt_cache != NULL && brain_mt_state != NULL);
      if (!raw_nil)
        return 0;
      mt = tabref(br->metatable);
      if (!mt)
        return 0;
      if (use_cache) {
        slot = (uint32_t)((((uintptr_t)mt >> 4) ^ ((uintptr_t)mt >> 12)) &
                          brain_mt_mask);
        if (brain_mt_cache[slot] == (const void *)mt &&
            brain_mt_state[slot] != 0u)
          st = brain_mt_state[slot];
      }
      if (st == 0u) {
        cTValue *idx_tv = lj_tab_getstr(mt, mm_idx);
        cTValue *fn_tv = NULL;
        int ok = 0;
        if (idx_tv && tvistab(idx_tv) && tabV(idx_tv) == mt) {
          fn_tv = s_pe ? lj_tab_getstr(mt, s_pe) : NULL;
          if (fn_tv && tvisfunc(fn_tv) && stock_brain_push_fn != NULL &&
              (const void *)funcV(fn_tv) == stock_brain_push_fn)
            ok = 1;
        }
        st = ok ? 1u : 2u;
        if (use_cache) {
          brain_mt_cache[slot] = (const void *)mt;
          brain_mt_state[slot] = st;
        }
      }
      if (st != 1u)
        return 0;
    }
    v = lj_tab_getstr(br, s_ev);
    if (!v || !tvistab(v) || tabref(tabV(v)->metatable) != NULL)
      return 0;
    br_ev = tabV(v);
  }

  /* 3. Extract inst.event_listeners (nil/false or plain table). */
  s_el = lj_str_find_interned(L, "event_listeners", 15);
  tv = s_el ? lj_tab_getstr(inst, s_el) : NULL;
  if (tv && tvistruecond(tv)) {
    if (!tvistab(tv) || tabref(tabV(tv)->metatable) != NULL)
      return 0;
    el = tabV(tv);
  }

  /* Early all-events skip probe mode (ev_count == 0). */
  if (ev_count == 0) {
    if (cs_ev || sg_ev || br_ev)
      return 0;
    if (el != NULL && !sj_tab_is_completely_empty(el))
      return 0;
    return 1;
  }

  /* 4. Per-event exact listener check (uninterned event => 0 listeners). */
  for (i = 0; i < ev_count; i++) {
    const char *ep = ev_ptrs[i];
    GCstr *sev;
    size_t elen;
    cTValue *v;
    if (!ep) {
      skip_mask[i] = 0;
      continue;
    }
    elen = ev_lens ? (size_t)ev_lens[i] : strlen(ep);
    sev = lj_str_find_interned(L, ep, elen);
    if (!sev) {
      skip_mask[i] = 1;
      continue;
    }
    if (el && (v = lj_tab_getstr(el, sev)) != NULL && tvistruecond(v))
      continue;
    if (cs_ev && (v = lj_tab_getstr(cs_ev, sev)) != NULL && !tvisnil(v))
      continue;
    if (sg_ev && (v = lj_tab_getstr(sg_ev, sev)) != NULL && !tvisnil(v))
      continue;
    if (br_ev && (v = lj_tab_getstr(br_ev, sev)) != NULL && tvistruecond(v))
      continue;
    skip_mask[i] = 1;
  }
  return 1;
}

LUA_API int starvejit_filter_dirty_events(lua_State *L, int ents_idx,
                                          uint32_t guid, int sg_brain_ok,
                                          const void *stock_sg_mt,
                                          const void *stock_sg_islist_fn,
                                          const void *stock_brain_push_fn,
                                          const void **brain_mt_cache,
                                          uint8_t *brain_mt_state,
                                          uint32_t brain_mt_mask,
                                          const char *const *ev_ptrs,
                                          const uint32_t *ev_lens,
                                          size_t ev_count,
                                          uint8_t *skip_mask)
{
  return starvejit_filter_dirty_events_ex(L, ents_idx, guid, sg_brain_ok,
                                          stock_sg_mt, stock_sg_islist_fn,
                                          stock_brain_push_fn, brain_mt_cache,
                                          brain_mt_state, brain_mt_mask,
                                          ev_ptrs, ev_lens, ev_count,
                                          skip_mask, NULL);
}

/* Direct GCtab* dense 1-based uint16 array reader (IR_CALLXS-safe, no L needed).
** Returns: 0..max_n on dense pure-numeric 1..N array (no key 0, no holes,
**          no hash entries), or -1 on fallback/invalid/overflow.
*/
LUA_API int starvejit_read_dense_u16_table(void *tab_ptr,
                                           uint16_t *out, int max_n)
{
  const GCtab *t = (const GCtab *)tab_ptr;
  uint32_t asize, hmask, i, len = 0;
  const TValue *arr;

  if (LJ_UNLIKELY(!t || max_n < 0 || (max_n > 0 && !out)))
    return -1;
#if LJ_GC64
  if (sj_tab_is_shaped(t)) {
    SJShape *sh = sj_tab_shape(t);
    const TValue *slots = tvref(t->array);
    for (i = 0; i < sh->nkeys; i++) {
      if (!tvisnil(&slots[i]))
        return -1;
    }
    return 0;
  }
#endif
  hmask = t->hmask;
  if (hmask > 0) {
    const Node *node = noderef(t->node);
    for (i = 0; i <= hmask; i++) {
      if (!tvisnil(&node[i].val))
        return -1;
    }
  }
  asize = t->asize;
  if (asize == 0)
    return 0;
  arr = tvref(t->array);
  if (!tvisnil(&arr[0]))
    return -1;
  for (i = 1; i < asize; i++) {
    const TValue *v = &arr[i];
    if (tvisnil(v))
      break;
    if (!tvisnumber(v))
      return -1;
    if ((int)len >= max_n)
      return -1;
    out[len++] = tvisint(v) ? (uint16_t)intV(v) : (uint16_t)lj_num2int(numV(v));
  }
  for (; i < asize; i++) {
    if (!tvisnil(&arr[i]))
      return -1;  /* Sparse tail: fallback. */
  }
  return (int)len;
}

LUA_API int starvejit_read_dense_u16_array(lua_State *L, int idx,
                                           uint16_t *out, int max_n)
{
  cTValue *tv;
  if (LJ_UNLIKELY(!L))
    return -1;
  tv = index2adr(L, idx);
  if (!tvistab(tv))
    return -1;
  return starvejit_read_dense_u16_table((void *)tabV(tv), out, max_n);
}

/* -- Host-registered direct-to-native C++ intrinsic table ---------------- */

LJ_STATIC_ASSERT(SJ_DIRECT_MAX_NATIVE_ARGS == 10);
LJ_STATIC_ASSERT(sizeof(((SJDirectEntry *)0)->arg_kinds) == SJ_DIRECT_MAX_NATIVE_ARGS);
LJ_STATIC_ASSERT(sizeof(((SJDirectEntry *)0)->arg_lua_idx) == SJ_DIRECT_MAX_NATIVE_ARGS);

static uint32_t sj_direct_hash(lua_CFunction f, uint8_t match_uv0, void *uv0)
{
  uint64_t k1 = (uint64_t)(uintptr_t)f;
  uint64_t k2 = match_uv0
    ? ((uint64_t)(uintptr_t)uv0 ^ 0x9e3779b97f4a7c15ULL) : 0ULL;
  uint64_t h = (k1 >> 4) ^ (k1 * 0xbf58476d1ce4e5b9ULL) ^
               (k2 >> 3) ^ (k2 * 0x94d049bb133111ebULL);
  return (uint32_t)((h ^ (h >> 32)) & (SJ_DIRECT_HTSIZE - 1u));
}

static const SJDirectEntry *sj_direct_probe(const SJDirectEntry *tab,
                                            lua_CFunction f,
                                            uint8_t match_uv0, void *uv0)
{
  uint32_t mask = SJ_DIRECT_HTSIZE - 1u;
  uint32_t idx = sj_direct_hash(f, match_uv0, uv0);
  uint32_t step;
  for (step = 0; step < SJ_DIRECT_HTSIZE; step++) {
    const SJDirectEntry *e = &tab[(idx + step) & mask];
    if (e->lua_cfunc == NULL)
      return NULL;
    if (e->lua_cfunc == f && e->match_uv0_lud == match_uv0 &&
        (!match_uv0 || e->expected_uv0_lud == uv0))
      return e;
  }
  return NULL;
}

const SJDirectEntry *sj_direct_lookup(global_State *g, GCfunc *fn)
{
  const SJDirectEntry *tab;
  const SJDirectEntry *e;
  if (!g->sj_direct_tab || g->sj_direct_count == 0 || !fn || !iscfunc(fn))
    return NULL;
  tab = (const SJDirectEntry *)g->sj_direct_tab;
  if (fn->c.nupvalues >= 1 && tvislightud(&fn->c.upvalue[0])) {
    void *uv0 = lightudV(g, &fn->c.upvalue[0]);
    e = sj_direct_probe(tab, fn->c.f, 1, uv0);
    if (e) return e;
  }
  return sj_direct_probe(tab, fn->c.f, 0, NULL);
}

void sj_direct_free(global_State *g)
{
  if (g->sj_direct_tab) {
    g->allocf(g->allocd, g->sj_direct_tab,
              SJ_DIRECT_HTSIZE * sizeof(SJDirectEntry), 0);
    g->sj_direct_tab = NULL;
    g->sj_direct_count = 0;
  }
}

LUA_API int starvejit_register_direct_cfunc(lua_State *L,
                                            const SJDirectCFuncDesc *desc)
{
  global_State *g;
  SJDirectEntry entry;
  SJDirectEntry *tab;
  uint32_t i, idx, mask, step;
  uint8_t next_lua = 0, last_str_lua = 0xff;
  int has_self = 0, has_out3 = 0;

  if (!L || !desc || !desc->lua_cfunc || !desc->native_fn)
    return -1;
  if (desc->nlua_args > SJ_CCALL_MAXARGS ||
      desc->nnative_args > SJ_DIRECT_MAX_NATIVE_ARGS)
    return -1;
  if (desc->min_lua_args > desc->nlua_args)
    return -1;
  if (desc->ret_kind > SJ_DRET_TAB)
    return -1;

  memset(&entry, 0, sizeof(entry));
  entry.lua_cfunc = desc->lua_cfunc;
  entry.match_uv0_lud = desc->match_uv0_lud ? 1 : 0;
  entry.expected_uv0_lud = entry.match_uv0_lud ? desc->expected_uv0_lud : NULL;
  entry.native_fn = desc->native_fn;
  entry.nlua_args = desc->nlua_args;
  entry.min_lua_args = desc->min_lua_args ? desc->min_lua_args : desc->nlua_args;
  entry.nnative_args = desc->nnative_args;
  entry.ret_kind = desc->ret_kind;
  entry.flags = desc->flags & (SJ_DCALL_NOFPRCLOBBER | SJ_DCALL_PURE_READ | SJ_DCALL_NO_TAB_MUT);
  entry.str_hash_fn = desc->str_hash_fn;

  for (i = 0; i < desc->nnative_args; i++) {
    uint8_t kind = desc->arg_kinds[i];
    uint8_t pos = desc->arg_lua_pos[i];
    uint8_t lidx;
    if (kind == SJ_DARG_NONE || kind > SJ_DARG_OPT_TAB_PTR)
      return -1;
    entry.arg_kinds[i] = kind;
    if (kind == SJ_DARG_OUT3_PTR || kind == SJ_DARG_LUA_STATE) {
      entry.arg_lua_idx[i] = 0xff;
      if (kind == SJ_DARG_OUT3_PTR)
        has_out3 = 1;
      last_str_lua = 0xff;
      continue;
    }
    if (pos != 0) {
      if (pos > desc->nlua_args)
        return -1;
      lidx = (uint8_t)(pos - 1);
    } else if (kind == SJ_DARG_STR_LEN && last_str_lua != 0xff) {
      lidx = last_str_lua;
    } else {
      if (next_lua >= desc->nlua_args)
        return -1;
      lidx = next_lua++;
    }
    entry.arg_lua_idx[i] = lidx;
    last_str_lua = (kind == SJ_DARG_STR_PTR) ? lidx : 0xff;

    if (kind == SJ_DARG_SELF_THIS || kind == SJ_DARG_OPT_UDATA_THIS) {
      has_self = 1;
    } else if (kind == SJ_DARG_STR_HASH || kind == SJ_DARG_NUM_OR_STRHASH) {
      if (!desc->str_hash_fn)
        return -1;
    }
  }

  if ((desc->ret_kind == SJ_DRET_OPT_NUM || desc->ret_kind == SJ_DRET_NUM3 ||
       desc->ret_kind == SJ_DRET_NUM2) && !has_out3)
    return -1;

  if (has_self) {
    size_t mtlen;
    uint32_t need_len;
    if (!desc->ud_mt_name || desc->ud_mt_name[0] == '\0')
      return -1;
    mtlen = strlen(desc->ud_mt_name);
    if (mtlen >= SJ_DIRECT_MT_MAX)
      return -1;
    memcpy(entry.ud_mt_name, desc->ud_mt_name, mtlen + 1);
    entry.ud_mt_len = (uint8_t)mtlen;
    entry.tag_ofs = desc->tag_ofs;
    entry.this_ofs = desc->this_ofs;
    entry.expected_tag = desc->expected_tag;
    need_len = (uint32_t)desc->this_ofs + (uint32_t)sizeof(void *);
    if (desc->expected_tag) {
      uint32_t tag_end = (uint32_t)desc->tag_ofs + (uint32_t)sizeof(void *);
      if (tag_end > need_len) need_len = tag_end;
    }
    entry.min_ud_len = (desc->min_ud_len > need_len) ? desc->min_ud_len : need_len;
  }

  g = G(L);
  if (!g->sj_direct_tab) {
    size_t bytes = SJ_DIRECT_HTSIZE * sizeof(SJDirectEntry);
    tab = (SJDirectEntry *)g->allocf(g->allocd, NULL, 0, bytes);
    if (!tab) return -1;
    memset(tab, 0, bytes);
    g->sj_direct_tab = tab;
    g->sj_direct_count = 0;
  } else {
    tab = (SJDirectEntry *)g->sj_direct_tab;
  }

  mask = SJ_DIRECT_HTSIZE - 1u;
  idx = sj_direct_hash(entry.lua_cfunc, entry.match_uv0_lud,
                       entry.expected_uv0_lud);
  for (step = 0; step < SJ_DIRECT_HTSIZE; step++) {
    SJDirectEntry *slot = &tab[(idx + step) & mask];
    if (slot->lua_cfunc == NULL) {
      if (g->sj_direct_count >= (SJ_DIRECT_HTSIZE * 3u) / 4u)
        return -1;
      *slot = entry;
      g->sj_direct_count++;
      return 0;
    }
    if (slot->lua_cfunc == entry.lua_cfunc &&
        slot->match_uv0_lud == entry.match_uv0_lud &&
        (!entry.match_uv0_lud ||
         slot->expected_uv0_lud == entry.expected_uv0_lud)) {
      entry.generation = slot->generation + 1;
      *slot = entry;
      g->sj_mjit_gc_epoch++;  /* Retire old method call-site descriptors too. */
      return 0;
    }
  }
  return -1;
}

LUA_API int starvejit_set_ffi_lex_allow(lua_State *L, int allow)
{
  global_State *g;
  int prev;
  if (!L) return 0;
  g = G(L);
  prev = (int)g->sj_ffi_lex_allow;
  g->sj_ffi_lex_allow = allow ? 1u : 0u;
  return prev;
}
#endif

