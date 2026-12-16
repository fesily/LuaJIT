/* ---- Tunable limits ----------------------------------------------------- */

#define SJ_PROF_MAX_THREADS     64
#define SJ_PROF_MAX_DEPTH       128
#define SJ_PROF_MAX_STRINGS     65536u
#define SJ_PROF_STR_BUCKETS     131072u  /* Power of 2, > 2 * MAX_STRINGS */
#define SJ_PROF_STR_CHUNK_SZ    65536u
#define SJ_PROF_ZSTAT_SLOTS     2048u    /* Power of 2 per thread */
#define SJ_PROF_STATIC_CACHE    512u     /* Power of 2 per thread */
#define SJ_PROF_DYN_CACHE       256u     /* Power of 2 per thread */
#define SJ_PROF_AZONE_SLOTS     1024u    /* Power of 2 async timer zones */
#define SJ_PROF_ABORT_SLOTS     2048u    /* Power of 2 abort hotspots */
#define SJ_PROF_TEXIT_SLOTS     8192u    /* Power of 2 trace exit hotspots */
#define SJ_PROF_MAX_SAMPLE_DEPTH 64
#define SJ_PROF_MAX_TRACES      65536u
#define SJ_PROF_MAX_ABORT_INSTANTS 50000u
#define SJ_PROF_DEFAULT_MAX_EVENTS 1000000u
#define SJ_PROF_MAX_EVENTS_LIMIT   20000000u
#define SJ_PROF_DEFAULT_SAMPLE_US  1000u
#define SJ_PROF_MIN_SAMPLE_US      100u
#define SJ_PROF_MAX_SAMPLE_US      10000000u
#define SJ_PROF_MAX_SAMPLES     524288u
#define SJ_PROF_MAX_FRAMES      65536u
#define SJ_PROF_DEFAULT_ALLOC_BYTES 65536u
#define SJ_PROF_MIN_ALLOC_BYTES     1024u
#define SJ_PROF_MAX_ALLOC_BYTES     (16u * 1024u * 1024u)
#define SJ_PROF_MAX_ALLOC_SAMPLES   262144u
#define SJ_PROF_MAX_REC_SPANS       65536u
#define SJ_PROF_MAX_EVICT_DIAGS     4096u
#define SJ_PROF_MAX_FLUSH_DIAGS     1024u

/* ---- Global hot-path flags ---------------------------------------------- */

LJ_DATADEF volatile uint32_t sj_prof_active_flag = 0;
LJ_DATADEF volatile uint32_t sj_prof_vm_flag = 0;
LJ_DATADEF volatile uint32_t sj_prof_alloc_flag = 0;
LJ_DATADEF global_State *sj_prof_alloc_g = NULL;
LJ_STATIC_ASSERT(SJ_PROF_ALLOC_TAB == 1);

/* ---- Platform primitives (clocks, locks, TLS, atomics) ------------------ */

#define sj_load_acq(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define sj_store_rel(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define sj_inc_seq(p)      __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define sj_dec_seq(p)      __atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST)
#define sj_inc_rlx(p)      __atomic_add_fetch((p), 1, __ATOMIC_RELAXED)
#define sj_fence_rel()     __atomic_thread_fence(__ATOMIC_RELEASE)
#define sj_fence_acq()     __atomic_thread_fence(__ATOMIC_ACQUIRE)

#ifdef _WIN32

typedef CRITICAL_SECTION sj_mutex_t;
typedef BOOL (WINAPI *sj_qtct_fn)(HANDLE, PULONG64);
static LONG volatile g_win_init_state = 0;
static DWORD g_tls_idx = TLS_OUT_OF_INDEXES;
static uint64_t g_qpc_freq = 0;
static sj_qtct_fn g_pQueryThreadCycleTime = NULL;
static uint64_t g_win_cyc_to_ns_fp32 = 0; /* Fixed-point (ns << 32) / cycles */
static uint8_t g_win_cpu_coarse = 0;
static sj_mutex_t g_reg_lock;
static sj_mutex_t g_str_lock;

static inline uint64_t sj_wall_ns_raw(void)
{
  LARGE_INTEGER li;
  QueryPerformanceCounter(&li);
  return (uint64_t)(((__uint128_t)(uint64_t)li.QuadPart * 1000000000ULL) / g_qpc_freq);
}

static void sj_win_calibrate_cpu_clock(void)
{
  HMODULE k32 = GetModuleHandleA("kernel32.dll");
  if (k32) {
    FARPROC fp = GetProcAddress(k32, "QueryThreadCycleTime");
    memcpy(&g_pQueryThreadCycleTime, &fp, sizeof(fp));
  }
  if (!g_pQueryThreadCycleTime) {
    g_win_cpu_coarse = 1;
    return;
  }
  HANDLE hth = GetCurrentThread();
  ULONG64 c0 = 0, c1 = 0;
  if (!g_pQueryThreadCycleTime(hth, &c0)) {
    g_pQueryThreadCycleTime = NULL;
    g_win_cpu_coarse = 1;
    return;
  }
  /* Fast bailout if Wine/Proton stub always returns 0 (<50us). */
  volatile uint64_t sink = 0;
  uint32_t i;
  for (i = 0; i < 4096u; i++) sink += (uint64_t)i * 2654435761ULL;
  if (!g_pQueryThreadCycleTime(hth, &c1) || c1 <= c0) {
    g_pQueryThreadCycleTime = NULL;
    g_win_cpu_coarse = 1;
    return;
  }
  /* Run 3 short (~500us) probes: a 10ms-quantized clock fails >=2 of 3. */
  uint64_t best_ratio_fp32 = 0;
  int ok_probes = 0, p;
  for (p = 0; p < 3; p++) {
    uint64_t w0 = sj_wall_ns_raw();
    ULONG64 pc0 = 0, pc1 = 0;
    if (!g_pQueryThreadCycleTime(hth, &pc0)) break;
    uint64_t w1 = w0;
    uint32_t iter;
    for (iter = 0; iter < 5000000u; iter++) {
      sink += (uint64_t)iter * 11400714819323198485ULL;
      if ((iter & 255u) == 255u) {
        w1 = sj_wall_ns_raw();
        if (w1 >= w0 + 500000ULL) break;
      }
    }
    if (!g_pQueryThreadCycleTime(hth, &pc1)) break;
    w1 = sj_wall_ns_raw();
    uint64_t dw = (w1 > w0) ? (w1 - w0) : 0;
    uint64_t dc = (pc1 > pc0) ? (uint64_t)(pc1 - pc0) : 0;
    if (dw >= 200000ULL && dc >= 50000ULL) {
      uint64_t ratio = (uint64_t)(((__uint128_t)dw << 32) / dc);
      if (ratio > 0 && (best_ratio_fp32 == 0 || ratio < best_ratio_fp32))
        best_ratio_fp32 = ratio;
      ok_probes++;
    }
  }
  (void)sink;
  if (ok_probes == 3 && best_ratio_fp32 > 0) {
    g_win_cyc_to_ns_fp32 = best_ratio_fp32;
    g_win_cpu_coarse = 0;
  } else {
    g_pQueryThreadCycleTime = NULL;
    g_win_cpu_coarse = 1;
  }
}

static void sj_platform_init(void)
{
  if (__atomic_load_n(&g_win_init_state, __ATOMIC_ACQUIRE) == 2)
    return;
  if (InterlockedCompareExchange(&g_win_init_state, 1, 0) == 0) {
    LARGE_INTEGER li;
    QueryPerformanceFrequency(&li);
    g_qpc_freq = (li.QuadPart > 0) ? (uint64_t)li.QuadPart : 10000000ULL;
    sj_win_calibrate_cpu_clock();
    g_tls_idx = TlsAlloc();
    InitializeCriticalSection(&g_reg_lock);
    InitializeCriticalSection(&g_str_lock);
    __atomic_store_n(&g_win_init_state, 2, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&g_win_init_state, __ATOMIC_ACQUIRE) != 2)
      SwitchToThread();
  }
}

static inline void sj_mutex_lock(sj_mutex_t *m)   { EnterCriticalSection(m); }
static inline void sj_mutex_unlock(sj_mutex_t *m) { LeaveCriticalSection(m); }
static inline void sj_cpu_yield(void)             { SwitchToThread(); }

static inline int sj_prof_cpu_is_coarse(void)
{
  return g_win_cpu_coarse != 0;
}

static inline uint64_t sj_wall_ns(void)
{
  if (LJ_UNLIKELY(__atomic_load_n(&g_win_init_state, __ATOMIC_ACQUIRE) != 2))
    sj_platform_init();
  return sj_wall_ns_raw();
}

uint64_t sj_prof_wall_ns(void)
{
  return sj_wall_ns();
}

uint64_t sj_prof_thread_cpu_ns(void)
{
  if (LJ_UNLIKELY(__atomic_load_n(&g_win_init_state, __ATOMIC_ACQUIRE) != 2))
    sj_platform_init();
  if (!g_win_cpu_coarse && g_pQueryThreadCycleTime) {
    ULONG64 cyc = 0;
    if (g_pQueryThreadCycleTime(GetCurrentThread(), &cyc))
      return (uint64_t)(((__uint128_t)cyc * g_win_cyc_to_ns_fp32) >> 32);
  }
  FILETIME ct, et, kt, ut;
  if (!GetThreadTimes(GetCurrentThread(), &ct, &et, &kt, &ut))
    return 0;
  uint64_t k = ((uint64_t)kt.dwHighDateTime << 32) | kt.dwLowDateTime;
  uint64_t u = ((uint64_t)ut.dwHighDateTime << 32) | ut.dwLowDateTime;
  return (k + u) * 100ULL;
}

uint64_t sj_prof_fast_cpu_ns(void)
{
  if (g_win_cpu_coarse) return 0;
  return sj_prof_thread_cpu_ns();
}

static uint64_t sj_realtime_ns(void)
{
  FILETIME ft;
  uint64_t v;
  GetSystemTimeAsFileTime(&ft);
  v = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
  if (v > 116444736000000000ULL)
    return (v - 116444736000000000ULL) * 100ULL;
  return 0;
}

static inline uint64_t sj_get_tid(void) { return (uint64_t)GetCurrentThreadId(); }
static inline uint32_t sj_get_pid(void) { return (uint32_t)GetCurrentProcessId(); }
static void sj_get_thread_name(char *buf, size_t sz, uint64_t tid)
{
  snprintf(buf, sz, "tid-%llu", (unsigned long long)tid);
}

#else /* POSIX / Linux */

typedef pthread_mutex_t sj_mutex_t;
static sj_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static sj_mutex_t g_str_lock = PTHREAD_MUTEX_INITIALIZER;

static inline void sj_platform_init(void) {}
static inline void sj_mutex_lock(sj_mutex_t *m)   { pthread_mutex_lock(m); }
static inline void sj_mutex_unlock(sj_mutex_t *m) { pthread_mutex_unlock(m); }
static inline void sj_cpu_yield(void)             { sched_yield(); }
static inline int  sj_prof_cpu_is_coarse(void)    { return 0; }

static inline uint64_t sj_wall_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t sj_prof_wall_ns(void)
{
  return sj_wall_ns();
}

uint64_t sj_prof_thread_cpu_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t sj_prof_fast_cpu_ns(void)
{
  return sj_prof_thread_cpu_ns();
}

static uint64_t sj_realtime_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

#if SJ_PROF_MCODE
/* Diagnostic builds only. Emitted code contains process addresses, so
** create a private, exclusive file chosen by the host, never by Lua.
** Save bytes after relocation. Trace links may subsequently be patched. */
#include <fcntl.h>
static pthread_once_t sj_code_once = PTHREAD_ONCE_INIT;
static FILE *sj_code_stream;
static void sj_code_open(void)
{
  const char *path = getenv("STARVEJIT_MCODE_LOG");
  int fd;
  if (!path || !*path) return;
  fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return;
  sj_code_stream = fdopen(fd, "wb");
  if (!sj_code_stream) { close(fd); return; }
  fwrite("SJCODE\1\0", 1, 8, sj_code_stream);
}

void sj_prof_mcode(uint32_t kind, uint32_t id, const void *code, size_t size,
                   GCproto *pt, const int32_t *offsets, BCPos startpc)
{
  FILE *f;
  uint64_t prefix[2];
  uint32_t head[6], i;
  const char *name = pt ? proto_chunknamestr(pt) : "";
  if (!code || !size || size > UINT32_MAX) return;
  pthread_once(&sj_code_once, sj_code_open);
  f = sj_code_stream;
  if (!f) return;
  if (pt) {
    size_t len = strnlen(name, 513);
    if (*name == '@') {
      name++;
    } else if (len > 12 && len <= 512 &&
               !memcmp(name, "scripts/", 8) &&
               !memcmp(name+len-4, ".lua", 4) &&
               strspn(name, "abcdefghijklmnopqrstuvwxyz"
                            "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./-") == len) {
      /* DST supplies script paths as chunk names without a leading '@'. */
    } else {
      name = "(dynamic)";
    }
  }
  head[0] = kind;
  head[1] = id;
  head[2] = (uint32_t)size;
  head[3] = offsets ? pt->sizebc : 0;
  head[4] = (uint32_t)strnlen(name, 512);
  head[5] = pt ? (uint32_t)(startpc ? lj_debug_line(pt, startpc) : pt->firstline) : 0;
  flockfile(f);
  prefix[0] = sj_realtime_ns();
  prefix[1] = (uint64_t)(uintptr_t)code;
  fwrite(prefix, 1, sizeof(prefix), f);
  fwrite(head, 1, sizeof(head), f);
  fwrite(name, 1, head[4], f);
  for (i = 0; i < head[3]; ++i) {
    uint32_t row[3];
    row[0] = (uint32_t)offsets[i];
    row[1] = proto_bc(pt)[i];
    row[2] = i ? (uint32_t)lj_debug_line(pt, i) : head[5];
    fwrite(row, 1, sizeof(row), f);
  }
  fwrite(code, 1, size, f);
  fflush(f);
  funlockfile(f);
}
#endif

static inline uint64_t sj_get_tid(void)
{
#ifdef SYS_gettid
  return (uint64_t)syscall(SYS_gettid);
#else
  return (uint64_t)(uintptr_t)pthread_self();
#endif
}

static inline uint32_t sj_get_pid(void) { return (uint32_t)getpid(); }

static void sj_get_thread_name(char *buf, size_t sz, uint64_t tid)
{
  buf[0] = '\0';
#if defined(__linux__)
  pthread_getname_np(pthread_self(), buf, sz);
#endif
  if (buf[0] == '\0')
    snprintf(buf, sz, "tid-%llu", (unsigned long long)tid);
}

#endif

/* ---- TraceError & Bytecode Name Tables ---------------------------------- */

#if LJ_HASJIT
static const char *const sj_trerr_names[] = {
#define TREDEF(name, msg) msg,
#include "../lj_traceerr.h"
  NULL
};

static const char *const sj_bc_names[] = {
#define BCNAME(name, ma, mb, mc, mt) #name,
  BCDEF(BCNAME)
#undef BCNAME
  NULL
};

static const char *const sj_ff_names[] = {
  "LUA",
  "C",
#define FFDEF(name) #name,
#include "../lj_ffdef.h"
  NULL
};
#endif

static const char *const sj_alloc_type_names[SJ_PROF_ALLOC__MAX] = {
  "other",
  "table",
  "table_data",
  "string",
  "closure",
  "upval",
  "udata",
  "thread",
  "proto",
  "buffer",
  "trace",
  "cdata"
};

static const char *const sj_exit_state_names[SJ_PROF_EXIT__MAX] = {
  "warming",
  "compiling",
  "snap-done-aborted",
  "snap-done-tail",
  "stitch",
  "pic-warming",
  "pic-miss",
  "pic-full",
  "pic-closed",
  "pic-disqualified",
  "gc",
  "ccall-poly",
  "profile",
  "error",
  "maxside"
};

static const char *const sj_flush_reason_names[SJ_PROF_FLUSH__MAX] = {
  "unknown",
  "maxtrace",
  "mcode_full",
  "mcode_os",
  "user",
  "hook",
  "profile",
  "basemt",
  "setupval",
  "ccall_defer"
};

static const char *const sj_evict_stage_names[] = {
  "ok",
  "hook_gc_or_small",
  "ccall_depth",
  "live_lt_2",
  "all_pinned",
  "no_reclaimable_slabs",
  "keep_closure_all",
  "reclaim_failed",
  "reclaim_only"
};

static const char *const sj_rec_outcome_names[] = {
  "JIT:record_ok",
  "JIT:record_side",
  "JIT:record_stitch",
  "JIT:record_abort",
  "JIT:record_abort_side",
  "JIT:record_abort_stitch"
};

/* ---- Core Data Structures ----------------------------------------------- */

typedef struct SJProfStrChunk {
  struct SJProfStrChunk *next;
  size_t used;
  size_t cap;
  char data[1];
} SJProfStrChunk;

typedef struct SJProfStrBucket {
  uint64_t hash;
  uint32_t id;
  uint16_t len;
} SJProfStrBucket;

typedef struct SJProfStaticCache {
  const char *ptr;
  uint32_t id;
} SJProfStaticCache;

typedef struct SJProfDynCache {
  uint64_t hash;
  uint32_t id;
  uint16_t len;
} SJProfDynCache;

typedef struct SJProfStackFrame {
  uint32_t name_id;
  uint8_t cat;
  uint8_t is_lua_update;
  uint8_t measure_cpu;
  uint64_t start_wall_ns;
  uint64_t start_cpu_ns;
  uint64_t child_wall_ns;
  uint64_t child_cpu_ns;
} SJProfStackFrame;

typedef struct SJProfEvent {
  uint64_t ts_ns;      /* Relative to capture start_wall_ns */
  uint64_t dur_ns;     /* Wall duration (ns) */
  uint64_t cpu_ns;     /* Thread CPU duration (ns) */
  uint32_t name_id;    /* Interned zone/marker/counter name */
  uint32_t arg_id;     /* Optional detail string ID */
  uint32_t aux;        /* Auxiliary integer/float-bits payload */
  uint16_t depth;      /* Nesting depth */
  uint8_t  kind;       /* SJ_PROF_EV_* */
  uint8_t  cat;        /* SJ_PROF_CAT_* */
} SJProfEvent;

LJ_STATIC_ASSERT(sizeof(SJProfEvent) == 40);

typedef struct SJProfZoneStat {
  uint32_t name_id;
  uint8_t  cat;
  uint64_t count;
  uint64_t total_wall_ns;
  uint64_t self_wall_ns;
  uint64_t total_cpu_ns;
  uint64_t self_cpu_ns;
  uint64_t max_wall_ns;
  uint64_t min_wall_ns;
} SJProfZoneStat;

typedef struct SJProfThread {
  uint64_t tid;
  char name[32];
  uint32_t is_main;
  volatile int32_t in_hook;
  uint32_t session_gen;

  /* Shadow stack */
  int depth;
  int overflow;
  SJProfStackFrame stack[SJ_PROF_MAX_DEPTH];

  /* Lock-free seqlock snapshot of current active zone for async sampler */
  volatile uint32_t snap_seq;
  uint32_t snap_name_id;
  uint16_t snap_depth;
  uint8_t  snap_cat;

  /* Event ring/arena */
  SJProfEvent *events;
  uint32_t ev_cap;
  uint32_t ev_count;    /* Number of valid events (<= ev_cap) */
  uint32_t ev_head;     /* Next write slot (for ring wraparound) */
  uint32_t ev_dropped;
  int      ev_wrapped;

  /* Per-thread lock-free zone statistics */
  SJProfZoneStat *zstats;

  /* Per-thread fast string intern caches */
  SJProfStaticCache static_cache[SJ_PROF_STATIC_CACHE];
  SJProfDynCache    dyn_cache[SJ_PROF_DYN_CACHE];
} SJProfThread;

typedef struct SJProfFrameRecord {
  uint64_t ts_ns;
  uint64_t wall_ns;
  uint64_t cpu_ns;
  uint64_t lua_wall_ns;
  uint64_t gc_wall_ns;
  uint64_t jit_wall_ns;
  uint64_t heap_bytes;
  uint64_t old_bytes;
  uint64_t mcode_bytes;
  uint32_t active_traces;
  uint32_t compiles;
  uint32_t aborts;
  uint32_t flushes;
  uint32_t evictions;
  uint32_t texits;
} SJProfFrameRecord;

typedef struct SJProfFrameExt {
  uint64_t alloc_bytes;
  uint64_t rec_abort_ns;
  uint64_t rec_work_ns;
} SJProfFrameExt;

typedef struct SJProfTraceMeta {
  uint32_t loc_str_id;
  uint32_t parent;
  uint32_t imm_parent;
  uint32_t last_abort_reason_id;
  uint16_t exitno;
  uint16_t last_abort_err;
  uint16_t gen;
  uint8_t  linktype;
  uint8_t  pic_hub;
  uint32_t nins;
  uint32_t szmcode;
  uint64_t total_exits;
  uint8_t  seen;
} SJProfTraceMeta;

typedef struct SJProfAbortEntry {
  uint32_t loc_str_id;
  uint32_t reason_str_id;
  uint32_t err_code;
  uint32_t count;
  uint64_t wasted_wall_ns;
  uint64_t wasted_work_ns;
  uint64_t wasted_ir;
  uint64_t wasted_snap;
  uint32_t retries;
} SJProfAbortEntry;

typedef struct SJProfTExitEntry {
  uint32_t traceno;
  uint32_t exitno;
  uint32_t snap_loc_str_id;
  uint64_t count;
  uint16_t gen;
  uint8_t  exit_state;
  uint8_t  pic_kind;
  uint8_t  pic_has_stub;
  uint8_t  key_overflow;
  uint16_t pic_count;
  uint16_t distinct_keys;
  uint16_t last_abort_err;
  uint32_t abort_count;
  uint32_t last_abort_reason_id;
  uint32_t key_slots[16];
  uint64_t key_bloom[4];
} SJProfTExitEntry;

typedef struct SJProfJitRecSpan {
  uint64_t ts_ns;
  uint64_t dur_ns;
  uint64_t work_ns;
  uint32_t traceno;
  uint32_t parent;
  uint32_t exitno;
  uint32_t loc_str_id;
  uint32_t reason_str_id;
  uint16_t nins;
  uint16_t nsnap;
  uint16_t bc_count;
  uint8_t  retries;
  uint8_t  outcome;
} SJProfJitRecSpan;

typedef struct SJProfAllocSample {
  uint64_t ts_ns;
  uint64_t bytes;
  uint32_t obj_bytes;
  uint32_t traceno;
  uint32_t cpp_zone_id;
  uint32_t frame_off;
  uint8_t  obj_type;
  uint8_t  depth;
} SJProfAllocSample;

typedef struct SJProfEvictRecord {
  uint64_t ts_ns;
  uint64_t dur_ns;
  uint64_t mcode_before;
  uint64_t mcode_after;
  uint32_t live_traces;
  uint32_t evicted_traces;
  uint32_t total_slabs;
  uint32_t reclaimable_slabs;
  uint32_t picked_slabs;
  uint32_t reclaimed_slabs;
  uint32_t blk_exitstub;
  uint32_t blk_pinned;
  uint32_t blk_pic_stub;
  uint32_t blk_cross_link;
  uint8_t  need_mcode;
  uint8_t  succeeded;
  uint8_t  fail_stage;
  uint8_t  pad;
} SJProfEvictRecord;

typedef struct SJProfFlushRecord {
  uint64_t ts_ns;
  uint64_t mcode_bytes;
  uint32_t prev_traces;
  uint32_t total_slabs;
  uint32_t slabs_exitstub;
  uint32_t slabs_pic_stub;
  uint8_t  reason;
  uint8_t  pad[3];
} SJProfFlushRecord;

typedef struct SJProfSample {
  uint64_t ts_ns;
  uint32_t weight;
  uint32_t traceno;
  uint32_t cpp_zone_id;
  uint32_t frame_off;
  uint8_t  vmstate;
  uint8_t  depth;
} SJProfSample;

typedef struct SJProfAsyncZoneEntry {
  uint32_t zone_str_id;
  uint8_t  vm_bucket;
  uint64_t ticks;
} SJProfAsyncZoneEntry;

typedef struct SJProfState {
  /* Config & lifecycle */
  volatile uint32_t active;
  uint32_t session_gen;
  uint32_t opt_max_events;
  uint32_t opt_sample_us;
  uint32_t opt_alloc_bytes;
  uint64_t opt_min_zone_ns;
  uint8_t  opt_sample_mode;   /* 'z', 'f', 'l' */
  uint8_t  opt_ring;
  uint8_t  opt_zones;
  uint8_t  opt_vm;
  uint8_t  opt_frames;
  uint8_t  has_data;
  uint8_t  jit_enabled_at_start;

  /* Host & VM identity */
  global_State *g;
  uint64_t main_tid;
  SJProfThread *main_thread;
  uintptr_t exe_base;
  uintptr_t exe_end;
  uintptr_t ro_base;
  uintptr_t ro_end;
  char proc_name[64];
  char label[64];
  char frame_zone_name[64];
  uint32_t frame_zone_id;
  uint32_t network_zone_id;
  int network_observer;
  uint8_t observing_network;
  uint32_t observer_errors;
  uint64_t budget_intervals, budget_overruns;
  uint64_t budget_limit_ns, budget_max_ns, budget_total_ns;
  uint32_t lua_update_id;
  uint32_t lua_wall_update_id;
  uint32_t lua_post_phys_id;

  /* Session timing */
  uint64_t start_realtime_ns;
  uint64_t start_wall_ns;
  uint64_t start_cpu_ns;
  uint64_t stop_wall_ns;
  uint64_t stop_cpu_ns;

  /* C++ -> Lua nesting depth on main thread */
  volatile int32_t lua_depth;

  /* Registered threads (headers live forever; event buffers freed/reused safely) */
  SJProfThread *threads[SJ_PROF_MAX_THREADS];
  volatile uint32_t num_threads;

  /* Global string pool */
  const char *str_ptrs[SJ_PROF_MAX_STRINGS];
  uint16_t    str_lens[SJ_PROF_MAX_STRINGS];
  uint32_t    num_strings;
  SJProfStrBucket *str_buckets;
  SJProfStrChunk  *str_chunks;

  /* Frame snapshots */
  SJProfFrameRecord *frames;
  SJProfFrameExt    *frame_ext;
  uint32_t num_frames;
  uint32_t frames_cap;
  uint64_t prev_frame_lua_ns;
  uint64_t prev_frame_gc_ns;
  uint64_t prev_frame_jit_ns;
  uint64_t prev_frame_alloc_bytes;
  uint64_t prev_frame_rec_abort_ns;
  uint64_t prev_frame_rec_work_ns;
  uint32_t prev_frame_compiles;
  uint32_t prev_frame_aborts;
  uint32_t prev_frame_flushes;
  uint32_t prev_frame_evicts;
  uint64_t prev_frame_texits;
  uint64_t last_manual_frame_wall_ns;
  uint64_t last_manual_frame_cpu_ns;

  /* Cumulative Lua time inside DST Simulation::luaUpdate + Lua Wall Update */
  uint64_t cum_lua_wall_ns;

  /* GC stats */
#define SJ_PROF_MAX_GC_NEST 8
  int      gc_nest;
  int      gc_base_depth[SJ_PROF_MAX_GC_NEST];
  uint64_t gc_child_wall_ns[SJ_PROF_MAX_GC_NEST];
  uint64_t gc_child_cpu_ns[SJ_PROF_MAX_GC_NEST];
  uint64_t gc_total_wall_ns;
  uint64_t gc_minor_count;
  uint64_t gc_minor_wall_ns;
  uint64_t gc_minor_max_ns;
  uint64_t gc_minor_freed;
  uint64_t gc_minor_nursery_scanned;
  uint64_t gc_minor_remset_scanned;
  uint64_t gc_minor_remset_bytes;
  uint64_t gc_minor_oldweak_scanned;
  uint64_t gc_minor_oldthreads_scanned;
  uint64_t gc_minor_str_dirty_buckets;
  uint64_t gc_minor_promoted_bytes;
  uint64_t gc_minor_promoted_objs;
  uint64_t gc_minor_freed_bytes;
  uint64_t gc_minor_freed_objs;
  uint64_t gc_major_step_count;
  uint64_t gc_major_step_wall_ns;
  uint64_t gc_major_step_max_ns;
  uint64_t gc_atomic_count;
  uint64_t gc_atomic_wall_ns;
  uint64_t gc_atomic_max_ns;
  uint64_t gc_full_count;
  uint64_t gc_full_wall_ns;
  uint64_t gc_full_max_ns;
  uint64_t gc_start_bytes;
  uint64_t gc_peak_bytes;
  uint64_t gc_end_bytes;

  /* JIT OPT+ASM stats */
  uint8_t  jit_rec_active;
  uint64_t jit_rec_start_wall;
  uint64_t jit_rec_start_cpu;
  uint64_t jit_rec_gc_wall_ns;
  uint64_t jit_rec_gc_cpu_ns;

  /* JIT Recording phase (LJ_TRACE_RECORD) session & aggregate stats */
  uint8_t  jit_rec_sess_active;
  uint8_t  jit_rec_is_side;
  uint16_t jit_rec_cur_retries;
  uint32_t jit_rec_cur_traceno;
  uint32_t jit_rec_cur_parent;
  uint32_t jit_rec_cur_exitno;
  uint32_t jit_rec_cur_loc_id;
  uint32_t jit_rec_cur_bc_count;
  uint64_t jit_rec_sess_start_wall;
  uint64_t jit_rec_sess_end_wall;
  uint64_t jit_rec_sess_gc_wall_ns;
  uint64_t jit_rec_sess_work_ns;
  uint64_t jit_rec_step_t0;
  uint64_t jit_rec_ok_count;
  uint64_t jit_rec_ok_wall_ns;
  uint64_t jit_rec_ok_work_ns;
  uint64_t jit_rec_ok_ir;
  uint64_t jit_rec_ok_snap;
  uint64_t jit_rec_abort_count;
  uint64_t jit_rec_abort_wall_ns;
  uint64_t jit_rec_abort_work_ns;
  uint64_t jit_rec_abort_ir;
  uint64_t jit_rec_abort_snap;
  uint64_t jit_rec_retries;
  uint64_t jit_rec_max_abort_ns;

  /* JIT compile / abort / PIC / flush / eviction stats */
  uint32_t jit_compiles;
  uint32_t jit_side_traces;
  uint64_t jit_compile_wall_ns;
  uint64_t jit_compile_max_ns;
  uint32_t jit_aborts;
  uint32_t jit_abort_instants;
  uint32_t jit_flushes;
  uint8_t  jit_pending_flush_reason;
  uint32_t jit_flush_reasons[SJ_PROF_FLUSH__MAX];
  uint32_t jit_evicts;
  uint64_t jit_evicted_traces;
  uint64_t jit_evicted_mcode_bytes;
  uint64_t jit_evict_attempts;
  uint64_t jit_evict_failures;
  uint64_t jit_evict_reclaim_only;
  uint64_t jit_evict_mcode_attempts;
  uint64_t jit_evict_mcode_failures;
  uint64_t jit_evict_slabs_picked;
  uint64_t jit_evict_slabs_reclaimed;
  uint64_t jit_evict_blk_exitstub;
  uint64_t jit_evict_blk_pinned;
  uint64_t jit_evict_blk_pic_stub;
  uint64_t jit_evict_blk_cross_link;
  uint64_t jit_pic_armed;
  uint64_t jit_pic_promoted;
  uint64_t jit_pic_inserts;
  uint64_t jit_pic_full_exits;
  uint64_t jit_pic_miss_exits;
  uint64_t jit_pic_closed_exits;
  uint64_t jit_pic_disqual_exits;
  uint64_t jit_total_exits;
  uint32_t jit_active_traces;

  /* Trace metadata, aborts, exits, recording spans, eviction/flush diagnostics */
  SJProfTraceMeta   *trace_meta;       /* SJ_PROF_MAX_TRACES */
  uint32_t          *trace_timer_hits; /* SJ_PROF_MAX_TRACES (written by timer thread) */
  SJProfAbortEntry  *aborts;           /* SJ_PROF_ABORT_SLOTS */
  SJProfTExitEntry  *texits;           /* SJ_PROF_TEXIT_SLOTS */
  SJProfJitRecSpan  *rec_spans;        /* SJ_PROF_MAX_REC_SPANS */
  uint32_t           num_rec_spans;
  uint32_t           rec_spans_cap;
  SJProfEvictRecord *evict_diags;      /* SJ_PROF_MAX_EVICT_DIAGS */
  uint32_t           num_evict_diags;
  uint32_t           evict_diags_cap;
  SJProfFlushRecord *flush_diags;      /* SJ_PROF_MAX_FLUSH_DIAGS */
  uint32_t           num_flush_diags;
  uint32_t           flush_diags_cap;

  /* Byte-interval sampled Lua allocation profiler */
  int                in_alloc_hook;
  SJProfAllocSample *alloc_samples;    /* SJ_PROF_MAX_ALLOC_SAMPLES */
  uint32_t           num_alloc_samples;
  uint32_t           alloc_samples_cap;
  uint32_t          *alloc_frames;
  uint32_t           num_alloc_frames;
  uint32_t           alloc_frames_cap;
  uint64_t           alloc_total_bytes;
  uint64_t           alloc_total_samples;
  uint32_t           alloc_dropped_samples;
  uint64_t           alloc_bytes_by_type[SJ_PROF_ALLOC__MAX];
  uint64_t           alloc_count_by_type[SJ_PROF_ALLOC__MAX];

  /* Async timer-thread stats (written ONLY by timer thread!) */
  volatile int32_t timer_in_tick;
  uint64_t async_vm_ticks[6];        /* 0=N, 1=I, 2=C, 3=G, 4=J, 5=CPP_OUTSIDE_LUA */
  SJProfAsyncZoneEntry *async_zones; /* SJ_PROF_AZONE_SLOTS */

  /* Synchronous pure-C Lua stack samples */
  SJProfSample *samples;
  uint32_t num_samples;
  uint32_t samples_cap;
  uint32_t *sample_frames;
  uint32_t num_sample_frames;
  uint32_t sample_frames_cap;
  uint64_t total_sample_weight;
  uint32_t dropped_samples;
} SJProfState;

static SJProfState g_sjprof;

#ifndef _WIN32
static __thread SJProfThread *tl_prof_thread = NULL;
#endif

/* ---- Hashing & String Interning ----------------------------------------- */

static inline uint64_t sj_fnv1a(const char *s, size_t len)
{
  uint64_t h = 14695981039346656037ULL;
  size_t i;
  for (i = 0; i < len; i++) {
    h ^= (uint8_t)s[i];
    h *= 1099511628211ULL;
  }
  return h ? h : 1ULL;
}

static uint32_t sj_str_intern_slow(const char *s, size_t len, uint64_t h)
{
  uint32_t mask = SJ_PROF_STR_BUCKETS - 1u;
  uint32_t slot, i, id;

  if (!s || len == 0) return 0;
  if (len > 255) len = 255;

  sj_mutex_lock(&g_str_lock);
  if (!g_sjprof.str_buckets) {
    sj_mutex_unlock(&g_str_lock);
    return 0;
  }

  slot = (uint32_t)(h & mask);
  for (i = 0; i < SJ_PROF_STR_BUCKETS; i++) {
    SJProfStrBucket *b = &g_sjprof.str_buckets[(slot + i) & mask];
    if (b->id == 0) {
      if (g_sjprof.num_strings + 1 >= SJ_PROF_MAX_STRINGS) {
        sj_mutex_unlock(&g_str_lock);
        return 0;
      }
      /* Allocate immutable copy in chunk arena */
      SJProfStrChunk *c = g_sjprof.str_chunks;
      if (!c || c->used + len + 1 > c->cap) {
        size_t cap = SJ_PROF_STR_CHUNK_SZ;
        if (cap < len + 1) cap = len + 1;
        c = (SJProfStrChunk *)malloc(sizeof(SJProfStrChunk) + cap);
        if (!c) {
          sj_mutex_unlock(&g_str_lock);
          return 0;
        }
        c->next = g_sjprof.str_chunks;
        c->used = 0;
        c->cap = cap;
        g_sjprof.str_chunks = c;
      }
      char *dst = c->data + c->used;
      memcpy(dst, s, len);
      dst[len] = '\0';
      c->used += len + 1;

      id = ++g_sjprof.num_strings;
      g_sjprof.str_lens[id] = (uint16_t)len;
      __atomic_store_n(&g_sjprof.str_ptrs[id], dst, __ATOMIC_RELEASE);

      b->hash = h;
      b->len = (uint16_t)len;
      b->id = id;
      sj_mutex_unlock(&g_str_lock);
      return id;
    }
    if (b->hash == h && b->len == (uint16_t)len &&
        memcmp(g_sjprof.str_ptrs[b->id], s, len) == 0) {
      id = b->id;
      sj_mutex_unlock(&g_str_lock);
      return id;
    }
  }
  sj_mutex_unlock(&g_str_lock);
  return 0;
}

static uint32_t sj_str_intern_th(SJProfThread *th, const char *s, size_t len)
{
  if (!s || len == 0) return 0;
  if (len > 255) len = 255;

  /* Fast path 1: immortal static literal in host read-only section (.rodata/.rdata) */
  if (th && (uintptr_t)s >= g_sjprof.ro_base && (uintptr_t)s < g_sjprof.ro_end) {
    uint32_t idx = (uint32_t)(((uintptr_t)s >> 4) & (SJ_PROF_STATIC_CACHE - 1u));
    if (th->static_cache[idx].ptr == s && th->static_cache[idx].id != 0)
      return th->static_cache[idx].id;
    uint64_t h = sj_fnv1a(s, len);
    uint32_t id = sj_str_intern_slow(s, len, h);
    if (id != 0) {
      th->static_cache[idx].ptr = s;
      th->static_cache[idx].id = id;
    }
    return id;
  }

  /* Fast path 2: per-thread hash cache for dynamic Lua strings */
  uint64_t h = sj_fnv1a(s, len);
  if (th) {
    uint32_t idx = (uint32_t)(h & (SJ_PROF_DYN_CACHE - 1u));
    SJProfDynCache *dc = &th->dyn_cache[idx];
    if (dc->id != 0 && dc->hash == h && dc->len == (uint16_t)len) {
      const char *p = __atomic_load_n(&g_sjprof.str_ptrs[dc->id], __ATOMIC_ACQUIRE);
      if (p && memcmp(p, s, len) == 0)
        return dc->id;
    }
    uint32_t id = sj_str_intern_slow(s, len, h);
    if (id != 0) {
      dc->hash = h;
      dc->len = (uint16_t)len;
      dc->id = id;
    }
    return id;
  }
  return sj_str_intern_slow(s, len, h);
}

static inline uint32_t sj_str_intern_cstr(SJProfThread *th, const char *s)
{
  if (!s || !s[0]) return 0;
  /* For immortal static literals, check cache BEFORE calling strlen! */
  if (th && (uintptr_t)s >= g_sjprof.ro_base && (uintptr_t)s < g_sjprof.ro_end) {
    uint32_t idx = (uint32_t)(((uintptr_t)s >> 4) & (SJ_PROF_STATIC_CACHE - 1u));
    if (th->static_cache[idx].ptr == s && th->static_cache[idx].id != 0)
      return th->static_cache[idx].id;
  }
  return sj_str_intern_th(th, s, strlen(s));
}

static inline const char *sj_str_get(uint32_t id)
{
  if (id == 0 || id > g_sjprof.num_strings) return "";
  const char *p = __atomic_load_n(&g_sjprof.str_ptrs[id], __ATOMIC_ACQUIRE);
  return p ? p : "";
}

/* ---- Thread Registry & Per-Thread Buffer Management --------------------- */

static SJProfThread *sj_prof_get_thread(void)
{
  SJProfThread *th;
#ifdef _WIN32
  if (__atomic_load_n(&g_win_init_state, __ATOMIC_ACQUIRE) != 2)
    sj_platform_init();
  th = (SJProfThread *)TlsGetValue(g_tls_idx);
#else
  th = tl_prof_thread;
#endif
  if (LJ_LIKELY(th != NULL))
    return th;

  sj_mutex_lock(&g_reg_lock);
  /* Re-check or find existing by tid */
  uint64_t tid = sj_get_tid();
  uint32_t i;
  for (i = 0; i < g_sjprof.num_threads; i++) {
    if (g_sjprof.threads[i]->tid == tid) {
      th = g_sjprof.threads[i];
      sj_mutex_unlock(&g_reg_lock);
#ifdef _WIN32
      TlsSetValue(g_tls_idx, th);
#else
      tl_prof_thread = th;
#endif
      return th;
    }
  }
  if (g_sjprof.num_threads >= SJ_PROF_MAX_THREADS) {
    sj_mutex_unlock(&g_reg_lock);
    return NULL;
  }

  th = (SJProfThread *)calloc(1, sizeof(SJProfThread));
  if (!th) {
    sj_mutex_unlock(&g_reg_lock);
    return NULL;
  }
  th->tid = tid;
  sj_get_thread_name(th->name, sizeof(th->name), tid);
  th->is_main = (tid == g_sjprof.main_tid) ? 1u : 0u;
  g_sjprof.threads[g_sjprof.num_threads] = th;
  __atomic_store_n(&g_sjprof.num_threads, g_sjprof.num_threads + 1, __ATOMIC_RELEASE);
  sj_mutex_unlock(&g_reg_lock);

#ifdef _WIN32
  TlsSetValue(g_tls_idx, th);
#else
  tl_prof_thread = th;
#endif
  return th;
}

static void sj_thread_prepare_session(SJProfThread *th, uint32_t gen)
{
  uint32_t cap;
  if (th->session_gen == gen && th->events != NULL && th->zstats != NULL)
    return;

  th->depth = 0;
  th->overflow = 0;
  th->snap_name_id = 0;
  th->snap_depth = 0;
  th->snap_cat = 0;
  th->ev_count = 0;
  th->ev_head = 0;
  th->ev_dropped = 0;
  th->ev_wrapped = 0;
  memset(th->static_cache, 0, sizeof(th->static_cache));
  memset(th->dyn_cache, 0, sizeof(th->dyn_cache));

  cap = th->is_main ? g_sjprof.opt_max_events
                    : (g_sjprof.opt_max_events >= 64u ? (g_sjprof.opt_max_events / 4u) : g_sjprof.opt_max_events);
  if (cap < 16u) cap = 16u;
  if (th->ev_cap != cap || !th->events) {
    free(th->events);
    th->events = (SJProfEvent *)malloc((size_t)cap * sizeof(SJProfEvent));
    th->ev_cap = th->events ? cap : 0;
  }
  if (!th->zstats) {
    th->zstats = (SJProfZoneStat *)calloc(SJ_PROF_ZSTAT_SLOTS, sizeof(SJProfZoneStat));
  } else {
    memset(th->zstats, 0, SJ_PROF_ZSTAT_SLOTS * sizeof(SJProfZoneStat));
  }
  th->session_gen = gen;
}

static inline void sj_thread_update_snap(SJProfThread *th)
{
  uint32_t seq = th->snap_seq;
  sj_store_rel(&th->snap_seq, seq + 1);
  if (th->depth > 0) {
    SJProfStackFrame *top = &th->stack[th->depth - 1];
    th->snap_name_id = top->name_id;
    th->snap_depth = (uint16_t)th->depth;
    th->snap_cat = top->cat;
  } else {
    th->snap_name_id = 0;
    th->snap_depth = 0;
    th->snap_cat = 0;
  }
  sj_store_rel(&th->snap_seq, seq + 2);
}

static inline void sj_thread_emit_event(SJProfThread *th, const SJProfEvent *ev)
{
  if (!th || !th->events || th->ev_cap == 0) return;
  if (g_sjprof.opt_ring) {
    th->events[th->ev_head] = *ev;
    th->ev_head++;
    if (th->ev_head >= th->ev_cap) {
      th->ev_head = 0;
      th->ev_wrapped = 1;
    }
    if (th->ev_count < th->ev_cap)
      th->ev_count++;
    else
      th->ev_dropped++;
  } else {
    if (th->ev_count < th->ev_cap) {
      th->events[th->ev_count++] = *ev;
    } else {
      th->ev_dropped++;
    }
  }
}

static void sj_thread_record_zstat(SJProfThread *th, uint32_t name_id, uint8_t cat,
                                   uint64_t wall_ns, uint64_t self_wall_ns,
                                   uint64_t cpu_ns, uint64_t self_cpu_ns,
                                   int is_recursive)
{
  if (!th || !th->zstats || name_id == 0) return;
  uint32_t mask = SJ_PROF_ZSTAT_SLOTS - 1u;
  uint32_t slot = (name_id * 2654435761u) & mask;
  uint32_t i;
  for (i = 0; i < SJ_PROF_ZSTAT_SLOTS; i++) {
    SJProfZoneStat *zs = &th->zstats[(slot + i) & mask];
    if (zs->name_id == 0) {
      zs->name_id = name_id;
      zs->cat = cat;
      zs->count = 1;
      zs->total_wall_ns = is_recursive ? 0 : wall_ns;
      zs->self_wall_ns = self_wall_ns;
      zs->total_cpu_ns = is_recursive ? 0 : cpu_ns;
      zs->self_cpu_ns = self_cpu_ns;
      zs->max_wall_ns = wall_ns;
      zs->min_wall_ns = wall_ns;
      return;
    }
    if (zs->name_id == name_id) {
      zs->count++;
      if (!is_recursive) {
        zs->total_wall_ns += wall_ns;
        zs->total_cpu_ns += cpu_ns;
      }
      zs->self_wall_ns += self_wall_ns;
      zs->self_cpu_ns += self_cpu_ns;
      if (wall_ns > zs->max_wall_ns) zs->max_wall_ns = wall_ns;
      if (wall_ns < zs->min_wall_ns) zs->min_wall_ns = wall_ns;
      return;
    }
  }
}

/* ---- Frame Counter Snapshots -------------------------------------------- */

/* Budget reset boundaries can differ from profiler zone boundaries.
   Keep these separate from trace-only timings in the binary format. */
void sj_prof_budget_interval(global_State *g, uint64_t start_ns,
                             uint64_t charged_ns, uint64_t limit_ns)
{
  if (!sj_load_acq(&g_sjprof.active) || g != g_sjprof.g ||
      start_ns < g_sjprof.start_wall_ns) return;
  g_sjprof.budget_intervals++;
  g_sjprof.budget_limit_ns = limit_ns;
  g_sjprof.budget_total_ns += charged_ns;
  if (charged_ns > g_sjprof.budget_max_ns) g_sjprof.budget_max_ns = charged_ns;
  if (charged_ns > limit_ns) g_sjprof.budget_overruns++;
}

static void sj_record_frame_snapshot(uint64_t end_wall_ns, uint64_t frame_wall_ns,
                                     uint64_t frame_cpu_ns)
{
  if (!g_sjprof.opt_frames || !g_sjprof.frames) return;
  if (g_sjprof.num_frames >= g_sjprof.frames_cap) return;

  global_State *g = g_sjprof.g;
  uint32_t fidx = g_sjprof.num_frames++;
  SJProfFrameRecord *fr = &g_sjprof.frames[fidx];
  fr->ts_ns = (end_wall_ns >= g_sjprof.start_wall_ns) ? (end_wall_ns - g_sjprof.start_wall_ns) : 0;
  fr->wall_ns = frame_wall_ns;
  fr->cpu_ns = frame_cpu_ns;

  fr->lua_wall_ns = g_sjprof.cum_lua_wall_ns - g_sjprof.prev_frame_lua_ns;
  g_sjprof.prev_frame_lua_ns = g_sjprof.cum_lua_wall_ns;

  fr->gc_wall_ns = g_sjprof.gc_total_wall_ns - g_sjprof.prev_frame_gc_ns;
  g_sjprof.prev_frame_gc_ns = g_sjprof.gc_total_wall_ns;

  fr->jit_wall_ns = g_sjprof.jit_compile_wall_ns - g_sjprof.prev_frame_jit_ns;
  g_sjprof.prev_frame_jit_ns = g_sjprof.jit_compile_wall_ns;

  if (g_sjprof.frame_ext) {
    SJProfFrameExt *fe = &g_sjprof.frame_ext[fidx];
    uint64_t tot_rec_work = g_sjprof.jit_rec_ok_work_ns + g_sjprof.jit_rec_abort_work_ns;
    fe->alloc_bytes = g_sjprof.alloc_total_bytes - g_sjprof.prev_frame_alloc_bytes;
    g_sjprof.prev_frame_alloc_bytes = g_sjprof.alloc_total_bytes;
    fe->rec_abort_ns = g_sjprof.jit_rec_abort_wall_ns - g_sjprof.prev_frame_rec_abort_ns;
    g_sjprof.prev_frame_rec_abort_ns = g_sjprof.jit_rec_abort_wall_ns;
    fe->rec_work_ns = tot_rec_work - g_sjprof.prev_frame_rec_work_ns;
    g_sjprof.prev_frame_rec_work_ns = tot_rec_work;
  }

  fr->heap_bytes = g ? (uint64_t)g->gc.total : 0;
  fr->old_bytes  = g ? (uint64_t)g->gcgen.old_bytes : 0;
#if LJ_HASJIT
  fr->mcode_bytes = g ? (uint64_t)G2J(g)->szallmcarea : 0;
#else
  fr->mcode_bytes = 0;
#endif
  fr->active_traces = g_sjprof.jit_active_traces;

  fr->compiles = g_sjprof.jit_compiles - g_sjprof.prev_frame_compiles;
  g_sjprof.prev_frame_compiles = g_sjprof.jit_compiles;

  fr->aborts = g_sjprof.jit_aborts - g_sjprof.prev_frame_aborts;
  g_sjprof.prev_frame_aborts = g_sjprof.jit_aborts;

  fr->flushes = g_sjprof.jit_flushes - g_sjprof.prev_frame_flushes;
  g_sjprof.prev_frame_flushes = g_sjprof.jit_flushes;

  fr->evictions = g_sjprof.jit_evicts - g_sjprof.prev_frame_evicts;
  g_sjprof.prev_frame_evicts = g_sjprof.jit_evicts;

  fr->texits = (uint32_t)(g_sjprof.jit_total_exits - g_sjprof.prev_frame_texits);
  g_sjprof.prev_frame_texits = g_sjprof.jit_total_exits;

  if (fr->heap_bytes > g_sjprof.gc_peak_bytes)
    g_sjprof.gc_peak_bytes = fr->heap_bytes;
}

