/*
** Machine code management.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_MCODE_H
#define _LJ_MCODE_H

#include "lj_obj.h"

#if LJ_HASJIT || LJ_HASFFI
LJ_FUNC void lj_mcode_sync(void *start, void *end);
#endif

#if LJ_HASJIT

#include "lj_jit.h"

LJ_FUNC void lj_mcode_free(jit_State *J);
LJ_FUNC int lj_mcode_reclaim(jit_State *J);
LJ_FUNC MCode *lj_mcode_reserve(jit_State *J, MCode **lim);
LJ_FUNC void lj_mcode_commit(jit_State *J, MCode *m);
LJ_FUNC void lj_mcode_abort(jit_State *J);
LJ_FUNC MCode *lj_mcode_patch(jit_State *J, MCode *ptr, int finish);
LJ_FUNC_NORET void lj_mcode_limiterr(jit_State *J, size_t need);

#ifdef STARVEJIT
typedef struct SJCodeRange {
  uint64_t base;
  uint64_t size;
  uint32_t kind;   /* 1=trace_mcode, 2=mjit_arena, 3=estub, 4=trampoline */
  uint32_t pad;
} SJCodeRange;
typedef void (*SJCodeRangeHook)(uint64_t base, uint64_t size, uint32_t kind);
LJ_FUNC MCode *lj_mcode_estub_begin(jit_State *J);
LJ_FUNC void lj_mcode_estub_end(jit_State *J, MCode *start);
LJ_FUNC size_t lj_mcode_free_block(jit_State *J, MCode *ptr, MSize sz);
LJ_FUNC int lj_mcode_has_block(jit_State *J, size_t need);
LJ_FUNC void lj_mcode_huge_free_all(jit_State *J);
LJ_FUNC void lj_mcode_set_range_hook(SJCodeRangeHook cb);
LJ_FUNC void lj_mcode_notify_range(uint64_t base, uint64_t size, uint32_t kind);
LJ_FUNC uint32_t lj_mcode_get_ranges(jit_State *J, SJCodeRange *out, uint32_t max_ranges);
#define lj_mcode_commitbot(J, m)	(J->sj_mcres_bot = (m))
#else
#define lj_mcode_commitbot(J, m)	(J->mcbot = (m))
#endif

#endif

#endif
