/*
** Machine code management.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_mcode_c
#define LUA_CORE

#include "lj_obj.h"
#if LJ_HASJIT
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_jit.h"
#include "lj_mcode.h"
#include "lj_trace.h"
#include "lj_dispatch.h"
#include "lj_prng.h"
#ifdef STARVEJIT
#include <stdlib.h>
#include "sj_profiler.h"
#endif
#endif
#if LJ_HASJIT || LJ_HASFFI
#include "lj_vm.h"
#endif

/* -- OS-specific functions ----------------------------------------------- */

#if LJ_HASJIT || LJ_HASFFI

/* Define this if you want to run LuaJIT with Valgrind. */
#ifdef LUAJIT_USE_VALGRIND
#include <valgrind/valgrind.h>
#endif

#if LJ_TARGET_WINDOWS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#if LJ_TARGET_IOS
void sys_icache_invalidate(void *start, size_t len);
#endif

/* Synchronize data/instruction cache. */
void lj_mcode_sync(void *start, void *end)
{
#ifdef LUAJIT_USE_VALGRIND
  VALGRIND_DISCARD_TRANSLATIONS(start, (char *)end-(char *)start);
#endif
#if LJ_TARGET_X86ORX64
  UNUSED(start); UNUSED(end);
#elif LJ_TARGET_WINDOWS
  FlushInstructionCache(GetCurrentProcess(), start, (char *)end-(char *)start);
#elif LJ_TARGET_IOS
  sys_icache_invalidate(start, (char *)end-(char *)start);
#elif LJ_TARGET_PPC
  lj_vm_cachesync(start, end);
#elif defined(__GNUC__) || defined(__clang__)
  __clear_cache(start, end);
#else
#error "Missing builtin to flush instruction cache"
#endif
}

#endif

#if LJ_HASJIT

#if LUAJIT_SECURITY_MCODE != 0
/* Protection twiddling failed. Probably due to kernel security. */
static LJ_NORET LJ_NOINLINE void mcode_protfail(jit_State *J)
{
  lua_CFunction panic = J2G(J)->panic;
  if (panic) {
    lua_State *L = J->L;
    setstrV(L, L->top++, lj_err_str(L, LJ_ERR_JITPROT));
    panic(L);
  }
  exit(EXIT_FAILURE);
}
#endif

#if LJ_TARGET_WINDOWS

#define MCPROT_RW	PAGE_READWRITE
#define MCPROT_RX	PAGE_EXECUTE_READ
#define MCPROT_RWX	PAGE_EXECUTE_READWRITE

static void *mcode_alloc_at(uintptr_t hint, size_t sz, DWORD prot)
{
  return LJ_WIN_VALLOC((void *)hint, sz,
		       MEM_RESERVE|MEM_COMMIT|MEM_TOP_DOWN, prot);
}

static void mcode_free(void *p, size_t sz)
{
  UNUSED(sz);
  VirtualFree(p, 0, MEM_RELEASE);
}

static void mcode_setprot(jit_State *J, void *p, size_t sz, DWORD prot)
{
#if LUAJIT_SECURITY_MCODE != 0
  DWORD oprot;
  if (!LJ_WIN_VPROTECT(p, sz, prot, &oprot)) mcode_protfail(J);
#else
  UNUSED(J); UNUSED(p); UNUSED(sz); UNUSED(prot);
#endif
}

#elif LJ_TARGET_POSIX

#include <sys/mman.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS	MAP_ANON
#endif

/* Check for macOS hardened runtime. */
#if defined(LUAJIT_ENABLE_OSX_HRT) && LUAJIT_SECURITY_MCODE != 0 && defined(MAP_JIT) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 110000
#include <pthread.h>
#define MCMAP_CREATE	MAP_JIT
#else
#define MCMAP_CREATE	0
#endif

#define MCPROT_RW	(PROT_READ|PROT_WRITE)
#define MCPROT_RX	(PROT_READ|PROT_EXEC)
#define MCPROT_RWX	(PROT_READ|PROT_WRITE|PROT_EXEC)
#ifdef PROT_MPROTECT
#define MCPROT_CREATE	(PROT_MPROTECT(MCPROT_RWX))
#elif MCMAP_CREATE
#define MCPROT_CREATE	PROT_EXEC
#else
#define MCPROT_CREATE	0
#endif

static void *mcode_alloc_at(uintptr_t hint, size_t sz, int prot)
{
  void *p = mmap((void *)hint, sz, prot|MCPROT_CREATE, MAP_PRIVATE|MAP_ANONYMOUS|MCMAP_CREATE, -1, 0);
  if (p == MAP_FAILED) return NULL;
#if MCMAP_CREATE
  pthread_jit_write_protect_np(0);
#endif
  return p;
}

static void mcode_free(void *p, size_t sz)
{
  munmap(p, sz);
}

static void mcode_setprot(jit_State *J, void *p, size_t sz, int prot)
{
#if LUAJIT_SECURITY_MCODE != 0
#if MCMAP_CREATE
  UNUSED(J); UNUSED(p); UNUSED(sz);
  pthread_jit_write_protect_np((prot & PROT_EXEC));
  return 0;
#else
  if (mprotect(p, sz, prot)) mcode_protfail(J);
#endif
#else
  UNUSED(J); UNUSED(p); UNUSED(sz); UNUSED(prot);
#endif
}

#else

#error "Missing OS support for explicit placement of executable memory"

#endif

#ifdef LUAJIT_MCODE_TEST
/* Test wrapper for mcode allocation. DO NOT ENABLE in production! Try:
**   LUAJIT_MCODE_TEST=hhhhhhhhhhhhhhhh luajit -jv main.lua
**   LUAJIT_MCODE_TEST=F luajit -jv main.lua
*/
static void *mcode_alloc_at_TEST(jit_State *J, uintptr_t hint, size_t sz, int prot)
{
  static int test_ofs = 0;
  static const char *test_str;
  if (!test_str) {
    test_str = getenv("LUAJIT_MCODE_TEST");
    if (!test_str) test_str = "";
  }
  switch (test_str[test_ofs]) {
  case 'a':  /* OK for one allocation. */
    test_ofs++;
    /* fallthrough */
  case '\0':  /* EOS: OK for any further allocations. */
    break;
  case 'h':  /* Ignore one hint. */
    test_ofs++;
    /* fallthrough */
  case 'H':  /* Ignore any further hints. */
    hint = 0u;
    break;
  case 'r':  /* Randomize one hint. */
    test_ofs++;
    /* fallthrough */
  case 'R':  /* Randomize any further hints. */
    hint = lj_prng_u64(&J2G(J)->prng) & ~(uintptr_t)0xffffu;
    hint &= ((uintptr_t)1 << (LJ_64 ? 47 : 31)) - 1;
    break;
  case 'f':  /* Fail one allocation. */
    test_ofs++;
    /* fallthrough */
  default:  /* 'F' or unknown: Fail any further allocations. */
    return NULL;
  }
  return mcode_alloc_at(hint, sz, prot);
}
#define mcode_alloc_at(hint, sz, prot)	mcode_alloc_at_TEST(J, hint, sz, prot)
#endif

/* -- MCode area protection ----------------------------------------------- */

#if LUAJIT_SECURITY_MCODE == 0

/* Define this ONLY if page protection twiddling becomes a bottleneck.
**
** It's generally considered to be a potential security risk to have
** pages with simultaneous write *and* execute access in a process.
**
** Do not even think about using this mode for server processes or
** apps handling untrusted external data.
**
** The security risk is not in LuaJIT itself -- but if an adversary finds
** any *other* flaw in your C application logic, then any RWX memory pages
** simplify writing an exploit considerably.
*/
#define MCPROT_GEN	MCPROT_RWX
#define MCPROT_RUN	MCPROT_RWX

#ifndef STARVEJIT
static void mcode_protect(jit_State *J, int prot)
{
  UNUSED(J); UNUSED(prot);
}
#endif

#else

/* This is the default behaviour and much safer:
**
** Most of the time the memory pages holding machine code are executable,
** but NONE of them is writable.
**
** The current memory area is marked read-write (but NOT executable) only
** during the short time window while the assembler generates machine code.
*/
#define MCPROT_GEN	MCPROT_RW
#define MCPROT_RUN	MCPROT_RX

#ifndef STARVEJIT
/* Change protection of MCode area. */
static void mcode_protect(jit_State *J, int prot)
{
  if (J->mcprot != prot) {
    mcode_setprot(J, J->mcarea, J->szmcarea, prot);
    J->mcprot = prot;
  }
}
#endif

#endif

/* -- MCode area allocation ----------------------------------------------- */

#ifdef LJ_TARGET_JUMPRANGE

#define MCODE_RANGE64	((1u << LJ_TARGET_JUMPRANGE) - 0x10000u)

/* Set a memory range for mcode allocation with addr in the middle. */
static void mcode_setrange(jit_State *J, uintptr_t addr)
{
#if LJ_TARGET_MIPS
  /* Use the whole 256MB-aligned region. */
  J->mcmin = addr & ~(uintptr_t)((1u << LJ_TARGET_JUMPRANGE) - 1);
  J->mcmax = J->mcmin + (1u << LJ_TARGET_JUMPRANGE);
#else
  /* Every address in the 64KB-aligned range should be able to reach
  ** any other, so MCODE_RANGE64 is only half the (signed) branch range.
  */
  J->mcmin = (addr - (MCODE_RANGE64 >> 1) + 0xffffu) & ~(uintptr_t)0xffffu;
  J->mcmax = J->mcmin + MCODE_RANGE64;
#endif
  /* Avoid wrap-around and the 64KB corners. */
  if (addr < J->mcmin || !J->mcmin) J->mcmin = 0x10000u;
  if (addr > J->mcmax) J->mcmax = ~(uintptr_t)0xffffu;
}

/* Check if an address is in range of the mcode allocation range. */
static LJ_AINLINE int mcode_inrange(jit_State *J, uintptr_t addr, size_t sz)
{
  /* Take care of unsigned wrap-around of addr + sz, too. */
  return addr >= J->mcmin && addr + sz >= J->mcmin && addr + sz <= J->mcmax;
}

/* Get memory within a specific jump range in 64 bit mode. */
static void *mcode_alloc(jit_State *J, size_t sz)
{
  uintptr_t hint;
  int i = 0, j;
  if (!J->mcmin)  /* Place initial range near the interpreter code. */
#if LJ_TARGET_OSX
    goto newrange;  /* But macOS doesn't give us enough space there. */
#else
    mcode_setrange(J, (uintptr_t)(void *)lj_vm_exit_handler);
#endif
  else if (!J->mcmax)  /* Switch to a new range (already flushed). */
    goto newrange;
  /* First try a contiguous area below the last one (if in range). */
  hint = (uintptr_t)J->mcarea - sz;
  if (!mcode_inrange(J, hint, sz))  /* Also takes care of NULL J->mcarea. */
    goto probe;
  for (; i < 16; i++) {
    void *p = mcode_alloc_at(hint, sz, MCPROT_GEN);
    if (mcode_inrange(J, (uintptr_t)p, sz))
      return p;  /* Success. */
    else if (p)
      mcode_free(p, sz);  /* Free badly placed area. */
  probe:
    /* Next try probing 64KB-aligned pseudo-random addresses. */
    j = 0;
    do {
      hint = J->mcmin + (lj_prng_u64(&J2G(J)->prng) & MCODE_RANGE64);
      if (++j > 15) goto fail;
    } while (!mcode_inrange(J, hint, sz));
  }
fail:
  if (!J->mcarea) {  /* Switch to a new range now. */
    void *p;
  newrange:
#if LJ_TARGET_OSX
    /* Start at a random address guaranteed to be elsewhere. */
    hint = ((uintptr_t)(void *)lj_vm_exit_handler & U64x(00000fff,ffff0000)) ^
	   (lj_prng_u64(&J2G(J)->prng) & U64x(000000ff,ffff0000)) ^
	   U64x(00004c4a,00000000);
    p = mcode_alloc_at(hint, sz, MCPROT_GEN);
    if (!p)  /* If this fails, then anywhere. */
#endif
    p = mcode_alloc_at(0, sz, MCPROT_GEN);
    if (p) {
      mcode_setrange(J, (uintptr_t)p + (sz >> 1));
      return p;  /* Success. */
    }
  } else {
    J->mcmax = 0;  /* Switch to a new range after the flush. */
  }
#ifdef STARVEJIT
  if (LJ_UNLIKELY(sj_prof_vm_flag))
    sj_prof_set_flush_reason(J, SJ_PROF_FLUSH_MCODE_OS);
#endif
  lj_trace_err(J, LJ_TRERR_MCODEAL);  /* Give up. OS probably ignores hints? */
  return NULL;
}

#else

/* All memory addresses are reachable by relative jumps. */
static void *mcode_alloc(jit_State *J, size_t sz)
{
#if defined(__OpenBSD__) || defined(__NetBSD__) || LJ_TARGET_UWP
  /* Allow better executable memory allocation for OpenBSD W^X mode. */
  void *p = mcode_alloc_at(0, sz, MCPROT_RUN);
  if (p) mcode_setprot(J, p, sz, MCPROT_GEN);
#else
  void *p = mcode_alloc_at(0, sz, MCPROT_GEN);
#endif
  if (!p) {
#ifdef STARVEJIT
    if (LJ_UNLIKELY(sj_prof_vm_flag))
      sj_prof_set_flush_reason(J, SJ_PROF_FLUSH_MCODE_OS);
#endif
    lj_trace_err(J, LJ_TRERR_MCODEAL);
  }
  return p;
}

#endif

/* -- MCode area management ----------------------------------------------- */

#ifdef STARVEJIT

#define SJ_ESTUB_SLAB_SIZE	16384u

typedef struct MCFreeBlock {
  MCode *bot;
  MCode *top;
  struct MCFreeBlock *next;
} MCFreeBlock;

typedef struct MCSlab {
  MCode *area;
  MCode *usable_bot;
  MCode *usable_top;
  size_t size;
  size_t free_bytes;
  size_t max_free;
  int prot;
  uint8_t from_huge;
  MCFreeBlock *free_list;
  struct MCSlab *next;
} MCSlab;

#if LJ_TARGET_LINUX && LUAJIT_SECURITY_MCODE == 0
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
#define SJ_MCODE_HUGE_SZ	(2u * 1024u * 1024u)

typedef struct MCHugeSuper {
  struct MCHugeSuper *next;
  MCode *base;
  size_t size;
  size_t slice_sz;
  uint32_t nslices;
  uint64_t used_mask;
} MCHugeSuper;

static MCode *mcode_alloc_huge_super(jit_State *J)
{
  const size_t hsz = SJ_MCODE_HUGE_SZ;
  const uintptr_t mask = (uintptr_t)(hsz - 1u);
#ifdef LJ_TARGET_JUMPRANGE
  uintptr_t hmin, hmax, hint;
  int i = 0, j;
  if (!J->mcmin)
    mcode_setrange(J, (uintptr_t)(void *)lj_vm_exit_handler);
  else if (!J->mcmax)
    return NULL;
  hmin = (J->mcmin + mask) & ~mask;
  hmax = J->mcmax & ~mask;
  if (hmax <= hmin || hmax - hmin < hsz)
    return NULL;
  {
    MCHugeSuper *last = J2GG(J)->sj_mchuge;
    if (last && (uintptr_t)last->base >= hmin + hsz)
      hint = (uintptr_t)last->base - hsz;
    else if (J->mcarea && (((uintptr_t)J->mcarea & ~mask) >= hmin + hsz))
      hint = ((uintptr_t)J->mcarea & ~mask) - hsz;
    else
      goto probe;
  }
  for (i = 0; i < 16; i++) {
    void *p;
    if (hint >= hmin && hint + hsz <= hmax) {
      p = mcode_alloc_at(hint, hsz, MCPROT_GEN);
      if (p) {
        if (((uintptr_t)p & mask) == 0 && mcode_inrange(J, (uintptr_t)p, hsz))
          return (MCode *)p;
        mcode_free(p, hsz);
      }
      /* Over-allocate 4 MB at hint and trim to exact 2 MB alignment in range. */
      p = mcode_alloc_at(hint, hsz * 2u, MCPROT_GEN);
      if (p) {
        uintptr_t raddr = (uintptr_t)p;
        uintptr_t aaddr = (raddr + mask) & ~mask;
        if (mcode_inrange(J, aaddr, hsz)) {
          size_t head = (size_t)(aaddr - raddr);
          size_t tail = (hsz * 2u) - head - hsz;
          if (head) munmap(p, head);
          if (tail) munmap((char *)aaddr + hsz, tail);
          return (MCode *)aaddr;
        }
        mcode_free(p, hsz * 2u);
      }
    }
  probe:
    j = 0;
    do {
      hint = hmin + ((lj_prng_u64(&J2G(J)->prng) & MCODE_RANGE64) & ~mask);
      if (++j > 15) return NULL;
    } while (!(hint >= hmin && hint + hsz <= hmax));
  }
  return NULL;
#else
  void *p = mcode_alloc_at(0, hsz * 2u, MCPROT_GEN);
  if (!p) return NULL;
  {
    uintptr_t raddr = (uintptr_t)p;
    uintptr_t aaddr = (raddr + mask) & ~mask;
    size_t head = (size_t)(aaddr - raddr);
    size_t tail = (hsz * 2u) - head - hsz;
    if (head) munmap(p, head);
    if (tail) munmap((char *)aaddr + hsz, tail);
    return (MCode *)aaddr;
  }
#endif
}

static MCode *mcode_huge_alloc_slice(jit_State *J, size_t sz)
{
  GG_State *GG = J2GG(J);
  MCHugeSuper *hs;
  uint32_t nslices;
  if (sz < 32768u || sz > SJ_MCODE_HUGE_SZ || (SJ_MCODE_HUGE_SZ % sz) != 0)
    return NULL;
  nslices = (uint32_t)(SJ_MCODE_HUGE_SZ / sz);
  if (nslices == 0 || nslices > 64u)
    return NULL;
  for (hs = GG->sj_mchuge; hs != NULL; hs = hs->next) {
    uint64_t full = (nslices == 64u) ? ~(uint64_t)0 : (((uint64_t)1 << nslices) - 1u);
    if (hs->slice_sz == sz && hs->used_mask != full) {
      uint32_t bit = 0;
      while (bit < nslices && (hs->used_mask & ((uint64_t)1 << bit)))
        bit++;
      if (bit < nslices) {
        hs->used_mask |= ((uint64_t)1 << bit);
        return (MCode *)((char *)hs->base + (size_t)bit * sz);
      }
    }
  }
  {
    MCode *base = mcode_alloc_huge_super(J);
    if (!base) return NULL;
    hs = (MCHugeSuper *)malloc(sizeof(MCHugeSuper));
    if (!hs) {
      mcode_free(base, SJ_MCODE_HUGE_SZ);
      return NULL;
    }
    (void)madvise(base, SJ_MCODE_HUGE_SZ, MADV_HUGEPAGE);
    (void)madvise(base, SJ_MCODE_HUGE_SZ, MADV_POPULATE_WRITE);
    hs->base = base;
    hs->size = SJ_MCODE_HUGE_SZ;
    hs->slice_sz = sz;
    hs->nslices = nslices;
    hs->used_mask = 1u;
    hs->next = GG->sj_mchuge;
    GG->sj_mchuge = hs;
    return base;
  }
}

static void mcode_huge_release_slice(jit_State *J, MCode *area)
{
  MCHugeSuper *hs;
  uintptr_t addr = (uintptr_t)area;
  for (hs = J2GG(J)->sj_mchuge; hs != NULL; hs = hs->next) {
    uintptr_t lo = (uintptr_t)hs->base;
    if (addr >= lo && addr < lo + hs->size) {
      uint32_t bit = (uint32_t)((addr - lo) / hs->slice_sz);
      if (bit < hs->nslices)
        hs->used_mask &= ~((uint64_t)1 << bit);
      return;
    }
  }
}

static void mcode_huge_free_all(jit_State *J)
{
  GG_State *GG = J2GG(J);
  MCHugeSuper *hs = GG->sj_mchuge;
  GG->sj_mchuge = NULL;
  while (hs != NULL) {
    MCHugeSuper *next = hs->next;
    mcode_free(hs->base, hs->size);
    free(hs);
    hs = next;
  }
}
#endif

static void mcode_slab_protect(jit_State *J, MCSlab *slab, int prot)
{
#if LUAJIT_SECURITY_MCODE != 0
  if (slab->prot != prot) {
    mcode_setprot(J, slab->area, slab->size, prot);
    slab->prot = prot;
    if (slab->area == J->mcarea)
      J->mcprot = prot;
  }
#else
  UNUSED(J); UNUSED(slab); UNUSED(prot);
#endif
}

static void mcode_slab_recalc_max(MCSlab *slab)
{
  size_t mx = 0;
  MCFreeBlock *b;
  for (b = slab->free_list; b; b = b->next) {
    size_t sz = (size_t)((char *)b->top - (char *)b->bot);
    if (sz > mx) mx = sz;
  }
  slab->max_free = mx;
}

static void mcode_slab_free_range(jit_State *J, MCSlab *slab,
                                  MCode *bot, MCode *top)
{
  MCFreeBlock *prev = NULL, *cur = slab->free_list, *merged;
  size_t add_sz, msz;
  if (bot >= top) return;
  lj_assertJ(bot >= slab->usable_bot && top <= slab->usable_top,
             "MCode free range outside slab");
  add_sz = (size_t)((char *)top - (char *)bot);
  while (cur && cur->bot < bot) {
    prev = cur;
    cur = cur->next;
  }
  lj_assertJ(!prev || prev->top <= bot, "MCode free block overlaps prev");
  lj_assertJ(!cur || top <= cur->bot, "MCode free block overlaps next");

  if (prev && prev->top == bot && cur && top == cur->bot) {
    prev->top = cur->top;
    prev->next = cur->next;
    free(cur);
    merged = prev;
  } else if (prev && prev->top == bot) {
    prev->top = top;
    merged = prev;
  } else if (cur && top == cur->bot) {
    cur->bot = bot;
    merged = cur;
  } else {
    MCFreeBlock *n = (MCFreeBlock *)malloc(sizeof(MCFreeBlock));
    if (!n) return;
    n->bot = bot;
    n->top = top;
    n->next = cur;
    if (prev) prev->next = n;
    else slab->free_list = n;
    merged = n;
  }
  slab->free_bytes += add_sz;
  J->sj_mcfree_bytes += add_sz;
  msz = (size_t)((char *)merged->top - (char *)merged->bot);
  if (msz > slab->max_free)
    slab->max_free = msz;
}

static MCSlab *mcode_allocarea_slab(jit_State *J)
{
  MCode *oldarea = J->mcarea;
  size_t sz = (size_t)J->param[JIT_P_sizemcode] << 10;
  MCode *area = NULL;
  uint8_t from_huge = 0;
  MCode *ubot, *utop;
  MCSlab *slab;
  MCFreeBlock *blk;
  size_t usz;

#if LJ_TARGET_LINUX && LUAJIT_SECURITY_MCODE == 0
  area = mcode_huge_alloc_slice(J, sz);
  if (area)
    from_huge = 1;
#endif
  if (!area)
    area = (MCode *)mcode_alloc(J, sz);

  slab = (MCSlab *)malloc(sizeof(MCSlab));
  blk = (MCFreeBlock *)malloc(sizeof(MCFreeBlock));
  if (!slab || !blk) {
    free(slab);
    free(blk);
#if LJ_TARGET_LINUX && LUAJIT_SECURITY_MCODE == 0
    if (from_huge)
      mcode_huge_release_slice(J, area);
    else
#endif
      mcode_free(area, sz);
    lj_trace_err(J, LJ_TRERR_MCODEAL);
  }

  ((MCLink *)area)->next = oldarea;
  ((MCLink *)area)->size = sz;
  ubot = (MCode *)lj_err_register_mcode(area, sz, (uint8_t *)area + sizeof(MCLink));
  utop = (MCode *)((char *)area + sz);
  usz = (size_t)((char *)utop - (char *)ubot);

  J->mcarea = area;
  J->szmcarea = sz;
  J->mcprot = MCPROT_GEN;
  J->mctop = utop;
  J->mcbot = ubot;
  J->szallmcarea += sz;

  blk->bot = ubot;
  blk->top = utop;
  blk->next = NULL;

  slab->area = area;
  slab->usable_bot = ubot;
  slab->usable_top = utop;
  slab->size = sz;
  slab->free_bytes = usz;
  slab->max_free = usz;
  slab->prot = MCPROT_GEN;
  slab->from_huge = from_huge;
  slab->free_list = blk;
  slab->next = J->sj_mcslabs;
  J->sj_mcslabs = slab;
  J->sj_mcfree_bytes += usz;
  return slab;
}

/* Dedicated 16 KB exit-stub slab helpers. */
MCode *lj_mcode_estub_begin(jit_State *J)
{
  if (!J->sj_estub_area) {
    MCode *p = (MCode *)mcode_alloc(J, SJ_ESTUB_SLAB_SIZE);
    J->sj_estub_area = p;
    J->sj_estub_cur = p;
    J->sj_estub_end = (MCode *)((char *)p + SJ_ESTUB_SLAB_SIZE);
    J->sj_estub_size = SJ_ESTUB_SLAB_SIZE;
  } else {
    mcode_setprot(J, J->sj_estub_area, J->sj_estub_size, MCPROT_GEN);
  }
  return J->sj_estub_cur;
}

void lj_mcode_estub_end(jit_State *J, MCode *start)
{
  lj_mcode_sync(start, J->sj_estub_cur);
  mcode_setprot(J, J->sj_estub_area, J->sj_estub_size, MCPROT_RUN);
}

/* Return an exact MCode range [ptr, ptr + sz) to its slab's coalesced free list. */
size_t lj_mcode_free_block(jit_State *J, MCode *ptr, MSize sz)
{
  MCSlab *slab;
  uintptr_t addr;
  if (!ptr || sz == 0) return 0;
  addr = (uintptr_t)ptr;
  for (slab = J->sj_mcslabs; slab; slab = slab->next) {
    if (addr >= (uintptr_t)slab->usable_bot &&
        addr + sz <= (uintptr_t)slab->usable_top) {
      size_t usable_sz = (size_t)((char *)slab->usable_top - (char *)slab->usable_bot);
#if defined(LUA_USE_ASSERT) && LJ_TARGET_X86ORX64
      {
        int oldprot = slab->prot;
        if (oldprot != MCPROT_GEN)
          mcode_slab_protect(J, slab, MCPROT_GEN);
        memset(ptr, 0xCC, sz);
        lj_mcode_sync(ptr, (MCode *)((char *)ptr + sz));
        if (oldprot != MCPROT_GEN)
          mcode_slab_protect(J, slab, oldprot);
      }
#endif
      mcode_slab_free_range(J, slab, ptr, (MCode *)((char *)ptr + sz));
      if (slab->free_bytes == usable_sz)
        J->sj_mc_has_empty = 1;
      return (size_t)sz;
    }
  }
  lj_assertJ(0, "MCode block not found in any slab");
  return 0;
}

int lj_mcode_has_block(jit_State *J, size_t need)
{
  MCSlab *slab;
  for (slab = J->sj_mcslabs; slab; slab = slab->next) {
    if (slab->max_free >= need)
      return 1;
  }
  return 0;
}

static void mcode_find_best_block(jit_State *J, size_t min_sz,
                                  MCSlab **out_slab,
                                  MCFreeBlock **out_prev,
                                  MCFreeBlock **out_blk)
{
  MCSlab *slab, *best_slab = NULL;
  MCFreeBlock *best_prev = NULL, *best_blk = NULL;
  size_t best_sz = ~(size_t)0;

  for (slab = J->sj_mcslabs; slab; slab = slab->next) {
    MCFreeBlock *prev = NULL, *b;
    if (slab->max_free < min_sz) continue;
    for (b = slab->free_list; b; prev = b, b = b->next) {
      size_t sz = (size_t)((char *)b->top - (char *)b->bot);
      if (sz >= min_sz && sz < best_sz) {
        best_sz = sz;
        best_slab = slab;
        best_prev = prev;
        best_blk = b;
        if (sz == min_sz) goto found;
      }
    }
  }
found:
  *out_slab = best_slab;
  *out_prev = best_prev;
  *out_blk = best_blk;
}

static void mcode_find_largest_block(jit_State *J, size_t min_sz,
                                     MCSlab **out_slab,
                                     MCFreeBlock **out_prev,
                                     MCFreeBlock **out_blk)
{
  MCSlab *slab, *best_slab = NULL;
  MCFreeBlock *best_prev = NULL, *best_blk = NULL;
  size_t best_sz = 0;

  for (slab = J->sj_mcslabs; slab; slab = slab->next) {
    MCFreeBlock *prev = NULL, *b;
    if (slab->max_free < min_sz || slab->max_free <= best_sz) continue;
    for (b = slab->free_list; b; prev = b, b = b->next) {
      size_t sz = (size_t)((char *)b->top - (char *)b->bot);
      if (sz >= min_sz && sz > best_sz) {
        best_sz = sz;
        best_slab = slab;
        best_prev = prev;
        best_blk = b;
      }
    }
  }
  *out_slab = best_slab;
  *out_prev = best_prev;
  *out_blk = best_blk;
}

/* Free all MCode areas (regular slabs + dedicated exit-stub slab). */
void lj_mcode_free(jit_State *J)
{
  MCSlab *slab = J->sj_mcslabs;
  J->sj_mcslabs = NULL;
  J->sj_mcres_slab = NULL;
  J->sj_mcres_bot_orig = NULL;
  J->sj_mcres_bot = NULL;
  J->sj_mcres_top_orig = NULL;
  J->sj_mcres_minneed = 0;
  J->sj_mcfree_bytes = 0;
  J->sj_mc_has_empty = 0;
  J->mcarea = NULL;
  J->szmcarea = 0;
  J->szallmcarea = 0;
  while (slab) {
    MCSlab *next = slab->next;
    MCFreeBlock *blk = slab->free_list;
    while (blk) {
      MCFreeBlock *bnext = blk->next;
      free(blk);
      blk = bnext;
    }
    lj_err_deregister_mcode(slab->area, slab->size,
                            (uint8_t *)slab->area + sizeof(MCLink));
    if (!slab->from_huge)
      mcode_free(slab->area, slab->size);
    free(slab);
    slab = next;
  }
#if LJ_TARGET_LINUX && LUAJIT_SECURITY_MCODE == 0
  mcode_huge_free_all(J);
#endif
  if (J->sj_estub_area) {
    mcode_free(J->sj_estub_area, J->sj_estub_size);
    J->sj_estub_area = NULL;
    J->sj_estub_cur = NULL;
    J->sj_estub_end = NULL;
    J->sj_estub_size = 0;
  }
}

/* Unmap regular slabs whose coalesced free block spans the full usable slab
** (keeping at least one slab allocated and optionally `keep_empty` empty slabs
** warm to avoid mmap/munmap thrash).
** Returns 1 if any full OS slab was unmapped.
*/
static int mcode_reclaim_impl(jit_State *J, int keep_empty)
{
  int reclaimed = 0;
  MCSlab *prev = NULL, *slab = J->sj_mcslabs;

  while (slab) {
    MCSlab *next = slab->next;
    size_t usable_sz = (size_t)((char *)slab->usable_top - (char *)slab->usable_bot);
    int is_empty = (slab != J->sj_mcres_slab) &&
                   (slab->free_bytes == usable_sz) &&
                   (J->sj_mcslabs->next != NULL);
    int can_unmap = is_empty;
    if (is_empty && keep_empty > 0) {
      keep_empty--;
      can_unmap = 0;
    }
    if (can_unmap) {
#ifdef LUA_USE_ASSERT
      {
        uint32_t g;
        uintptr_t base = (uintptr_t)slab->area;
        uintptr_t end = base + slab->size;
        for (g = 0; g < LJ_MAX_EXITSTUBGR; g++) {
          uintptr_t eg = (uintptr_t)J->exitstubgroup[g];
          lj_assertJ(!(eg >= base && eg < end),
                     "exitstubgroup inside regular MCode slab");
        }
      }
#endif
      MCode *area = slab->area;
      MCode *next_area = ((MCLink *)area)->next;
      size_t sz = slab->size;
      MCFreeBlock *blk = slab->free_list;

      if (prev) {
        MCode *parea = lj_mcode_patch(J, prev->area, 0);
        ((MCLink *)prev->area)->next = next_area;
        lj_mcode_patch(J, parea, 1);
        prev->next = next;
      } else {
        J->sj_mcslabs = next;
        J->mcarea = next->area;
        J->szmcarea = next->size;
        J->mcprot = next->prot;
      }
      J->szallmcarea -= sz;
      J->sj_mcfree_bytes -= slab->free_bytes;
      while (blk) {
        MCFreeBlock *bnext = blk->next;
        free(blk);
        blk = bnext;
      }
      lj_err_deregister_mcode(area, sz, (uint8_t *)area + sizeof(MCLink));
#if LJ_TARGET_LINUX && LUAJIT_SECURITY_MCODE == 0
      if (slab->from_huge)
        mcode_huge_release_slice(J, area);
      else
#endif
        mcode_free(area, sz);
      free(slab);
      reclaimed = 1;
    } else {
      prev = slab;
    }
    slab = next;
  }
  return reclaimed;
}

int lj_mcode_reclaim(jit_State *J)
{
  J->sj_mc_has_empty = 0;
  return mcode_reclaim_impl(J, 0);
}

/* -- MCode transactions -------------------------------------------------- */

/* Reserve a contiguous free MCode block >= needed bytes (sub-slab aware). */
MCode *lj_mcode_reserve(jit_State *J, MCode **lim)
{
  size_t sizemcode = (size_t)J->param[JIT_P_sizemcode] << 10;
  size_t maxmcode = (size_t)J->param[JIT_P_maxmcode] << 10;
  size_t req = J->sj_mcres_minneed;
  MCSlab *best_slab = NULL;
  MCFreeBlock *best_prev = NULL, *best_blk = NULL;
  size_t bsz;

  lj_assertJ(J->sj_mcres_slab == NULL, "nested mcode reserve");
  if (LJ_UNLIKELY(J->sj_mc_has_empty)) {
    J->sj_mc_has_empty = 0;
    mcode_reclaim_impl(J, 1);
  }
  if (req == 0) {
    size_t nins = (J->cur.nins > REF_FIRST) ? (size_t)(J->cur.nins - REF_FIRST) : 16u;
    req = nins * 16u + 1024u;
    if (sizemcode > 512u && req > sizemcode - 512u)
      req = sizemcode - 512u;
  }

  mcode_find_best_block(J, req, &best_slab, &best_prev, &best_blk);
  if (!best_blk) {
    if (!J->sj_mcslabs || J->szallmcarea + sizemcode <= maxmcode) {
      mcode_allocarea_slab(J);
      mcode_find_best_block(J, req, &best_slab, &best_prev, &best_blk);
    } else {
      while (!best_blk && J->sj_evict_retry < 3 && lj_trace_evict_cold(J, 1)) {
        J->sj_evict_retry++;
        mcode_find_best_block(J, req, &best_slab, &best_prev, &best_blk);
        if (!best_blk && J->szallmcarea + sizemcode <= maxmcode) {
          mcode_allocarea_slab(J);
          mcode_find_best_block(J, req, &best_slab, &best_prev, &best_blk);
        }
      }
    }
  }
  if (!best_blk && J->sj_mcres_minneed == 0) {
    /* Heuristic size estimate exceeded largest hole; try the largest available
    ** hole (>= 384 B) before giving up.
    */
    mcode_find_largest_block(J, 384u, &best_slab, &best_prev, &best_blk);
  }
  if (!best_blk) {
    J->sj_mcres_minneed = 0;
    if (LJ_UNLIKELY(sj_prof_vm_flag))
      sj_prof_set_flush_reason(J, SJ_PROF_FLUSH_MCODE_FULL);
    lj_trace_err(J, LJ_TRERR_MCODEAL);
  }

  bsz = (size_t)((char *)best_blk->top - (char *)best_blk->bot);
  if (best_prev) best_prev->next = best_blk->next;
  else best_slab->free_list = best_blk->next;
  best_slab->free_bytes -= bsz;
  J->sj_mcfree_bytes -= bsz;
  if (bsz == best_slab->max_free)
    mcode_slab_recalc_max(best_slab);

  J->sj_mcres_slab = best_slab;
  J->sj_mcres_bot_orig = best_blk->bot;
  J->sj_mcres_bot = best_blk->bot;
  J->sj_mcres_top_orig = best_blk->top;
  free(best_blk);

  mcode_slab_protect(J, best_slab, MCPROT_GEN);
  *lim = J->sj_mcres_bot;
  return J->sj_mcres_top_orig;
}

/* Commit the top (and optional bottom k64 pool) of the reserved MCode block. */
void lj_mcode_commit(jit_State *J, MCode *top)
{
  MCSlab *slab = J->sj_mcres_slab;
  lj_assertJ(slab != NULL, "mcode commit without reservation");
  lj_assertJ(top >= J->sj_mcres_bot && top <= J->sj_mcres_top_orig,
             "bad mcode commit top");
  if (J->sj_mcres_bot > J->sj_mcres_bot_orig) {
    J->cur.sj_mcode_kbot = J->sj_mcres_bot_orig;
    J->cur.sj_mcode_kbot_sz =
      (MSize)((char *)J->sj_mcres_bot - (char *)J->sj_mcres_bot_orig);
  } else {
    J->cur.sj_mcode_kbot = NULL;
    J->cur.sj_mcode_kbot_sz = 0;
  }
  mcode_slab_free_range(J, slab, J->sj_mcres_bot, top);
  mcode_slab_protect(J, slab, MCPROT_RUN);
  J->sj_mcres_slab = NULL;
  J->sj_mcres_bot_orig = NULL;
  J->sj_mcres_bot = NULL;
  J->sj_mcres_top_orig = NULL;
  J->sj_mcres_minneed = 0;
}

/* Abort the active MCode reservation and return the entire block to its slab. */
void lj_mcode_abort(jit_State *J)
{
  MCSlab *slab = J->sj_mcres_slab;
  if (slab) {
    mcode_slab_free_range(J, slab, J->sj_mcres_bot_orig, J->sj_mcres_top_orig);
    mcode_slab_protect(J, slab, MCPROT_RUN);
    J->sj_mcres_slab = NULL;
    J->sj_mcres_bot_orig = NULL;
    J->sj_mcres_bot = NULL;
    J->sj_mcres_top_orig = NULL;
  }
}

/* Set/reset protection to allow patching of MCode areas. */
MCode *lj_mcode_patch(jit_State *J, MCode *ptr, int finish)
{
#if LUAJIT_SECURITY_MCODE == 0
  UNUSED(J); UNUSED(ptr); UNUSED(finish);
  return NULL;
#else
  MCSlab *slab;
  if (finish) {
    if (J->sj_mcres_slab && J->sj_mcres_slab->area == ptr)
      return NULL;  /* Keep active reservation writable until commit/abort. */
    for (slab = J->sj_mcslabs; slab; slab = slab->next) {
      if (slab->area == ptr) {
        mcode_slab_protect(J, slab, MCPROT_RUN);
        return NULL;
      }
    }
    mcode_setprot(J, ptr, ((MCLink *)ptr)->size, MCPROT_RUN);
    return NULL;
  } else {
    uintptr_t addr = (uintptr_t)ptr;
    if (J->sj_mcres_slab) {
      uintptr_t base = (uintptr_t)J->sj_mcres_slab->area;
      if (addr >= base && addr < base + J->sj_mcres_slab->size) {
        mcode_slab_protect(J, J->sj_mcres_slab, MCPROT_GEN);
        return J->sj_mcres_slab->area;
      }
    }
    for (slab = J->sj_mcslabs; slab; slab = slab->next) {
      uintptr_t base = (uintptr_t)slab->area;
      if (addr >= base && addr < base + slab->size) {
        mcode_slab_protect(J, slab, MCPROT_GEN);
        return slab->area;
      }
    }
    lj_assertJ(0, "broken MCode area chain");
    return NULL;
  }
#endif
}

/* Limit of MCode reservation reached. */
void lj_mcode_limiterr(jit_State *J, size_t need)
{
  size_t sizemcode, maxmcode, failed_sz, req;
  failed_sz = J->sj_mcres_slab
    ? (size_t)((char *)J->sj_mcres_top_orig - (char *)J->sj_mcres_bot_orig) : 0;
  lj_mcode_abort(J);
  sizemcode = (size_t)J->param[JIT_P_sizemcode] << 10;
  maxmcode = (size_t)J->param[JIT_P_maxmcode] << 10;
  req = need * sizeof(MCode);
  if (req > sizemcode) {
    J->sj_mcres_minneed = 0;
    lj_trace_err(J, LJ_TRERR_MCODEOV);  /* Too long for any area. */
  }
  if (failed_sz > 0 && req <= failed_sz) {
    size_t max_usable = (sizemcode > 512u) ? (sizemcode - 256u) : sizemcode;
    if (failed_sz >= max_usable) {
      J->sj_mcres_minneed = 0;
      lj_trace_err(J, LJ_TRERR_MCODEOV);
    }
    req = failed_sz + 512u;
    if (req > max_usable) req = max_usable;
  }
  if (req < J->sj_mcres_minneed)
    req = J->sj_mcres_minneed;

  /* 1. Retry immediately if any slab already holds a block >= req. */
  if (lj_mcode_has_block(J, req)) {
    J->sj_mcres_minneed = req;
    lj_trace_err(J, LJ_TRERR_MCODELM);
  }
  /* 2. Allocate a fresh slab if under maxmcode budget. */
  if (J->szallmcarea + sizemcode <= maxmcode) {
    MCSlab *ns = mcode_allocarea_slab(J);
    mcode_slab_protect(J, ns, MCPROT_RUN);
    J->sj_mcres_minneed = req;
    lj_trace_err(J, LJ_TRERR_MCODELM);
  }
  /* 3. Selective cold-trace eviction -> sub-slab reuse or full-slab reclaim. */
  while (J->sj_evict_retry < 3 && lj_trace_evict_cold(J, 1)) {
    J->sj_evict_retry++;
    if (lj_mcode_has_block(J, req)) {
      J->sj_mcres_minneed = req;
      lj_trace_err(J, LJ_TRERR_MCODELM);
    }
    if (J->szallmcarea + sizemcode <= maxmcode) {
      MCSlab *ns = mcode_allocarea_slab(J);
      mcode_slab_protect(J, ns, MCPROT_RUN);
      J->sj_mcres_minneed = req;
      lj_trace_err(J, LJ_TRERR_MCODELM);
    }
  }
  J->sj_mcres_minneed = 0;
  if (LJ_UNLIKELY(sj_prof_vm_flag))
    sj_prof_set_flush_reason(J, SJ_PROF_FLUSH_MCODE_FULL);
  lj_trace_err(J, LJ_TRERR_MCODEAL);
}

#else /* !STARVEJIT */

/* Allocate a new MCode area. */
static void mcode_allocarea(jit_State *J)
{
  MCode *oldarea = J->mcarea;
  size_t sz = (size_t)J->param[JIT_P_sizemcode] << 10;
  J->mcarea = (MCode *)mcode_alloc(J, sz);
  J->szmcarea = sz;
  J->mcprot = MCPROT_GEN;
  J->mctop = (MCode *)((char *)J->mcarea + J->szmcarea);
  J->mcbot = (MCode *)((char *)J->mcarea + sizeof(MCLink));
  ((MCLink *)J->mcarea)->next = oldarea;
  ((MCLink *)J->mcarea)->size = sz;
  J->szallmcarea += sz;
  J->mcbot = (MCode *)lj_err_register_mcode(J->mcarea, sz, (uint8_t *)J->mcbot);
}

/* Free all MCode areas. */
void lj_mcode_free(jit_State *J)
{
  MCode *mc = J->mcarea;
  J->mcarea = NULL;
  J->szallmcarea = 0;
  while (mc) {
    MCode *next = ((MCLink *)mc)->next;
    size_t sz = ((MCLink *)mc)->size;
    lj_err_deregister_mcode(mc, sz, (uint8_t *)mc + sizeof(MCLink));
    mcode_free(mc, sz);
    mc = next;
  }
}

/* Reclaim MCode areas containing no live traces and no exitstub groups.
** Also resets J->mctop on the current area if it contains no live traces.
** Returns 1 if any MCode space was reclaimed.
*/
int lj_mcode_reclaim(jit_State *J)
{
  int reclaimed = 0;
  MCode *prev, *mc;
  if (!J->mcarea)
    return 0;

  /* Check if the current area holds any live trace. */
  {
    uintptr_t cbase = (uintptr_t)J->mcarea;
    uintptr_t cend = cbase + J->szmcarea;
    int has_trace = 0;
    TraceNo i;
    for (i = 1; i < J->sizetrace; i++) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        if (T->mcode) {
          uintptr_t addr = (uintptr_t)T->mcode;
          if (addr >= cbase && addr < cend) {
            has_trace = 1;
            break;
          }
        }
        {
          SJPIC *pic;
          for (pic = T->sj_pic; pic; pic = pic->next) {
            uintptr_t saddr = (uintptr_t)pic->stub;
            if (saddr >= cbase && saddr < cend) {
              has_trace = 1;
              break;
            }
          }
          if (has_trace) break;
        }
      }
    }
    if (!has_trace && J->mctop < (MCode *)cend) {
      J->mctop = (MCode *)cend;
      reclaimed = 1;
    }
  }

  /* Unlink and free older areas with no live traces and no exitstub groups. */
  prev = J->mcarea;
  mc = ((MCLink *)prev)->next;
  while (mc) {
    MCode *next = ((MCLink *)mc)->next;
    size_t sz = ((MCLink *)mc)->size;
    uintptr_t base = (uintptr_t)mc;
    uintptr_t end = base + sz;
    int in_use = 0;
    uint32_t g;
    TraceNo i;

    for (g = 0; g < LJ_MAX_EXITSTUBGR; g++) {
      uintptr_t eg = (uintptr_t)J->exitstubgroup[g];
      if (eg >= base && eg < end) {
        in_use = 1;
        break;
      }
    }
    if (!in_use) {
      for (i = 1; i < J->sizetrace; i++) {
        GCtrace *T = traceref(J, i);
        if (T && T != &J->cur) {
          if (T->mcode) {
            uintptr_t addr = (uintptr_t)T->mcode;
            if (addr >= base && addr < end) {
              in_use = 1;
              break;
            }
          }
          {
            SJPIC *pic;
            for (pic = T->sj_pic; pic; pic = pic->next) {
              uintptr_t saddr = (uintptr_t)pic->stub;
              if (saddr >= base && saddr < end) {
                in_use = 1;
                break;
              }
            }
            if (in_use) break;
          }
        }
      }
    }
    if (!in_use) {
      /* prev is mapped RX (W^X); temporarily make it writable to unlink mc. */
      MCode *parea = lj_mcode_patch(J, prev, 0);
      ((MCLink *)prev)->next = next;
      lj_mcode_patch(J, parea, 1);
      J->szallmcarea -= sz;
      lj_err_deregister_mcode(mc, sz, (uint8_t *)mc + sizeof(MCLink));
      mcode_free(mc, sz);
      reclaimed = 1;
    } else {
      prev = mc;
    }
    mc = next;
  }
  return reclaimed;
}

/* -- MCode transactions -------------------------------------------------- */

/* Reserve the remainder of the current MCode area. */
MCode *lj_mcode_reserve(jit_State *J, MCode **lim)
{
  if (!J->mcarea)
    mcode_allocarea(J);
  else
    mcode_protect(J, MCPROT_GEN);
  *lim = J->mcbot;
  return J->mctop;
}

/* Commit the top part of the current MCode area. */
void lj_mcode_commit(jit_State *J, MCode *top)
{
  J->mctop = top;
  mcode_protect(J, MCPROT_RUN);
}

/* Abort the reservation. */
void lj_mcode_abort(jit_State *J)
{
  if (J->mcarea)
    mcode_protect(J, MCPROT_RUN);
}

/* Set/reset protection to allow patching of MCode areas. */
MCode *lj_mcode_patch(jit_State *J, MCode *ptr, int finish)
{
  if (finish) {
    if (J->mcarea == ptr)
      mcode_protect(J, MCPROT_RUN);
    else
      mcode_setprot(J, ptr, ((MCLink *)ptr)->size, MCPROT_RUN);
    return NULL;
  } else {
    uintptr_t base = (uintptr_t)J->mcarea, addr = (uintptr_t)ptr;
    /* Try current area first to use the protection cache. */
    if (addr >= base && addr < base + J->szmcarea) {
      mcode_protect(J, MCPROT_GEN);
      return (MCode *)base;
    }
    /* Otherwise search through the list of MCode areas. */
    for (;;) {
      base = (uintptr_t)(((MCLink *)base)->next);
      lj_assertJ(base != 0, "broken MCode area chain");
      if (addr >= base && addr < base + ((MCLink *)base)->size) {
	mcode_setprot(J, (MCode *)base, ((MCLink *)base)->size, MCPROT_GEN);
	return (MCode *)base;
      }
    }
  }
}

/* Limit of MCode reservation reached. */
void lj_mcode_limiterr(jit_State *J, size_t need)
{
  size_t sizemcode, maxmcode;
  lj_mcode_abort(J);
  sizemcode = (size_t)J->param[JIT_P_sizemcode] << 10;
  maxmcode = (size_t)J->param[JIT_P_maxmcode] << 10;
  if (need * sizeof(MCode) > sizemcode)
    lj_trace_err(J, LJ_TRERR_MCODEOV);  /* Too long for any area. */
  if (J->szallmcarea + sizemcode > maxmcode) {
    /* Try selective cold-trace eviction & dead mcode reclamation before
    ** falling back to a global flush. Cap retries to prevent loops.
    */
    if (J->sj_evict_retry < 2 && lj_trace_evict_cold(J, 1)) {
      J->sj_evict_retry++;
      if (J->mcarea &&
          (size_t)(J->mctop - J->mcbot) >= need + 256 &&
          (size_t)(J->mctop - J->mcbot) >= (J->szmcarea >> 1)) {
        lj_trace_err(J, LJ_TRERR_MCODELM);  /* Retry in reclaimed area. */
      }
      if (J->szallmcarea + sizemcode <= maxmcode) {
        mcode_allocarea(J);
        lj_trace_err(J, LJ_TRERR_MCODELM);  /* Retry with new area. */
      }
    }
    lj_trace_err(J, LJ_TRERR_MCODEAL);
  }
  mcode_allocarea(J);
  lj_trace_err(J, LJ_TRERR_MCODELM);  /* Retry with new area. */
}

#endif /* STARVEJIT */

#endif
