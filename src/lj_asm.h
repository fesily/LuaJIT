/*
** IR assembler (SSA IR -> machine code).
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_ASM_H
#define _LJ_ASM_H

#include "lj_jit.h"

#if LJ_HASJIT
LJ_FUNC void lj_asm_trace(jit_State *J, GCtrace *T);
LJ_FUNC void lj_asm_patchexit(jit_State *J, GCtrace *T, ExitNo exitno,
			      MCode *target);
LJ_FUNC void lj_asm_repatchexit(jit_State *J, GCtrace *T, MCode *oldtarget,
				MCode *target);
#if LJ_TARGET_X64 && LJ_GC64
LJ_FUNC MCode *lj_asm_pic_emit(jit_State *J, SJPIC *pic, MCode *miss_target,
			       MCode *top, MCode *bot);
#endif
#endif

#endif
