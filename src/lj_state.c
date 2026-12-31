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
#if LJ_HASGCARENA
#include "lj_arena.h"
#endif
#include "luajit.h"

/* -- Stack handling ------------------------------------------------------ */

/* Stack sizes. */
#define LJ_STACK_MIN	LUA_MINSTACK	/* Min. stack size. */
#define LJ_STACK_MAX	LUAI_MAXSTACK	/* Max. stack size. */
#define LJ_STACK_START	(2*LJ_STACK_MIN)	/* Starting stack size. */
#define LJ_STACK_MAXEX	(LJ_STACK_MAX + 1 + LJ_STACK_EXTRA)
#define LJ_STACK_ERREX	(1 + 2*LJ_STACK_MIN)	/* Extra for error handling. */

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
  MSize realsize = n + 1 + LJ_STACK_EXTRA;
#if LUA_COMPAT_TAILCALL_COUNT
  global_State *g = G(L);
  int *tc;
#endif
#if !LJ_HASGCMARK
  GCobj *up;
#endif
  lj_assertL((MSize)(tvref(L->maxstack)-oldst) == L->stacksize-LJ_STACK_EXTRA-1,
	     "inconsistent stack size");
#if LUA_COMPAT_TAILCALL_COUNT
  /* Prepare counts without changing the live arrays. A failed stack realloc
  ** must release this temporary before raising OOM on the unchanged state. */
  {
    int *oldtc = mref(L->tailcalls, int);
    tc = lj_mem_newvec(L, realsize + LJ_FRAME_META, int) + LJ_FRAME_META;
    memcpy(tc - LJ_FRAME_META, oldtc - LJ_FRAME_META,
	   (LJ_FRAME_META + (oldsize < realsize ? oldsize : realsize))*sizeof(int));
    {
      MSize i;
      for (i = oldsize; i < realsize; i++) tc[i] = 0;
    }
    st = (TValue *)g->allocf(g->allocd, oldst,
			   oldsize*sizeof(TValue), realsize*sizeof(TValue));
    if (st == NULL) {
      lj_mem_freevec(g, tc - LJ_FRAME_META, realsize + LJ_FRAME_META, int);
      lj_err_mem(L);
    }
    lj_assertG(checkptrGC(st),
	       "allocated memory address %p outside required range", st);
    g->gc.total = (g->gc.total - oldsize*sizeof(TValue)) +
		 realsize*sizeof(TValue);
    lj_mem_freevec(g, oldtc - LJ_FRAME_META, oldsize + LJ_FRAME_META, int);
    setmref(L->tailcalls, tc);
  }
#else
  st = (TValue *)lj_mem_realloc(L, oldst,
				(MSize)(oldsize*sizeof(TValue)),
				(MSize)(realsize*sizeof(TValue)));
#endif
  setmref(L->stack, st);
  delta = (char *)st - (char *)oldst;
  setmref(L->maxstack, st + n);
  /* The jit_base range check below needs the pre-resize stack length. */
  {
    MSize i = oldsize;
    while (i < realsize)  /* Clear new slots. */
      setnilV(st + i++);
  }
  L->stacksize = realsize;
  if ((size_t)(mref(G(L)->jit_base, char) - (char *)oldst) < (size_t)oldsize * sizeof(TValue))
    setmref(G(L)->jit_base, mref(G(L)->jit_base, char) + delta);
  L->base = (TValue *)((char *)L->base + delta);
  L->top = (TValue *)((char *)L->top + delta);
#if LJ_HASGCMARK
  {
    GCRef *vec = mref(L->openuv, GCRef);
    MSize i, nopen = L->openuvtop;
    for (i = 0; i < nopen; i++) {
      GCupval *uv = gco2uv(gcref(vec[i]));
      setmref(uv->v, (TValue *)((char *)uvval(uv) + delta));
    }
  }
#else
  for (up = gcref(L->openupval); up != NULL; up = gcnext(up))
    setmref(gco2uv(up)->v, (TValue *)((char *)uvval(gco2uv(up)) + delta));
#endif
}

#if LUA_COMPAT_FRAMELIMIT
static void frame_recount(lua_State *L);
#endif

/* Relimit stack after error, in case the limit was overdrawn. */
void lj_state_relimitstack(lua_State *L)
{
#if LUA_COMPAT_FRAMELIMIT
  int *tc = mref(L->tailcalls, int);
  if (tc && tc[-2] > LJ_FRAME_MAX) {
    /* An internal protected call (e.g. a trace abort in the error handler)
    ** may unwind without releasing the overflowing Lua frames. */
    frame_recount(L);
    if (tc[-1] < LJ_FRAME_MAX)
      tc[-2] = LJ_FRAME_MAX;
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
      /* Don't shrink stack of live trace. */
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
    if (LJ_HASJIT) {
      TValue *base = tvref(G(L)->jit_base);
      if (base) L->base = base;
    }
    if (curr_funcisL(L)) {
      L->top = curr_topL(L);
      if (L->top > tvref(L->maxstack)) {
	/* The current Lua frame violates the stack, so replace it with a
	** dummy. This can happen when BC_IFUNCF is trying to grow the stack.
	*/
	L->top = L->base;
	setframe_gc(L->base - 1 - LJ_FR2, obj2gco(L), LJ_TTHREAD);
      }
    }
    if (L->stacksize <= LJ_STACK_MAXEX) {
      /* An error handler might want to inspect the stack overflow error, but
      ** will need some stack space to run in. We give it a stack size beyond
      ** the normal limit in order to do so, then rely on lj_state_relimitstack
      ** calls during unwinding to bring us back to a conventional stack size.
      */
      resizestack(L, LJ_STACK_MAX + LJ_STACK_ERREX);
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

#if LUA_COMPAT_FRAMELIMIT
/* Reconcile both upper bounds with live frames. A Lua call of a C
** function uses a CallInfo, but only re-entry (e.g. pcall, a callback
** or a metamethod) consumes another luaD_call in PUC 5.1. */
static void frame_recount(lua_State *L)
{
  int *tc = mref(L->tailcalls, int);
  TValue *frame, *bot = tvref(L->stack) + LJ_FR2;
  int depth = 0, cdepth = L->ccallbase;
  for (frame = L->base-1; frame > bot; frame = frame_prev(frame)) {
    if (frame_isvarg(frame) || frame_gc(frame) == obj2gco(L))
      continue;
    depth++;
    if (!frame_islua(frame)) {
#if LJ_HASJIT
      if (frame_iscont(frame) && frame_contf(frame) == lj_cont_stitch)
	continue;
#endif
      cdepth++;
    }
  }
  tc[-3] = cdepth;
  tc[-1] = depth;
}

/* PUC's auxresume calls lua_setlevel on every resume, including after a
** yield. Only the C entry depth is inherited. The value stack is local. */
static void frame_setlevel(lua_State *from, lua_State *to)
{
  frame_recount(from);
  to->ccallbase = mref(from->tailcalls, int)[-3];
  mref(to->tailcalls, int)[-3] = to->base == tvref(to->stack) + 1 + LJ_FR2 ?
    to->ccallbase : LJ_FRAME_CMAX;
}

LUA_API void lua_setlevel(lua_State *from, lua_State *to)
{
  if (from != to) frame_setlevel(from, to);
}

/* lua_resume checks the limit before adding its own entry. */
LJ_FUNCA int lj_ds_resume(lua_State *from, lua_State *to)
{
  frame_setlevel(from, to);
  if (to->ccallbase < LJ_FRAME_CMAX)
    return LUA_OK;
  setstrV(to, to->base, lj_err_str(from, LJ_ERR_CSTKOV));
  to->top = to->base + 1;
  return LUA_ERRRUN;
}

/* PUC grows CallInfo before raising the error. Keep that capacity live
** through recounts made by callbacks in the handler. The unwind path
** trims it again once the live frames fit. */
static LJ_NORET void frame_overflow(lua_State *L, int *tc)
{
  if (tc[-2] > LJ_FRAME_MAX)
    lj_err_err(L);
  tc[-2] = 2*tc[-2] + 1;
  lj_err_stkov(L);
}

/* OP_TAILCALL allocates the callee before replacing the Lua caller. */
LJ_FUNCA void lj_ds_tailcheck(lua_State *L)
{
  int *tc = mref(L->tailcalls, int);
  frame_recount(L);
  if (tc[-1] >= tc[-2])
    frame_overflow(L, tc);
}

LJ_FUNCA void lj_ds_frame_slow(lua_State *L)
{
  int *tc = mref(L->tailcalls, int);
  TValue *frame = L->base-1;
  int coverflow;
  frame_recount(L);
  /* luaD_call reserves an extra eighth for the error handler. */
  coverflow = !frame_islua(frame) && tc[-3] == LJ_FRAME_CMAX &&
    L->status != LUA_ERRERR &&
    !(frame_typep(frame) == FRAME_CP && cframe_canyield(L->cframe));
  if (!frame_islua(frame) && tc[-3] >= LJ_FRAME_CMAX + LJ_FRAME_CMAX/8)
    lj_err_err(L);
  if (coverflow || tc[-1] > tc[-2]) {
    /* Attribute the error to the caller. Keep protected frames linked for
    ** finderrfunc and unwinding, hiding the unentered callee. */
    if (frame_islua(frame)) {
      L->base = frame_prevl(frame) + 1;
    } else if (frame_iscont(frame) && !frame_iscont_fficb(frame)) {
      setcframe_pc(cframe_raw(L->cframe), frame_contpc(frame));
      L->base = frame_prevd(frame) + 1;
    } else {
      setframe_gc(frame - LJ_FR2, obj2gco(L), LJ_TTHREAD);
    }
    if (coverflow)
      lj_err_msg(L, LJ_ERR_CSTKOV);
    frame_overflow(L, tc);
  }
}
#endif

static TValue *cpgrowstack(lua_State *co, lua_CFunction dummy, void *ud)
{
  UNUSED(dummy);
  lj_state_growstack(co, *(MSize *)ud);
  return NULL;
}

int LJ_FASTCALL lj_state_cpgrowstack(lua_State *L, MSize need)
{
  return lj_vm_cpcall(L, NULL, &need, cpgrowstack);
}

/* Allocate basic stack for new state. */
static void stack_init(lua_State *L1, lua_State *L)
{
  TValue *stend, *st = lj_mem_newvec(L, LJ_STACK_START+LJ_STACK_EXTRA, TValue);
  setmref(L1->stack, st);
  L1->stacksize = LJ_STACK_START + LJ_STACK_EXTRA;
  stend = st + L1->stacksize;
  setmref(L1->maxstack, stend - LJ_STACK_EXTRA - 1);
  setthreadV(L1, st++, L1);  /* Needed for curr_funcisL() on empty stack. */
  if (LJ_FR2) setnilV(st++);
  L1->base = L1->top = st;
  while (st < stend)  /* Clear new slots. */
    setnilV(st++);
#if LUA_COMPAT_TAILCALL_COUNT
  {
    int *tc = lj_mem_newvec(L, L1->stacksize + LJ_FRAME_META, int) + LJ_FRAME_META;
    MSize i;
#if LUA_COMPAT_FRAMELIMIT
    L1->ccallbase = 0;
    tc[-3] = 0;
    tc[-2] = LJ_FRAME_FIRST;
    tc[-1] = 0;
#endif
    for (i = 0; i < L1->stacksize; i++)
      tc[i] = 0;
    setmref(L1->tailcalls, tc);
  }
#endif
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
#if LJ_DS_REGISTRY2
  settabV(L, registry2(L), lj_tab_new(L, 0, LJ_MIN_REGISTRY));
#endif
  lj_str_init(L);
  lj_meta_init(L);
  lj_lex_init(L);
  fixstring(lj_err_str(L, LJ_ERR_ERRMEM));  /* Preallocate memory error msg. */
  fixstring(lj_err_str(L, LJ_ERR_ERRERR));  /* Preallocate err in err msg. */
  g->gc.threshold = 4*g->gc.total;
#if LJ_HASGCMARK
  {
    MSize ssbsz = 1024;
    GCobj **ssb = lj_mem_newvec(L, ssbsz, GCobj *);
    setmref(g->gc.ssb, ssb);
    setmref(g->gc.ssbtop, ssb);
    setmref(g->gc.ssblim, ssb + ssbsz);
  }
#endif
#if LJ_HASFFI
  lj_ctype_initfin(L);
#endif
  lj_trace_initstate(g);
  lj_err_verify();
  setgcref(g->vmthref, obj2gco(lj_state_new(L)));
  return NULL;
}

static void close_state(lua_State *L)
{
  global_State *g = G(L);
  lj_func_closeuv(L, tvref(L->stack));
#if LJ_HASGCMARK
  lj_func_free_openuv_buf(g, L);
  lj_gc_graywork_free(g);  /* Discard stale gray worklists before freeall. */
#endif
  lj_gc_freeall(g);
#if !LJ_HASGCMARK
  lj_assertG(gcref(g->gc.root) == obj2gco(L),
	     "main thread is not first GC object");
#endif
  lj_assertG(g->str.num == 0, "leaked %d strings", g->str.num);
  lj_trace_freestate(g);
#if LJ_HASFFI
  lj_ctype_freestate(g);
#endif
  lj_str_freetab(g);
  lj_buf_free(g, &g->tmpbuf);
#if LJ_HASGCMARK
  if (mref(g->gc.ssb, GCobj *) != NULL)
    lj_mem_freevec(g, mref(g->gc.ssb, GCobj *), 1024, GCobj *);
#endif
  lj_mem_freevec(g, tvref(L->stack), L->stacksize, TValue);
#if LUA_COMPAT_TAILCALL_COUNT
  /* stack_init() may fail after allocating only the value stack. */
  if (mref(L->tailcalls, int) != NULL) {
    lj_mem_freevec(g, mref(L->tailcalls, int) - LJ_FRAME_META,
		   L->stacksize + LJ_FRAME_META, int);
  }
#endif
#if LJ_64
  if (mref(g->gc.lightudseg, uint32_t)) {
    MSize segnum = g->gc.lightudnum ? (2 << lj_fls(g->gc.lightudnum)) : 2;
    lj_mem_freevec(g, mref(g->gc.lightudseg, uint32_t), segnum, uint32_t);
  }
#endif
#if LJ_HASGCARENA
  lj_arena_freeall(g);
#endif
  lj_assertG(g->gc.total == sizeof(GG_State),
	     "memory leak of %lld bytes",
	     (long long)(g->gc.total - sizeof(GG_State)));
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
#if LJ_HASGCMARK
  L->marked = LJ_GC_FIXED | LJ_GC_SFIXED;  /* Bitmap GC: root, no header color. */
#else
  L->marked = LJ_GC_WHITE0 | LJ_GC_FIXED | LJ_GC_SFIXED;  /* Prevent free. */
#endif
  L->dummy_ffid = FF_C;
  setmref(L->glref, g);
#if LJ_HASGCMARK
  g->strempty.marked = LJ_GC_FIXED | LJ_GC_SFIXED;  /* Bitmap GC: root, no color. */
#else
  g->gc.currentwhite = LJ_GC_WHITE0 | LJ_GC_FIXED;
  g->strempty.marked = LJ_GC_WHITE0;
#endif
  g->strempty.gct = ~LJ_TSTR;
  g->allocf = allocf;
  g->allocd = allocd;
  g->prng = prng;
#if LUA_COMPAT_MATH
  lj_prng_pcgseed(&g->mathpcg, 0);
#endif
#ifndef LUAJIT_USE_SYSMALLOC
  if (allocf == lj_alloc_f) {
    lj_alloc_setprng(allocd, &g->prng);
  }
#endif
  setgcref(g->mainthref, obj2gco(L));
  g->str.mask = ~(MSize)0;
  setnilV(registry(L));
#if LJ_DS_REGISTRY2
  setnilV(registry2(L));
#endif
  setnilV(&g->nilnode.val);
  setnilV(&g->nilnode.key);
#if !LJ_GC64
  setmref(g->nilnode.freetop, &g->nilnode);
#endif
  lj_buf_init(NULL, &g->tmpbuf);
  g->gc.state = GCSpause;
#if !LJ_HASGCMARK
  setgcref(g->gc.root, obj2gco(L));
  setmref(g->gc.sweep, &g->gc.root);
#endif
  g->gc.total = sizeof(GG_State);
#if LJ_HASGCMARK
  /* GenGC: lower pause (1.3×estimate) to cap free-window heap growth. */
  g->gc.pause = LUAI_GCPAUSE_GCMARK;
#else
  g->gc.pause = LUAI_GCPAUSE;
#endif
  g->gc.gccycle = 0;
  g->gc.stepmul = LUAI_GCMUL;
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
#if LJ_HASGCMARK
      if (lj_gc_fin_queue_empty(g))  /* Until fin_queue is drained. */
	break;
#else
      if (gcref(g->gc.mmudata) == NULL)  /* Until nothing is left to do. */
	break;
#endif
    }
  }
#if LJ_HASGCMARK && defined(LUA_USE_ASSERT)
  /* Classic parity keeps the 10-iter bound; under assert builds demand the
  ** queue is empty so runaway finalizer re-enqueue cannot silently leak. */
  lj_assertG(lj_gc_fin_queue_empty(g), "lua_close: fin_queue not empty after drain");
#endif
  close_state(L);
}

lua_State *lj_state_new(lua_State *L)
{
  lua_State *L1 = lj_mem_newobj(L, lua_State);
  L1->gct = ~LJ_TTHREAD;
  L1->dummy_ffid = FF_C;
  L1->status = LUA_OK;
  L1->stacksize = 0;
  setmref(L1->stack, NULL);
#if LUA_COMPAT_TAILCALL_COUNT
  setmref(L1->tailcalls, NULL);
#endif
  L1->cframe = NULL;
#if LJ_DS_LUA_STATE_LAYOUT
  L1->userdata = NULL;
#endif
  /* NOBARRIER: The lua_State is new (marked white). */
#if LJ_HASGCMARK
  setmref(L1->openuv, NULL);
  L1->openuvtop = 0;
  L1->openuvsz = 0;
#else
  setgcrefnull(L1->openupval);
#endif
  setmrefr(L1->glref, L->glref);
  setgcrefr(L1->env, L->env);
  stack_init(L1, L);  /* init stack */
#if LJ_HASGCMARK
  lj_assertL(gc_obj_iswhite(G(L), obj2gco(L1)) || isgray(obj2gco(L1)),
	     "new thread object is not white or gray");
#else
  lj_assertL(iswhite(obj2gco(L1)), "new thread object is not white");
#endif
  return L1;
}

void LJ_FASTCALL lj_state_free(global_State *g, lua_State *L)
{
  lj_assertG(L != mainthread(g), "free of main thread");
#if LJ_HASGCMARK && defined(LUA_USE_ASSERT)
  {
    GCobj **graythread = mref(g->gc.graythread, GCobj *);
    MSize i;
    for (i = 0; i < g->gc.graythreadtop; i++)
      lj_assertG(graythread[i] != obj2gco(L), "free of thread on graythread stack");
  }
#endif
  if (obj2gco(L) == gcref(g->cur_L))
    setgcrefnull(g->cur_L);
#if LJ_HASFFI
  if (ctype_ctsG(g) && ctype_ctsG(g)->L == L)  /* Avoid dangling cts->L. */
    ctype_ctsG(g)->L = mainthread(g);
#endif
#if LJ_HASGCMARK
  if (L->openuvtop != 0) {
    lj_func_closeuv(L, tvref(L->stack));
    lj_trace_abort(g);  /* For aa_uref soundness. */
    lj_assertG(L->openuvtop == 0, "stale openuv vector after closeuv");
  }
  lj_func_free_openuv_buf(g, L);
#else
  if (gcref(L->openupval) != NULL) {
    lj_func_closeuv(L, tvref(L->stack));
    lj_trace_abort(g);  /* For aa_uref soundness. */
    lj_assertG(gcref(L->openupval) == NULL, "stale open upvalues");
  }
#endif
  lj_mem_freevec(g, tvref(L->stack), L->stacksize, TValue);
#if LUA_COMPAT_TAILCALL_COUNT
  if (mref(L->tailcalls, int) != NULL) {
    lj_mem_freevec(g, mref(L->tailcalls, int) - LJ_FRAME_META,
		   L->stacksize + LJ_FRAME_META, int);
  }
#endif
  lj_mem_freegco(g, L, sizeof(lua_State));
}

