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

/* ======================================================================== */
/* == Section 1: Arena Allocator + DWARF2/SEH Unwind + Shared Stub IDs    == */
/* ======================================================================== */

#define MJIT_ARENA_SIZE		(2u * 1024u * 1024u)	/* 2 MB RWX arena. */
#define MJIT_CODE_ALIGN		16u
#if LJ_ABI_WIN
/* Win64 SEH arena header: 4 RUNTIME_FUNCTIONs (48B) + 3 UNWIND_INFOs (24B) = 72B, padded to 128B. */
#define MJIT_EH_HEADER_SIZE	128u
#define MJIT_WIN64_UW_CCALL_OFS	48u
#define MJIT_WIN64_UW_RBP_OFS	56u
#define MJIT_WIN64_UW_DC_OFS	64u
#else
#define MJIT_EH_HEADER_SIZE	64u	/* 48B CIE+FDE + 4B term + 12B pad. */

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS		MAP_ANON
#endif

#if LJ_UNWIND_EXT
extern void __register_frame(const void *);
extern void __deregister_frame(const void *);
#ifdef LUA_USE_ASSERT
struct mjit_dwarf_eh_bases { void *tbase, *dbase, *func; };
extern const void *_Unwind_Find_FDE(void *pc, struct mjit_dwarf_eh_bases *bases);
#endif
#endif

/* DWARF2 CIE + FDE template for fixed Tier-1 frame (applies to BOTH functions & stubs!):
**   Every Tier-1 function AND every shared stub executes `push rbp` on entry
**   and `pop rbp; ret` on exit, so at EVERY throwing call site in the arena:
**     CFA = rsp + 16
**     rip = [CFA - 8]   (reg 16, offset 1 * -8)
**     rbp = [CFA - 16]  (reg 6,  offset 2 * -8)
*/
static const uint8_t mjit_eh_template[MJIT_EH_HEADER_SIZE] = {
  /* [0..23]: CIE (length = 20 = 0x14) */
  0x14, 0x00, 0x00, 0x00,	/* CIE length */
  0x00, 0x00, 0x00, 0x00,	/* CIE id = 0 */
  0x01,				/* version = 1 */
  'z', 'R', 0x00,		/* augmentation = "zR" */
  0x01,				/* code_alignment_factor = 1 */
  0x78,				/* data_alignment_factor = -8 (SLEB128) */
  0x10,				/* return_address_register = 16 (rip) */
  0x01,				/* augmentation data length = 1 */
  0x1b,				/* FDE encoding = DW_EH_PE_pcrel | DW_EH_PE_sdata4 */
  0x0c, 0x07, 0x10,		/* DW_CFA_def_cfa rsp(7), 16 */
  0x90, 0x01,			/* DW_CFA_offset rip(16), 1 (-8) */
  0x86, 0x02,			/* DW_CFA_offset rbp(6),  2 (-16) */

  /* [24..47]: FDE (length = 20 = 0x14) */
  0x14, 0x00, 0x00, 0x00,	/* FDE length */
  0x1c, 0x00, 0x00, 0x00,	/* CIE pointer = 28 (back to offset 0) */
  0x20, 0x00, 0x00, 0x00,	/* PC begin = pcrel +32 (offset 32 -> 64) */
  0x00, 0x00, 0x00, 0x00,	/* PC range (patched at runtime: sz - 64) */
  0x00,				/* augmentation data length = 0 */
  0x00, 0x00, 0x00, 0x00,	/* DW_CFA_nop padding */
  0x00, 0x00, 0x00,

  /* [48..51]: Terminator FDE (length = 0) */
  0x00, 0x00, 0x00, 0x00,

  /* [52..63]: Alignment pad to 64 bytes */
  0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
  0x90, 0x90, 0x90, 0x90
};

#define MJIT_EH_OFS_PC_RANGE	36u
#endif

/* Shared out-of-line stub indices (emitted once per 2 MB arena, reached via 5B call rel32!). */
enum {
  STUB_TGETS = 0,
  STUB_TGETS_IC,
  STUB_GGET,
  STUB_GGET_IC,
  STUB_TSETS,
  STUB_TSETS_IC,
  STUB_GSET,
  STUB_TGETV,
  STUB_TSETV,
  STUB_TGETB,
  STUB_TSETB,
  STUB_ARITH,
  STUB_BITOP,
  STUB_CAT,
  STUB_LEN_SLOW,
  STUB_CALL,
  STUB_CALL_IC,
  STUB_CALLM,
  STUB_ITERC,
  STUB_ITERN,
  STUB_TNEW,
  STUB_TNEW_ZERO,
  STUB_TNEW_ARR,
  STUB_TNEW_HCOLO,
  STUB_TNEW_HASH,
  STUB_TDUP,
  STUB_TDUP_ARR,
  STUB_TDUP_HCOLO,
  STUB_FNEW,
  STUB_CLOSEUV,
  STUB_VARG,
  STUB_TSETM,
  STUB_GROWSTACK,
  STUB_LOOP_T2,
  STUB_T2_PROMOTE,
  STUB_TAIL_PRED,
  STUB_TAILCALL_REC,
  STUB_WIN64_CCALL,
  STUB__MAX
};

/* Direct-Bridge fast cache (256 slots, keyed by (lua_CFunction, uv0_key) so
** all DST Luna thunks with match_uv0_lud == 1 hit in O(1)!). */
#define MJIT_DCACHE_SIZE	256u
#define MJIT_DCACHE_MASK	(MJIT_DCACHE_SIZE - 1u)

typedef struct SJMjitDirectCache {
  lua_CFunction cfunc;
  uint64_t uv0_key;		/* 0 if no lightud uv0, else fn->c.upvalue[0].u64. */
  const SJDirectEntry *de;	/* NULL = negative cache (known non-direct). */
} SJMjitDirectCache;

typedef struct SJMjitArena {
  struct SJMjitArena *next;
  uint8_t *base;
  size_t size;
  size_t used;
  int eh_registered;
#if LJ_ABI_WIN
  uint32_t win64_ccall_end;
  uint32_t win64_dc_start;
  uint32_t win64_dc_end;
#endif
  uint32_t stubs[STUB__MAX];	/* Byte offset from `base` for each shared stub. */
} SJMjitArena;

typedef struct SJMjitMeta {
  struct SJMjitMeta *next;
  struct SJMjitMeta *prev;
  GCproto *pt;
  void *entry;
  uint32_t code_size;
  SJMjitGGetIC *gget_ics;
  uint32_t ngget_ics;
  SJMjitCallIC *call_ics;
  uint32_t ncall_ics;
  SJMjitIC *tab_ics;
  uint32_t ntab_ics;
} SJMjitMeta;

typedef struct SJMjitState {
  SJMjitArena *arenas;
  SJMjitMeta *metas;
  SJMjitStats stats;
  size_t arena_bytes, arena_limit;
  uint32_t dcache_direct_count;
#if LJ_TARGET_LINUX
  uint8_t *thp_pool[6];
  uint32_t thp_avail;
  int boot_thp_done;
#endif
  SJMjitDirectCache dcache[MJIT_DCACHE_SIZE];
} SJMjitState;

#if LJ_TARGET_WINDOWS
static uint64_t mjit_now_ns(void)
{
  static LARGE_INTEGER freq;
  LARGE_INTEGER cnt;
  if (LJ_UNLIKELY(freq.QuadPart == 0))
    QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&cnt);
  if (freq.QuadPart == 0) return 0;
  {
    uint64_t q = (uint64_t)cnt.QuadPart;
    uint64_t f = (uint64_t)freq.QuadPart;
    return (q / f) * 1000000000ULL + ((q % f) * 1000000000ULL) / f;
  }
}

static void mjit_arena_free_mem(void *mem, size_t sz)
{
  UNUSED(sz);
  VirtualFree(mem, 0, MEM_RELEASE);
}
#else
static uint64_t mjit_now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void mjit_arena_free_mem(void *mem, size_t sz)
{
  munmap(mem, sz);
}
#endif

/* Forward declaration for per-arena shared stub emitter. */
static int mjit_emit_arena_stubs(SJMjitArena *a);

#if LJ_TARGET_LINUX
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
#define SJ_MJIT_HUGE_ALIGN (2u * 1024u * 1024u)

static uint8_t *mjit_mmap_arena(size_t sz, int allow_thp)
{
  /* Only apply MADV_HUGEPAGE + MADV_POPULATE_WRITE for boot-time arenas (<= 4 MB).
  ** Dynamic runtime growth uses plain 4 KB mmap to avoid Linux synchronous THP compaction stalls. */
  if (allow_thp && sz >= SJ_MJIT_HUGE_ALIGN && (sz & (SJ_MJIT_HUGE_ALIGN - 1u)) == 0) {
    size_t extra = sz + SJ_MJIT_HUGE_ALIGN;
    uint8_t *raw = (uint8_t *)mmap(NULL, extra, PROT_READ | PROT_WRITE | PROT_EXEC,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw != MAP_FAILED) {
      uintptr_t raddr = (uintptr_t)raw;
      uintptr_t aaddr = (raddr + (SJ_MJIT_HUGE_ALIGN - 1u)) &
                        ~(uintptr_t)(SJ_MJIT_HUGE_ALIGN - 1u);
      size_t head = (size_t)(aaddr - raddr);
      size_t tail = extra - head - sz;
      uint8_t *aligned = (uint8_t *)aaddr;
      if (head) munmap(raw, head);
      if (tail) munmap(aligned + sz, tail);
      (void)madvise(aligned, sz, MADV_HUGEPAGE);
      (void)madvise(aligned, sz, MADV_POPULATE_WRITE);
      return aligned;
    }
  }
  {
    uint8_t *p = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE | PROT_EXEC,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    sj_base_pages(p, sz);
    return p;
  }
}
#endif

static SJMjitArena *mjit_arena_new(SJMjitState *ms, size_t min_code_sz)
{
  size_t sz = MJIT_ARENA_SIZE;
  uint8_t *mem;
  SJMjitArena *a;
  if (min_code_sz + MJIT_EH_HEADER_SIZE + 32768u > sz) {
    sz = (min_code_sz + MJIT_EH_HEADER_SIZE + 32768u + 4095u) & ~(size_t)4095u;
  }
  /* Flushed methods can still have live return addresses. Cap new
  ** allocations without recycling any executable code in a live state. */
  if (sz > ms->arena_limit - ms->arena_bytes) return NULL;
#if LJ_TARGET_LINUX
  if (sz == MJIT_ARENA_SIZE && sj_eager_thp()) {
    if (ms->thp_avail > 0) {
      mem = ms->thp_pool[--ms->thp_avail];
    } else if (ms->stats.arenas_alloc == 0) {
      mem = mjit_mmap_arena(sz, 1);
    } else if (!ms->boot_thp_done) {
      /* Pre-allocate 5 extra 2 MB boot huge-page arenas ONCE so arenas 1..6
      ** (full ~14 MB Tier-1.5 working set) never trigger mid-tick THP compaction! */
      uint32_t k;
      ms->boot_thp_done = 1;
      mem = mjit_mmap_arena(sz, 1);
      for (k = 0; k < 5u && (k + 2u)*sz <= ms->arena_limit - ms->arena_bytes; k++) {
        uint8_t *p = mjit_mmap_arena(sz, 1);
        if (!p) break;
        ms->thp_pool[ms->thp_avail++] = p;
      }
    } else {
      mem = mjit_mmap_arena(sz, 0);
    }
  } else {
    mem = mjit_mmap_arena(sz, 0);
  }
  if (!mem) return NULL;
#elif LJ_TARGET_WINDOWS
  mem = (uint8_t *)VirtualAlloc(NULL, sz, MEM_COMMIT | MEM_RESERVE,
                                PAGE_EXECUTE_READWRITE);
  if (!mem) return NULL;
#else
  mem = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return NULL;
#endif
  a = (SJMjitArena *)calloc(1, sizeof(SJMjitArena));
  if (!a) {
    mjit_arena_free_mem(mem, sz);
    return NULL;
  }
  a->eh_registered = 0;
  a->base = mem;
  a->size = sz;
  a->used = MJIT_EH_HEADER_SIZE;
#if LJ_ABI_WIN
  if (!mjit_emit_arena_stubs(a)) {
    mjit_arena_free_mem(mem, sz);
    free(a);
    return NULL;
  }
  {
    /* Emit 4 strictly sorted, non-overlapping Win64 RUNTIME_FUNCTION entries
    ** and 3 shared UNWIND_INFO descriptors inside mem[0..71]:
    **   [0] STUB_WIN64_CCALL:      UWOP_ALLOC_SMALL(56), prolog 4B
    **   [1] stubs pre-DirectBridge: UWOP_PUSH_NONVOL(rbp), fixed frame
    **   [2] STUB_CALL_IC Direct:   UWOP_ALLOC_SMALL(80) + UWOP_PUSH_NONVOL(rbp)
    **   [3] rest of stubs + funcs: UWOP_PUSH_NONVOL(rbp), fixed frame
    */
    static const uint16_t uw_ccall[4] = { 0x0401u, 0x0001u, 0x6204u, 0x0000u };
    static const uint16_t uw_rbp[4]   = { 0x0001u, 0x0001u, 0x5000u, 0x0000u };
    static const uint16_t uw_dc[4]    = { 0x0001u, 0x0002u, 0x9200u, 0x5000u };
    RUNTIME_FUNCTION *rfs = (RUNTIME_FUNCTION *)mem;
    uint32_t ccall_beg = a->stubs[STUB_WIN64_CCALL];
    uint32_t ccall_end = a->win64_ccall_end;
    uint32_t dc_start  = a->win64_dc_start;
    uint32_t dc_end    = a->win64_dc_end;
    if (!(ccall_beg == MJIT_EH_HEADER_SIZE && ccall_beg < ccall_end &&
          ccall_end < dc_start && dc_start < dc_end && dc_end < (uint32_t)sz)) {
      mjit_arena_free_mem(mem, sz);
      free(a);
      return NULL;
    }
    memset(mem, 0, MJIT_EH_HEADER_SIZE);
    memcpy(mem + MJIT_WIN64_UW_CCALL_OFS, uw_ccall, sizeof(uw_ccall));
    memcpy(mem + MJIT_WIN64_UW_RBP_OFS,   uw_rbp,   sizeof(uw_rbp));
    memcpy(mem + MJIT_WIN64_UW_DC_OFS,    uw_dc,    sizeof(uw_dc));
    rfs[0].BeginAddress = ccall_beg;
    rfs[0].EndAddress   = ccall_end;
    rfs[0].UnwindData   = MJIT_WIN64_UW_CCALL_OFS;
    rfs[1].BeginAddress = ccall_end;
    rfs[1].EndAddress   = dc_start;
    rfs[1].UnwindData   = MJIT_WIN64_UW_RBP_OFS;
    rfs[2].BeginAddress = dc_start;
    rfs[2].EndAddress   = dc_end;
    rfs[2].UnwindData   = MJIT_WIN64_UW_DC_OFS;
    rfs[3].BeginAddress = dc_end;
    rfs[3].EndAddress   = (DWORD)sz;
    rfs[3].UnwindData   = MJIT_WIN64_UW_RBP_OFS;
    if (!RtlAddFunctionTable(rfs, 4u, (DWORD64)(uintptr_t)mem)) {
      mjit_arena_free_mem(mem, sz);
      free(a);
      return NULL;
    }
    a->eh_registered = 1;
#ifdef LUA_USE_ASSERT
    {
      DWORD64 ibase = 0;
      lj_assertX(RtlLookupFunctionEntry((DWORD64)(uintptr_t)(mem + ccall_beg + 4u), &ibase, NULL) != NULL,
                 "bad Win64 MJIT SEH table (ccall)");
      lj_assertX(RtlLookupFunctionEntry((DWORD64)(uintptr_t)(mem + ccall_end + 1u), &ibase, NULL) != NULL,
                 "bad Win64 MJIT SEH table (pre-dc)");
      lj_assertX(RtlLookupFunctionEntry((DWORD64)(uintptr_t)(mem + dc_start + 1u), &ibase, NULL) != NULL,
                 "bad Win64 MJIT SEH table (dc)");
      lj_assertX(RtlLookupFunctionEntry((DWORD64)(uintptr_t)(mem + dc_end + 1u), &ibase, NULL) != NULL,
                 "bad Win64 MJIT SEH table (post-dc)");
    }
#endif
  }
#else
  memcpy(mem, mjit_eh_template, MJIT_EH_HEADER_SIZE);
  *(uint32_t *)(mem + MJIT_EH_OFS_PC_RANGE) = (uint32_t)(sz - MJIT_EH_HEADER_SIZE);
#if LJ_UNWIND_EXT
  __register_frame(mem);
  a->eh_registered = 1;
#ifdef LUA_USE_ASSERT
  {
    struct mjit_dwarf_eh_bases ehb;
    lj_assertX(_Unwind_Find_FDE(mem + MJIT_EH_HEADER_SIZE + 1, &ehb),
               "bad MJIT DWARF unwind table registration");
  }
#endif
#endif
  if (!mjit_emit_arena_stubs(a)) {
#if LJ_UNWIND_EXT
    if (a->eh_registered) __deregister_frame(mem);
#endif
    mjit_arena_free_mem(mem, sz);
    free(a);
    return NULL;
  }
#endif
  a->next = ms->arenas;
  ms->arenas = a;
  ms->arena_bytes += sz;
  ms->stats.arenas_alloc++;
  lj_mcode_notify_range((uint64_t)(uintptr_t)mem, (uint64_t)sz, 2u);
  return a;
}

static void *mjit_arena_alloc(SJMjitState *ms, size_t code_sz, SJMjitArena **out_arena)
{
  size_t aligned = (code_sz + MJIT_CODE_ALIGN - 1u) & ~(size_t)(MJIT_CODE_ALIGN - 1u);
  SJMjitArena *a = ms->arenas;
  if (!a || a->used + aligned > a->size) {
    a = mjit_arena_new(ms, aligned);
    if (!a) return NULL;
  }
  *out_arena = a;
  {
    void *p = a->base + a->used;
    a->used += aligned;
    return p;
  }
}

void lj_mjit_initstate(global_State *g)
{
  const char *env = getenv("STARVEJIT_MJIT");
  const char *henv = getenv("STARVEJIT_MJIT_HOTFUNC");
  const char *t2env = getenv("STARVEJIT_MJIT_T2_HOTFUNC");
  g->sj_mjit_enabled = 1;
  g->sj_mjit_active = 0;
  g->sj_mjit_hotfunc = 4;
  g->sj_mjit_t2_hotfunc = 48;
  g->sj_mjit_gc_epoch = 1;
  g->sj_mjit_state = NULL;
  if (env && env[0] == '0' && env[1] == '\0')
    g->sj_mjit_enabled = 0;
  if (henv && henv[0] != '\0') {
    char *endp = NULL;
    unsigned long v = strtoul(henv, &endp, 10);
    if (endp && endp != henv) {
      if (v < 1) v = 1;
      if (v > 65535) v = 65535;
      g->sj_mjit_hotfunc = (uint16_t)v;
    }
  }
  if (t2env && t2env[0] != '\0') {
    char *endp = NULL;
    unsigned long v = strtoul(t2env, &endp, 10);
    if (endp && endp != t2env) {
      if (v > 65535) v = 65535;
      g->sj_mjit_t2_hotfunc = (uint16_t)v;
    }
  }
}

void lj_mjit_freestate(global_State *g)
{
  SJMjitState *ms = (SJMjitState *)g->sj_mjit_state;
  if (!ms) return;
  {
    const char *senv = getenv("STARVEJIT_MJIT_STATS");
    if (senv && senv[0] == '1') {
      double us_per = ms->stats.compiled_funcs
        ? ((double)ms->stats.compile_ns / 1000.0) / (double)ms->stats.compiled_funcs
        : 0.0;
      fprintf(stderr,
        "[StarveJIT MJIT] compiled=%llu failed=%llu mcode=%.1fKB compile=%.2fms (%.2fus/func) arenas=%llu\n",
        (unsigned long long)ms->stats.compiled_funcs,
        (unsigned long long)ms->stats.failed_funcs,
        (double)ms->stats.mcode_bytes / 1024.0,
        (double)ms->stats.compile_ns / 1e6,
        us_per,
        (unsigned long long)ms->stats.arenas_alloc);
    }
  }
  while (ms->metas) {
    SJMjitMeta *m = ms->metas;
    ms->metas = m->next;
    free(m->gget_ics);
    free(m->call_ics);
    free(m->tab_ics);
    free(m);
  }
  while (ms->arenas) {
    SJMjitArena *a = ms->arenas;
    ms->arenas = a->next;
#if LJ_ABI_WIN
    if (a->eh_registered)
      RtlDeleteFunctionTable((PRUNTIME_FUNCTION)a->base);
#elif LJ_UNWIND_EXT
    if (a->eh_registered)
      __deregister_frame(a->base);
#endif
    lj_mcode_notify_range((uintptr_t)a->base, 0, 2u);
    mjit_arena_free_mem(a->base, a->size);
    free(a);
  }
#if LJ_TARGET_LINUX
  while (ms->thp_avail > 0) {
    munmap(ms->thp_pool[--ms->thp_avail], MJIT_ARENA_SIZE);
  }
#endif
  free(ms);
  g->sj_mjit_state = NULL;
}

void lj_mjit_freeproto(global_State *g, GCproto *pt)
{
  SJMjitMeta *m = (SJMjitMeta *)pt->sj_mjit_meta;
  if (m) {
    SJMjitState *ms = (SJMjitState *)g->sj_mjit_state;
    if (ms) {
      if (m->prev) m->prev->next = m->next;
      else if (ms->metas == m) ms->metas = m->next;
      if (m->next) m->next->prev = m->prev;
    }
    free(m->gget_ics);
    free(m->call_ics);
    free(m->tab_ics);
    free(m);
    pt->sj_mjit_meta = NULL;
  }
  pt->sj_mjit_entry = NULL;
  pt->sj_mjit_calls = 0;
  pt->sj_mjit_t2_cnt = 0;
  pt->sj_mjit_t2_tries = 0;
}

void lj_mjit_flushproto(global_State *g, GCproto *pt, int disable)
{
  UNUSED(g);
  pt->sj_mjit_entry = NULL;
  pt->sj_mjit_calls = 0;
  pt->sj_mjit_t2_cnt = 0;
  pt->sj_mjit_t2_tries = 0;
  /* Clearing the entry invalidates COMPILED even when temporarily disabled.
  ** setptmode(ON) clears DISABLED and must allow warmup again. */
  pt->sj_mjit_flags &= ~(uint16_t)(SJ_MJIT_F_COMPILED | SJ_MJIT_F_FAILED | SJ_MJIT_F_NO_T2_FUNC);
  if (disable)
    pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_DISABLED;
}

void lj_mjit_flushall(global_State *g)
{
  SJMjitState *ms = (SJMjitState *)g->sj_mjit_state;
  SJMjitMeta *m;
  if (!ms) return;
  for (m = ms->metas; m; m = m->next) {
    if (m->pt) {
      m->pt->sj_mjit_entry = NULL;
      m->pt->sj_mjit_calls = 0;
      m->pt->sj_mjit_t2_cnt = 0;
      m->pt->sj_mjit_t2_tries = 0;
      m->pt->sj_mjit_flags &= ~(uint16_t)(SJ_MJIT_F_COMPILED | SJ_MJIT_F_FAILED | SJ_MJIT_F_NO_T2_FUNC);
    }
  }
}

void lj_mjit_getstats(global_State *g, SJMjitStats *out)
{
  SJMjitState *ms = (SJMjitState *)g->sj_mjit_state;
  if (!ms) {
    memset(out, 0, sizeof(*out));
    return;
  }
  *out = ms->stats;
}

uint32_t lj_mjit_get_ranges(global_State *g, struct SJCodeRange *out, uint32_t max_ranges)
{
  SJMjitState *ms = g ? (SJMjitState *)g->sj_mjit_state : NULL;
  SJMjitArena *a;
  uint32_t n = 0;
  if (!ms || !out || max_ranges == 0) return 0;
  for (a = ms->arenas; a && n < max_ranges; a = a->next) {
    if (a->base && a->size) {
      out[n].base = (uint64_t)(uintptr_t)a->base;
      out[n].size = (uint64_t)a->size;
      out[n].kind = 2u;
      out[n].pad = 0;
      n++;
    }
  }
  return n;
}

/* ======================================================================== */
/* == Section 2: Runtime C Helpers (All OSR helpers return const BCIns*)  == */
/* ======================================================================== */

static LJ_AINLINE void mjit_sync(lua_State *L, TValue *base, const BCIns *pc_next)
{
  L->base = base;
  L->top = curr_topL(L);
  setcframe_pc(cframe_raw(L->cframe), pc_next);
}

/* Execute a metamethod prepared by lj_meta_* at mm_base (nargs=2 or 3, nres1=1 or 2).
** Returns NULL if ok, or target BCIns* PC to OSR-exit to interpreter. */
static const BCIns *mjit_run_mm(lua_State *L, TValue *mm_base, int nargs, int nres1,
                                int dst_slot, int *cond_out, int want_false,
                                const BCIns *pc_next)
{
  if (cframe_canyield(L->cframe)) {
    L->top = curr_topL(L);
    return pc_next - 1;
  }
  L->top = mm_base + nargs;
  lj_vm_call(L, mm_base, nres1);
  setvmstate(G(L), INTERP);
  if (nres1 == 2) {
    TValue *res = L->top - 1;
    if (cond_out) {
      int truthy = tvistruecond(res);
      *cond_out = want_false ? !truthy : truthy;
    } else if (dst_slot >= 0) {
      copyTV(L, L->base + dst_slot, res);
    }
  }
  L->top = curr_topL(L);
  return G(L)->sj_mjit_active ? NULL : pc_next;
}

/* Stack grow helper called from prologue if BASE + framesize > L->maxstack or budget < 0. */
static TValue *mjit_h_growstack(lua_State *L, TValue *base, uint32_t nargs1,
                                uint32_t framesize, const BCIns *pc_first)
{
  L->base = base;
  L->top = base + (nargs1 > 0 ? nargs1 - 1u : 0u);
  setcframe_pc(cframe_raw(L->cframe), pc_first);
  if (LJ_UNLIKELY(L->sj_call_budget < 0))
    sj_refill_call_budget(L);
  if (L->base + framesize > tvref(L->maxstack))
    lj_state_growstack(L, (int)framesize);
  return L->base;
}

/* Tier-1 -> Tier-2 adaptive function promotion trigger (called when sj_mjit_t2_cnt hits 0). */
static const BCIns *mjit_h_promote_t2(lua_State *L, TValue *base)
{
#if LJ_HASJIT
  global_State *g = G(L);
  jit_State *J = G2J(g);
  GCfunc *fn;
  GCproto *pt;
  const BCIns *bc;
  L->base = base;
  fn = curr_func(L);
  pt = funcproto(fn);
  bc = proto_bc(pt);
  if (!g->sj_mjit_active || J->state != LJ_TRACE_IDLE ||
      g->sj_ccall_depth > 0 ||
      (g->hookmask & (HOOK_GC | HOOK_VMEVENT))) {
    /* Transient busy/GC state: re-arm briefly so promotion is deterministic. */
    if (g->sj_mjit_active && pt->sj_mjit_t2_tries > 0)
      pt->sj_mjit_t2_cnt = 8u;
    return NULL;
  }
  if (bc_op(bc[0]) != BC_FUNCF || (pt->flags & PROTO_NOJIT) ||
      (pt->sj_mjit_flags & SJ_MJIT_F_NO_T2_FUNC) ||
      ((pt->flags & 0xe0u) >= PROTO_CLC_POLY)) {
    pt->sj_mjit_t2_cnt = 0;
    pt->sj_mjit_t2_tries = 0;
    return NULL;
  }
  /* Prologue already padded missing params up to pt->numparams! */
  L->top = base + pt->numparams;
  setcframe_pc(cframe_raw(L->cframe), bc + 1);
  J->L = L;
  lj_trace_hot(J, bc + 1);
  if (J->state != LJ_TRACE_IDLE) {
    /* Allow 1 retry later if this first trace attempt hits a transient abort. */
    if (pt->sj_mjit_t2_tries > 1u) {
      pt->sj_mjit_t2_tries--;
      pt->sj_mjit_t2_cnt = 64u;
    } else {
      pt->sj_mjit_t2_tries = 0;
      pt->sj_mjit_t2_cnt = 0;
    }
    /* OSR-exit at bc + 1 so interpreter records instruction 1..RET into Tier-2! */
    return bc + 1;
  }
  /* Frame compile budget exceeded: re-arm briefly and keep running in Tier-1. */
  if (pt->sj_mjit_t2_tries > 0)
    pt->sj_mjit_t2_cnt = 16u;
#else
  UNUSED(L); UNUSED(base);
#endif
  return NULL;
}

static void mjit_h_prune_tc(lua_State *L, TValue *base)
{
  uint32_t old_len = L->sj_tc_len;
  int32_t slot = (int32_t)((base - 1) - tvref(L->stack));
  while (L->sj_tc_len > 0 && L->sj_tc[L->sj_tc_len - 1].frame_slot >= slot)
    L->sj_tc_len--;
  if (L->sj_tc_len != old_len)
    sj_tc_sync_top(L);
}

static void mjit_h_barrieruv(lua_State *L, TValue *tv)
{
  lj_gc_barrieruv(G(L), tv);
}

static void mjit_h_barriert(lua_State *L, GCtab *t, const TValue *val)
{
  lj_gc_barriert(L, t, val);
}

static void mjit_h_anybarriert(lua_State *L, GCtab *t)
{
  lj_gc_anybarriert(L, t);
}

static void mjit_h_fnew(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t rd, const BCIns *pc_next)
{
  GCproto *child_pt;
  GCfunc *fn;
  mjit_sync(L, base, pc_next);
  child_pt = gco2pt(proto_kgc(curr_proto(L), ~(ptrdiff_t)rd));
  fn = lj_func_newL_gc(L, child_pt, &curr_func(L)->l);
  setfuncV(L, L->base + ra, fn);
}

static void mjit_h_tnew(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t d, const BCIns *pc_next)
{
  GCtab *t;
  mjit_sync(L, base, pc_next);
  lj_gc_check_fixtop(L);
  if (d == 0 || (!G(L)->sj_no_shape && G(L)->sj_tnew_presize &&
                 (d & 0x7ffu) == 0u && (d >> 11) >= 1u && (d >> 11) <= 4u)) {
    t = lj_tab_new_fb(L, pc_next);
  } else {
    uint32_t a = d & 0x7ffu;
    uint32_t h = d >> 11;
    t = lj_tab_new(L, a == 0x7ffu ? 0x801u : a, h);
  }
  settabV(L, L->base + ra, t);
}

static void mjit_h_tdup(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t rd, const BCIns *pc_next)
{
  const GCtab *kt;
  GCtab *t;
  mjit_sync(L, base, pc_next);
  lj_gc_check_fixtop(L);
  kt = gco2tab(proto_kgc(curr_proto(L), ~(ptrdiff_t)rd));
  t = lj_tab_dup(L, kt);
  settabV(L, L->base + ra, t);
}

/* BC_TGETS / BC_GGET slow path (non-table, __index function/chain, or inheritance). */
static const BCIns *mjit_h_tgets(lua_State *L, TValue *base, uint32_t ra_rb_isgget,
                                 GCstr *key, const BCIns *pc_next)
{
  uint32_t ra = ra_rb_isgget & 0xffu;
  uint32_t rb = (ra_rb_isgget >> 8) & 0xffu;
  uint32_t is_gget = (ra_rb_isgget >> 16) & 1u;
  TValue ttmp, ktmp;
  cTValue *to, *tv;
  mjit_sync(L, base, pc_next);
  setstrV(L, &ktmp, key);
  if (is_gget) {
    settabV(L, &ttmp, tabref(curr_func(L)->l.env));
    to = &ttmp;
  } else {
    to = L->base + rb;
  }
  tv = lj_meta_tget(L, to, &ktmp);
  if (tv != NULL) {
    copyTV(L, L->base + ra, tv);
    return NULL;
  }
  return mjit_run_mm(L, L->top, 2, 2, (int)ra, NULL, 0, pc_next);
}

/* BC_TSETS / BC_GSET slow path (new key, tombstone, non-table, or __newindex). */
static const BCIns *mjit_h_tsets(lua_State *L, TValue *base, uint32_t ra_rb_isgset,
                                 GCstr *key, const BCIns *pc_next)
{
  uint32_t ra = ra_rb_isgset & 0xffu;
  uint32_t rb = (ra_rb_isgset >> 8) & 0xffu;
  uint32_t is_gset = (ra_rb_isgset >> 16) & 1u;
  TValue ttmp, ktmp;
  cTValue *to;
  TValue *slot;
  mjit_sync(L, base, pc_next);
  setstrV(L, &ktmp, key);
  if (is_gset) {
    settabV(L, &ttmp, tabref(curr_func(L)->l.env));
    to = &ttmp;
  } else {
    to = L->base + rb;
  }
  int setter_prep = 0;
  slot = sj_meta_tsetv_prop(L, to, &ktmp, L->base + ra,
                            cframe_canyield(L->cframe) ? NULL : &setter_prep);
  if (slot != NULL) {
    copyTV(L, slot, L->base + ra);
    return NULL;
  }
  if (!setter_prep)
    copyTV(L, L->top + 2, L->base + ra);
  return mjit_run_mm(L, L->top, 3, 1, -1, NULL, 0, pc_next);
}

/* BC_TGETB / BC_TGETV / BC_TGETR slow path. */
static const BCIns *mjit_h_tget(lua_State *L, TValue *base, uint32_t ins,
                                const BCIns *pc_next)
{
  BCOp op = bc_op(ins);
  uint32_t ra = bc_a(ins);
  uint32_t rb = bc_b(ins);
  uint32_t rc = bc_c(ins);
  TValue ktmp;
  cTValue *tk, *tv;
  mjit_sync(L, base, pc_next);
  if (op == BC_TGETR) {
    GCtab *t = tabV(L->base + rb);
    int32_t k = lj_num2int(numV(L->base + rc));
    tv = lj_tab_getint(t, k);
    if (tv) copyTV(L, L->base + ra, tv);
    else setnilV(L->base + ra);
    return NULL;
  }
  if (op == BC_TGETB) {
    setnumV(&ktmp, (lua_Number)rc);
    tk = &ktmp;
  } else {
    tk = L->base + rc;
  }
  tv = lj_meta_tget(L, L->base + rb, tk);
  if (tv != NULL) {
    copyTV(L, L->base + ra, tv);
    return NULL;
  }
  return mjit_run_mm(L, L->top, 2, 2, (int)ra, NULL, 0, pc_next);
}

/* BC_TSETB / BC_TSETV / BC_TSETR slow path. */
static const BCIns *mjit_h_tset(lua_State *L, TValue *base, uint32_t ins,
                                const BCIns *pc_next)
{
  BCOp op = bc_op(ins);
  uint32_t ra = bc_a(ins);
  uint32_t rb = bc_b(ins);
  uint32_t rc = bc_c(ins);
  TValue ktmp;
  cTValue *tk;
  TValue *slot;
  mjit_sync(L, base, pc_next);
  if (op == BC_TSETR) {
    GCtab *t = tabV(L->base + rb);
    int32_t k = lj_num2int(numV(L->base + rc));
    slot = lj_tab_setint(L, t, k);
    copyTV(L, slot, L->base + ra);
    lj_gc_barriert(L, t, L->base + ra);
    return NULL;
  }
  if (op == BC_TSETB) {
    setnumV(&ktmp, (lua_Number)rc);
    tk = &ktmp;
  } else {
    tk = L->base + rc;
  }
  int setter_prep = 0;
  slot = sj_meta_tsetv_prop(L, L->base + rb, tk, L->base + ra,
                            cframe_canyield(L->cframe) ? NULL : &setter_prep);
  if (slot != NULL) {
    copyTV(L, slot, L->base + ra);
    return NULL;
  }
  if (!setter_prep)
    copyTV(L, L->top + 2, L->base + ra);
  return mjit_run_mm(L, L->top, 3, 1, -1, NULL, 0, pc_next);
}

static void mjit_h_tsetm(lua_State *L, TValue *base, uint32_t ra,
                         uint32_t d, const BCIns *pc_next)
{
  void *cf = cframe_raw(L->cframe);
  uint32_t multres = cframe_multres_n(cf);
  uint32_t n = multres > 0 ? multres - 1u : 0u;
  GCtab *t;
  uint32_t idx, i;
  L->base = base;
  L->top = curr_topL(L);
  if (base + ra + n > L->top) L->top = base + ra + n;
  setcframe_pc(cf, pc_next);
  if (n == 0) return;
  idx = proto_knumtv(curr_proto(L), d)->u32.lo;
  t = tabV(L->base + ra - 1);
  if (idx + n > t->asize) {
    lj_tab_reasize(L, t, idx + n - 1u);
    t = tabV(L->base + ra - 1);
  }
  {
    TValue *arr = tvref(t->array);
    TValue *src = L->base + ra;
    for (i = 0; i < n; i++)
      copyTV(L, &arr[idx + i], &src[i]);
    lj_gc_anybarriert(L, t);
  }
  L->top = curr_topL(L);
}

static const BCIns *mjit_h_arith(lua_State *L, TValue *base, uint32_t ins,
                                 const BCIns *pc_next)
{
  BCOp op = bc_op(ins);
  uint32_t ra = bc_a(ins);
  cTValue *rb, *rc;
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  if (op >= BC_ADDVN && op <= BC_MODVN) {
    rb = L->base + bc_b(ins);
    rc = proto_knumtv(curr_proto(L), bc_c(ins));
  } else if (op >= BC_ADDNV && op <= BC_MODNV) {
    rb = proto_knumtv(curr_proto(L), bc_c(ins));
    rc = L->base + bc_b(ins);
  } else if (op == BC_UNM) {
    rb = rc = L->base + bc_d(ins);
  } else {
    rb = L->base + bc_b(ins);
    rc = L->base + bc_c(ins);
  }
  mm_base = lj_meta_arith(L, L->base + ra, rb, rc, (BCReg)op);
  if (mm_base == NULL)
    return NULL;
  return mjit_run_mm(L, mm_base, 2, 2, (int)ra, NULL, 0, pc_next);
}

static void mjit_h_bitop(lua_State *L, TValue *base, uint32_t ins,
                         const BCIns *pc_next)
{
  BCOp op = bc_op(ins);
  uint32_t ra = bc_a(ins);
  cTValue *rb, *rc;
  mjit_sync(L, base, pc_next);
  if (op == BC_BNOT) {
    rb = rc = L->base + bc_d(ins);
  } else {
    rb = L->base + bc_b(ins);
    rc = L->base + bc_c(ins);
  }
  lj_meta_bitop(L, L->base + ra, rb, rc, (BCReg)op);
}

static const BCIns *mjit_h_len(lua_State *L, TValue *base, uint32_t ra,
                               uint32_t rd, const BCIns *pc_next)
{
  cTValue *o;
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  o = L->base + rd;
  if (tvisstr(o)) {
    setnumV(L->base + ra, (lua_Number)strV(o)->len);
    return NULL;
  }
  if (tvistab(o)) {
    setnumV(L->base + ra, (lua_Number)lj_tab_len(tabV(o)));
    return NULL;
  }
  mm_base = lj_meta_len(L, o);
  if (mm_base == NULL) {
    setnumV(L->base + ra, (lua_Number)lj_tab_len(tabV(L->base + rd)));
    return NULL;
  }
  return mjit_run_mm(L, mm_base, 2, 2, (int)ra, NULL, 0, pc_next);
}

static const BCIns *mjit_h_cat(lua_State *L, TValue *base, uint32_t ins,
                               const BCIns *pc_next)
{
  uint32_t ra = bc_a(ins);
  uint32_t rb = bc_b(ins);
  uint32_t rc = bc_c(ins);
  int32_t left = (int32_t)(rc - rb);
  mjit_sync(L, base, pc_next);
  while (left > 0) {
    TValue *top = L->base + rb + left;
    TValue *mm_base = lj_meta_cat(L, top, left);
    if (mm_base == NULL) {
      copyTV(L, L->base + ra, L->base + rb);
      return NULL;
    }
    if (cframe_canyield(L->cframe)) {
      L->top = curr_topL(L);
      return pc_next - 1;
    }
    {
      ptrdiff_t cur_slot = (mm_base - 4) - L->base;
      L->top = mm_base + 2;
      lj_vm_call(L, mm_base, 2);
      copyTV(L, L->base + cur_slot, L->top - 1);
      L->top = curr_topL(L);
      left = (int32_t)(cur_slot - (ptrdiff_t)rb);
    }
  }
  copyTV(L, L->base + ra, L->base + rb);
  return G(L)->sj_mjit_active ? NULL : pc_next;
}

/* Returns: 0=fall, 1=jump, 2=OSR_CUR, 3=OSR_NEXT(fall), 4=OSR_NEXT(jump). */
static int mjit_h_equal(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t rd, uint32_t ne, const BCIns *pc_next)
{
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  mm_base = lj_meta_equal(L, gcV(L->base + ra), gcV(L->base + rd), (int)ne);
  if ((uintptr_t)mm_base <= 1u)
    return (int)(uintptr_t)mm_base;
  {
    int want_false = (frame_contf(mm_base - 1) == lj_cont_condf);
    int take = 0;
    const BCIns *osr = mjit_run_mm(L, mm_base, 2, 2, -1, &take, want_false, pc_next);
    if (osr == pc_next - 1) return 2;
    if (osr != NULL) return take ? 4 : 3;
    return take ? 1 : 0;
  }
}

#if LJ_HASFFI
/* Returns: 0=fall, 1=jump, 2=OSR_CUR, 3=OSR_NEXT(fall), 4=OSR_NEXT(jump). */
static int mjit_h_equal_cd(lua_State *L, TValue *base, uint32_t ins,
                           const BCIns *pc_next)
{
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  mm_base = lj_meta_equal_cd(L, (BCIns)ins);
  if ((uintptr_t)mm_base <= 1u)
    return (int)(uintptr_t)mm_base;
  {
    int want_false = (frame_contf(mm_base - 1) == lj_cont_condf);
    int take = 0;
    const BCIns *osr = mjit_run_mm(L, mm_base, 2, 2, -1, &take, want_false, pc_next);
    if (osr == pc_next - 1) return 2;
    if (osr != NULL) return take ? 4 : 3;
    return take ? 1 : 0;
  }
}
#endif

static int mjit_h_comp(lua_State *L, TValue *base, uint32_t ra,
                       uint32_t rd, uint32_t op, const BCIns *pc_next)
{
  TValue *mm_base;
  mjit_sync(L, base, pc_next);
  mm_base = lj_meta_comp(L, L->base + ra, L->base + rd, (int)op);
  if ((uintptr_t)mm_base <= 1u)
    return (int)(uintptr_t)mm_base;
  {
    int want_false = (frame_contf(mm_base - 1) == lj_cont_condf);
    int take = 0;
    const BCIns *osr = mjit_run_mm(L, mm_base, 2, 2, -1, &take, want_false, pc_next);
    if (osr == pc_next - 1) return 2;
    if (osr != NULL) return take ? 4 : 3;
    return take ? 1 : 0;
  }
}

static void mjit_h_istype(lua_State *L, TValue *base, uint32_t ra,
                          uint32_t rd, const BCIns *pc_next)
{
  mjit_sync(L, base, pc_next);
  lj_meta_istype(L, (BCReg)ra, (BCReg)rd);
}

static void mjit_h_fori(lua_State *L, TValue *base, uint32_t ra,
                        const BCIns *pc_next)
{
  mjit_sync(L, base, pc_next);
  lj_meta_for(L, L->base + ra);
}

static void mjit_h_varg(lua_State *L, TValue *base, uint32_t ra,
                        uint32_t nres1, uint32_t numparams, const BCIns *pc_next)
{
  void *cf = cframe_raw(L->cframe);
  ptrdiff_t delta = frame_ftsz(base - 1) - FRAME_VARG;
  TValue *src = (TValue *)((char *)base - delta) + numparams;
  TValue *src_end = base - 2;
  ptrdiff_t nvarg = src_end > src ? (src_end - src) : 0;
  L->base = base;
  setcframe_pc(cf, pc_next);
  if (nres1 == 0) {
    cframe_multres(cf) = (uint32_t)(nvarg + 1);
    if (base + ra + nvarg > tvref(L->maxstack)) {
      L->top = base + ra;
      lj_state_growstack(L, (int)nvarg);
      base = L->base;
      src_end = base - 2;
      src = src_end - nvarg;
    }
    {
      ptrdiff_t i;
      for (i = 0; i < nvarg; i++)
        copyTV(L, base + ra + i, src + i);
    }
    L->top = curr_topL(L);
    if (base + ra + nvarg > L->top) L->top = base + ra + nvarg;
  } else {
    ptrdiff_t want = (ptrdiff_t)nres1 - 1;
    ptrdiff_t ncopy = nvarg < want ? nvarg : want;
    ptrdiff_t i;
    for (i = 0; i < ncopy; i++)
      copyTV(L, base + ra + i, src + i);
    for (; i < want; i++)
      setnilV(base + ra + i);
    L->top = curr_topL(L);
  }
}

/* Helper to store nret results (from `src[0..nret-1]`) into caller slots `dst[0..]`,
** honoring nres1 (0 = MULTRET, >0 = fixed nres1-1 slots with nil-fill). */
static LJ_AINLINE void mjit_store_res(lua_State *L, TValue *base, TValue *dst,
                                      uint32_t nres1, const TValue *src, uint32_t nret)
{
  uint32_t i;
  if (nres1 == 0) {
    void *cf = cframe_raw(L->cframe);
    cframe_multres(cf) = nret + 1u;
    for (i = 0; i < nret; i++)
      copyTV(L, dst + i, src + i);
    L->base = base;
    L->top = curr_topL(L);
    if (dst + nret > L->top) L->top = dst + nret;
  } else {
    uint32_t want = nres1 - 1u;
    uint32_t ncopy = nret < want ? nret : want;
    for (i = 0; i < ncopy; i++)
      copyTV(L, dst + i, src + i);
    for (; i < want; i++)
      setnilV(dst + i);
    L->base = base;
  }
}

/* Direct-Bridge per-site IC arg-marshalling signature IDs (0 = uninit/unsupported). */
enum {
  CIC_ARG_NONE = 1,
  CIC_ARG_OUT3 = 2,
  CIC_ARG_NUM1 = 3,
  CIC_ARG_NUM3 = 4,
  CIC_ARG_INT32_1 = 5,
  CIC_ARG_SBOOL_1 = 6,
  CIC_ARG_STR_1 = 7,
  CIC_ARG_STRLEN_1 = 8,
  CIC_ARG_STRHASH_1 = 9,
  CIC_ARG_NUM_OR_STRHASH_1 = 10
};

static uint8_t mjit_classify_direct_ic(const SJDirectEntry *de, uint8_t *out_min_args)
{
  uint8_t sig = 0, req = 1;
  if (!de || !de->native_fn) return 0;
  switch (de->ret_kind) {
  case SJ_DRET_NUM:
  case SJ_DRET_VOID:
  case SJ_DRET_BOOL:
  case SJ_DRET_OPT_BOOL:
  case SJ_DRET_OPT_NUM:
  case SJ_DRET_NUM3:
  case SJ_DRET_NUM2:
    break;
  default:
    return 0;
  }
  if (de->nnative_args < 1 || de->arg_kinds[0] != SJ_DARG_SELF_THIS ||
      de->arg_lua_idx[0] != 0)
    return 0;
  if (de->nnative_args == 1) {
    sig = CIC_ARG_NONE;
    req = 1;
  } else if (de->nnative_args == 2) {
    uint8_t k1 = de->arg_kinds[1];
    if (k1 == SJ_DARG_OUT3_PTR) {
      sig = CIC_ARG_OUT3;
      req = 1;
    } else if (de->arg_lua_idx[1] == 1) {
      req = 2;
      if (k1 == SJ_DARG_NUM) sig = CIC_ARG_NUM1;
      else if (k1 == SJ_DARG_INT32) sig = CIC_ARG_INT32_1;
      else if (k1 == SJ_DARG_STRICT_BOOL) sig = CIC_ARG_SBOOL_1;
      else if (k1 == SJ_DARG_STR_PTR) sig = CIC_ARG_STR_1;
      else if (k1 == SJ_DARG_STR_HASH && de->str_hash_fn) sig = CIC_ARG_STRHASH_1;
      else if (k1 == SJ_DARG_NUM_OR_STRHASH && de->str_hash_fn) sig = CIC_ARG_NUM_OR_STRHASH_1;
    }
  } else if (de->nnative_args == 3) {
    if (de->arg_kinds[1] == SJ_DARG_STR_PTR && de->arg_lua_idx[1] == 1 &&
        de->arg_kinds[2] == SJ_DARG_STR_LEN && de->arg_lua_idx[2] == 1) {
      sig = CIC_ARG_STRLEN_1;
      req = 2;
    }
  } else if (de->nnative_args == 4) {
    if (de->arg_kinds[1] == SJ_DARG_NUM && de->arg_lua_idx[1] == 1 &&
        de->arg_kinds[2] == SJ_DARG_NUM && de->arg_lua_idx[2] == 2 &&
        de->arg_kinds[3] == SJ_DARG_NUM && de->arg_lua_idx[3] == 3) {
      sig = CIC_ARG_NUM3;
      req = 4;
    }
  }
  if (!sig) return 0;
  if ((de->ret_kind == SJ_DRET_NUM3 || de->ret_kind == SJ_DRET_NUM2 ||
       de->ret_kind == SJ_DRET_OPT_NUM) && sig != CIC_ARG_OUT3)
    return 0;
  *out_min_args = (de->min_lua_args > req) ? de->min_lua_args : req;
  return sig;
}

static LJ_AINLINE uint32_t mjit_num_to_u32(double d)
{
#if defined(__x86_64__) || defined(_M_X64)
  /* Hardware 64-bit truncating CVTTSD2SI: matches STUB_CALL_IC bit-for-bit
  ** (preserving uint32_t hashes >= 0x80000000) without C float-cast UB. */
  return (uint32_t)_mm_cvttsd_si64(_mm_set_sd(d));
#else
  if (!(d >= -9223372036854775808.0 && d < 9223372036854775808.0))
    return 0u;
  return (uint32_t)(int64_t)d;
#endif
}

/* Resolve the current registry binding on a Direct-Bridge cache miss. */
static int mjit_try_direct_call(lua_State *L, TValue *base, GCfunc *fn, TValue *args,
                                uint32_t nargs, TValue *dst, uint32_t nres1,
                                const BCIns *pc_next, SJMjitCallIC *ic)
{
  global_State *g = G(L);
  SJMjitState *ms = (SJMjitState *)g->sj_mjit_state;
  const SJDirectEntry *de = NULL;
  GCtab *exp_mt = NULL;
  uint32_t nwant = nres1 > 0 ? nres1 - 1u : 0u;
  uint64_t gpr[4] = { 0, 0, 0, 0 };
  double fpr[4] = { 0.0, 0.0, 0.0, 0.0 };
  double out3[3] = { 0.0, 0.0, 0.0 };
#if LJ_ABI_WIN
  uint32_t fp_mask = 0, i;
#define DC_SET_GPR(v)	do { gpr[i] = (v); } while (0)
#define DC_SET_FPR(v)	do { fpr[i] = (v); fp_mask |= (1u << i); } while (0)
#else
  uint32_t ngpr = 0, nfpr = 0, i;
#define DC_SET_GPR(v)	do { gpr[ngpr++] = (v); } while (0)
#define DC_SET_FPR(v)	do { fpr[nfpr++] = (v); } while (0)
#endif

  if (nres1 == 0 || nwant > 3u || !ms) return 0;

  if (LJ_UNLIKELY(ms->dcache_direct_count != g->sj_direct_count)) {
    memset(ms->dcache, 0, sizeof(ms->dcache));
    ms->dcache_direct_count = g->sj_direct_count;
  }

  /* Fast 256-slot direct cache keyed by (fn->c.f, uv0_key) covering both plain
  ** C functions and DST Luna thunks (match_uv0_lud == 1)! */
  {
    uint64_t uv0_key = (fn->c.nupvalues >= 1 && tvislightud(&fn->c.upvalue[0]))
                       ? fn->c.upvalue[0].u64 : 0ULL;
    uintptr_t h = (uintptr_t)fn->c.f ^ (uintptr_t)(uv0_key * 0x9e3779b97f4a7c15ULL);
    uint32_t slot = (uint32_t)((h >> 4) ^ (h >> 12) ^ (h >> 21)) & MJIT_DCACHE_MASK;
    SJMjitDirectCache *dc = &ms->dcache[slot];
    if (LJ_LIKELY(dc->cfunc == fn->c.f && dc->uv0_key == uv0_key)) {
      de = dc->de;
      if (!de) {
        if (ic && ic->arg_sig == 0 && uv0_key == 0) {
          ic->cfunc = fn->c.f;
          ic->direct_count = g->sj_direct_count;
          ic->arg_sig = 0xffu;
        }
        return 0;	/* Cached negative hit! */
      }
    } else {
      de = sj_direct_lookup(g, fn);
      dc->cfunc = fn->c.f;
      dc->uv0_key = uv0_key;
      dc->de = de;
      if (!de) {
        if (ic && ic->arg_sig == 0 && uv0_key == 0) {
          ic->cfunc = fn->c.f;
          ic->direct_count = g->sj_direct_count;
          ic->arg_sig = 0xffu;
        }
        return 0;
      }
    }
  }

  if (de->ud_mt_len) {
    GCstr *key;
    GCtab *reg;
    cTValue *tv;
    L->base = base;
    L->top = curr_topL(L);
    setcframe_pc(cframe_raw(L->cframe), pc_next);
    key = lj_str_new(L, de->ud_mt_name, de->ud_mt_len);
    reg = tabV(&g->registrytv);
    tv = lj_tab_getstr(reg, key);
    if (!tv || !tvistab(tv)) return 0;
    exp_mt = tabV(tv);
    if (ic) {
      size_t ofs = (const char *)tv - offsetof(Node, val) -
                   (const char *)noderef(reg->node);
      ic->arg_sig = 0;
      if (ofs > UINT32_MAX) {
        ic = NULL;
      } else {
        TValue k;
        setstrV(L, &k, key);
        ic->mt_key = k.u64;
        ic->mt_value = tv->u64;
        ic->mt_hmask = reg->hmask;
        ic->mt_offset = (uint32_t)ofs;
      }
    }
  }
  if (nargs < de->min_lua_args || nargs > de->nlua_args) return 0;
  if (de->nnative_args > 4 || de->ret_kind == SJ_DRET_TAB) return 0;

  for (i = 0; i < de->nnative_args; i++) {
    uint8_t kind = de->arg_kinds[i];
    uint8_t lidx = de->arg_lua_idx[i];
    cTValue *av = (lidx < nargs) ? &args[lidx] : NULL;
    switch (kind) {
    case SJ_DARG_SELF_THIS: {
      GCudata *ud;
      const char *pay;
      void *tp;
      if (!av || !tvisudata(av)) return 0;
      ud = udataV(av);
      if (tabref(ud->metatable) != exp_mt || ud->len < de->min_ud_len) return 0;
      pay = (const char *)uddata(ud);
      if (de->expected_tag &&
          *(void *const *)(pay + de->tag_ofs) != de->expected_tag) return 0;
      tp = *(void *const *)(pay + de->this_ofs);
      if (!tp) return 0;
      DC_SET_GPR((uint64_t)(uintptr_t)tp);
      break;
    }
    case SJ_DARG_NUM:
      if (!av || !tvisnum(av)) return 0;
      DC_SET_FPR(numV(av));
      break;
    case SJ_DARG_INT32:
      if (!av || !tvisnum(av)) return 0;
      DC_SET_GPR((uint64_t)mjit_num_to_u32(numV(av)));
      break;
    case SJ_DARG_BOOL:
      DC_SET_GPR((av && tvistruecond(av)) ? 1u : 0u);
      break;
    case SJ_DARG_STRICT_BOOL:
      if (!av || !tvisbool(av)) return 0;
      DC_SET_GPR(tvistrue(av) ? 1u : 0u);
      break;
    case SJ_DARG_STR_PTR:
      if (!av || !tvisstr(av)) return 0;
      DC_SET_GPR((uint64_t)(uintptr_t)strVdata(av));
      break;
    case SJ_DARG_STR_LEN:
      if (!av || !tvisstr(av)) return 0;
      DC_SET_GPR((uint64_t)strV(av)->len);
      break;
    case SJ_DARG_OPT_STR_PTR:
      if (!av || tvisnil(av)) DC_SET_GPR(0);
      else if (tvisstr(av)) DC_SET_GPR((uint64_t)(uintptr_t)strVdata(av));
      else return 0;
      break;
    case SJ_DARG_TAB_PTR:
      if (!av || !tvistab(av)) return 0;
      DC_SET_GPR((uint64_t)(uintptr_t)tabV(av));
      break;
    case SJ_DARG_OPT_TAB_PTR:
      if (!av || tvisnil(av) || tvisfalse(av)) DC_SET_GPR(0);
      else if (tvistab(av)) DC_SET_GPR((uint64_t)(uintptr_t)tabV(av));
      else return 0;
      break;
    case SJ_DARG_STR_HASH:
      if (!av || !tvisstr(av) || !de->str_hash_fn) return 0;
      DC_SET_GPR((uint64_t)de->str_hash_fn(strVdata(av), strV(av)->len));
      break;
    case SJ_DARG_NUM_OR_STRHASH:
      if (!av) return 0;
      if (tvisnum(av)) DC_SET_GPR((uint64_t)mjit_num_to_u32(numV(av)));
      else if (tvisstr(av) && de->str_hash_fn)
        DC_SET_GPR((uint64_t)de->str_hash_fn(strVdata(av), strV(av)->len));
      else return 0;
      break;
    case SJ_DARG_OUT3_PTR:
      DC_SET_GPR((uint64_t)(uintptr_t)out3);
      break;
    case SJ_DARG_LUA_STATE:
      DC_SET_GPR((uint64_t)(uintptr_t)L);
      break;
    default:
      return 0;
    }
  }
#undef DC_SET_GPR
#undef DC_SET_FPR

  {
    ptrdiff_t base_ofs = (char *)base - (char *)tvref(L->stack);
    ptrdiff_t dst_ofs = (char *)dst - (char *)base;
    L->base = base;
    L->top = curr_topL(L);
    setcframe_pc(cframe_raw(L->cframe), pc_next);

    /* Populate per-site pure-x64 Direct-Bridge IC on first successful match! */
    if (ic) {
      uint8_t eff_min = 1;
      uint8_t asig = mjit_classify_direct_ic(de, &eff_min);
      if (asig != 0 && (!de->match_uv0_lud ||
                        (fn->c.nupvalues >= 1 && tvislightud(&fn->c.upvalue[0])))) {
        ic->arg_sig = 0;	/* Clear first so partial write is never observed. */
        ic->cfunc = fn->c.f;
        ic->native_fn = de->native_fn;
        ic->str_hash_fn = de->str_hash_fn;
        ic->exp_mt = exp_mt;
        ic->expected_tag = de->expected_tag;
        ic->expected_uv0_tv = de->match_uv0_lud ? fn->c.upvalue[0].u64 : 0ULL;
        ic->epoch = g->sj_mjit_gc_epoch;
        ic->direct_count = g->sj_direct_count;
        ic->min_ud_len = de->min_ud_len;
        ic->tag_ofs = de->tag_ofs;
        ic->this_ofs = de->this_ofs;
        ic->ret_kind = de->ret_kind;
        ic->min_lua_args = eff_min;
        ic->max_lua_args = de->nlua_args;
        ic->arg_sig = asig;
      }
    }

#if LJ_ABI_WIN
#define MJIT_WIN64_DCALL(RET, fn, mask, g, f) \
  (((mask) == 0x0u) ? ((RET (*)(uint64_t,uint64_t,uint64_t,uint64_t))(fn))((g)[0],(g)[1],(g)[2],(g)[3]) : \
   ((mask) == 0x1u) ? ((RET (*)(double,uint64_t,uint64_t,uint64_t))(fn))((f)[0],(g)[1],(g)[2],(g)[3]) : \
   ((mask) == 0x2u) ? ((RET (*)(uint64_t,double,uint64_t,uint64_t))(fn))((g)[0],(f)[1],(g)[2],(g)[3]) : \
   ((mask) == 0x3u) ? ((RET (*)(double,double,uint64_t,uint64_t))(fn))((f)[0],(f)[1],(g)[2],(g)[3]) : \
   ((mask) == 0x4u) ? ((RET (*)(uint64_t,uint64_t,double,uint64_t))(fn))((g)[0],(g)[1],(f)[2],(g)[3]) : \
   ((mask) == 0x5u) ? ((RET (*)(double,uint64_t,double,uint64_t))(fn))((f)[0],(g)[1],(f)[2],(g)[3]) : \
   ((mask) == 0x6u) ? ((RET (*)(uint64_t,double,double,uint64_t))(fn))((g)[0],(f)[1],(f)[2],(g)[3]) : \
   ((mask) == 0x7u) ? ((RET (*)(double,double,double,uint64_t))(fn))((f)[0],(f)[1],(f)[2],(g)[3]) : \
   ((mask) == 0x8u) ? ((RET (*)(uint64_t,uint64_t,uint64_t,double))(fn))((g)[0],(g)[1],(g)[2],(f)[3]) : \
   ((mask) == 0x9u) ? ((RET (*)(double,uint64_t,uint64_t,double))(fn))((f)[0],(g)[1],(g)[2],(f)[3]) : \
   ((mask) == 0xau) ? ((RET (*)(uint64_t,double,uint64_t,double))(fn))((g)[0],(f)[1],(g)[2],(f)[3]) : \
   ((mask) == 0xbu) ? ((RET (*)(double,double,uint64_t,double))(fn))((f)[0],(f)[1],(g)[2],(f)[3]) : \
   ((mask) == 0xcu) ? ((RET (*)(uint64_t,uint64_t,double,double))(fn))((g)[0],(g)[1],(f)[2],(f)[3]) : \
   ((mask) == 0xdu) ? ((RET (*)(double,uint64_t,double,double))(fn))((f)[0],(g)[1],(f)[2],(f)[3]) : \
   ((mask) == 0xeu) ? ((RET (*)(uint64_t,double,double,double))(fn))((g)[0],(f)[1],(f)[2],(f)[3]) : \
                      ((RET (*)(double,double,double,double))(fn))((f)[0],(f)[1],(f)[2],(f)[3]))
#endif

    if (de->ret_kind == SJ_DRET_NUM) {
#if LJ_ABI_WIN
      double r = MJIT_WIN64_DCALL(double, de->native_fn, fp_mask, gpr, fpr);
#else
      typedef double (*DFn)(uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double);
      double r = ((DFn)de->native_fn)(gpr[0], gpr[1], gpr[2], gpr[3], fpr[0], fpr[1], fpr[2], fpr[3]);
#endif
      base = (TValue *)((char *)tvref(L->stack) + base_ofs);
      L->base = base;
      L->top = curr_topL(L);
      dst = (TValue *)((char *)base + dst_ofs);
      if (nwant >= 1u) setnumV(&dst[0], r);
      for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
      return 1;
    } else if (de->ret_kind == SJ_DRET_UDATA) {
#if LJ_ABI_WIN
      void *r = MJIT_WIN64_DCALL(void *, de->native_fn, fp_mask, gpr, fpr);
#else
      typedef void *(*PFn)(uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double);
      void *r = ((PFn)de->native_fn)(gpr[0], gpr[1], gpr[2], gpr[3], fpr[0], fpr[1], fpr[2], fpr[3]);
#endif
      base = (TValue *)((char *)tvref(L->stack) + base_ofs);
      L->base = base;
      L->top = curr_topL(L);
      dst = (TValue *)((char *)base + dst_ofs);
      if (!r) return 0;
      if (nwant >= 1u) setudataV(L, &dst[0], (GCudata *)r);
      for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
      return 1;
    } else {
#if LJ_ABI_WIN
      int32_t rc = MJIT_WIN64_DCALL(int32_t, de->native_fn, fp_mask, gpr, fpr);
#else
      typedef int32_t (*IFn)(uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double);
      int32_t rc = ((IFn)de->native_fn)(gpr[0], gpr[1], gpr[2], gpr[3], fpr[0], fpr[1], fpr[2], fpr[3]);
#endif
#if LJ_ABI_WIN
#undef MJIT_WIN64_DCALL
#endif
      base = (TValue *)((char *)tvref(L->stack) + base_ofs);
      L->base = base;
      L->top = curr_topL(L);
      dst = (TValue *)((char *)base + dst_ofs);
      if (rc < 0) return 0;
      switch (de->ret_kind) {
      case SJ_DRET_VOID:
        for (i = 0; i < nwant; i++) setnilV(&dst[i]);
        return 1;
      case SJ_DRET_OPT_NUM:
        if (nwant >= 1u) {
          if (rc > 0) setnumV(&dst[0], out3[0]);
          else setnilV(&dst[0]);
        }
        for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
        return 1;
      case SJ_DRET_BOOL:
        if (nwant >= 1u) setboolV(&dst[0], rc ? 1 : 0);
        for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
        return 1;
      case SJ_DRET_OPT_BOOL:
        if (nwant >= 1u) {
          if (rc == 2) setnilV(&dst[0]);
          else setboolV(&dst[0], rc ? 1 : 0);
        }
        for (i = 1u; i < nwant; i++) setnilV(&dst[i]);
        return 1;
      case SJ_DRET_NUM3:
        for (i = 0; i < nwant; i++) {
          if (i < 3u) setnumV(&dst[i], out3[i]);
          else setnilV(&dst[i]);
        }
        return 1;
      case SJ_DRET_NUM2:
        for (i = 0; i < nwant; i++) {
          if (i < 2u) setnumV(&dst[i], out3[i]);
          else setnilV(&dst[i]);
        }
        return 1;
      default:
        return 0;
      }
    }
  }
}

/* Fast-path dispatcher for the 16+ hottest FF_* builtins (zero C-frame / lj_vm_call!).
** Returns 1 if handled directly, 0 to fall back cleanly to C/lj_vm_call. */
static int mjit_try_ff_fast(lua_State *L, TValue *base, GCfunc *fn, TValue *args,
                            uint32_t nargs, TValue *dst, uint32_t nres1,
                            const BCIns *pc_next)
{
  global_State *g = G(L);
  TValue res[3];
  switch (fn->c.ffid) {
  case FF_table_insert:
    /* Ultra-fast 2-arg table.insert(t, v) inline append (top DST hotspot!). */
    if (nargs == 2u && tvistab(&args[0])) {
      GCtab *t = tabV(&args[0]);
      int32_t idx = (int32_t)lj_tab_len(t) + 1;
      TValue *slot;
      L->base = base;
      L->top = curr_topL(L);
      setcframe_pc(cframe_raw(L->cframe), pc_next);
      slot = lj_tab_setint(L, t, idx);
      copyTV(L, slot, &args[1]);
      if (!tvisnil(slot)) lj_gc_barriert(L, t, slot);
      mjit_store_res(L, base, dst, nres1, NULL, 0u);
      return 1;
    }
    return 0;

  case FF_pairs:
    if (nargs >= 1u && tvistab(&args[0])) {
      /* pairs closure upvalue[0] holds raw untagged GCRef to next(). */
      setfuncV(L, &res[0], &gcref(fn->c.upvalue[0].gcr)->fn);
      copyTV(L, &res[1], &args[0]);
      setnilV(&res[2]);
      mjit_store_res(L, base, dst, nres1, res, 3u);
      return 1;
    }
    return 0;

  case FF_ipairs:
    if (nargs >= 1u && tvistab(&args[0])) {
      setfuncV(L, &res[0], &gcref(fn->c.upvalue[0].gcr)->fn);
      copyTV(L, &res[1], &args[0]);
      setnumV(&res[2], 0.0);
      mjit_store_res(L, base, dst, nres1, res, 3u);
      return 1;
    }
    return 0;

  case FF_ipairs_aux:
    if (nargs >= 2u && tvistab(&args[0]) && tvisnum(&args[1])) {
      int32_t idx = lj_num2int(numV(&args[1])) + 1;
      cTValue *tv = lj_tab_getint(tabV(&args[0]), idx);
      if (tv && !tvisnil(tv)) {
        setnumV(&res[0], (lua_Number)idx);
        copyTV(L, &res[1], tv);
        mjit_store_res(L, base, dst, nres1, res, 2u);
      } else {
        mjit_store_res(L, base, dst, nres1, res, 0u);
      }
      return 1;
    }
    return 0;

  case FF_next:
    if (nargs >= 1u && tvistab(&args[0])) {
      GCtab *t = tabV(&args[0]);
      /* O(1) strided emptiness fast-path for `if next(t) == nil` / `next(t) ~= nil`! */
      if ((nargs == 1u || tvisnil(&args[1])) && nres1 == 2u) {
        uint32_t ra_dst = (uint32_t)(dst - base);
        BCIns cmpins = pc_next[0];
        BCOp cmpop = bc_op(cmpins);
        int is_nil_cmp = ((cmpop == BC_ISEQP || cmpop == BC_ISNEP) &&
                          bc_a(cmpins) == ra_dst && bc_d(cmpins) == 0);
        int is_bool_cmp = ((cmpop == BC_IST || cmpop == BC_ISF) &&
                           bc_d(cmpins) == ra_dst);
        if ((is_nil_cmp || is_bool_cmp) &&
            bc_op(pc_next[1]) == BC_JMP && bc_a(pc_next[1]) <= ra_dst) {
          int ok = 1;
          if (is_bool_cmp) {
            TValue fkey;
            setboolV(&fkey, 0);
            if (!tvisnil(lj_tab_get(L, t, &fkey))) ok = 0;
          }
          if (ok) {
            if (lj_tab_isempty(t)) setnilV(&res[0]);
            else setboolV(&res[0], 1);
            mjit_store_res(L, base, dst, nres1, res, 1u);
            return 1;
          }
        }
      }
      {
        TValue nkey;
        cTValue *kp = (nargs >= 2u) ? &args[1] : (setnilV(&nkey), &nkey);
        int rc = lj_tab_next(t, kp, res);
        if (rc > 0) {
          mjit_store_res(L, base, dst, nres1, res, 2u);
          return 1;
        }
        if (rc == 0) {
          setnilV(&res[0]);
          mjit_store_res(L, base, dst, nres1, res, 1u);
          return 1;
        }
      }
    }
    return 0;

  case FF_table_remove:
    if (nargs >= 1u && nargs <= 2u && tvistab(&args[0])) {
      GCtab *t = tabV(&args[0]);
      int32_t len = (int32_t)lj_tab_len(t);
      int32_t pos = len;
      if (nargs == 2u && !tvisnil(&args[1])) {
        double dp;
        if (!tvisnum(&args[1])) return 0;
        dp = numV(&args[1]);
        if (!(dp >= -2147483648.0 && dp <= 2147483647.0)) return 0;
        pos = lj_num2int(dp);
      }
      if (pos < 1 || pos > len) {
        mjit_store_res(L, base, dst, nres1, res, 0u);
        return 1;
      }
      if ((uint32_t)len < t->asize) {
        TValue *array = tvref(t->array);
        copyTV(L, &res[0], &array[pos]);
        if (pos < len)
          memmove(&array[pos], &array[pos + 1],
                  (size_t)(len - pos) * sizeof(TValue));
        setnilV(&array[len]);
        mjit_store_res(L, base, dst, nres1, res, 1u);
        return 1;
      }
    }
    return 0;

  case FF_type:
    if (nargs >= 1u) {
      uint32_t it = itype(&args[0]);
      if (it < LJ_TISNUM) it = LJ_TISNUM;
      setstrV(L, &res[0], &gcref(fn->c.upvalue[~it].gcr)->str);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_rawget:
    if (nargs >= 2u && tvistab(&args[0])) {
      cTValue *tv = lj_tab_get(L, tabV(&args[0]), &args[1]);
      copyTV(L, &res[0], tv);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_rawset:
    if (nargs >= 3u && tvistab(&args[0]) && !tvisnil(&args[1]) &&
        !(tvisnum(&args[1]) && tvisnan(&args[1]))) {
      GCtab *t = tabV(&args[0]);
      TValue *slot;
      L->base = base;
      L->top = curr_topL(L);
      setcframe_pc(cframe_raw(L->cframe), pc_next);
      slot = lj_tab_set(L, t, &args[1]);
      /* Note: lj_tab_set may trigger GC/rehash, never reallocates L->stack. */
      copyTV(L, slot, &args[2]);
      if (!tvisnil(slot)) {
        lj_gc_barriert(L, t, &args[1]);
        lj_gc_barriert(L, t, slot);
      }
      copyTV(L, &res[0], &args[0]);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_rawequal:
    if (nargs >= 2u) {
      setboolV(&res[0], lj_obj_equal(&args[0], &args[1]));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_getmetatable:
    if (nargs >= 1u) {
      GCtab *mt;
      if (tvistab(&args[0])) mt = tabref(tabV(&args[0])->metatable);
      else if (tvisudata(&args[0])) mt = tabref(udataV(&args[0])->metatable);
      else mt = tabref(basemt_obj(g, &args[0]));
      if (!mt) {
        setnilV(&res[0]);
      } else {
        cTValue *mm = lj_tab_getstr(mt, mmname_str(g, MM_metatable));
        if (mm && !tvisnil(mm)) copyTV(L, &res[0], mm);
        else settabV(L, &res[0], mt);
      }
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_setmetatable:
    if (nargs >= 2u && tvistab(&args[0]) && (tvistab(&args[1]) || tvisnil(&args[1]))) {
      GCtab *t = tabV(&args[0]);
      GCtab *oldmt = tabref(t->metatable);
      if (oldmt) {
        cTValue *mm = lj_tab_getstr(oldmt, mmname_str(g, MM_metatable));
        if (mm && !tvisnil(mm)) return 0;	/* Protected metatable -> throw via lj_vm_call! */
      }
      if (tvistab(&args[1])) {
        GCtab *nmt = tabV(&args[1]);
#if LJ_GC64
        if (sj_tab_is_shaped(nmt)) return 0;
        sj_tab_mark_ever_mt(g, nmt);
        if (sj_tab_is_shaped(t) && !(nmt->sj_fb_voted & SJ_TAB_NO_WEAK_MT)) return 0;
#else
        sj_tab_mark_ever_mt(g, nmt);
#endif
        setgcref(t->metatable, obj2gco(nmt));
        sj_tab_clear_nometa_index(t);
        sj_tab_mark_oop_inst(g, t, nmt);
        lj_gc_objbarriert(L, t, nmt);
      } else {
        setgcrefnull(t->metatable);
        sj_tab_clear_nometa_index(t);
      }
      copyTV(L, &res[0], &args[0]);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_select:
    if (nargs >= 1u) {
      if (tvisstr(&args[0]) && strVdata(&args[0])[0] == '#') {
        setnumV(&res[0], (lua_Number)(nargs - 1u));
        mjit_store_res(L, base, dst, nres1, res, 1u);
        return 1;
      }
      if (tvisnum(&args[0])) {
        int32_t k = lj_num2int(numV(&args[0]));
        if (k < 0) k += (int32_t)nargs;
        if (k >= 1) {
          uint32_t nret = (uint32_t)k < nargs ? (nargs - (uint32_t)k) : 0u;
          /* Copy from args + k to dst (dst <= args, non-overlapping forward!). */
          mjit_store_res(L, base, dst, nres1, &args[k], nret);
          return 1;
        }
      }
    }
    return 0;

  case FF_assert:
    if (nargs >= 1u && tvistruecond(&args[0])) {
      mjit_store_res(L, base, dst, nres1, args, nargs);
      return 1;
    }
    return 0;

  case FF_math_abs:
    if (nargs >= 1u && tvisnum(&args[0])) {
      setnumV(&res[0], fabs(numV(&args[0])));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_math_floor:
    if (nargs >= 1u && tvisnum(&args[0])) {
      setnumV(&res[0], floor(numV(&args[0])));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_math_ceil:
    if (nargs >= 1u && tvisnum(&args[0])) {
      setnumV(&res[0], ceil(numV(&args[0])));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_math_sqrt:
    if (nargs >= 1u && tvisnum(&args[0])) {
      setnumV(&res[0], sqrt(numV(&args[0])));
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_math_min:
  case FF_math_max:
    if (nargs >= 1u && tvisnum(&args[0])) {
      double m = numV(&args[0]);
      uint32_t i;
      int is_max = (fn->c.ffid == FF_math_max);
      for (i = 1u; i < nargs; i++) {
        double v;
        if (!tvisnum(&args[i])) return 0;
        v = numV(&args[i]);
        if (is_max ? (v > m) : (v < m)) m = v;
      }
      setnumV(&res[0], m);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  case FF_string_lower:
  case FF_string_upper:
    if (nargs >= 1u && tvisstr(&args[0])) {
      GCstr *s;
      L->base = base;
      L->top = curr_topL(L);
      setcframe_pc(cframe_raw(L->cframe), pc_next);
      s = (fn->c.ffid == FF_string_lower)
            ? lj_str_lower_fast(L, strV(&args[0]))
            : lj_str_upper_fast(L, strV(&args[0]));
      setstrV(L, &res[0], s);
      mjit_store_res(L, base, dst, nres1, res, 1u);
      return 1;
    }
    return 0;

  default:
    return 0;
  }
}

/* Non-Tier-1 Call Helper:
**   1. Coroutines -> OSR exit (100% yield/resume parity)
**   2. FF_table_insert (2-arg fast append!) + all 15+ hot FF_* fast paths
**   3. Direct-Bridge C++ leaf intrinsic (cached!)
**   4. Direct C function call for BOTH user C closures (&bc_cfunc_ext) AND
**      all 120+ stdlib LJLIB_CF functions (&bc_cfunc_int) — ZERO lj_vm_call!
**   5. Tier-1 compile trigger for warm Lua callees
**   6. Generic lj_vm_call for Tier-2 BC_JFUNCF / vararg Lua / pcall / __call.
** Returns NULL if OK, or target BCIns* PC for OSR exit. */
static const BCIns *mjit_h_call(lua_State *L, TValue *base, uint32_t ra_nres1,
                                uint32_t nargs1, const BCIns *pc_next,
                                SJMjitCallIC *ic)
{
  uint32_t ra = ra_nres1 & 0xffu;
  uint32_t nres1 = (ra_nres1 >> 8) & 0xffu;
  uint32_t nargs = nargs1 > 0 ? nargs1 - 1u : 0u;
  global_State *g = G(L);
  void *cf = cframe_raw(L->cframe);
  TValue *fn_tv = base + ra;
  TValue *new_base = base + ra + 2;

  if (cframe_canyield(L->cframe)) {
    L->base = base;
    L->top = curr_topL(L);
    return pc_next - 1;
  }

  if (LJ_LIKELY(tvisfunc(fn_tv))) {
    GCfunc *fn = funcV(fn_tv);
    const BCIns *fpc = mref(fn->c.pc, const BCIns);

    /* Fast Path 1: Non-Lua functions (FF_* fast paths, Direct-Bridge, C/LJLIB_CF). */
    if (!isluafunc(fn)) {
      if (LJ_UNLIKELY(L->sj_call_budget < 0)) {
        setframe_pc(new_base - 1, pc_next);
        L->base = new_base;
        L->top = new_base + nargs;
        setcframe_pc(cf, pc_next);
        sj_refill_call_budget(L);
        L->base = base;
        L->top = curr_topL(L);
      }
      /* Hot FF_* builtins (table.insert, pairs, ipairs, ipairs_aux, rawget/set,
      ** get/setmetatable, type, select, rawequal, assert, math.*) — zero C-frame! */
      if (fn->c.ffid != FF_C) {
        if (mjit_try_ff_fast(L, base, fn, new_base, nargs, base + ra, nres1, pc_next))
          return NULL;
      }

      /* Fast Path 2: Any C function (user C closure or stdlib LJLIB_CF like table.remove,
      ** string.find/format/gsub, table.concat, etc.) without lj_vm_call! */
      if (fpc == &g->bc_cfunc_int ||
          (fpc == &g->bc_cfunc_ext && bc_op(g->bc_cfunc_ext) == BC_FUNCC)) {
        int nres;
        ptrdiff_t base_ofs = (char *)base - (char *)tvref(L->stack);
        if (fpc == &g->bc_cfunc_ext && LJ_UNLIKELY(g->sj_direct_count > 0)) {
          if (mjit_try_direct_call(L, base, fn, new_base, nargs, base + ra, nres1, pc_next, ic))
            return g->sj_mjit_active ? NULL : pc_next;
          base = (TValue *)((char *)tvref(L->stack) + base_ofs);
          new_base = base + ra + 2;
          fn = funcV(base + ra);
        }
        setframe_pc(new_base - 1, pc_next);
        L->base = new_base;
        L->top = new_base + nargs;
        setcframe_pc(cf, pc_next);
        if (LJ_UNLIKELY(L->top + LUA_MINSTACK > tvref(L->maxstack))) {
          lj_state_growstack(L, LUA_MINSTACK);
          base = (TValue *)((char *)tvref(L->stack) + base_ofs);
          new_base = base + ra + 2;
          fn = funcV(base + ra);
        }
        setvmstate(g, C);
        nres = fn->c.f(L);
        setgcref(g->cur_L, obj2gco(L));
        setvmstate(g, INTERP);
        new_base = L->base;
        base = new_base - (ra + 2);
        {
          uint32_t nret = (nres > 0) ? (uint32_t)nres : 0u;
          mjit_store_res(L, base, base + ra, nres1, L->top - nret, nret);
          if (nres1 != 0) L->top = curr_topL(L);
        }
        return g->sj_mjit_active ? NULL : pc_next;
      }
    } else if (g->sj_mjit_active) {
      /* Warm Lua callee: compile to Tier-1 if not already compiled/promoted! */
      GCproto *cpt = funcproto(fn);
      if ((bc_op(*fpc) != BC_JFUNCF || (cpt->sj_mjit_flags & SJ_MJIT_F_BRIDGE_ME)) &&
          !cpt->sj_mjit_entry &&
          !(cpt->sj_mjit_flags & SJ_MJIT_F_NO_COMPILE)) {
        if (++cpt->sj_mjit_calls >= g->sj_mjit_hotfunc) {
          L->base = base;
          L->top = curr_topL(L);
          setcframe_pc(cf, pc_next);
          (void)lj_mjit_compile(L, cpt);
        }
      }
    }
  }

  /* Generic Path: Tier-2 BC_JFUNCF traces, vararg/uncompiled Lua, pcall/xpcall, __call. */
  L->base = base;
  L->top = new_base + nargs;
  setcframe_pc(cf, pc_next);
  if (nres1 == 0) {
    ptrdiff_t base_ofs = (char *)base - (char *)tvref(L->stack);
    lj_vm_call(L, new_base, 0);
    setvmstate(g, INTERP);
    base = (TValue *)((char *)tvref(L->stack) + base_ofs);
    {
      TValue *dst = base + ra;
      ptrdiff_t nret = L->top - dst;
      cframe_multres(cf) = (uint32_t)((nret > 0 ? nret : 0) + 1);
    }
    L->base = base;
    if (curr_topL(L) > L->top) L->top = curr_topL(L);
  } else {
    lj_vm_call(L, new_base, (int)nres1);
    setvmstate(g, INTERP);
    L->top = curr_topL(L);
  }
  return g->sj_mjit_active ? NULL : pc_next;
}

static const BCIns *mjit_h_iterc(lua_State *L, TValue *base, uint32_t ra_nres1,
                                 const BCIns *pc_next)
{
  uint32_t ra = ra_nres1 & 0xffu;
  copyTV(L, base + ra, base + ra - 3);
  copyTV(L, base + ra + 2, base + ra - 2);
  copyTV(L, base + ra + 3, base + ra - 1);
  return mjit_h_call(L, base, ra_nres1, 3u, pc_next, NULL);
}

/* ======================================================================== */
/* == Section 3: Compact x86-64 Machine-Code Emitter                      == */
/* ======================================================================== */

enum {
  X_RAX = 0, X_RCX = 1, X_RDX = 2, X_RBX = 3,
  X_RSP = 4, X_RBP = 5, X_RSI = 6, X_RDI = 7,
  X_R8  = 8, X_R9  = 9, X_R10 = 10, X_R11 = 11,
  X_R12 = 12, X_R13 = 13, X_R14 = 14, X_R15 = 15
};

enum {
  CC_O  = 0x0, CC_NO = 0x1,
  CC_B  = 0x2, CC_AE = 0x3,
  CC_E  = 0x4, CC_NE = 0x5,
  CC_BE = 0x6, CC_A  = 0x7,
  CC_S  = 0x8, CC_NS = 0x9,
  CC_P  = 0xa, CC_NP = 0xb,
  CC_L  = 0xc, CC_GE = 0xd,
  CC_LE = 0xe, CC_G  = 0xf
};

#define R_DISP		X_R14	/* GG->dispatch */
#define R_L		X_R15	/* lua_State *L */
#define R_BASE		X_RBX	/* TValue *BASE */
#define R_KBASE		X_RBP	/* pt->k */

#define R_ARG1		X_RDI
#define R_ARG2		X_RSI
#define R_ARG3		X_RDX
#define R_ARG4		X_RCX
#define R_ARG5		X_R8
#define R_ARG6		X_R9

#define OFS_L_BASE	((int32_t)offsetof(lua_State, base))
#define OFS_L_TOP	((int32_t)offsetof(lua_State, top))
#define OFS_L_MAXSTACK	((int32_t)offsetof(lua_State, maxstack))
#define OFS_L_STACK	((int32_t)offsetof(lua_State, stack))
#define OFS_L_OPENUV	((int32_t)offsetof(lua_State, openupval))
#define OFS_L_CFRAME	((int32_t)offsetof(lua_State, cframe))
#define OFS_L_SJTC	((int32_t)offsetof(lua_State, sj_tc))
#define OFS_L_SJTC_LEN	((int32_t)offsetof(lua_State, sj_tc_len))
#define OFS_L_SJTC_CAP	((int32_t)offsetof(lua_State, sj_tc_cap))
#define OFS_L_SJTC_TOP	((int32_t)offsetof(lua_State, sj_tc_top))
#define OFS_L_STACKSIZE	((int32_t)offsetof(lua_State, stacksize))
#define OFS_L_CALL_BUDGET ((int32_t)offsetof(lua_State, sj_call_budget))
LJ_STATIC_ASSERT(sizeof(SJTailCall) == 8 &&
                 offsetof(SJTailCall, frame_slot) == 0 &&
                 offsetof(SJTailCall, count) == 4);
LJ_STATIC_ASSERT(GG_DISP2HOT >= -128 && GG_DISP2HOT + (int32_t)HOTCOUNT_PCMASK <= 127);

#define OFS_FN_FFID	((int32_t)offsetof(GCfuncL, ffid))
#define OFS_FN_ENV	((int32_t)offsetof(GCfuncL, env))
#define OFS_FN_PC	((int32_t)offsetof(GCfuncL, pc))
#define OFS_FN_TNEWSLOT	((int32_t)offsetof(GCfuncL, sj_tnew_slot))
#define OFS_FN_TNEWPC	((int32_t)offsetof(GCfuncL, sj_tnew_pcoffs))
#define OFS_FN_UVPTR	((int32_t)offsetof(GCfuncL, uvptr))
#define OFS_CFN_NUPVALS	((int32_t)offsetof(GCfuncC, nupvalues))
#define OFS_CFN_F	((int32_t)offsetof(GCfuncC, f))
#define OFS_CFN_UPVALUE0 ((int32_t)offsetof(GCfuncC, upvalue[0]))

#define OFS_UD_LEN	((int32_t)offsetof(GCudata, len))
#define OFS_UD_MT	((int32_t)offsetof(GCudata, metatable))

#define OFS_UV_CLOSED	((int32_t)offsetof(GCupval, closed))
#define OFS_UV_V	((int32_t)offsetof(GCupval, v))

#define OFS_TAB_MARKED	((int32_t)offsetof(GCtab, marked))
#define OFS_TAB_NOMM	((int32_t)offsetof(GCtab, nomm))
#define OFS_TAB_SJFLAGS	((int32_t)offsetof(GCtab, sj_fb_voted))
#define OFS_TAB_FBSLOT	((int32_t)offsetof(GCtab, sj_fb_slot))
#define OFS_TAB_FBGEN	((int32_t)offsetof(GCtab, sj_fb_gen))
#define OFS_TAB_ARRAY	((int32_t)offsetof(GCtab, array))
#define OFS_TAB_MT	((int32_t)offsetof(GCtab, metatable))
#define OFS_TAB_NODE	((int32_t)offsetof(GCtab, node))
#define OFS_TAB_ASIZE	((int32_t)offsetof(GCtab, asize))
#define OFS_TAB_HMASK	((int32_t)offsetof(GCtab, hmask))
#define OFS_TAB_FREETOP_OFS ((int32_t)offsetof(GCtab, sj_freetop_ofs))
#define OFS_TAB_BLOOM	((int32_t)offsetof(GCtab, sj_str_bloom))

#define OFS_SHAPE_NKEYS	((int32_t)offsetof(SJShape, nkeys))
#define OFS_SHAPE_HMASK	((int32_t)offsetof(SJShape, hash_mask))
#define OFS_SHAPE_KEYS	((int32_t)offsetof(SJShape, keys))
#define OFS_SHAPE_SLOTHASH ((int32_t)offsetof(SJShape, slot_hash))
#define OFS_SHAPE_INLINE0 ((int32_t)offsetof(SJShape, inline_keys))

#define OFS_FB_TAG	((int32_t)offsetof(SJTNewFB, tag))
#define OFS_FB_TPL_ID	((int32_t)offsetof(SJTNewFB, tpl_id))
#define OFS_FB_HBITS	((int32_t)offsetof(SJTNewFB, hbits))
#define OFS_FB_AIDX	((int32_t)offsetof(SJTNewFB, asize_idx))
#define OFS_FB_GEN	((int32_t)offsetof(SJTNewFB, gen))
#define OFS_FB_TPL_ST	((int32_t)offsetof(SJTNewFB, tpl_state))
LJ_STATIC_ASSERT(sizeof(SJTNewFB) == 32);

#define OFS_GGETIC_ENV	((int32_t)offsetof(SJMjitGGetIC, env))
#define OFS_GGETIC_NODE	((int32_t)offsetof(SJMjitGGetIC, node_base))
#define OFS_GGETIC_HMASK ((int32_t)offsetof(SJMjitGGetIC, hmask))
#define OFS_GGETIC_OFS	((int32_t)offsetof(SJMjitGGetIC, node_ofs))

#define OFS_TIC_HMASK	((int32_t)offsetof(SJMjitIC, hmask))
#define OFS_TIC_OFS	((int32_t)offsetof(SJMjitIC, node_ofs))
#define OFS_TIC_MT	((int32_t)offsetof(SJMjitIC, mt))
#define OFS_TIC_MT_HMASK ((int32_t)offsetof(SJMjitIC, mt_hmask))
#define OFS_TIC_MT_OFS	((int32_t)offsetof(SJMjitIC, mt_node_ofs))

#define OFS_CIC_CFUNC	((int32_t)offsetof(SJMjitCallIC, cfunc))
#define OFS_CIC_NATFN	((int32_t)offsetof(SJMjitCallIC, native_fn))
#define OFS_CIC_STRHASH	((int32_t)offsetof(SJMjitCallIC, str_hash_fn))
#define OFS_CIC_EXPMT	((int32_t)offsetof(SJMjitCallIC, exp_mt))
#define OFS_CIC_EXPTAG	((int32_t)offsetof(SJMjitCallIC, expected_tag))
#define OFS_CIC_UV0TV	((int32_t)offsetof(SJMjitCallIC, expected_uv0_tv))
#define OFS_CIC_EPOCH	((int32_t)offsetof(SJMjitCallIC, epoch))
#define OFS_CIC_DCNT	((int32_t)offsetof(SJMjitCallIC, direct_count))
#define OFS_CIC_MINUDLEN ((int32_t)offsetof(SJMjitCallIC, min_ud_len))
#define OFS_CIC_TAGOFS	((int32_t)offsetof(SJMjitCallIC, tag_ofs))
#define OFS_CIC_THISOFS	((int32_t)offsetof(SJMjitCallIC, this_ofs))
#define OFS_CIC_ARGSIG	((int32_t)offsetof(SJMjitCallIC, arg_sig))
#define OFS_CIC_RETKIND	((int32_t)offsetof(SJMjitCallIC, ret_kind))
#define OFS_CIC_MINARGS	((int32_t)offsetof(SJMjitCallIC, min_lua_args))
#define OFS_CIC_MAXARGS	((int32_t)offsetof(SJMjitCallIC, max_lua_args))

#define OFS_NODE_VAL	((int32_t)offsetof(Node, val))
#define OFS_NODE_KEY	((int32_t)offsetof(Node, key))
#define OFS_NODE_NEXT	((int32_t)offsetof(Node, next))
LJ_STATIC_ASSERT(sizeof(Node) == 24);

#define OFS_STR_SID	((int32_t)offsetof(GCstr, sid))
#define OFS_STR_LEN	((int32_t)offsetof(GCstr, len))
#define OFS_STR_HASHALG	((int32_t)offsetof(GCstr, hashalg))
#define OFS_GCH_NEXTGC	((int32_t)offsetof(GChead, nextgc))
#define OFS_GCH_MARKED	((int32_t)offsetof(GChead, marked))
#define OFS_PT_FLAGS	((int32_t)offsetof(GCproto, flags))
#define OFS_PT_SIZEUV	((int32_t)offsetof(GCproto, sizeuv))
#define OFS_PT_UV	((int32_t)offsetof(GCproto, uv))
#define OFS_UV_IMMUTABLE ((int32_t)offsetof(GCupval, immutable))
#define OFS_UV_DHASH	((int32_t)offsetof(GCupval, dhash))
#define OFS_UV_PREV	((int32_t)offsetof(GCupval, prev))
#define OFS_UV_NEXT	((int32_t)offsetof(GCupval, next))
#define OFS_UV_TV	((int32_t)offsetof(GCupval, tv))
#define OFS_DISP_UVHEAD \
  (GG_DISP2G + (int32_t)offsetof(global_State, uvhead))
LJ_STATIC_ASSERT(sizeof(GCupval) == 48);
LJ_STATIC_ASSERT(offsetof(GCupval, immutable) == offsetof(GChead, marked) + 3);
#define OFS_DISP_GC_ROOT \
  (GG_DISP2G + (int32_t)offsetof(global_State, gc.root))
#define OFS_DISP_GC_WHITE \
  (GG_DISP2G + (int32_t)offsetof(global_State, gc.currentwhite))
#define OFS_DISP_YOUNG_OBJS \
  (GG_DISP2G + (int32_t)offsetof(global_State, gcgen.young_objs))
#define OFS_DISP_PROF_ALLOC \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prof_alloc_on))
#ifdef SJ_USE_SLAB
#define OFS_DISP_SLAB_BINS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_slab.bins))
#define OFS_SBIN_FREECNT ((int32_t)offsetof(SJSlabBin, free_cnt))
#define OFS_SBIN_BUMP	 ((int32_t)offsetof(SJSlabBin, bump))
#define OFS_SBIN_BUMPEND ((int32_t)offsetof(SJSlabBin, bump_end))
LJ_STATIC_ASSERT(sizeof(SJSlabBin) == 32);
#endif

#define OFS_PC2PT_NUMPARAMS ((int32_t)offsetof(GCproto, numparams) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_SJFLAGS ((int32_t)offsetof(GCproto, sj_flags) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_FLAGS	((int32_t)offsetof(GCproto, flags) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_FSZ	((int32_t)offsetof(GCproto, framesize) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_ENTRY	((int32_t)offsetof(GCproto, sj_mjit_entry) - (int32_t)sizeof(GCproto))
#define OFS_PC2PT_MFLAGS ((int32_t)offsetof(GCproto, sj_mjit_flags) - (int32_t)sizeof(GCproto))

#define OFS_DISP_ACTIVE	(GG_DISP2G + (int32_t)offsetof(global_State, sj_mjit_active))
#define OFS_DISP_BC_CFUNC_INT \
  (GG_DISP2G + (int32_t)offsetof(global_State, bc_cfunc_int))
#define OFS_DISP_BC_CFUNC_EXT \
  (GG_DISP2G + (int32_t)offsetof(global_State, bc_cfunc_ext))
#define OFS_DISP_CUR_L \
  (GG_DISP2G + (int32_t)offsetof(global_State, cur_L))
#define OFS_DISP_VMSTATE \
  (GG_DISP2G + (int32_t)offsetof(global_State, vmstate))
#define OFS_DISP_DIRECT_CNT \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_direct_count))
#define OFS_DISP_GC_EPOCH \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_mjit_gc_epoch))
#define OFS_DISP_HOT	GG_DISP2HOT
#define OFS_DISP_HOOKMASK \
  (GG_DISP2G + (int32_t)offsetof(global_State, hookmask))
#define OFS_DISP_REGISTRY \
  (GG_DISP2G + (int32_t)offsetof(global_State, registrytv))
#define OFS_DISP_MM_METATABLE \
  (GG_DISP2G + (int32_t)offsetof(global_State, gcroot[GCROOT_MMNAME + MM_metatable]))
#define OFS_DISP_MM_CALL \
  (GG_DISP2G + (int32_t)offsetof(global_State, gcroot[GCROOT_MMNAME + MM_call]))
#define OFS_DISP_MM_MODE \
  (GG_DISP2G + (int32_t)offsetof(global_State, gcroot[GCROOT_MMNAME + MM_mode]))
#define OFS_DISP_TNEW_PRESIZE \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tnew_presize))
#define OFS_DISP_TNEW_TPL_DIS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tnew_tpl_disabled))
#define OFS_DISP_TNEW_FB \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tnew_fb))
#define OFS_DISP_TPL_POOL \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tpl_pool))
#define OFS_DISP_TPL_CLOCK \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_tpl_clock))
#define OFS_DISP_PROP_OK \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_builtins_ok))
#define OFS_DISP_MT2_EPOCH \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_mt2_index_epoch))
#define OFS_DISP_G_STD_ENV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_g_std_env))
#define OFS_DISP_G_STD_EPOCH \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_g_std_epoch))
#define OFS_DISP_PROP_PKEY \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_pkey))
#define OFS_DISP_PROP_SRG \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_s_rg))
#define OFS_DISP_PROP_SRS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_s_rs))
#define OFS_DISP_PROP_SGM \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_s_gm))
#define OFS_DISP_PROP_ENV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_env))
#define OFS_DISP_PROP_ENVNODE \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_env_node))
#define OFS_DISP_PROP_ENVHMASK \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_env_hmask))
#define OFS_DISP_PROP_RGOFS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_rawget_ofs))
#define OFS_DISP_PROP_RSOFS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_rawset_ofs))
#define OFS_DISP_PROP_GMOFS \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_getmt_ofs))
#define OFS_DISP_PROP_RGTV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_rawget_tv))
#define OFS_DISP_PROP_RSTV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_rawset_tv))
#define OFS_DISP_PROP_GMTV \
  (GG_DISP2G + (int32_t)offsetof(global_State, sj_prop_getmt_tv))
#define OFS_DISP_GC_TOTAL \
  (GG_DISP2G + (int32_t)offsetof(global_State, gc.total))
#define OFS_DISP_GC_THRESH \
  (GG_DISP2G + (int32_t)offsetof(global_State, gc.threshold))

typedef struct MjitFixup {
  uint32_t patch_pos;
  uint32_t target_bc;
} MjitFixup;

typedef struct MjitStubFixup {
  uint32_t patch_pos;
  uint8_t stub_id;
} MjitStubFixup;

typedef struct MjitColdJmp {
  uint32_t patch_pos;
  uint32_t target_off;
} MjitColdJmp;

typedef struct MjitCtx {
  lua_State *L;
  GCproto *pt;
  const BCIns *bc;
  uint32_t sizebc;
  uint8_t *buf;
  size_t len;
  size_t cap;
  int oom;
  int32_t *bc_off;
  uint8_t *is_target;
  MjitFixup *fixups;
  uint32_t nfixups;
  uint32_t capfixups;
  MjitStubFixup *sfixups;
  uint32_t nsfixups;
  uint32_t capsfixups;
  /* Per-function cold tail section (appended after hot bytecode stream). */
  uint8_t *cold_buf;
  size_t cold_len;
  size_t cold_cap;
  MjitStubFixup *cold_sfixups;
  uint32_t ncold_sfixups;
  uint32_t capcold_sfixups;
  MjitColdJmp *h2c_fixups;
  uint32_t nh2c;
  uint32_t caph2c;
  MjitColdJmp *c2h_fixups;
  uint32_t nc2h;
  uint32_t capc2h;
  int use_cold;		/* Outline rel32 slow paths to cold_buf only for looping protos. */
#if LJ_ABI_WIN
  int in_stubs;		/* 1 while emitting shared arena stubs (direct rel32 to STUB_WIN64_CCALL). */
  uint32_t win64_ccall_off;
#endif
  int rax_slot;		/* Basic-block slot carry: slot currently live in X_RAX (-1 = none). */
  SJMjitGGetIC *gget_ics;
  uint32_t gget_ic_next;
  SJMjitCallIC *call_ics;
  uint32_t call_ic_next;
  SJMjitIC *tab_ics;
  uint32_t tab_ic_next;
} MjitCtx;

static void m_grow(MjitCtx *c, size_t need)
{
  size_t ncap = c->cap ? c->cap * 2u : 2048u;
  uint8_t *nb;
  while (ncap < c->len + need) ncap *= 2u;
  nb = (uint8_t *)realloc(c->buf, ncap);
  if (!nb) { c->oom = 1; return; }
  c->buf = nb;
  c->cap = ncap;
}

static LJ_AINLINE void m_u8(MjitCtx *c, uint8_t b)
{
  if (LJ_UNLIKELY(c->len + 1 > c->cap)) { m_grow(c, 1); if (c->oom) return; }
  c->buf[c->len++] = b;
}

static LJ_AINLINE void m_u16(MjitCtx *c, uint16_t v)
{
  if (LJ_UNLIKELY(c->len + 2 > c->cap)) { m_grow(c, 2); if (c->oom) return; }
  memcpy(c->buf + c->len, &v, 2);
  c->len += 2;
}

static LJ_AINLINE void m_u32(MjitCtx *c, uint32_t v)
{
  if (LJ_UNLIKELY(c->len + 4 > c->cap)) { m_grow(c, 4); if (c->oom) return; }
  memcpy(c->buf + c->len, &v, 4);
  c->len += 4;
}

static LJ_AINLINE void m_u64(MjitCtx *c, uint64_t v)
{
  if (LJ_UNLIKELY(c->len + 8 > c->cap)) { m_grow(c, 8); if (c->oom) return; }
  memcpy(c->buf + c->len, &v, 8);
  c->len += 8;
}

static LJ_AINLINE void m_rex(MjitCtx *c, int w, int r, int x, int b)
{
  uint8_t rex = (uint8_t)(0x40u | ((w ? 1u : 0u) << 3) |
                          (((r >> 3) & 1u) << 2) |
                          (((x >> 3) & 1u) << 1) |
                          ((b >> 3) & 1u));
  if (rex != 0x40u) m_u8(c, rex);
}

static void m_modrm_disp(MjitCtx *c, int reg, int base, int32_t disp)
{
  int r = reg & 7;
  int b = base & 7;
  if (disp == 0 && b != 5) {
    m_u8(c, (uint8_t)((0 << 6) | (r << 3) | b));
    if (b == 4) m_u8(c, 0x24);
  } else if (disp >= -128 && disp <= 127) {
    m_u8(c, (uint8_t)((1 << 6) | (r << 3) | b));
    if (b == 4) m_u8(c, 0x24);
    m_u8(c, (uint8_t)(int8_t)disp);
  } else {
    m_u8(c, (uint8_t)((2 << 6) | (r << 3) | b));
    if (b == 4) m_u8(c, 0x24);
    m_u32(c, (uint32_t)disp);
  }
}

static void m_modrm_sib(MjitCtx *c, int reg, int base, int idx, int scale, int32_t disp)
{
  int r = reg & 7;
  int b = base & 7;
  int x = idx & 7;
  uint8_t sib = (uint8_t)((scale << 6) | (x << 3) | b);
  if (disp == 0 && b != 5) {
    m_u8(c, (uint8_t)((0 << 6) | (r << 3) | 4));
    m_u8(c, sib);
  } else if (disp >= -128 && disp <= 127) {
    m_u8(c, (uint8_t)((1 << 6) | (r << 3) | 4));
    m_u8(c, sib);
    m_u8(c, (uint8_t)(int8_t)disp);
  } else {
    m_u8(c, (uint8_t)((2 << 6) | (r << 3) | 4));
    m_u8(c, sib);
    m_u32(c, (uint32_t)disp);
  }
}

static LJ_AINLINE void m_modrm_rr(MjitCtx *c, int reg, int rm)
{
  m_u8(c, (uint8_t)(0xc0u | ((reg & 7) << 3) | (rm & 7)));
}

static void e_push(MjitCtx *c, int r) { if (r >= 8) m_u8(c, 0x41); m_u8(c, (uint8_t)(0x50 + (r & 7))); }
static void e_pop(MjitCtx *c, int r)  { if (r >= 8) m_u8(c, 0x41); m_u8(c, (uint8_t)(0x58 + (r & 7))); }
static void e_ret(MjitCtx *c)         { m_u8(c, 0xc3); }

static void e_mov_rr(MjitCtx *c, int dst, int src)
{
  if (dst == src) return;
  m_rex(c, 1, src, 0, dst); m_u8(c, 0x89); m_modrm_rr(c, src, dst);
}

static void e_mov32_rr(MjitCtx *c, int dst, int src)
{
  m_rex(c, 0, src, 0, dst); m_u8(c, 0x89); m_modrm_rr(c, src, dst);
}

static void e_mov_ri32(MjitCtx *c, int dst, uint32_t imm)
{
  if (imm == 0) {
    m_rex(c, 0, dst, 0, dst); m_u8(c, 0x31); m_modrm_rr(c, dst, dst);
  } else {
    m_rex(c, 0, 0, 0, dst); m_u8(c, (uint8_t)(0xb8 + (dst & 7))); m_u32(c, imm);
  }
}

static void e_mov_ri64(MjitCtx *c, int dst, uint64_t imm)
{
  if (imm == 0) {
    e_mov_ri32(c, dst, 0);
  } else if (imm <= 0x7fffffffULL) {
    e_mov_ri32(c, dst, (uint32_t)imm);
  } else if ((int64_t)imm >= -0x80000000LL && (int64_t)imm < 0) {
    m_rex(c, 1, 0, 0, dst); m_u8(c, 0xc7); m_modrm_rr(c, 0, dst); m_u32(c, (uint32_t)(int32_t)(int64_t)imm);
  } else {
    m_rex(c, 1, 0, 0, dst); m_u8(c, (uint8_t)(0xb8 + (dst & 7))); m_u64(c, imm);
  }
}

static void e_mov_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 1, dst, 0, base); m_u8(c, 0x8b); m_modrm_disp(c, dst, base, disp);
}

static void e_not32_r(MjitCtx *c, int r)
{
  m_rex(c, 0, 0, 0, r); m_u8(c, 0xf7); m_modrm_rr(c, 2, r);
}

static void e_cmp64_mi32_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int32_t imm)
{
  m_rex(c, 1, 0, idx, base); m_u8(c, 0x81); m_modrm_sib(c, 7, base, idx, scale, disp);
  m_u32(c, (uint32_t)imm);
}

static void e_mov_rm_sib(MjitCtx *c, int dst, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 1, dst, idx, base); m_u8(c, 0x8b); m_modrm_sib(c, dst, base, idx, scale, disp);
}

static void e_mov32_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 0, dst, 0, base); m_u8(c, 0x8b); m_modrm_disp(c, dst, base, disp);
}

static void e_mov32_rm_sib(MjitCtx *c, int dst, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 0, dst, idx, base); m_u8(c, 0x8b); m_modrm_sib(c, dst, base, idx, scale, disp);
}

static void e_movzx8_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 0, dst, 0, base); m_u8(c, 0x0f); m_u8(c, 0xb6); m_modrm_disp(c, dst, base, disp);
}

static void e_movzx8_rm_sib(MjitCtx *c, int dst, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 0, dst, idx, base); m_u8(c, 0x0f); m_u8(c, 0xb6); m_modrm_sib(c, dst, base, idx, scale, disp);
}

static void e_movzx16_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 0, dst, 0, base); m_u8(c, 0x0f); m_u8(c, 0xb7); m_modrm_disp(c, dst, base, disp);
}

static void e_prefetch_t0(MjitCtx *c, int base)
{
  /* prefetcht0 [base] (0F 18 /1); never faults on NULL. */
  m_rex(c, 0, 0, 0, base);
  m_u8(c, 0x0f); m_u8(c, 0x18);
  m_modrm_disp(c, 1, base, 0);
}

static void e_mov_mr(MjitCtx *c, int base, int32_t disp, int src)
{
  m_rex(c, 1, src, 0, base); m_u8(c, 0x89); m_modrm_disp(c, src, base, disp);
}

static void e_mov_mr_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int src)
{
  m_rex(c, 1, src, idx, base); m_u8(c, 0x89); m_modrm_sib(c, src, base, idx, scale, disp);
}

static void e_mov32_mr(MjitCtx *c, int base, int32_t disp, int src)
{
  m_rex(c, 0, src, 0, base); m_u8(c, 0x89); m_modrm_disp(c, src, base, disp);
}

static void e_mov32_mr_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int src)
{
  m_rex(c, 0, src, idx, base); m_u8(c, 0x89); m_modrm_sib(c, src, base, idx, scale, disp);
}

static void e_mov64_mi32(MjitCtx *c, int base, int32_t disp, int32_t imm)
{
  m_rex(c, 1, 0, 0, base); m_u8(c, 0xc7); m_modrm_disp(c, 0, base, disp); m_u32(c, (uint32_t)imm);
}

static void e_mov32_mi(MjitCtx *c, int base, int32_t disp, uint32_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0xc7); m_modrm_disp(c, 0, base, disp); m_u32(c, imm);
}

static void e_mov32_mi_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, uint32_t imm)
{
  m_rex(c, 0, 0, idx, base); m_u8(c, 0xc7); m_modrm_sib(c, 0, base, idx, scale, disp); m_u32(c, imm);
}

static void e_add32_mi_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int8_t imm)
{
  m_rex(c, 0, 0, idx, base); m_u8(c, 0x83); m_modrm_sib(c, 0, base, idx, scale, disp); m_u8(c, (uint8_t)imm);
}

static void e_mov64_mi32_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, int32_t imm)
{
  m_rex(c, 1, 0, idx, base); m_u8(c, 0xc7); m_modrm_sib(c, 0, base, idx, scale, disp); m_u32(c, (uint32_t)imm);
}

static void e_mov8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0xc6); m_modrm_disp(c, 0, base, disp); m_u8(c, imm);
}

static void e_mov8_mr(MjitCtx *c, int base, int32_t disp, int src)
{
  if (src >= 4 || base >= 8) m_rex(c, 0, src, 0, base);
  m_u8(c, 0x88); m_modrm_disp(c, src, base, disp);
}

static void e_or8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0x80); m_modrm_disp(c, 1, base, disp); m_u8(c, imm);
}

static void e_and8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0x80); m_modrm_disp(c, 4, base, disp); m_u8(c, imm);
}

static void e_lea(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 1, dst, 0, base); m_u8(c, 0x8d); m_modrm_disp(c, dst, base, disp);
}

static void e_lea_sib(MjitCtx *c, int dst, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 1, dst, idx, base); m_u8(c, 0x8d); m_modrm_sib(c, dst, base, idx, scale, disp);
}

static void e_alu64_ri(MjitCtx *c, int ext, int dst, int32_t imm)
{
  m_rex(c, 1, 0, 0, dst);
  if (imm >= -128 && imm <= 127) {
    m_u8(c, 0x83); m_modrm_rr(c, ext, dst); m_u8(c, (uint8_t)(int8_t)imm);
  } else {
    m_u8(c, 0x81); m_modrm_rr(c, ext, dst); m_u32(c, (uint32_t)imm);
  }
}

static void e_alu32_ri(MjitCtx *c, int ext, int dst, int32_t imm)
{
  m_rex(c, 0, 0, 0, dst);
  if (imm >= -128 && imm <= 127) {
    m_u8(c, 0x83); m_modrm_rr(c, ext, dst); m_u8(c, (uint8_t)(int8_t)imm);
  } else {
    m_u8(c, 0x81); m_modrm_rr(c, ext, dst); m_u32(c, (uint32_t)imm);
  }
}

static void e_add_ri(MjitCtx *c, int r, int32_t imm)   { if (imm) e_alu64_ri(c, 0, r, imm); }
static void e_sub_ri(MjitCtx *c, int r, int32_t imm)   { if (imm) e_alu64_ri(c, 5, r, imm); }
static void e_cmp_ri(MjitCtx *c, int r, int32_t imm)   { e_alu64_ri(c, 7, r, imm); }
static void e_add32_ri(MjitCtx *c, int r, int32_t imm) { if (imm) e_alu32_ri(c, 0, r, imm); }
static void e_sub32_ri(MjitCtx *c, int r, int32_t imm) { if (imm) e_alu32_ri(c, 5, r, imm); }
static void e_cmp32_ri(MjitCtx *c, int r, int32_t imm) { e_alu32_ri(c, 7, r, imm); }
static void e_and32_ri(MjitCtx *c, int r, uint32_t imm)
{
  m_rex(c, 0, 0, 0, r); m_u8(c, 0x81); m_modrm_rr(c, 4, r); m_u32(c, imm);
}

static void e_mul3_reg(MjitCtx *c, int r)
{
  m_rex(c, 1, r, r, r); m_u8(c, 0x8d); m_modrm_sib(c, r, r, r, 1, 0);
}

static void e_add_rr(MjitCtx *c, int dst, int src)   { m_rex(c, 1, src, 0, dst); m_u8(c, 0x01); m_modrm_rr(c, src, dst); }
static void e_sub_rr(MjitCtx *c, int dst, int src)   { m_rex(c, 1, src, 0, dst); m_u8(c, 0x29); m_modrm_rr(c, src, dst); }
static void e_add32_rr(MjitCtx *c, int dst, int src) { m_rex(c, 0, src, 0, dst); m_u8(c, 0x01); m_modrm_rr(c, src, dst); }
static void e_sub32_rr(MjitCtx *c, int dst, int src) { m_rex(c, 0, src, 0, dst); m_u8(c, 0x29); m_modrm_rr(c, src, dst); }
static void e_and32_rr(MjitCtx *c, int dst, int src) { m_rex(c, 0, src, 0, dst); m_u8(c, 0x21); m_modrm_rr(c, src, dst); }
static void e_or_rr(MjitCtx *c, int dst, int src)    { m_rex(c, 1, src, 0, dst); m_u8(c, 0x09); m_modrm_rr(c, src, dst); }
static void e_or32_rr(MjitCtx *c, int dst, int src)  { m_rex(c, 0, src, 0, dst); m_u8(c, 0x09); m_modrm_rr(c, src, dst); }
static void e_cmp_rr(MjitCtx *c, int r1, int r2)     { m_rex(c, 1, r2, 0, r1); m_u8(c, 0x39); m_modrm_rr(c, r2, r1); }
static void e_cmp32_rr(MjitCtx *c, int r1, int r2)   { m_rex(c, 0, r2, 0, r1); m_u8(c, 0x39); m_modrm_rr(c, r2, r1); }
static void e_test_rr(MjitCtx *c, int r1, int r2)    { m_rex(c, 1, r2, 0, r1); m_u8(c, 0x85); m_modrm_rr(c, r2, r1); }
static void e_test32_rr(MjitCtx *c, int r1, int r2)  { m_rex(c, 0, r2, 0, r1); m_u8(c, 0x85); m_modrm_rr(c, r2, r1); }
static void e_xor_rr(MjitCtx *c, int dst, int src)   { m_rex(c, 1, src, 0, dst); m_u8(c, 0x31); m_modrm_rr(c, src, dst); }
static void e_xor32_rr(MjitCtx *c, int dst, int src) { m_rex(c, 0, src, 0, dst); m_u8(c, 0x31); m_modrm_rr(c, src, dst); }
static void e_rol32_ri(MjitCtx *c, int r, uint8_t imm) { m_rex(c, 0, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 0, r); m_u8(c, imm); }

/* Register-register 32-bit BT/BTS: bit_reg is masked mod 32 cleanly! */
static void e_bt32_rr(MjitCtx *c, int val_reg, int bit_reg)
{
  m_rex(c, 0, bit_reg, 0, val_reg); m_u8(c, 0x0f); m_u8(c, 0xa3); m_modrm_rr(c, bit_reg, val_reg);
}

static void e_bts32_rr(MjitCtx *c, int val_reg, int bit_reg)
{
  m_rex(c, 0, bit_reg, 0, val_reg); m_u8(c, 0x0f); m_u8(c, 0xab); m_modrm_rr(c, bit_reg, val_reg);
}

static void e_add_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 1, dst, 0, base); m_u8(c, 0x03); m_modrm_disp(c, dst, base, disp);
}

static void e_sub_rm(MjitCtx *c, int dst, int base, int32_t disp)
{
  m_rex(c, 1, dst, 0, base); m_u8(c, 0x2b); m_modrm_disp(c, dst, base, disp);
}

static void e_cmp_rm(MjitCtx *c, int reg, int base, int32_t disp)
{
  m_rex(c, 1, reg, 0, base); m_u8(c, 0x3b); m_modrm_disp(c, reg, base, disp);
}

static void e_cmp_rm_sib(MjitCtx *c, int reg, int base, int idx, int scale, int32_t disp)
{
  m_rex(c, 1, reg, idx, base); m_u8(c, 0x3b); m_modrm_sib(c, reg, base, idx, scale, disp);
}

static void e_cmp32_rm(MjitCtx *c, int reg, int base, int32_t disp)
{
  m_rex(c, 0, reg, 0, base); m_u8(c, 0x3b); m_modrm_disp(c, reg, base, disp);
}

static void e_cmp64_mi32(MjitCtx *c, int base, int32_t disp, int32_t imm)
{
  m_rex(c, 1, 0, 0, base);
  if (imm >= -128 && imm <= 127) {
    m_u8(c, 0x83); m_modrm_disp(c, 7, base, disp); m_u8(c, (uint8_t)(int8_t)imm);
  } else {
    m_u8(c, 0x81); m_modrm_disp(c, 7, base, disp); m_u32(c, (uint32_t)imm);
  }
}

static void e_cmp32_mi(MjitCtx *c, int base, int32_t disp, int32_t imm)
{
  m_rex(c, 0, 0, 0, base);
  if (imm >= -128 && imm <= 127) {
    m_u8(c, 0x83); m_modrm_disp(c, 7, base, disp); m_u8(c, (uint8_t)(int8_t)imm);
  } else {
    m_u8(c, 0x81); m_modrm_disp(c, 7, base, disp); m_u32(c, (uint32_t)imm);
  }
}

static void e_cmp16_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_u8(c, 0x66); m_rex(c, 0, 0, 0, base); m_u8(c, 0x83);
  m_modrm_disp(c, 7, base, disp); m_u8(c, imm);
}

static void e_sub16_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_u8(c, 0x66); m_rex(c, 0, 0, 0, base); m_u8(c, 0x83);
  m_modrm_disp(c, 5, base, disp); m_u8(c, imm);
}

static void e_sub32_mi(MjitCtx *c, int base, int32_t disp, int8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0x83);
  m_modrm_disp(c, 5, base, disp); m_u8(c, (uint8_t)imm);
}

static void e_test32_mi(MjitCtx *c, int base, int32_t disp, int32_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0xf7);
  m_modrm_disp(c, 0, base, disp); m_u32(c, (uint32_t)imm);
}

static void e_mov16_mi_sib(MjitCtx *c, int base, int idx, int scale, int32_t disp, uint16_t imm)
{
  m_u8(c, 0x66); m_rex(c, 0, 0, idx, base); m_u8(c, 0xc7);
  m_modrm_sib(c, 0, base, idx, scale, disp); m_u16(c, imm);
}

static void e_cmp8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0x80); m_modrm_disp(c, 7, base, disp); m_u8(c, imm);
}

static void e_test8_mi(MjitCtx *c, int base, int32_t disp, uint8_t imm)
{
  m_rex(c, 0, 0, 0, base); m_u8(c, 0xf6); m_modrm_disp(c, 0, base, disp); m_u8(c, imm);
}

static void e_shl_ri(MjitCtx *c, int r, uint8_t cnt)   { m_rex(c, 1, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 4, r); m_u8(c, cnt); }
static void e_shr_ri(MjitCtx *c, int r, uint8_t cnt)   { m_rex(c, 1, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 5, r); m_u8(c, cnt); }
static void e_sar_ri(MjitCtx *c, int r, uint8_t cnt)   { m_rex(c, 1, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 7, r); m_u8(c, cnt); }
static void e_shr32_ri(MjitCtx *c, int r, uint8_t cnt) { m_rex(c, 0, 0, 0, r); m_u8(c, 0xc1); m_modrm_rr(c, 5, r); m_u8(c, cnt); }

static void e_cleartp(MjitCtx *c, int r) { e_shl_ri(c, r, 17); e_shr_ri(c, r, 17); }

/* Use short branches in bounded straight-line sequences. If an emitter
** grows past the limit, reject the method instead of truncating a jump. */
static uint32_t e_branch8(MjitCtx *c, int cc)
{
  m_u8(c, (uint8_t)(cc < 0 ? 0xeb : 0x70 + cc));
  m_u8(c, 0);
  return (uint32_t)c->len;
}

static void e_patch8_here(MjitCtx *c, uint32_t pos)
{
  if (c->len - pos > 127u) c->oom = 1;
  if (!c->oom) c->buf[pos-1] = (uint8_t)(c->len-pos);
}

static uint32_t e_jmp_rel32(MjitCtx *c)
{
  m_u8(c, 0xe9);
  { uint32_t pos = (uint32_t)c->len; m_u32(c, 0); return pos; }
}

static uint32_t e_jcc_rel32(MjitCtx *c, int cc)
{
  m_u8(c, 0x0f); m_u8(c, (uint8_t)(0x80 + cc));
  { uint32_t pos = (uint32_t)c->len; m_u32(c, 0); return pos; }
}

static void e_patch_rel32(MjitCtx *c, uint32_t pos, uint32_t target)
{
  int32_t rel = (int32_t)target - (int32_t)(pos + 4u);
  if (!c->oom) memcpy(c->buf + pos, &rel, 4);
}

static void e_patch_here(MjitCtx *c, uint32_t pos)
{
  e_patch_rel32(c, pos, (uint32_t)c->len);
}

static void e_call_reg(MjitCtx *c, int r) { m_rex(c, 0, 0, 0, r); m_u8(c, 0xff); m_modrm_rr(c, 2, r); }
static void e_jmp_reg(MjitCtx *c, int r)  { m_rex(c, 0, 0, 0, r); m_u8(c, 0xff); m_modrm_rr(c, 4, r); }

static void e_call_stub(MjitCtx *c, uint8_t stub_id);

/* Unified C-helper call boundary:
** - POSIX SysV: direct `call rax` (R_ARG1..R_ARG6 already in rdi..r9).
** - Win64: 5B `call rel32` to shared per-arena STUB_WIN64_CCALL, which adapts
**   R_ARG1..R_ARG6 -> Win64 rcx/rdx/r8/r9/[rsp+32]/[rsp+40] with 32B shadow space,
**   16B stack alignment, and full Win64 SEH RUNTIME_FUNCTION unwind metadata. */
static void e_call_c_rax(MjitCtx *c)
{
#if LJ_ABI_WIN
  if (c->in_stubs) {
    int32_t rel;
    m_u8(c, 0xe8);
    rel = (int32_t)c->win64_ccall_off - (int32_t)(c->len + 4u);
    m_u32(c, (uint32_t)rel);
  } else {
    e_call_stub(c, STUB_WIN64_CCALL);
  }
#else
  e_call_reg(c, X_RAX);
#endif
}

static void e_call_c(MjitCtx *c, const void *fn)
{
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)fn);
  e_call_c_rax(c);
}

#if defined(SJ_USE_SLAB) && LJ_HASJIT
/* Call vm_x64.dasc slab fast allocators (non-throwing, preserve rbp/rdi/rsi/r14/r15).
** On Win64, vm_x64.dasc expects DISPATCH in rbx whereas MJIT holds R_DISP in r14
** and R_BASE in rbx; save R_BASE in callee-saved R_KBASE (already pushed by stub). */
static void e_call_vm_slab(MjitCtx *c, const void *fn)
{
#if LJ_ABI_WIN
  e_mov_rr(c, R_KBASE, R_BASE);
  e_mov_rr(c, X_RBX, R_DISP);
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)fn);
  e_call_reg(c, X_RAX);
  e_mov_rr(c, R_BASE, R_KBASE);
#else
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)fn);
  e_call_reg(c, X_RAX);
#endif
}
#endif

static void e_movsd_xm(MjitCtx *c, int xmm, int base, int32_t disp)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, xmm, 0, base); m_u8(c, 0x0f); m_u8(c, 0x10);
  m_modrm_disp(c, xmm, base, disp);
}

static void e_movsd_mx(MjitCtx *c, int base, int32_t disp, int xmm)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, xmm, 0, base); m_u8(c, 0x0f); m_u8(c, 0x11);
  m_modrm_disp(c, xmm, base, disp);
}

static void e_sd_op_xm(MjitCtx *c, uint8_t op, int xmm, int base, int32_t disp)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, xmm, 0, base); m_u8(c, 0x0f); m_u8(c, op);
  m_modrm_disp(c, xmm, base, disp);
}

static void e_ucomisd_xm(MjitCtx *c, int xmm, int base, int32_t disp)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0x66); m_rex(c, 0, xmm, 0, base); m_u8(c, 0x0f); m_u8(c, 0x2e);
  m_modrm_disp(c, xmm, base, disp);
}

static void e_ucomisd_xx(MjitCtx *c, int x1, int x2)
{
  lj_assertX(x1 >= 0 && x1 < 6 && x2 >= 0 && x2 < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0x66); m_rex(c, 0, x1, 0, x2); m_u8(c, 0x0f); m_u8(c, 0x2e);
  m_modrm_rr(c, x1, x2);
}

static void e_cvttsd2si32_rx(MjitCtx *c, int gpr, int xmm)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, gpr, 0, xmm); m_u8(c, 0x0f); m_u8(c, 0x2c);
  m_modrm_rr(c, gpr, xmm);
}

static void e_cvttsd2si64_rx(MjitCtx *c, int gpr, int xmm)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 1, gpr, 0, xmm); m_u8(c, 0x0f); m_u8(c, 0x2c);
  m_modrm_rr(c, gpr, xmm);
}

static void e_cvtsi2sd32_xr(MjitCtx *c, int xmm, int gpr)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0xf2); m_rex(c, 0, xmm, 0, gpr); m_u8(c, 0x0f); m_u8(c, 0x2a);
  m_modrm_rr(c, xmm, gpr);
}

static void e_movq_xr(MjitCtx *c, int xmm, int gpr)
{
  lj_assertX(xmm >= 0 && xmm < 6, "MJIT XMM reg must be Win64-volatile (< 6)");
  m_u8(c, 0x66); m_rex(c, 1, xmm, 0, gpr); m_u8(c, 0x0f); m_u8(c, 0x6e);
  m_modrm_rr(c, xmm, gpr);
}

/* ======================================================================== */
/* == Section 4: Out-of-Line Shared Stub Generator (1x per 2 MB Arena!)   == */
/* ======================================================================== */

static uint32_t e_check_num_reg(MjitCtx *c, int reg, int tmp)
{
  e_mov_rr(c, tmp, reg);
  e_sar_ri(c, tmp, 47);
  e_cmp32_ri(c, tmp, (int32_t)LJ_TISNUM);
  return e_jcc_rel32(c, CC_AE);
}

static uint32_t e_check_num_slot(MjitCtx *c, uint32_t slot, int tmp)
{
  e_mov_rm(c, tmp, R_BASE, (int32_t)(slot * 8u));
  e_sar_ri(c, tmp, 47);
  e_cmp32_ri(c, tmp, (int32_t)LJ_TISNUM);
  return e_jcc_rel32(c, CC_AE);
}

static uint32_t e_check_tp_clear(MjitCtx *c, int reg, int tmp, uint32_t tp)
{
  e_mov_rr(c, tmp, reg);
  e_cleartp(c, reg);
  e_sar_ri(c, tmp, 47);
  e_cmp32_ri(c, tmp, (int32_t)tp);
  return e_jcc_rel32(c, CC_NE);
}

/* Compute `dst = cleartp([R_BASE-16])->pc + (pc_idx_reg * 4)` where pc_idx_reg is 32-bit zero-ext! */
static void e_compute_pc_ptr(MjitCtx *c, int dst, int pc_idx_reg)
{
  e_mov_rm(c, dst, R_BASE, -16);
  e_cleartp(c, dst);
  e_mov_rm(c, dst, dst, OFS_FN_PC);
  e_lea_sib(c, dst, dst, pc_idx_reg, 2, 0);	/* dst = bc + pc_idx_reg*4 */
}

/* Common stub epilogue after calling a C helper returning `const BCIns *osr_pc` in RAX. */
static void e_stub_ret_osr(MjitCtx *c)
{
  uint32_t j_osr;
  e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
  e_test_rr(c, X_RAX, X_RAX);
  j_osr = e_jcc_rel32(c, CC_NE);
  e_pop(c, R_KBASE);
  e_ret(c);
  e_patch_here(c, j_osr);
  e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
  e_jmp_reg(c, X_RCX);
}

/* Common stub epilogue after calling a void C helper that may grow L->stack. */
static void e_stub_ret_reload(MjitCtx *c)
{
  e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
  e_pop(c, R_KBASE);
  e_ret(c);
}

static void e_align16(MjitCtx *c)
{
  while ((c->len & 15u) != 0) m_u8(c, 0x90);
}

/* 2-insn fast-path (cmp+jne) to invalidate g->sj_prop_builtins_ok when writing
** rawget/rawset/getmetatable on _G from Tier-1 STUB_GSET / STUB_TSETS / STUB_TSETV. */
static void e_check_prop_env_inval(MjitCtx *c, int tab_reg, int str_reg)
{
  uint32_t j_notenv, j_m1, j_m2, j_nomatch, j_nomt;
  e_test8_mi(c, tab_reg, OFS_TAB_SJFLAGS, (uint8_t)(SJ_TAB_IS_MT2 | SJ_TAB_EVER_MT));
  j_nomt = e_jcc_rel32(c, CC_E);
  {
    uint32_t j_no_mt2, j_no_emt;
    e_test8_mi(c, tab_reg, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_IS_MT2);
    j_no_mt2 = e_jcc_rel32(c, CC_E);
    e_mov8_mi(c, R_DISP, OFS_DISP_MT2_EPOCH, 1);
    e_patch_here(c, j_no_mt2);
    e_test8_mi(c, tab_reg, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_EVER_MT);
    j_no_emt = e_jcc_rel32(c, CC_E);
    e_or8_mi(c, str_reg, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_MT);
    e_cmp_rm(c, str_reg, R_DISP, OFS_DISP_MM_MODE);
    {
      uint32_t j_not_mode = e_jcc_rel32(c, CC_NE);
      e_and8_mi(c, tab_reg, OFS_TAB_SJFLAGS, (uint8_t)~SJ_TAB_NO_WEAK_MT);
      e_patch_here(c, j_not_mode);
    }
    e_patch_here(c, j_no_emt);
  }
  e_patch_here(c, j_nomt);
  {
    uint32_t j_already_oop, j_no_meta, j_no_oop, j_done;
    e_test8_mi(c, str_reg, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_OOP_INST);
    j_already_oop = e_jcc_rel32(c, CC_NE);
    e_mov_rm(c, X_R11, tab_reg, OFS_TAB_MT);
    e_test_rr(c, X_R11, X_R11);
    j_no_meta = e_jcc_rel32(c, CC_E);
    e_movzx8_rm(c, X_R11, X_R11, OFS_TAB_SJFLAGS);
    e_and32_ri(c, X_R11, (int32_t)(SJ_TAB_EVER_MT | SJ_TAB_OOP_MT));
    e_cmp32_ri(c, X_R11, (int32_t)(SJ_TAB_EVER_MT | SJ_TAB_OOP_MT));
    j_no_oop = e_jcc_rel32(c, CC_NE);
    e_or8_mi(c, str_reg, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_OOP_INST);
    j_done = e_jmp_rel32(c);
    e_patch_here(c, j_no_meta);
    e_patch_here(c, j_no_oop);
    e_or8_mi(c, tab_reg, OFS_TAB_FBSLOT + 1, (uint8_t)(SJ_TAB_UNMARKED_OOP >> 8));
    e_patch_here(c, j_already_oop);
    e_patch_here(c, j_done);
  }
  e_cmp_rm(c, tab_reg, R_DISP, OFS_DISP_PROP_ENV);
  j_notenv = e_jcc_rel32(c, CC_NE);
  e_cmp_rm(c, str_reg, R_DISP, OFS_DISP_PROP_SRG);
  j_m1 = e_jcc_rel32(c, CC_E);
  e_cmp_rm(c, str_reg, R_DISP, OFS_DISP_PROP_SRS);
  j_m2 = e_jcc_rel32(c, CC_E);
  e_cmp_rm(c, str_reg, R_DISP, OFS_DISP_PROP_SGM);
  j_nomatch = e_jcc_rel32(c, CC_NE);
  e_patch_here(c, j_m1);
  e_patch_here(c, j_m2);
  e_mov8_mi(c, R_DISP, OFS_DISP_PROP_OK, 0);
  e_patch_here(c, j_notenv);
  e_patch_here(c, j_nomatch);
  {
    /* R31A-P5b: Invalidate sj_g_std_epoch when writing a watched stdlib key on _G. */
    uint32_t j_ng1, j_ng2;
    e_cmp_rm(c, tab_reg, R_DISP, OFS_DISP_G_STD_ENV);
    j_ng1 = e_jcc_rel32(c, CC_NE);
    e_test8_mi(c, str_reg, OFS_STR_HASHALG, (uint8_t)SJ_STR_STD_GKEY);
    j_ng2 = e_jcc_rel32(c, CC_E);
    e_mov8_mi(c, R_DISP, OFS_DISP_G_STD_EPOCH, 1);
    e_patch_here(c, j_ng1);
    e_patch_here(c, j_ng2);
  }
}

/* Leaf predicates with exactly one result can return straight to the
** caller. Ordinary C functions may yield, mutate or return any number
** of values. Leave their tail-call semantics entirely to the VM. */
static const BCIns *mjit_h_predicate(lua_State *L, TValue *base, const BCIns *pc)
{
  uint32_t ra = bc_a(*pc);
  global_State *g = G(L);
  GCfunc *fn = funcV(&base[ra]);
  const SJDirectEntry *de;
  cTValue *mt;
  GCudata *ud;
  GCstr *key;
  const char *pay;
  void *tp;
  int32_t rc;
  if (!g->sj_mjit_active || g->hookmask || !L->cframe ||
      cframe_canyield(L->cframe) || gcref(L->openupval) ||
      mref(fn->c.pc, const BCIns) != &g->bc_cfunc_ext ||
      bc_op(g->bc_cfunc_ext) != BC_FUNCC || !tvisudata(&base[ra+2]))
    return pc;
  de = sj_direct_lookup(g, fn);
  if (!de || de->ret_kind != SJ_DRET_BOOL || !(de->flags & SJ_DCALL_PURE_READ) ||
      de->nlua_args != 1 || de->nnative_args != 1 ||
      de->arg_kinds[0] != SJ_DARG_SELF_THIS)
    return pc;
  mjit_sync(L, base, pc+1);
  ud = udataV(&base[ra+2]);
  key = lj_str_new(L, de->ud_mt_name, de->ud_mt_len);
  mt = lj_tab_getstr(tabV(&g->registrytv), key);
  if (!mt || !tvistab(mt) || tabref(ud->metatable) != tabV(mt) ||
      ud->len < de->min_ud_len)
    return pc;
  pay = (const char *)uddata(ud);
  if (de->expected_tag &&
      memcmp(pay + de->tag_ofs, &de->expected_tag, sizeof(void *)) != 0)
    return pc;
  memcpy(&tp, pay + de->this_ofs, sizeof(tp));
  if (!tp) return pc;
  rc = ((int32_t (*)(void *))de->native_fn)(tp);
  if (rc < 0) return pc;
  setboolV(base, rc != 0);
  return NULL;
}

static void e_emit_return(MjitCtx *c, int is_vararg);

static int mjit_emit_arena_stubs(SJMjitArena *a)
{
  MjitCtx ctx;
  MjitCtx *c = &ctx;
  memset(c, 0, sizeof(*c));
  c->buf = (uint8_t *)malloc(32768u);
  if (!c->buf) return 0;
  c->cap = 32768u;

#if LJ_ABI_WIN
  /* -------------------------------------------------------------------- */
  /* STUB_WIN64_CCALL: Shared SysV-internal -> Win64 C-call adapter       */
  /*   Input:  rax = target Win64 C fn, rdi/rsi/rdx/rcx/r8/r9 = arg1..6   */
  /*           rsp % 16 == 8 (return address pushed by `call rel32`)       */
  /*   Output: rax = C return value; rbx/rbp/rdi/rsi/r12..r15 preserved   */
  /*   SEH:    UWOP_ALLOC_SMALL(56), prolog 4B (exact match!)             */
  /* -------------------------------------------------------------------- */
  c->in_stubs = 1;
  c->win64_ccall_off = (uint32_t)c->len;
  a->stubs[STUB_WIN64_CCALL] = (uint32_t)(a->used + c->len);
  {
    uint32_t p0 = (uint32_t)c->len;
    e_sub_ri(c, X_RSP, 56);			/* 32B shadow + 16B stack args + 8B align */
    lj_assertX((uint32_t)c->len - p0 == 4u, "STUB_WIN64_CCALL prolog must be 4 bytes");
    UNUSED(p0);
  }
  e_mov_mr(c, X_RSP, 32, X_R8);			/* arg5 -> [rsp+32] */
  e_mov_mr(c, X_RSP, 40, X_R9);			/* arg6 -> [rsp+40] */
  e_mov_rr(c, X_R9,  X_RCX);			/* arg4 -> r9 */
  e_mov_rr(c, X_R8,  X_RDX);			/* arg3 -> r8 */
  e_mov_rr(c, X_RDX, X_RSI);			/* arg2 -> rdx */
  e_mov_rr(c, X_RCX, X_RDI);			/* arg1 -> rcx */
  e_call_reg(c, X_RAX);
  m_u8(c, 0x90);				/* Keep return RIP out of Win64 epilog! */
  e_add_ri(c, X_RSP, 56);
  e_ret(c);
  e_align16(c);
  a->win64_ccall_end = (uint32_t)(a->used + c->len);
#endif

  /* -------------------------------------------------------------------- */
  /* STUB_GGET_IC, STUB_GGET & STUB_TGETS                                 */
  /*   STUB_GGET_IC: r8=SJMjitGGetIC*, rdx=GCstr*, edi=ra|((pc+1)<<16)    */
  /*   STUB_GGET:    rdx=GCstr*, edi=ra | ((pc+1)<<16)                    */
  /*   STUB_TGETS:   rcx=TValue, rdx=GCstr*, edi=ra|(rb<<8)|((pc+1)<<16)  */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_ic_m1, j_ic_m2, j_ic_m3, j_ic_m4, j_ic_m5;
    uint32_t j_ic_bloom0, j_ic_found, j_ic_miss, j_ic_nil, j_ic_to_absent, j_ic_sh;
    uint32_t j_tic_to_notab, j_tic_to_absent, j_tgets_sh, j_pp_sh;
    uint32_t j_to_body, j_notab, j_bloom0, j_found_t, j_miss_t, j_t_nil;
    uint32_t j_nomt, j_nomm, j_selfidx, j_noprop;
    uint32_t j_pp_s1, j_pp_s2, j_pp_s3;
    uint32_t j_pp_gotpt, j_pp_nopt, j_pp_pt_notab, j_pp_pt_mt, j_pp_pt_bl, j_pp_mt_bl;
    uint32_t j_mt_bloom0, j_found_mt, j_mt_miss, j_mt_nil, j_mt_parent;

    /* STUB_GGET_IC: 100% UAF-proof per-site monomorphic global IC (0 push/pop on hit!). */
    e_align16(c);
    a->stubs[STUB_GGET_IC] = (uint32_t)(a->used + c->len);
    e_mov_rm(c, X_RCX, R_BASE, -16);
    e_cleartp(c, X_RCX);
    e_mov_rm(c, X_RCX, X_RCX, OFS_FN_ENV);	/* rcx = live env (GCtab *) */
    e_cmp_rm(c, X_RCX, X_R8, OFS_GGETIC_ENV);
    j_ic_m1 = e_jcc_rel32(c, CC_NE);
    e_mov_rm(c, X_R10, X_RCX, OFS_TAB_NODE);	/* r10 = live env->node */
    e_cmp_rm(c, X_R10, X_R8, OFS_GGETIC_NODE);
    j_ic_m2 = e_jcc_rel32(c, CC_NE);
    e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_HMASK);
    e_cmp32_rm(c, X_RAX, X_R8, OFS_GGETIC_HMASK);
    j_ic_m3 = e_jcc_rel32(c, CC_NE);
    e_mov32_rm(c, X_RAX, X_R8, OFS_GGETIC_OFS);
    e_add_rr(c, X_R10, X_RAX);
    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);
    e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
    j_ic_m4 = e_jcc_rel32(c, CC_NE);
    e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);
    e_cmp_ri(c, X_R10, -1);
    j_ic_m5 = e_jcc_rel32(c, CC_E);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
    e_ret(c);

    /* IC miss: probe live env (rcx) and populate *ic (r8) on non-nil hit! */
    e_patch_here(c, j_ic_m1);
    e_patch_here(c, j_ic_m2);
    e_patch_here(c, j_ic_m3);
    e_patch_here(c, j_ic_m4);
    e_patch_here(c, j_ic_m5);
    e_push(c, R_KBASE);
    e_mov_ri32(c, X_RSI, 1u << 16);		/* is_gget = 1 */
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_ic_bloom0 = e_jcc_rel32(c, CC_AE);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_ic_sh = e_jcc_rel32(c, CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);	/* r11 = node_base */
    e_add_rr(c, X_R10, X_R11);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_ic_found = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_ic_miss = e_jmp_rel32(c);

    e_patch_here(c, j_ic_found);
    e_mov_rm(c, R_KBASE, X_R10, OFS_NODE_VAL);	/* rbp = val (free scratch!) */
    e_cmp_ri(c, R_KBASE, -1);
    j_ic_nil = e_jcc_rel32(c, CC_E);
    /* Populate IC: env, node_base, hmask, node_ofs! */
    e_mov_mr(c, X_R8, OFS_GGETIC_ENV, X_RCX);
    e_mov_mr(c, X_R8, OFS_GGETIC_NODE, X_R11);
    e_sub_rr(c, X_R10, X_R11);
    e_mov32_mr(c, X_R8, OFS_GGETIC_OFS, X_R10);
    e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
    e_mov32_mr(c, X_R8, OFS_GGETIC_HMASK, X_R11);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, R_KBASE);
    e_pop(c, R_KBASE);
    e_ret(c);

    e_patch_here(c, j_ic_bloom0);
    e_patch_here(c, j_ic_miss);
    e_patch_here(c, j_ic_nil);
    j_ic_to_absent = e_jmp_rel32(c);

    e_align16(c);
    a->stubs[STUB_GGET] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RCX, R_BASE, -16);
    e_cleartp(c, X_RCX);
    e_mov_rm(c, X_RCX, X_RCX, OFS_FN_ENV);
    e_mov_ri32(c, X_RSI, 1u << 16);		/* is_gget = 1 */
    j_to_body = e_jmp_rel32(c);

    e_align16(c);
    a->stubs[STUB_TGETS_IC] = (uint32_t)(a->used + c->len);
    /* Zero-push per-site monomorphic own-field + 1/2-hop OOP method IC!
    ** r8=SJMjitIC*, rcx=TValue t, rdx=GCstr*, edi=ra|(rb<<8)|((pc+1)<<16) */
    {
      uint32_t j_nt, j_m1, j_m2, j_m3, j_m4, j_probe_own, j_ret_nil;
      uint32_t j_mo[24], j_2hop;
      uint32_t j_p_found, j_p_miss, j_p_nil, j_sh_out;
      uint32_t j_o1_no, j_o1_noself, j_o1_bl0, j_o1_found, j_o1_miss, j_o1_nil;
      uint32_t j_o2_no, j_o2_nomm, j_o2_noself, j_o2_bl0, j_o2_found, j_o2_miss, j_o2_nil;
      int nmo = 0, k;

      j_nt = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R9, X_RDX);
      /* Fast Path 1: Own-field IC hit (0 push/pop, 0 sid, 0 bloom, 0 hash!).
      ** Supports BOTH hash tables (ic->hmask > 0) AND shaped tables (ic->hmask < 0)! */
      e_mov32_rm(c, X_R10, X_R8, OFS_TIC_HMASK);
      e_test32_rr(c, X_R10, X_R10);
      j_m1 = e_jcc_rel32(c, CC_E);
      {
        uint32_t j_sh_ic = e_jcc_rel32(c, CC_S);
        e_cmp32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
        j_m2 = e_jcc_rel32(c, CC_NE);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
        e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_m3 = e_jcc_rel32(c, CC_NE);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);
        e_cmp_ri(c, X_R10, -1);
        j_m4 = e_jcc_rel32(c, CC_E);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
        e_ret(c);

        /* Shaped own-field IC hit: compare (t->sj_freetop_ofs & 0x8000ffffu) == ic->hmask! */
        e_patch_here(c, j_sh_ic);
        e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_FREETOP_OFS);
        e_and32_ri(c, X_RAX, 0x8000ffffu);
        e_cmp32_rr(c, X_R10, X_RAX);
        {
          uint32_t j_shm1 = e_jcc_rel32(c, CC_NE);
          uint32_t j_shm2;
          e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
          e_add_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
          e_mov_rm(c, X_R10, X_R10, 0);
          e_cmp_ri(c, X_R10, -1);
          j_shm2 = e_jcc_rel32(c, CC_E);
          e_mov32_rr(c, X_RAX, X_RDI);
          e_and32_ri(c, X_RAX, 0xffu);
          e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
          e_ret(c);
          e_patch_here(c, j_shm1);
          e_patch_here(c, j_shm2);
        }
      }

      /* Own-field IC miss: check t->sj_str_bloom first! */
      e_patch_here(c, j_m1);
      e_patch_here(c, j_m2);
      e_patch_here(c, j_m3);
      e_patch_here(c, j_m4);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_probe_own = e_jcc_rel32(c, CC_B);		/* jc => might exist in t */

      /* Bloom miss on t: guaranteed absent from t! Check mt == NULL, OOP IC, or absent OOP fast nil! */
      e_mov_rm(c, X_R10, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R10, X_R10);
      j_ret_nil = e_jcc_rel32(c, CC_E);
      e_cmp_rm(c, X_R10, X_R8, OFS_TIC_MT);
      {
        uint32_t j_ic_mt_hit = e_jcc_rel32(c, CC_E);
        /* Polymorphic self-indexing OOP absent fast path (0 push/pop, e.g., self.OnStop / self.children!):
        ** If mt has SELFIDX + NOMETA_INDEX + epoch==0, and either global SJ_STR_IN_MT==0
        ** (with mt EVER_MT) OR mt's bloom misses key -> return nil! */
        uint32_t j_skip_bl;
        e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
        j_mo[nmo++] = e_jcc_rel32(c, CC_E);
        e_test8_mi(c, X_RDX, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_MT);
        {
          uint32_t j_inmt = e_jcc_rel32(c, CC_NE);
          e_test8_mi(c, X_R10, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_EVER_MT);
          uint32_t j_noemt = e_jcc_rel32(c, CC_E);
          j_skip_bl = e_jmp_rel32(c);
          e_patch_here(c, j_inmt);
          e_patch_here(c, j_noemt);
        }
        e_mov32_rm(c, X_R11, X_R10, OFS_TAB_BLOOM);
        e_bt32_rr(c, X_R11, X_RAX);
        j_mo[nmo++] = e_jcc_rel32(c, CC_B);
        e_patch_here(c, j_skip_bl);
        e_test8_mi(c, X_R10, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        j_mo[nmo++] = e_jcc_rel32(c, CC_E);
        e_cmp8_mi(c, R_DISP, OFS_DISP_MT2_EPOCH, 0);
        j_mo[nmo++] = e_jcc_rel32(c, CC_NE);
        /* Confirmed absent across self -> mt1 -> (mt2 has no __index): return nil! */
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
        e_ret(c);
        e_patch_here(c, j_ic_mt_hit);
      }
      e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_mo[nmo++] = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_R8, OFS_TIC_MT_OFS, 1u);
      j_2hop = e_jcc_rel32(c, CC_NE);
      /* Fast Path 2a: 1-hop OOP method IC hit (0 push/pop!). */
      e_mov32_rm(c, X_R11, X_R8, OFS_TIC_MT_HMASK);
      e_test32_rr(c, X_R11, X_R11);
      j_mo[nmo++] = e_jcc_rel32(c, CC_E);
      e_cmp32_rm(c, X_R11, X_R10, OFS_TAB_HMASK);
      j_mo[nmo++] = e_jcc_rel32(c, CC_NE);
      e_mov32_rm(c, X_R11, X_R8, OFS_TIC_MT_OFS);
      e_add_rm(c, X_R11, X_R10, OFS_TAB_NODE);
      e_cmp_rm(c, X_R9, X_R11, OFS_NODE_KEY);
      j_mo[nmo++] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_R11, X_R11, OFS_NODE_VAL);
      e_cmp_ri(c, X_R11, -1);
      j_mo[nmo++] = e_jcc_rel32(c, CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R11);
      e_ret(c);

      /* Fast Path 2b: 2-hop OOP method IC hit (e.g. SubClass -> BehaviourNode, 0 push/pop!). */
      e_patch_here(c, j_2hop);
      e_mov32_rm(c, X_R11, X_R10, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R11, X_RAX);
      j_mo[nmo++] = e_jcc_rel32(c, CC_B);		/* jc => subclass may have override! */
      e_mov_rm(c, X_R10, X_R10, OFS_TAB_MT);
      e_test_rr(c, X_R10, X_R10);
      j_mo[nmo++] = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_mo[nmo++] = e_jcc_rel32(c, CC_E);
      e_mov32_rm(c, X_R11, X_R8, OFS_TIC_MT_HMASK);
      e_test32_rr(c, X_R11, X_R11);
      j_mo[nmo++] = e_jcc_rel32(c, CC_E);
      e_cmp32_rm(c, X_R11, X_R10, OFS_TAB_HMASK);
      j_mo[nmo++] = e_jcc_rel32(c, CC_NE);
      e_mov32_rm(c, X_R11, X_R8, OFS_TIC_MT_OFS);
      e_and32_ri(c, X_R11, ~1u);
      e_add_rm(c, X_R11, X_R10, OFS_TAB_NODE);
      e_cmp_rm(c, X_R9, X_R11, OFS_NODE_KEY);
      j_mo[nmo++] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_R11, X_R11, OFS_NODE_VAL);
      e_cmp_ri(c, X_R11, -1);
      j_mo[nmo++] = e_jcc_rel32(c, CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R11);
      e_ret(c);

      /* Fast Path 3: mt == NULL -> nil (0 push/pop!). */
      e_patch_here(c, j_ret_nil);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_ret(c);

      /* Cold Path A: probe t and populate own-field IC on non-nil hit! */
      e_patch_here(c, j_probe_own);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      {
        uint32_t j_sh_pr, j_sh_empty, j_sh_found, j_sh_miss, j_sh_nil;
        e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
        j_sh_pr = e_jcc_rel32(c, CC_L);
        e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
        e_and32_rr(c, X_R10, X_RAX);
        e_mul3_reg(c, X_R10);
        e_shl_ri(c, X_R10, 3);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_add_rr(c, X_R10, X_R11);
        {
          uint32_t lp = (uint32_t)c->len;
          e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
          j_p_found = e_jcc_rel32(c, CC_E);
          e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
          e_test_rr(c, X_R10, X_R10);
          { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
        }
        j_p_miss = e_jmp_rel32(c);

        /* Shaped table own-field probe + IC population! */
        e_patch_here(c, j_sh_pr);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);		/* r11 = SJShape *sh */
        e_movzx8_rm(c, X_R10, X_R11, OFS_SHAPE_HMASK);		/* r10d = sh->hash_mask */
        e_test32_rr(c, X_R10, X_R10);
        j_sh_empty = e_jcc_rel32(c, CC_E);
        e_mov32_rr(c, X_RSI, X_RAX);
        e_and32_rr(c, X_RSI, X_R10);				/* esi = sid & hash_mask */
        e_mov_rm(c, R_KBASE, X_R11, OFS_SHAPE_SLOTHASH);
        e_mov_rm(c, X_R11, X_R11, OFS_SHAPE_KEYS);
        {
          uint32_t lp = (uint32_t)c->len;
          e_movzx8_rm_sib(c, X_R9, R_KBASE, X_RSI, 0, 0);
          e_test32_rr(c, X_R9, X_R9);
          j_sh_miss = e_jcc_rel32(c, CC_E);
          e_sub32_ri(c, X_R9, 1);
          e_cmp_rm_sib(c, X_RDX, X_R11, X_R9, 3, 0);
          j_sh_found = e_jcc_rel32(c, CC_E);
          e_add32_ri(c, X_RSI, 1);
          e_and32_rr(c, X_RSI, X_R10);
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        }
        e_patch_here(c, j_sh_found);
        e_shl_ri(c, X_R9, 3);					/* r9 = slot * 8 */
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_ARRAY);
        e_mov_rm_sib(c, R_KBASE, X_R11, X_R9, 0, 0);		/* rbp = slots[slot] */
        e_cmp_ri(c, R_KBASE, -1);
        j_sh_nil = e_jcc_rel32(c, CC_E);
        e_mov32_mr(c, X_R8, OFS_TIC_OFS, X_R9);
        e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_FREETOP_OFS);
        e_and32_ri(c, X_R11, 0x8000ffffu);
        e_mov32_mr(c, X_R8, OFS_TIC_HMASK, X_R11);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, R_KBASE);
        e_pop(c, R_KBASE);
        e_ret(c);

        e_patch_here(c, j_sh_miss);
        e_patch_here(c, j_sh_nil);
        e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
        e_or_rr(c, X_R9, X_RDX);
        e_mov_ri32(c, X_RSI, 0);
        e_patch_here(c, j_sh_empty);
        j_sh_out = e_jmp_rel32(c);

        e_patch_here(c, j_p_found);
        e_mov_rm(c, R_KBASE, X_R10, OFS_NODE_VAL);
        e_cmp_ri(c, R_KBASE, -1);
        j_p_nil = e_jcc_rel32(c, CC_E);
        e_sub_rr(c, X_R10, X_R11);
        e_mov32_mr(c, X_R8, OFS_TIC_OFS, X_R10);
        e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
        e_mov32_mr(c, X_R8, OFS_TIC_HMASK, X_R11);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, R_KBASE);
        e_pop(c, R_KBASE);
        e_ret(c);
      }

      /* Cold Path B: populate 1-hop or 2-hop OOP IC, else delegate to STUB_TGETS! */
      for (k = 0; k < nmo; k++) e_patch_here(c, j_mo[k]);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      e_patch_here(c, j_p_miss);
      e_patch_here(c, j_p_nil);
      e_patch_here(c, j_sh_out);
      e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_MT);		/* rbp = leaf mt1 */
      e_test_rr(c, R_KBASE, R_KBASE);
      j_o1_no = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, R_KBASE, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_o1_noself = e_jcc_rel32(c, CC_E);
      /* 1-hop probe on mt1 (R_KBASE): skip hash probe if !SJ_STR_IN_MT && EVER_MT! */
      uint32_t j_o1_notinmt;
      e_test8_mi(c, X_RDX, OFS_STR_HASHALG, (uint8_t)SJ_STR_IN_MT);
      {
        uint32_t j_inmt = e_jcc_rel32(c, CC_NE);
        e_test8_mi(c, R_KBASE, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_EVER_MT);
        j_o1_notinmt = e_jcc_rel32(c, CC_NE);
        e_patch_here(c, j_inmt);
      }
      e_mov32_rm(c, X_R10, R_KBASE, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_o1_bl0 = e_jcc_rel32(c, CC_AE);
      e_mov32_rm(c, X_R10, R_KBASE, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_mov_rm(c, X_R11, R_KBASE, OFS_TAB_NODE);
      e_add_rr(c, X_R10, X_R11);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_o1_found = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_o1_miss = e_jmp_rel32(c);

      e_patch_here(c, j_o1_found);
      e_mov_rm(c, X_RSI, X_R10, OFS_NODE_VAL);
      e_cmp_ri(c, X_RSI, -1);
      j_o1_nil = e_jcc_rel32(c, CC_E);
      /* Populate 1-hop OOP IC! */
      e_mov_mr(c, X_R8, OFS_TIC_MT, R_KBASE);
      e_sub_rr(c, X_R10, X_R11);
      e_mov32_mr(c, X_R8, OFS_TIC_MT_OFS, X_R10);
      e_mov32_rm(c, X_R11, R_KBASE, OFS_TAB_HMASK);
      e_mov32_mr(c, X_R8, OFS_TIC_MT_HMASK, X_R11);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_RSI);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* 2-hop probe on mt2 = mt1->metatable (stored in X_RSI) */
      e_patch_here(c, j_o1_notinmt);
      e_patch_here(c, j_o1_bl0);
      e_patch_here(c, j_o1_miss);
      e_patch_here(c, j_o1_nil);
      e_mov_rm(c, X_RSI, R_KBASE, OFS_TAB_MT);
      e_test_rr(c, X_RSI, X_RSI);
      j_o2_no = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_RSI, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      j_o2_nomm = e_jcc_rel32(c, CC_NE);
      e_test8_mi(c, X_RSI, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_o2_noself = e_jcc_rel32(c, CC_E);
      e_mov32_rm(c, X_R10, X_RSI, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_o2_bl0 = e_jcc_rel32(c, CC_AE);
      e_mov32_rm(c, X_R10, X_RSI, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_mov_rm(c, X_R11, X_RSI, OFS_TAB_NODE);
      e_add_rr(c, X_R10, X_R11);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_o2_found = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_o2_miss = e_jmp_rel32(c);

      e_patch_here(c, j_o2_found);
      e_mov_rm(c, X_RAX, X_R10, OFS_NODE_VAL);		/* rax = val (sid no longer needed on hit!) */
      e_cmp_ri(c, X_RAX, -1);
      j_o2_nil = e_jcc_rel32(c, CC_E);
      /* Populate 2-hop OOP IC (bit 0 of mt_node_ofs = 1)! */
      e_mov_mr(c, X_R8, OFS_TIC_MT, R_KBASE);
      e_sub_rr(c, X_R10, X_R11);
      e_alu32_ri(c, 1, X_R10, 1);			/* or r10d, 1 (2-hop flag) */
      e_mov32_mr(c, X_R8, OFS_TIC_MT_OFS, X_R10);
      e_mov32_rm(c, X_R11, X_RSI, OFS_TAB_HMASK);
      e_mov32_mr(c, X_R8, OFS_TIC_MT_HMASK, X_R11);
      e_mov32_rr(c, X_R10, X_RDI);
      e_and32_ri(c, X_R10, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_R10, 3, 0, X_RAX);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Direct nil return when mt1 == NULL, mt2 == NULL, or mt2 has no __index (skips STUB_TGETS double-walk!). */
      e_patch_here(c, j_o2_nomm);
      {
        uint32_t j_a2, j_d2;
        e_test8_mi(c, R_KBASE, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        j_a2 = e_jcc_rel32(c, CC_NE);
        e_cmp8_mi(c, R_DISP, OFS_DISP_MT2_EPOCH, 0);
        j_d2 = e_jcc_rel32(c, CC_NE);
        e_or8_mi(c, X_RSI, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_IS_MT2);
        e_or8_mi(c, R_KBASE, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        e_patch_here(c, j_a2);
        e_patch_here(c, j_d2);
      }
      e_patch_here(c, j_o1_no);
      e_patch_here(c, j_o2_no);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_o2_nil);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);		/* restore eax = sid */
      e_patch_here(c, j_o1_noself);
      e_patch_here(c, j_o2_noself);
      e_patch_here(c, j_o2_bl0);
      e_patch_here(c, j_o2_miss);
      e_mov_ri32(c, X_RSI, 0);				/* restore is_gget = 0 */
      j_tic_to_absent = e_jmp_rel32(c);

      e_patch_here(c, j_nt);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      j_tic_to_notab = e_jmp_rel32(c);
    }

    e_align16(c);
    a->stubs[STUB_TGETS] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_ri32(c, X_RSI, 0);			/* is_gget = 0 */
    j_notab = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);

    e_patch_here(c, j_to_body);
    /* rcx=GCtab*, rdx=GCstr*, edi=ra|(rb<<8)|((pc+1)<<16), esi=is_gget<<16 */
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);	/* eax = key->sid */
    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);			/* r9 = tagged_str */

    /* Bloom test on t: bt r32, r32 masks eax mod 32 cleanly! */
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_bloom0 = e_jcc_rel32(c, CC_AE);		/* jnc (CF=0) => absent from t! */

    /* Polymorphic hash probe on t (any hmask, handles collision chains). */
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_tgets_sh = e_jcc_rel32(c, CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_found_t = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_miss_t = e_jmp_rel32(c);

    e_patch_here(c, j_found_t);
    e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);
    e_cmp_ri(c, X_R10, -1);
    j_t_nil = e_jcc_rel32(c, CC_E);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Absent from t -> check metatable (OOP method lookup + prop-proxy + negative nil!). */
    e_patch_here(c, j_ic_to_absent);
    e_patch_here(c, j_tic_to_absent);
    e_patch_here(c, j_bloom0);
    e_patch_here(c, j_miss_t);
    e_patch_here(c, j_t_nil);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_R8, X_R8);
    j_nomt = e_jcc_rel32(c, CC_E);
    e_test8_mi(c, X_R8, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
    j_nomm = e_jcc_rel32(c, CC_NE);
    e_test8_mi(c, X_R8, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
    j_selfidx = e_jcc_rel32(c, CC_NE);

    /* Tier-1.5 Prop-Proxy pure-x64 fast path (when mt has SJ_TAB_PROP_PROXY_BIT)! */
    e_test8_mi(c, X_R8, OFS_TAB_NOMM, (uint8_t)SJ_TAB_PROP_PROXY_BIT);
    j_noprop = e_jcc_rel32(c, CC_E);
    e_test8_mi(c, R_DISP, OFS_DISP_HOOKMASK,
               (uint8_t)(LUA_MASKCALL|LUA_MASKRET|LUA_MASKLINE|LUA_MASKCOUNT));
    j_pp_s1 = e_jcc_rel32(c, CC_NE);
    e_cmp8_mi(c, R_DISP, OFS_DISP_PROP_OK, 0);
    j_pp_s2 = e_jcc_rel32(c, CC_E);
    e_mov_rm(c, X_R10, R_DISP, OFS_DISP_PROP_PKEY);
    e_test_rr(c, X_R10, X_R10);
    j_pp_s3 = e_jcc_rel32(c, CC_E);
    /* Lookup ptab = rawget(t, pkey) (r10 = pkey, rcx = t). */
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_pp_sh = e_jcc_rel32(c, CC_L);
    e_mov32_rm(c, X_R11, X_R10, OFS_STR_SID);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, R_KBASE, X_R11);
    e_mul3_reg(c, R_KBASE);
    e_shl_ri(c, R_KBASE, 3);
    e_add_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R11, X_R10);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R11, R_KBASE, OFS_NODE_KEY);
      j_pp_gotpt = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, R_KBASE, R_KBASE, OFS_NODE_NEXT);
      e_test_rr(c, R_KBASE, R_KBASE);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_pp_nopt = e_jmp_rel32(c);
    e_patch_here(c, j_pp_gotpt);
    e_mov_rm(c, R_KBASE, R_KBASE, OFS_NODE_VAL);
    j_pp_pt_notab = e_check_tp_clear(c, R_KBASE, X_R11, LJ_TTAB);
    e_cmp64_mi32(c, R_KBASE, OFS_TAB_MT, 0);
    j_pp_pt_mt = e_jcc_rel32(c, CC_NE);
    /* 2-insn bloom check on ptab[key]! */
    e_mov32_rm(c, X_R10, R_KBASE, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_pp_pt_bl = e_jcc_rel32(c, CC_B);		/* jc (CF=1) => property might exist! */
    /* Guard mt has no __metatable key via mt->sj_str_bloom! */
    e_mov_rm(c, X_R10, R_DISP, OFS_DISP_MM_METATABLE);
    e_mov32_rm(c, X_R10, X_R10, OFS_STR_SID);
    e_mov32_rm(c, X_R11, X_R8, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R11, X_R10);
    j_pp_mt_bl = e_jcc_rel32(c, CC_B);		/* jc (CF=1) => might have __metatable! */

    /* Self-indexing OOP class (or verified prop-proxy): multi-hop bloom + hash probe on mt chain! */
    e_patch_here(c, j_selfidx);
    e_mov_ri32(c, R_KBASE, 8);			/* Max 8 hops before C IDXLOOP fallback */
    {
      uint32_t lp_mt = (uint32_t)c->len;
      uint32_t j_mt_end, j_mt_nomm, j_mt_depth;
      e_mov32_rm(c, X_R10, X_R8, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_mt_bloom0 = e_jcc_rel32(c, CC_AE);

      e_mov32_rm(c, X_R10, X_R8, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_R8, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_found_mt = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_mt_miss = e_jmp_rel32(c);

      e_patch_here(c, j_found_mt);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);
      e_cmp_ri(c, X_R10, -1);
      j_mt_nil = e_jcc_rel32(c, CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R10);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Walk parent class metatable chain (e.g. SubClass -> BehaviourNode -> nil)! */
      e_patch_here(c, j_mt_bloom0);
      e_patch_here(c, j_mt_miss);
      e_patch_here(c, j_mt_nil);
      e_mov_rm(c, X_R10, X_R8, OFS_TAB_MT);
      e_test_rr(c, X_R10, X_R10);
      j_mt_end = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      j_mt_nomm = e_jcc_rel32(c, CC_NE);
      e_mov_rr(c, X_R8, X_R10);
      e_test8_mi(c, X_R8, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_mt_parent = e_jcc_rel32(c, CC_E);
      e_sub32_ri(c, R_KBASE, 1);
      j_mt_depth = e_jcc_rel32(c, CC_E);
      { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp_mt); }

      e_patch_here(c, j_mt_nomm);
      {
        uint32_t j_already, j_dirty;
        e_test8_mi(c, X_R8, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        j_already = e_jcc_rel32(c, CC_NE);
        e_cmp8_mi(c, R_DISP, OFS_DISP_MT2_EPOCH, 0);
        j_dirty = e_jcc_rel32(c, CC_NE);
        e_or8_mi(c, X_R10, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_IS_MT2);
        e_or8_mi(c, X_R8, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NOMETA_INDEX);
        e_patch_here(c, j_already);
        e_patch_here(c, j_dirty);
      }
      e_patch_here(c, j_mt_end);
      e_patch_here(c, j_nomt);
      e_patch_here(c, j_nomm);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Slow path -> mjit_h_tgets(L, BASE, ra|(rb<<8)|(is_gget<<16), key, pc_next). */
      e_patch_here(c, j_mt_depth);
    }
    e_patch_here(c, j_notab);
    e_patch_here(c, j_ic_sh);
    e_patch_here(c, j_tgets_sh);
    e_patch_here(c, j_pp_sh);
    e_patch_here(c, j_tic_to_notab);
    e_patch_here(c, j_noprop);
    e_patch_here(c, j_pp_s1);
    e_patch_here(c, j_pp_s2);
    e_patch_here(c, j_pp_s3);
    e_patch_here(c, j_pp_nopt);
    e_patch_here(c, j_pp_pt_notab);
    e_patch_here(c, j_pp_pt_mt);
    e_patch_here(c, j_pp_pt_bl);
    e_patch_here(c, j_pp_mt_bl);
    e_patch_here(c, j_mt_parent);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);			/* eax = pc_idx + 1 */
    e_compute_pc_ptr(c, R_ARG5, X_RAX);		/* r8 = pc_next */
    e_mov_rr(c, R_ARG4, X_RDX);			/* rcx = key */
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_or32_rr(c, R_ARG3, X_RSI);		/* edx = ra | (rb<<8) | (is_gget<<16) */
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tgets);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_GSET & STUB_TSETS                                                */
  /*   STUB_GSET:  rdx=GCstr*, edi=ra | ((pc+1)<<16)                       */
  /*   STUB_TSETS: rcx=TValue, rdx=GCstr*, edi=ra | (rb<<8) | ((pc+1)<<16) */
  /*   Tier-1.5: Inline overwrite + tombstone reuse + empty/collision      */
  /*   insert for plain, no-__newindex, AND verified prop-proxy tables!    */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_to_body, j_notab, j_bloom0, j_found, j_miss, j_tomb, j_noblack;
    uint32_t j_tsic_to_notab, j_tsic_to_found, j_tsic_to_miss, j_tsic_to_tomb;
    uint32_t j_ts_sh, j_pp_t_sh, j_pp_pt_sh, j_sh_pr_slow;
    uint32_t j_black_ins, j_nomt, j_nonimm, j_noprop;
    uint32_t j_pp_s1, j_pp_s2, j_pp_s3;
    uint32_t j_pp_gotpt, j_pp_nopt, j_pp_pt_notab, j_pp_pt_mt, j_pp_pt_bl;
    uint32_t j_newkey, j_nilnoop, j_hmask0, j_isreg, j_occ_mp, j_key_nonnil;
    uint32_t j_col_notstr, j_col_diffmp, j_col_full;

    e_align16(c);
    a->stubs[STUB_GSET] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RCX, R_BASE, -16);
    e_cleartp(c, X_RCX);
    e_mov_rm(c, X_RCX, X_RCX, OFS_FN_ENV);
    e_mov_ri32(c, X_RSI, 1u << 16);
    e_xor32_rr(c, X_R8, X_R8);			/* no IC ptr when entered via STUB_GSET */
    j_to_body = e_jmp_rel32(c);

    e_align16(c);
    a->stubs[STUB_TSETS_IC] = (uint32_t)(a->used + c->len);
    /* Zero-push per-site monomorphic field write & skeleton tombstone fill IC!
    ** r8=SJMjitIC*, rcx=TValue t, rdx=GCstr*, edi=ra|(rb<<8)|((pc+1)<<16) */
    {
      uint32_t j_nt, j_m1, j_m2, j_m3, j_m4, j_m5, j_ic_tomb, j_ic_blk;
      uint32_t j_p_bl0, j_p_found, j_p_miss;
      uint32_t j_sh_ic_blk, j_sh_tb1, j_sh_tb2, j_shm1;

      j_nt = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_check_prop_env_inval(c, X_RCX, X_RDX);
      e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R9, X_RDX);

      e_mov32_rm(c, X_R10, X_R8, OFS_TIC_HMASK);
      e_test32_rr(c, X_R10, X_R10);
      j_m1 = e_jcc_rel32(c, CC_E);
      {
        uint32_t j_sh_ts_ic = e_jcc_rel32(c, CC_S);
        e_cmp32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
        j_m2 = e_jcc_rel32(c, CC_NE);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
        e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_m3 = e_jcc_rel32(c, CC_NE);
        e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
        j_ic_tomb = e_jcc_rel32(c, CC_E);

        /* Existing key overwrite (0 push/pop, 0 sid, 0 bloom, 0 hash!). */
        e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_rm_sib(c, X_R11, R_BASE, X_RAX, 3, 0);
        e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R11);
        e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
        j_ic_blk = e_jcc_rel32(c, CC_NE);
        e_ret(c);

        /* Shaped table own-field write IC hit (0 push/pop, 0 hash, 0 key cmp!). */
        e_patch_here(c, j_sh_ts_ic);
        e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_FREETOP_OFS);
        e_and32_ri(c, X_RAX, 0x8000ffffu);
        e_cmp32_rr(c, X_R10, X_RAX);
        {
          uint32_t j_sh_tomb;
          j_shm1 = e_jcc_rel32(c, CC_NE);
          e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
          e_add_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
          e_cmp64_mi32(c, X_R10, 0, -1);
          j_sh_tomb = e_jcc_rel32(c, CC_E);
          e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
          e_mov32_rr(c, X_RAX, X_RDI);
          e_and32_ri(c, X_RAX, 0xffu);
          e_mov_rm_sib(c, X_R11, R_BASE, X_RAX, 3, 0);
          e_mov_mr(c, X_R10, 0, X_R11);
          e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
          j_sh_ic_blk = e_jcc_rel32(c, CC_NE);
          e_ret(c);

          /* Shaped tombstone fill: non-black && (mt==NULL || no __newindex) -> direct write! */
          e_patch_here(c, j_sh_tomb);
          e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
          j_sh_tb1 = e_jcc_rel32(c, CC_NE);
          e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
          e_test_rr(c, X_R11, X_R11);
          {
            uint32_t j_ok = e_jcc_rel32(c, CC_E);
            e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
            j_sh_tb2 = e_jcc_rel32(c, CC_E);
            e_patch_here(c, j_ok);
          }
          e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
          e_mov32_rr(c, X_RAX, X_RDI);
          e_and32_ri(c, X_RAX, 0xffu);
          e_mov_rm_sib(c, X_R11, R_BASE, X_RAX, 3, 0);
          e_mov_mr(c, X_R10, 0, X_R11);
          e_ret(c);
        }
      }

      /* Skeleton template tombstone fill (non-black, mt==NULL or no __newindex: 0 push/pop!). */
      e_patch_here(c, j_ic_tomb);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      j_m4 = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R11, X_R11);
      {
        uint32_t j_mt_ok = e_jcc_rel32(c, CC_E);
        e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
        j_m5 = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_mt_ok);
      }
      e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_rm_sib(c, X_R11, R_BASE, X_RAX, 3, 0);
      e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R11);
      e_ret(c);

      /* Tombstone already matched in r10, needs black/prop-proxy handling in STUB_TSETS (skip re-hash!). */
      e_patch_here(c, j_m4);
      e_patch_here(c, j_m5);
      e_patch_here(c, j_sh_tb2);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
      j_tsic_to_tomb = e_jmp_rel32(c);

      /* Rare GC-black barrier on IC hit (skip C call for non-GC values: num/bool/nil/lightud!). */
      e_patch_here(c, j_ic_blk);
      e_patch_here(c, j_sh_ic_blk);
      e_sar_ri(c, X_R11, 47);
      e_add32_ri(c, X_R11, 13);
      e_cmp32_ri(c, X_R11, 8);
      {
        uint32_t j_ngc = e_jcc_rel32(c, CC_A);
        e_push(c, R_KBASE);
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_RCX);
        e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
        e_call_c(c, (const void *)mjit_h_barriert);
        e_pop(c, R_KBASE);
        e_patch_here(c, j_ngc);
      }
      e_ret(c);

      /* IC miss: probe t, populate *ic (r8) on key hit, delegate write/insert to STUB_TSETS! */
      e_patch_here(c, j_m1);
      e_patch_here(c, j_m2);
      e_patch_here(c, j_m3);
      e_patch_here(c, j_shm1);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_p_bl0 = e_jcc_rel32(c, CC_AE);
      {
        uint32_t j_sh_pr, j_sh_empty, j_sh_miss, j_sh_found, j_sh_tomb;
        e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
        j_sh_pr = e_jcc_rel32(c, CC_L);
        e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
        e_and32_rr(c, X_R10, X_RAX);
        e_mul3_reg(c, X_R10);
        e_shl_ri(c, X_R10, 3);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_add_rr(c, X_R10, X_R11);
        {
          uint32_t lp = (uint32_t)c->len;
          e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
          j_p_found = e_jcc_rel32(c, CC_E);
          e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
          e_test_rr(c, X_R10, X_R10);
          { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
        }
        j_p_miss = e_jmp_rel32(c);

        /* Shaped table write probe + IC population! */
        e_patch_here(c, j_sh_pr);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);		/* r11 = SJShape *sh */
        e_movzx8_rm(c, X_R10, X_R11, OFS_SHAPE_HMASK);
        e_test32_rr(c, X_R10, X_R10);
        j_sh_empty = e_jcc_rel32(c, CC_E);
        e_mov32_rr(c, X_RSI, X_RAX);
        e_and32_rr(c, X_RSI, X_R10);
        e_mov_rm(c, R_KBASE, X_R11, OFS_SHAPE_SLOTHASH);
        e_mov_rm(c, X_R11, X_R11, OFS_SHAPE_KEYS);
        {
          uint32_t lp = (uint32_t)c->len;
          e_movzx8_rm_sib(c, X_R9, R_KBASE, X_RSI, 0, 0);
          e_test32_rr(c, X_R9, X_R9);
          j_sh_miss = e_jcc_rel32(c, CC_E);
          e_sub32_ri(c, X_R9, 1);
          e_cmp_rm_sib(c, X_RDX, X_R11, X_R9, 3, 0);
          j_sh_found = e_jcc_rel32(c, CC_E);
          e_add32_ri(c, X_RSI, 1);
          e_and32_rr(c, X_RSI, X_R10);
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        }
        e_patch_here(c, j_sh_found);
        e_mov_ri32(c, X_RSI, 0);
        e_shl_ri(c, X_R9, 3);
        e_mov32_mr(c, X_R8, OFS_TIC_OFS, X_R9);
        e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_FREETOP_OFS);
        e_and32_ri(c, X_R11, 0x8000ffffu);
        e_mov32_mr(c, X_R8, OFS_TIC_HMASK, X_R11);
        e_mov_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
        e_add_rr(c, X_R10, X_R9);				/* r10 = &slots[slot] */
        e_cmp64_mi32(c, X_R10, 0, -1);
        j_sh_tomb = e_jcc_rel32(c, CC_E);
        /* Non-nil shaped slot overwrite: O(1) share with j_tsic_to_found! */
        {
          uint32_t j_to_f = e_jmp_rel32(c);
          e_patch_here(c, j_sh_tomb);
          j_sh_pr_slow = e_jmp_rel32(c);		/* -> j_tsic_to_tomb (r10=&slots[slot], rsi=0!) */
          e_patch_here(c, j_sh_empty);
          e_patch_here(c, j_sh_miss);
          e_mov_ri32(c, X_RSI, 0);
          { uint32_t j_to_m = e_jmp_rel32(c); e_patch_here(c, j_p_found);
            e_mov_rr(c, R_KBASE, X_R10);
            e_sub_rr(c, R_KBASE, X_R11);
            e_mov32_mr(c, X_R8, OFS_TIC_OFS, R_KBASE);
            e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
            e_mov32_mr(c, X_R8, OFS_TIC_HMASK, R_KBASE);
            e_patch_here(c, j_to_f);
            j_tsic_to_found = e_jmp_rel32(c);
            e_patch_here(c, j_to_m);
          }
        }
      }

      e_patch_here(c, j_p_bl0);
      e_patch_here(c, j_p_miss);
      j_tsic_to_miss = e_jmp_rel32(c);

      e_patch_here(c, j_nt);
      e_patch_here(c, j_sh_tb1);
      e_push(c, R_KBASE);
      e_mov_ri32(c, X_RSI, 0);
      j_tsic_to_notab = e_jmp_rel32(c);
    }

    e_align16(c);
    a->stubs[STUB_TSETS] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_ri32(c, X_RSI, 0);
    e_mov_ri32(c, X_R8, 0);			/* no IC ptr when entered via STUB_TSETS */
    j_notab = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);

    e_patch_here(c, j_to_body);
    e_check_prop_env_inval(c, X_RCX, X_RDX);
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_bloom0 = e_jcc_rel32(c, CC_AE);

    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_ts_sh = e_jcc_rel32(c, CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_found = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_miss = e_jmp_rel32(c);

    e_patch_here(c, j_found);
    e_patch_here(c, j_tsic_to_found);
    e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
    j_tomb = e_jcc_rel32(c, CC_E);

    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_R8, R_BASE, X_RAX, 3, 0);
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);

    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_noblack = e_jcc_rel32(c, CC_E);
    e_sar_ri(c, X_R8, 47);
    e_add32_ri(c, X_R8, 13);
    e_cmp32_ri(c, X_R8, 8);
    {
      uint32_t j_ngc = e_jcc_rel32(c, CC_A);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RCX);
      e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
      e_call_c(c, (const void *)mjit_h_barriert);
      e_patch_here(c, j_ngc);
    }
    e_patch_here(c, j_noblack);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Key absent (r10=NULL) or tombstone (r10=Node*): try inline write/insert! */
    e_patch_here(c, j_bloom0);
    e_patch_here(c, j_miss);
    e_patch_here(c, j_tsic_to_miss);
    e_mov_ri32(c, X_R10, 0);			/* r10 = NULL => new key insert */
    e_patch_here(c, j_tomb);
    e_patch_here(c, j_tsic_to_tomb);
    e_patch_here(c, j_sh_pr_slow);
    /* If table is GC-black, delegate to C (handles key + val barriers safely). */
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_black_ins = e_jcc_rel32(c, CC_NE);
    /* Check metatable: NULL, nomm(MM_newindex), or verified SJ_TAB_PROP_PROXY_BIT!
    ** Note: preserve X_R8 = SJMjitIC* (or NULL) across prop-proxy lookup for R31A-P3d pkey IC! */
    e_mov_rm(c, X_R9, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_R9, X_R9);
    j_nomt = e_jcc_rel32(c, CC_E);
    e_test8_mi(c, X_R9, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
    j_nonimm = e_jcc_rel32(c, CC_NE);
    e_test8_mi(c, X_R9, OFS_TAB_NOMM, (uint8_t)SJ_TAB_PROP_PROXY_BIT);
    j_noprop = e_jcc_rel32(c, CC_E);
    e_test8_mi(c, R_DISP, OFS_DISP_HOOKMASK,
               (uint8_t)(LUA_MASKCALL|LUA_MASKRET|LUA_MASKLINE|LUA_MASKCOUNT));
    j_pp_s1 = e_jcc_rel32(c, CC_NE);
    e_cmp8_mi(c, R_DISP, OFS_DISP_PROP_OK, 0);
    j_pp_s2 = e_jcc_rel32(c, CC_E);
    e_mov_rm(c, X_R9, R_DISP, OFS_DISP_PROP_PKEY);
    e_test_rr(c, X_R9, X_R9);
    j_pp_s3 = e_jcc_rel32(c, CC_E);
    /* Lookup ptab = rawget(t, pkey) (r9 = pkey, rcx = t, r8 = ic|0, preserve r10!). */
    {
      uint32_t j_pp_sh_gotval = 0, j_pp_t_sh_m1 = 0, j_pp_t_sh_m2 = 0, j_pp_t_sh_big = 0;
      e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
      j_pp_t_sh = e_jcc_rel32(c, CC_L);
      e_mov_ri64(c, X_R11, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R11, X_R9);			/* r11 = tagged pkey */
      /* R31A-P3d: Fast pkey ("_") IC check using unused ic->mt_hmask / ic->mt_node_ofs! */
      {
        uint32_t j_pic_miss1, j_pic_miss2, j_pic_miss3, j_pic_hit, j_noic;
        e_test_rr(c, X_R8, X_R8);
        j_pic_miss1 = e_jcc_rel32(c, CC_E);
        e_mov32_rm(c, R_KBASE, X_R8, OFS_TIC_MT_HMASK);
        e_test32_rr(c, R_KBASE, R_KBASE);
        j_pic_miss2 = e_jcc_rel32(c, CC_E);
        e_cmp32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
        j_pic_miss3 = e_jcc_rel32(c, CC_NE);
        e_mov32_rm(c, R_KBASE, X_R8, OFS_TIC_MT_OFS);
        e_add_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
        e_cmp_rm(c, X_R11, R_KBASE, OFS_NODE_KEY);
        j_pic_hit = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_pic_miss1);
        e_patch_here(c, j_pic_miss2);
        e_patch_here(c, j_pic_miss3);
        /* Slow pkey hash probe on t. */
        e_mov32_rm(c, X_R9, X_R9, OFS_STR_SID);
        e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
        e_and32_rr(c, R_KBASE, X_R9);
        e_mul3_reg(c, R_KBASE);
        e_shl_ri(c, R_KBASE, 3);
        e_add_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
        {
          uint32_t lp = (uint32_t)c->len;
          e_cmp_rm(c, X_R11, R_KBASE, OFS_NODE_KEY);
          j_pp_gotpt = e_jcc_rel32(c, CC_E);
          e_mov_rm(c, R_KBASE, R_KBASE, OFS_NODE_NEXT);
          e_test_rr(c, R_KBASE, R_KBASE);
          { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
        }
        j_pp_nopt = e_jmp_rel32(c);
        e_patch_here(c, j_pp_gotpt);
        /* Populate pkey IC if ic != NULL. */
        e_test_rr(c, X_R8, X_R8);
        j_noic = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_mov_rr(c, X_R9, R_KBASE);
        e_sub_rr(c, X_R9, X_R11);
        e_mov32_mr(c, X_R8, OFS_TIC_MT_OFS, X_R9);
        e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_HMASK);
        e_mov32_mr(c, X_R8, OFS_TIC_MT_HMASK, X_R9);
        e_patch_here(c, j_noic);
        e_patch_here(c, j_pic_hit);
      }
      e_mov_rm(c, R_KBASE, R_KBASE, OFS_NODE_VAL);
      j_pp_sh_gotval = e_jmp_rel32(c);

      /* R34A: Shaped table t -> O(1) inline_keys[0..7] lookup for pkey! */
      e_patch_here(c, j_pp_t_sh);
      e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
      e_movzx8_rm(c, X_R11, R_KBASE, OFS_SHAPE_HMASK);
      e_test32_rr(c, X_R11, X_R11);
      j_pp_t_sh_m1 = e_jcc_rel32(c, CC_E);
      e_mov32_rm(c, X_R8, X_R9, OFS_STR_SID);
      e_and32_rr(c, X_R8, X_R11);
      {
        uint32_t lp = (uint32_t)c->len;
        uint32_t j_hit;
        e_mov_rm(c, X_R11, R_KBASE, OFS_SHAPE_SLOTHASH);
        e_movzx8_rm_sib(c, X_R11, X_R11, X_R8, 0, 0);
        e_test32_rr(c, X_R11, X_R11);
        j_pp_t_sh_m2 = e_jcc_rel32(c, CC_E);
        e_sub32_ri(c, X_R11, 1);
        e_cmp32_ri(c, X_R11, 8);
        j_pp_t_sh_big = e_jcc_rel32(c, CC_AE);
        e_cmp_rm_sib(c, X_R9, R_KBASE, X_R11, 3, OFS_SHAPE_INLINE0);
        j_hit = e_jcc_rel32(c, CC_E);
        e_add32_ri(c, X_R8, 1);
        e_movzx8_rm(c, X_R11, R_KBASE, OFS_SHAPE_HMASK);
        e_and32_rr(c, X_R8, X_R11);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        e_patch_here(c, j_hit);
      }
      e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_ARRAY);
      e_mov_rm_sib(c, R_KBASE, R_KBASE, X_R11, 3, 0);
      e_patch_here(c, j_pp_sh_gotval);
      /* Reuse j_pp_t_sh as combined slow-bail jump for shaped pkey miss/slot>=8! */
      {
        uint32_t j_ok = e_jmp_rel32(c);
        e_patch_here(c, j_pp_t_sh_m1);
        e_patch_here(c, j_pp_t_sh_m2);
        e_patch_here(c, j_pp_t_sh_big);
        j_pp_t_sh = e_jmp_rel32(c);
        e_patch_here(c, j_ok);
      }
    }
    j_pp_pt_notab = e_check_tp_clear(c, R_KBASE, X_R11, LJ_TTAB);
    e_cmp64_mi32(c, R_KBASE, OFS_TAB_MT, 0);
    j_pp_pt_mt = e_jcc_rel32(c, CC_NE);
    e_mov32_rm(c, X_R11, R_KBASE, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R11, X_RAX);
    {
      /* R31A-P3d + R34A: Inline ptab[key] probe (hash OR shaped) on bloom bit hit! */
      uint32_t j_pp_bl0 = e_jcc_rel32(c, CC_AE);	/* jnc => definitely no setter! */
      uint32_t j_pp_h0, j_pp_kfound, j_pp_notfound;
      uint32_t j_pp_pt_sh_empty, j_pp_pt_sh_miss, j_pp_pt_sh_big, j_pp_pt_sh_setter;
      e_cmp32_mi(c, R_KBASE, OFS_TAB_FREETOP_OFS, 0);
      j_pp_pt_sh = e_jcc_rel32(c, CC_L);
      e_mov32_rm(c, X_R8, R_KBASE, OFS_TAB_HMASK);
      e_test32_rr(c, X_R8, X_R8);
      j_pp_h0 = e_jcc_rel32(c, CC_E);
      e_and32_rr(c, X_R8, X_RAX);
      e_mul3_reg(c, X_R8);
      e_shl_ri(c, X_R8, 3);
      e_add_rm(c, X_R8, R_KBASE, OFS_TAB_NODE);
      e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R9, X_RDX);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R8, OFS_NODE_KEY);
        j_pp_kfound = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R8, X_R8, OFS_NODE_NEXT);
        e_test_rr(c, X_R8, X_R8);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_pp_notfound = e_jmp_rel32(c);		/* bloom FP: absent in ptab! */
      e_patch_here(c, j_pp_kfound);
      e_cmp64_mi32(c, X_R8, OFS_NODE_VAL, -1);	/* tombstone nil => no setter! */
      j_pp_pt_bl = e_jcc_rel32(c, CC_NE);	/* real setter exists => C slow path */
      {
        uint32_t j_pp_skip_sh = e_jmp_rel32(c);
        e_patch_here(c, j_pp_pt_sh);
        e_mov_rm(c, X_R9, R_KBASE, OFS_TAB_NODE);
        e_movzx8_rm(c, X_R8, X_R9, OFS_SHAPE_HMASK);
        e_test32_rr(c, X_R8, X_R8);
        j_pp_pt_sh_empty = e_jcc_rel32(c, CC_E);
        e_mov32_rr(c, X_R11, X_RAX);
        e_and32_rr(c, X_R11, X_R8);
        {
          uint32_t lp = (uint32_t)c->len;
          uint32_t j_hit;
          e_mov_rm(c, X_R8, X_R9, OFS_SHAPE_SLOTHASH);
          e_movzx8_rm_sib(c, X_R8, X_R8, X_R11, 0, 0);
          e_test32_rr(c, X_R8, X_R8);
          j_pp_pt_sh_miss = e_jcc_rel32(c, CC_E);
          e_sub32_ri(c, X_R8, 1);
          e_cmp32_ri(c, X_R8, 8);
          j_pp_pt_sh_big = e_jcc_rel32(c, CC_AE);
          e_cmp_rm_sib(c, X_RDX, X_R9, X_R8, 3, OFS_SHAPE_INLINE0);
          j_hit = e_jcc_rel32(c, CC_E);
          e_add32_ri(c, X_R11, 1);
          e_movzx8_rm(c, X_R8, X_R9, OFS_SHAPE_HMASK);
          e_and32_rr(c, X_R11, X_R8);
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
          e_patch_here(c, j_hit);
        }
        e_mov_rm(c, X_R9, R_KBASE, OFS_TAB_ARRAY);
        e_cmp64_mi32_sib(c, X_R9, X_R8, 3, 0, -1);
        j_pp_pt_sh_setter = e_jcc_rel32(c, CC_NE);
        {
          uint32_t j_pp_sh_ok = e_jmp_rel32(c);
          e_patch_here(c, j_pp_pt_sh_big);
          e_patch_here(c, j_pp_pt_sh_setter);
          j_pp_pt_sh = e_jmp_rel32(c);		/* real setter / slot>=8 -> C slow */
          e_patch_here(c, j_pp_sh_ok);
        }
        e_patch_here(c, j_pp_skip_sh);
      }
      e_patch_here(c, j_pp_bl0);
      e_patch_here(c, j_pp_h0);
      e_patch_here(c, j_pp_notfound);
      e_patch_here(c, j_pp_pt_sh_empty);
      e_patch_here(c, j_pp_pt_sh_miss);
    }

    /* Raw write/insert authorized! Load val into r8. */
    e_patch_here(c, j_nomt);
    e_patch_here(c, j_nonimm);
    e_mov32_rr(c, X_R8, X_RDI);
    e_and32_ri(c, X_R8, 0xffu);
    e_mov_rm_sib(c, X_R8, R_BASE, X_R8, 3, 0);	/* r8 = value to store */
    e_test_rr(c, X_R10, X_R10);
    j_newkey = e_jcc_rel32(c, CC_E);
    /* Tombstone reuse: key already present & bloom bit already set! */
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Brand-new string key insert into non-black table! */
    e_patch_here(c, j_newkey);
    e_cmp_ri(c, X_R8, -1);			/* storing nil to missing key = no-op! */
    j_nilnoop = e_jcc_rel32(c, CC_E);
    e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
    e_test32_rr(c, X_R11, X_R11);
    j_hmask0 = e_jcc_rel32(c, CC_E);
    e_mov_rm(c, R_KBASE, R_DISP, OFS_DISP_REGISTRY);
    e_cleartp(c, R_KBASE);
    e_cmp_rr(c, R_KBASE, X_RCX);
    j_isreg = e_jcc_rel32(c, CC_E);
    /* Compute mainpos r11 = &t->node[sid & hmask]. */
    e_and32_rr(c, X_R11, X_RAX);
    e_mul3_reg(c, X_R11);
    e_shl_ri(c, X_R11, 3);
    e_add_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
    e_cmp64_mi32(c, X_R11, OFS_NODE_VAL, -1);
    j_occ_mp = e_jcc_rel32(c, CC_NE);
    e_cmp64_mi32(c, X_R11, OFS_NODE_KEY, -1);
    j_key_nonnil = e_jcc_rel32(c, CC_NE);
    /* Empty mainpos slot: write key, val, bloom, nomm=0! */
    e_mov_ri64(c, X_R9, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_R9, X_RDX);
    e_mov_mr(c, X_R11, OFS_NODE_KEY, X_R9);
    e_mov_mr(c, X_R11, OFS_NODE_VAL, X_R8);
    e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_BLOOM);
    e_bts32_rr(c, X_R9, X_RAX);
    e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, X_R9);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_patch_here(c, j_nilnoop);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Occupied mainpos: non-evicting same-mainpos string collision fast-path! */
    e_patch_here(c, j_occ_mp);
    e_mov_rm(c, X_R9, X_R11, OFS_NODE_KEY);
    e_mov_rr(c, R_KBASE, X_R9);
    e_sar_ri(c, R_KBASE, 47);
    e_cmp32_ri(c, R_KBASE, (int32_t)LJ_TSTR);
    j_col_notstr = e_jcc_rel32(c, CC_NE);
    e_cleartp(c, X_R9);
    e_mov32_rm(c, X_R9, X_R9, OFS_STR_SID);
    e_xor32_rr(c, X_R9, X_RAX);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
    e_test32_rr(c, X_R9, R_KBASE);
    j_col_diffmp = e_jcc_rel32(c, CC_NE);
    e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_FREETOP_OFS);
    e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_test32_rr(c, X_R9, X_R9);
      j_col_full = e_jcc_rel32(c, CC_E);
      e_sub32_ri(c, X_R9, (int32_t)sizeof(Node));
      e_cmp64_mi32_sib(c, R_KBASE, X_R9, 0, OFS_NODE_KEY, -1);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_mov32_mr(c, X_RCX, OFS_TAB_FREETOP_OFS, X_R9);
    e_add_rr(c, X_R9, R_KBASE);			/* r9 = freenode */
    e_mov_rm(c, R_KBASE, X_R11, OFS_NODE_NEXT);
    e_mov_mr(c, X_R9, OFS_NODE_NEXT, R_KBASE);
    e_mov_mr(c, X_R11, OFS_NODE_NEXT, X_R9);
    e_mov_ri64(c, R_KBASE, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, R_KBASE, X_RDX);
    e_mov_mr(c, X_R9, OFS_NODE_KEY, R_KBASE);
    e_mov_mr(c, X_R9, OFS_NODE_VAL, X_R8);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_BLOOM);
    e_bts32_rr(c, R_KBASE, X_RAX);
    e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, R_KBASE);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* R31A-P3d: Direct Brent/rehash fast insert for authorized raw string key writes
    ** (skips full mjit_h_tsets re-decode + metatable/prop-proxy re-validation!).
    ** Save val in callee-saved R_KBASE (already pushed on entry) to keep exact CFA = rsp+16! */
    e_patch_here(c, j_hmask0);
    e_patch_here(c, j_key_nonnil);
    e_patch_here(c, j_col_notstr);
    e_patch_here(c, j_col_diffmp);
    e_patch_here(c, j_col_full);
    e_mov_rr(c, R_KBASE, X_R8);			/* callee-saved rbp = TValue val */
    e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, X_RCX);
    e_mov_rr(c, R_ARG3, X_RDX);
    e_call_c(c, (const void *)lj_tab_setstr);
    e_mov_mr(c, X_RAX, 0, R_KBASE);
    e_pop(c, R_KBASE);
    e_ret(c);

    e_patch_here(c, j_notab);
    e_patch_here(c, j_ts_sh);
    e_patch_here(c, j_pp_t_sh);
    e_patch_here(c, j_pp_pt_sh);
    e_patch_here(c, j_tsic_to_notab);
    e_patch_here(c, j_black_ins);
    e_patch_here(c, j_noprop);
    e_patch_here(c, j_pp_s1);
    e_patch_here(c, j_pp_s2);
    e_patch_here(c, j_pp_s3);
    e_patch_here(c, j_pp_nopt);
    e_patch_here(c, j_pp_pt_notab);
    e_patch_here(c, j_pp_pt_mt);
    e_patch_here(c, j_pp_pt_bl);
    e_patch_here(c, j_isreg);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG5, X_RAX);
    e_mov_rr(c, R_ARG4, X_RDX);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_or32_rr(c, R_ARG3, X_RSI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tsets);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TGETV: edi = ins, esi = pc_idx + 1                               */
  /*   Handles BOTH integer array keys AND dynamic string keys natively!  */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_s1, j_not_num, j_s3, j_s4, j_s5, j_s6, j_tgetv_sh;
    uint32_t j_not_str, j_bloom0, j_found, j_miss, j_val_nil, j_has_mt;
    e_align16(c);
    a->stubs[STUB_TGETV] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    /* rb = ins >> 24, rc = (ins >> 16) & 0xff, ra = (ins >> 8) & 0xff */
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 24);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RAX, 3, 0);
    j_s1 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_RDX, R_BASE, X_RAX, 3, 0);
    j_not_num = e_check_num_reg(c, X_RDX, X_R11);
    /* Fast path 1: Integer array lookup. */
    e_movq_xr(c, 0, X_RDX);
    e_cvttsd2si32_rx(c, X_RDX, 0);
    e_cvtsi2sd32_xr(c, 1, X_RDX);
    e_ucomisd_xx(c, 0, 1);
    j_s3 = e_jcc_rel32(c, CC_NE);
    e_test32_rr(c, X_RDX, X_RDX);
    j_s4 = e_jcc_rel32(c, CC_E);
    e_cmp32_rm(c, X_RDX, X_RCX, OFS_TAB_ASIZE);
    j_s5 = e_jcc_rel32(c, CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_R8, X_R8, X_RDX, 3, 0);
    e_cmp_ri(c, X_R8, -1);
    j_s6 = e_jcc_rel32(c, CC_E);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Fast path 2: Dynamic string key lookup (t[name], listeners[event]!). */
    e_patch_here(c, j_not_num);
    /* R11 already holds (int64_t)RDX >> 47 from e_check_num_reg! */
    e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
    j_not_str = e_jcc_rel32(c, CC_NE);
    e_mov_rr(c, X_R9, X_RDX);			/* r9 = tagged LJ_TSTR|GCstr* */
    e_cleartp(c, X_RDX);			/* rdx = GCstr* */
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_bloom0 = e_jcc_rel32(c, CC_AE);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_tgetv_sh = e_jcc_rel32(c, CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_found = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_miss = e_jmp_rel32(c);

    e_patch_here(c, j_found);
    e_mov_rm(c, X_R8, X_R10, OFS_NODE_VAL);
    e_cmp_ri(c, X_R8, -1);
    j_val_nil = e_jcc_rel32(c, CC_E);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* String miss/nil: walk multi-hop self-indexing OOP metatable chain in pure x64! */
    e_patch_here(c, j_bloom0);
    e_patch_here(c, j_miss);
    e_patch_here(c, j_val_nil);
    e_mov_ri32(c, R_KBASE, 8);
    {
      uint32_t lp_mt = (uint32_t)c->len;
      uint32_t j_mt_null, j_mt_nomm, j_mt_depth, j_mt_bl0, j_mt_hit, j_mt_miss, j_mt_nil;
      e_mov_rm(c, X_RCX, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_RCX, X_RCX);
      j_mt_null = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_RCX, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      j_mt_nomm = e_jcc_rel32(c, CC_NE);
      e_test8_mi(c, X_RCX, OFS_TAB_NOMM, (uint8_t)SJ_TAB_SELFIDX_BIT);
      j_has_mt = e_jcc_rel32(c, CC_E);
      e_sub32_ri(c, R_KBASE, 1);
      j_mt_depth = e_jcc_rel32(c, CC_E);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_mt_bl0 = e_jcc_rel32(c, CC_AE);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_mt_hit = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_mt_miss = e_jmp_rel32(c);
      e_patch_here(c, j_mt_hit);
      e_mov_rm(c, X_R8, X_R10, OFS_NODE_VAL);
      e_cmp_ri(c, X_R8, -1);
      j_mt_nil = e_jcc_rel32(c, CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_shr32_ri(c, X_RAX, 8);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
      e_pop(c, R_KBASE);
      e_ret(c);
      e_patch_here(c, j_mt_bl0);
      e_patch_here(c, j_mt_miss);
      e_patch_here(c, j_mt_nil);
      { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp_mt); }

      e_patch_here(c, j_mt_null);
      e_patch_here(c, j_mt_nomm);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_shr32_ri(c, X_RAX, 8);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_mt_depth);
    }

    /* Fast path 3: Dynamic GC-object key lookup (t[inst], listeners[self]!). */
    e_patch_here(c, j_not_str);
    {
      uint32_t j_gc_s1, j_gc_s2, j_gc_s3, j_gc_empty, j_gc_found, j_gc_nil, j_gc_ret_nil;
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TUDATA);
      j_gc_s1 = e_jcc_rel32(c, CC_L);
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
      j_gc_s2 = e_jcc_rel32(c, CC_GE);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_test32_rr(c, X_R10, X_R10);
      j_gc_empty = e_jcc_rel32(c, CC_E);
      /* Exact hashgcref / hashrot(lo=r9d, hi=eax) matching lj_tab.h */
      e_mov32_rr(c, X_R9, X_RDX);
      e_mov_rr(c, X_RAX, X_RDX);
      e_shr_ri(c, X_RAX, 32);
      e_xor32_rr(c, X_R9, X_RAX);
      e_rol32_ri(c, X_RAX, 14);
      e_sub32_rr(c, X_R9, X_RAX);
      e_rol32_ri(c, X_RAX, 5);
      e_xor32_rr(c, X_RAX, X_R9);
      e_rol32_ri(c, X_R9, 13);
      e_sub32_rr(c, X_RAX, X_R9);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_RDX, X_R10, OFS_NODE_KEY);
        j_gc_found = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_gc_nil = e_jmp_rel32(c);

      e_patch_here(c, j_gc_found);
      e_mov_rm(c, X_R8, X_R10, OFS_NODE_VAL);
      e_cmp_ri(c, X_R8, -1);
      {
        uint32_t j_val_ok = e_jcc_rel32(c, CC_NE);
        uint32_t j_go_empty = e_jmp_rel32(c);
        e_patch_here(c, j_val_ok);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_shr32_ri(c, X_RAX, 8);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
        e_pop(c, R_KBASE);
        e_ret(c);
        e_patch_here(c, j_go_empty);
      }

      e_patch_here(c, j_gc_empty);
      e_patch_here(c, j_gc_nil);
      e_mov_rm(c, X_R10, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R10, X_R10);
      j_gc_ret_nil = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_R10, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      j_gc_s3 = e_jcc_rel32(c, CC_E);
      e_patch_here(c, j_gc_ret_nil);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_shr32_ri(c, X_RAX, 8);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_gc_s1);
      e_patch_here(c, j_gc_s2);
      e_patch_here(c, j_gc_s3);
    }

    e_patch_here(c, j_s1);
    e_patch_here(c, j_tgetv_sh);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_patch_here(c, j_s6);
    e_patch_here(c, j_has_mt);
    e_compute_pc_ptr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tget);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TSETV: edi = ins, esi = pc_idx + 1                               */
  /*   Handles integer array overwrite + string overwrite/tombstone/insert*/
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_s1, j_not_num, j_s3, j_s4, j_s5, j_s6, j_noblack, j_tsetv_sh;
    uint32_t j_not_str, j_bloom0, j_found, j_miss, j_tomb, j_noblack2;
    uint32_t j_tv_hasmt, j_tv_black, j_tv_newkey, j_tv_nilnoop, j_tv_hmask0;
    uint32_t j_tv_isreg, j_tv_occ_mp, j_tv_keynn, j_tv_cnotstr, j_tv_cdiffmp, j_tv_cfull;
    e_align16(c);
    a->stubs[STUB_TSETV] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 24);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RAX, 3, 0);
    j_s1 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_RDX, R_BASE, X_RAX, 3, 0);
    j_not_num = e_check_num_reg(c, X_RDX, X_R11);
    /* Fast path 1: Integer array overwrite. */
    e_movq_xr(c, 0, X_RDX);
    e_cvttsd2si32_rx(c, X_RDX, 0);
    e_cvtsi2sd32_xr(c, 1, X_RDX);
    e_ucomisd_xx(c, 0, 1);
    j_s3 = e_jcc_rel32(c, CC_NE);
    e_test32_rr(c, X_RDX, X_RDX);
    j_s4 = e_jcc_rel32(c, CC_E);
    e_cmp32_rm(c, X_RDX, X_RCX, OFS_TAB_ASIZE);
    j_s5 = e_jcc_rel32(c, CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_RAX, X_R8, X_RDX, 3, 0);
    e_cmp_ri(c, X_RAX, -1);
    {
      uint32_t j_arr_nonnil = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R11, X_R11);
      {
        uint32_t j_arr_nomt = e_jcc_rel32(c, CC_E);
        e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
        j_s6 = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_arr_nomt);
      }
      e_patch_here(c, j_arr_nonnil);
    }
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_R9, R_BASE, X_RAX, 3, 0);
    e_mov_mr_sib(c, X_R8, X_RDX, 3, 0, X_R9);
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_noblack = e_jcc_rel32(c, CC_E);
    e_sar_ri(c, X_R9, 47);
    e_add32_ri(c, X_R9, 13);
    e_cmp32_ri(c, X_R9, 8);
    {
      uint32_t j_ngc = e_jcc_rel32(c, CC_A);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RCX);
      e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
      e_call_c(c, (const void *)mjit_h_barriert);
      e_patch_here(c, j_ngc);
    }
    e_patch_here(c, j_noblack);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Fast path 2: Dynamic string key overwrite / tombstone / new-key insert! */
    e_patch_here(c, j_not_num);
    e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
    j_not_str = e_jcc_rel32(c, CC_NE);
    e_mov_rr(c, X_R9, X_RDX);
    e_cleartp(c, X_RDX);
    e_check_prop_env_inval(c, X_RCX, X_RDX);
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    j_bloom0 = e_jcc_rel32(c, CC_AE);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    j_tsetv_sh = e_jcc_rel32(c, CC_L);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
    e_and32_rr(c, X_R10, X_RAX);
    e_mul3_reg(c, X_R10);
    e_shl_ri(c, X_R10, 3);
    e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
      j_found = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
      e_test_rr(c, X_R10, X_R10);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    j_miss = e_jmp_rel32(c);

    e_patch_here(c, j_found);
    e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
    j_tomb = e_jcc_rel32(c, CC_E);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_R8, R_BASE, X_RAX, 3, 0);
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_noblack2 = e_jcc_rel32(c, CC_E);
    e_sar_ri(c, X_R8, 47);
    e_add32_ri(c, X_R8, 13);
    e_cmp32_ri(c, X_R8, 8);
    {
      uint32_t j_ngc = e_jcc_rel32(c, CC_A);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RCX);
      e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
      e_call_c(c, (const void *)mjit_h_barriert);
      e_patch_here(c, j_ngc);
    }
    e_patch_here(c, j_noblack2);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Plain / no-__newindex table inline tombstone reuse & new string key insert! */
    e_patch_here(c, j_bloom0);
    e_patch_here(c, j_miss);
    e_mov_ri32(c, X_R10, 0);
    e_patch_here(c, j_tomb);
    e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_R11, X_R11);
    {
      uint32_t j_tv_nomt = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
      j_tv_hasmt = e_jcc_rel32(c, CC_E);
      e_patch_here(c, j_tv_nomt);
    }
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_tv_black = e_jcc_rel32(c, CC_NE);
    e_mov32_rr(c, X_R8, X_RDI);
    e_shr32_ri(c, X_R8, 8);
    e_and32_ri(c, X_R8, 0xffu);
    e_mov_rm_sib(c, X_R8, R_BASE, X_R8, 3, 0);
    e_test_rr(c, X_R10, X_R10);
    j_tv_newkey = e_jcc_rel32(c, CC_E);
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    e_patch_here(c, j_tv_newkey);
    e_cmp_ri(c, X_R8, -1);
    j_tv_nilnoop = e_jcc_rel32(c, CC_E);
    e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
    e_test32_rr(c, X_R11, X_R11);
    j_tv_hmask0 = e_jcc_rel32(c, CC_E);
    e_mov_rm(c, R_KBASE, R_DISP, OFS_DISP_REGISTRY);
    e_cleartp(c, R_KBASE);
    e_cmp_rr(c, R_KBASE, X_RCX);
    j_tv_isreg = e_jcc_rel32(c, CC_E);
    e_and32_rr(c, X_R11, X_RAX);
    e_mul3_reg(c, X_R11);
    e_shl_ri(c, X_R11, 3);
    e_add_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
    e_cmp64_mi32(c, X_R11, OFS_NODE_VAL, -1);
    j_tv_occ_mp = e_jcc_rel32(c, CC_NE);
    e_cmp64_mi32(c, X_R11, OFS_NODE_KEY, -1);
    j_tv_keynn = e_jcc_rel32(c, CC_NE);
    e_mov_mr(c, X_R11, OFS_NODE_KEY, X_R9);
    e_mov_mr(c, X_R11, OFS_NODE_VAL, X_R8);
    e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_BLOOM);
    e_bts32_rr(c, X_R9, X_RAX);
    e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, X_R9);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_patch_here(c, j_tv_nilnoop);
    e_pop(c, R_KBASE);
    e_ret(c);

    e_patch_here(c, j_tv_occ_mp);
    e_mov_rm(c, X_R10, X_R11, OFS_NODE_KEY);
    e_mov_rr(c, R_KBASE, X_R10);
    e_sar_ri(c, R_KBASE, 47);
    e_cmp32_ri(c, R_KBASE, (int32_t)LJ_TSTR);
    j_tv_cnotstr = e_jcc_rel32(c, CC_NE);
    e_cleartp(c, X_R10);
    e_mov32_rm(c, X_R10, X_R10, OFS_STR_SID);
    e_xor32_rr(c, X_R10, X_RAX);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
    e_test32_rr(c, X_R10, R_KBASE);
    j_tv_cdiffmp = e_jcc_rel32(c, CC_NE);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_FREETOP_OFS);
    e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
    {
      uint32_t lp = (uint32_t)c->len;
      e_test32_rr(c, X_R10, X_R10);
      j_tv_cfull = e_jcc_rel32(c, CC_E);
      e_sub32_ri(c, X_R10, (int32_t)sizeof(Node));
      e_cmp64_mi32_sib(c, R_KBASE, X_R10, 0, OFS_NODE_KEY, -1);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_mov32_mr(c, X_RCX, OFS_TAB_FREETOP_OFS, X_R10);
    e_add_rr(c, X_R10, R_KBASE);
    e_mov_rm(c, R_KBASE, X_R11, OFS_NODE_NEXT);
    e_mov_mr(c, X_R10, OFS_NODE_NEXT, R_KBASE);
    e_mov_mr(c, X_R11, OFS_NODE_NEXT, X_R10);
    e_mov_mr(c, X_R10, OFS_NODE_KEY, X_R9);
    e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
    e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_BLOOM);
    e_bts32_rr(c, R_KBASE, X_RAX);
    e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, R_KBASE);
    e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* Fast path 3: Dynamic GC-object key overwrite / nil-delete / empty-mainpos insert! */
    e_patch_here(c, j_not_str);
    {
      uint32_t j_g_s1, j_g_s2, j_g_h0, j_g_found, j_g_miss, j_g_tomb;
      uint32_t j_g_hasmt, j_g_newkey, j_g_nilnoop, j_g_isreg, j_g_occ, j_g_knn;
      uint32_t j_g_noblack, j_g_bar_tail1, j_g_bar_tail2;
      uint32_t j_g_cns1, j_g_cns2, j_g_cdiffmp, j_g_cfull;
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TUDATA);
      j_g_s1 = e_jcc_rel32(c, CC_L);
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
      j_g_s2 = e_jcc_rel32(c, CC_GE);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_test32_rr(c, X_R10, X_R10);
      j_g_h0 = e_jcc_rel32(c, CC_E);
      /* Exact hashgcref / hashrot(lo=r9d, hi=eax) */
      e_mov32_rr(c, X_R9, X_RDX);
      e_mov_rr(c, X_RAX, X_RDX);
      e_shr_ri(c, X_RAX, 32);
      e_xor32_rr(c, X_R9, X_RAX);
      e_rol32_ri(c, X_RAX, 14);
      e_sub32_rr(c, X_R9, X_RAX);
      e_rol32_ri(c, X_RAX, 5);
      e_xor32_rr(c, X_RAX, X_R9);
      e_rol32_ri(c, X_R9, 13);
      e_sub32_rr(c, X_RAX, X_R9);			/* eax = hash */
      e_mov_rr(c, X_R9, X_RDX);				/* r9 = tagged key */
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      e_mov_rr(c, X_R11, X_R10);			/* r11 = mainpos */
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_g_found = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_g_miss = e_jmp_rel32(c);

      /* Existing key overwrite (e.g. listeners[self] = nil in RemoveAllEventCallbacks!). */
      e_patch_here(c, j_g_found);
      e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
      j_g_tomb = e_jcc_rel32(c, CC_E);
      e_mov32_rr(c, X_RAX, X_RDI);
      e_shr32_ri(c, X_RAX, 8);
      e_and32_ri(c, X_RAX, 0xffu);
      e_mov_rm_sib(c, X_R8, R_BASE, X_RAX, 3, 0);
      e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      j_g_noblack = e_jcc_rel32(c, CC_E);
      e_sar_ri(c, X_R8, 47);
      e_add32_ri(c, X_R8, 13);
      e_cmp32_ri(c, X_R8, 8);
      {
        uint32_t j_nb = e_jcc_rel32(c, CC_A);
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_RCX);
        e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
        e_call_c(c, (const void *)mjit_h_barriert);
        e_patch_here(c, j_nb);
      }
      e_patch_here(c, j_g_noblack);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Tombstone reuse, empty-mainpos, or collision-chain GC-key insert (with black barrier!). */
      e_patch_here(c, j_g_miss);
      e_mov_ri32(c, X_R10, 0);
      e_patch_here(c, j_g_tomb);
      e_mov_rm(c, X_RDX, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_RDX, X_RDX);
      {
        uint32_t j_nm = e_jcc_rel32(c, CC_E);
        e_test8_mi(c, X_RDX, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
        j_g_hasmt = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_nm);
      }
      e_mov32_rr(c, X_R8, X_RDI);
      e_shr32_ri(c, X_R8, 8);
      e_and32_ri(c, X_R8, 0xffu);
      e_mov_rm_sib(c, X_R8, R_BASE, X_R8, 3, 0);
      e_test_rr(c, X_R10, X_R10);
      j_g_newkey = e_jcc_rel32(c, CC_E);
      e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);
      e_cmp_ri(c, X_R8, -1);
      j_g_bar_tail1 = e_jcc_rel32(c, CC_NE);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_g_newkey);
      e_cmp_ri(c, X_R8, -1);
      j_g_nilnoop = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, R_KBASE, R_DISP, OFS_DISP_REGISTRY);
      e_cleartp(c, R_KBASE);
      e_cmp_rr(c, R_KBASE, X_RCX);
      j_g_isreg = e_jcc_rel32(c, CC_E);
      /* r11 still holds mainpos, eax holds hashgcref(key), r9 holds tagged key! */
      e_cmp64_mi32(c, X_R11, OFS_NODE_VAL, -1);
      j_g_occ = e_jcc_rel32(c, CC_NE);
      e_cmp64_mi32(c, X_R11, OFS_NODE_KEY, -1);
      j_g_knn = e_jcc_rel32(c, CC_NE);
      e_mov_mr(c, X_R11, OFS_NODE_KEY, X_R9);
      e_mov_mr(c, X_R11, OFS_NODE_VAL, X_R8);
      j_g_bar_tail2 = e_jmp_rel32(c);

      /* R30A-P4.2: GC-key collision-chain insert when occupant shares mainpos! */
      e_patch_here(c, j_g_occ);
      e_mov_rm(c, X_R10, X_R11, OFS_NODE_KEY);
      e_mov_rr(c, R_KBASE, X_R10);
      e_sar_ri(c, R_KBASE, 47);
      e_cmp32_ri(c, R_KBASE, (int32_t)LJ_TUDATA);
      j_g_cns1 = e_jcc_rel32(c, CC_L);
      e_cmp32_ri(c, R_KBASE, (int32_t)LJ_TSTR);
      j_g_cns2 = e_jcc_rel32(c, CC_GE);
      /* hashgcref(occ_key) -> edx */
      e_mov_rr(c, X_RDX, X_R10);
      e_shr_ri(c, X_RDX, 32);
      e_mov32_rr(c, X_R10, X_R10);
      e_xor32_rr(c, X_R10, X_RDX);
      e_rol32_ri(c, X_RDX, 14);
      e_sub32_rr(c, X_R10, X_RDX);
      e_rol32_ri(c, X_RDX, 5);
      e_xor32_rr(c, X_RDX, X_R10);
      e_rol32_ri(c, X_R10, 13);
      e_sub32_rr(c, X_RDX, X_R10);
      e_xor32_rr(c, X_RDX, X_RAX);
      e_mov32_rm(c, R_KBASE, X_RCX, OFS_TAB_HMASK);
      e_test32_rr(c, X_RDX, R_KBASE);
      j_g_cdiffmp = e_jcc_rel32(c, CC_NE);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_FREETOP_OFS);
      e_mov_rm(c, R_KBASE, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_test32_rr(c, X_R10, X_R10);
        j_g_cfull = e_jcc_rel32(c, CC_E);
        e_sub32_ri(c, X_R10, (int32_t)sizeof(Node));
        e_cmp64_mi32_sib(c, R_KBASE, X_R10, 0, OFS_NODE_KEY, -1);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      e_mov32_mr(c, X_RCX, OFS_TAB_FREETOP_OFS, X_R10);
      e_add_rr(c, X_R10, R_KBASE);
      e_mov_rm(c, R_KBASE, X_R11, OFS_NODE_NEXT);
      e_mov_mr(c, X_R10, OFS_NODE_NEXT, R_KBASE);
      e_mov_mr(c, X_R11, OFS_NODE_NEXT, X_R10);
      e_mov_mr(c, X_R10, OFS_NODE_KEY, X_R9);
      e_mov_mr(c, X_R10, OFS_NODE_VAL, X_R8);

      e_patch_here(c, j_g_bar_tail1);
      e_patch_here(c, j_g_bar_tail2);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      {
        uint32_t j_nb = e_jcc_rel32(c, CC_E);
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_RCX);
        e_call_c(c, (const void *)mjit_h_anybarriert);
        e_patch_here(c, j_nb);
      }
      e_patch_here(c, j_g_nilnoop);
      e_pop(c, R_KBASE);
      e_ret(c);

      e_patch_here(c, j_g_s1);
      e_patch_here(c, j_g_s2);
      e_patch_here(c, j_g_h0);
      e_patch_here(c, j_g_hasmt);
      e_patch_here(c, j_g_isreg);
      e_patch_here(c, j_g_knn);
      e_patch_here(c, j_g_cns1);
      e_patch_here(c, j_g_cns2);
      e_patch_here(c, j_g_cdiffmp);
      e_patch_here(c, j_g_cfull);
    }

    e_patch_here(c, j_s1);
    e_patch_here(c, j_tsetv_sh);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_patch_here(c, j_s6);
    e_patch_here(c, j_tv_hasmt);
    e_patch_here(c, j_tv_black);
    e_patch_here(c, j_tv_hmask0);
    e_patch_here(c, j_tv_isreg);
    e_patch_here(c, j_tv_keynn);
    e_patch_here(c, j_tv_cnotstr);
    e_patch_here(c, j_tv_cdiffmp);
    e_patch_here(c, j_tv_cfull);
    e_compute_pc_ptr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tset);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TGETB: edi = ins, esi = pc_idx + 1 (zero-push fast path!)        */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_s1, j_s2, j_s3, j_s4, j_s5;
    e_align16(c);
    a->stubs[STUB_TGETB] = (uint32_t)(a->used + c->len);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 24);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RAX, 3, 0);
    j_s1 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_shr32_ri(c, X_RDX, 16);
    e_and32_ri(c, X_RDX, 0xffu);
    e_test32_rr(c, X_RDX, X_RDX);
    j_s2 = e_jcc_rel32(c, CC_E);
    e_cmp32_rm(c, X_RDX, X_RCX, OFS_TAB_ASIZE);
    j_s3 = e_jcc_rel32(c, CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_R8, X_R8, X_RDX, 3, 0);
    e_cmp_ri(c, X_R8, -1);
    {
      uint32_t j_hit = e_jcc_rel32(c, CC_NE);
      /* Nil slot in array: return nil directly if no __index metamethod! */
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R11, X_R11);
      {
        uint32_t j_nomt = e_jcc_rel32(c, CC_E);
        e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
        j_s4 = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_nomt);
      }
      e_patch_here(c, j_hit);
    }
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RAX, 3, 0, X_R8);
    e_ret(c);

    /* Out of array bounds: if hmask == 0 and no __index, return nil directly! */
    e_patch_here(c, j_s3);
    e_cmp32_mi(c, X_RCX, OFS_TAB_HMASK, 0);
    j_s5 = e_jcc_rel32(c, CC_NE);
    e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_R11, X_R11);
    {
      uint32_t j_nomt2 = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_index));
      {
        uint32_t j_hasmm2 = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_nomt2);
        e_mov32_rr(c, X_RAX, X_RDI);
        e_shr32_ri(c, X_RAX, 8);
        e_and32_ri(c, X_RAX, 0xffu);
        e_mov64_mi32_sib(c, R_BASE, X_RAX, 3, 0, -1);
        e_ret(c);
        e_patch_here(c, j_hasmm2);
      }
    }

    e_patch_here(c, j_s1);
    e_patch_here(c, j_s2);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_push(c, R_KBASE);
    e_compute_pc_ptr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tget);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TSETB: edi = ins, esi = pc_idx + 1 (zero-push + nil-slot write!) */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_s1, j_s2, j_s3, j_s4, j_black;
    e_align16(c);
    a->stubs[STUB_TSETB] = (uint32_t)(a->used + c->len);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 24);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RAX, 3, 0);
    j_s1 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_shr32_ri(c, X_RDX, 16);
    e_and32_ri(c, X_RDX, 0xffu);
    e_test32_rr(c, X_RDX, X_RDX);
    j_s2 = e_jcc_rel32(c, CC_E);
    e_cmp32_rm(c, X_RDX, X_RCX, OFS_TAB_ASIZE);
    j_s3 = e_jcc_rel32(c, CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_RAX, X_R8, X_RDX, 3, 0);
    e_cmp_ri(c, X_RAX, -1);
    {
      uint32_t j_nonnil = e_jcc_rel32(c, CC_NE);
      /* Nil slot in array (e.g. `{ nil, v }` in class.lua!): safe iff no __newindex! */
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_MT);
      e_test_rr(c, X_R11, X_R11);
      {
        uint32_t j_nomt = e_jcc_rel32(c, CC_E);
        e_test8_mi(c, X_R11, OFS_TAB_NOMM, (uint8_t)(1u << MM_newindex));
        j_s4 = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_nomt);
      }
      e_patch_here(c, j_nonnil);
    }
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 8);
    e_and32_ri(c, X_RAX, 0xffu);
    e_mov_rm_sib(c, X_R9, R_BASE, X_RAX, 3, 0);
    e_mov_mr_sib(c, X_R8, X_RDX, 3, 0, X_R9);
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    j_black = e_jcc_rel32(c, CC_NE);
    e_ret(c);

    e_patch_here(c, j_black);
    e_sar_ri(c, X_R9, 47);
    e_add32_ri(c, X_R9, 13);
    e_cmp32_ri(c, X_R9, 8);
    {
      uint32_t j_ngc = e_jcc_rel32(c, CC_A);
      e_push(c, R_KBASE);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RCX);
      e_lea_sib(c, R_ARG3, R_BASE, X_RAX, 3, 0);
      e_call_c(c, (const void *)mjit_h_barriert);
      e_pop(c, R_KBASE);
      e_patch_here(c, j_ngc);
    }
    e_ret(c);

    e_patch_here(c, j_s1);
    e_patch_here(c, j_s2);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_push(c, R_KBASE);
    e_compute_pc_ptr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tset);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_ARITH / STUB_BITOP / STUB_CAT: edi = ins, esi = pc_idx + 1       */
  /* -------------------------------------------------------------------- */
  e_align16(c);
  a->stubs[STUB_ARITH] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_compute_pc_ptr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_arith);
  e_stub_ret_osr(c);

  e_align16(c);
  a->stubs[STUB_BITOP] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_compute_pc_ptr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_bitop);
  e_stub_ret_reload(c);

  e_align16(c);
  a->stubs[STUB_CAT] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_compute_pc_ptr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_cat);
  e_stub_ret_osr(c);

  /* STUB_LEN_SLOW: edi = ra | (rd<<8) | ((pc+1)<<16) */
  e_align16(c);
  a->stubs[STUB_LEN_SLOW] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_mov32_rr(c, X_RAX, X_RDI);
  e_shr32_ri(c, X_RAX, 16);
  e_compute_pc_ptr(c, R_ARG5, X_RAX);
  e_mov32_rr(c, R_ARG4, X_RDI);
  e_shr32_ri(c, R_ARG4, 8);
  e_and32_ri(c, R_ARG4, 0xffu);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_and32_ri(c, R_ARG3, 0xffu);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_len);
  e_stub_ret_osr(c);

  /* -------------------------------------------------------------------- */
  /* STUB_CALLM / STUB_CALL / STUB_CALL_IC / STUB_ITERC                   */
  /*   STUB_CALLM:   edi = ra | (nres1<<8) | ((pc+1)<<16), esi = extra    */
  /*   STUB_CALL:    edi = ra | (nres1<<8) | ((pc+1)<<16), esi = nargs1   */
  /*   STUB_CALL_IC: same + r8 = SJMjitCallIC *ic                         */
  /*   Pure-x64 fast paths: 8 FF_* builtins, Direct-Bridge IC,            */
  /*   LJ_TTAB.__call metamethod, and fixed-arg + PROTO_VARARG Lua calls! */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_not_fn, j_ff_lua, j_ff_c;
    uint32_t j_chk_ipairs, j_chk_type, j_chk_getmt, j_chk_setmt, j_chk_rawget, j_chk_rawset, j_chk_tins;
    uint32_t j_slow[192];
    uint32_t j_dc_bail[24];
    int nslow = 0, nbail = 0;

    /* STUB_CALLM: write genuine FRAME_LUA pc_next, compute nargs1 = extra + multres, fall into STUB_CALL! */
    e_align16(c);
    a->stubs[STUB_CALLM] = (uint32_t)(a->used + c->len);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, X_RCX, X_RAX);			/* rcx = pc_next (FRAME_LUA) */
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);			/* edx = ra */
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 8, X_RCX);	/* BASE[ra+1] = pc_next */
    e_mov_rm(c, X_R10, R_L, OFS_L_CFRAME);
    e_alu64_ri(c, 4, X_R10, (int32_t)CFRAME_RAWMASK);
    e_mov32_rm(c, X_RAX, X_R10, CFRAME_OFS_MULTRES);
    e_add32_rr(c, X_RSI, X_RAX);			/* esi = extra + cframe_multres_n(cf) */

    e_align16(c);
    a->stubs[STUB_CALL] = (uint32_t)(a->used + c->len);
    e_xor32_rr(c, X_R8, X_R8);
    a->stubs[STUB_CALL_IC] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rr(c, R_KBASE, X_R8);			/* R_KBASE = SJMjitCallIC *ic (or NULL) */

    /* Lua 5.1 call-frame budget check (read-only zero-write fast path when stacksize < 32768). */
    {
      uint32_t j_no_guard;
      e_test32_mi(c, R_L, OFS_L_STACKSIZE, -32768);
      j_no_guard = e_branch8(c, CC_E);
      e_sub32_mi(c, R_L, OFS_L_CALL_BUDGET, 1);
      j_slow[nslow++] = e_jcc_rel32(c, CC_S);
      e_patch8_here(c, j_no_guard);
    }

    /* r8d = ra, r9 = [BASE + ra*8] (callee TValue) */
    e_mov32_rr(c, X_R8, X_RDI);
    e_and32_ri(c, X_R8, 0xffu);
    e_mov_rm_sib(c, X_R9, R_BASE, X_R8, 3, 0);
    j_not_fn = e_check_tp_clear(c, X_R9, X_R11, LJ_TFUNC);
    e_movzx8_rm(c, X_RAX, X_R9, OFS_FN_FFID);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_LUA);
    j_ff_lua = e_jcc_rel32(c, CC_E);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_C);
    j_ff_c = e_jcc_rel32(c, CC_E);

    /* r10d = nres1 = (edi >> 8) & 0xff */
    e_mov32_rr(c, X_R10, X_RDI);
    e_shr32_ri(c, X_R10, 8);
    e_and32_ri(c, X_R10, 0xffu);

    /* ---- 1. FF_pairs(t) -> next, t, nil (nargs1 >= 2, nres1 == 4) ---- */
    e_cmp32_ri(c, X_RAX, (int32_t)FF_pairs);
    j_chk_ipairs = e_jcc_rel32(c, CC_NE);
    e_cmp32_ri(c, X_RSI, 2);
    j_slow[nslow++] = e_jcc_rel32(c, CC_B);
    e_cmp32_ri(c, X_R10, 4);
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);	/* args[0] */
    e_mov_rr(c, X_R11, X_RCX);
    e_sar_ri(c, X_R11, 47);
    e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
    e_mov_rm(c, X_RDX, X_R9, OFS_CFN_UPVALUE0);		/* raw GCRef next */
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TFUNC << 47);
    e_or_rr(c, X_RDX, X_R11);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RDX);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 8, X_RCX);
    e_mov64_mi32_sib(c, R_BASE, X_R8, 3, 16, -1);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 2. FF_ipairs(t) -> ipairs_aux, t, 0.0 (nargs1 >= 2, nres1 == 4) ---- */
    e_patch_here(c, j_chk_ipairs);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_ipairs);
    j_chk_type = e_jcc_rel32(c, CC_NE);
    e_cmp32_ri(c, X_RSI, 2);
    j_slow[nslow++] = e_jcc_rel32(c, CC_B);
    e_cmp32_ri(c, X_R10, 4);
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    e_mov_rr(c, X_R11, X_RCX);
    e_sar_ri(c, X_R11, 47);
    e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
    e_mov_rm(c, X_RDX, X_R9, OFS_CFN_UPVALUE0);
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TFUNC << 47);
    e_or_rr(c, X_RDX, X_R11);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RDX);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 8, X_RCX);
    e_mov64_mi32_sib(c, R_BASE, X_R8, 3, 16, 0);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 3. FF_type(x) -> str (nargs1 >= 2, nres1 == 2) ---- */
    e_patch_here(c, j_chk_type);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_type);
    j_chk_getmt = e_jcc_rel32(c, CC_NE);
    e_cmp32_ri(c, X_RSI, 2);
    j_slow[nslow++] = e_jcc_rel32(c, CC_B);
    e_cmp32_ri(c, X_R10, 2);
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    e_sar_ri(c, X_RCX, 47);
    e_cmp32_ri(c, X_RCX, (int32_t)LJ_TISNUM);
    {
      uint32_t j_nonum = e_jcc_rel32(c, CC_AE);
      e_mov_ri32(c, X_RCX, LJ_TISNUM);
      e_patch_here(c, j_nonum);
    }
    e_not32_r(c, X_RCX);				/* rcx = ~it (0..13) */
    e_mov_rm_sib(c, X_RDX, X_R9, X_RCX, 3, OFS_CFN_UPVALUE0);
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TSTR << 47);
    e_or_rr(c, X_RDX, X_R11);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RDX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 4. FF_getmetatable(t) -> mt or nil (plain table, bloom-verified no __metatable) ---- */
    e_patch_here(c, j_chk_getmt);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_getmetatable);
    j_chk_setmt = e_jcc_rel32(c, CC_NE);
    e_cmp32_ri(c, X_RSI, 2);
    j_slow[nslow++] = e_jcc_rel32(c, CC_B);
    e_cmp32_ri(c, X_R10, 2);
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov_rm(c, X_RCX, X_RCX, OFS_TAB_MT);
    e_test_rr(c, X_RCX, X_RCX);
    {
      uint32_t j_has_mt = e_jcc_rel32(c, CC_NE);
      e_mov64_mi32_sib(c, R_BASE, X_R8, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);
      e_patch_here(c, j_has_mt);
    }
    e_mov_rm(c, X_RDX, R_DISP, OFS_DISP_MM_METATABLE);
    e_mov32_rm(c, X_RDX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R11, X_RDX);
    j_slow[nslow++] = e_jcc_rel32(c, CC_B);		/* CF=1 -> might have __metatable */
    e_mov_ri64(c, X_R11, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RCX, X_R11);
    e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RCX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 5. FF_setmetatable(t, mt) (oldmt==NULL, mt==table, non-black or non-white) ---- */
    e_patch_here(c, j_chk_setmt);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_setmetatable);
    j_chk_rawget = e_jcc_rel32(c, CC_NE);
    e_cmp32_ri(c, X_RSI, 3);
    j_slow[nslow++] = e_jcc_rel32(c, CC_B);
    e_cmp32_ri(c, X_R10, 1);
    j_slow[nslow++] = e_jcc_rel32(c, CC_B);		/* nres1 == 0 (multret) -> slow */
    e_cmp32_ri(c, X_R10, 2);
    j_slow[nslow++] = e_jcc_rel32(c, CC_A);		/* nres1 > 2 -> slow */
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    e_mov_rr(c, X_R9, X_RCX);				/* r9 = tagged t */
    j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_cmp64_mi32(c, X_RCX, OFS_TAB_MT, 0);
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);		/* old mt exists -> slow */
    e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 24);
    j_slow[nslow++] = e_check_tp_clear(c, X_RDX, X_R11, LJ_TTAB);
    e_test8_mi(c, X_RDX, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_EVER_MT);
    j_slow[nslow++] = e_jcc_rel32(c, CC_E);
    e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
    {
      uint32_t j_notsh = e_jcc_rel32(c, CC_GE);
      e_test8_mi(c, X_RDX, OFS_TAB_SJFLAGS, (uint8_t)SJ_TAB_NO_WEAK_MT);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);
      e_patch_here(c, j_notsh);
    }
    e_test8_mi(c, X_RCX, OFS_TAB_FBSLOT + 1, (uint8_t)(SJ_TAB_UNMARKED_OOP >> 8));
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);		/* unmarked OOP keys -> slow */
    /* If isblack(t) && iswhite(nmt), defer to C barrier before writing! */
    e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
    {
      uint32_t j_nobar = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_RDX, OFS_TAB_MARKED, (uint8_t)LJ_GC_WHITES);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_patch_here(c, j_nobar);
    }
    e_mov_mr(c, X_RCX, OFS_TAB_MT, X_RDX);
    e_cmp32_ri(c, X_R10, 2);
    {
      uint32_t j_nores = e_jcc_rel32(c, CC_NE);
      e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_R9);
      e_patch_here(c, j_nores);
    }
    e_pop(c, R_KBASE);
    e_ret(c);

    /* ---- 6. FF_rawget(t, str_key) (nargs1 >= 3, nres1 == 2) ---- */
    e_patch_here(c, j_chk_rawget);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_rawget);
    j_chk_rawset = e_jcc_rel32(c, CC_NE);
    e_cmp32_ri(c, X_RSI, 3);
    j_slow[nslow++] = e_jcc_rel32(c, CC_B);
    e_cmp32_ri(c, X_R10, 2);
    j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
    e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
    j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 24);
    e_mov_rr(c, X_R9, X_RDX);				/* r9 = tagged LJ_TSTR|GCstr* */
    j_slow[nslow++] = e_check_tp_clear(c, X_RDX, X_R11, LJ_TSTR);
    e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
    e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
    e_bt32_rr(c, X_R10, X_RAX);
    {
      uint32_t j_bloom0 = e_jcc_rel32(c, CC_AE);
      uint32_t j_found, j_rg_sh, j_rg_sh_nil1, j_rg_sh_nil2, j_rg_sh_hit;
      e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
      j_rg_sh = e_jcc_rel32(c, CC_L);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_found = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      {
        uint32_t j_nil = e_jmp_rel32(c);
        /* R34A: Shaped rawget(t, str_key) — 0 C calls! */
        e_patch_here(c, j_rg_sh);
        e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_movzx8_rm(c, X_R10, X_R11, OFS_SHAPE_HMASK);
        e_test32_rr(c, X_R10, X_R10);
        j_rg_sh_nil1 = e_jcc_rel32(c, CC_E);
        e_and32_rr(c, X_RAX, X_R10);
        e_mov_rm(c, R_KBASE, X_R11, OFS_SHAPE_SLOTHASH);
        e_mov_rm(c, X_R11, X_R11, OFS_SHAPE_KEYS);
        {
          uint32_t lp = (uint32_t)c->len;
          e_movzx8_rm_sib(c, X_R9, R_KBASE, X_RAX, 0, 0);
          e_test32_rr(c, X_R9, X_R9);
          j_rg_sh_nil2 = e_jcc_rel32(c, CC_E);
          e_sub32_ri(c, X_R9, 1);
          e_cmp_rm_sib(c, X_RDX, X_R11, X_R9, 3, 0);
          j_rg_sh_hit = e_jcc_rel32(c, CC_E);
          e_add32_ri(c, X_RAX, 1);
          e_and32_rr(c, X_RAX, X_R10);
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        }
        e_patch_here(c, j_rg_sh_hit);
        e_mov_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
        e_mov_rm_sib(c, X_RAX, X_R10, X_R9, 3, 0);
        e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RAX);
        e_pop(c, R_KBASE);
        e_ret(c);
        e_patch_here(c, j_nil);
      }
      e_patch_here(c, j_bloom0);
      e_patch_here(c, j_rg_sh_nil1);
      e_patch_here(c, j_rg_sh_nil2);
      e_mov64_mi32_sib(c, R_BASE, X_R8, 3, 0, -1);
      e_pop(c, R_KBASE);
      e_ret(c);
      e_patch_here(c, j_found);
      e_mov_rm(c, X_RAX, X_R10, OFS_NODE_VAL);
      e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RAX);
      e_pop(c, R_KBASE);
      e_ret(c);
    }

    /* ---- 6b. FF_rawset(t, str_key, val) (nargs1 >= 4, nres1 == 1 || 2; R_KBASE preserved!) ---- */
    e_patch_here(c, j_chk_rawset);
    e_cmp32_ri(c, X_RAX, (int32_t)FF_rawset);
    j_chk_tins = e_jcc_rel32(c, CC_NE);
    {
      uint32_t j_rs_bl0, j_rs_found, j_rs_miss, j_rs_ret1, j_rs_ret2;
      uint32_t j_rs_sh, j_rs_sh_hit;
      e_cmp32_ri(c, X_RSI, 4);
      j_slow[nslow++] = e_jcc_rel32(c, CC_B);
      e_cmp32_ri(c, X_R10, 1);
      j_slow[nslow++] = e_jcc_rel32(c, CC_B);
      e_cmp32_ri(c, X_R10, 2);
      j_slow[nslow++] = e_jcc_rel32(c, CC_A);
      e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);		/* rcx = tagged t */
      j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 24);		/* rdx = tagged k */
      e_mov_rr(c, X_R9, X_RDX);					/* r9 = tagged LJ_TSTR|GCstr* */
      j_slow[nslow++] = e_check_tp_clear(c, X_RDX, X_R11, LJ_TSTR);
      e_check_prop_env_inval(c, X_RCX, X_RDX);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);			/* eax = sid */
      e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R11, X_RAX);
      j_rs_bl0 = e_jcc_rel32(c, CC_AE);
      e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
      j_rs_sh = e_jcc_rel32(c, CC_L);
      e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
      e_and32_rr(c, X_R11, X_RAX);
      e_mul3_reg(c, X_R11);
      e_shl_ri(c, X_R11, 3);
      e_add_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R9, X_R11, OFS_NODE_KEY);
        j_rs_found = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R11, X_R11, OFS_NODE_NEXT);
        e_test_rr(c, X_R11, X_R11);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_rs_miss = e_jmp_rel32(c);

      /* R34A: Shaped rawset(t, str_key, val) for existing slots (preserves R_KBASE/RSI/RDI!) */
      e_patch_here(c, j_rs_sh);
      e_mov_rm(c, X_R9, X_RCX, OFS_TAB_NODE);
      e_movzx8_rm(c, X_R11, X_R9, OFS_SHAPE_HMASK);
      e_test32_rr(c, X_R11, X_R11);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);
      e_and32_rr(c, X_RAX, X_R11);
      {
        uint32_t lp = (uint32_t)c->len;
        e_mov_rm(c, X_R11, X_R9, OFS_SHAPE_SLOTHASH);
        e_movzx8_rm_sib(c, X_R11, X_R11, X_RAX, 0, 0);
        e_test32_rr(c, X_R11, X_R11);
        j_slow[nslow++] = e_jcc_rel32(c, CC_E);
        e_sub32_ri(c, X_R11, 1);
        e_cmp32_ri(c, X_R11, 8);
        j_slow[nslow++] = e_jcc_rel32(c, CC_AE);
        e_cmp_rm_sib(c, X_RDX, X_R9, X_R11, 3, OFS_SHAPE_INLINE0);
        j_rs_sh_hit = e_jcc_rel32(c, CC_E);
        e_add32_ri(c, X_RAX, 1);
        e_movzx8_rm(c, X_R11, X_R9, OFS_SHAPE_HMASK);
        e_and32_rr(c, X_RAX, X_R11);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
      }
      e_patch_here(c, j_rs_sh_hit);
      e_mov_rm(c, X_R9, X_RCX, OFS_TAB_ARRAY);
      e_lea_sib(c, X_R11, X_R9, X_R11, 3, 0);		/* r11 = &slots[slot] (OFS_NODE_VAL == 0) */

      /* Existing key or tombstone overwrite! */
      e_patch_here(c, j_rs_found);
      e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 32);		/* rdx = val (arg3) */
      e_mov_mr(c, X_R11, OFS_NODE_VAL, X_RDX);
      e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      j_rs_ret1 = e_jcc_rel32(c, CC_E);
      e_sar_ri(c, X_RDX, 47);
      e_add32_ri(c, X_RDX, 13);
      e_cmp32_ri(c, X_RDX, 8);
      {
        uint32_t j_ngc = e_jcc_rel32(c, CC_A);
        e_push(c, X_R8);
        e_push(c, X_R10);
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_RCX);
        e_lea_sib(c, R_ARG3, R_BASE, X_R8, 3, 32);
        e_call_c(c, (const void *)mjit_h_barriert);
        e_pop(c, X_R10);
        e_pop(c, X_R8);
        e_patch_here(c, j_ngc);
      }
      j_rs_ret2 = e_jmp_rel32(c);

      /* Miss: empty-mainpos new-key insert on non-black, non-registry, hmask != 0 table. */
      e_patch_here(c, j_rs_bl0);
      e_patch_here(c, j_rs_miss);
      e_mov_rm_sib(c, X_RDX, R_BASE, X_R8, 3, 32);		/* rdx = val */
      e_cmp_ri(c, X_RDX, -1);
      {
        uint32_t j_rs_nil = e_jcc_rel32(c, CC_E);
        e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
        e_test32_rr(c, X_R11, X_R11);
        j_slow[nslow++] = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R9, R_DISP, OFS_DISP_REGISTRY);
        e_cleartp(c, X_R9);
        e_cmp_rr(c, X_R9, X_RCX);
        j_slow[nslow++] = e_jcc_rel32(c, CC_E);
        e_mov_rm_sib(c, X_R9, R_BASE, X_R8, 3, 24);		/* reload tagged k */
        e_and32_rr(c, X_R11, X_RAX);
        e_mul3_reg(c, X_R11);
        e_shl_ri(c, X_R11, 3);
        e_add_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
        e_cmp64_mi32(c, X_R11, OFS_NODE_VAL, -1);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_cmp64_mi32(c, X_R11, OFS_NODE_KEY, -1);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_mov_mr(c, X_R11, OFS_NODE_KEY, X_R9);
        e_mov_mr(c, X_R11, OFS_NODE_VAL, X_RDX);
        e_mov32_rm(c, X_R9, X_RCX, OFS_TAB_BLOOM);
        e_bts32_rr(c, X_R9, X_RAX);
        e_mov32_mr(c, X_RCX, OFS_TAB_BLOOM, X_R9);
        e_mov8_mi(c, X_RCX, OFS_TAB_NOMM, 0);
        e_patch_here(c, j_rs_nil);
      }

      e_patch_here(c, j_rs_ret1);
      e_patch_here(c, j_rs_ret2);
      e_cmp32_ri(c, X_R10, 2);
      {
        uint32_t j_nores = e_jcc_rel32(c, CC_NE);
        e_mov_rm_sib(c, X_RAX, R_BASE, X_R8, 3, 16);		/* reload tagged t */
        e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RAX);
        e_patch_here(c, j_nores);
      }
      e_pop(c, R_KBASE);
      e_ret(c);
    }

    /* ---- 7. FF_table_insert(t, v) (2-arg dense small-array append, nres1 == 1) ---- */
    e_patch_here(c, j_chk_tins);
    {
      uint32_t j_chk_assert;
      e_cmp32_ri(c, X_RAX, (int32_t)FF_table_insert);
      j_chk_assert = e_jcc_rel32(c, CC_NE);
      e_cmp32_ri(c, X_RSI, 3);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_cmp32_ri(c, X_R10, 1);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
      j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_cmp32_mi(c, X_RCX, OFS_TAB_HMASK, 0);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_ASIZE);
      e_cmp32_ri(c, X_RAX, 2);
      j_slow[nslow++] = e_jcc_rel32(c, CC_B);
      e_cmp32_ri(c, X_RAX, 33);
      j_slow[nslow++] = e_jcc_rel32(c, CC_A);
      e_mov_rm(c, X_R10, X_RCX, OFS_TAB_ARRAY);
      /* Find first nil slot edx in [1..asize-1]. */
      e_mov_ri32(c, X_RDX, 1);
      {
        uint32_t lp = (uint32_t)c->len;
        uint32_t j_found_nil;
        e_cmp32_rr(c, X_RDX, X_RAX);
        j_slow[nslow++] = e_jcc_rel32(c, CC_AE);
        e_cmp64_mi32_sib(c, X_R10, X_RDX, 3, 0, -1);
        j_found_nil = e_jcc_rel32(c, CC_E);
        e_add32_ri(c, X_RDX, 1);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
        e_patch_here(c, j_found_nil);
      }
      /* Verify all trailing slots [edx+1..asize-1] are nil (100% sparse-array parity). */
      e_mov32_rr(c, X_R11, X_RDX);
      {
        uint32_t lp2 = (uint32_t)c->len;
        uint32_t j_dense_ok;
        e_add32_ri(c, X_R11, 1);
        e_cmp32_rr(c, X_R11, X_RAX);
        j_dense_ok = e_jcc_rel32(c, CC_AE);
        e_cmp64_mi32_sib(c, X_R10, X_R11, 3, 0, -1);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp2); }
        e_patch_here(c, j_dense_ok);
      }
      e_mov_rm_sib(c, X_R9, R_BASE, X_R8, 3, 24);
      e_mov_mr_sib(c, X_R10, X_RDX, 3, 0, X_R9);
      e_test8_mi(c, X_RCX, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
      {
        uint32_t j_nb = e_jcc_rel32(c, CC_E);
        e_sar_ri(c, X_R9, 47);
        e_add32_ri(c, X_R9, 13);
        e_cmp32_ri(c, X_R9, 8);
        {
          uint32_t j_ngc = e_jcc_rel32(c, CC_A);
          e_mov_rr(c, R_ARG1, R_L);
          e_mov_rr(c, R_ARG2, X_RCX);
          e_lea_sib(c, R_ARG3, R_BASE, X_R8, 3, 24);
          e_call_c(c, (const void *)mjit_h_barriert);
          e_patch_here(c, j_ngc);
        }
        e_patch_here(c, j_nb);
      }
      e_pop(c, R_KBASE);
      e_ret(c);

      /* ---- 7b. FF_assert(cond, ...) (nargs1 >= 2, nres1 == 1 || 2) ---- */
      e_patch_here(c, j_chk_assert);
      {
        uint32_t j_chk_next;
        e_cmp32_ri(c, X_RAX, (int32_t)FF_assert);
        j_chk_next = e_jcc_rel32(c, CC_NE);
        e_cmp32_ri(c, X_RSI, 2);
        j_slow[nslow++] = e_jcc_rel32(c, CC_B);
        e_cmp32_ri(c, X_R10, 1);
        j_slow[nslow++] = e_jcc_rel32(c, CC_B);
        e_cmp32_ri(c, X_R10, 2);
        j_slow[nslow++] = e_jcc_rel32(c, CC_A);
        e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
        e_mov_rr(c, X_R11, X_RCX);
        e_sar_ri(c, X_R11, 47);
        e_cmp32_ri(c, X_R11, (int32_t)LJ_TISTRUECOND);
        j_slow[nslow++] = e_jcc_rel32(c, CC_AE);
        {
          uint32_t j_a_nres1;
          e_cmp32_ri(c, X_R10, 1);
          j_a_nres1 = e_jcc_rel32(c, CC_E);
          e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RCX);
          e_patch_here(c, j_a_nres1);
        }
        e_pop(c, R_KBASE);
        e_ret(c);

        /* ---- 7c. FF_next(t) / FF_next(t, nil) (nres1 == 2 || 3) ---- */
        e_patch_here(c, j_chk_next);
        {
          uint32_t j_chk_slower, j_chk_trem;
          e_cmp32_ri(c, X_RAX, (int32_t)FF_next);
          j_chk_slower = e_jcc_rel32(c, CC_NE);
          e_cmp32_ri(c, X_RSI, 2);
          j_slow[nslow++] = e_jcc_rel32(c, CC_B);
          e_cmp32_ri(c, X_R10, 2);
          j_slow[nslow++] = e_jcc_rel32(c, CC_B);
          e_cmp32_ri(c, X_R10, 3);
          j_slow[nslow++] = e_jcc_rel32(c, CC_A);
          e_cmp32_ri(c, X_RSI, 2);
          {
            uint32_t j_nxt_1arg = e_jcc_rel32(c, CC_E);
            e_cmp64_mi32_sib(c, R_BASE, X_R8, 3, 24, -1);
            j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
            e_patch_here(c, j_nxt_1arg);
          }
          e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
          j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
          /* Scan array[0 .. asize-1]. */
          e_mov_ri32(c, X_RDX, 0);
          e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_ASIZE);
          e_mov_rm(c, X_R9, X_RCX, OFS_TAB_ARRAY);
          {
            uint32_t j_nxt_hash, j_nxt_empty;
            uint32_t arr_lp = (uint32_t)c->len;
            uint32_t j_an;
            e_cmp32_rr(c, X_RDX, X_R11);
            j_nxt_hash = e_jcc_rel32(c, CC_AE);
            e_mov_rm_sib(c, X_RAX, X_R9, X_RDX, 3, 0);
            e_cmp_ri(c, X_RAX, -1);
            j_an = e_jcc_rel32(c, CC_E);
            e_cvtsi2sd32_xr(c, 0, X_RDX);
            e_lea_sib(c, X_R11, R_BASE, X_R8, 3, 0);
            e_movsd_mx(c, X_R11, 0, 0);
            e_cmp32_ri(c, X_R10, 2);
            {
              uint32_t j_r1 = e_jcc_rel32(c, CC_E);
              e_mov_mr(c, X_R11, 8, X_RAX);
              e_patch_here(c, j_r1);
            }
            e_pop(c, R_KBASE);
            e_ret(c);
            e_patch_here(c, j_an);
            e_add32_ri(c, X_RDX, 1);
            { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, arr_lp); }

            /* Scan hash node[0 .. hmask]. */
            e_patch_here(c, j_nxt_hash);
            e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
            j_slow[nslow++] = e_jcc_rel32(c, CC_L);
            e_mov_ri32(c, X_RDX, 0);
            e_mov32_rm(c, X_R11, X_RCX, OFS_TAB_HMASK);
            e_mov_rm(c, X_R9, X_RCX, OFS_TAB_NODE);
            {
              uint32_t hash_lp = (uint32_t)c->len;
              uint32_t j_hn;
              e_cmp32_rr(c, X_RDX, X_R11);
              j_nxt_empty = e_jcc_rel32(c, CC_A);
              e_mov32_rr(c, X_RAX, X_RDX);
              e_mul3_reg(c, X_RAX);
              e_shl_ri(c, X_RAX, 3);
              e_add_rr(c, X_RAX, X_R9);
              e_mov_rm(c, X_RCX, X_RAX, OFS_NODE_VAL);
              e_cmp_ri(c, X_RCX, -1);
              j_hn = e_jcc_rel32(c, CC_E);
              e_mov_rm(c, X_RDX, X_RAX, OFS_NODE_KEY);
              e_lea_sib(c, X_R11, R_BASE, X_R8, 3, 0);
              e_mov_mr(c, X_R11, 0, X_RDX);
              e_cmp32_ri(c, X_R10, 2);
              {
                uint32_t j_r2 = e_jcc_rel32(c, CC_E);
                e_mov_mr(c, X_R11, 8, X_RCX);
                e_patch_here(c, j_r2);
              }
              e_pop(c, R_KBASE);
              e_ret(c);
              e_patch_here(c, j_hn);
              e_add32_ri(c, X_RDX, 1);
              { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, hash_lp); }
            }

            /* Empty table -> return nil (, nil). */
            e_patch_here(c, j_nxt_empty);
            e_lea_sib(c, X_R11, R_BASE, X_R8, 3, 0);
            e_mov64_mi32(c, X_R11, 0, -1);
            e_cmp32_ri(c, X_R10, 2);
            {
              uint32_t j_r3 = e_jcc_rel32(c, CC_E);
              e_mov64_mi32(c, X_R11, 8, -1);
              e_patch_here(c, j_r3);
            }
            e_pop(c, R_KBASE);
            e_ret(c);
          }

          /* ---- 7d. FF_string_lower(s) already-lowercase zero-alloc fast path! ---- */
          e_patch_here(c, j_chk_slower);
          e_cmp32_ri(c, X_RAX, (int32_t)FF_string_lower);
          j_chk_trem = e_jcc_rel32(c, CC_NE);
          e_cmp32_ri(c, X_RSI, 2);
          j_slow[nslow++] = e_jcc_rel32(c, CC_B);
          e_cmp32_ri(c, X_R10, 2);
          j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
          e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
          e_mov_rr(c, X_R9, X_RCX);			/* r9 = tagged LJ_TSTR|GCstr* */
          j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TSTR);
          e_mov32_rm(c, X_RDX, X_RCX, OFS_STR_LEN);
          e_test32_rr(c, X_RDX, X_RDX);
          {
            uint32_t j_sl_ok = e_jcc_rel32(c, CC_E);
            e_lea(c, X_R10, X_RCX, (int32_t)sizeof(GCstr));
            {
              uint32_t lp = (uint32_t)c->len;
              e_movzx8_rm(c, X_RAX, X_R10, 0);
              e_sub32_ri(c, X_RAX, (int32_t)'A');
              e_cmp32_ri(c, X_RAX, 26);
              j_slow[nslow++] = e_jcc_rel32(c, CC_B);
              e_add_ri(c, X_R10, 1);
              e_sub32_ri(c, X_RDX, 1);
              { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
            }
            e_patch_here(c, j_sl_ok);
          }
          e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_R9);
          e_pop(c, R_KBASE);
          e_ret(c);

          /* ---- 7e. FF_table_remove(t [, pos]) small dense array pop/shift! ---- */
          e_patch_here(c, j_chk_trem);
          e_cmp32_ri(c, X_RAX, (int32_t)FF_table_remove);
          j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
          e_cmp32_ri(c, X_RSI, 2);
          j_slow[nslow++] = e_jcc_rel32(c, CC_B);
          e_cmp32_ri(c, X_RSI, 3);
          j_slow[nslow++] = e_jcc_rel32(c, CC_A);
          e_cmp32_ri(c, X_R10, 1);
          j_slow[nslow++] = e_jcc_rel32(c, CC_B);
          e_cmp32_ri(c, X_R10, 2);
          j_slow[nslow++] = e_jcc_rel32(c, CC_A);
          e_mov_rm_sib(c, X_RCX, R_BASE, X_R8, 3, 16);
          j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
          e_cmp32_mi(c, X_RCX, OFS_TAB_HMASK, 0);
          j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
          /* NOBARRIER: shifting existing elements + writing nil cannot violate GC invariant! */
          e_mov32_rm(c, X_RAX, X_RCX, OFS_TAB_ASIZE);
          e_cmp32_ri(c, X_RAX, 2);
          j_slow[nslow++] = e_jcc_rel32(c, CC_B);
          e_cmp32_ri(c, X_RAX, 17);
          j_slow[nslow++] = e_jcc_rel32(c, CC_A);
          e_mov_rm(c, X_R9, X_RCX, OFS_TAB_ARRAY);
          /* Find dense len: first nil slot r11 in [1..asize-1], verify trailing nil. */
          e_mov_ri32(c, X_R11, 1);
          {
            uint32_t lp = (uint32_t)c->len;
            uint32_t j_end, j_fnil;
            e_cmp32_rr(c, X_R11, X_RAX);
            j_end = e_jcc_rel32(c, CC_AE);
            e_cmp64_mi32_sib(c, X_R9, X_R11, 3, 0, -1);
            j_fnil = e_jcc_rel32(c, CC_E);
            e_add32_ri(c, X_R11, 1);
            { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_fnil);
            /* Verify trailing [r11+1..asize-1] are all nil. */
            e_mov32_rr(c, X_RDX, X_R11);
            {
              uint32_t lp2 = (uint32_t)c->len;
              uint32_t j_dok;
              e_add32_ri(c, X_RDX, 1);
              e_cmp32_rr(c, X_RDX, X_RAX);
              j_dok = e_jcc_rel32(c, CC_AE);
              e_cmp64_mi32_sib(c, X_R9, X_RDX, 3, 0, -1);
              j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
              { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp2); }
              e_patch_here(c, j_dok);
            }
            e_patch_here(c, j_end);
          }
          e_sub32_ri(c, X_R11, 1);			/* r11d = len */
          e_test32_rr(c, X_R11, X_R11);
          j_slow[nslow++] = e_jcc_rel32(c, CC_E);	/* empty -> slow */
          /* Determine pos in edx (default len; or validated integer arg2 in [1..len]). */
          e_mov32_rr(c, X_RDX, X_R11);
          e_cmp32_ri(c, X_RSI, 2);
          {
            uint32_t j_pos_ready = e_jcc_rel32(c, CC_E);
            e_mov_rm_sib(c, X_RAX, R_BASE, X_R8, 3, 24);
            e_cmp_ri(c, X_RAX, -1);
            {
              uint32_t j_pos_nil = e_jcc_rel32(c, CC_E);
              j_slow[nslow++] = e_check_num_reg(c, X_RAX, X_RCX);
              e_movq_xr(c, 0, X_RAX);
              e_cvttsd2si32_rx(c, X_RDX, 0);
              e_cvtsi2sd32_xr(c, 1, X_RDX);
              e_ucomisd_xx(c, 0, 1);
              j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
              e_cmp32_ri(c, X_RDX, 1);
              j_slow[nslow++] = e_jcc_rel32(c, CC_L);
              e_cmp32_rr(c, X_RDX, X_R11);
              j_slow[nslow++] = e_jcc_rel32(c, CC_G);
              e_patch_here(c, j_pos_nil);
            }
            e_patch_here(c, j_pos_ready);
          }
          /* Save removed element rax = array[pos], shift [pos..len-1], clear array[len]! */
          e_mov_rm_sib(c, X_RAX, X_R9, X_RDX, 3, 0);
          {
            uint32_t lp = (uint32_t)c->len;
            uint32_t j_sh_done;
            e_cmp32_rr(c, X_RDX, X_R11);
            j_sh_done = e_jcc_rel32(c, CC_AE);
            e_mov_rm_sib(c, X_RCX, X_R9, X_RDX, 3, 8);
            e_mov_mr_sib(c, X_R9, X_RDX, 3, 0, X_RCX);
            e_add32_ri(c, X_RDX, 1);
            { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_sh_done);
          }
          e_mov64_mi32_sib(c, X_R9, X_R11, 3, 0, -1);
          e_cmp32_ri(c, X_R10, 2);
          {
            uint32_t j_nores = e_jcc_rel32(c, CC_NE);
            e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_RAX);
            e_patch_here(c, j_nores);
          }
          e_pop(c, R_KBASE);
          e_ret(c);
        }
      }
    }

    /* ---- 8. Pure-x64 Direct-Bridge Per-Site IC + Generic FF_C Direct Dispatch! ---- */
    e_patch_here(c, j_ff_c);
    {
      uint32_t j_do_call[16];
      uint32_t j_dc_done[12];
      uint32_t j_store1[8];
      uint32_t j_ret_void, j_ret_bool, j_ret_obool, j_ret_onum, j_ret_num3;
      uint32_t j_chk_a[10];
      uint32_t j_try_gen_c1, j_try_gen_c2, j_try_gen_c3, j_try_gen_c4;
      int ndoc = 0, ndone = 0, nst1 = 0;

      /* Stdlib LJLIB_CF (&bc_cfunc_int) or no registered native bindings: go straight to generic FF_C! */
      e_lea(c, X_RAX, R_DISP, OFS_DISP_BC_CFUNC_INT);
      e_cmp_rm(c, X_RAX, X_R9, OFS_FN_PC);
      j_try_gen_c1 = e_jcc_rel32(c, CC_E);
      e_cmp32_mi(c, R_DISP, OFS_DISP_DIRECT_CNT, 0);
      j_try_gen_c2 = e_jcc_rel32(c, CC_E);
      e_test_rr(c, R_KBASE, R_KBASE);
      j_try_gen_c3 = e_jcc_rel32(c, CC_E);
      /* Uninitialized IC (0) -> mjit_h_call once to probe Direct-Bridge; 0xff -> negative-cached generic FF_C! */
      e_cmp8_mi(c, R_KBASE, OFS_CIC_ARGSIG, 0);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);
      e_cmp8_mi(c, R_KBASE, OFS_CIC_ARGSIG, 0xffu);
      j_try_gen_c4 = e_jcc_rel32(c, CC_E);
      /* Pre-stack Direct-Bridge IC guards (failure jumps straight to j_slow with edi/esi/R_KBASE intact!) */
      e_mov_rm(c, X_RAX, X_R9, OFS_CFN_F);
      e_cmp_rm(c, X_RAX, R_KBASE, OFS_CIC_CFUNC);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_lea(c, X_RAX, R_DISP, OFS_DISP_BC_CFUNC_EXT);
      e_cmp_rm(c, X_RAX, X_R9, OFS_FN_PC);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_cmp8_mi(c, X_RAX, 0, (uint8_t)BC_FUNCC);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov32_rm(c, X_RAX, R_DISP, OFS_DISP_DIRECT_CNT);
      e_cmp32_rm(c, X_RAX, R_KBASE, OFS_CIC_DCNT);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_EPOCH);
      e_cmp_rm(c, X_RAX, R_KBASE, OFS_CIC_EPOCH);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      /* A registry resize can move every node, and a plain assignment
      ** can change the value without any change to the table's shape. */
      e_mov_rm(c, X_RCX, R_DISP, GG_DISP2G + (int32_t)offsetof(global_State, registrytv));
      j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
      e_mov32_rm(c, X_RAX, R_KBASE, (int32_t)offsetof(SJMjitCallIC, mt_hmask));
      e_cmp32_rm(c, X_RAX, X_RCX, OFS_TAB_HMASK);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov32_rm(c, X_RAX, R_KBASE, (int32_t)offsetof(SJMjitCallIC, mt_offset));
      e_add_rm(c, X_RAX, X_RCX, OFS_TAB_NODE);
      e_mov_rm(c, X_RCX, R_KBASE, (int32_t)offsetof(SJMjitCallIC, mt_key));
      e_cmp_rm(c, X_RCX, X_RAX, OFS_NODE_KEY);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RCX, R_KBASE, (int32_t)offsetof(SJMjitCallIC, mt_value));
      e_cmp_rm(c, X_RCX, X_RAX, OFS_NODE_VAL);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      /* Optional uv0 lightuserdata check (for Lunar/tolua++ member thunks). */
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_UV0TV);
      e_test_rr(c, X_RAX, X_RAX);
      {
        uint32_t j_nouv0 = e_jcc_rel32(c, CC_E);
        e_cmp8_mi(c, X_R9, OFS_CFN_NUPVALS, 1);
        j_slow[nslow++] = e_jcc_rel32(c, CC_B);
        e_cmp_rm(c, X_RAX, X_R9, OFS_CFN_UPVALUE0);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_patch_here(c, j_nouv0);
      }
      /* Bail if inside yieldable coroutine cframe. */
      e_test8_mi(c, R_L, OFS_L_CFRAME, (uint8_t)CFRAME_RESUME);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      /* Validate nargs = nargs1 - 1 in [min_lua_args .. max_lua_args]. */
      e_lea(c, X_RAX, X_RSI, -1);
      e_movzx8_rm(c, X_RCX, R_KBASE, OFS_CIC_MINARGS);
      e_cmp32_rr(c, X_RAX, X_RCX);
      j_slow[nslow++] = e_jcc_rel32(c, CC_B);
      e_movzx8_rm(c, X_RCX, R_KBASE, OFS_CIC_MAXARGS);
      e_cmp32_rr(c, X_RAX, X_RCX);
      j_slow[nslow++] = e_jcc_rel32(c, CC_A);
      /* Validate self = args[0] = BASE[ra + 2] userdata, metatable, len, tag, this! */
      e_lea_sib(c, X_R10, R_BASE, X_R8, 3, 16);		/* r10 = &args[0] */
      e_mov_rm(c, X_RCX, X_R10, 0);
      j_slow[nslow++] = e_check_tp_clear(c, X_RCX, X_R11, LJ_TUDATA);
      e_mov_rm(c, X_RAX, X_RCX, OFS_UD_MT);
      e_cmp_rm(c, X_RAX, R_KBASE, OFS_CIC_EXPMT);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov32_rm(c, X_RAX, X_RCX, OFS_UD_LEN);
      e_cmp32_rm(c, X_RAX, R_KBASE, OFS_CIC_MINUDLEN);
      j_slow[nslow++] = e_jcc_rel32(c, CC_B);
      e_add_ri(c, X_RCX, (int32_t)sizeof(GCudata));	/* rcx = uddata(ud) */
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_EXPTAG);
      e_test_rr(c, X_RAX, X_RAX);
      {
        uint32_t j_notag = e_jcc_rel32(c, CC_E);
        e_movzx16_rm(c, X_RDX, R_KBASE, OFS_CIC_TAGOFS);
        e_mov_rm_sib(c, X_R11, X_RCX, X_RDX, 0, 0);
        e_cmp_rr(c, X_RAX, X_R11);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_patch_here(c, j_notag);
      }
      e_movzx16_rm(c, X_RDX, R_KBASE, OFS_CIC_THISOFS);
      e_mov_rm_sib(c, X_RCX, X_RCX, X_RDX, 0, 0);	/* rcx = void *this */
      e_test_rr(c, X_RCX, X_RCX);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);

#if LJ_ABI_WIN
      /* Win64 scratch frame (80B, 16B aligned): [rsp+0..31]=32B shadow,
      ** [rsp+32..55]=out3[0..2], +56=rdi, +64=rsi, +72=this.
      ** Positional register slots: arg0=rcx/xmm0, arg1=rdx/xmm1, arg2=r8/xmm2, arg3=r9/xmm3. */
#define DC_FRAME_SZ	80
#define DC_OFS_OUT3	32
#define DC_OFS_RDI	56
#define DC_OFS_RSI	64
#define DC_OFS_THIS	72
#define NAT_ARG1	X_RCX
#define NAT_ARG2	X_RDX
#define NAT_ARG3	X_R8
#define NAT_FARG1	1
#else
      /* SysV scratch frame (48B, 16B aligned): [rsp+0..23]=out3, +24=rdi, +32=rsi, +40=this. */
#define DC_FRAME_SZ	48
#define DC_OFS_OUT3	0
#define DC_OFS_RDI	24
#define DC_OFS_RSI	32
#define DC_OFS_THIS	40
#define NAT_ARG1	X_RDI
#define NAT_ARG2	X_RSI
#define NAT_ARG3	X_RDX
#define NAT_FARG1	0
#endif
      e_sub_ri(c, X_RSP, DC_FRAME_SZ);
#if LJ_ABI_WIN
      a->win64_dc_start = (uint32_t)(a->used + c->len);
#endif
      e_mov_mr(c, X_RSP, DC_OFS_RDI, X_RDI);
      e_mov_mr(c, X_RSP, DC_OFS_RSI, X_RSI);
      e_mov_mr(c, X_RSP, DC_OFS_THIS, X_RCX);
      e_mov_rr(c, NAT_ARG1, X_RCX);			/* arg0 = this */

      /* Dispatch on ic->arg_sig (1..10). */
      e_movzx8_rm(c, X_RAX, R_KBASE, OFS_CIC_ARGSIG);
      /* 1: CIC_ARG_NONE */
      e_cmp32_ri(c, X_RAX, CIC_ARG_NONE);
      j_do_call[ndoc++] = e_jcc_rel32(c, CC_E);
      /* 2: CIC_ARG_OUT3 */
      e_cmp32_ri(c, X_RAX, CIC_ARG_OUT3);
      j_chk_a[0] = e_jcc_rel32(c, CC_NE);
      e_lea(c, NAT_ARG2, X_RSP, DC_OFS_OUT3);		/* arg1 = &out3[0] */
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 3: CIC_ARG_NUM1 */
      e_patch_here(c, j_chk_a[0]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_NUM1);
      j_chk_a[1] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, NAT_FARG1, X_RDX);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 4: CIC_ARG_NUM3 */
      e_patch_here(c, j_chk_a[1]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_NUM3);
      j_chk_a[2] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, NAT_FARG1 + 0, X_RDX);
      e_mov_rm(c, X_RDX, X_R10, 16);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, NAT_FARG1 + 1, X_RDX);
      e_mov_rm(c, X_RDX, X_R10, 24);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, NAT_FARG1 + 2, X_RDX);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 5: CIC_ARG_INT32_1 */
      e_patch_here(c, j_chk_a[2]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_INT32_1);
      j_chk_a[3] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      j_dc_bail[nbail++] = e_check_num_reg(c, X_RDX, X_R11);
      e_movq_xr(c, 0, X_RDX);
      e_cvttsd2si64_rx(c, NAT_ARG2, 0);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 6: CIC_ARG_SBOOL_1 */
      e_patch_here(c, j_chk_a[3]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_SBOOL_1);
      j_chk_a[4] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      e_sar_ri(c, X_RDX, 47);
      e_cmp32_ri(c, X_RDX, (int32_t)LJ_TFALSE);
      {
        uint32_t j_notf = e_jcc_rel32(c, CC_NE);
        e_xor32_rr(c, NAT_ARG2, NAT_ARG2);
        j_do_call[ndoc++] = e_jmp_rel32(c);
        e_patch_here(c, j_notf);
      }
      e_cmp32_ri(c, X_RDX, (int32_t)LJ_TTRUE);
      j_dc_bail[nbail++] = e_jcc_rel32(c, CC_NE);
      e_mov_ri32(c, NAT_ARG2, 1);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 7: CIC_ARG_STR_1 */
      e_patch_here(c, j_chk_a[4]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_STR_1);
      j_chk_a[5] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, NAT_ARG2, X_R10, 8);
      j_dc_bail[nbail++] = e_check_tp_clear(c, NAT_ARG2, X_R11, LJ_TSTR);
      e_add_ri(c, NAT_ARG2, (int32_t)sizeof(GCstr));
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 8: CIC_ARG_STRLEN_1 */
      e_patch_here(c, j_chk_a[5]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_STRLEN_1);
      j_chk_a[6] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, NAT_ARG2, X_R10, 8);
      j_dc_bail[nbail++] = e_check_tp_clear(c, NAT_ARG2, X_R11, LJ_TSTR);
      e_mov32_rm(c, NAT_ARG3, NAT_ARG2, OFS_STR_LEN);
      e_add_ri(c, NAT_ARG2, (int32_t)sizeof(GCstr));
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 9: CIC_ARG_STRHASH_1 */
      e_patch_here(c, j_chk_a[6]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_STRHASH_1);
      j_chk_a[7] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, NAT_ARG1, X_R10, 8);
      j_dc_bail[nbail++] = e_check_tp_clear(c, NAT_ARG1, X_R11, LJ_TSTR);
      e_mov32_rm(c, NAT_ARG2, NAT_ARG1, OFS_STR_LEN);
      e_add_ri(c, NAT_ARG1, (int32_t)sizeof(GCstr));
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_STRHASH);
      e_call_reg(c, X_RAX);
      e_mov32_rr(c, NAT_ARG2, X_RAX);
      e_mov_rm(c, NAT_ARG1, X_RSP, DC_OFS_THIS);
      j_do_call[ndoc++] = e_jmp_rel32(c);
      /* 10: CIC_ARG_NUM_OR_STRHASH_1 */
      e_patch_here(c, j_chk_a[7]);
      e_cmp32_ri(c, X_RAX, CIC_ARG_NUM_OR_STRHASH_1);
      j_dc_bail[nbail++] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RDX, X_R10, 8);
      e_mov_rr(c, X_R11, X_RDX);
      e_sar_ri(c, X_R11, 47);
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TISNUM);
      {
        uint32_t j_notn = e_jcc_rel32(c, CC_AE);
        e_movq_xr(c, 0, X_RDX);
        e_cvttsd2si64_rx(c, NAT_ARG2, 0);
        j_do_call[ndoc++] = e_jmp_rel32(c);
        e_patch_here(c, j_notn);
      }
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TSTR);
      j_dc_bail[nbail++] = e_jcc_rel32(c, CC_NE);
      e_mov_rr(c, NAT_ARG1, X_RDX);
      e_cleartp(c, NAT_ARG1);
      e_mov32_rm(c, NAT_ARG2, NAT_ARG1, OFS_STR_LEN);
      e_add_ri(c, NAT_ARG1, (int32_t)sizeof(GCstr));
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_STRHASH);
      e_call_reg(c, X_RAX);
      e_mov32_rr(c, NAT_ARG2, X_RAX);
      e_mov_rm(c, NAT_ARG1, X_RSP, DC_OFS_THIS);

      /* Invoke native C++ leaf function directly! */
      {
        int di;
        lj_assertX(ndoc <= 16, "STUB_CALL_IC ndoc overflow");
        for (di = 0; di < ndoc; di++)
          e_patch_here(c, j_do_call[di]);
      }
      /* Sync L->base and L->top = R_BASE + pt->framesize so SIGPROF and any
      ** unexpected Lua C-API re-entry never clobber the active Tier-1.5 frame!
      ** (r10/r11/rax are free scratch regs on both SysV x64 and Win64.) */
      e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
      e_mov_rm(c, X_R10, R_BASE, -16);
      e_cleartp(c, X_R10);
      e_mov_rm(c, X_R10, X_R10, OFS_FN_PC);
      e_movzx8_rm(c, X_R11, X_R10, OFS_PC2PT_FSZ);
      e_lea_sib(c, X_R10, R_BASE, X_R11, 3, 0);
      e_mov_mr(c, R_L, OFS_L_TOP, X_R10);
      e_mov_rm(c, X_RAX, R_KBASE, OFS_CIC_NATFN);
      e_call_reg(c, X_RAX);
      e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);		/* Reload R_BASE in case re-entry grew L->stack */

      /* Decode saved ra (r8d) and nwant = nres1 - 1 (r9d in 0..3), dst = r10 = &BASE[ra]. */
      e_mov32_rm(c, X_RCX, X_RSP, DC_OFS_RDI);
      e_mov32_rr(c, X_R8, X_RCX);
      e_and32_ri(c, X_R8, 0xffu);
      e_mov32_rr(c, X_R9, X_RCX);
      e_shr32_ri(c, X_R9, 8);
      e_and32_ri(c, X_R9, 0xffu);
      e_sub32_ri(c, X_R9, 1);				/* r9d = nwant (0..3) */
      e_lea_sib(c, X_R10, R_BASE, X_R8, 3, 0);		/* r10 = &BASE[ra] */

      e_movzx8_rm(c, X_RDX, R_KBASE, OFS_CIC_RETKIND);
      /* SJ_DRET_NUM: double return in xmm0 (never returns rc < 0). */
      e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_NUM);
      j_ret_void = e_jcc_rel32(c, CC_NE);
      e_test32_rr(c, X_R9, X_R9);
      j_dc_done[ndone++] = e_jcc_rel32(c, CC_E);
      e_movsd_mx(c, X_R10, 0, 0);
      e_cmp32_ri(c, X_R9, 1);
      j_dc_done[ndone++] = e_jcc_rel32(c, CC_BE);
      e_mov64_mi32(c, X_R10, 8, -1);
      e_cmp32_ri(c, X_R9, 2);
      j_dc_done[ndone++] = e_jcc_rel32(c, CC_BE);
      e_mov64_mi32(c, X_R10, 16, -1);
      j_dc_done[ndone++] = e_jmp_rel32(c);

      /* All remaining return kinds return int32_t rc in eax; rc < 0 bails to full C func! */
      e_patch_here(c, j_ret_void);
      e_test32_rr(c, X_RAX, X_RAX);
      j_dc_bail[nbail++] = e_jcc_rel32(c, CC_S);

      /* SJ_DRET_VOID: nil-fill nwant slots (0 writes for nwant == 0!). */
      e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_VOID);
      j_ret_bool = e_jcc_rel32(c, CC_NE);
      e_test32_rr(c, X_R9, X_R9);
      j_dc_done[ndone++] = e_jcc_rel32(c, CC_E);
      e_mov64_mi32(c, X_R10, 0, -1);
      e_cmp32_ri(c, X_R9, 1);
      j_dc_done[ndone++] = e_jcc_rel32(c, CC_BE);
      e_mov64_mi32(c, X_R10, 8, -1);
      e_cmp32_ri(c, X_R9, 2);
      {
        uint32_t j_d2 = e_jcc_rel32(c, CC_BE);
        e_mov64_mi32(c, X_R10, 16, -1);
        e_patch_here(c, j_d2);
      }
      j_dc_done[ndone++] = e_jmp_rel32(c);

      /* SJ_DRET_BOOL */
      e_patch_here(c, j_ret_bool);
      e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_BOOL);
      j_ret_obool = e_jcc_rel32(c, CC_NE);
      e_mov_ri64(c, X_R11, (uint64_t)~((uint64_t)1 << 47));	/* false */
      e_test32_rr(c, X_RAX, X_RAX);
      j_store1[nst1++] = e_jcc_rel32(c, CC_E);
      e_mov_ri64(c, X_R11, (uint64_t)~((uint64_t)2 << 47));	/* true */
      j_store1[nst1++] = e_jmp_rel32(c);

      /* SJ_DRET_OPT_BOOL (rc == 2 -> nil, else bool) */
      e_patch_here(c, j_ret_obool);
      e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_OPT_BOOL);
      j_ret_onum = e_jcc_rel32(c, CC_NE);
      e_mov_ri64(c, X_R11, (uint64_t)-1);			/* nil */
      e_cmp32_ri(c, X_RAX, 2);
      j_store1[nst1++] = e_jcc_rel32(c, CC_E);
      e_mov_ri64(c, X_R11, (uint64_t)~((uint64_t)1 << 47));	/* false */
      e_test32_rr(c, X_RAX, X_RAX);
      j_store1[nst1++] = e_jcc_rel32(c, CC_E);
      e_mov_ri64(c, X_R11, (uint64_t)~((uint64_t)2 << 47));	/* true */
      {
        uint32_t j_st = e_jmp_rel32(c);
        /* SJ_DRET_OPT_NUM (rc > 0 -> out3[0], else nil) */
        e_patch_here(c, j_ret_onum);
        e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_OPT_NUM);
        j_ret_num3 = e_jcc_rel32(c, CC_NE);
        e_mov_ri64(c, X_R11, (uint64_t)-1);
        e_test32_rr(c, X_RAX, X_RAX);
        {
          uint32_t j_le0 = e_jcc_rel32(c, CC_LE);
          e_mov_rm(c, X_R11, X_RSP, DC_OFS_OUT3);
          e_patch_here(c, j_le0);
        }
        e_patch_here(c, j_st);
      }
      /* Common 1-value store (r11) + nil-fill 1..nwant-1 */
      {
        int si;
        lj_assertX(nst1 <= 4, "STUB_CALL_IC nst1 overflow");
        for (si = 0; si < nst1; si++)
          e_patch_here(c, j_store1[si]);
      }
      e_test32_rr(c, X_R9, X_R9);
      {
        uint32_t j_nw0 = e_jcc_rel32(c, CC_E);
        e_mov_mr(c, X_R10, 0, X_R11);
        e_cmp32_ri(c, X_R9, 1);
        {
          uint32_t j_nw1 = e_jcc_rel32(c, CC_BE);
          e_mov64_mi32(c, X_R10, 8, -1);
          e_cmp32_ri(c, X_R9, 2);
          {
            uint32_t j_nw2 = e_jcc_rel32(c, CC_BE);
            e_mov64_mi32(c, X_R10, 16, -1);
            e_patch_here(c, j_nw2);
          }
          e_patch_here(c, j_nw1);
        }
        e_patch_here(c, j_nw0);
      }
      j_dc_done[ndone++] = e_jmp_rel32(c);

      /* SJ_DRET_NUM3 / SJ_DRET_NUM2: copy out[0..1] (and out[2] or nil if NUM2). */
      e_patch_here(c, j_ret_num3);
      e_cmp32_ri(c, X_R9, 1);
      {
        uint32_t j_0 = e_jcc_rel32(c, CC_B);
        e_mov_rm(c, X_R11, X_RSP, DC_OFS_OUT3);
        e_mov_mr(c, X_R10, 0, X_R11);
        e_cmp32_ri(c, X_R9, 2);
        {
          uint32_t j_1 = e_jcc_rel32(c, CC_B);
          e_mov_rm(c, X_R11, X_RSP, DC_OFS_OUT3 + 8);
          e_mov_mr(c, X_R10, 8, X_R11);
          e_cmp32_ri(c, X_R9, 3);
          {
            uint32_t j_2 = e_jcc_rel32(c, CC_B);
            e_cmp32_ri(c, X_RDX, (int32_t)SJ_DRET_NUM2);
            {
              uint32_t j_is_n3 = e_jcc_rel32(c, CC_NE);
              e_mov64_mi32(c, X_R10, 16, -1);
              j_dc_done[ndone++] = e_jmp_rel32(c);
              e_patch_here(c, j_is_n3);
            }
            e_mov_rm(c, X_R11, X_RSP, DC_OFS_OUT3 + 16);
            e_mov_mr(c, X_R10, 16, X_R11);
            e_patch_here(c, j_2);
          }
          e_patch_here(c, j_1);
        }
        e_patch_here(c, j_0);
      }
      {
        int di;
        lj_assertX(ndone <= 12, "STUB_CALL_IC ndone overflow");
        for (di = 0; di < ndone; di++)
          e_patch_here(c, j_dc_done[di]);
      }
#if LJ_ABI_WIN
      a->win64_dc_end = (uint32_t)(a->used + c->len);
#endif
      e_add_ri(c, X_RSP, DC_FRAME_SZ);
      e_pop(c, R_KBASE);
      e_ret(c);

      /* Bail after stack allocation: restore rdi/rsi, pop frame, fall into mjit_h_call! */
      {
        int bi;
        lj_assertX(nbail <= 24, "STUB_CALL_IC nbail overflow");
        for (bi = 0; bi < nbail; bi++)
          e_patch_here(c, j_dc_bail[bi]);
      }
      e_mov_rm(c, X_RDI, X_RSP, DC_OFS_RDI);
      e_mov_rm(c, X_RSI, X_RSP, DC_OFS_RSI);
      e_add_ri(c, X_RSP, DC_FRAME_SZ);
      j_slow[nslow++] = e_jmp_rel32(c);
#undef DC_FRAME_SZ
#undef DC_OFS_OUT3
#undef DC_OFS_RDI
#undef DC_OFS_RSI
#undef DC_OFS_THIS
#undef NAT_ARG1
#undef NAT_ARG2
#undef NAT_ARG3
#undef NAT_FARG1

      /* ---- 8b. Pure-x64 Generic FF_C Direct Call (bc_cfunc_int + non-direct bc_cfunc_ext)! ---- */
      /* Preserves CFA = rsp + 16 across `call fn->c.f(L)` by storing packed edi in R_KBASE! */
      {
        uint32_t j_c_ok;
        e_patch_here(c, j_try_gen_c4);
        /* Verify negative-cached IC still matches fn->c.f & direct_count; else let mjit_h_call re-probe! */
        e_mov_rm(c, X_RAX, X_R9, OFS_CFN_F);
        e_cmp_rm(c, X_RAX, R_KBASE, OFS_CIC_CFUNC);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_mov32_rm(c, X_RAX, R_DISP, OFS_DISP_DIRECT_CNT);
        e_cmp32_rm(c, X_RAX, R_KBASE, OFS_CIC_DCNT);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);

        e_patch_here(c, j_try_gen_c2);
        e_patch_here(c, j_try_gen_c3);
        /* Verify bc_cfunc_ext && bc_op(bc_cfunc_ext) == BC_FUNCC (respects C hooks / wrappers!). */
        e_lea(c, X_RAX, R_DISP, OFS_DISP_BC_CFUNC_EXT);
        e_cmp_rm(c, X_RAX, X_R9, OFS_FN_PC);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_cmp8_mi(c, X_RAX, 0, (uint8_t)BC_FUNCC);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        j_c_ok = e_jmp_rel32(c);

        e_patch_here(c, j_try_gen_c1);
        e_patch_here(c, j_c_ok);
        /* Bail if Tier-1.5 inactive (hooks/jit.off) or inside yieldable coroutine cframe. */
        e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
        j_slow[nslow++] = e_jcc_rel32(c, CC_E);
        e_test8_mi(c, R_L, OFS_L_CFRAME, (uint8_t)CFRAME_RESUME);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        /* Compute new_base = &BASE[ra+2], new_top = new_base + (nargs1-1)*8, check LUA_MINSTACK! */
        e_lea_sib(c, X_RDX, R_BASE, X_R8, 3, 16);		/* rdx = new_base */
        e_lea_sib(c, X_R10, X_RDX, X_RSI, 3, -8);		/* r10 = new_top */
        e_lea(c, X_R11, X_R10, (int32_t)(LUA_MINSTACK * 8));
        e_cmp_rm(c, X_R11, R_L, OFS_L_MAXSTACK);
        j_slow[nslow++] = e_jcc_rel32(c, CC_A);

        /* Sync L->base, L->top, setcframe_pc(cf, pc_next) from BASE[ra+1]. */
        e_mov_mr(c, R_L, OFS_L_BASE, X_RDX);
        e_mov_mr(c, R_L, OFS_L_TOP, X_R10);
        e_mov_rm_sib(c, X_R11, R_BASE, X_R8, 3, 8);		/* pc_next */
        e_mov_rm(c, X_RCX, R_L, OFS_L_CFRAME);
        e_alu64_ri(c, 4, X_RCX, (int32_t)CFRAME_RAWMASK);
        e_mov_mr(c, X_RCX, CFRAME_OFS_PC, X_R11);
        e_mov32_rr(c, R_KBASE, X_RDI);				/* callee-saved rbp = packed edi! */
        e_mov32_mi(c, R_DISP, OFS_DISP_VMSTATE, (uint32_t)~LJ_VMST_C);
        e_mov_rm(c, X_RAX, X_R9, OFS_CFN_F);
        e_mov_rr(c, R_ARG1, R_L);
        e_call_c_rax(c);
        e_mov_mr(c, R_DISP, OFS_DISP_CUR_L, R_L);
        e_mov32_mi(c, R_DISP, OFS_DISP_VMSTATE, (uint32_t)~LJ_VMST_INTERP);

        /* Clamp nret = (nres > 0 ? nres : 0), compute src = L->top - nret, restore R_BASE & L->base! */
        e_test32_rr(c, X_RAX, X_RAX);
        {
          uint32_t j_pos = e_jcc_rel32(c, CC_G);
          e_xor32_rr(c, X_RAX, X_RAX);
          e_patch_here(c, j_pos);
        }
        e_mov_rm(c, X_R8, R_L, OFS_L_TOP);
        e_mov32_rr(c, X_R11, X_RAX);
        e_shl_ri(c, X_R11, 3);
        e_sub_rr(c, X_R8, X_R11);				/* r8 = src = L->top - nret */
        e_mov32_rr(c, X_RCX, R_KBASE);
        e_and32_ri(c, X_RCX, 0xffu);				/* ecx = ra */
        e_mov32_rr(c, X_R11, X_RCX);
        e_shl_ri(c, X_R11, 3);
        e_add_ri(c, X_R11, 16);					/* r11 = (ra+2)*8 */
        e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
        e_sub_rr(c, R_BASE, X_R11);				/* R_BASE = caller_base */
        e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
        e_lea_sib(c, X_R9, R_BASE, X_RCX, 3, 0);		/* r9 = dst = &caller_base[ra] */

        /* Decode nres1 in edx. */
        e_mov32_rr(c, X_RDX, R_KBASE);
        e_shr32_ri(c, X_RDX, 8);
        e_and32_ri(c, X_RDX, 0xffu);
        {
          uint32_t j_cn2, j_cn0, j_cnm, j_c_sync[3], j_c_act, j_c_act_ok;
          /* nres1 == 1 (void call — 0 copies!) */
          e_cmp32_ri(c, X_RDX, 1);
          j_cn2 = e_jcc_rel32(c, CC_NE);
          j_c_sync[0] = e_jmp_rel32(c);

          /* nres1 == 2 (1 result wanted) */
          e_patch_here(c, j_cn2);
          e_cmp32_ri(c, X_RDX, 2);
          j_cn0 = e_jcc_rel32(c, CC_NE);
          e_mov_ri64(c, X_R11, (uint64_t)-1);
          e_test32_rr(c, X_RAX, X_RAX);
          {
            uint32_t j_cz = e_jcc_rel32(c, CC_E);
            e_mov_rm(c, X_R11, X_R8, 0);
            e_patch_here(c, j_cz);
          }
          e_mov_mr(c, X_R9, 0, X_R11);
          j_c_sync[1] = e_jmp_rel32(c);

          /* nres1 == 0 (MULTRET) */
          e_patch_here(c, j_cn0);
          e_test32_rr(c, X_RDX, X_RDX);
          j_cnm = e_jcc_rel32(c, CC_NE);
          e_mov_rm(c, X_R10, R_L, OFS_L_CFRAME);
          e_alu64_ri(c, 4, X_R10, (int32_t)CFRAME_RAWMASK);
          e_lea(c, X_R11, X_RAX, 1);
          e_mov32_mr(c, X_R10, CFRAME_OFS_MULTRES, X_R11);
          e_test32_rr(c, X_RAX, X_RAX);
          {
            uint32_t j_cm0 = e_jcc_rel32(c, CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov_rm(c, X_R11, X_R8, 0);
            e_mov_mr(c, X_R9, 0, X_R11);
            e_add_ri(c, X_R8, 8);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RAX, 1);
            { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_cm0);
          }
          /* L->top = max(curr_topL(L), dst + nret). */
          e_mov_rm(c, X_R10, R_BASE, -16);
          e_cleartp(c, X_R10);
          e_mov_rm(c, X_R10, X_R10, OFS_FN_PC);
          e_movzx8_rm(c, X_R11, X_R10, OFS_PC2PT_FSZ);
          e_lea_sib(c, X_R10, R_BASE, X_R11, 3, 0);
          e_cmp_rr(c, X_R9, X_R10);
          {
            uint32_t j_le = e_jcc_rel32(c, CC_BE);
            e_mov_rr(c, X_R10, X_R9);
            e_patch_here(c, j_le);
          }
          e_mov_mr(c, R_L, OFS_L_TOP, X_R10);
          j_c_act = e_jmp_rel32(c);

          /* nres1 > 2 (fixed multi-result + nil-fill) */
          e_patch_here(c, j_cnm);
          e_sub32_ri(c, X_RDX, 1);				/* want = nres1 - 1 */
          e_cmp32_rr(c, X_RAX, X_RDX);
          {
            uint32_t j_le = e_jcc_rel32(c, CC_BE);
            e_mov32_rr(c, X_RAX, X_RDX);
            e_patch_here(c, j_le);
          }
          e_sub32_rr(c, X_RDX, X_RAX);				/* nfill */
          e_test32_rr(c, X_RAX, X_RAX);
          {
            uint32_t j_cd = e_jcc_rel32(c, CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov_rm(c, X_R11, X_R8, 0);
            e_mov_mr(c, X_R9, 0, X_R11);
            e_add_ri(c, X_R8, 8);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RAX, 1);
            { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_cd);
          }
          e_test32_rr(c, X_RDX, X_RDX);
          {
            uint32_t j_fd = e_jcc_rel32(c, CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov64_mi32(c, X_R9, 0, -1);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RDX, 1);
            { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_fd);
          }
          j_c_sync[2] = e_jmp_rel32(c);

          /* Sync L->top = curr_topL(L) for fixed nres1 != 0. */
          e_patch_here(c, j_c_sync[0]);
          e_patch_here(c, j_c_sync[1]);
          e_patch_here(c, j_c_sync[2]);
          e_mov_rm(c, X_R10, R_BASE, -16);
          e_cleartp(c, X_R10);
          e_mov_rm(c, X_R10, X_R10, OFS_FN_PC);
          e_movzx8_rm(c, X_R11, X_R10, OFS_PC2PT_FSZ);
          e_lea_sib(c, X_R10, R_BASE, X_R11, 3, 0);
          e_mov_mr(c, R_L, OFS_L_TOP, X_R10);

          e_patch_here(c, j_c_act);
          e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
          j_c_act_ok = e_jcc_rel32(c, CC_NE);
          e_mov32_rr(c, X_RDX, R_KBASE);
          e_shr32_ri(c, X_RDX, 16);
          e_compute_pc_ptr(c, X_RAX, X_RDX);
          e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
          e_jmp_reg(c, X_RCX);

          e_patch_here(c, j_c_act_ok);
          e_pop(c, R_KBASE);
          e_ret(c);
        }
      }
    }

    /* ---- 9. Pure-x64 LJ_TTAB.__call Metamethod Dispatch (class instantiation!) ---- */
    /* On entry: r8d = ra, r9 = cleartp(BASE[ra]), r11d = sar47(BASE[ra]), edi/esi intact. */
    e_patch_here(c, j_not_fn);
    {
      uint32_t j_mc_found, j_mc_varg, j_mc_shift, j_mc_go;
      e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RCX, X_R9, OFS_TAB_MT);
      e_test_rr(c, X_RCX, X_RCX);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);
      e_test8_mi(c, X_RCX, OFS_TAB_NOMM, (uint8_t)(1u << MM_call));
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RDX, R_DISP, OFS_DISP_MM_CALL);
      e_mov32_rm(c, X_RAX, X_RDX, OFS_STR_SID);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_BLOOM);
      e_bt32_rr(c, X_R10, X_RAX);
      j_slow[nslow++] = e_jcc_rel32(c, CC_AE);		/* CF=0 -> no __call */
      e_mov_ri64(c, X_R11, (uint64_t)LJ_TSTR << 47);
      e_or_rr(c, X_R11, X_RDX);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_and32_rr(c, X_R10, X_RAX);
      e_mul3_reg(c, X_R10);
      e_shl_ri(c, X_R10, 3);
      e_add_rm(c, X_R10, X_RCX, OFS_TAB_NODE);
      {
        uint32_t lp = (uint32_t)c->len;
        e_cmp_rm(c, X_R11, X_R10, OFS_NODE_KEY);
        j_mc_found = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_R10, X_R10, OFS_NODE_NEXT);
        e_test_rr(c, X_R10, X_R10);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      }
      j_slow[nslow++] = e_jmp_rel32(c);

      e_patch_here(c, j_mc_found);
      e_mov_rm(c, X_R10, X_R10, OFS_NODE_VAL);		/* r10 = tagged mo */
      e_mov_rr(c, X_R9, X_R10);
      j_slow[nslow++] = e_check_tp_clear(c, X_R9, X_R11, LJ_TFUNC);
      e_cmp8_mi(c, X_R9, OFS_FN_FFID, (uint8_t)FF_LUA);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, X_RCX, X_R9, OFS_FN_PC);		/* rcx = fpc */
      e_mov_rm(c, X_RAX, X_RCX, OFS_PC2PT_ENTRY);
      e_test_rr(c, X_RAX, X_RAX);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);
      /* Check BC_JFUNCF / BC_JFUNCV promotion flags. */
      e_movzx8_rm(c, X_R11, X_RCX, 0);
      e_cmp32_ri(c, X_R11, (int32_t)BC_JFUNCF);
      {
        uint32_t j_njf = e_jcc_rel32(c, CC_NE);
        e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
        j_slow[nslow++] = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_njf);
      }
      e_cmp32_ri(c, X_R11, (int32_t)BC_JFUNCV);
      {
        uint32_t j_njv = e_jcc_rel32(c, CC_NE);
        e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
        j_slow[nslow++] = e_jcc_rel32(c, CC_E);
        e_patch_here(c, j_njv);
      }
      /* Verify stack headroom BEFORE mutating BASE[] or esi (0-bailout guarantee!). */
      e_lea_sib(c, X_RDX, R_BASE, X_R8, 3, 16);		/* rdx = call_base = &BASE[ra+2] */
      e_test8_mi(c, X_RCX, OFS_PC2PT_FLAGS, (uint8_t)PROTO_VARARG);
      j_mc_varg = e_jcc_rel32(c, CC_NE);
      /* Fixed-arg: need call_base + new_nargs*8 == call_base + esi*8 <= maxstack. */
      e_lea_sib(c, X_R11, X_RDX, X_RSI, 3, 0);
      e_cmp_rm(c, X_R11, R_L, OFS_L_MAXSTACK);
      j_slow[nslow++] = e_jcc_rel32(c, CC_A);
      j_mc_shift = e_jmp_rel32(c);

      /* Vararg: require !SJ_PROTO_NEEDSARG AND varg_base + framesize*8 <= maxstack. */
      e_patch_here(c, j_mc_varg);
      e_test8_mi(c, X_RCX, OFS_PC2PT_SJFLAGS, (uint8_t)SJ_PROTO_NEEDSARG);
      j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
      e_movzx8_rm(c, X_RAX, X_RCX, OFS_PC2PT_FSZ);
      e_lea_sib(c, X_R11, X_RDX, X_RSI, 3, 16);		/* varg_base after esi++ */
      e_lea_sib(c, X_R11, X_R11, X_RAX, 3, 0);		/* varg_base + framesize*8 */
      e_cmp_rm(c, X_R11, R_L, OFS_L_MAXSTACK);
      j_slow[nslow++] = e_jcc_rel32(c, CC_A);

      /* Shift args up by 1 (identical to lj_meta_call): BASE[ra+2]=tab, BASE[ra]=mo, esi++! */
      e_patch_here(c, j_mc_shift);
      e_lea_sib(c, X_RDX, R_BASE, X_R8, 3, 0);		/* rdx = &BASE[ra] */
      e_lea(c, X_RCX, X_RSI, -1);			/* ecx = old_nargs */
      e_test32_rr(c, X_RCX, X_RCX);
      {
        uint32_t j_sh_done = e_jcc_rel32(c, CC_E);
        uint32_t lp = (uint32_t)c->len;
        e_mov_rm_sib(c, X_R11, X_RDX, X_RCX, 3, 8);
        e_mov_mr_sib(c, X_RDX, X_RCX, 3, 16, X_R11);
        e_sub32_ri(c, X_RCX, 1);
        { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
        e_patch_here(c, j_sh_done);
      }
      e_mov_rm(c, X_R11, X_RDX, 0);			/* callee_tab */
      e_mov_mr(c, X_RDX, 16, X_R11);			/* BASE[ra+2] = callee_tab */
      e_mov_mr(c, X_RDX, 0, X_R10);			/* BASE[ra] = tagged mo */
      e_add32_ri(c, X_RSI, 1);				/* esi = new nargs1 */
      e_mov_rm(c, X_RCX, X_R9, OFS_FN_PC);		/* reload rcx = fpc */
      e_mov_rm(c, X_RAX, X_RCX, OFS_PC2PT_ENTRY);	/* reload rax = entry */
      j_mc_go = e_jmp_rel32(c);

      /* ---- 10. Pure-x64 Lua Dispatch (STUB_CALLM / PROTO_VARARG / __call / BC_JFUNCF)! ---- */
      /* Preserves CFA = rsp + 16 across `call` by saving packed edi in callee-saved R_KBASE! */
      e_patch_here(c, j_ff_lua);
      e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);
      e_mov_rm(c, X_RCX, X_R9, OFS_FN_PC);
      e_movzx8_rm(c, X_R11, X_RCX, 0);
      e_cmp32_ri(c, X_R11, (int32_t)BC_JFUNCF);
      {
        uint32_t j_is_jf = e_jcc_rel32(c, CC_E);
        uint32_t j_njf2, j_keep_t15;
        e_cmp32_ri(c, X_R11, (int32_t)BC_JFUNCV);
        j_njf2 = e_jcc_rel32(c, CC_NE);
        e_patch_here(c, j_is_jf);
        e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
        j_keep_t15 = e_jcc_rel32(c, CC_NE);
        /* Direct lj_vm_call to Tier-2 BC_JFUNCF / BC_JFUNCV (fixed nres1 > 0, non-coroutine — skips mjit_h_call!). */
        e_test8_mi(c, R_L, OFS_L_CFRAME, (uint8_t)CFRAME_RESUME);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_mov32_rr(c, X_RDX, X_RDI);
        e_shr32_ri(c, X_RDX, 8);
        e_and32_ri(c, X_RDX, 0xffu);				/* edx = nres1 */
        e_test32_rr(c, X_RDX, X_RDX);
        j_slow[nslow++] = e_jcc_rel32(c, CC_E);			/* nres1 == 0 -> mjit_h_call */
        e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
        e_lea_sib(c, X_R10, R_BASE, X_R8, 3, 16);		/* r10 = new_base */
        e_lea_sib(c, X_R11, X_R10, X_RSI, 3, -8);		/* r11 = new_base + nargs */
        e_mov_mr(c, R_L, OFS_L_TOP, X_R11);
        e_mov_rm_sib(c, X_R11, R_BASE, X_R8, 3, 8);		/* pc_next from BASE[ra+1] */
        e_mov_rm(c, X_RAX, R_L, OFS_L_CFRAME);
        e_alu64_ri(c, 4, X_RAX, (int32_t)CFRAME_RAWMASK);
        e_mov_mr(c, X_RAX, CFRAME_OFS_PC, X_R11);
        e_mov32_rr(c, R_KBASE, X_RDI);				/* callee-saved rbp = packed edi! */
        e_mov_rr(c, R_ARG1, R_L);
        e_mov_rr(c, R_ARG2, X_R10);				/* rsi = new_base; edx = nres1 */
        e_call_c(c, (const void *)lj_vm_call);
        e_mov32_mi(c, R_DISP, OFS_DISP_VMSTATE, (uint32_t)~LJ_VMST_INTERP);
        e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
        e_mov_rm(c, X_R10, R_BASE, -16);
        e_cleartp(c, X_R10);
        e_mov_rm(c, X_R10, X_R10, OFS_FN_PC);
        e_movzx8_rm(c, X_R11, X_R10, OFS_PC2PT_FSZ);
        e_lea_sib(c, X_R10, R_BASE, X_R11, 3, 0);
        e_mov_mr(c, R_L, OFS_L_TOP, X_R10);
        e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
        {
          uint32_t j_t2_ok = e_jcc_rel32(c, CC_NE);
          e_mov32_rr(c, X_RDX, R_KBASE);
          e_shr32_ri(c, X_RDX, 16);
          e_compute_pc_ptr(c, X_RAX, X_RDX);
          e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
          e_jmp_reg(c, X_RCX);
          e_patch_here(c, j_t2_ok);
        }
        e_pop(c, R_KBASE);
        e_ret(c);
        e_patch_here(c, j_keep_t15);
        e_patch_here(c, j_njf2);
      }
      e_mov_rm(c, X_RAX, X_RCX, OFS_PC2PT_ENTRY);
      e_test_rr(c, X_RAX, X_RAX);
      j_slow[nslow++] = e_jcc_rel32(c, CC_E);

      e_patch_here(c, j_mc_go);
      {
        uint32_t j_varg_call, j_lua_ret;
        e_test8_mi(c, X_RCX, OFS_PC2PT_FLAGS, (uint8_t)PROTO_VARARG);
        j_varg_call = e_jcc_rel32(c, CC_NE);

        /* Fixed-arg Tier-1.5 Lua call (e.g., STUB_CALLM -> c._ctor(obj, ...)!) */
        e_mov32_rr(c, R_KBASE, X_RDI);			/* callee-saved rbp = packed edi! */
        e_lea_sib(c, R_BASE, R_BASE, X_R8, 3, 16);	/* R_BASE = call_base */
        e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
        e_mov32_rr(c, X_RDX, X_RSI);			/* edx = nargs1 */
        e_call_reg(c, X_RAX);
        j_lua_ret = e_jmp_rel32(c);

        /* Vararg Tier-1.5 Lua call (exact BC_IFUNCV FRAME_VARG layout!) */
        e_patch_here(c, j_varg_call);
        e_test8_mi(c, X_RCX, OFS_PC2PT_SJFLAGS, (uint8_t)SJ_PROTO_NEEDSARG);
        j_slow[nslow++] = e_jcc_rel32(c, CC_NE);
        e_lea_sib(c, X_R10, R_BASE, X_R8, 3, 16);	/* r10 = call_base */
        e_lea_sib(c, X_R11, X_R10, X_RSI, 3, 8);	/* r11 = varg_base = call_base + (nargs1+1)*8 */
        e_movzx8_rm(c, X_RDX, X_RCX, OFS_PC2PT_FSZ);
        e_lea_sib(c, X_RDX, X_R11, X_RDX, 3, 0);
        e_cmp_rm(c, X_RDX, R_L, OFS_L_MAXSTACK);
        j_slow[nslow++] = e_jcc_rel32(c, CC_A);

        e_mov32_rr(c, R_KBASE, X_RDI);			/* callee-saved rbp = packed edi! */
        e_mov32_rr(c, X_RDX, X_RSI);
        e_shl_ri(c, X_RDX, 3);
        e_add_ri(c, X_RDX, (int32_t)(FRAME_VARG + 8));	/* rdx = delta | FRAME_VARG */
        e_mov_mr(c, X_R11, -8, X_RDX);
        e_mov_rm(c, X_RDX, X_R10, -16);			/* tagged LFUNC */
        e_mov_mr(c, X_R11, -16, X_RDX);
        e_movzx8_rm(c, X_RDI, X_RCX, OFS_PC2PT_NUMPARAMS);
        e_test32_rr(c, X_RDI, X_RDI);
        {
          uint32_t j_vp_done = e_jcc_rel32(c, CC_E);
          uint32_t j_vp_nil, j_vp_end;
          e_mov_rr(c, X_R8, X_R11);			/* dst = varg_base */
          e_lea(c, X_R9, X_R11, -16);			/* src_end = call_base + nargs*8 */
          {
            uint32_t lp = (uint32_t)c->len;
            e_cmp_rr(c, X_R10, X_R9);
            j_vp_nil = e_jcc_rel32(c, CC_AE);
            e_mov_rm(c, X_RDX, X_R10, 0);
            e_mov_mr(c, X_R8, 0, X_RDX);
            e_mov64_mi32(c, X_R10, 0, -1);		/* clear old fixarg slot for GC */
            e_add_ri(c, X_R10, 8);
            e_add_ri(c, X_R8, 8);
            e_sub32_ri(c, X_RDI, 1);
            { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
          }
          j_vp_end = e_jmp_rel32(c);
          e_patch_here(c, j_vp_nil);
          {
            uint32_t lp2 = (uint32_t)c->len;
            e_mov64_mi32(c, X_R8, 0, -1);
            e_add_ri(c, X_R8, 8);
            e_sub32_ri(c, X_RDI, 1);
            { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp2); }
          }
          e_patch_here(c, j_vp_end);
          e_patch_here(c, j_vp_done);
        }
        /* Lua 5.1 SJ_PROTO_HASARG (without NEEDSARG): nil-init implicit local 'arg' slot! */
        e_test8_mi(c, X_RCX, OFS_PC2PT_SJFLAGS, (uint8_t)SJ_PROTO_HASARG);
        {
          uint32_t j_noarg = e_jcc_rel32(c, CC_E);
          e_movzx8_rm(c, X_RDX, X_RCX, OFS_PC2PT_NUMPARAMS);
          e_mov64_mi32_sib(c, X_R11, X_RDX, 3, 0, -1);
          e_patch_here(c, j_noarg);
        }
        e_mov_rr(c, R_BASE, X_R11);
        e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
        e_mov_ri32(c, X_RDX, 256);
        e_call_reg(c, X_RAX);

        /* Common return handling for BOTH fixed-arg and vararg Lua callees! */
        /* R_BASE = call_base, X_RCX = ret_ofs, X_RAX = nret+1, R_KBASE = packed edi. */
        e_patch_here(c, j_lua_ret);
        {
          uint32_t j_nr1, j_nr2, j_nr0, j_ret_act[4], j_act_ok;
          int nra = 0, ai;
          e_mov32_rr(c, X_R8, R_KBASE);
          e_and32_ri(c, X_R8, 0xffu);			/* r8d = ra */
          e_mov32_rr(c, X_R9, X_R8);
          e_shl_ri(c, X_R9, 3);
          e_add_ri(c, X_R9, 16);			/* r9 = frame_delta = (ra+2)*8 */
          e_mov_rr(c, X_R10, R_BASE);
          e_sub_rr(c, X_R10, X_R9);			/* r10 = caller_base */
          e_mov_mr(c, R_L, OFS_L_BASE, X_R10);		/* Restore L->base BEFORE writing results! */
          e_mov32_rr(c, X_RDX, R_KBASE);
          e_shr32_ri(c, X_RDX, 8);
          e_and32_ri(c, X_RDX, 0xffu);			/* edx = nres1 */

          /* nres1 == 2 (1 result wanted — hottest case!) */
          e_cmp32_ri(c, X_RDX, 2);
          j_nr1 = e_jcc_rel32(c, CC_NE);
          e_mov_ri64(c, X_R11, (uint64_t)-1);
          e_cmp32_ri(c, X_RAX, 1);
          {
            uint32_t j_z = e_jcc_rel32(c, CC_BE);
            e_mov_rm_sib(c, X_R11, R_BASE, X_RCX, 0, 0);
            e_patch_here(c, j_z);
          }
          e_mov_rr(c, R_BASE, X_R10);
          e_mov_mr_sib(c, R_BASE, X_R8, 3, 0, X_R11);
          j_ret_act[nra++] = e_jmp_rel32(c);

          /* nres1 == 1 (0 results wanted) */
          e_patch_here(c, j_nr1);
          e_cmp32_ri(c, X_RDX, 1);
          j_nr0 = e_jcc_rel32(c, CC_NE);
          e_mov_rr(c, R_BASE, X_R10);
          j_ret_act[nra++] = e_jmp_rel32(c);

          /* nres1 == 0 (MULTRET) */
          e_patch_here(c, j_nr0);
          e_test32_rr(c, X_RDX, X_RDX);
          j_nr2 = e_jcc_rel32(c, CC_NE);
          e_mov_rm(c, X_R11, R_L, OFS_L_CFRAME);
          e_alu64_ri(c, 4, X_R11, (int32_t)CFRAME_RAWMASK);
          e_mov32_mr(c, X_R11, CFRAME_OFS_MULTRES, X_RAX);
          e_mov_rr(c, X_R8, R_BASE);
          e_add_rr(c, X_R8, X_RCX);			/* src */
          e_lea(c, X_R9, R_BASE, -16);			/* dst = &caller_base[ra] */
          e_mov_rr(c, R_BASE, X_R10);
          e_sub32_ri(c, X_RAX, 1);
          j_ret_act[nra++] = e_jcc_rel32(c, CC_E);
          {
            uint32_t lp = (uint32_t)c->len;
            e_mov_rm(c, X_R11, X_R8, 0);
            e_mov_mr(c, X_R9, 0, X_R11);
            e_add_ri(c, X_R8, 8);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RAX, 1);
            { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
          }
          j_ret_act[nra++] = e_jmp_rel32(c);

          /* nres1 > 2 (fixed multi-result with nil-fill) */
          e_patch_here(c, j_nr2);
          e_mov_rr(c, X_R8, R_BASE);
          e_add_rr(c, X_R8, X_RCX);			/* src */
          e_lea(c, X_R9, R_BASE, -16);			/* dst */
          e_mov_rr(c, R_BASE, X_R10);
          e_sub32_ri(c, X_RDX, 1);			/* want = nres1 - 1 */
          e_sub32_ri(c, X_RAX, 1);			/* nret */
          e_cmp32_rr(c, X_RAX, X_RDX);
          {
            uint32_t j_le = e_jcc_rel32(c, CC_BE);
            e_mov32_rr(c, X_RAX, X_RDX);
            e_patch_here(c, j_le);
          }
          e_sub32_rr(c, X_RDX, X_RAX);			/* nfill = want - ncopy */
          e_test32_rr(c, X_RAX, X_RAX);
          {
            uint32_t j_cd = e_jcc_rel32(c, CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov_rm(c, X_R11, X_R8, 0);
            e_mov_mr(c, X_R9, 0, X_R11);
            e_add_ri(c, X_R8, 8);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RAX, 1);
            { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_cd);
          }
          e_test32_rr(c, X_RDX, X_RDX);
          {
            uint32_t j_fd = e_jcc_rel32(c, CC_E);
            uint32_t lp = (uint32_t)c->len;
            e_mov64_mi32(c, X_R9, 0, -1);
            e_add_ri(c, X_R9, 8);
            e_sub32_ri(c, X_RDX, 1);
            { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
            e_patch_here(c, j_fd);
          }

          for (ai = 0; ai < nra; ai++)
            e_patch_here(c, j_ret_act[ai]);
          e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
          j_act_ok = e_jcc_rel32(c, CC_NE);
          /* Tier-1.5 deactivated inside callee -> OSR exit to pc_next! */
          e_mov32_rr(c, X_RDX, R_KBASE);
          e_shr32_ri(c, X_RDX, 16);
          e_compute_pc_ptr(c, X_RAX, X_RDX);
          e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
          e_jmp_reg(c, X_RCX);

          e_patch_here(c, j_act_ok);
          e_pop(c, R_KBASE);
          e_ret(c);
        }
      }
    }

    /* Slow path -> mjit_h_call(L, BASE, ra|(nres1<<8), nargs1, pc_next, ic) */
    {
      int si;
      lj_assertX(nslow <= 160, "STUB_CALL j_slow overflow");
      for (si = 0; si < nslow; si++)
        e_patch_here(c, j_slow[si]);
    }
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG5, X_RAX);
    e_mov_rr(c, R_ARG6, R_KBASE);
    e_mov32_rr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_call);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_ITERC: edi = ra | (rb<<8) | ((pc+1)<<16)                        */
  /*   Pure-x64 fast path for FF_ipairs_aux (ipairs loops at ~3 ns/iter!) */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_ic_s1, j_ic_s2, j_ic_s3, j_ic_s4, j_ic_s5, j_ic_s6, j_ic_s7;
    uint32_t j_ic_s8, j_ic_s9, j_ic_oob, j_ic_hmask, j_ic_nil, j_ic_rb2_hit, j_ic_rb2_nil;
    e_align16(c);
    a->stubs[STUB_ITERC] = (uint32_t)(a->used + c->len);
    /* Zero-push fast path for FF_ipairs_aux! */
    /* esi = ra, r10d = rb (nres1) */
    e_mov32_rr(c, X_RSI, X_RDI);
    e_and32_ri(c, X_RSI, 0xffu);
    e_mov32_rr(c, X_R10, X_RDI);
    e_shr32_ri(c, X_R10, 8);
    e_and32_ri(c, X_R10, 0xffu);
    /* Fast path supports rb == 2 (`for i in ipairs`) and rb == 3 (`for i,v in ipairs`) */
    e_cmp32_ri(c, X_R10, 2);
    j_ic_s1 = e_jcc_rel32(c, CC_B);
    e_cmp32_ri(c, X_R10, 3);
    j_ic_s2 = e_jcc_rel32(c, CC_A);
    /* Check [BASE + (ra-3)*8] is FF_ipairs_aux */
    e_mov_rm_sib(c, X_RAX, R_BASE, X_RSI, 3, -24);
    j_ic_s3 = e_check_tp_clear(c, X_RAX, X_R11, LJ_TFUNC);
    e_cmp8_mi(c, X_RAX, OFS_FN_FFID, (uint8_t)FF_ipairs_aux);
    j_ic_s4 = e_jcc_rel32(c, CC_NE);
    /* Check [BASE + (ra-2)*8] is GCtab* */
    e_mov_rm_sib(c, X_RCX, R_BASE, X_RSI, 3, -16);
    j_ic_s5 = e_check_tp_clear(c, X_RCX, X_R11, LJ_TTAB);
    /* Check [BASE + (ra-1)*8] is exact non-negative int32 number */
    e_mov_rm_sib(c, X_RDX, R_BASE, X_RSI, 3, -8);
    j_ic_s6 = e_check_num_reg(c, X_RDX, X_R11);
    e_movq_xr(c, 0, X_RDX);
    e_cvttsd2si32_rx(c, X_RAX, 0);
    e_cvtsi2sd32_xr(c, 1, X_RAX);
    e_ucomisd_xx(c, 0, 1);
    j_ic_s7 = e_jcc_rel32(c, CC_NE);
    j_ic_s8 = e_jcc_rel32(c, CC_P);
    e_test32_rr(c, X_RAX, X_RAX);
    j_ic_s9 = e_jcc_rel32(c, CC_S);
    e_add32_ri(c, X_RAX, 1);			/* eax = idx + 1 (>= 1) */
    e_cmp32_rm(c, X_RAX, X_RCX, OFS_TAB_ASIZE);
    j_ic_oob = e_jcc_rel32(c, CC_AE);
    e_mov_rm(c, X_R8, X_RCX, OFS_TAB_ARRAY);
    e_mov_rm_sib(c, X_R9, X_R8, X_RAX, 3, 0);
    e_cmp_ri(c, X_R9, -1);
    j_ic_nil = e_jcc_rel32(c, CC_E);
    /* Found array[idx+1]! Store idx+1 (as double) at BASE[ra] and val at BASE[ra+1]. */
    e_cvtsi2sd32_xr(c, 0, X_RAX);
    e_lea_sib(c, X_R8, R_BASE, X_RSI, 3, 0);
    e_movsd_mx(c, X_R8, 0, 0);
    e_cmp32_ri(c, X_R10, 2);
    j_ic_rb2_hit = e_jcc_rel32(c, CC_E);
    e_mov_mr(c, X_R8, 8, X_R9);
    e_patch_here(c, j_ic_rb2_hit);
    e_ret(c);

    /* idx+1 >= asize: if hmask == 0, guaranteed nil (end of ipairs)! */
    e_patch_here(c, j_ic_oob);
    e_cmp32_mi(c, X_RCX, OFS_TAB_HMASK, 0);
    j_ic_hmask = e_jcc_rel32(c, CC_NE);
    e_patch_here(c, j_ic_nil);
    e_lea_sib(c, X_R8, R_BASE, X_RSI, 3, 0);
    e_mov64_mi32(c, X_R8, 0, -1);
    e_cmp32_ri(c, X_R10, 2);
    j_ic_rb2_nil = e_jcc_rel32(c, CC_E);
    e_mov64_mi32(c, X_R8, 8, -1);
    e_patch_here(c, j_ic_rb2_nil);
    e_ret(c);

    /* Fallback to C mjit_h_iterc for custom iterators or hash-part integer keys. */
    e_patch_here(c, j_ic_s1);
    e_patch_here(c, j_ic_s2);
    e_patch_here(c, j_ic_s3);
    e_patch_here(c, j_ic_s4);
    e_patch_here(c, j_ic_s5);
    e_patch_here(c, j_ic_s6);
    e_patch_here(c, j_ic_s7);
    e_patch_here(c, j_ic_s8);
    e_patch_here(c, j_ic_s9);
    e_patch_here(c, j_ic_hmask);
    e_push(c, R_KBASE);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG4, X_RAX);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_iterc);
    e_stub_ret_osr(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_ITERN: edi = ra | (rb<<8) | ((pc+1)<<16) (zero-push fast path!) */
  /*   Returns eax = 1 (entry found), 0 (done), 2 (ITERC ran -> ITERL).    */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_not_keyidx, j_hash_start, j_arr_nil, j_iter_done, j_hash_nil, j_osr;
    e_align16(c);
    a->stubs[STUB_ITERN] = (uint32_t)(a->used + c->len);
    /* esi = ra */
    e_mov32_rr(c, X_RSI, X_RDI);
    e_and32_ri(c, X_RSI, 0xffu);
    e_mov_rm_sib(c, X_RAX, R_BASE, X_RSI, 3, -8);
    e_shr_ri(c, X_RAX, 32);
    e_cmp32_ri(c, X_RAX, (int32_t)LJ_KEYINDEX);
    j_not_keyidx = e_jcc_rel32(c, CC_NE);

    e_mov_rm_sib(c, X_RCX, R_BASE, X_RSI, 3, -16);
    e_cleartp(c, X_RCX);				/* rcx = GCtab *t */
    e_mov32_rm_sib(c, X_RDX, R_BASE, X_RSI, 3, -8);	/* edx = idx */
    e_mov32_rm(c, X_R8, X_RCX, OFS_TAB_ASIZE);		/* r8d = asize */
    e_mov_rm(c, X_R9, X_RCX, OFS_TAB_ARRAY);		/* r9 = array */
    {
      uint32_t arr_lp = (uint32_t)c->len;
      e_cmp32_rr(c, X_RDX, X_R8);
      j_hash_start = e_jcc_rel32(c, CC_AE);
      e_mov_rm_sib(c, X_RAX, X_R9, X_RDX, 3, 0);
      e_cmp_ri(c, X_RAX, -1);
      j_arr_nil = e_jcc_rel32(c, CC_E);
      e_cvtsi2sd32_xr(c, 0, X_RDX);
      e_lea_sib(c, X_R10, R_BASE, X_RSI, 3, 0);
      e_movsd_mx(c, X_R10, 0, 0);
      e_mov_mr(c, X_R10, 8, X_RAX);
      e_add32_ri(c, X_RDX, 1);
      e_mov32_mr(c, X_R10, -8, X_RDX);
      e_mov_ri32(c, X_RAX, 1);
      e_ret(c);
      e_patch_here(c, j_arr_nil);
      e_add32_ri(c, X_RDX, 1);
      { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, arr_lp); }
    }
    e_patch_here(c, j_hash_start);
    e_sub32_rr(c, X_RDX, X_R8);
    {
      uint32_t j_it_sh = 0, j_sh_done = 0, j_sh_nil = 0;
      e_cmp32_mi(c, X_RCX, OFS_TAB_FREETOP_OFS, 0);
      j_it_sh = e_jcc_rel32(c, CC_L);
      e_mov32_rm(c, X_R10, X_RCX, OFS_TAB_HMASK);
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
      {
        uint32_t hash_lp = (uint32_t)c->len;
        e_cmp32_rr(c, X_RDX, X_R10);
        j_iter_done = e_jcc_rel32(c, CC_A);
        e_mov32_rr(c, X_RAX, X_RDX);
        e_mul3_reg(c, X_RAX);
        e_shl_ri(c, X_RAX, 3);
        e_add_rr(c, X_RAX, X_R11);
        e_mov_rm(c, X_R9, X_RAX, OFS_NODE_VAL);
        e_cmp_ri(c, X_R9, -1);
        j_hash_nil = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_RCX, X_RAX, OFS_NODE_KEY);
        e_mov_mr_sib(c, R_BASE, X_RSI, 3, 0, X_RCX);
        e_mov_mr_sib(c, R_BASE, X_RSI, 3, 8, X_R9);
        e_add32_rr(c, X_RDX, X_R8);
        e_add32_ri(c, X_RDX, 1);
        e_mov32_mr_sib(c, R_BASE, X_RSI, 3, -8, X_RDX);
        e_mov_ri32(c, X_RAX, 1);
        e_ret(c);
        e_patch_here(c, j_hash_nil);
        e_add32_ri(c, X_RDX, 1);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, hash_lp); }
      }
      /* Shaped table dense inline ITERN scan (asize == 0, rdx = slot index)! */
      e_patch_here(c, j_it_sh);
      e_mov_rm(c, X_R11, X_RCX, OFS_TAB_NODE);
      e_movzx8_rm(c, X_R10, X_R11, OFS_SHAPE_NKEYS);
      e_mov_rm(c, X_R11, X_R11, OFS_SHAPE_KEYS);
      e_mov_rm(c, X_RCX, X_RCX, OFS_TAB_ARRAY);
      {
        uint32_t sh_lp = (uint32_t)c->len;
        e_cmp32_rr(c, X_RDX, X_R10);
        j_sh_done = e_jcc_rel32(c, CC_AE);
        e_mov_rm_sib(c, X_R9, X_RCX, X_RDX, 3, 0);
        e_cmp_ri(c, X_R9, -1);
        j_sh_nil = e_jcc_rel32(c, CC_E);
        e_mov_rm_sib(c, X_RAX, X_R11, X_RDX, 3, 0);
        e_mov_ri64(c, X_R8, (uint64_t)LJ_TSTR << 47);
        e_or_rr(c, X_RAX, X_R8);
        e_mov_mr_sib(c, R_BASE, X_RSI, 3, 0, X_RAX);
        e_mov_mr_sib(c, R_BASE, X_RSI, 3, 8, X_R9);
        e_add32_ri(c, X_RDX, 1);
        e_mov32_mr_sib(c, R_BASE, X_RSI, 3, -8, X_RDX);
        e_mov_ri32(c, X_RAX, 1);
        e_ret(c);
        e_patch_here(c, j_sh_nil);
        e_add32_ri(c, X_RDX, 1);
        { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, sh_lp); }
      }
      e_patch_here(c, j_sh_done);
    }
    e_patch_here(c, j_iter_done);
    e_mov_ri32(c, X_RAX, 0);
    e_ret(c);

    /* Custom iterator fallback: call mjit_h_iterc and return eax = 2! */
    e_patch_here(c, j_not_keyidx);
    e_push(c, R_KBASE);
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG4, X_RAX);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_iterc);
    e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
    e_test_rr(c, X_RAX, X_RAX);
    j_osr = e_jcc_rel32(c, CC_NE);
    e_mov_ri32(c, X_RAX, 2);
    e_pop(c, R_KBASE);
    e_ret(c);
    e_patch_here(c, j_osr);
    e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
    e_jmp_reg(c, X_RCX);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TNEW / ZERO / ARR / HCOLO / HASH / STUB_TDUP* / FNEW            */
  /*   Fast paths call DynASM bump-pointer slab allocators directly!       */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_arr_slow2, j_arr_slow3;
    uint32_t j_hc_slow1, j_hc_slow2;
    uint32_t j_hs_slow1, j_hs_slow2;
    uint32_t j_z_gc, j_z_null;
    uint32_t j_da_slow1, j_da_slow2;
    uint32_t j_dh_slow1, j_dh_slow2;

#if defined(SJ_USE_SLAB) && LJ_HASJIT
    /* STUB_TNEW_ARR (rd != 0, hbits == 0, asize <= 16): NEVER gated by sj_tnew_presize! */
    e_align16(c);
    a->stubs[STUB_TNEW_ARR] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_arr_slow2 = e_jcc_rel32(c, CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tnew_arr_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_arr_slow3 = e_jcc_rel32(c, CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* STUB_TNEW_HCOLO: edi = ra | ((pc+1)<<16), esi = rd, ecx = packed_hcolo */
    e_align16(c);
    a->stubs[STUB_TNEW_HCOLO] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_hc_slow1 = e_jcc_rel32(c, CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tnew_hcolo_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_hc_slow2 = e_jcc_rel32(c, CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* STUB_TNEW_HASH (hbits 4..6): edi = ra | ((pc+1)<<16), esi = rd, ecx = packed_hash */
    e_align16(c);
    a->stubs[STUB_TNEW_HASH] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_hs_slow1 = e_jcc_rel32(c, CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tnew_hash_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_hs_slow2 = e_jcc_rel32(c, CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* STUB_TNEW_ZERO (rd == 0, `{}`): unified call to shared lj_vm_tnew_fb_fast!
    ** Handles presize=0, ready skeletons, trained hbits 0..6 / aidx 1..4, AND
    ** steady-state empty `{}` (tpl_state == 0 && alloc_cnt >= 4) in one shared stub! */
    e_align16(c);
    a->stubs[STUB_TNEW_ZERO] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_z_gc = e_jcc_rel32(c, CC_AE);
    e_mov_rm(c, X_RCX, R_BASE, -16);
    e_cleartp(c, X_RCX);				/* rcx = GCfunc *fn */
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);				/* eax = pcoffs = pc + 1 */
    e_mov_rm(c, X_RDX, X_RCX, OFS_FN_PC);
    e_lea_sib(c, X_RDX, X_RDX, X_RAX, 2, 0);		/* rdx = pc_next */
    e_call_vm_slab(c, (const void *)lj_vm_tnew_fb_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_z_null = e_jcc_rel32(c, CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);
#endif

    e_align16(c);
    a->stubs[STUB_TNEW] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
#if defined(SJ_USE_SLAB) && LJ_HASJIT
    e_patch_here(c, j_arr_slow2);
    e_patch_here(c, j_arr_slow3);
    e_patch_here(c, j_hc_slow1);
    e_patch_here(c, j_hc_slow2);
    e_patch_here(c, j_hs_slow1);
    e_patch_here(c, j_hs_slow2);
    e_patch_here(c, j_z_gc);
    e_patch_here(c, j_z_null);
#endif
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG5, X_RAX);
    e_mov32_rr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tnew);
    e_stub_ret_reload(c);

#if defined(SJ_USE_SLAB) && LJ_HASJIT
    /* STUB_TDUP_ARR: edi = ra | ((pc+1)<<16), esi = rd, rcx = kt, edx = packed */
    e_align16(c);
    a->stubs[STUB_TDUP_ARR] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_da_slow1 = e_jcc_rel32(c, CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tdup_arr_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_da_slow2 = e_jcc_rel32(c, CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    /* STUB_TDUP_HCOLO: edi = ra | ((pc+1)<<16), esi = rd, rcx = kt, edx = packed */
    e_align16(c);
    a->stubs[STUB_TDUP_HCOLO] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_dh_slow1 = e_jcc_rel32(c, CC_AE);
    e_call_vm_slab(c, (const void *)lj_vm_tdup_hcolo_fast);
    e_test_rr(c, X_RAX, X_RAX);
    j_dh_slow2 = e_jcc_rel32(c, CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)LJ_TTAB << 47);
    e_or_rr(c, X_RAX, X_RCX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);
#endif

    e_align16(c);
    a->stubs[STUB_TDUP] = (uint32_t)(a->used + c->len);
    e_push(c, R_KBASE);
#if defined(SJ_USE_SLAB) && LJ_HASJIT
    e_patch_here(c, j_da_slow1);
    e_patch_here(c, j_da_slow2);
    e_patch_here(c, j_dh_slow1);
    e_patch_here(c, j_dh_slow2);
#endif
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_compute_pc_ptr(c, R_ARG5, X_RAX);
    e_mov32_rr(c, R_ARG4, X_RSI);
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_and32_ri(c, R_ARG3, 0xffu);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_tdup);
    e_stub_ret_reload(c);
  }

  e_align16(c);
  a->stubs[STUB_FNEW] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
#ifdef SJ_USE_SLAB
  /* Pure-x64 fast slab closure allocation for nuv <= 2 (inherited or already-open local UVs!). */
  {
    uint32_t j_fn_s[24];
    int nfn = 0;
    uint32_t j_uv_done, j_slab_bump, j_slab_got, j_no_clc;
    e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
    e_cmp_rm(c, X_RAX, R_DISP, OFS_DISP_GC_THRESH);
    j_fn_s[nfn++] = e_jcc_rel32(c, CC_AE);
    e_cmp8_mi(c, R_DISP, OFS_DISP_PROF_ALLOC, 0);
    j_fn_s[nfn++] = e_jcc_rel32(c, CC_NE);

    /* r8 = child_pt = ((GCRef *)KBASE)[-(rd+1)] */
    e_mov32_rr(c, X_RAX, X_RSI);
    e_add32_ri(c, X_RAX, 1);
    e_shl_ri(c, X_RAX, 3);
    e_mov_rr(c, X_R8, R_KBASE);
    e_sub_rr(c, X_R8, X_RAX);
    e_mov_rm(c, X_R8, X_R8, 0);

    /* ecx = nuv = child_pt->sizeuv; fast path handles 0..2. */
    e_movzx8_rm(c, X_RCX, X_R8, OFS_PT_SIZEUV);
    e_cmp32_ri(c, X_RCX, 2);
    j_fn_s[nfn++] = e_jcc_rel32(c, CC_A);

    /* r9 = parent GCfuncL* from [R_BASE - 16]. */
    e_mov_rm(c, X_R9, R_BASE, -16);
    e_cleartp(c, X_R9);

    /* Resolve upvalues 0..nuv-1 BEFORE popping GCfuncL slab: uv0 -> r11, uv1 -> R_KBASE. */
    e_test32_rr(c, X_RCX, X_RCX);
    j_uv_done = e_jcc_rel32(c, CC_E);
    {
      int ui;
      for (ui = 0; ui < 2; ui++) {
        int dst_reg = (ui == 0) ? X_R11 : R_KBASE;
        uint32_t j_skip_u1 = 0, j_loc, j_got;
        if (ui == 1) {
          e_cmp32_ri(c, X_RCX, 2);
          j_skip_u1 = e_jcc_rel32(c, CC_B);
        }
        e_mov_rm(c, X_R10, X_R8, OFS_PT_UV);
        e_movzx16_rm(c, X_RAX, X_R10, ui * 2);
        e_cmp32_ri(c, X_RAX, (int32_t)PROTO_UV_LOCAL);
        j_loc = e_jcc_rel32(c, CC_AE);
        /* Inherited upvalue from parent->uvptr[v]. */
        e_mov_rm_sib(c, dst_reg, X_R9, X_RAX, 3, OFS_FN_UVPTR);
        j_got = e_jmp_rel32(c);

        /* Local upvalue: scan L->openupval (sorted descending!) with r10 = GCRef *pp.
        ** R31A-P3c: On miss, allocate fresh 48B open GCupval inline from sj_slab.bins[4]! */
        e_patch_here(c, j_loc);
        e_mov32_rr(c, X_RDX, X_RAX);
        e_and32_ri(c, X_RDX, 0xffu);
        e_lea_sib(c, X_RDX, R_BASE, X_RDX, 3, 0);	/* rdx = slot */
        e_lea(c, X_R10, R_L, OFS_L_OPENUV);		/* r10 = pp = &L->openupval */
        {
          uint32_t lp = (uint32_t)c->len;
          uint32_t j_hit, j_miss1, j_miss2, j_uv_bump, j_uv_got, j_got_exist;
          e_mov_rm(c, dst_reg, X_R10, 0);		/* dst_reg = *pp */
          e_test_rr(c, dst_reg, dst_reg);
          j_miss1 = e_jcc_rel32(c, CC_E);
          e_cmp_rm(c, X_RDX, dst_reg, OFS_UV_V);
          j_hit = e_jcc_rel32(c, CC_E);
          j_miss2 = e_jcc_rel32(c, CC_A);
          e_lea(c, X_R10, dst_reg, OFS_GCH_NEXTGC);	/* pp = &p->nextgc */
          { uint32_t j = e_jmp_rel32(c); e_patch_rel32(c, j, lp); }

          /* Hit existing open upvalue in L->openupval. */
          e_patch_here(c, j_hit);
          e_shr32_ri(c, X_RAX, 14);
          e_and32_ri(c, X_RAX, 1u);
          e_movzx8_rm(c, X_RDX, dst_reg, OFS_UV_IMMUTABLE);
          e_cmp32_rr(c, X_RAX, X_RDX);
          j_fn_s[nfn++] = e_jcc_rel32(c, CC_NE);
          e_mov_rm(c, X_R10, X_R8, OFS_PT_UV);
          e_movzx16_rm(c, X_RAX, X_R10, ui * 2);
          e_shl_ri(c, X_RAX, 24);
          e_mov32_rm(c, X_RDX, X_R9, OFS_FN_PC);
          e_xor32_rr(c, X_RAX, X_RDX);
          e_cmp32_rm(c, X_RAX, dst_reg, OFS_UV_DHASH);
          j_fn_s[nfn++] = e_jcc_rel32(c, CC_NE);
          e_movzx8_rm(c, X_RDX, R_DISP, OFS_DISP_GC_WHITE);
          e_mov_ri32(c, X_RAX, (int32_t)LJ_GC_WHITES);
          e_xor32_rr(c, X_RDX, X_RAX);
          e_and32_rr(c, X_RDX, X_RAX);
          e_movzx8_rm(c, X_RAX, dst_reg, OFS_GCH_MARKED);
          e_test32_rr(c, X_RAX, X_RDX);
          j_fn_s[nfn++] = e_jcc_rel32(c, CC_NE);
          j_got_exist = e_jmp_rel32(c);

          /* Miss: allocate fresh 48B open GCupval from sj_slab.bins[4] (r10=pp, rdx=slot)! */
          e_patch_here(c, j_miss1);
          e_patch_here(c, j_miss2);
          {
            int32_t bin4_ofs = OFS_DISP_SLAB_BINS + 4 * (int32_t)sizeof(SJSlabBin);
            e_mov_rm(c, dst_reg, R_DISP, bin4_ofs);
            e_test_rr(c, dst_reg, dst_reg);
            j_uv_bump = e_jcc_rel32(c, CC_E);
            e_mov_rm(c, X_RAX, dst_reg, 0);
            e_mov_mr(c, R_DISP, bin4_ofs, X_RAX);
            e_prefetch_t0(c, X_RAX);
            e_mov32_rm(c, X_RAX, R_DISP, bin4_ofs + OFS_SBIN_FREECNT);
            e_sub32_ri(c, X_RAX, 1);
            e_mov32_mr(c, R_DISP, bin4_ofs + OFS_SBIN_FREECNT, X_RAX);
            j_uv_got = e_jmp_rel32(c);

            e_patch_here(c, j_uv_bump);
            e_mov_rm(c, dst_reg, R_DISP, bin4_ofs + OFS_SBIN_BUMP);
            e_cmp_rm(c, dst_reg, R_DISP, bin4_ofs + OFS_SBIN_BUMPEND);
            j_fn_s[nfn++] = e_jcc_rel32(c, CC_AE);
            e_lea(c, X_RAX, dst_reg, (int32_t)sizeof(GCupval));
            e_mov_mr(c, R_DISP, bin4_ofs + OFS_SBIN_BUMP, X_RAX);

            e_patch_here(c, j_uv_got);
            /* g->gc.total += sizeof(GCupval) (48) */
            e_mov_rm(c, X_RAX, R_DISP, OFS_DISP_GC_TOTAL);
            e_add_ri(c, X_RAX, (int32_t)sizeof(GCupval));
            e_mov_mr(c, R_DISP, OFS_DISP_GC_TOTAL, X_RAX);
            /* uv->v = slot (rdx) */
            e_mov_mr(c, dst_reg, OFS_UV_V, X_RDX);
            /* Reload v = proto_uv(child_pt)[ui] into eax; compute dhash & packed header! */
            e_mov_rm(c, X_RAX, X_R8, OFS_PT_UV);
            e_movzx16_rm(c, X_RAX, X_RAX, ui * 2);
            e_mov32_rr(c, X_RDX, X_RAX);
            e_shl_ri(c, X_RDX, 24);
            e_mov32_rm(c, X_RAX, X_R9, OFS_FN_PC);
            e_xor32_rr(c, X_RDX, X_RAX);
            e_mov32_mr(c, dst_reg, OFS_UV_DHASH, X_RDX);
            /* Pack (marked | gct<<8 | closed<<16 | immutable<<24) in one 32-bit write! */
            e_mov_rm(c, X_RAX, X_R8, OFS_PT_UV);
            e_movzx16_rm(c, X_RAX, X_RAX, ui * 2);
            e_shr32_ri(c, X_RAX, 14);
            e_and32_ri(c, X_RAX, 1u);
            e_shl_ri(c, X_RAX, 24);
            e_movzx8_rm(c, X_RDX, R_DISP, OFS_DISP_GC_WHITE);
            e_and32_ri(c, X_RDX, (uint32_t)LJ_GC_WHITES);
            e_or32_rr(c, X_RAX, X_RDX);
            e_mov_ri32(c, X_RDX, ((uint32_t)(uint8_t)(~LJ_TUPVAL)) << 8);
            e_or32_rr(c, X_RAX, X_RDX);
            e_mov32_mr(c, dst_reg, OFS_GCH_MARKED, X_RAX);
            /* Link into sorted L->openupval at r10 = pp: uv->nextgc = *pp; *pp = uv; */
            e_mov_rm(c, X_RAX, X_R10, 0);
            e_mov_mr(c, dst_reg, OFS_GCH_NEXTGC, X_RAX);
            e_mov_mr(c, X_R10, 0, dst_reg);
            /* Link into g->uvhead doubly-linked list. */
            e_lea(c, X_RAX, R_DISP, OFS_DISP_UVHEAD);
            e_mov_mr(c, dst_reg, OFS_UV_PREV, X_RAX);
            e_mov_rm(c, X_RDX, X_RAX, OFS_UV_NEXT);
            e_mov_mr(c, dst_reg, OFS_UV_NEXT, X_RDX);
            e_mov_mr(c, X_RDX, OFS_UV_PREV, dst_reg);
            e_mov_mr(c, X_RAX, OFS_UV_NEXT, dst_reg);
          }
          e_patch_here(c, j_got_exist);
        }
        e_patch_here(c, j_got);
        if (ui == 1)
          e_patch_here(c, j_skip_u1);
      }
    }
    e_patch_here(c, j_uv_done);

    /* Allocate GCfuncL from sj_slab.bins[3 + nuv] (slot_sz = 40 + nuv*8: 40/48/56B). */
    e_lea(c, X_R10, X_RCX, 3);
    e_shl_ri(c, X_R10, 5);
    e_add_rr(c, X_R10, R_DISP);
    e_add_ri(c, X_R10, OFS_DISP_SLAB_BINS);
    e_mov_rm(c, X_RAX, X_R10, 0);
    e_test_rr(c, X_RAX, X_RAX);
    j_slab_bump = e_jcc_rel32(c, CC_E);
    e_mov_rm(c, X_RDX, X_RAX, 0);
    e_mov_mr(c, X_R10, 0, X_RDX);
    e_prefetch_t0(c, X_RDX);
    e_mov32_rm(c, X_RDX, X_R10, OFS_SBIN_FREECNT);
    e_sub32_ri(c, X_RDX, 1);
    e_mov32_mr(c, X_R10, OFS_SBIN_FREECNT, X_RDX);
    j_slab_got = e_jmp_rel32(c);

    e_patch_here(c, j_slab_bump);
    e_mov_rm(c, X_RAX, X_R10, OFS_SBIN_BUMP);
    e_cmp_rm(c, X_RAX, X_R10, OFS_SBIN_BUMPEND);
    j_fn_s[nfn++] = e_jcc_rel32(c, CC_AE);
    e_lea_sib(c, X_RDX, X_RAX, X_RCX, 3, 40);
    e_mov_mr(c, X_R10, OFS_SBIN_BUMP, X_RDX);

    /* Initialize GCfuncL header & link into g->gc.root / total / young_objs (0 bailouts past here!). */
    e_patch_here(c, j_slab_got);
    e_mov32_rr(c, X_RDX, X_RCX);
    e_shl_ri(c, X_RDX, 3);
    e_add_ri(c, X_RDX, 40);
    e_add_rm(c, X_RDX, R_DISP, OFS_DISP_GC_TOTAL);
    e_mov_mr(c, R_DISP, OFS_DISP_GC_TOTAL, X_RDX);
    e_mov_rm(c, X_RDX, R_DISP, OFS_DISP_GC_ROOT);
    e_mov_mr(c, X_RAX, OFS_GCH_NEXTGC, X_RDX);
    e_mov_mr(c, R_DISP, OFS_DISP_GC_ROOT, X_RAX);
    e_mov32_rm(c, X_RDX, R_DISP, OFS_DISP_YOUNG_OBJS);
    e_add32_ri(c, X_RDX, 1);
    e_mov32_mr(c, R_DISP, OFS_DISP_YOUNG_OBJS, X_RDX);

    e_movzx8_rm(c, X_RDX, R_DISP, OFS_DISP_GC_WHITE);
    e_and32_ri(c, X_RDX, (uint32_t)LJ_GC_WHITES);
    e_mov32_rr(c, X_R10, X_RCX);
    e_shl_ri(c, X_R10, 24);
    e_or32_rr(c, X_RDX, X_R10);
    e_mov_ri32(c, X_R10, (((uint32_t)(uint8_t)(~LJ_TFUNC)) << 8) | ((uint32_t)FF_LUA << 16));
    e_or32_rr(c, X_RDX, X_R10);
    e_mov32_mr(c, X_RAX, OFS_GCH_MARKED, X_RDX);
    e_mov32_mi(c, X_RAX, OFS_FN_TNEWSLOT, 0);
    e_mov_rm(c, X_RDX, X_R9, OFS_FN_ENV);
    e_mov_mr(c, X_RAX, OFS_FN_ENV, X_RDX);
    e_lea(c, X_RDX, X_R8, (int32_t)sizeof(GCproto));
    e_mov_mr(c, X_RAX, OFS_FN_PC, X_RDX);

    e_test32_rr(c, X_RCX, X_RCX);
    {
      uint32_t j_nu0 = e_jcc_rel32(c, CC_E);
      e_mov_mr(c, X_RAX, OFS_FN_UVPTR, X_R11);
      e_cmp32_ri(c, X_RCX, 2);
      {
        uint32_t j_nu1 = e_jcc_rel32(c, CC_B);
        e_mov_mr(c, X_RAX, OFS_FN_UVPTR + 8, R_KBASE);
        e_patch_here(c, j_nu1);
      }
      e_patch_here(c, j_nu0);
    }

    /* Saturating 3-bit closure counter on child_pt->flags (exact lj_func.c:152). */
    e_movzx8_rm(c, X_RDX, X_R8, OFS_PT_FLAGS);
    e_mov32_rr(c, X_R10, X_RDX);
    e_and32_ri(c, X_R10, 0xe0u);
    e_cmp32_ri(c, X_R10, 0xe0u);
    j_no_clc = e_jcc_rel32(c, CC_E);
    e_add32_ri(c, X_RDX, (int32_t)PROTO_CLCOUNT);
    e_mov8_mr(c, X_R8, OFS_PT_FLAGS, X_RDX);
    e_patch_here(c, j_no_clc);

    e_mov_ri64(c, X_RDX, (uint64_t)LJ_TFUNC << 47);
    e_or_rr(c, X_RAX, X_RDX);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_and32_ri(c, X_RDX, 0xffu);
    e_mov_mr_sib(c, R_BASE, X_RDX, 3, 0, X_RAX);
    e_pop(c, R_KBASE);
    e_ret(c);

    {
      int fi;
      lj_assertX(nfn <= 24, "STUB_FNEW slow jump overflow");
      for (fi = 0; fi < nfn; fi++) e_patch_here(c, j_fn_s[fi]);
    }
  }
#endif
  e_mov32_rr(c, X_RAX, X_RDI);
  e_shr32_ri(c, X_RAX, 16);
  e_compute_pc_ptr(c, R_ARG5, X_RAX);
  e_mov32_rr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_and32_ri(c, R_ARG3, 0xffu);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_fnew);
  e_stub_ret_reload(c);

  e_align16(c);
  a->stubs[STUB_TSETM] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_mov32_rr(c, X_RAX, X_RDI);
  e_shr32_ri(c, X_RAX, 16);
  e_compute_pc_ptr(c, R_ARG5, X_RAX);
  e_mov32_rr(c, R_ARG4, X_RSI);
  e_mov32_rr(c, R_ARG3, X_RDI);
  e_and32_ri(c, R_ARG3, 0xffu);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_tsetm);
  e_stub_ret_reload(c);

  /* -------------------------------------------------------------------- */
  /* STUB_CLOSEUV: rax = L->openupval (non-NULL), rdx = level (<= uv->v)  */
  /*   R31A-P3c: Pure-x64 close for live current-white UVs; C fallback    */
  /*   only for rare dead/gray/black UVs during GC.                       */
  /* -------------------------------------------------------------------- */
  {
    uint32_t lp, j_slow, j_done;
    e_align16(c);
    a->stubs[STUB_CLOSEUV] = (uint32_t)(a->used + c->len);
    lp = (uint32_t)c->len;
    e_movzx8_rm(c, X_RCX, R_DISP, OFS_DISP_GC_WHITE);
    e_and32_ri(c, X_RCX, (uint32_t)LJ_GC_WHITES);
    e_movzx8_rm(c, X_R8, X_RAX, OFS_GCH_MARKED);
    e_and32_ri(c, X_R8, (uint32_t)(LJ_GC_WHITES | LJ_GC_BLACK));
    e_cmp32_rr(c, X_R8, X_RCX);
    j_slow = e_jcc_rel32(c, CC_NE);
    /* Pop from L->openupval into r10. */
    e_mov_rm(c, X_R10, X_RAX, OFS_GCH_NEXTGC);
    e_mov_mr(c, R_L, OFS_L_OPENUV, X_R10);
    /* Unlink from g->uvhead doubly-linked list. */
    e_mov_rm(c, X_R8, X_RAX, OFS_UV_PREV);
    e_mov_rm(c, X_R11, X_RAX, OFS_UV_NEXT);
    e_mov_mr(c, X_R11, OFS_UV_PREV, X_R8);
    e_mov_mr(c, X_R8, OFS_UV_NEXT, X_R11);
    /* Copy *uv->v to uv->tv, set uv->v = &uv->tv, uv->closed = 1. */
    e_mov_rm(c, X_R8, X_RAX, OFS_UV_V);
    e_mov_rm(c, X_R11, X_R8, 0);
    e_mov_mr(c, X_RAX, OFS_UV_TV, X_R11);
    e_lea(c, X_R8, X_RAX, OFS_UV_TV);
    e_mov_mr(c, X_RAX, OFS_UV_V, X_R8);
    e_mov8_mi(c, X_RAX, OFS_UV_CLOSED, 1);
    /* Link closed UV into g->gc.root and increment young_objs. */
    e_mov_rm(c, X_R8, R_DISP, OFS_DISP_GC_ROOT);
    e_mov_mr(c, X_RAX, OFS_GCH_NEXTGC, X_R8);
    e_mov_mr(c, R_DISP, OFS_DISP_GC_ROOT, X_RAX);
    e_mov32_rm(c, X_R8, R_DISP, OFS_DISP_YOUNG_OBJS);
    e_add32_ri(c, X_R8, 1);
    e_mov32_mr(c, R_DISP, OFS_DISP_YOUNG_OBJS, X_R8);
    /* Next open UV in r10. */
    e_mov_rr(c, X_RAX, X_R10);
    e_test_rr(c, X_RAX, X_RAX);
    j_done = e_jcc_rel32(c, CC_E);
    e_cmp_rm(c, X_RDX, X_RAX, OFS_UV_V);
    { uint32_t j = e_jcc_rel32(c, CC_BE); e_patch_rel32(c, j, lp); }
    e_patch_here(c, j_done);
    e_ret(c);

    e_patch_here(c, j_slow);
    e_push(c, R_KBASE);
    e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, X_RDX);
    e_call_c(c, (const void *)lj_func_closeuv);
    e_pop(c, R_KBASE);
    e_ret(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_VARG: edi = ins, esi = pc_idx + 1 (zero-push pure-x64 fast!)    */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_nv0, j_nv_done, j_multret, j_varg_slow;
    e_align16(c);
    a->stubs[STUB_VARG] = (uint32_t)(a->used + c->len);
    e_mov_rm(c, X_R8, R_BASE, -8);
    e_sub_ri(c, X_R8, (int32_t)FRAME_VARG);		/* r8 = delta (bytes) */
    e_mov32_rr(c, X_RAX, X_RDI);
    e_shr32_ri(c, X_RAX, 16);
    e_and32_ri(c, X_RAX, 0xffu);			/* eax = numparams */
    e_mov_rr(c, X_RCX, R_BASE);
    e_sub_rr(c, X_RCX, X_R8);
    e_lea_sib(c, X_RCX, X_RCX, X_RAX, 3, 0);		/* rcx = src = base - delta + numparams*8 */
    e_lea(c, X_RDX, R_BASE, -16);			/* rdx = src_end = base - 2 */
    e_sub_rr(c, X_RDX, X_RCX);				/* rdx = (src_end - src) bytes */
    j_nv0 = e_jcc_rel32(c, CC_LE);
    e_shr_ri(c, X_RDX, 3);				/* rdx = nvarg > 0 */
    j_nv_done = e_jmp_rel32(c);
    e_patch_here(c, j_nv0);
    e_xor32_rr(c, X_RDX, X_RDX);
    e_patch_here(c, j_nv_done);

    e_mov32_rr(c, X_R8, X_RDI);
    e_shr32_ri(c, X_R8, 8);
    e_and32_ri(c, X_R8, 0xffu);				/* r8d = ra */
    e_lea_sib(c, X_R9, R_BASE, X_R8, 3, 0);		/* r9 = dst = &BASE[ra] */
    e_mov32_rr(c, X_R10, X_RDI);
    e_shr32_ri(c, X_R10, 24);				/* r10d = nres1 */
    e_test32_rr(c, X_R10, X_R10);
    j_multret = e_jcc_rel32(c, CC_E);

    /* Fixed nres1 > 0: copy min(nvarg, want) and nil-fill remainder! */
    e_sub32_ri(c, X_R10, 1);				/* r10d = want */
    e_mov32_rr(c, X_RAX, X_RDX);
    e_cmp32_rr(c, X_RAX, X_R10);
    {
      uint32_t j_le = e_jcc_rel32(c, CC_BE);
      e_mov32_rr(c, X_RAX, X_R10);
      e_patch_here(c, j_le);
    }
    e_sub32_rr(c, X_R10, X_RAX);			/* r10d = nfill */
    e_test32_rr(c, X_RAX, X_RAX);
    {
      uint32_t j_cd = e_jcc_rel32(c, CC_E);
      uint32_t lp = (uint32_t)c->len;
      e_mov_rm(c, X_R11, X_RCX, 0);
      e_mov_mr(c, X_R9, 0, X_R11);
      e_add_ri(c, X_RCX, 8);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_RAX, 1);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      e_patch_here(c, j_cd);
    }
    e_test32_rr(c, X_R10, X_R10);
    {
      uint32_t j_fd = e_jcc_rel32(c, CC_E);
      uint32_t lp = (uint32_t)c->len;
      e_mov64_mi32(c, X_R9, 0, -1);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_R10, 1);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      e_patch_here(c, j_fd);
    }
    e_ret(c);

    /* MULTRET (nres1 == 0): check maxstack, set cframe_multres, copy nvarg slots! */
    e_patch_here(c, j_multret);
    e_lea_sib(c, X_R11, X_R9, X_RDX, 3, 0);		/* dst + nvarg */
    e_cmp_rm(c, X_R11, R_L, OFS_L_MAXSTACK);
    j_varg_slow = e_jcc_rel32(c, CC_A);
    e_mov_rm(c, X_R10, R_L, OFS_L_CFRAME);
    e_alu64_ri(c, 4, X_R10, (int32_t)CFRAME_RAWMASK);
    e_lea(c, X_RAX, X_RDX, 1);
    e_mov32_mr(c, X_R10, CFRAME_OFS_MULTRES, X_RAX);
    e_test32_rr(c, X_RDX, X_RDX);
    {
      uint32_t j_md = e_jcc_rel32(c, CC_E);
      uint32_t lp = (uint32_t)c->len;
      e_mov_rm(c, X_R11, X_RCX, 0);
      e_mov_mr(c, X_R9, 0, X_R11);
      e_add_ri(c, X_RCX, 8);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_RDX, 1);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
      e_patch_here(c, j_md);
    }
    e_ret(c);

    /* Stack growth fallback -> mjit_h_varg. */
    e_patch_here(c, j_varg_slow);
    e_push(c, R_KBASE);
    e_compute_pc_ptr(c, R_ARG6, X_RSI);
    e_mov32_rr(c, R_ARG5, X_RDI);
    e_shr32_ri(c, R_ARG5, 16);
    e_and32_ri(c, R_ARG5, 0xffu);			/* rc = numparams */
    e_mov32_rr(c, R_ARG4, X_RDI);
    e_shr32_ri(c, R_ARG4, 24);				/* rb = nres1 */
    e_mov32_rr(c, R_ARG3, X_RDI);
    e_shr32_ri(c, R_ARG3, 8);
    e_and32_ri(c, R_ARG3, 0xffu);			/* ra */
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_varg);
    e_stub_ret_reload(c);
  }

  /* STUB_GROWSTACK: edx = nargs1, edi = framesize (restores edx = nargs1 on return!) */
  e_align16(c);
  a->stubs[STUB_GROWSTACK] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_mov_ri32(c, X_RAX, 1);
  e_compute_pc_ptr(c, R_ARG5, X_RAX);	/* bc + 1 */
  e_mov32_rr(c, R_ARG4, X_RDI);		/* framesize */
  e_mov32_rr(c, R_ARG3, X_RDX);		/* nargs1 */
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_growstack);
  e_mov_rr(c, R_BASE, X_RAX);
  e_mov_rm(c, X_RDX, R_L, OFS_L_TOP);
  e_sub_rr(c, X_RDX, R_BASE);
  e_shr_ri(c, X_RDX, 3);
  e_add32_ri(c, X_RDX, 1);
  e_pop(c, R_KBASE);
  e_ret(c);

  /* -------------------------------------------------------------------- */
  /* STUB_LOOP_T2: edi = pc_idx | (orig_op<<16) | (interp_op<<24) (0-push)*/
  /*   Called ONLY on compiled BC_J* entry or inline hotcount borrow!     */
  /*   Checks sj_mjit_active, BRIDGE_ME/NOJIT, live opcode -> OSR or ret. */
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_osr1, j_osr_do, j_bridged, j_nojit, j_not_orig, j_is_interp;
    e_align16(c);
    a->stubs[STUB_LOOP_T2] = (uint32_t)(a->used + c->len);
    /* R9 = proto_bc(pt), RAX = pc_ptr = R9 + pc_idx*4, R8 = hot_slot */
    e_mov_rm(c, X_R9, R_BASE, -16);
    e_cleartp(c, X_R9);
    e_mov_rm(c, X_R9, X_R9, OFS_FN_PC);
    e_mov32_rr(c, X_RCX, X_RDI);
    e_and32_ri(c, X_RCX, 0xffffu);
    e_lea_sib(c, X_RAX, X_R9, X_RCX, 2, 0);	/* rax = pc_ptr */
    e_lea(c, X_R8, X_RAX, 4);
    e_shr32_ri(c, X_R8, 1);
    e_and32_ri(c, X_R8, HOTCOUNT_PCMASK);

    e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
    j_osr1 = e_jcc_rel32(c, CC_E);

    /* CRITICAL (18A-1): NEVER re-enter Tier-2 inside BRIDGE_ME or PROTO_NOJIT. */
    e_test8_mi(c, X_R9, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
    j_bridged = e_jcc_rel32(c, CC_NE);
    e_test8_mi(c, X_R9, OFS_PC2PT_FLAGS, (uint8_t)PROTO_NOJIT);
    j_nojit = e_jcc_rel32(c, CC_NE);

    e_movzx8_rm(c, X_RCX, X_RAX, 0);		/* ecx = live bc_op(*pc_ptr) */
    e_mov32_rr(c, X_RDX, X_RDI);
    e_shr32_ri(c, X_RDX, 16);
    e_and32_ri(c, X_RDX, 0xffu);		/* edx = orig_op */
    e_cmp32_rr(c, X_RCX, X_RDX);
    j_not_orig = e_jcc_rel32(c, CC_NE);

    /* orig_op (hotcount just borrowed!): set slot=0 so interpreter fires lj_trace_hot! */
    e_mov16_mi_sib(c, R_DISP, X_R8, 0, OFS_DISP_HOT, 0);
    j_osr_do = e_jmp_rel32(c);

    /* Non-orig: if blacklisted (interp_op), return without touching hotcount;
    ** else compiled Tier-2 (BC_JFORL/JLOOP/JITERL) -> OSR immediately (preserve hotcount)! */
    e_patch_here(c, j_not_orig);
    e_mov32_rr(c, X_RDX, X_RDI);
    e_shr32_ri(c, X_RDX, 24);			/* edx = interp_op */
    e_cmp32_rr(c, X_RCX, X_RDX);
    j_is_interp = e_jcc_rel32(c, CC_E);
    {
      uint32_t j_osr_j = e_jmp_rel32(c);
      /* Inactive MJIT: restore neutral hotcount (112) and OSR-exit cleanly. */
      e_patch_here(c, j_osr1);
      e_mov16_mi_sib(c, R_DISP, X_R8, 0, OFS_DISP_HOT, (uint16_t)(56u * HOTCOUNT_LOOP));
      e_patch_here(c, j_osr_do);
      e_patch_here(c, j_osr_j);
      /* RAX already holds exact pc_ptr! */
      e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
      e_jmp_reg(c, X_RCX);
    }

    /* BRIDGE_ME / PROTO_NOJIT: stay in MJIT and refill hotcount slot to 112. */
    e_patch_here(c, j_bridged);
    e_patch_here(c, j_nojit);
    e_mov16_mi_sib(c, R_DISP, X_R8, 0, OFS_DISP_HOT, (uint16_t)(56u * HOTCOUNT_LOOP));
    e_patch_here(c, j_is_interp);
    e_ret(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_TAILCALL_REC: zero-push fast-path sj_tailcall_record(L, BASE)!  */
  /*   Preserves X_R8 (callee MJIT entry) on fast path; slow path (realloc*/
  /*   or stale-entry prune) pushes R_KBASE, calls C helper, reloads X_R8.*/
  /* -------------------------------------------------------------------- */
  {
    uint32_t j_empty, j_slow1, j_slow2, j_push_new;
    e_align16(c);
    a->stubs[STUB_TAILCALL_REC] = (uint32_t)(a->used + c->len);
    e_lea(c, X_R11, R_BASE, -8);			/* r11 = base - 1 (new sj_tc_top) */
    e_mov_rr(c, X_RCX, X_R11);
    e_sub_rm(c, X_RCX, R_L, OFS_L_STACK);
    e_shr_ri(c, X_RCX, 3);				/* ecx = slot */
    e_mov32_rm(c, X_RDX, R_L, OFS_L_SJTC_LEN);
    e_test32_rr(c, X_RDX, X_RDX);
    j_empty = e_jcc_rel32(c, CC_E);
    e_mov_rm(c, X_R9, R_L, OFS_L_SJTC);
    e_mov32_rm_sib(c, X_RAX, X_R9, X_RDX, 3, -8);	/* eax = sj_tc[len-1].frame_slot */
    e_cmp32_rr(c, X_RAX, X_RCX);
    j_slow1 = e_jcc_rel32(c, CC_G);			/* stale entries > slot -> C prune */
    j_push_new = e_jcc_rel32(c, CC_L);			/* nested tailcall -> push */
    /* Same frame_slot: increment count in place (0 pushes, 0 C calls, X_R8 intact!). */
    e_add32_mi_sib(c, X_R9, X_RDX, 3, -4, 1);
    e_ret(c);

    e_patch_here(c, j_empty);
    e_patch_here(c, j_push_new);
    e_cmp32_rm(c, X_RDX, R_L, OFS_L_SJTC_CAP);
    j_slow2 = e_jcc_rel32(c, CC_AE);			/* need realloc -> C helper */
    e_mov_rm(c, X_R9, R_L, OFS_L_SJTC);
    e_mov32_mr_sib(c, X_R9, X_RDX, 3, 0, X_RCX);	/* sj_tc[len].frame_slot = slot */
    e_mov32_mi_sib(c, X_R9, X_RDX, 3, 4, 1u);		/* sj_tc[len].count = 1 */
    e_add32_ri(c, X_RDX, 1);
    e_mov32_mr(c, R_L, OFS_L_SJTC_LEN, X_RDX);
    e_mov_mr(c, R_L, OFS_L_SJTC_TOP, X_R11);
    e_ret(c);

    e_patch_here(c, j_slow1);
    e_patch_here(c, j_slow2);
    e_push(c, R_KBASE);
    e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)sj_tailcall_record);
    e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
    e_mov_rm(c, X_R8, R_BASE, -16);
    e_cleartp(c, X_R8);
    e_mov_rm(c, X_R8, X_R8, OFS_FN_PC);
    e_mov_rm(c, X_R8, X_R8, OFS_PC2PT_ENTRY);
    e_pop(c, R_KBASE);
    e_ret(c);
  }

  /* -------------------------------------------------------------------- */
  /* STUB_T2_PROMOTE: called from prologue when pt->sj_mjit_t2_cnt hits 0  */
  /* -------------------------------------------------------------------- */
  e_align16(c);
  a->stubs[STUB_T2_PROMOTE] = (uint32_t)(a->used + c->len);
  e_push(c, R_KBASE);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_promote_t2);
  e_stub_ret_osr(c);

  /* Tail jump, not a call. The method's saved KBASE is still on the
  ** stack. A rejected predicate must resume at CALLT with all slots intact. */
  e_align16(c);
  a->stubs[STUB_TAIL_PRED] = (uint32_t)(a->used + c->len);
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_call_c(c, (const void *)mjit_h_predicate);
  e_test_rr(c, X_RAX, X_RAX);
  {
    uint32_t ok = e_branch8(c, CC_E);
    e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
    e_jmp_reg(c, X_RCX);
    e_patch8_here(c, ok);
  }
  e_mov_ri32(c, X_RCX, 0);
  e_mov_ri32(c, X_RAX, 2);
  e_emit_return(c, 0);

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

/* ======================================================================== */
/* == Section 5: Compact Single-Pass Bytecode Compiler (Stub-Backed!)     == */
/* ======================================================================== */

static void m_add_fixup(MjitCtx *c, uint32_t patch_pos, uint32_t target_bc)
{
  if (c->nfixups >= c->capfixups) {
    uint32_t ncap = c->capfixups ? c->capfixups * 2u : 64u;
    MjitFixup *nf = (MjitFixup *)realloc(c->fixups, ncap * sizeof(MjitFixup));
    if (!nf) { c->oom = 1; return; }
    c->fixups = nf;
    c->capfixups = ncap;
  }
  c->fixups[c->nfixups].patch_pos = patch_pos;
  c->fixups[c->nfixups].target_bc = target_bc;
  c->nfixups++;
}

static void e_link_stub(MjitCtx *c, uint8_t stub_id, int tail)
{
  if (c->nsfixups >= c->capsfixups) {
    uint32_t ncap = c->capsfixups ? c->capsfixups * 2u : 64u;
    MjitStubFixup *nf = (MjitStubFixup *)realloc(c->sfixups, ncap * sizeof(MjitStubFixup));
    if (!nf) { c->oom = 1; return; }
    c->sfixups = nf;
    c->capsfixups = ncap;
  }
  m_u8(c, tail ? 0xe9 : 0xe8);	/* jmp/call rel32 */
  c->sfixups[c->nsfixups].patch_pos = (uint32_t)c->len;
  c->sfixups[c->nsfixups].stub_id = stub_id;
  c->nsfixups++;
  m_u32(c, 0);
}

static void e_call_stub(MjitCtx *c, uint8_t stub_id)
{
  e_link_stub(c, stub_id, 0);
}

static void e_jmp_bc(MjitCtx *c, uint32_t target_bc)
{
  uint32_t pos = e_jmp_rel32(c);
  m_add_fixup(c, pos, target_bc);
}

static void e_jcc_bc(MjitCtx *c, int cc, uint32_t target_bc)
{
  uint32_t pos = e_jcc_rel32(c, cc);
  m_add_fixup(c, pos, target_bc);
}

static void e_osr_exit(MjitCtx *c, uint32_t bc_idx)
{
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)(c->bc + bc_idx));
  e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)&lj_vm_mjit_osr_exit);
  e_jmp_reg(c, X_RCX);
}

static void m_add_h2c(MjitCtx *c, uint32_t patch_pos, uint32_t cold_off)
{
  if (c->nh2c >= c->caph2c) {
    uint32_t ncap = c->caph2c ? c->caph2c * 2u : 32u;
    MjitColdJmp *nf = (MjitColdJmp *)realloc(c->h2c_fixups, ncap * sizeof(MjitColdJmp));
    if (!nf) { c->oom = 1; return; }
    c->h2c_fixups = nf;
    c->caph2c = ncap;
  }
  c->h2c_fixups[c->nh2c].patch_pos = patch_pos;
  c->h2c_fixups[c->nh2c].target_off = cold_off;
  c->nh2c++;
}

static void m_add_c2h(MjitCtx *c, uint32_t patch_pos, uint32_t hot_off)
{
  if (c->nc2h >= c->capc2h) {
    uint32_t ncap = c->capc2h ? c->capc2h * 2u : 32u;
    MjitColdJmp *nf = (MjitColdJmp *)realloc(c->c2h_fixups, ncap * sizeof(MjitColdJmp));
    if (!nf) { c->oom = 1; return; }
    c->c2h_fixups = nf;
    c->capc2h = ncap;
  }
  c->c2h_fixups[c->nc2h].patch_pos = patch_pos;
  c->c2h_fixups[c->nc2h].target_off = hot_off;
  c->nc2h++;
}

/* Swap active emission buffers between hot stream and per-function cold tail. */
static void mjit_cold_swap(MjitCtx *c)
{
  uint8_t *tb = c->buf; size_t tl = c->len, tc = c->cap;
  MjitStubFixup *ts = c->sfixups; uint32_t tns = c->nsfixups, tcs = c->capsfixups;
  c->buf = c->cold_buf; c->len = c->cold_len; c->cap = c->cold_cap;
  c->sfixups = c->cold_sfixups; c->nsfixups = c->ncold_sfixups; c->capsfixups = c->capcold_sfixups;
  c->cold_buf = tb; c->cold_len = tl; c->cold_cap = tc;
  c->cold_sfixups = ts; c->ncold_sfixups = tns; c->capcold_sfixups = tcs;
}

#define mjit_cold_begin(c)	mjit_cold_swap(c)
#define mjit_cold_end(c)	mjit_cold_swap(c)

/* Inline opcode check + 2-instruction hotcount countdown for MJIT loops:
** - SJ_MJIT_F_BRIDGE_ME: single cmp8 on OFS_DISP_ACTIVE -> cold OSR (0 writes,
**   0 hotcount traffic, full starvejit.profile / SIGPROF visibility).
** - While orig_op: decrements hotcount inline (0 stub calls on 55/56 iters).
** - When compiled (BC_J*): enters STUB_LOOP_T2 on iteration 1 (immune to
**   hotcount collisions or 56-iter lockouts!).
** - When blacklisted (BC_I*): skips hotcount & stub completely when active
**   (0 writes!), falling into STUB_LOOP_T2 -> OSR if sj_mjit_active == 0. */
static void e_emit_loop_t2(MjitCtx *c, uint32_t pc_idx, BCOp orig_op, BCOp interp_op)
{
  uint32_t hot_slot, j_not_orig, j_borrow, j_not_interp, done_off, cold_not_orig, cold_osr;
  if ((c->pt->sj_mjit_flags & SJ_MJIT_F_BRIDGE_ME)) {
    uint32_t j_inact, cold_off;
    e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
    j_inact = e_jcc_rel32(c, CC_E);
    cold_off = (uint32_t)c->cold_len;
    m_add_h2c(c, j_inact, cold_off);
    mjit_cold_begin(c);
    e_osr_exit(c, pc_idx);
    mjit_cold_end(c);
    return;
  }
  hot_slot = (uint32_t)((((uintptr_t)(c->bc + pc_idx + 1u)) >> 1) & HOTCOUNT_PCMASK);
  e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)(c->bc + pc_idx));
  e_cmp8_mi(c, X_RAX, 0, (uint8_t)orig_op);
  j_not_orig = e_jcc_rel32(c, CC_NE);
  e_sub16_mi(c, R_DISP, OFS_DISP_HOT + (int32_t)hot_slot, (uint8_t)HOTCOUNT_LOOP);
  j_borrow = e_jcc_rel32(c, CC_B);
  done_off = (uint32_t)c->len;

  cold_not_orig = (uint32_t)c->cold_len;
  m_add_h2c(c, j_not_orig, cold_not_orig);
  mjit_cold_begin(c);
  e_cmp8_mi(c, X_RAX, 0, (uint8_t)interp_op);
  j_not_interp = e_jcc_rel32(c, CC_NE);
  e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
  m_add_c2h(c, e_jcc_rel32(c, CC_NE), done_off);
  e_patch_here(c, j_not_interp);
  cold_osr = (uint32_t)c->len;
  m_add_h2c(c, j_borrow, cold_osr);
  e_mov_ri32(c, X_RDI, pc_idx | ((uint32_t)orig_op << 16) | ((uint32_t)interp_op << 24));
  e_call_stub(c, STUB_LOOP_T2);
  m_add_c2h(c, e_jmp_rel32(c), done_off);
  mjit_cold_end(c);
}

static LJ_AINLINE void e_reload_base(MjitCtx *c)
{
  e_mov_rm(c, R_BASE, R_L, OFS_L_BASE);
}

#if LJ_HASFFI
static void e_call_equal_cd(MjitCtx *c, uint32_t pc, uint32_t target,
                            BCIns ins, const BCIns *bc)
{
  uint32_t j_fall, j_osr3, j_osr4;
  e_mov_rr(c, R_ARG1, R_L);
  e_mov_rr(c, R_ARG2, R_BASE);
  e_mov_ri32(c, R_ARG3, (uint32_t)ins);
  e_mov_ri64(c, R_ARG4, (uint64_t)(uintptr_t)(bc + pc + 1u));
  e_call_c(c, (const void *)mjit_h_equal_cd);
  e_reload_base(c);
  e_cmp32_ri(c, X_RAX, 1);
  e_jcc_bc(c, CC_E, target);
  j_fall = e_jcc_rel32(c, CC_B);
  e_cmp32_ri(c, X_RAX, 2);
  j_osr3 = e_jcc_rel32(c, CC_NE);
  e_osr_exit(c, pc);
  e_patch_here(c, j_osr3);
  e_cmp32_ri(c, X_RAX, 3);
  j_osr4 = e_jcc_rel32(c, CC_NE);
  e_osr_exit(c, pc + 2u);
  e_patch_here(c, j_osr4);
  e_osr_exit(c, target);
  e_patch_here(c, j_fall);
}
#endif

static LJ_AINLINE uint64_t m_tag_gc(const void *ptr, uint32_t tp)
{
  return (uint64_t)(uintptr_t)ptr | ((uint64_t)tp << 47);
}

static LJ_AINLINE uint64_t m_pri_bits(uint32_t d)
{
  return ~((uint64_t)d << 47);
}

static void e_emit_return(MjitCtx *c, int is_vararg)
{
  if (is_vararg) {
    e_mov_rm(c, X_R8, R_BASE, -8);
    e_sub_ri(c, X_R8, (int32_t)FRAME_VARG);
    e_sub_rr(c, R_BASE, X_R8);
    e_add_rr(c, X_RCX, X_R8);
  }
  e_cmp32_mi(c, R_L, OFS_L_SJTC_LEN, 0);
  {
    uint32_t j_no_tc = e_jcc_rel32(c, CC_E);
    e_push(c, X_RAX);
    e_push(c, X_RCX);
    e_mov_rr(c, R_ARG1, R_L);
    e_mov_rr(c, R_ARG2, R_BASE);
    e_call_c(c, (const void *)mjit_h_prune_tc);
    e_pop(c, X_RCX);
    e_pop(c, X_RAX);
    e_patch_here(c, j_no_tc);
  }
  e_pop(c, R_KBASE);
  e_ret(c);
}

/* Compact BC_CALL: direct native Tier-1 call fast path + 15B stub_call fallback! */
static void e_emit_call(MjitCtx *c, uint32_t pc_idx, uint32_t ra,
                        uint32_t nres1, uint32_t nargs1)
{
  int32_t frame_delta = (int32_t)((ra + 2u) * 8u);
  uint32_t j_s1, j_s2, j_s3, j_s4, j_s5, j_s6;

  /* Write genuine FRAME_LUA caller PC into [new_base - 8]. */
  e_mov_ri64(c, X_RDX, (uint64_t)(uintptr_t)(c->bc + pc_idx + 1u));
  e_mov_mr(c, R_BASE, (int32_t)((ra + 1u) * 8u), X_RDX);

  /* Check callee is fixed-arg Tier-1 Lua function, active, and NOT promoted to BC_JFUNCF! */
  if (c->rax_slot != (int)ra)
    e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
  j_s1 = e_check_tp_clear(c, X_RAX, X_R11, LJ_TFUNC);
  e_cmp8_mi(c, X_RAX, OFS_FN_FFID, FF_LUA);
  j_s2 = e_jcc_rel32(c, CC_NE);
  e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
  j_s3 = e_jcc_rel32(c, CC_E);
  e_mov_rm(c, X_RCX, X_RAX, OFS_FN_PC);
  /* CRITICAL: if callee was promoted to Tier-2 BC_JFUNCF, dispatch to Tier-2!
  ** EXCEPT if callee is flagged SJ_MJIT_F_BRIDGE_ME (recursive/polymorphic):
  ** keep recursive calls natively in Tier-1.5 instead of ping-ponging into Tier-2! */
  e_cmp8_mi(c, X_RCX, 0, (uint8_t)BC_JFUNCF);
  {
    uint32_t j_not_jf = e_jcc_rel32(c, CC_NE);
    e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
    j_s4 = e_jcc_rel32(c, CC_E);
    e_patch_here(c, j_not_jf);
  }
  e_test8_mi(c, X_RCX, OFS_PC2PT_FLAGS, (uint8_t)PROTO_VARARG);
  j_s5 = e_jcc_rel32(c, CC_NE);
  e_mov_rm(c, X_RAX, X_RCX, OFS_PC2PT_ENTRY);
  e_test_rr(c, X_RAX, X_RAX);
  j_s6 = e_jcc_rel32(c, CC_E);

  /* DIRECT NATIVE x86-64 CALL! Keep L->base synced for accurate profiler attribution. */
  e_add_ri(c, R_BASE, frame_delta);
  e_mov_mr(c, R_L, OFS_L_BASE, R_BASE);
  e_mov_ri32(c, X_RDX, nargs1);
  e_call_reg(c, X_RAX);

  /* CRITICAL (async SIGPROF safety): Restore L->base to caller_base BEFORE
  ** writing return values into [callee_base - 16] / [callee_base - 8] (which
  ** overwrites the callee's FRAME_LUA PC slot!). */
  e_lea(c, X_R9, R_BASE, -frame_delta);
  e_mov_mr(c, R_L, OFS_L_BASE, X_R9);

  if (nres1 == 1u) {
    e_sub_ri(c, R_BASE, frame_delta);
  } else if (nres1 == 2u) {
    uint32_t j_zero;
    e_mov_ri64(c, X_RDX, (uint64_t)-1);
    e_cmp32_ri(c, X_RAX, 1);
    j_zero = e_jcc_rel32(c, CC_BE);
    e_mov_rm_sib(c, X_RDX, R_BASE, X_RCX, 0, 0);
    e_patch_here(c, j_zero);
    e_sub_ri(c, R_BASE, frame_delta);
    e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RDX);
  } else if (nres1 > 2u) {
    uint32_t want = nres1 - 1u;
    uint32_t j_copy_done, j_fill_done;
    e_mov_rr(c, X_R8, R_BASE);
    e_add_rr(c, X_R8, X_RCX);
    e_lea(c, X_R9, R_BASE, -16);
    e_mov32_rr(c, X_RDX, X_RAX);
    e_sub32_ri(c, X_RDX, 1);
    e_cmp32_ri(c, X_RDX, (int32_t)want);
    {
      uint32_t j_le = e_jcc_rel32(c, CC_BE);
      e_mov_ri32(c, X_RDX, want);
      e_patch_here(c, j_le);
    }
    e_mov_ri32(c, X_R10, want);
    e_sub_rr(c, X_R10, X_RDX);
    e_test32_rr(c, X_RDX, X_RDX);
    j_copy_done = e_jcc_rel32(c, CC_E);
    {
      uint32_t lp = (uint32_t)c->len;
      e_mov_rm(c, X_R11, X_R8, 0);
      e_mov_mr(c, X_R9, 0, X_R11);
      e_add_ri(c, X_R8, 8);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_RDX, 1);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_patch_here(c, j_copy_done);
    e_test32_rr(c, X_R10, X_R10);
    j_fill_done = e_jcc_rel32(c, CC_E);
    {
      uint32_t lp = (uint32_t)c->len;
      e_mov64_mi32(c, X_R9, 0, -1);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_R10, 1);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_patch_here(c, j_fill_done);
    e_sub_ri(c, R_BASE, frame_delta);
  } else {
    uint32_t j_copy_done;
    e_mov_rm(c, X_R10, R_L, OFS_L_CFRAME);
    e_alu64_ri(c, 4, X_R10, (int32_t)CFRAME_RAWMASK);
    e_mov32_mr(c, X_R10, CFRAME_OFS_MULTRES, X_RAX);
    e_mov_rr(c, X_R8, R_BASE);
    e_add_rr(c, X_R8, X_RCX);
    e_lea(c, X_R9, R_BASE, -16);
    e_sub32_ri(c, X_RAX, 1);
    j_copy_done = e_jcc_rel32(c, CC_E);
    {
      uint32_t lp = (uint32_t)c->len;
      e_mov_rm(c, X_R11, X_R8, 0);
      e_mov_mr(c, X_R9, 0, X_R11);
      e_add_ri(c, X_R8, 8);
      e_add_ri(c, X_R9, 8);
      e_sub32_ri(c, X_RAX, 1);
      { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
    }
    e_patch_here(c, j_copy_done);
    e_sub_ri(c, R_BASE, frame_delta);
  }

  if (c->use_cold) {
    uint32_t j_inact, done_off, cold_inact, cold_slow;
    e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
    j_inact = e_jcc_rel32(c, CC_E);
    done_off = (uint32_t)c->len;

    cold_inact = (uint32_t)c->cold_len;
    m_add_h2c(c, j_inact, cold_inact);
    mjit_cold_begin(c);
    e_osr_exit(c, pc_idx + 1u);

    /* Compact slow path via STUB_CALL / STUB_CALL_IC outlined in cold tail! */
    cold_slow = (uint32_t)c->len;
    m_add_h2c(c, j_s1, cold_slow);
    m_add_h2c(c, j_s2, cold_slow);
    m_add_h2c(c, j_s3, cold_slow);
    m_add_h2c(c, j_s4, cold_slow);
    m_add_h2c(c, j_s5, cold_slow);
    m_add_h2c(c, j_s6, cold_slow);
    e_mov_ri32(c, X_RDI, ra | (nres1 << 8) | ((pc_idx + 1u) << 16));
    e_mov_ri32(c, X_RSI, nargs1);
    if (c->call_ics && nres1 >= 1u && nres1 <= 4u && nargs1 >= 2u) {
      e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)&c->call_ics[c->call_ic_next++]);
      e_call_stub(c, STUB_CALL_IC);
    } else {
      e_call_stub(c, STUB_CALL);
    }
    m_add_c2h(c, e_jmp_rel32(c), done_off);
    mjit_cold_end(c);
  } else {
    uint32_t j_done;
    e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
    {
      uint32_t j_act = e_jcc_rel32(c, CC_NE);
      e_osr_exit(c, pc_idx + 1u);
      e_patch_here(c, j_act);
    }
    j_done = e_jmp_rel32(c);
    e_patch_here(c, j_s1);
    e_patch_here(c, j_s2);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_patch_here(c, j_s6);
    e_mov_ri32(c, X_RDI, ra | (nres1 << 8) | ((pc_idx + 1u) << 16));
    e_mov_ri32(c, X_RSI, nargs1);
    if (c->call_ics && nres1 >= 1u && nres1 <= 4u && nargs1 >= 2u) {
      e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)&c->call_ics[c->call_ic_next++]);
      e_call_stub(c, STUB_CALL_IC);
    } else {
      e_call_stub(c, STUB_CALL);
    }
    e_patch_here(c, j_done);
  }
}

static void e_emit_callt(MjitCtx *c, uint32_t pc_idx, uint32_t ra, uint32_t nargs1)
{
  uint32_t j_s1, j_s2, j_s3, j_s4, j_s5, j_s6, j_s7;

  if (c->pt->flags & PROTO_VARARG) {
    e_osr_exit(c, pc_idx);
    return;
  }

  if (c->rax_slot != (int)ra)
    e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
  e_mov_rr(c, X_R9, X_RAX);
  j_s1 = e_check_tp_clear(c, X_RAX, X_R11, LJ_TFUNC);
  e_cmp8_mi(c, X_RAX, OFS_FN_FFID, FF_LUA);
  j_s2 = e_jcc_rel32(c, CC_NE);
  e_cmp8_mi(c, R_DISP, OFS_DISP_ACTIVE, 0);
  j_s3 = e_jcc_rel32(c, CC_E);
  e_mov_rm(c, X_RCX, X_RAX, OFS_FN_PC);
  e_cmp8_mi(c, X_RCX, 0, (uint8_t)BC_JFUNCF);
  {
    uint32_t j_not_jf = e_jcc_rel32(c, CC_NE);
    e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
    j_s4 = e_jcc_rel32(c, CC_E);
    e_patch_here(c, j_not_jf);
  }
  e_test8_mi(c, X_RCX, OFS_PC2PT_FLAGS, (uint8_t)PROTO_VARARG);
  j_s5 = e_jcc_rel32(c, CC_NE);
  e_mov_rm(c, X_R8, X_RCX, OFS_PC2PT_ENTRY);
  e_test_rr(c, X_R8, X_R8);
  j_s6 = e_jcc_rel32(c, CC_E);
  /* Lua 5.1 tail-call depth parity: OSR-exit to BC_CALLT_Z when deep stack is
  ** at budget <= 0 so sj_check_tailcall_depth enforces exact depth before collapse. */
  e_test32_mi(c, R_L, OFS_L_STACKSIZE, -32768);
  {
    uint32_t j_shallow = e_branch8(c, CC_E);
    e_cmp32_mi(c, R_L, OFS_L_CALL_BUDGET, 0);
    j_s7 = e_jcc_rel32(c, CC_LE);
    e_patch8_here(c, j_shallow);
  }

  e_mov_rm(c, X_RAX, R_L, OFS_L_OPENUV);
  e_test_rr(c, X_RAX, X_RAX);
  {
    uint32_t j_no_uv1 = e_jcc_rel32(c, CC_E);
    e_cmp_rm(c, R_BASE, X_RAX, OFS_UV_V);
    {
      uint32_t j_no_uv2 = e_jcc_rel32(c, CC_A);
      e_mov_rr(c, X_RDX, R_BASE);
      e_call_stub(c, STUB_CLOSEUV);
      e_mov_rm(c, X_R9, R_BASE, (int32_t)(ra * 8u));
      /* Restore callee MJIT entry in X_R8 after STUB_CLOSEUV clobbered volatile regs. */
      e_mov_rr(c, X_R8, X_R9);
      e_cleartp(c, X_R8);
      e_mov_rm(c, X_R8, X_R8, OFS_FN_PC);
      e_mov_rm(c, X_R8, X_R8, OFS_PC2PT_ENTRY);
      e_patch_here(c, j_no_uv2);
    }
    e_patch_here(c, j_no_uv1);
  }

  e_mov_mr(c, R_BASE, -16, X_R9);
  {
    uint32_t nargs = nargs1 > 0 ? nargs1 - 1u : 0u;
    uint32_t i;
    for (i = 0; i < nargs; i++) {
      e_mov_rm(c, X_RAX, R_BASE, (int32_t)((ra + 2u + i) * 8u));
      e_mov_mr(c, R_BASE, (int32_t)(i * 8u), X_RAX);
    }
  }

  /* Fast zero-push tail-call record (preserves X_R8 on fast path!). */
  e_call_stub(c, STUB_TAILCALL_REC);

  e_pop(c, R_KBASE);
  e_mov_ri32(c, X_RDX, nargs1);
  e_jmp_reg(c, X_R8);

  if (c->use_cold) {
    uint32_t cold_s2, cold_osr;
    cold_s2 = (uint32_t)c->cold_len;
    m_add_h2c(c, j_s2, cold_s2);
    mjit_cold_begin(c);
    /* A C callee returns to the next instruction before exiting this
    ** method. Only fold an exact single-result forwarding continuation. */
    if (nargs1 == 2 && G(c->L)->sj_direct_count &&
        pc_idx + 1u < c->sizebc &&
        c->bc[pc_idx+1] == BCINS_AD(BC_RETM, ra, 0)) {
      e_mov_ri64(c, X_RDX, (uint64_t)(uintptr_t)(c->bc + pc_idx));
      e_link_stub(c, STUB_TAIL_PRED, 1);
    }
    cold_osr = (uint32_t)c->len;
    m_add_h2c(c, j_s1, cold_osr);
    m_add_h2c(c, j_s3, cold_osr);
    m_add_h2c(c, j_s4, cold_osr);
    m_add_h2c(c, j_s5, cold_osr);
    m_add_h2c(c, j_s6, cold_osr);
    m_add_h2c(c, j_s7, cold_osr);
    e_osr_exit(c, pc_idx);
    mjit_cold_end(c);
  } else {
    e_patch_here(c, j_s2);
    /* A C callee returns to the next instruction before exiting this
    ** method. Only fold an exact single-result forwarding continuation. */
    if (nargs1 == 2 && G(c->L)->sj_direct_count &&
        pc_idx + 1u < c->sizebc &&
        c->bc[pc_idx+1] == BCINS_AD(BC_RETM, ra, 0)) {
      e_mov_ri64(c, X_RDX, (uint64_t)(uintptr_t)(c->bc + pc_idx));
      e_link_stub(c, STUB_TAIL_PRED, 1);
    }
    e_patch_here(c, j_s1);
    e_patch_here(c, j_s3);
    e_patch_here(c, j_s4);
    e_patch_here(c, j_s5);
    e_patch_here(c, j_s6);
    e_patch_here(c, j_s7);
    e_osr_exit(c, pc_idx);
  }
}

static BCIns mjit_orig_loop_ins(global_State *g, BCIns ins)
{
#if LJ_HASJIT
  BCOp op = bc_op(ins);
  if (op == BC_JFORL || op == BC_JITERL || op == BC_JLOOP) {
    jit_State *J = G2J(g);
    TraceNo tr = (TraceNo)bc_d(ins);
    if (tr > 0 && tr < J->sizetrace && traceref(J, tr) != NULL)
      return traceref(J, tr)->startins;
  }
#else
  UNUSED(g);
#endif
  return ins;
}

static int mjit_compile_proto(MjitCtx *c)
{
  global_State *g = G(c->L);
  GCproto *pt = c->pt;
  const BCIns *bc = c->bc;
  uint32_t sizebc = c->sizebc;
  uint32_t pc;
  int is_vararg = (pt->flags & PROTO_VARARG) != 0;

  for (pc = 1; pc < sizebc; pc++) {
    BCIns ins = bc[pc];
    BCOp op = bc_op(ins);
    switch (op) {
    case BC_JMP: case BC_UCLO:
    case BC_FORI: case BC_JFORI:
    case BC_FORL: case BC_IFORL: case BC_JFORL:
    case BC_ITERL: case BC_IITERL: case BC_JITERL:
    case BC_ISNEXT: {
      BCIns oins = mjit_orig_loop_ins(g, ins);
      int32_t tgt = (int32_t)pc + 1 + (int32_t)bc_j(oins);
      if (tgt >= 1 && (uint32_t)tgt < sizebc)
        c->is_target[tgt] = 1;
      break;
    }
    default:
      break;
    }
  }

  /* ---- Function Prologue (fixed CFA = rsp + 16!) ---- */
  c->bc_off[0] = 0;
  e_push(c, R_KBASE);
  e_mov_ri64(c, R_KBASE, (uint64_t)(uintptr_t)mref(pt->k, void));

  /* Call-frame budget (zero-write, 1-taken-branch when stacksize < 32768) + stack check! */
  {
    uint32_t j_grow, j_ok1, j_ok2;
    e_lea(c, X_R8, R_BASE, (int32_t)((uint32_t)pt->framesize * 8u));
    e_cmp_rm(c, X_R8, R_L, OFS_L_MAXSTACK);
    j_grow = e_branch8(c, CC_A);
    e_test32_mi(c, R_L, OFS_L_STACKSIZE, -32768);
    j_ok1 = e_branch8(c, CC_E);
    e_sub32_mi(c, R_L, OFS_L_CALL_BUDGET, 1);
    j_ok2 = e_branch8(c, CC_NS);
    e_patch8_here(c, j_grow);
    e_mov_ri32(c, X_RDI, (uint32_t)pt->framesize);
    e_call_stub(c, STUB_GROWSTACK);
    e_patch8_here(c, j_ok1);
    e_patch8_here(c, j_ok2);
  }

  /* Fill missing fixed parameters with LJ_TNIL if edx <= numparams. */
  if (!is_vararg && pt->numparams > 0) {
    uint32_t j_enough;
    e_cmp32_ri(c, X_RDX, (int32_t)pt->numparams);
    j_enough = e_branch8(c, CC_A);
    {
      uint32_t lp = (uint32_t)c->len;
      e_mov_ri64(c, X_RAX, (uint64_t)-1);
      e_mov_mr_sib(c, R_BASE, X_RDX, 3, -8, X_RAX);
      e_add32_ri(c, X_RDX, 1);
      e_cmp32_ri(c, X_RDX, (int32_t)pt->numparams);
      { uint32_t j = e_jcc_rel32(c, CC_BE); e_patch_rel32(c, j, lp); }
    }
    e_patch8_here(c, j_enough);
  }

  /* 3-Tier Adaptive Promotion countdown (fixed-arg non-poly functions -> Tier-2!). */
  if (!is_vararg && g->sj_mjit_t2_hotfunc > 0 &&
      !(pt->flags & PROTO_NOJIT) &&
      !(pt->sj_mjit_flags & SJ_MJIT_F_NO_T2_FUNC) &&
      ((pt->flags & 0xe0u) < PROTO_CLC_POLY)) {
    uint32_t j_skip1, j_skip2;
    e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)&pt->sj_mjit_t2_cnt);
    e_cmp16_mi(c, X_RAX, 0, 0);
    j_skip1 = e_branch8(c, CC_E);
    e_sub16_mi(c, X_RAX, 0, 1);
    j_skip2 = e_branch8(c, CC_NE);
    e_call_stub(c, STUB_T2_PROMOTE);
    e_patch8_here(c, j_skip1);
    e_patch8_here(c, j_skip2);
  }

  /* ---- Main Single-Pass Bytecode Translation Loop ---- */
  c->rax_slot = -1;
  for (pc = 1; pc < sizebc; pc++) {
    BCIns ins = bc[pc];
    BCOp op = bc_op(ins);
    uint32_t ra, rb, rc, rd;
    int next_rax = -1;

    if (c->oom) return 0;
    c->bc_off[pc] = (int32_t)c->len;
    if (c->is_target[pc]) c->rax_slot = -1;

    /* Unwrap BC_JLOOP to its original T->startins (BC_LOOP, BC_ITERN, or BC_RET*):
    ** Tier-2 patches BC_ITERN and down-recursive BC_RET* to BC_JLOOP! */
    if (LJ_UNLIKELY(op == BC_JLOOP)) {
      ins = mjit_orig_loop_ins(g, ins);
      op = bc_op(ins);
      if (LJ_UNLIKELY(op == BC_JLOOP)) {
        e_osr_exit(c, pc);
        c->rax_slot = -1;
        continue;
      }
    }
    ra = bc_a(ins);
    rb = bc_b(ins);
    rc = bc_c(ins);
    rd = bc_d(ins);

    switch (op) {

    /* -- Moves & Constants ---------------------------------------------- */
    case BC_MOV:
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;

    case BC_KSHORT: {
      union { double d; uint64_t u; } v;
      v.d = (double)(int16_t)rd;
      e_mov_ri64(c, X_RAX, v.u);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    case BC_KNUM:
      e_mov_rm(c, X_RAX, R_KBASE, (int32_t)(rd * 8u));
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;

    case BC_KSTR: {
      GCobj *o = proto_kgc(pt, ~(ptrdiff_t)rd);
      e_mov_ri64(c, X_RAX, m_tag_gc(o, LJ_TSTR));
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    case BC_KPRI:
      if (rd == 0) {
        e_mov64_mi32(c, R_BASE, (int32_t)(ra * 8u), -1);
      } else {
        e_mov_ri64(c, X_RAX, m_pri_bits(rd));
        e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
        next_rax = (int)ra;
      }
      break;

    case BC_KNIL: {
      uint32_t s;
      if (rd - ra <= 6u) {
        for (s = ra; s <= rd; s++)
          e_mov64_mi32(c, R_BASE, (int32_t)(s * 8u), -1);
      } else {
        e_lea(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_mov_ri32(c, X_RDX, rd - ra + 1u);
        {
          uint32_t lp = (uint32_t)c->len;
          e_mov64_mi32(c, X_RCX, 0, -1);
          e_add_ri(c, X_RCX, 8);
          e_sub32_ri(c, X_RDX, 1);
          { uint32_t j = e_jcc_rel32(c, CC_NE); e_patch_rel32(c, j, lp); }
        }
      }
      break;
    }

    case BC_KEXT0: case BC_KEXT1: case BC_KEXT2: case BC_KEXT3:
    case BC_KEXT4: case BC_KEXT5: case BC_KEXT6: case BC_KEXT7: {
      uint32_t kidx = ((uint32_t)(op - BC_KEXT0) << 16) + rd;
      e_mov_ri64(c, X_RAX, pt->kext[kidx].u64);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    case BC_KCDATA: {
      GCobj *o = proto_kgc(pt, ~(ptrdiff_t)rd);
      e_mov_ri64(c, X_RAX, m_tag_gc(o, LJ_TCDATA));
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    /* -- Unary Ops ------------------------------------------------------ */
    case BC_NOT: {
      uint32_t j_truthy, j_end;
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_sar_ri(c, X_RAX, 47);
      e_cmp32_ri(c, X_RAX, (int32_t)LJ_TISTRUECOND);
      j_truthy = e_jcc_rel32(c, CC_B);
      e_mov_ri64(c, X_RAX, m_pri_bits(2));
      j_end = e_jmp_rel32(c);
      e_patch_here(c, j_truthy);
      e_mov_ri64(c, X_RAX, m_pri_bits(1));
      e_patch_here(c, j_end);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;
    }

    case BC_UNM: {
      uint32_t j_slow;
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      j_slow = e_check_num_reg(c, X_RAX, X_RCX);
      e_mov_ri64(c, X_RDX, U64x(80000000, 00000000));
      e_xor_rr(c, X_RAX, X_RDX);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      if (c->use_cold) {
        uint32_t done_off = (uint32_t)c->len, cold_off = (uint32_t)c->cold_len;
        m_add_h2c(c, j_slow, cold_off);
        mjit_cold_begin(c);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        m_add_c2h(c, e_jmp_rel32(c), done_off);
        mjit_cold_end(c);
      } else {
        uint32_t j_done = e_jmp_rel32(c);
        e_patch_here(c, j_slow);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        e_patch_here(c, j_done);
      }
      break;
    }

    case BC_LEN: {
      uint32_t j_nostr, j_notab, j_done1, j_done2;
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_mov_rr(c, X_RCX, X_RAX);
      e_cleartp(c, X_RAX);
      e_sar_ri(c, X_RCX, 47);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TSTR);
      j_nostr = e_jcc_rel32(c, CC_NE);
      e_mov32_rm(c, X_RAX, X_RAX, OFS_STR_LEN);
      e_cvtsi2sd32_xr(c, 0, X_RAX);
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      j_done1 = e_jmp_rel32(c);

      e_patch_here(c, j_nostr);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TTAB);
      j_notab = e_jcc_rel32(c, CC_NE);
      e_mov_rr(c, R_ARG1, X_RAX);
      e_call_c(c, (const void *)lj_tab_len);
      e_cvtsi2sd32_xr(c, 0, X_RAX);
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      j_done2 = e_jmp_rel32(c);

      e_patch_here(c, j_notab);
      e_mov_ri32(c, X_RDI, ra | (rd << 8) | ((pc + 1u) << 16));
      e_call_stub(c, STUB_LEN_SLOW);
      e_patch_here(c, j_done1);
      e_patch_here(c, j_done2);
      break;
    }

    /* -- Binary Arithmetic Ops (straight-line FP; cold-tail outlined on looping protos) */
    case BC_ADDVN: case BC_SUBVN: case BC_MULVN: case BC_DIVVN: {
      static const uint8_t sd_ops[4] = { 0x58, 0x5c, 0x59, 0x5e };
      uint32_t j_slow = e_check_num_slot(c, rb, X_RAX);
      e_movsd_xm(c, 0, R_BASE, (int32_t)(rb * 8u));
      e_sd_op_xm(c, sd_ops[op - BC_ADDVN], 0, R_KBASE, (int32_t)(rc * 8u));
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      if (c->use_cold) {
        uint32_t done_off = (uint32_t)c->len, cold_off = (uint32_t)c->cold_len;
        m_add_h2c(c, j_slow, cold_off);
        mjit_cold_begin(c);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        m_add_c2h(c, e_jmp_rel32(c), done_off);
        mjit_cold_end(c);
      } else {
        uint32_t j_done = e_jmp_rel32(c);
        e_patch_here(c, j_slow);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        e_patch_here(c, j_done);
      }
      break;
    }

    case BC_ADDNV: case BC_SUBNV: case BC_MULNV: case BC_DIVNV: {
      static const uint8_t sd_ops[4] = { 0x58, 0x5c, 0x59, 0x5e };
      uint32_t j_slow = e_check_num_slot(c, rb, X_RAX);
      e_movsd_xm(c, 0, R_KBASE, (int32_t)(rc * 8u));
      e_sd_op_xm(c, sd_ops[op - BC_ADDNV], 0, R_BASE, (int32_t)(rb * 8u));
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      if (c->use_cold) {
        uint32_t done_off = (uint32_t)c->len, cold_off = (uint32_t)c->cold_len;
        m_add_h2c(c, j_slow, cold_off);
        mjit_cold_begin(c);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        m_add_c2h(c, e_jmp_rel32(c), done_off);
        mjit_cold_end(c);
      } else {
        uint32_t j_done = e_jmp_rel32(c);
        e_patch_here(c, j_slow);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        e_patch_here(c, j_done);
      }
      break;
    }

    case BC_ADDVV: case BC_SUBVV: case BC_MULVV: case BC_DIVVV: {
      static const uint8_t sd_ops[4] = { 0x58, 0x5c, 0x59, 0x5e };
      uint32_t j_s1 = e_check_num_slot(c, rb, X_RAX);
      uint32_t j_s2 = e_check_num_slot(c, rc, X_RAX);
      e_movsd_xm(c, 0, R_BASE, (int32_t)(rb * 8u));
      e_sd_op_xm(c, sd_ops[op - BC_ADDVV], 0, R_BASE, (int32_t)(rc * 8u));
      e_movsd_mx(c, R_BASE, (int32_t)(ra * 8u), 0);
      if (c->use_cold) {
        uint32_t done_off = (uint32_t)c->len, cold_off = (uint32_t)c->cold_len;
        m_add_h2c(c, j_s1, cold_off);
        m_add_h2c(c, j_s2, cold_off);
        mjit_cold_begin(c);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        m_add_c2h(c, e_jmp_rel32(c), done_off);
        mjit_cold_end(c);
      } else {
        uint32_t j_done = e_jmp_rel32(c);
        e_patch_here(c, j_s1);
        e_patch_here(c, j_s2);
        e_mov_ri32(c, X_RDI, ins);
        e_mov_ri32(c, X_RSI, pc + 1u);
        e_call_stub(c, STUB_ARITH);
        e_patch_here(c, j_done);
      }
      break;
    }

    case BC_MODVN: case BC_MODNV: case BC_MODVV: case BC_POW:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_ARITH);
      break;

    case BC_CAT:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_CAT);
      break;

    case BC_BNOT: case BC_BAND: case BC_BOR: case BC_BXOR:
    case BC_BSHL: case BC_BSHR: case BC_BSAR:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_BITOP);
      break;

    /* -- Comparisons & Branches (fused with following JMP) -------------- */
    case BC_IST: case BC_ISF: case BC_ISTC: case BC_ISFC: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      int want_true = (op == BC_IST || op == BC_ISTC);
      int do_copy = (op == BC_ISTC || op == BC_ISFC);
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_mov_rr(c, X_RCX, X_RAX);
      e_sar_ri(c, X_RCX, 47);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TISTRUECOND);
      if (!do_copy) {
        e_jcc_bc(c, want_true ? CC_B : CC_AE, target);
        next_rax = (int)rd;
      } else {
        uint32_t j_skip = e_jcc_rel32(c, want_true ? CC_AE : CC_B);
        e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
        e_jmp_bc(c, target);
        e_patch_here(c, j_skip);
        next_rax = (int)rd;
      }
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISEQP: case BC_ISNEP: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      int rax_hit = (rd == 0 && c->rax_slot == (int)ra);
      if (rd == 0) {
        if (rax_hit) e_cmp_ri(c, X_RAX, -1);
        else e_cmp64_mi32(c, R_BASE, (int32_t)(ra * 8u), -1);
      } else {
        e_mov_ri64(c, X_RAX, m_pri_bits(rd));
        e_cmp_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
      }
#if LJ_HASFFI
      if (op == BC_ISEQP) {
        uint32_t j_done;
        e_jcc_bc(c, CC_E, target);
        if (rax_hit) e_mov_rr(c, X_RCX, X_RAX);
        else e_mov_rm(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_sar_ri(c, X_RCX, 47);
        e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
        j_done = e_jcc_rel32(c, CC_NE);
        e_call_equal_cd(c, pc, target, ins, bc);
        e_patch_here(c, j_done);
      } else {
        uint32_t j_done = e_jcc_rel32(c, CC_E);
        if (rax_hit) e_mov_rr(c, X_RCX, X_RAX);
        else e_mov_rm(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_sar_ri(c, X_RCX, 47);
        e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
        e_jcc_bc(c, CC_NE, target);
        e_call_equal_cd(c, pc, target, ins, bc);
        e_patch_here(c, j_done);
      }
#else
      e_jcc_bc(c, (op == BC_ISEQP) ? CC_E : CC_NE, target);
#endif
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISEQS: case BC_ISNES: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      GCobj *o = proto_kgc(pt, ~(ptrdiff_t)rd);
      e_mov_ri64(c, X_RAX, m_tag_gc(o, LJ_TSTR));
      e_cmp_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
#if LJ_HASFFI
      if (op == BC_ISEQS) {
        uint32_t j_done;
        e_jcc_bc(c, CC_E, target);
        e_mov_rm(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_sar_ri(c, X_RCX, 47);
        e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
        j_done = e_jcc_rel32(c, CC_NE);
        e_call_equal_cd(c, pc, target, ins, bc);
        e_patch_here(c, j_done);
      } else {
        uint32_t j_done = e_jcc_rel32(c, CC_E);
        e_mov_rm(c, X_RCX, R_BASE, (int32_t)(ra * 8u));
        e_sar_ri(c, X_RCX, 47);
        e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
        e_jcc_bc(c, CC_NE, target);
        e_call_equal_cd(c, pc, target, ins, bc);
        e_patch_here(c, j_done);
      }
#else
      e_jcc_bc(c, (op == BC_ISEQS) ? CC_E : CC_NE, target);
#endif
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISEQN: case BC_ISNEN: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      int is_ne = (op == BC_ISNEN);
      uint32_t j_notnum = e_check_num_slot(c, ra, X_RAX);
      e_movsd_xm(c, 0, R_BASE, (int32_t)(ra * 8u));
      e_ucomisd_xm(c, 0, R_KBASE, (int32_t)(rd * 8u));
      if (!is_ne) {
        uint32_t j_nan = e_jcc_rel32(c, CC_P);
        e_jcc_bc(c, CC_E, target);
        e_patch_here(c, j_nan);
#if LJ_HASFFI
        {
          uint32_t j_done = e_jmp_rel32(c);
          uint32_t j_nocd;
          e_patch_here(c, j_notnum);
          e_cmp32_ri(c, X_RAX, (int32_t)LJ_TCDATA);
          j_nocd = e_jcc_rel32(c, CC_NE);
          e_call_equal_cd(c, pc, target, ins, bc);
          e_patch_here(c, j_nocd);
          e_patch_here(c, j_done);
        }
#else
        e_patch_here(c, j_notnum);
#endif
      } else {
        e_jcc_bc(c, CC_P, target);
        e_jcc_bc(c, CC_NE, target);
        {
          uint32_t j_eq = e_jmp_rel32(c);
          e_patch_here(c, j_notnum);
#if LJ_HASFFI
          e_cmp32_ri(c, X_RAX, (int32_t)LJ_TCDATA);
          e_jcc_bc(c, CC_NE, target);
          e_call_equal_cd(c, pc, target, ins, bc);
#else
          e_jmp_bc(c, target);
#endif
          e_patch_here(c, j_eq);
        }
      }
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISEQV: case BC_ISNEV: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      int is_ne = (op == BC_ISNEV);
      uint32_t j_n1, j_n2, j_same, j_diff_tp, j_tab_ok, j_nomm, j_done;
#if LJ_HASFFI
      uint32_t j_cd1, j_cd2;
#endif

      e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, R_BASE, (int32_t)(rd * 8u));
      j_n1 = e_check_num_reg(c, X_RAX, X_RCX);
      j_n2 = e_check_num_reg(c, X_RDX, X_R8);
      e_movsd_xm(c, 0, R_BASE, (int32_t)(ra * 8u));
      e_ucomisd_xm(c, 0, R_BASE, (int32_t)(rd * 8u));
      if (!is_ne) {
        uint32_t j_nan = e_jcc_rel32(c, CC_P);
        e_jcc_bc(c, CC_E, target);
        e_patch_here(c, j_nan);
      } else {
        e_jcc_bc(c, CC_P, target);
        e_jcc_bc(c, CC_NE, target);
      }
      j_done = e_jmp_rel32(c);

      e_patch_here(c, j_n1);
      e_patch_here(c, j_n2);
      e_mov_rr(c, X_RCX, X_RAX);
      e_sar_ri(c, X_RCX, 47);
      e_mov_rr(c, X_R8, X_RDX);
      e_sar_ri(c, X_R8, 47);
#if LJ_HASFFI
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TCDATA);
      j_cd1 = e_jcc_rel32(c, CC_E);
      e_cmp32_ri(c, X_R8, (int32_t)LJ_TCDATA);
      j_cd2 = e_jcc_rel32(c, CC_E);
#endif
      e_cmp_rr(c, X_RAX, X_RDX);
      j_same = e_jcc_rel32(c, CC_E);

      e_cmp32_rr(c, X_RCX, X_R8);
      j_diff_tp = e_jcc_rel32(c, CC_NE);

      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TTAB);
      j_tab_ok = e_jcc_rel32(c, CC_E);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TUDATA);
      j_nomm = e_jcc_rel32(c, CC_NE);

      e_patch_here(c, j_tab_ok);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri32(c, R_ARG4, rd);
      e_mov_ri32(c, R_ARG5, (uint32_t)is_ne);
      e_mov_ri64(c, R_ARG6, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_equal);
      e_reload_base(c);
      e_cmp32_ri(c, X_RAX, 1);
      e_jcc_bc(c, CC_E, target);
      {
        uint32_t j_fall = e_jcc_rel32(c, CC_B);
        uint32_t j_osr3, j_osr4;
        e_cmp32_ri(c, X_RAX, 2);
        j_osr3 = e_jcc_rel32(c, CC_NE);
        e_osr_exit(c, pc);
        e_patch_here(c, j_osr3);
        e_cmp32_ri(c, X_RAX, 3);
        j_osr4 = e_jcc_rel32(c, CC_NE);
        e_osr_exit(c, pc + 2u);
        e_patch_here(c, j_osr4);
        e_osr_exit(c, target);
        e_patch_here(c, j_fall);
      }
      {
        uint32_t j_end2 = e_jmp_rel32(c);
        e_patch_here(c, j_same);
        if (!is_ne) e_jmp_bc(c, target);
        {
          uint32_t j_end3 = e_jmp_rel32(c);
          e_patch_here(c, j_diff_tp);
          e_patch_here(c, j_nomm);
          if (is_ne) e_jmp_bc(c, target);
          e_patch_here(c, j_end3);
        }
#if LJ_HASFFI
        {
          uint32_t j_end4 = e_jmp_rel32(c);
          e_patch_here(c, j_cd1);
          e_patch_here(c, j_cd2);
          e_call_equal_cd(c, pc, target, ins, bc);
          e_patch_here(c, j_end4);
        }
#endif
        e_patch_here(c, j_end2);
      }
      e_patch_here(c, j_done);
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISLT: case BC_ISGE: case BC_ISLE: case BC_ISGT: {
      BCIns jins = bc[pc + 1u];
      uint32_t target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(jins));
      uint32_t j_s1 = e_check_num_slot(c, ra, X_RAX);
      uint32_t j_s2 = e_check_num_slot(c, rd, X_RAX);
      uint32_t j_done;
      static const int cc_map[4] = { CC_A, CC_BE, CC_AE, CC_B };
      e_movsd_xm(c, 0, R_BASE, (int32_t)(ra * 8u));
      e_movsd_xm(c, 1, R_BASE, (int32_t)(rd * 8u));
      e_ucomisd_xx(c, 1, 0);
      e_jcc_bc(c, cc_map[op - BC_ISLT], target);
      j_done = e_jmp_rel32(c);

      e_patch_here(c, j_s1);
      e_patch_here(c, j_s2);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri32(c, R_ARG4, rd);
      e_mov_ri32(c, R_ARG5, (uint32_t)op);
      e_mov_ri64(c, R_ARG6, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_comp);
      e_reload_base(c);
      e_cmp32_ri(c, X_RAX, 1);
      e_jcc_bc(c, CC_E, target);
      {
        uint32_t j_fall = e_jcc_rel32(c, CC_B);
        uint32_t j_osr3, j_osr4;
        e_cmp32_ri(c, X_RAX, 2);
        j_osr3 = e_jcc_rel32(c, CC_NE);
        e_osr_exit(c, pc);
        e_patch_here(c, j_osr3);
        e_cmp32_ri(c, X_RAX, 3);
        j_osr4 = e_jcc_rel32(c, CC_NE);
        e_osr_exit(c, pc + 2u);
        e_patch_here(c, j_osr4);
        e_osr_exit(c, target);
        e_patch_here(c, j_fall);
      }
      e_patch_here(c, j_done);
      if (pc + 1u < sizebc && !c->is_target[pc + 1u]) {
        c->bc_off[pc + 1u] = (int32_t)c->len;
        pc++;
      } else if (pc + 1u < sizebc) {
        e_jmp_bc(c, pc + 2u);
      }
      break;
    }

    case BC_ISTYPE: {
      uint32_t j_ok;
      if (c->rax_slot != (int)ra)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
      e_sar_ri(c, X_RAX, 47);
      e_add32_ri(c, X_RAX, (int32_t)rd);
      j_ok = e_jcc_rel32(c, CC_E);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri32(c, R_ARG4, rd);
      e_mov_ri64(c, R_ARG5, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_istype);
      e_reload_base(c);
      e_patch_here(c, j_ok);
      break;
    }

    case BC_ISNUM: {
      uint32_t j_ok;
      if (c->rax_slot != (int)ra)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
      e_sar_ri(c, X_RAX, 47);
      e_cmp32_ri(c, X_RAX, (int32_t)LJ_TISNUM);
      j_ok = e_jcc_rel32(c, CC_B);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri32(c, R_ARG4, rd);
      e_mov_ri64(c, R_ARG5, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_istype);
      e_reload_base(c);
      e_patch_here(c, j_ok);
      break;
    }

    case BC_JMP: {
      uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(ins));
      e_jmp_bc(c, target);
      break;
    }

    /* -- Upvalues & Closures -------------------------------------------- */
    case BC_UGET:
      e_mov_rm(c, X_RAX, R_BASE, -16);
      e_cleartp(c, X_RAX);
      e_mov_rm(c, X_RAX, X_RAX, OFS_FN_UVPTR + (int32_t)(rd * 8u));
      e_mov_rm(c, X_RAX, X_RAX, OFS_UV_V);
      e_mov_rm(c, X_RAX, X_RAX, 0);
      e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
      next_rax = (int)ra;
      break;

    case BC_USETV: {
      uint32_t j_nobar1, j_nobar2, j_nobar3;
      e_mov_rm(c, X_RCX, R_BASE, -16);
      e_cleartp(c, X_RCX);
      e_mov_rm(c, X_RCX, X_RCX, OFS_FN_UVPTR + (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, X_RCX, OFS_UV_V);
      if (c->rax_slot != (int)rd)
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(rd * 8u));
      e_mov_mr(c, X_RDX, 0, X_RAX);
      e_cmp8_mi(c, X_RCX, OFS_UV_CLOSED, 0);
      j_nobar1 = e_jcc_rel32(c, CC_E);
      e_mov_rr(c, X_R8, X_RAX);
      e_sar_ri(c, X_R8, 47);
      e_sub32_ri(c, X_R8, (int32_t)LJ_TISGCV);
      e_cmp32_ri(c, X_R8, (int32_t)(LJ_TNUMX - LJ_TISGCV));
      j_nobar2 = e_jcc_rel32(c, CC_BE);
      e_cleartp(c, X_RAX);
      e_test8_mi(c, X_RAX, OFS_GCH_MARKED, (uint8_t)LJ_GC_WHITES);
      j_nobar3 = e_jcc_rel32(c, CC_E);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RDX);
      e_call_c(c, (const void *)mjit_h_barrieruv);
      e_patch_here(c, j_nobar1);
      e_patch_here(c, j_nobar2);
      e_patch_here(c, j_nobar3);
      break;
    }

    case BC_USETS: {
      GCobj *o = proto_kgc(pt, ~(ptrdiff_t)rd);
      uint32_t j_nobar1, j_nobar2;
      e_mov_rm(c, X_RCX, R_BASE, -16);
      e_cleartp(c, X_RCX);
      e_mov_rm(c, X_RCX, X_RCX, OFS_FN_UVPTR + (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, X_RCX, OFS_UV_V);
      e_mov_ri64(c, X_RAX, m_tag_gc(o, LJ_TSTR));
      e_mov_mr(c, X_RDX, 0, X_RAX);
      e_cmp8_mi(c, X_RCX, OFS_UV_CLOSED, 0);
      j_nobar1 = e_jcc_rel32(c, CC_E);
      e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)o);
      e_test8_mi(c, X_R8, OFS_GCH_MARKED, (uint8_t)LJ_GC_WHITES);
      j_nobar2 = e_jcc_rel32(c, CC_E);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, X_RDX);
      e_call_c(c, (const void *)mjit_h_barrieruv);
      e_patch_here(c, j_nobar1);
      e_patch_here(c, j_nobar2);
      break;
    }

    case BC_USETN:
      e_mov_rm(c, X_RCX, R_BASE, -16);
      e_cleartp(c, X_RCX);
      e_mov_rm(c, X_RCX, X_RCX, OFS_FN_UVPTR + (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, X_RCX, OFS_UV_V);
      e_mov_rm(c, X_RAX, R_KBASE, (int32_t)(rd * 8u));
      e_mov_mr(c, X_RDX, 0, X_RAX);
      break;

    case BC_USETP:
      e_mov_rm(c, X_RCX, R_BASE, -16);
      e_cleartp(c, X_RCX);
      e_mov_rm(c, X_RCX, X_RCX, OFS_FN_UVPTR + (int32_t)(ra * 8u));
      e_mov_rm(c, X_RDX, X_RCX, OFS_UV_V);
      if (rd == 0) {
        e_mov64_mi32(c, X_RDX, 0, -1);
      } else {
        e_mov_ri64(c, X_RAX, m_pri_bits(rd));
        e_mov_mr(c, X_RDX, 0, X_RAX);
      }
      break;

    case BC_UCLO: {
      uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(ins));
      uint32_t j_no1, j_no2;
      e_mov_rm(c, X_RAX, R_L, OFS_L_OPENUV);
      e_test_rr(c, X_RAX, X_RAX);
      j_no1 = e_jcc_rel32(c, CC_E);
      e_lea(c, X_RDX, R_BASE, (int32_t)(ra * 8u));
      e_cmp_rm(c, X_RDX, X_RAX, OFS_UV_V);
      j_no2 = e_jcc_rel32(c, CC_A);
      e_call_stub(c, STUB_CLOSEUV);
      e_patch_here(c, j_no1);
      e_patch_here(c, j_no2);
      if (target != pc + 1u)
        e_jmp_bc(c, target);
      break;
    }

    case BC_FNEW:
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rd);
      e_call_stub(c, STUB_FNEW);
      break;

    /* -- Table Ops (Ultra-Compact 14-18B Shared Stub Calls + Slab Fast-Paths!) -- */
    case BC_TNEW: {
      uint32_t asize = rd & 0x7ffu;
      uint32_t hbits = rd >> 11;
      if (asize == 0x7ffu) asize = 0x801u;
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rd);
#if defined(SJ_USE_SLAB) && LJ_HASJIT
      if (rd == 0u || (!g->sj_no_shape && g->sj_tnew_presize &&
                       asize == 0u && hbits >= 1u && hbits <= 4u)) {
        e_call_stub(c, STUB_TNEW_ZERO);
      } else if (hbits == 0u && asize <= LJ_MAX_COLOSIZE) {
        uint32_t sz = (uint32_t)sizeof(GCtab) + asize * (uint32_t)sizeof(TValue);
        uint32_t cls = sj_slab_sz2cls[(sz + 7u) >> 3];
        uint32_t packed = asize | (cls << 8) | ((uint32_t)sj_slab_cls2sz[cls] << 16);
        e_mov_ri32(c, X_RCX, packed);
        e_call_stub(c, STUB_TNEW_ARR);
      } else if (asize == 0u && hbits >= 1u && hbits <= SJ_TAB_COLO_HASH_MAX) {
        uint32_t nsz = (1u << hbits) * (uint32_t)sizeof(Node);
        uint32_t totalsz = (uint32_t)sizeof(GCtab) + nsz;
        uint32_t total_cls = sj_slab_sz2cls[(totalsz + 7u) >> 3];
        uint32_t packed = hbits | (total_cls << 8) | (nsz << 16);
        e_mov_ri32(c, X_RCX, packed);
        e_call_stub(c, STUB_TNEW_HCOLO);
      } else if (asize == 0u && hbits > SJ_TAB_COLO_HASH_MAX && hbits <= SJ_SLAB_MAX_HBITS) {
        uint32_t nsz = (1u << hbits) * (uint32_t)sizeof(Node);
        uint32_t node_cls = sj_slab_sz2cls[(nsz + 7u) >> 3];
        uint32_t packed = hbits | (node_cls << 8) | (nsz << 16);
        e_mov_ri32(c, X_RCX, packed);
        e_call_stub(c, STUB_TNEW_HASH);
      } else
#endif
      {
        e_call_stub(c, STUB_TNEW);
      }
      break;
    }

    case BC_TDUP: {
      const GCtab *kt = gco2tab(proto_kgc(pt, ~(ptrdiff_t)rd));
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rd);
#if defined(SJ_USE_SLAB) && LJ_HASJIT
      if (kt->hmask == 0u && kt->asize <= LJ_MAX_COLOSIZE) {
        uint32_t asize = kt->asize;
        uint32_t sz = (uint32_t)sizeof(GCtab) + asize * (uint32_t)sizeof(TValue);
        uint32_t cls = sj_slab_sz2cls[(sz + 7u) >> 3];
        uint32_t packed = asize | (cls << 8) | ((uint32_t)sj_slab_cls2sz[cls] << 16);
        e_mov_rm(c, X_RCX, R_KBASE, -(int32_t)((rd + 1u) * 8u));
        e_mov_ri32(c, X_RDX, packed);
        e_call_stub(c, STUB_TDUP_ARR);
      } else if (kt->asize == 0u && kt->hmask > 0u && (lj_fls(kt->hmask) + 1u) <= SJ_TAB_COLO_HASH_MAX) {
        uint32_t hbits = lj_fls(kt->hmask) + 1u;
        uint32_t nsz = (kt->hmask + 1u) * (uint32_t)sizeof(Node);
        uint32_t totalsz = (uint32_t)sizeof(GCtab) + nsz;
        uint32_t total_cls = sj_slab_sz2cls[(totalsz + 7u) >> 3];
        uint32_t packed = hbits | (total_cls << 8) | (nsz << 16);
        e_mov_rm(c, X_RCX, R_KBASE, -(int32_t)((rd + 1u) * 8u));
        e_mov_ri32(c, X_RDX, packed);
        e_call_stub(c, STUB_TDUP_HCOLO);
      } else
#endif
      {
        UNUSED(kt);
        e_call_stub(c, STUB_TDUP);
      }
      break;
    }

    case BC_GGET:
      e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rd + 1u) * 8u));
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      if (c->gget_ics) {
        e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)&c->gget_ics[c->gget_ic_next++]);
        e_call_stub(c, STUB_GGET_IC);
      } else {
        e_call_stub(c, STUB_GGET);
      }
      break;

    case BC_GSET:
      e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rd + 1u) * 8u));
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_call_stub(c, STUB_GSET);
      break;

    case BC_TGETS:
      if (c->rax_slot == (int)rb) e_mov_rr(c, X_RCX, X_RAX);
      else e_mov_rm(c, X_RCX, R_BASE, (int32_t)(rb * 8u));
      if (c->tab_ics) {
        SJMjitIC *ic = &c->tab_ics[c->tab_ic_next++];
        GCstr *ks = gco2str(proto_kgc(pt, ~(ptrdiff_t)rc));
        uint32_t j_m1, j_m2, j_m3, j_m4, j_m5, j_done;
        /* Compact rel8 inline own-field IC hit + rax_slot carry (smaller hot path & total MCode). */
        e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)ic);
        e_mov_rr(c, X_R11, X_RCX);
        e_sar_ri(c, X_R11, 47);
        e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
        j_m1 = e_branch8(c, CC_NE);
        e_mov_rr(c, X_R11, X_RCX);
        e_cleartp(c, X_R11);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_HMASK);
        e_test32_rr(c, X_R10, X_R10);
        j_m2 = e_branch8(c, CC_E);
        e_cmp32_rm(c, X_R10, X_R11, OFS_TAB_HMASK);
        j_m3 = e_branch8(c, CC_NE);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
        e_add_rm(c, X_R10, X_R11, OFS_TAB_NODE);
        e_mov_ri64(c, X_R9, ((uint64_t)LJ_TSTR << 47) | (uintptr_t)ks);
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_m4 = e_branch8(c, CC_NE);
        e_mov_rm(c, X_RAX, X_R10, OFS_NODE_VAL);
        e_cmp_ri(c, X_RAX, -1);
        j_m5 = e_branch8(c, CC_E);
        e_mov_mr(c, R_BASE, (int32_t)(ra * 8u), X_RAX);
        j_done = e_branch8(c, -1);
        e_patch8_here(c, j_m1);
        e_patch8_here(c, j_m2);
        e_patch8_here(c, j_m3);
        e_patch8_here(c, j_m4);
        e_patch8_here(c, j_m5);
        e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rc + 1u) * 8u));
        e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
        e_call_stub(c, STUB_TGETS_IC);
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
        e_patch8_here(c, j_done);
        next_rax = (int)ra;
      } else {
        e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rc + 1u) * 8u));
        e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
        e_call_stub(c, STUB_TGETS);
      }
      break;

    case BC_TSETS:
      if (c->rax_slot == (int)rb) e_mov_rr(c, X_RCX, X_RAX);
      else e_mov_rm(c, X_RCX, R_BASE, (int32_t)(rb * 8u));
      if (c->tab_ics) {
        SJMjitIC *ic = &c->tab_ics[c->tab_ic_next++];
        GCstr *ks = gco2str(proto_kgc(pt, ~(ptrdiff_t)rc));
        uint32_t j_m1, j_m2, j_m3, j_m5, j_m5b = 0, j_m6, j_m7, j_m8, j_m9, j_done;
        /* Compact rel8 inline existing-field overwrite IC hit + rax_slot carry! */
        e_mov_ri64(c, X_R8, (uint64_t)(uintptr_t)ic);
        e_mov_rr(c, X_R11, X_RCX);
        e_sar_ri(c, X_R11, 47);
        e_cmp32_ri(c, X_R11, (int32_t)LJ_TTAB);
        j_m1 = e_branch8(c, CC_NE);
        e_mov_rr(c, X_R11, X_RCX);
        e_cleartp(c, X_R11);
        e_test8_mi(c, X_R11, OFS_TAB_MARKED, (uint8_t)LJ_GC_BLACK);
        j_m2 = e_branch8(c, CC_NE);
        e_test8_mi(c, X_R11, OFS_TAB_SJFLAGS, (uint8_t)(SJ_TAB_IS_MT2 | SJ_TAB_EVER_MT));
        j_m3 = e_branch8(c, CC_NE);
        e_cmp_rm(c, X_R11, R_DISP, OFS_DISP_PROP_ENV);
        j_m5 = e_branch8(c, CC_E);
        if (sj_is_std_gkey_str(ks)) {
          e_cmp_rm(c, X_R11, R_DISP, OFS_DISP_G_STD_ENV);
          j_m5b = e_branch8(c, CC_E);
        }
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_HMASK);
        e_test32_rr(c, X_R10, X_R10);
        j_m6 = e_branch8(c, CC_E);
        e_cmp32_rm(c, X_R10, X_R11, OFS_TAB_HMASK);
        j_m7 = e_branch8(c, CC_NE);
        e_mov32_rm(c, X_R10, X_R8, OFS_TIC_OFS);
        e_add_rm(c, X_R10, X_R11, OFS_TAB_NODE);
        e_mov_ri64(c, X_R9, ((uint64_t)LJ_TSTR << 47) | (uintptr_t)ks);
        e_cmp_rm(c, X_R9, X_R10, OFS_NODE_KEY);
        j_m8 = e_branch8(c, CC_NE);
        e_cmp64_mi32(c, X_R10, OFS_NODE_VAL, -1);
        j_m9 = e_branch8(c, CC_E);
        e_mov8_mi(c, X_R11, OFS_TAB_NOMM, 0);
        if (c->rax_slot != (int)ra)
          e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
        e_mov_mr(c, X_R10, OFS_NODE_VAL, X_RAX);
        j_done = e_branch8(c, -1);
        e_patch8_here(c, j_m1);
        e_patch8_here(c, j_m2);
        e_patch8_here(c, j_m3);
        e_patch8_here(c, j_m5);
        if (j_m5b) e_patch8_here(c, j_m5b);
        e_patch8_here(c, j_m6);
        e_patch8_here(c, j_m7);
        e_patch8_here(c, j_m8);
        e_patch8_here(c, j_m9);
        e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rc + 1u) * 8u));
        e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
        e_call_stub(c, STUB_TSETS_IC);
        e_patch8_here(c, j_done);
      } else {
        e_mov_rm(c, X_RDX, R_KBASE, -(int32_t)((rc + 1u) * 8u));
        e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
        e_call_stub(c, STUB_TSETS);
      }
      break;

    case BC_TGETB:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_TGETB);
      break;

    case BC_TSETB:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_TSETB);
      break;

    case BC_TGETV:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_TGETV);
      break;

    case BC_TSETV:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_TSETV);
      break;

    case BC_TGETR:
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ins);
      e_mov_ri64(c, R_ARG4, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_tget);
      e_reload_base(c);
      break;

    case BC_TSETR:
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ins);
      e_mov_ri64(c, R_ARG4, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_tset);
      e_reload_base(c);
      break;

    case BC_TSETM:
      e_mov_ri32(c, X_RDI, ra | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rd);
      e_call_stub(c, STUB_TSETM);
      break;

    /* -- Calls, Varargs, Returns ---------------------------------------- */
    case BC_CALL:
      e_emit_call(c, pc, ra, rb, rc);
      break;

    case BC_CALLM:
      e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
      e_mov_ri32(c, X_RSI, rc);
      e_call_stub(c, STUB_CALLM);
      break;

    case BC_CALLT:
      e_emit_callt(c, pc, ra, rd);
      /* Both the native tail jump and the VM fallback terminate this
      ** path. Keep any separate entry into the trailing return intact. */
      if (pc + 2u == sizebc && !c->is_target[pc+1] &&
          bc_op(bc[pc+1]) == BC_RETM && pc > 1 &&
          bc_op(bc[pc-1]) > BC_ISNUM)
        ++pc;
      break;

    case BC_CALLMT:
      e_osr_exit(c, pc);
      break;

    case BC_VARG:
      e_mov_ri32(c, X_RDI, ins);
      e_mov_ri32(c, X_RSI, pc + 1u);
      e_call_stub(c, STUB_VARG);
      break;

    case BC_RET0:
      e_mov_ri32(c, X_RCX, 0);
      e_mov_ri32(c, X_RAX, 1);
      e_emit_return(c, is_vararg);
      break;

    case BC_RET1:
      e_mov_ri32(c, X_RCX, ra * 8u);
      e_mov_ri32(c, X_RAX, 2);
      e_emit_return(c, is_vararg);
      break;

    case BC_RET:
      e_mov_ri32(c, X_RCX, ra * 8u);
      e_mov_ri32(c, X_RAX, rd);
      e_emit_return(c, is_vararg);
      break;

    case BC_RETM: {
      uint32_t j_no1, j_no2;
      e_mov_rm(c, X_RAX, R_L, OFS_L_OPENUV);
      e_test_rr(c, X_RAX, X_RAX);
      j_no1 = e_jcc_rel32(c, CC_E);
      e_cmp_rm(c, R_BASE, X_RAX, OFS_UV_V);
      j_no2 = e_jcc_rel32(c, CC_A);
      e_mov_rr(c, X_RDX, R_BASE);
      e_call_stub(c, STUB_CLOSEUV);
      e_patch_here(c, j_no1);
      e_patch_here(c, j_no2);
      e_mov_rm(c, X_R8, R_L, OFS_L_CFRAME);
      e_alu64_ri(c, 4, X_R8, (int32_t)CFRAME_RAWMASK);
      e_mov32_rm(c, X_RAX, X_R8, CFRAME_OFS_MULTRES);
      e_add32_ri(c, X_RAX, (int32_t)rd);
      e_mov_ri32(c, X_RCX, ra * 8u);
      e_emit_return(c, is_vararg);
      break;
    }

    /* -- Loops & Tier-2 Tracing JIT Coexistence ------------------------- */
    case BC_FORI: case BC_JFORI: {
      uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(ins));
      uint32_t j_s1, j_s2, j_s3, j_neg, j_cmp_done, done_off, cold_off;
      if (!(pt->sj_mjit_flags & SJ_MJIT_F_BRIDGE_ME)) {
        uint32_t j_is_jfori, after_jf, cold_jf;
        e_mov_ri64(c, X_RAX, (uint64_t)(uintptr_t)(bc + pc));
        e_cmp8_mi(c, X_RAX, 0, (uint8_t)BC_JFORI);
        j_is_jfori = e_jcc_rel32(c, CC_E);
        after_jf = (uint32_t)c->len;
        cold_jf = (uint32_t)c->cold_len;
        m_add_h2c(c, j_is_jfori, cold_jf);
        mjit_cold_begin(c);
        e_mov_ri64(c, X_RCX, (uint64_t)(uintptr_t)bc);
        e_test8_mi(c, X_RCX, OFS_PC2PT_MFLAGS, (uint8_t)SJ_MJIT_F_BRIDGE_ME);
        m_add_c2h(c, e_jcc_rel32(c, CC_NE), after_jf);
        e_osr_exit(c, pc);
        mjit_cold_end(c);
      }

      j_s1 = e_check_num_slot(c, ra + FORL_IDX, X_RAX);
      j_s2 = e_check_num_slot(c, ra + FORL_STOP, X_RAX);
      j_s3 = e_check_num_slot(c, ra + FORL_STEP, X_RAX);
      done_off = (uint32_t)c->len;
      cold_off = (uint32_t)c->cold_len;
      m_add_h2c(c, j_s1, cold_off);
      m_add_h2c(c, j_s2, cold_off);
      m_add_h2c(c, j_s3, cold_off);
      mjit_cold_begin(c);
      e_mov_rr(c, R_ARG1, R_L);
      e_mov_rr(c, R_ARG2, R_BASE);
      e_mov_ri32(c, R_ARG3, ra);
      e_mov_ri64(c, R_ARG4, (uint64_t)(uintptr_t)(bc + pc + 1u));
      e_call_c(c, (const void *)mjit_h_fori);
      e_reload_base(c);
      m_add_c2h(c, e_jmp_rel32(c), done_off);
      mjit_cold_end(c);

      e_movsd_xm(c, 0, R_BASE, (int32_t)((ra + FORL_IDX) * 8u));
      e_movsd_xm(c, 1, R_BASE, (int32_t)((ra + FORL_STOP) * 8u));
      e_mov_rm(c, X_RAX, R_BASE, (int32_t)((ra + FORL_STEP) * 8u));
      e_movsd_mx(c, R_BASE, (int32_t)((ra + FORL_EXT) * 8u), 0);
      e_test_rr(c, X_RAX, X_RAX);
      j_neg = e_jcc_rel32(c, CC_S);
      e_ucomisd_xx(c, 1, 0);
      j_cmp_done = e_jmp_rel32(c);
      e_patch_here(c, j_neg);
      e_ucomisd_xx(c, 0, 1);
      e_patch_here(c, j_cmp_done);
      e_jcc_bc(c, CC_B, target);
      break;
    }

    case BC_FORL: case BC_IFORL: case BC_JFORL: {
      BCIns oins = mjit_orig_loop_ins(g, ins);
      if (bc_op(oins) == BC_JFORL) {
        e_osr_exit(c, pc);
        break;
      }
      {
        uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(oins));
        uint32_t j_neg, j_cmp_done;
        e_emit_loop_t2(c, pc, BC_FORL, BC_IFORL);
        e_movsd_xm(c, 0, R_BASE, (int32_t)((ra + FORL_IDX) * 8u));
        e_sd_op_xm(c, 0x58, 0, R_BASE, (int32_t)((ra + FORL_STEP) * 8u));
        e_movsd_mx(c, R_BASE, (int32_t)((ra + FORL_IDX) * 8u), 0);
        e_movsd_mx(c, R_BASE, (int32_t)((ra + FORL_EXT) * 8u), 0);
        e_movsd_xm(c, 1, R_BASE, (int32_t)((ra + FORL_STOP) * 8u));
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)((ra + FORL_STEP) * 8u));
        e_test_rr(c, X_RAX, X_RAX);
        j_neg = e_jcc_rel32(c, CC_S);
        e_ucomisd_xx(c, 1, 0);
        j_cmp_done = e_jmp_rel32(c);
        e_patch_here(c, j_neg);
        e_ucomisd_xx(c, 0, 1);
        e_patch_here(c, j_cmp_done);
        e_jcc_bc(c, CC_AE, target);
      }
      break;
    }

    case BC_LOOP: case BC_ILOOP:
      e_emit_loop_t2(c, pc, BC_LOOP, BC_ILOOP);
      break;

    case BC_ISNEXT: {
      uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(ins));
      uint32_t j_f1, j_f2, j_f3, j_f4;
      e_mov_rm(c, X_RAX, R_BASE, (int32_t)((ra - 3u) * 8u));
      j_f1 = e_check_tp_clear(c, X_RAX, X_R11, LJ_TFUNC);
      e_cmp8_mi(c, X_RAX, OFS_FN_FFID, FF_next_N);
      j_f2 = e_jcc_rel32(c, CC_NE);
      e_mov_rm(c, X_RCX, R_BASE, (int32_t)((ra - 2u) * 8u));
      e_sar_ri(c, X_RCX, 47);
      e_cmp32_ri(c, X_RCX, (int32_t)LJ_TTAB);
      j_f3 = e_jcc_rel32(c, CC_NE);
      e_cmp64_mi32(c, R_BASE, (int32_t)((ra - 1u) * 8u), -1);
      j_f4 = e_jcc_rel32(c, CC_NE);
      e_mov_ri64(c, X_RAX, (uint64_t)LJ_KEYINDEX << 32);
      e_mov_mr(c, R_BASE, (int32_t)((ra - 1u) * 8u), X_RAX);
      e_jmp_bc(c, target);
      e_patch_here(c, j_f1);
      e_patch_here(c, j_f2);
      e_patch_here(c, j_f3);
      e_patch_here(c, j_f4);
      e_jmp_bc(c, target);
      break;
    }

    case BC_ITERN: {
      BCIns liter = mjit_orig_loop_ins(g, bc[pc + 1u]);
      uint32_t iterl_target = (uint32_t)((int32_t)(pc + 2u) + (int32_t)bc_j(liter));
      uint32_t j_iterc;
      e_emit_loop_t2(c, pc, BC_ITERN, BC_ITERC);
      e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
      e_call_stub(c, STUB_ITERN);
      /* eax: 1 = found entry, 0 = done (skip ITERL), 2 = custom ITERC (fall through to ITERL). */
      e_cmp32_ri(c, X_RAX, 1);
      j_iterc = e_jcc_rel32(c, CC_A);	/* 2 -> fall through to ITERL */
      if (bc_op(liter) != BC_JITERL) {
        e_jcc_bc(c, CC_E, iterl_target);
      } else {
        uint32_t j_zero = e_jcc_rel32(c, CC_NE);
        e_osr_exit(c, pc + 1u);
        e_patch_here(c, j_zero);
      }
      e_jmp_bc(c, pc + 2u);
      e_patch_here(c, j_iterc);
      break;
    }

    case BC_ITERC:
      e_mov_ri32(c, X_RDI, ra | (rb << 8) | ((pc + 1u) << 16));
      e_call_stub(c, STUB_ITERC);
      break;

    case BC_ITERL: case BC_IITERL: case BC_JITERL: {
      BCIns oins = mjit_orig_loop_ins(g, ins);
      if (bc_op(oins) == BC_JITERL) {
        e_osr_exit(c, pc);
        break;
      }
      {
        uint32_t target = (uint32_t)((int32_t)(pc + 1u) + (int32_t)bc_j(oins));
        uint32_t j_nil;
        e_emit_loop_t2(c, pc, BC_ITERL, BC_IITERL);
        e_mov_rm(c, X_RAX, R_BASE, (int32_t)(ra * 8u));
        e_cmp_ri(c, X_RAX, -1);
        j_nil = e_jcc_rel32(c, CC_E);
        e_mov_mr(c, R_BASE, (int32_t)((ra - 1u) * 8u), X_RAX);
        e_jmp_bc(c, target);
        e_patch_here(c, j_nil);
      }
      break;
    }

    default:
      e_osr_exit(c, pc);
      break;
    }
    c->rax_slot = next_rax;
  }

  /* Append cold tail section after hot code and patch hot<->cold + cold stub fixups! */
  if (c->cold_len > 0 && !c->oom) {
    uint32_t cold_base = (uint32_t)c->len;
    uint32_t i;
    if (c->len + c->cold_len > c->cap) {
      m_grow(c, c->cold_len);
      if (c->oom) return 0;
    }
    memcpy(c->buf + cold_base, c->cold_buf, c->cold_len);
    c->len += c->cold_len;
    if (c->ncold_sfixups > 0) {
      if (c->nsfixups + c->ncold_sfixups > c->capsfixups) {
        uint32_t ncap = c->capsfixups ? c->capsfixups * 2u : 64u;
        MjitStubFixup *nf;
        while (ncap < c->nsfixups + c->ncold_sfixups) ncap *= 2u;
        nf = (MjitStubFixup *)realloc(c->sfixups, ncap * sizeof(MjitStubFixup));
        if (!nf) { c->oom = 1; return 0; }
        c->sfixups = nf;
        c->capsfixups = ncap;
      }
      for (i = 0; i < c->ncold_sfixups; i++) {
        c->sfixups[c->nsfixups].patch_pos = cold_base + c->cold_sfixups[i].patch_pos;
        c->sfixups[c->nsfixups].stub_id = c->cold_sfixups[i].stub_id;
        c->nsfixups++;
      }
    }
    for (i = 0; i < c->nh2c; i++)
      e_patch_rel32(c, c->h2c_fixups[i].patch_pos, cold_base + c->h2c_fixups[i].target_off);
    for (i = 0; i < c->nc2h; i++)
      e_patch_rel32(c, cold_base + c->c2h_fixups[i].patch_pos, c->c2h_fixups[i].target_off);
  }

  /* Resolve internal bytecode branch fixups. */
  {
    uint32_t i;
    for (i = 0; i < c->nfixups; i++) {
      uint32_t tgt = c->fixups[i].target_bc;
      if (tgt >= sizebc || c->bc_off[tgt] < 0)
        return 0;
      e_patch_rel32(c, c->fixups[i].patch_pos, (uint32_t)c->bc_off[tgt]);
    }
  }
  return !c->oom;
}

static void *mjit_compile_impl(lua_State *L, GCproto *pt)
{
  global_State *g = G(L);
  SJMjitState *ms;
  MjitCtx ctx;
  uint64_t t0;
  void *entry = NULL;

  if (!g->sj_mjit_enabled || !pt) return NULL;
  if (pt->sj_mjit_entry) return pt->sj_mjit_entry;
  if ((pt->sj_mjit_flags & (SJ_MJIT_F_FAILED | SJ_MJIT_F_DISABLED)))
    return NULL;
  if (pt->sizebc < 2u || pt->sizebc > 4096u) {
    pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_FAILED;
    return NULL;
  }

  ms = (SJMjitState *)g->sj_mjit_state;
  if (!ms) {
    ms = (SJMjitState *)calloc(1, sizeof(SJMjitState));
    if (!ms) return NULL;
    {
      const char *value = getenv("STARVEJIT_MJIT_MAX_MB");
      char *end = NULL;
      unsigned long mb = value ? strtoul(value, &end, 10) : 0;
      if (!value || end == value || *end || mb > 4096) mb = 128;
      ms->arena_limit = mb ? (size_t)mb << 20 : SIZE_MAX;
    }
    g->sj_mjit_state = ms;
  }

  t0 = mjit_now_ns();
  memset(&ctx, 0, sizeof(ctx));
  ctx.L = L;
  ctx.pt = pt;
  ctx.bc = proto_bc(pt);
  ctx.sizebc = pt->sizebc;
  ctx.bc_off = (int32_t *)malloc(pt->sizebc * sizeof(int32_t));
  ctx.is_target = (uint8_t *)calloc(pt->sizebc, 1);
  if (!ctx.bc_off || !ctx.is_target) {
    free(ctx.bc_off);
    free(ctx.is_target);
    pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_FAILED;
    ms->stats.failed_funcs++;
    return NULL;
  }
  memset(ctx.bc_off, -1, pt->sizebc * sizeof(int32_t));

  /* Allocate or reuse per-site BC_GGET, BC_TGETS/BC_TSETS & BC_CALL Direct-Bridge IC arrays. */
  {
    SJMjitMeta *existing = (SJMjitMeta *)pt->sj_mjit_meta;
    uint32_t ngget = 0, ncall = 0, ntab = 0, i;
    int has_loop = 0;
    for (i = 1u; i < pt->sizebc; i++) {
      BCIns ins = ctx.bc[i];
      BCOp op = bc_op(ins);
      if (op == BC_GGET) {
        ngget++;
      } else if (op == BC_TGETS || op == BC_TSETS) {
        ntab++;
      } else if (op == BC_CALL) {
        uint32_t rb = bc_b(ins), rc = bc_c(ins);
        if (rb >= 1u && rb <= 4u && rc >= 2u) ncall++;
      } else if (op == BC_FORL || op == BC_IFORL || op == BC_JFORL ||
                 op == BC_ITERL || op == BC_IITERL || op == BC_JITERL ||
                 op == BC_ITERN || op == BC_LOOP || op == BC_ILOOP ||
                 op == BC_JLOOP) {
        has_loop = 1;
      }
    }
    if (has_loop) {
      pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_HAS_LOOP;
      ctx.use_cold = 1;
    }
    if (ngget > 0) {
      if (existing && existing->gget_ics && existing->ngget_ics == ngget) {
        memset(existing->gget_ics, 0, ngget * sizeof(SJMjitGGetIC));
        ctx.gget_ics = existing->gget_ics;
      } else {
        ctx.gget_ics = (SJMjitGGetIC *)calloc(ngget, sizeof(SJMjitGGetIC));
      }
    }
    if (ntab > 0) {
      if (existing && existing->tab_ics && existing->ntab_ics == ntab) {
        memset(existing->tab_ics, 0, ntab * sizeof(SJMjitIC));
        ctx.tab_ics = existing->tab_ics;
      } else {
        ctx.tab_ics = (SJMjitIC *)calloc(ntab, sizeof(SJMjitIC));
      }
    }
    if (ncall > 0) {
      if (existing && existing->call_ics && existing->ncall_ics == ncall) {
        memset(existing->call_ics, 0, ncall * sizeof(SJMjitCallIC));
        ctx.call_ics = existing->call_ics;
      } else {
        ctx.call_ics = (SJMjitCallIC *)calloc(ncall, sizeof(SJMjitCallIC));
      }
    }
  }

  if (mjit_compile_proto(&ctx) && ctx.len > 0) {
    SJMjitArena *arena = NULL;
    entry = mjit_arena_alloc(ms, ctx.len, &arena);
    if (entry && arena) {
      SJMjitMeta *meta = (SJMjitMeta *)pt->sj_mjit_meta;
      uint32_t i;
      memcpy(entry, ctx.buf, ctx.len);
      /* Patch all 5-byte `call/jmp rel32` shared stub references against this arena! */
      for (i = 0; i < ctx.nsfixups; i++) {
        uint32_t pos = ctx.sfixups[i].patch_pos;
        uint8_t sid = ctx.sfixups[i].stub_id;
        intptr_t stub_addr = (intptr_t)(arena->base + arena->stubs[sid]);
        intptr_t next_ip = (intptr_t)((uint8_t *)entry + pos + 4u);
        int32_t rel = (int32_t)(stub_addr - next_ip);
        memcpy((uint8_t *)entry + pos, &rel, 4);
      }
      if (!meta) {
        meta = (SJMjitMeta *)calloc(1, sizeof(SJMjitMeta));
        if (meta) {
          meta->pt = pt;
          meta->next = ms->metas;
          if (ms->metas) ms->metas->prev = meta;
          ms->metas = meta;
          pt->sj_mjit_meta = meta;
        }
      }
      /* Generated code embeds IC addresses. Do not publish an entry
      ** whose metadata allocation failed and whose ICs will be freed. */
      if (!meta) {
        entry = NULL;
        goto finish_compile;
      }
      {
        meta->entry = entry;
        meta->code_size = (uint32_t)ctx.len;
        if (ctx.gget_ics && meta->gget_ics != ctx.gget_ics) {
          free(meta->gget_ics);
          meta->gget_ics = ctx.gget_ics;
          meta->ngget_ics = ctx.gget_ic_next;
        }
        ctx.gget_ics = NULL;	/* Ownership transferred to meta! */
        if (ctx.call_ics && meta->call_ics != ctx.call_ics) {
          free(meta->call_ics);
          meta->call_ics = ctx.call_ics;
          meta->ncall_ics = ctx.call_ic_next;
        }
        ctx.call_ics = NULL;	/* Ownership transferred to meta! */
        if (ctx.tab_ics && meta->tab_ics != ctx.tab_ics) {
          free(meta->tab_ics);
          meta->tab_ics = ctx.tab_ics;
          meta->ntab_ics = ctx.tab_ic_next;
        }
        ctx.tab_ics = NULL;	/* Ownership transferred to meta! */
      }
      /* Arm 3-Tier promotion counter for eligible fixed-arg monomorphic protos
      ** (thrashing short BC_JFUNCF roots auto-demote surgically via SJ_MJIT_F_NO_T2_FUNC). */
      if (!(pt->flags & PROTO_VARARG) && g->sj_mjit_t2_hotfunc > 0 &&
          !(pt->sj_mjit_flags & SJ_MJIT_F_NO_T2_FUNC) &&
          ((pt->flags & 0xe0u) < PROTO_CLC_POLY)) {
        uint16_t t2_cnt = g->sj_mjit_t2_hotfunc;
#if LJ_HASJIT
        {
          jit_State *J = G2J(g);
          int32_t floor_cnt = J->param[JIT_P_hotloop] - J->param[JIT_P_hotexit];
          if (floor_cnt > (int32_t)t2_cnt && floor_cnt <= 65535)
            t2_cnt = (uint16_t)floor_cnt;
        }
#endif
        pt->sj_mjit_t2_cnt = t2_cnt;
        pt->sj_mjit_t2_tries = 2u;
      } else {
        pt->sj_mjit_t2_cnt = 0;
        pt->sj_mjit_t2_tries = 0;
      }
#if SJ_PROF_MCODE
      sj_prof_mcode(SJ_CODE_METHOD, 0, entry, ctx.len, pt, ctx.bc_off, 0);
#endif
      pt->sj_mjit_entry = entry;
      pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_COMPILED;
      ms->stats.compiled_funcs++;
      ms->stats.mcode_bytes += ctx.len;
      ms->stats.compile_ns += (mjit_now_ns() - t0);
    }
  }

finish_compile:
  if (!entry) {
    pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_FAILED;
    ms->stats.failed_funcs++;
  }
  if (ctx.gget_ics &&
      (!pt->sj_mjit_meta || ((SJMjitMeta *)pt->sj_mjit_meta)->gget_ics != ctx.gget_ics))
    free(ctx.gget_ics);
  if (ctx.call_ics &&
      (!pt->sj_mjit_meta || ((SJMjitMeta *)pt->sj_mjit_meta)->call_ics != ctx.call_ics))
    free(ctx.call_ics);
  if (ctx.tab_ics &&
      (!pt->sj_mjit_meta || ((SJMjitMeta *)pt->sj_mjit_meta)->tab_ics != ctx.tab_ics))
    free(ctx.tab_ics);
  free(ctx.fixups);
  free(ctx.sfixups);
  free(ctx.buf);
  free(ctx.cold_buf);
  free(ctx.cold_sfixups);
  free(ctx.h2c_fixups);
  free(ctx.c2h_fixups);
  free(ctx.bc_off);
  free(ctx.is_target);
  return entry;
}

/* Experimental admission control for synchronous method compilation. */
void * LJ_FASTCALL lj_mjit_compile(lua_State *L, GCproto *pt)
{
#if LJ_HASJIT
  jit_State *J = L2J(L);
  if (J->sj_frame_start_ns && J->sj_frame_budget_ns && pt && !pt->sj_mjit_entry) {
    if (J->sj_frame_compile_ns >= J->sj_frame_budget_ns) {
      /* Retry after another hot-call interval. Deferred does not mean failed. */
      pt->sj_mjit_calls = 0;
      return NULL;
    }
    /* An enclosing lj_trace_ins already times compilation during recording. */
    if (J->state == LJ_TRACE_IDLE) {
      uint64_t start = mjit_now_ns();
      void *entry = mjit_compile_impl(L, pt);
      J->sj_frame_compile_ns += mjit_now_ns() - start;
      return entry;
    }
  }
#endif
  return mjit_compile_impl(L, pt);
}

#endif /* SJ_HAS_MJIT */
