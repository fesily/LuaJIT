/*
** State and stack handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_STATE_H
#define _LJ_STATE_H

#include "lj_obj.h"

#define incr_top(L) \
  (++L->top >= tvref(L->maxstack) && (lj_state_growstack1(L), 0))

#define savestack(L, p)		((char *)(p) - mref(L->stack, char))
#define restorestack(L, n)	((TValue *)(mref(L->stack, char) + (n)))

LJ_FUNC void lj_state_relimitstack(lua_State *L);
LJ_FUNC void lj_state_shrinkstack(lua_State *L, MSize used);
LJ_FUNCA void LJ_FASTCALL lj_state_growstack(lua_State *L, MSize need);
LJ_FUNC void LJ_FASTCALL lj_state_growstack1(lua_State *L);
LJ_FUNC int LJ_FASTCALL lj_state_cpgrowstack(lua_State *L, MSize need);
#ifdef STARVEJIT
LJ_FUNCA void LJ_FASTCALL sj_refill_call_budget(lua_State *L);
LJ_FUNCA void LJ_FASTCALL sj_check_tailcall_depth(lua_State *L);
LJ_FUNC void LJ_FASTCALL sj_sync_call_budget(lua_State *L);
LJ_FUNC void sj_state_drain_deferred_stacks(global_State *g);
LJ_FUNC void sj_state_sync_and_relocate_deferred(lua_State *L);
LJ_FUNC void sj_state_set_deferred_safe_top(lua_State *L, MSize safe_top_ofs);
LJ_FUNC int sj_state_has_deferred_for(lua_State *L);
#if LJ_HASJIT
typedef struct SJCCallReenterState {
  int active;
  int32_t vmstate;
  MRef jit_base;
  uint32_t jit_flags;
  uint32_t prev_ccall_traceno;
  uint8_t prev_in_ccall;
  uint8_t was_direct;
  uint8_t bumped_depth;
  uint8_t saved_force_exit;
  MSize safe_top_ofs;
  lua_State *saved_L;
  TValue *saved_stack;
  GCSize saved_gc_threshold;
  GCfunc *saved_active_fn;
} SJCCallReenterState;

LJ_FUNC void lj_api_direct_reentry_guard_top(lua_State *L);
LJ_FUNC void lj_api_ccall_reenter_begin(lua_State *L, SJCCallReenterState *st,
                                        void *retaddr);
LJ_FUNC void lj_api_ccall_reenter_end(lua_State *L, SJCCallReenterState *st);
#endif
#endif

static LJ_AINLINE void lj_state_checkstack(lua_State *L, MSize need)
{
  if ((mref(L->maxstack, char) - (char *)L->top) <=
      (ptrdiff_t)need*(ptrdiff_t)sizeof(TValue))
    lj_state_growstack(L, need);
}

LJ_FUNC lua_State *lj_state_new(lua_State *L);
LJ_FUNC void LJ_FASTCALL lj_state_free(global_State *g, lua_State *L);
#if LJ_64 && !LJ_GC64 && !(defined(LUAJIT_USE_VALGRIND) && defined(LUAJIT_USE_SYSMALLOC))
LJ_FUNC lua_State *lj_state_newstate(lua_Alloc f, void *ud);
#endif

#define LJ_ALLOCF_INTERNAL	((lua_Alloc)(void *)(uintptr_t)(1237<<4))

#endif
