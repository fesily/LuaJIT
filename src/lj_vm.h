/*
** Assembler VM interface definitions.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_VM_H
#define _LJ_VM_H

#include "lj_obj.h"

/* Entry points for ASM parts of VM. */
LJ_ASMF void lj_vm_call(lua_State *L, TValue *base, int nres1);
#if defined(STARVEJIT) && LJ_TARGET_X64
LJ_ASMF void lj_vm_call_api(lua_State *L, TValue *base, int nres1);
LJ_ASMF void lj_vm_call_mjit(lua_State *L, TValue *base, int nres1);
#else
#define lj_vm_call_api	lj_vm_call
#define lj_vm_call_mjit	lj_vm_call
#endif
LJ_ASMF int lj_vm_pcall(lua_State *L, TValue *base, int nres1, ptrdiff_t ef);
typedef TValue *(*lua_CPFunction)(lua_State *L, lua_CFunction func, void *ud);
LJ_ASMF int lj_vm_cpcall(lua_State *L, lua_CFunction func, void *ud,
			 lua_CPFunction cp);
LJ_ASMF int lj_vm_resume(lua_State *L, TValue *base, int nres1, ptrdiff_t ef);
LJ_ASMF_NORET void LJ_FASTCALL lj_vm_unwind_c(void *cframe, int errcode);
LJ_ASMF_NORET void LJ_FASTCALL lj_vm_unwind_ff(void *cframe);
#if LJ_ABI_WIN && LJ_TARGET_X86
LJ_ASMF_NORET void LJ_FASTCALL lj_vm_rtlunwind(void *cframe, void *excptrec,
					       void *unwinder, int errcode);
#endif
LJ_ASMF void lj_vm_unwind_c_eh(void);
LJ_ASMF void lj_vm_unwind_ff_eh(void);
#if LJ_TARGET_X86ORX64
LJ_ASMF void lj_vm_unwind_rethrow(void);
#endif
#if LJ_TARGET_MIPS
LJ_ASMF void lj_vm_unwind_stub(void);
#endif

/* Miscellaneous functions. */
#if LJ_TARGET_X86ORX64
LJ_ASMF int lj_vm_cpuid(uint32_t f, uint32_t res[4]);
#endif
#if LJ_TARGET_PPC
void lj_vm_cachesync(void *start, void *end);
#endif
LJ_ASMF LJ_CONSTF double lj_vm_foldarith(double x, double y, int op);
#if LJ_HASJIT
LJ_ASMF LJ_CONSTF double lj_vm_foldfpm(double x, int op);
#endif
#if LJ_SOFTFP && LJ_TARGET_MIPS64
LJ_ASMF int32_t lj_vm_tointg(double x);
#endif
/* Declared in lj_obj.h:
** LJ_ASMF LJ_CONSTF int64_t lj_vm_num2int_check(double x);
** LJ_ASMF LJ_CONSTF int64_t lj_vm_num2i64(double x);
** LJ_ASMF LJ_CONSTF uint64_t lj_vm_num2u64(double x);
** LJ_ASMF LJ_CONSTF int32_t lj_vm_tobit(double x);
*/

/* Dispatch targets for recording and hooks. */
LJ_ASMF void lj_vm_record(void);
LJ_ASMF void lj_vm_inshook(void);
LJ_ASMF void lj_vm_rethook(void);
LJ_ASMF void lj_vm_callhook(void);
LJ_ASMF void lj_vm_profhook(void);
LJ_ASMF void lj_vm_IITERN(void);

/* Trace exit handling. */
LJ_ASMF char lj_vm_exit_handler[];
LJ_ASMF char lj_vm_exit_interp[];
#if defined(STARVEJIT) && LJ_TARGET_X64 && LJ_GC64
LJ_ASMF void lj_vm_mjit_osr_exit(void);
#if !LJ_DUALNUM
LJ_ASMF int lj_vm_mjit_direct_call(lua_State *L, TValue *base, int nres1, void *entry);
LJ_ASMF int lj_vm_mjit_direct_call_varg(lua_State *L, TValue *varg_base, int nres1, void *entry);
#endif
#endif

/* Internal math helper functions. */
#if LJ_TARGET_PPC || LJ_TARGET_ARM64 || (LJ_TARGET_MIPS && LJ_ABI_SOFTFP)
#define lj_vm_floor	floor
#define lj_vm_ceil	ceil
#else
LJ_ASMF LJ_CONSTF double lj_vm_floor(double);
LJ_ASMF LJ_CONSTF double lj_vm_ceil(double);
#if LJ_TARGET_ARM
LJ_ASMF double lj_vm_floor_sf(double);
LJ_ASMF double lj_vm_ceil_sf(double);
#endif
#endif
#ifdef LUAJIT_NO_LOG2
LJ_ASMF LJ_CONSTF double lj_vm_log2(double);
#else
#define lj_vm_log2	log2
#endif
#if !(defined(_LJ_DISPATCH_H) && LJ_TARGET_MIPS)
LJ_ASMF int32_t LJ_FASTCALL lj_vm_modi(int32_t, int32_t);
#endif

#if LJ_HASJIT
#if LJ_TARGET_X86ORX64
LJ_ASMF void lj_vm_floor_sse(void);
LJ_ASMF void lj_vm_ceil_sse(void);
LJ_ASMF void lj_vm_trunc_sse(void);
#endif
#if LJ_TARGET_PPC || LJ_TARGET_ARM64
#define lj_vm_trunc	trunc
#else
LJ_ASMF LJ_CONSTF double lj_vm_trunc(double);
#if LJ_TARGET_ARM
LJ_ASMF double lj_vm_trunc_sf(double);
#endif
#endif
#if LJ_HASFFI
LJ_ASMF int lj_vm_errno(void);
#endif
LJ_ASMF TValue *lj_vm_next(GCtab *t, uint32_t idx);
#if defined(STARVEJIT) && LJ_GC64 && LJ_TARGET_X64
LJ_ASMF void lj_vm_sj_tc_prune(void);
LJ_ASMF int32_t lj_vm_jit_ccall_c(lua_State *L, GCfunc *fn, uint32_t meta,
				  uint32_t type_sig, uint32_t arg_sig);
#endif
#if defined(SJ_USE_SLAB) && LJ_GC64 && LJ_TARGET_X64
LJ_ASMF void lj_vm_tnew_slow(void);
LJ_ASMF void lj_vm_tnew_empty_fast(void);
LJ_ASMF void lj_vm_tnew_arr_fast(void);
LJ_ASMF void lj_vm_tnew_hcolo_fast(void);
LJ_ASMF void lj_vm_tnew_hash_fast(void);
LJ_ASMF void lj_vm_tnew_mixed_fast(void);
LJ_ASMF void lj_vm_tdup_arr_fast(void);
LJ_ASMF void lj_vm_tdup_hcolo_fast(void);
LJ_ASMF void lj_vm_tdup_hash_fast(void);
LJ_ASMF void lj_vm_tdup_skel_idx_fast(void);
LJ_ASMF void lj_vm_tdup_skel_fast(void);
LJ_ASMF void lj_vm_newref_str_fast(void);
LJ_ASMF void lj_vm_newref_gc_fast(void);
LJ_ASMF void lj_vm_tnew_fb_fast(void);
LJ_ASMF void lj_vm_tab_len_fast(void);
LJ_ASMF void lj_vm_tab_len_hint_fast(void);
LJ_ASMF void lj_vm_tab_remove_shift_fast(void);
LJ_ASMF void lj_vm_tab_isempty_fast(void);
LJ_ASMF void lj_vm_next_fast(void);
LJ_ASMF void lj_vm_href_str_nil_fast(void);
LJ_ASMF void lj_vm_href_str_nil_probe(void);
LJ_ASMF void lj_vm_href_str_shape_fast(void);
LJ_ASMF void lj_vm_fnew_imm_fast(void);
#endif
#endif

/* Continuations for metamethods. */
LJ_ASMF void lj_cont_cat(void);  /* Continue with concatenation. */
LJ_ASMF void lj_cont_ra(void);  /* Store result in RA from instruction. */
LJ_ASMF void lj_cont_nop(void);  /* Do nothing, just continue execution. */
LJ_ASMF void lj_cont_condt(void);  /* Branch if result is true. */
LJ_ASMF void lj_cont_condf(void);  /* Branch if result is false. */
LJ_ASMF void lj_cont_hook(void);  /* Continue from hook yield. */
LJ_ASMF void lj_cont_stitch(void);  /* Trace stitching. */

/* Start of the ASM code. */
LJ_ASMF char lj_vm_asm_begin[];

/* Bytecode offsets are relative to lj_vm_asm_begin. */
#define makeasmfunc(ofs) lj_ptr_sign((ASMFunction)(lj_vm_asm_begin + (ofs)), 0)

#endif
