/*
** State and stack handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#define lj_state_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_buf.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_func.h"
#include "lj_meta.h"
#include "lj_state.h"
#include "lj_frame.h"
#if LJ_HASFFI
#include "lj_ctype.h"
#endif
#include "lj_trace.h"
#include "lj_dispatch.h"
#include "lj_vm.h"
#include "lj_prng.h"
#include "lj_lex.h"
#include "lj_alloc.h"
#include "luajit.h"
#ifdef STARVEJIT
#include <stdlib.h>
#include "lj_ffrecord.h"
#include "lj_mjit.h"
#include "sj_profiler.h"
#endif

/* -- Stack handling ------------------------------------------------------ */

/* Stack sizes. */
#define LJ_STACK_MIN	LUA_MINSTACK	/* Min. stack size. */
#define LJ_STACK_MAX	LUAI_MAXSTACK	/* Max. stack size. */
#ifdef STARVEJIT
#define LJ_STACK_START	96			/* Starting stack size (coroutine C-call headroom). */
#else
#define LJ_STACK_START	(2*LJ_STACK_MIN)	/* Starting stack size. */
#endif
#define LJ_STACK_MAXEX	(LJ_STACK_MAX + 1 + LJ_STACK_EXTRA)
#define LJ_STACK_ERREX	(1 + 2*LJ_STACK_MIN)	/* Extra for error handling. */
#ifdef STARVEJIT
#define SJ_MAXCALLS_ERREX	200		/* Extra call frames for error handler (Lua 5.1 parity). */
#endif

/* Explanation for LJ_STACK_EXTRA:
**
** Calls to metamethods store their arguments beyond the current top
** without checking for the stack limit. This avoids stack resizes which
** would invalidate passed TValue pointers. The stack check is performed
** later by the function header. This can safely resize the stack or raise
** an error. Thus we need some extra slots beyond the current stack limit.
**
** Most metamethods need 4 slots above top (cont, mobj, arg1, arg2) plus
** one extra slot if mobj is not a function. Only lj_meta_tset needs 5
** slots above top, but then mobj is always a function. So we can get by
** with 5 extra slots.
** LJ_FR2: We need 2 more slots for the frame PC and the continuation PC.
**
** Explanation for LJ_STACK_ERREX:
**
** The 1 is space for the error message, and 2 * LJ_STACK_MIN is for
** the lj_state_checkstack() call in lj_err_run().
*/

/* Resize stack slots and adjust pointers in state. */
static void resizestack(lua_State *L, MSize n)
{
  TValue *st, *oldst = tvref(L->stack);
  ptrdiff_t delta;
  MSize oldsize = L->stacksize;
#ifdef STARVEJIT
  MSize origsize = oldsize;
#endif
  MSize realsize = n + 1 + LJ_STACK_EXTRA;
  GCobj *up;
  lj_assertL((MSize)(tvref(L->maxstack)-oldst) == L->stacksize-LJ_STACK_EXTRA-1,
	     "inconsistent stack size");
#ifdef STARVEJIT
  {
    global_State *g = G(L);
    GG_State *GG = G2GG(g);
    if (LJ_UNLIKELY(GG->sj_def_stack_n != 0))
      sj_state_sync_and_relocate_deferred(L);
    if (LJ_UNLIKELY((g->sj_ccall_depth > 0 || tvref(g->jit_base) != NULL) &&
                    oldst != NULL && oldsize > 0)) {
      /* Keep oldst intact while a suspended JIT trace may still hold REF_BASE
      ** (rbp) pointing into oldst, and capture a baseline snapshot so any
      ** subsequent asm_stack_restore writes into oldst are synced into L->stack
      ** before draining. All allocations here are transactional: any OOM
      ** discards new allocations and leaves oldst/L->stack untouched. */
      size_t oldbytes = (size_t)oldsize * sizeof(TValue);
      MSize copy_n = oldsize < realsize ? oldsize : realsize;
      MSize top_ofs = (L->top > oldst) ? (MSize)(L->top - oldst) : 0;
      uint8_t was_empty = (GG->sj_def_stack_n == 0);
      TValue *baseline;
      SJDeferredStack *node = NULL;
      st = (TValue *)lj_mem_realloc_nosample(L, NULL, 0,
				(MSize)(realsize*sizeof(TValue)));
      baseline = (TValue *)g->allocf(g->allocd, NULL, 0, oldbytes);
      if (LJ_UNLIKELY(baseline == NULL)) {
        lj_mem_free(g, st, (size_t)realsize * sizeof(TValue));
        lj_err_mem(L);
      }
      if (GG->sj_def_stack_n >= 8u) {
        node = (SJDeferredStack *)g->allocf(
            g->allocd, NULL, 0, sizeof(SJDeferredStack));
        if (LJ_UNLIKELY(node == NULL)) {
          g->allocf(g->allocd, baseline, oldbytes, 0);
          lj_mem_free(g, st, (size_t)realsize * sizeof(TValue));
          lj_err_mem(L);
        }
      }
      memcpy(baseline, oldst, oldbytes);
      memcpy(st, oldst, (size_t)copy_n * sizeof(TValue));
      if (GG->sj_def_stack_n < 8u) {
        SJDeferredStackEntry *e = &GG->sj_def_stacks[GG->sj_def_stack_n++];
        e->owner_L = L;
        e->ptr = oldst;
        e->baseline = baseline;
        e->bytes = oldbytes;
        e->safe_top_ofs = top_ofs;
      } else {
        node->next = NULL;
        node->e.owner_L = L;
        node->e.ptr = oldst;
        node->e.baseline = baseline;
        node->e.bytes = oldbytes;
        node->e.safe_top_ofs = top_ofs;
        if (GG->sj_def_stack_ovf_tail)
          GG->sj_def_stack_ovf_tail->next = node;
        else
          GG->sj_def_stack_ovf = node;
        GG->sj_def_stack_ovf_tail = node;
      }
#if LJ_HASJIT
      if (was_empty)
        sj_trace_unpatch_all_exits(G2J(g));
#endif
      g->sj_ccall_need_flush = 1;
    } else {
      st = (TValue *)lj_mem_realloc_nosample(L, tvref(L->stack),
				(MSize)(oldsize*sizeof(TValue)),
				(MSize)(realsize*sizeof(TValue)));
    }
  }
#else
  st = (TValue *)lj_mem_realloc_nosample(L, tvref(L->stack),
				(MSize)(oldsize*sizeof(TValue)),
				(MSize)(realsize*sizeof(TValue)));
#endif
  setmref(L->stack, st);
  delta = (char *)st - (char *)oldst;
  setmref(L->maxstack, st + n);
  while (oldsize < realsize)  /* Clear new slots. */
    setnilV(st + oldsize++);
  L->stacksize = realsize;
#ifdef STARVEJIT
  if (obj2gco(L) == gcref(G(L)->cur_L) &&
      (size_t)(mref(G(L)->jit_base, char) - (char *)oldst) < (size_t)origsize * sizeof(TValue))
    setmref(G(L)->jit_base, mref(G(L)->jit_base, char) + delta);
#else
  if ((size_t)(mref(G(L)->jit_base, char) - (char *)oldst) < (size_t)oldsize * sizeof(TValue))
    setmref(G(L)->jit_base, mref(G(L)->jit_base, char) + delta);
#endif
  L->base = (TValue *)((char *)L->base + delta);
  L->top = (TValue *)((char *)L->top + delta);
  for (up = gcref(L->openupval); up != NULL; up = gcnext(up))
    setmref(gco2uv(up)->v, (TValue *)((char *)uvval(gco2uv(up)) + delta));
#ifdef STARVEJIT
  if (L->sj_tc_top)
    L->sj_tc_top = (TValue *)((char *)L->sj_tc_top + delta);
  if (origsize < 32768u && realsize >= 32768u) {
    L->sj_call_budget = 0;
    G(L)->sj_deep_active++;
  } else if (origsize >= 32768u && realsize < 32768u) {
    L->sj_call_budget = LUAI_MAXCALLS;
    G(L)->sj_deep_active--;
  }
  if (realsize > origsize)
    sj_prof_on_alloc(L, (size_t)(realsize - origsize) * sizeof(TValue),
                     SJ_PROF_ALLOC_THREAD);
#endif
}

/* Relimit stack after error, in case the limit was overdrawn. */
#ifdef STARVEJIT
static uint32_t sj_count_call_frames(lua_State *L)
{
  cTValue *frame, *bot = tvref(L->stack) + LJ_FR2;
  uint32_t depth = 0;
  for (frame = L->base - 1; frame > bot; ) {
    if (frame_gc(frame) != obj2gco(L) &&
        !frame_isvarg(frame) &&
        frame_typep(frame) != FRAME_CP)
      depth++;
    frame = frame_prev(frame);
  }
  return depth;
}

void LJ_FASTCALL sj_sync_call_budget(lua_State *L)
{
  uint32_t depth = sj_count_call_frames(L);
  uint32_t lim = L->sj_call_limit ? L->sj_call_limit : LUAI_MAXCALLS;
  L->sj_call_budget = (depth < lim) ? (int32_t)(lim - depth) : 0;
}

void LJ_FASTCALL sj_refill_call_budget(lua_State *L)
{
  uint32_t depth = sj_count_call_frames(L);
  uint32_t lim = L->sj_call_limit ? L->sj_call_limit : LUAI_MAXCALLS;
  if (LJ_LIKELY(depth <= lim)) {
    L->sj_call_budget = (int32_t)(lim - depth);
    return;
  }
  /* Call-frame overflow (> LUAI_MAXCALLS): unwind un-entered callee frame back
  ** to its Lua caller so error location & traceback match Lua 5.1 & stackov.lua.
  */
  if (L->base - 1 > tvref(L->stack) + LJ_FR2) {
    TValue *frame = L->base - 1;
    if (frame_islua(frame)) {
      const BCIns *caller_pc = frame_pc(frame);
      TValue *pframe = frame_prevl(frame);
      if (pframe > tvref(L->stack) + LJ_FR2) {
        L->base = pframe + 1;
        L->top = curr_topL(L);
        if (L->top > tvref(L->maxstack))
          L->top = L->base;
        if (L->cframe)
          setcframe_pc(cframe_raw(L->cframe), caller_pc);
      }
    } else if (curr_funcisL(L)) {
      L->top = L->base;
      setframe_gc(L->base - 1 - LJ_FR2, obj2gco(L), LJ_TTHREAD);
    }
  }
  if (L->sj_call_limit <= LUAI_MAXCALLS) {
    L->sj_call_limit = LUAI_MAXCALLS + SJ_MAXCALLS_ERREX;
    L->sj_call_budget = SJ_MAXCALLS_ERREX;
    lj_err_stkov(L);  /* May invoke an error handler (e.g. xpcall debug.traceback). */
  } else {
    /* Error handler itself exceeded LUAI_MAXCALLS + SJ_MAXCALLS_ERREX. */
    GCstr *em = lj_err_str(L, LJ_ERR_STKOV);
    if (L->top >= tvref(L->maxstack) && L->stacksize <= LJ_STACK_MAXEX)
      resizestack(L, L->stacksize + LJ_STACK_ERREX);
    setstrV(L, L->top++, em);
    lj_err_throw(L, LUA_ERRERR);
  }
}

/* Lua 5.1 tail-call depth parity: PUC-Rio checks depth+1 <= LUAI_MAXCALLS
** before collapsing the Lua caller frame. Called only when stacksize >= 32768
** and sj_call_budget <= 0; refills budget without decrementing so O(1) tail
** recursion at any depth < lim stays fast.
*/
void LJ_FASTCALL sj_check_tailcall_depth(lua_State *L)
{
  uint32_t depth = sj_count_call_frames(L);
  uint32_t lim = L->sj_call_limit ? L->sj_call_limit : LUAI_MAXCALLS;
  if (LJ_LIKELY(depth < lim)) {
    L->sj_call_budget = (int32_t)(lim - depth);
    return;
  }
  if (curr_funcisL(L)) {
    L->top = curr_topL(L);
    if (L->top > tvref(L->maxstack))
      L->top = L->base;
  }
  if (L->sj_call_limit <= LUAI_MAXCALLS) {
    L->sj_call_limit = LUAI_MAXCALLS + SJ_MAXCALLS_ERREX;
    L->sj_call_budget = SJ_MAXCALLS_ERREX;
    lj_err_stkov(L);
  } else {
    GCstr *em = lj_err_str(L, LJ_ERR_STKOV);
    if (L->top >= tvref(L->maxstack) && L->stacksize <= LJ_STACK_MAXEX)
      resizestack(L, L->stacksize + LJ_STACK_ERREX);
    setstrV(L, L->top++, em);
    lj_err_throw(L, LUA_ERRERR);
  }
}
#endif

void lj_state_relimitstack(lua_State *L)
{
#ifdef STARVEJIT
  if (LJ_UNLIKELY(L2GG(L)->sj_def_stack_n != 0 && G(L)->sj_ccall_depth == 0 &&
                  tvref(G(L)->jit_base) == NULL)) {
    sj_state_sync_and_relocate_deferred(L);
    sj_state_drain_deferred_stacks(G(L));
  }
  if (L->sj_call_limit > LUAI_MAXCALLS) {
    uint32_t depth = sj_count_call_frames(L);
    if (depth <= LUAI_MAXCALLS) {
      L->sj_call_limit = LUAI_MAXCALLS;
      L->sj_call_budget = (int32_t)(LUAI_MAXCALLS - depth);
    }
  }
#endif
  if (L->stacksize > LJ_STACK_MAXEX &&
      L->top-tvref(L->stack) < LJ_STACK_MAX - 1 - LJ_STACK_ERREX)
    resizestack(L, LJ_STACK_MAX);
}

/* Try to shrink the stack (called from GC). */
void lj_state_shrinkstack(lua_State *L, MSize used)
{
  if (L->stacksize > LJ_STACK_MAXEX)
    return;  /* Avoid stack shrinking while handling stack overflow. */
  if (4*used < L->stacksize &&
      2*(LJ_STACK_START+LJ_STACK_EXTRA) < L->stacksize &&
      /* Don't shrink stack of live trace or during active JIT C-call re-entry. */
#ifdef STARVEJIT
      G(L)->sj_ccall_depth == 0 &&
#endif
      (tvref(G(L)->jit_base) == NULL || obj2gco(L) != gcref(G(L)->cur_L)))
    resizestack(L, L->stacksize >> 1);
}

/* Try to grow stack. */
void LJ_FASTCALL lj_state_growstack(lua_State *L, MSize need)
{
  MSize n = L->stacksize + need;
  if (LJ_LIKELY(n < LJ_STACK_MAX)) {  /* The stack can grow as requested. */
    if (n < 2 * L->stacksize) {  /* Try to double the size. */
      n = 2 * L->stacksize;
      if (n > LJ_STACK_MAX)
	n = LJ_STACK_MAX;
    }
    resizestack(L, n);
  } else {  /* Request would overflow. Raise a stack overflow error. */
#ifdef STARVEJIT
    ptrdiff_t cp_want_ofs = -1;
#endif
    if (LJ_HASJIT) {
      TValue *base = tvref(G(L)->jit_base);
      if (base) L->base = base;
    }
    if (curr_funcisL(L)) {
      TValue *min_top = curr_topL(L);
#ifdef STARVEJIT
      TValue *cp_top = sj_cframe_frameless_cp_top(L);
      if (cp_top != NULL) {
        TValue *maxst = tvref(L->maxstack);
        TValue *stlim = tvref(L->stack) + L->stacksize - 1;
        TValue *floor_top = min_top > maxst ? maxst : min_top;
        TValue *want_top = L->top;
        if (want_top < cp_top)
          want_top = cp_top;
        if (want_top < floor_top)
          want_top = floor_top;
        if (want_top < L->base)
          want_top = L->base;
        cp_want_ofs = savestack(L, want_top);
        L->top = LJ_UNLIKELY(want_top > stlim) ? stlim : want_top;
      } else
#endif
      {
	L->top = min_top;
	if (L->top > tvref(L->maxstack)) {
	  /* The current Lua frame violates the stack, so replace it with a
	  ** dummy. This can happen when BC_IFUNCF is trying to grow the stack.
	  */
	  L->top = L->base;
	  setframe_gc(L->base - 1 - LJ_FR2, obj2gco(L), LJ_TTHREAD);
	}
      }
    }
    if (L->stacksize <= LJ_STACK_MAXEX) {
      /* An error handler might want to inspect the stack overflow error, but
      ** will need some stack space to run in. We give it a stack size beyond
      ** the normal limit in order to do so, then rely on lj_state_relimitstack
      ** calls during unwinding to bring us back to a conventional stack size.
      */
      resizestack(L, LJ_STACK_MAX + LJ_STACK_ERREX);
#ifdef STARVEJIT
      if (cp_want_ofs >= 0) {
        TValue *stlim = tvref(L->stack) + L->stacksize - 1;
        TValue *wtop = restorestack(L, cp_want_ofs);
        if (wtop < L->base)
          wtop = L->base;
        L->top = LJ_UNLIKELY(wtop > stlim) ? stlim : wtop;
      }
#endif
      lj_err_stkov(L);  /* May invoke an error handler. */
    } else {
      /* If we're here, then the stack overflow error handler is requesting
      ** to grow the stack even further. We have no choice but to abort the
      ** error handler.
      */
      GCstr *em = lj_err_str(L, LJ_ERR_STKOV);  /* Might OOM. */
      setstrV(L, L->top++, em);  /* There is always space to push an error. */
      lj_err_throw(L, LUA_ERRERR);  /* Does not invoke an error handler. */
    }
  }
}

void LJ_FASTCALL lj_state_growstack1(lua_State *L)
{
  lj_state_growstack(L, 1);
}

static TValue *cpgrowstack(lua_State *co, lua_CFunction dummy, void *ud)
{
  UNUSED(dummy);
  lj_state_growstack(co, *(MSize *)ud);
  return NULL;
}

int LJ_FASTCALL lj_state_cpgrowstack(lua_State *L, MSize need)
{
#if defined(STARVEJIT) && LJ_HASJIT
  global_State *g = G(L);
  GCRef saved_cur_L = g->cur_L;
  int status;
  if (LJ_UNLIKELY(tvref(g->jit_base) != NULL)) {
    /* Temporarily transition jit_base -> sj_ccall_depth so resizestack keeps
    ** oldst deferred while DWARF/Win64 SEH catches OOM/stkov at lj_vm_cpcall
    ** instead of unwinding the outer JIT trace via err_unwind_win_jit. */
    lua_State *cur_L = gcref(saved_cur_L) ? gco2th(gcref(saved_cur_L)) : L;
    TValue *saved_cur_st = tvref(cur_L->stack);
    TValue *saved_cur_base = cur_L->base;
    TValue *saved_jb = tvref(g->jit_base);
    ptrdiff_t cur_delta;
    int32_t saved_vmstate = g->vmstate;
    uint8_t bumped = 0;
    if (g->sj_ccall_depth < 255u) {
      g->sj_ccall_depth++;
      bumped = 1;
    }
    if (!g->sj_in_jit_ccall)
      cur_L->base = saved_jb;
    setmref(g->jit_base, NULL);
    setvmstate(g, INTERP);
    status = lj_vm_cpcall(L, NULL, &need, cpgrowstack);
    if (gcref(saved_cur_L) != NULL)
      setgcrefr(g->cur_L, saved_cur_L);
    if (bumped && g->sj_ccall_depth > 0)
      g->sj_ccall_depth--;
    cur_delta = (char *)tvref(cur_L->stack) - (char *)saved_cur_st;
    if (g->sj_in_jit_ccall || saved_jb == NULL)
      cur_L->base = (TValue *)((char *)saved_cur_base + cur_delta);
    else
      cur_L->base = (TValue *)((char *)saved_jb + cur_delta);
    setmref(g->jit_base, (TValue *)((char *)saved_jb + cur_delta));
    g->vmstate = saved_vmstate;
    return status;
  }
  status = lj_vm_cpcall(L, NULL, &need, cpgrowstack);
  if (gcref(saved_cur_L) != NULL)
    setgcrefr(g->cur_L, saved_cur_L);
  return status;
#else
  return lj_vm_cpcall(L, NULL, &need, cpgrowstack);
#endif
}

/* Allocate basic stack for new state. */
static void stack_init(lua_State *L1, lua_State *L)
{
  TValue *stend, *st = lj_mem_newvec_t(L, LJ_STACK_START+LJ_STACK_EXTRA, TValue, SJ_PROF_ALLOC_THREAD);
  setmref(L1->stack, st);
  L1->stacksize = LJ_STACK_START + LJ_STACK_EXTRA;
  stend = st + L1->stacksize;
  setmref(L1->maxstack, stend - LJ_STACK_EXTRA - 1);
  setthreadV(L1, st++, L1);  /* Needed for curr_funcisL() on empty stack. */
  if (LJ_FR2) setnilV(st++);
  L1->base = L1->top = st;
  while (st < stend)  /* Clear new slots. */
    setnilV(st++);
}

/* -- State handling ------------------------------------------------------ */

/* Open parts that may cause memory-allocation errors. */
static TValue *cpluaopen(lua_State *L, lua_CFunction dummy, void *ud)
{
  global_State *g = G(L);
  UNUSED(dummy);
  UNUSED(ud);
  stack_init(L, L);
  /* NOBARRIER: State initialization, all objects are white. */
  setgcref(L->env, obj2gco(lj_tab_new(L, 0, LJ_MIN_GLOBAL)));
  settabV(L, registry(L), lj_tab_new(L, 0, LJ_MIN_REGISTRY));
  lj_str_init(L);
  lj_meta_init(L);
  lj_lex_init(L);
  fixstring(lj_err_str(L, LJ_ERR_ERRMEM));  /* Preallocate memory error msg. */
  fixstring(lj_err_str(L, LJ_ERR_ERRERR));  /* Preallocate err in err msg. */
#ifdef STARVEJIT
  fixstring(lj_err_str(L, LJ_ERR_COSUSP));  /* Preallocate lua_resume err msg. */
#endif
  g->gc.threshold = 4*g->gc.total;
#if LJ_HASFFI
  lj_ctype_initfin(L);
#endif
  lj_trace_initstate(g);
  lj_err_verify();
  setgcref(g->vmthref, obj2gco(lj_state_new(L)));
  return NULL;
}

#ifdef STARVEJIT
void sj_state_drain_deferred_stacks(global_State *g)
{
  GG_State *GG = G2GG(g);
  uint8_t i;
  SJDeferredStack *node;
  for (i = 0; i < GG->sj_def_stack_n; i++) {
    SJDeferredStackEntry *e = &GG->sj_def_stacks[i];
    if (e->ptr)
      lj_mem_free(g, e->ptr, e->bytes);
    if (e->baseline)
      g->allocf(g->allocd, e->baseline, e->bytes, 0);
    e->owner_L = NULL;
    e->ptr = NULL;
    e->baseline = NULL;
    e->bytes = 0;
    e->safe_top_ofs = 0;
  }
  GG->sj_def_stack_n = 0;
  node = GG->sj_def_stack_ovf;
  GG->sj_def_stack_ovf = NULL;
  GG->sj_def_stack_ovf_tail = NULL;
  while (node) {
    SJDeferredStack *next = node->next;
    if (node->e.ptr)
      lj_mem_free(g, node->e.ptr, node->e.bytes);
    if (node->e.baseline)
      g->allocf(g->allocd, node->e.baseline, node->e.bytes, 0);
    g->allocf(g->allocd, node, sizeof(SJDeferredStack), 0);
    node = next;
  }
}

void sj_state_set_deferred_safe_top(lua_State *L, MSize safe_top_ofs)
{
  GG_State *GG = L2GG(L);
  uint8_t i;
  SJDeferredStack *node;
  for (i = 0; i < GG->sj_def_stack_n; i++) {
    SJDeferredStackEntry *e = &GG->sj_def_stacks[i];
    if (e->owner_L == L && e->safe_top_ofs < safe_top_ofs)
      e->safe_top_ofs = safe_top_ofs;
  }
  for (node = GG->sj_def_stack_ovf; node != NULL; node = node->next) {
    if (node->e.owner_L == L && node->e.safe_top_ofs < safe_top_ofs)
      node->e.safe_top_ofs = safe_top_ofs;
  }
}

int sj_state_has_deferred_for(lua_State *L)
{
  GG_State *GG;
  uint8_t i;
  SJDeferredStack *node;
  if (LJ_UNLIKELY(L == NULL))
    return 0;
  GG = L2GG(L);
  for (i = 0; i < GG->sj_def_stack_n; i++) {
    if (GG->sj_def_stacks[i].owner_L == L)
      return 1;
  }
  for (node = GG->sj_def_stack_ovf; node != NULL; node = node->next) {
    if (node->e.owner_L == L)
      return 1;
  }
  return 0;
}

static void sj_sync_one_deferred_entry(lua_State *L, global_State *g,
                                       TValue *cur_st, MSize cur_sz,
                                       SJDeferredStackEntry *e, int is_final)
{
  MSize nslots, k;
  uintptr_t lo, hi, bp;
  if (e->owner_L != L || !e->ptr || !e->baseline)
    return;
  nslots = (MSize)(e->bytes / sizeof(TValue));
  if (nslots > cur_sz) nslots = cur_sz;
  for (k = 0; k < nslots; k++) {
    if (e->ptr[k].u64 != e->baseline[k].u64 ||
        (is_final && k >= e->safe_top_ofs)) {
      cur_st[k].u64 = e->ptr[k].u64;
      e->baseline[k].u64 = e->ptr[k].u64;
    }
  }
  lo = (uintptr_t)e->ptr;
  hi = lo + e->bytes;
  bp = (uintptr_t)L->base;
  if (bp >= lo && bp <= hi)
    L->base = (TValue *)((char *)cur_st + (bp - lo));
  if (obj2gco(L) == gcref(g->cur_L)) {
    TValue *jb = tvref(g->jit_base);
    if (jb != NULL) {
      uintptr_t jp = (uintptr_t)jb;
      if (jp >= lo && jp <= hi)
        setmref(g->jit_base, (TValue *)((char *)cur_st + (jp - lo)));
    }
  }
}

void sj_state_sync_and_relocate_deferred(lua_State *L)
{
  global_State *g = G(L);
  GG_State *GG = G2GG(g);
  TValue *cur_st = tvref(L->stack);
  MSize cur_sz = L->stacksize;
  int is_final;
  uint8_t i;
  SJDeferredStack *node;
  if (GG->sj_def_stack_n == 0 || !cur_st)
    return;
  is_final = (g->sj_ccall_depth == 0 && tvref(g->jit_base) == NULL);
  for (i = 0; i < GG->sj_def_stack_n; i++)
    sj_sync_one_deferred_entry(L, g, cur_st, cur_sz, &GG->sj_def_stacks[i], is_final);
  for (node = GG->sj_def_stack_ovf; node != NULL; node = node->next)
    sj_sync_one_deferred_entry(L, g, cur_st, cur_sz, &node->e, is_final);
}
#endif

static void close_state(lua_State *L)
{
  global_State *g = G(L);
#ifdef STARVEJIT
  sj_prof_on_state_close(L);
  sj_state_drain_deferred_stacks(g);
#endif
  lj_func_closeuv(L, tvref(L->stack));
  lj_gc_freeall(g);
  lj_assertG(gcref(g->gc.root) == obj2gco(L),
	     "main thread is not first GC object");
  lj_assertG(g->str.num == 0, "leaked %d strings", g->str.num);
  lj_trace_freestate(g);
#ifdef STARVEJIT
  lj_mjit_freestate(g);
#endif
#if LJ_HASFFI
  lj_ctype_freestate(g);
#endif
  lj_str_freetab(g);
  if (g->gcgen.strdirty) {
    lj_mem_freevec(g, g->gcgen.strdirty, g->gcgen.strdirty_words, uint32_t);
    g->gcgen.strdirty = NULL;
    g->gcgen.strdirty_words = 0;
  }
  lj_buf_free(g, &g->tmpbuf);
  lj_mem_freevec(g, tvref(L->stack), L->stacksize, TValue);
#ifdef STARVEJIT
  sj_state_drain_deferred_stacks(g);
  if (L->stacksize >= 32768u)
    g->sj_deep_active--;
  if (L->sj_tc) {
    lj_mem_freevec(g, L->sj_tc, L->sj_tc_cap, SJTailCall);
    L->sj_tc = NULL; L->sj_tc_len = L->sj_tc_cap = 0;
    L->sj_tc_top = NULL;
  }
  if (g->sj_ccall_poly_ext) {
    lj_mem_freevec(g, g->sj_ccall_poly_ext, g->sj_ccall_poly_ext_cap, TValue);
    g->sj_ccall_poly_ext = NULL;
    g->sj_ccall_poly_ext_cap = 0;
  }
#endif
#if LJ_64
  if (mref(g->gc.lightudseg, uint32_t)) {
    MSize segnum = g->gc.lightudnum ? (2 << lj_fls(g->gc.lightudnum)) : 2;
    lj_mem_freevec(g, mref(g->gc.lightudseg, uint32_t), segnum, uint32_t);
  }
#endif
  lj_assertG(g->gc.total == sizeof(GG_State),
	     "memory leak of %lld bytes",
	     (long long)(g->gc.total - sizeof(GG_State)));
#if defined(STARVEJIT) && LJ_HASJIT
  if (g->gcgen.trmark_suspect) {
    g->allocf(g->allocd, g->gcgen.trmark_suspect,
              (size_t)g->gcgen.trmark_capsuspect * sizeof(uint16_t), 0);
    g->gcgen.trmark_suspect = NULL;
    g->gcgen.trmark_nsuspect = 0;
    g->gcgen.trmark_capsuspect = 0;
  }
#endif
#if defined(STARVEJIT) && LJ_GC64
  if (g->sj_tpl_pool) {
    uint32_t i;
    for (i = 0; i < g->sj_tpl_count; i++) {
      SJProtoTpl *ptpl = &g->sj_tpl_pool[i];
      if (ptpl->raw_nodes) {
        g->allocf(g->allocd, ptpl->raw_nodes,
                  (size_t)ptpl->hsize * sizeof(Node), 0);
        ptpl->raw_nodes = NULL;
      }
      ptpl->gc_tpl = NULL;
    }
    g->allocf(g->allocd, g->sj_tpl_pool,
              (size_t)g->sj_tpl_cap * sizeof(SJProtoTpl), 0);
    g->sj_tpl_pool = NULL;
    g->sj_tpl_count = 0;
    g->sj_tpl_cap = 0;
  }
  if (g->sj_tpl_probes) {
    g->allocf(g->allocd, g->sj_tpl_probes,
              SJ_PROTO_TPL_MAX_PROBES * sizeof(SJTplProbe), 0);
    g->sj_tpl_probes = NULL;
  }
  g->sj_tpl_active_probes = 0;
  if (g->sj_tnew_fb) {
    g->allocf(g->allocd, g->sj_tnew_fb, SJ_TNEW_FB_SLOTS * sizeof(SJTNewFB), 0);
    g->sj_tnew_fb = NULL;
  }
  sj_shape_freeall(g);
#endif
#ifdef STARVEJIT
  sj_direct_free(g);
#endif
#ifdef SJ_USE_SLAB
  sj_slab_destroy(g);
#endif
#ifndef LUAJIT_USE_SYSMALLOC
  if (g->allocf == lj_alloc_f)
    lj_alloc_destroy(g->allocd);
  else
#endif
    g->allocf(g->allocd, G2GG(g), sizeof(GG_State), 0);
}

#if LJ_64 && !LJ_GC64 && !(defined(LUAJIT_USE_VALGRIND) && defined(LUAJIT_USE_SYSMALLOC))
lua_State *lj_state_newstate(lua_Alloc allocf, void *allocd)
#else
LUA_API lua_State *lua_newstate(lua_Alloc allocf, void *allocd)
#endif
{
  PRNGState prng;
  GG_State *GG;
  lua_State *L;
  global_State *g;
  /* We need the PRNG for the memory allocator, so initialize this first. */
  if (!lj_prng_seed_secure(&prng)) {
    lj_assertX(0, "secure PRNG seeding failed");
    /* Can only return NULL here, so this errors with "not enough memory". */
    return NULL;
  }
#ifndef LUAJIT_USE_SYSMALLOC
  if (allocf == LJ_ALLOCF_INTERNAL) {
    allocd = lj_alloc_create(&prng);
    if (!allocd) return NULL;
    allocf = lj_alloc_f;
  }
#endif
  GG = (GG_State *)allocf(allocd, NULL, 0, sizeof(GG_State));
  if (GG == NULL) return NULL;
  if (!checkptrGC(GG)) {
    allocf(allocd, GG, sizeof(GG_State), 0);
    return NULL;
  }
  memset(GG, 0, sizeof(GG_State));
  L = &GG->L;
  g = &GG->g;
  L->gct = ~LJ_TTHREAD;
  L->marked = LJ_GC_WHITE0 | LJ_GC_FIXED | LJ_GC_SFIXED;  /* Prevent free. */
  L->dummy_ffid = FF_C;
#ifdef STARVEJIT
  L->sj_call_budget = LUAI_MAXCALLS;
  L->sj_call_limit = LUAI_MAXCALLS;
#endif
  setmref(L->glref, g);
  g->gc.currentwhite = LJ_GC_WHITE0 | LJ_GC_FIXED;
  g->strempty.marked = LJ_GC_WHITE0;
  g->strempty.gct = ~LJ_TSTR;
  g->allocf = allocf;
  g->allocd = allocd;
  g->prng = prng;
#ifndef LUAJIT_USE_SYSMALLOC
  if (allocf == lj_alloc_f) {
    lj_alloc_setprng(allocd, &g->prng);
  }
#endif
  setgcref(g->mainthref, obj2gco(L));
  setgcref(g->uvhead.prev, obj2gco(&g->uvhead));
  setgcref(g->uvhead.next, obj2gco(&g->uvhead));
  g->str.mask = ~(MSize)0;
  setnilV(registry(L));
  setnilV(&g->nilnode.val);
  setnilV(&g->nilnode.key);
#if !LJ_GC64
  setmref(g->nilnode.freetop, &g->nilnode);
#endif
  lj_buf_init(NULL, &g->tmpbuf);
  g->gc.state = GCSpause;
  g->gc.genflags = LJ_GC_GEN_MAJOR2GEN;
  setgcref(g->gc.root, obj2gco(L));
  setmref(g->gc.sweep, &g->gc.root);
  g->gc.total = sizeof(GG_State);
  g->gc.pause = LUAI_GCPAUSE;
  g->gc.stepmul = LUAI_GCMUL;
#if defined(STARVEJIT) && LJ_GC64
  {
    const char *env = getenv("STARVEJIT_TNEW_PRESIZE");
    const char *tenv = getenv("STARVEJIT_TNEW_TEMPLATE");
    if (env && env[0] == '1' && env[1] == '\0')
      g->sj_tnew_presize = 1;
    else
      g->sj_tnew_presize = 0;
    g->sj_tnew_presize_locked = (env && env[0] == '0' && env[1] == '\0') ? 1 : 0;
    {
      const char *nsenv = getenv("STARVEJIT_NO_SHAPE");
      const char *senv = getenv("STARVEJIT_SHAPE");
      if (nsenv && nsenv[0] == '1' && nsenv[1] == '\0')
        g->sj_no_shape = 1;
      else if (nsenv && nsenv[0] == '0' && nsenv[1] == '\0')
        g->sj_no_shape = 0;
      else if (senv && senv[0] == '1' && senv[1] == '\0')
        g->sj_no_shape = 0;
      else if (senv && senv[0] == '0' && senv[1] == '\0')
        g->sj_no_shape = 1;
      else
        g->sj_no_shape = 1; /* R34A strict default gate: opt-in via STARVEJIT_SHAPE=1 */
    }
    /* Skeletons preinsert keys and bypass Lua 5.1's growth sequence.
       Keep them confined to the experimental shape mode. */
    g->sj_tnew_tpl_disabled = g->sj_no_shape || (tenv && tenv[0] == '0' && tenv[1] == '\0') ? 1 : 0;
  }
#endif
#ifdef STARVEJIT
  {
    const char *genv = getenv("STARVEJIT_GC_DEFER_FRAME_US");
    g->sj_gc_defer_frame_us = 10000u;  /* Default: 10 ms (10000 us). */
    g->sj_gc_defer_streak = 0;
    if (genv && genv[0] != '\0') {
      char *endp = NULL;
      unsigned long long us = strtoull(genv, &endp, 10);
      if (endp && endp != genv) {
        if (us == 0ULL)
          g->sj_gc_defer_frame_us = 0u;
        else if (us > 60000000ULL)
          g->sj_gc_defer_frame_us = 60000000u;
        else
          g->sj_gc_defer_frame_us = (uint32_t)us;
      }
    }
  }
  g->sj_nccalls = 0;
  g->sj_nccalls_lim = LUAI_MAXCCALLS;
  g->sj_mjit_cdepth = 0;
  lj_mjit_initstate(g);
#endif
  lj_dispatch_init((GG_State *)L);
  L->status = LUA_ERRERR+1;  /* Avoid touching the stack upon memory error. */
  if (lj_vm_cpcall(L, NULL, NULL, cpluaopen) != 0) {
    /* Memory allocation error: free partial state. */
    close_state(L);
    return NULL;
  }
  L->status = LUA_OK;
  return L;
}

static TValue *cpfinalize(lua_State *L, lua_CFunction dummy, void *ud)
{
  UNUSED(dummy);
  UNUSED(ud);
  lj_gc_finalize_cdata(L);
  lj_gc_finalize_udata(L);
  /* Frame pop omitted. */
  return NULL;
}

LUA_API void lua_close(lua_State *L)
{
  global_State *g = G(L);
  int i;
  L = mainthread(g);  /* Only the main thread can be closed. */
#ifdef SJ_VERIFIER
  sj_gc_verify_close(g);
#endif
#if LJ_HASPROFILE
  luaJIT_profile_stop(L);
#endif
  setgcrefnull(g->cur_L);
  lj_func_closeuv(L, tvref(L->stack));
  lj_gc_separateudata(g, 1);  /* Separate udata which have GC metamethods. */
#if LJ_HASJIT
  G2J(g)->flags &= ~JIT_F_ON;
  G2J(g)->state = LJ_TRACE_IDLE;
  lj_dispatch_update(g, 0);
#endif
  for (i = 0;;) {
    hook_enter(g);
    L->status = LUA_OK;
    L->base = L->top = tvref(L->stack) + 1 + LJ_FR2;
    L->cframe = NULL;
    if (lj_vm_cpcall(L, NULL, NULL, cpfinalize) == LUA_OK) {
      if (++i >= 10) break;
      lj_gc_separateudata(g, 1);  /* Separate udata again. */
      if (gcref(g->gc.mmudata) == NULL)  /* Until nothing is left to do. */
	break;
    }
  }
  close_state(L);
}

lua_State *lj_state_new(lua_State *L)
{
  lua_State *L1 = lj_mem_newobj_t(L, lua_State, SJ_PROF_ALLOC_THREAD);
  L1->gct = ~LJ_TTHREAD;
  L1->dummy_ffid = FF_C;
  L1->status = LUA_OK;
  L1->stacksize = 0;
  setmref(L1->stack, NULL);
  L1->cframe = NULL;
#ifdef STARVEJIT
  L1->sj_tc = NULL;
  L1->sj_tc_len = 0;
  L1->sj_tc_cap = 0;
  L1->sj_call_budget = LUAI_MAXCALLS;
  L1->sj_call_limit = LUAI_MAXCALLS;
  L1->sj_tc_top = NULL;
#endif
  /* NOBARRIER: The lua_State is new (marked white). */
  setgcrefnull(L1->openupval);
  setmrefr(L1->glref, L->glref);
  setgcrefr(L1->env, L->env);
  stack_init(L1, L);  /* init stack */
  lj_assertL(iswhite(obj2gco(L1)), "new thread object is not white");
  return L1;
}

void LJ_FASTCALL lj_state_free(global_State *g, lua_State *L)
{
  lj_assertG(L != mainthread(g), "free of main thread");
  if (obj2gco(L) == gcref(g->cur_L))
    setgcrefnull(g->cur_L);
#if LJ_HASFFI
  if (ctype_ctsG(g) && ctype_ctsG(g)->L == L)  /* Avoid dangling cts->L. */
    ctype_ctsG(g)->L = mainthread(g);
#endif
  if (gcref(L->openupval) != NULL) {
    lj_func_closeuv(L, tvref(L->stack));
    lj_trace_abort(g);  /* For aa_uref soundness. */
    lj_assertG(gcref(L->openupval) == NULL, "stale open upvalues");
  }
  lj_mem_freevec(g, tvref(L->stack), L->stacksize, TValue);
#ifdef STARVEJIT
  if (LJ_UNLIKELY(G2GG(g)->sj_def_stack_n != 0)) {
    GG_State *GG = G2GG(g);
    uint8_t i;
    SJDeferredStack *node;
    for (i = 0; i < GG->sj_def_stack_n; i++) {
      if (GG->sj_def_stacks[i].owner_L == L)
        GG->sj_def_stacks[i].owner_L = NULL;
    }
    for (node = GG->sj_def_stack_ovf; node != NULL; node = node->next) {
      if (node->e.owner_L == L)
        node->e.owner_L = NULL;
    }
  }
  if (L->stacksize >= 32768u)
    g->sj_deep_active--;
  if (L->sj_tc) {
    lj_mem_freevec(g, L->sj_tc, L->sj_tc_cap, SJTailCall);
    L->sj_tc = NULL; L->sj_tc_len = L->sj_tc_cap = 0;
    L->sj_tc_top = NULL;
  }
#endif
  lj_mem_freet(g, L);
}

