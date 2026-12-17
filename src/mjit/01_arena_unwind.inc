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
#ifndef lj_err_c
struct dwarf_eh_bases { void *tbase, *dbase, *func; };
extern const void *_Unwind_Find_FDE(void *pc, struct dwarf_eh_bases *bases);
#endif
#endif
#endif

/* DWARF2 CIE + FDE template for Tier-1 functions & shared stubs:
**   Every Tier-1 function AND every shared stub executes `push rbp` on entry
**   and `pop rbp; ret` on exit (CFA = rsp + 16), EXCEPT the Direct-Bridge
**   scratch-frame region [sysv_dc_start, sysv_dc_end) inside STUB_CALL_IC
**   which shifts rsp by -48 bytes (CFA = rsp + 64):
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

  /* [24..55]: FDE (length = 28 = 0x1c, 32B total, 8-byte aligned) */
  0x1c, 0x00, 0x00, 0x00,	/* FDE length */
  0x1c, 0x00, 0x00, 0x00,	/* CIE pointer = 28 (back to offset 0) */
  0x20, 0x00, 0x00, 0x00,	/* PC begin = pcrel +32 (offset 32 -> 64) */
  0x00, 0x00, 0x00, 0x00,	/* PC range (patched at runtime: sz - 64) */
  0x00,				/* augmentation data length = 0 */
  0x04, 0x00, 0x00, 0x00, 0x00,	/* DW_CFA_advance_loc4 (sysv_dc_start - 64) */
  0x0e, 0x40,			/* DW_CFA_def_cfa_offset 64 */
  0x04, 0x00, 0x00, 0x00, 0x00,	/* DW_CFA_advance_loc4 (sysv_dc_end - sysv_dc_start) */
  0x0e, 0x10,			/* DW_CFA_def_cfa_offset 16 */
  0x00,				/* DW_CFA_nop */

  /* [56..59]: Terminator FDE (length = 0) */
  0x00, 0x00, 0x00, 0x00,

  /* [60..63]: Alignment pad to 64 bytes */
  0x90, 0x90, 0x90, 0x90
};

#define MJIT_EH_OFS_PC_RANGE	36u
#define MJIT_EH_OFS_DC_ADV1	42u
#define MJIT_EH_OFS_DC_ADV2	49u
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
#else
  uint32_t sysv_dc_start;
  uint32_t sysv_dc_end;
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
  if (!mjit_emit_arena_stubs(a) ||
      !(MJIT_EH_HEADER_SIZE < a->sysv_dc_start &&
        a->sysv_dc_start < a->sysv_dc_end &&
        a->sysv_dc_end <= (uint32_t)a->used)) {
    mjit_arena_free_mem(mem, sz);
    free(a);
    return NULL;
  }
  {
    uint32_t pc_range = (uint32_t)(sz - MJIT_EH_HEADER_SIZE);
    uint32_t adv1 = a->sysv_dc_start - MJIT_EH_HEADER_SIZE;
    uint32_t adv2 = a->sysv_dc_end - a->sysv_dc_start;
    memcpy(mem, mjit_eh_template, MJIT_EH_HEADER_SIZE);
    memcpy(mem + MJIT_EH_OFS_PC_RANGE, &pc_range, sizeof(pc_range));
    memcpy(mem + MJIT_EH_OFS_DC_ADV1, &adv1, sizeof(adv1));
    memcpy(mem + MJIT_EH_OFS_DC_ADV2, &adv2, sizeof(adv2));
  }
#if LJ_UNWIND_EXT
  __register_frame(mem);
  a->eh_registered = 1;
#ifdef LUA_USE_ASSERT
  {
    struct dwarf_eh_bases ehb;
    lj_assertX(_Unwind_Find_FDE(mem + MJIT_EH_HEADER_SIZE + 1, &ehb),
               "bad MJIT DWARF unwind table registration");
    lj_assertX(_Unwind_Find_FDE(mem + a->sysv_dc_start + 1, &ehb),
               "bad MJIT DWARF unwind table (dc)");
  }
#endif
#endif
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

