/*
** StarveJIT Tier-1 Baseline Method JIT V2 (x64 SysV & Win64, LJ_GC64).
**
** Single-pass bytecode-to-x64 compiler with:
**  - Native Lua-stack-compatible frames (0 ABI mismatch with interpreter/GC/debug)
**  - DWARF2 __register_frame (POSIX) & SEH RtlAddFunctionTable (Win64) unwind tables
**  - Compact per-arena Out-of-Line Shared Stubs (~10x smaller Tier-1 MCode!)
**  - Inline fast paths for 15+ hot FF_* builtins (table.insert, pairs, ipairs,
**    ipairs_aux, rawget, rawset, getmetatable, setmetatable, type, select,
**    rawequal, assert, math.abs/floor/ceil/sqrt/min/max) + direct LJLIB_CF calls
**  - Cached Direct-Bridge C++ intrinsic dispatch (zero string interning/MT lookup!)
**  - Direct native x86-64 call/ret for Tier-1 <-> Tier-1 Lua calls & O(1) tail calls
**  - True 3-Tier Adaptive Promotion: Tier-0 Interp -> Tier-1 MJIT -> Tier-2 SSA Trace
*/

#define lj_mjit_c
#define LUA_CORE

#include "lj_obj.h"
#include "sj_page_policy.h"
#include "lj_mjit.h"

#if SJ_HAS_MJIT

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif
#if !LJ_TARGET_WINDOWS
#include <sys/mman.h>
#include <time.h>
#endif

#include "lj_bc.h"
#include "lj_err.h"
#include "lj_gc.h"
#include "lj_func.h"
#include "lj_mcode.h"
#include "lj_tab.h"
#include "lj_str.h"
#include "lj_buf.h"
#include "lj_meta.h"
#include "lj_state.h"
#include "lj_frame.h"
#include "lj_dispatch.h"
#include "lj_ff.h"
#include "lj_ffrecord.h"
#include "lj_vm.h"
#include "lj_debug.h"
#if LJ_HASJIT
#include "lj_jit.h"
#include "lj_trace.h"
#endif
#include "luajit.h"
#include "sj_profiler.h"
#if LJ_TARGET_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "mjit/01_arena_unwind.inc"
#include "mjit/02_runtime_helpers.inc"
#include "mjit/03_x64_emitter.inc"
static int mjit_emit_arena_stubs(SJMjitArena *a)
{
  MjitCtx ctx;
  MjitCtx *c = &ctx;
  memset(c, 0, sizeof(*c));
  c->buf = (uint8_t *)malloc(32768u);
  if (!c->buf) return 0;
  c->cap = 32768u;

#include "mjit/04_stubs_table_arith.inc"
#include "mjit/05_stubs_call_dispatch.inc"
#include "mjit/06_stubs_iter_alloc_t2.inc"
  e_align16(c);
  if (c->oom || a->used + c->len > a->size) {
    free(c->buf);
    return 0;
  }
  memcpy(a->base + a->used, c->buf, c->len);
  a->used += c->len;
#if SJ_PROF_MCODE
  {
    uint32_t i, j;
    for (i = 0; i < STUB__MAX; ++i) {
      uint32_t off = a->stubs[i], end = (uint32_t)a->used;
      if (!off) continue;
      for (j = 0; j < STUB__MAX; ++j)
        if (a->stubs[j] > off && a->stubs[j] < end) end = a->stubs[j];
      sj_prof_mcode(SJ_CODE_STUB, i, a->base + off, end - off, NULL, NULL, 0);
    }
  }
#endif
  free(c->buf);
  return 1;
}

#include "mjit/07_bc_compiler.inc"
#endif /* SJ_HAS_MJIT */
