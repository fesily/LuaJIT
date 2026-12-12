/*
** StarveJIT Advanced Profiler (SJProf)
**
** Cross-platform (Linux x86-64 + Windows/Proton x86-64) native C profiler
** built directly into StarveJIT.
*/

#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#define sj_profiler_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_debug.h"
#include "lj_frame.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_state.h"
#include "lj_bc.h"
#include "lj_ff.h"
#if LJ_HASJIT
#include "lj_ir.h"
#include "lj_jit.h"
#include "lj_trace.h"
#include "lj_snap.h"
#endif
#if LJ_HASPROFILE
#include "lj_profile.h"
#endif
#include "sj_profiler.h"
#include "luajit.h"
#include "lauxlib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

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
#include "lj_traceerr.h"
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
#include "lj_ffdef.h"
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

/* ---- Public C Zone Hooks (called from DST C++ & Lua) -------------------- */

LUA_API void starvejit_profiler_set_static_range(uintptr_t base, size_t size)
{
  sj_platform_init();
  g_sjprof.ro_base = base;
  g_sjprof.ro_end = base + size;
  if (g_sjprof.exe_base == 0) {
    g_sjprof.exe_base = base;
    g_sjprof.exe_end = base + size;
  } else if (base + size > g_sjprof.exe_end) {
    g_sjprof.exe_end = base + size;
  }
}

LUA_API void starvejit_profiler_set_host_info(const char *proc_name, uintptr_t exe_base)
{
  sj_platform_init();
  if (proc_name && proc_name[0])
    snprintf(g_sjprof.proc_name, sizeof(g_sjprof.proc_name), "%s", proc_name);
  if (exe_base) {
    g_sjprof.exe_base = exe_base;
    if (g_sjprof.ro_end > exe_base && g_sjprof.ro_end > g_sjprof.exe_end)
      g_sjprof.exe_end = g_sjprof.ro_end;
  }
}

LUA_API void starvejit_profiler_lua_enter(lua_State *L)
{
  UNUSED(L);
  sj_inc_rlx(&g_sjprof.lua_depth);
}

LUA_API void starvejit_profiler_lua_leave(lua_State *L)
{
  UNUSED(L);
  int32_t d = __atomic_sub_fetch(&g_sjprof.lua_depth, 1, __ATOMIC_RELAXED);
  if (d < 0) __atomic_store_n(&g_sjprof.lua_depth, 0, __ATOMIC_RELAXED);
}

/* Optional, diagnostic-only network phase observer. Only the engine's
   main thread, outside Lua, can run it. Never enter Lua with in_hook held:
   host calls from the observer can emit their own nested profiler zones. */
static void sj_observe_network(int entering)
{
  lua_State *L;
  if (g_sjprof.network_observer <= 0 || g_sjprof.observing_network ||
      !sj_load_acq(&g_sjprof.active) || !g_sjprof.g) return;
  L = mainthread(g_sjprof.g);
  if (L->cframe || L->status || !lua_checkstack(L, 2)) {
    g_sjprof.observer_errors++;
    return;
  }
  g_sjprof.observing_network = 1;
  lua_rawgeti(L, LUA_REGISTRYINDEX, g_sjprof.network_observer);
  lua_pushboolean(L, entering);
  if (lua_pcall(L, 1, 0, 0) != 0) {
    lua_pop(L, 1);
    g_sjprof.observer_errors++;
  }
  g_sjprof.observing_network = 0;
}

LUA_API void starvejit_profiler_zone_push(const char *name, const char *file,
                                          int line, uint8_t cat)
{
  UNUSED(file);
  UNUSED(line);
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_active_flag))) return;
  /* Automatic frames use the engine's paired zone hooks even if the
     caller disabled recording individual zones. */
  SJProfThread *th = sj_prof_get_thread();
  if (LJ_UNLIKELY(!th || (!g_sjprof.opt_zones && !th->is_main))) return;

  sj_inc_seq(&th->in_hook);
  if (LJ_UNLIKELY(!sj_load_acq(&g_sjprof.active))) {
    sj_dec_seq(&th->in_hook);
    return;
  }

  sj_thread_prepare_session(th, g_sjprof.session_gen);

  if (th->depth >= SJ_PROF_MAX_DEPTH) {
    th->overflow++;
    sj_dec_seq(&th->in_hook);
    return;
  }

  uint32_t name_id = sj_str_intern_cstr(th, name ? name : "(null)");
  SJProfStackFrame *f = &th->stack[th->depth];
  f->name_id = name_id;
  f->cat = cat;
  f->is_lua_update = (th->is_main &&
                      (name_id == g_sjprof.lua_update_id ||
                       name_id == g_sjprof.lua_wall_update_id ||
                       name_id == g_sjprof.lua_post_phys_id)) ? 1 : 0;
  /* Snapshot frame baseline at depth-0 frame_zone entry so pre-frame or
     inter-frame work (e.g. console commands) never leaks into this frame's
     lua/gc/jit/compile counters. */
  if (th->is_main && th->depth == 0 && name_id == g_sjprof.frame_zone_id &&
      g_sjprof.frame_zone_id != 0) {
    g_sjprof.prev_frame_lua_ns = g_sjprof.cum_lua_wall_ns;
    g_sjprof.prev_frame_gc_ns = g_sjprof.gc_total_wall_ns;
    g_sjprof.prev_frame_jit_ns = g_sjprof.jit_compile_wall_ns;
    g_sjprof.prev_frame_alloc_bytes = g_sjprof.alloc_total_bytes;
    g_sjprof.prev_frame_rec_abort_ns = g_sjprof.jit_rec_abort_wall_ns;
    g_sjprof.prev_frame_rec_work_ns = g_sjprof.jit_rec_ok_work_ns + g_sjprof.jit_rec_abort_work_ns;
    g_sjprof.prev_frame_compiles = g_sjprof.jit_compiles;
    g_sjprof.prev_frame_aborts = g_sjprof.jit_aborts;
    g_sjprof.prev_frame_flushes = g_sjprof.jit_flushes;
    g_sjprof.prev_frame_evicts = g_sjprof.jit_evicts;
    g_sjprof.prev_frame_texits = g_sjprof.jit_total_exits;
  }
  f->measure_cpu = (!sj_prof_cpu_is_coarse() ||
                    (th->is_main && th->depth == 0 &&
                     g_sjprof.frame_zone_id != 0 && name_id == g_sjprof.frame_zone_id)) ? 1 : 0;
  f->start_wall_ns = sj_wall_ns();
  f->start_cpu_ns = f->measure_cpu ? sj_prof_thread_cpu_ns() : 0;
  f->child_wall_ns = 0;
  f->child_cpu_ns = 0;
  th->depth++;
  sj_thread_update_snap(th);

  int observe = th->is_main && th->depth == 2 && g_sjprof.network_zone_id &&
                name_id == g_sjprof.network_zone_id;
  sj_dec_seq(&th->in_hook);
  if (observe) sj_observe_network(1);
}

LUA_API void starvejit_profiler_zone_pop(void)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_active_flag))) return;
  /* Automatic frames use the engine's paired zone hooks even if the
     caller disabled recording individual zones. */
  SJProfThread *th = sj_prof_get_thread();
  if (LJ_UNLIKELY(!th || (!g_sjprof.opt_zones && !th->is_main))) return;

  sj_inc_seq(&th->in_hook);
  if (LJ_UNLIKELY(!sj_load_acq(&g_sjprof.active))) {
    sj_dec_seq(&th->in_hook);
    return;
  }

  if (th->session_gen != g_sjprof.session_gen) {
    sj_dec_seq(&th->in_hook);
    return;
  }
  if (th->overflow > 0) {
    th->overflow--;
    sj_dec_seq(&th->in_hook);
    return;
  }
  if (th->depth <= 0) {
    sj_dec_seq(&th->in_hook);
    return;
  }

  uint64_t end_wall = sj_wall_ns();
  th->depth--;
  SJProfStackFrame f = th->stack[th->depth];
  uint64_t end_cpu = f.measure_cpu ? sj_prof_thread_cpu_ns() : 0;
  sj_thread_update_snap(th);

  uint64_t dur_wall = (end_wall >= f.start_wall_ns) ? (end_wall - f.start_wall_ns) : 0;
  uint64_t dur_cpu  = (end_cpu  >= f.start_cpu_ns)  ? (end_cpu  - f.start_cpu_ns)  : 0;
  uint64_t self_wall = (dur_wall >= f.child_wall_ns) ? (dur_wall - f.child_wall_ns) : 0;
  uint64_t self_cpu  = (dur_cpu  >= f.child_cpu_ns)  ? (dur_cpu  - f.child_cpu_ns)  : 0;

  int is_rec = 0;
  int gc_active_nest = (th->is_main && g_sjprof.gc_nest > 0) ? g_sjprof.gc_nest : 0;
  int attributed_to_gc = 0;
  if (gc_active_nest > 0 && gc_active_nest <= SJ_PROF_MAX_GC_NEST &&
      th->depth == g_sjprof.gc_base_depth[gc_active_nest - 1]) {
    g_sjprof.gc_child_wall_ns[gc_active_nest - 1] += dur_wall;
    g_sjprof.gc_child_cpu_ns[gc_active_nest - 1]  += dur_cpu;
    attributed_to_gc = 1;
  }
  if (th->depth > 0) {
    int d;
    if (!attributed_to_gc) {
      th->stack[th->depth - 1].child_wall_ns += dur_wall;
      th->stack[th->depth - 1].child_cpu_ns  += dur_cpu;
    }
    for (d = th->depth - 1; d >= 0; d--) {
      if (th->stack[d].name_id == f.name_id) { is_rec = 1; break; }
    }
  }

  if (g_sjprof.opt_zones)
    sj_thread_record_zstat(th, f.name_id, f.cat, dur_wall, self_wall, dur_cpu, self_cpu, is_rec);

  if (g_sjprof.opt_zones && dur_wall >= g_sjprof.opt_min_zone_ns) {
    SJProfEvent ev;
    ev.ts_ns = (f.start_wall_ns >= g_sjprof.start_wall_ns)
                 ? (f.start_wall_ns - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = dur_wall;
    ev.cpu_ns = dur_cpu;
    ev.name_id = f.name_id;
    ev.arg_id = 0;
    ev.aux = 0;
    ev.depth = (uint16_t)(th->depth + gc_active_nest +
                          ((th->is_main && g_sjprof.jit_rec_active) ? 1 : 0));
    ev.kind = SJ_PROF_EV_ZONE;
    ev.cat = f.cat;
    sj_thread_emit_event(th, &ev);
  }

  if (th->is_main) {
    if (f.is_lua_update)
      g_sjprof.cum_lua_wall_ns += dur_wall;
    if (th->depth == 0 && f.name_id == g_sjprof.frame_zone_id && g_sjprof.frame_zone_id != 0)
      sj_record_frame_snapshot(end_wall, dur_wall, dur_cpu);
  }

  int observe = th->is_main && th->depth == 1 && g_sjprof.network_zone_id &&
                f.name_id == g_sjprof.network_zone_id;
  sj_dec_seq(&th->in_hook);
  if (observe) sj_observe_network(0);
}

/* ---- Helper: Format source location without Lua allocations ------------- */

static const char *sj_find_path_segment(const char *s, const char *seg)
{
  const char *p = s;
  size_t seg_len = strlen(seg);
  while ((p = strstr(p, seg)) != NULL) {
    if (p == s || p[-1] == '/' || p[-1] == '\\')
      return p;
    p += seg_len;
  }
  return NULL;
}

static void sj_format_proto_loc(GCproto *pt, BCLine line, char *buf, size_t sz)
{
  if (!pt) {
    snprintf(buf, sz, "<unknown>");
    return;
  }
  GCstr *cn = proto_chunkname(pt);
  const char *s = strdata(cn);
  size_t len = cn->len;

  if (pt->firstline == ~(BCLine)0) {
    snprintf(buf, sz, "[builtin:%.*s]", (int)(len < 60 ? len : 60), s);
    return;
  }
  int is_path = 0;
  if (*s == '@' || *s == '=') {
    s++;
    len--;
    is_path = 1;
  } else if (len >= 4 && memcmp(s + len - 4, ".lua", 4) == 0 &&
             memchr(s, '\n', len) == NULL && memchr(s, '\r', len) == NULL) {
    /* DST's kleiloadlua passes filenames without leading '@' (e.g. "scripts/update.lua"
       or full mod paths >120 chars). */
    is_path = 1;
  }
  if (is_path) {
    /* Keep compact DST-friendly relative tail: check mods/ BEFORE scripts/
       at path-segment boundaries so .../mods/workshop-123/scripts/components/foo.lua
       preserves its mod prefix without false-matching my_mods/ or my_scripts/. */
    const char *sub = sj_find_path_segment(s, "mods/");
    if (!sub) sub = sj_find_path_segment(s, "mods\\");
    if (!sub) sub = sj_find_path_segment(s, "scripts/");
    if (!sub) sub = sj_find_path_segment(s, "scripts\\");
    if (sub) {
      s = sub;
      len = strlen(s);
    } else if (len > 64) {
      s += len - 64;
      len = 64;
    }
    snprintf(buf, sz, "%.*s:%d", (int)len, s, (int)(line >= 0 ? line : pt->firstline));
  } else {
    size_t i;
    for (i = 0; i < len && i < 36; i++)
      if ((unsigned char)s[i] < ' ') break;
    snprintf(buf, sz, "[str \"%.*s\"]:%d", (int)i, s,
             (int)(line >= 0 ? line : pt->firstline));
  }
}

/* ---- VM Internal Hooks: GC ---------------------------------------------- */

uint64_t sj_prof_gc_begin(global_State *g, int kind)
{
  UNUSED(kind);
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return 0;
  if (g != g_sjprof.g) return 0;
  int lvl = g_sjprof.gc_nest;
  if (lvl >= 0 && lvl < SJ_PROF_MAX_GC_NEST) {
    g_sjprof.gc_base_depth[lvl] = g_sjprof.main_thread ? g_sjprof.main_thread->depth : 0;
    g_sjprof.gc_child_wall_ns[lvl] = 0;
    g_sjprof.gc_child_cpu_ns[lvl] = 0;
  }
  g_sjprof.gc_nest++;
  return sj_wall_ns();
}

static void sj_prof_gc_end_impl(global_State *g, int kind,
                                uint64_t t0_wall, uint64_t t0_cpu,
                                size_t bytes_before,
                                const SJProfMinorGCStats *mstats)
{
  if (t0_wall == 0) return;
  if (g != g_sjprof.g) return;
  if (LJ_UNLIKELY(!sj_load_acq(&sj_prof_vm_flag) || !sj_load_acq(&g_sjprof.active))) {
    if (g_sjprof.gc_nest > 0) g_sjprof.gc_nest--;
    return;
  }

  uint64_t t1_wall = sj_wall_ns();
  uint64_t t1_cpu  = sj_prof_fast_cpu_ns();
  uint64_t dur_wall = (t1_wall >= t0_wall) ? (t1_wall - t0_wall) : 0;
  uint64_t dur_cpu  = (t1_cpu  >= t0_cpu)  ? (t1_cpu  - t0_cpu)  : 0;
  size_t bytes_after = (size_t)g->gc.total;
  uint64_t freed = (bytes_before > bytes_after) ? (uint64_t)(bytes_before - bytes_after) : 0;

  if (g_sjprof.gc_nest > 0) g_sjprof.gc_nest--;
  int lvl = g_sjprof.gc_nest;
  uint64_t child_w = 0, child_c = 0;
  if (lvl >= 0 && lvl < SJ_PROF_MAX_GC_NEST) {
    child_w = g_sjprof.gc_child_wall_ns[lvl];
    child_c = g_sjprof.gc_child_cpu_ns[lvl];
    g_sjprof.gc_child_wall_ns[lvl] = 0;
    g_sjprof.gc_child_cpu_ns[lvl] = 0;
  }
  uint64_t self_wall = (dur_wall >= child_w) ? (dur_wall - child_w) : 0;
  uint64_t self_cpu  = (dur_cpu  >= child_c) ? (dur_cpu  - child_c) : 0;
  if (lvl == 0) {
    g_sjprof.gc_total_wall_ns += dur_wall;
    if (g_sjprof.jit_rec_active) {
      g_sjprof.jit_rec_gc_wall_ns += dur_wall;
      g_sjprof.jit_rec_gc_cpu_ns  += dur_cpu;
    }
    if (g_sjprof.jit_rec_sess_active) {
      g_sjprof.jit_rec_sess_gc_wall_ns += dur_wall;
    }
  } else if (lvl - 1 < SJ_PROF_MAX_GC_NEST) {
    g_sjprof.gc_child_wall_ns[lvl - 1] += dur_wall;
    g_sjprof.gc_child_cpu_ns[lvl - 1]  += dur_cpu;
  }

  if (bytes_before > g_sjprof.gc_peak_bytes)
    g_sjprof.gc_peak_bytes = bytes_before;
  if (bytes_after > g_sjprof.gc_peak_bytes)
    g_sjprof.gc_peak_bytes = bytes_after;

  const char *zname = "GC:step";
  switch (kind) {
  case SJ_PROF_GC_MINOR:
    zname = "GC:minor";
    g_sjprof.gc_minor_count++;
    g_sjprof.gc_minor_wall_ns += dur_wall;
    if (dur_wall > g_sjprof.gc_minor_max_ns) g_sjprof.gc_minor_max_ns = dur_wall;
    g_sjprof.gc_minor_freed += freed;
    if (mstats) {
      g_sjprof.gc_minor_nursery_scanned += mstats->nursery_scanned;
      g_sjprof.gc_minor_remset_scanned += mstats->remset_scanned;
      g_sjprof.gc_minor_remset_bytes += mstats->remset_bytes;
      g_sjprof.gc_minor_oldweak_scanned += mstats->oldweak_scanned;
      g_sjprof.gc_minor_oldthreads_scanned += mstats->oldthreads_scanned;
      g_sjprof.gc_minor_str_dirty_buckets += mstats->str_dirty_buckets;
      g_sjprof.gc_minor_promoted_bytes += mstats->promoted_bytes;
      g_sjprof.gc_minor_promoted_objs += mstats->promoted_objs;
      g_sjprof.gc_minor_freed_bytes += (mstats->freed_bytes > freed) ? mstats->freed_bytes : freed;
      g_sjprof.gc_minor_freed_objs += mstats->freed_objs;
    } else {
      g_sjprof.gc_minor_freed_bytes += freed;
    }
    break;
  case SJ_PROF_GC_ATOMIC:
    zname = "GC:atomic";
    g_sjprof.gc_atomic_count++;
    g_sjprof.gc_atomic_wall_ns += dur_wall;
    if (dur_wall > g_sjprof.gc_atomic_max_ns) g_sjprof.gc_atomic_max_ns = dur_wall;
    break;
  case SJ_PROF_GC_FULL:
    zname = "GC:full";
    g_sjprof.gc_full_count++;
    g_sjprof.gc_full_wall_ns += dur_wall;
    if (dur_wall > g_sjprof.gc_full_max_ns) g_sjprof.gc_full_max_ns = dur_wall;
    break;
  case SJ_PROF_GC_MAJOR_STEP:
  default:
    zname = "GC:major_step";
    g_sjprof.gc_major_step_count++;
    g_sjprof.gc_major_step_wall_ns += dur_wall;
    if (dur_wall > g_sjprof.gc_major_step_max_ns) g_sjprof.gc_major_step_max_ns = dur_wall;
    break;
  }

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    uint32_t name_id = sj_str_intern_cstr(th, zname);
    sj_thread_record_zstat(th, name_id, SJ_PROF_CAT_VM_GC, dur_wall, self_wall, dur_cpu, self_cpu, 0);
    if (g_sjprof.gc_nest == 0 && th->depth > 0) {
      th->stack[th->depth - 1].child_wall_ns += dur_wall;
      th->stack[th->depth - 1].child_cpu_ns  += dur_cpu;
    }
    if (dur_wall >= g_sjprof.opt_min_zone_ns) {
      SJProfEvent ev;
      ev.ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
      ev.dur_ns = dur_wall;
      ev.cpu_ns = dur_cpu;
      ev.name_id = name_id;
      ev.arg_id = 0;
      if (kind == SJ_PROF_GC_MINOR && mstats && dur_wall >= 200000ULL) {
        char det[160];
        snprintf(det, sizeof(det),
                 "nursery=%llu remset=%llu(%lluKB) prom=%lluKB freed=%lluKB",
                 (unsigned long long)mstats->nursery_scanned,
                 (unsigned long long)mstats->remset_scanned,
                 (unsigned long long)(mstats->remset_bytes >> 10),
                 (unsigned long long)(mstats->promoted_bytes >> 10),
                 (unsigned long long)(freed >> 10));
        ev.arg_id = sj_str_intern_th(th, det, strlen(det));
      }
      ev.aux = (uint32_t)(freed >> 10);  /* Freed KB */
      ev.depth = (uint16_t)(th->depth + g_sjprof.gc_nest + (g_sjprof.jit_rec_active ? 1 : 0));
      ev.kind = SJ_PROF_EV_ZONE;
      ev.cat = SJ_PROF_CAT_VM_GC;
      sj_thread_emit_event(th, &ev);
    }
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_gc_end(global_State *g, int kind, uint64_t t0_wall, uint64_t t0_cpu,
                    size_t bytes_before)
{
  sj_prof_gc_end_impl(g, kind, t0_wall, t0_cpu, bytes_before, NULL);
}

void sj_prof_gc_minor_end(global_State *g, uint64_t t0_wall, uint64_t t0_cpu,
                          size_t bytes_before, const SJProfMinorGCStats *mstats)
{
  sj_prof_gc_end_impl(g, SJ_PROF_GC_MINOR, t0_wall, t0_cpu, bytes_before, mstats);
}

/* Safe frame function check: verifies LJ_FR2 tag before dereferencing frame_gc. */
static inline int sj_frame_is_func(lua_State *L, cTValue *frame)
{
#if LJ_FR2
  if (!tvisfunc(frame - 1)) return 0;
#endif
  GCobj *fo = frame_gc(frame);
  return (fo != NULL && fo != obj2gco(L) && fo->gch.gct == ~LJ_TFUNC);
}

/* ---- VM Internal Hooks: JIT --------------------------------------------- */

#if LJ_HASJIT

static inline uint16_t sj_trace_gen(uint32_t traceno)
{
  return (g_sjprof.trace_meta && traceno < SJ_PROF_MAX_TRACES)
           ? g_sjprof.trace_meta[traceno].gen : 0u;
}

static uint32_t sj_hash_ptr32(uintptr_t v)
{
  uint64_t x = (uint64_t)v;
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  uint32_t h = (uint32_t)(x ^ (x >> 32));
  return h ? h : 1u;
}

static SJProfTExitEntry *sj_texit_find(uint32_t traceno, uint32_t exitno,
                                       uint16_t gen, int create, int *is_new)
{
  if (is_new) *is_new = 0;
  if (!g_sjprof.texits) return NULL;
  uint32_t mask = SJ_PROF_TEXIT_SLOTS - 1u;
  uint32_t slot = ((traceno * 2654435761u) ^ (exitno * 2246822519u) ^
                   ((uint32_t)gen * 3266489917u)) & mask;
  uint32_t i;
  for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++) {
    SJProfTExitEntry *te = &g_sjprof.texits[(slot + i) & mask];
    if (te->count == 0 && te->abort_count == 0) {
      if (!create) return NULL;
      memset(te, 0, sizeof(*te));
      te->traceno = traceno;
      te->exitno = exitno;
      te->gen = gen;
      if (is_new) *is_new = 1;
      return te;
    }
    if (te->traceno == traceno && te->exitno == exitno && te->gen == gen)
      return te;
  }
  return NULL;
}

static void sj_texit_record_key(SJProfTExitEntry *te, uintptr_t key)
{
  if (!te || key == 0) return;
  uint32_t kh = sj_hash_ptr32(key);
  if (!te->key_overflow) {
    uint32_t n = te->distinct_keys < 16u ? (uint32_t)te->distinct_keys : 16u;
    uint32_t i;
    for (i = 0; i < n; i++) {
      if (te->key_slots[i] == kh) return;
    }
    if (n < 16u) {
      te->key_slots[n] = kh;
      te->distinct_keys++;
      uint32_t bit = kh & 255u;
      te->key_bloom[bit >> 6] |= (1ULL << (bit & 63u));
      return;
    }
    te->key_overflow = 1;
  }
  {
    uint32_t bit = kh & 255u;
    uint64_t mask = 1ULL << (bit & 63u);
    if ((te->key_bloom[bit >> 6] & mask) == 0) {
      te->key_bloom[bit >> 6] |= mask;
      if (te->distinct_keys < 65535u) te->distinct_keys++;
    }
  }
}

static uintptr_t sj_extract_exit_poly_key(lua_State *L, const BCIns *pc, uint8_t pic_kind)
{
  if (!L || !pc || !tvref(L->stack) || !L->base) return 0;
  cTValue *lim = tvref(L->maxstack);
  if (L->base >= lim) return 0;
  BCOp op = bc_op(*pc);
  switch (op) {
  case BC_CALL: case BC_CALLT: case BC_CALLM: case BC_CALLMT: {
    BCReg a = bc_a(*pc);
    if (L->base + a < lim) {
      cTValue *tv = L->base + a;
      if (tvisfunc(tv)) {
        GCfunc *fn = funcV(tv);
        if (isluafunc(fn))
          return (pic_kind == 1) ? (uintptr_t)fn : (uintptr_t)proto_bc(funcproto(fn));
        return fn->c.f ? (uintptr_t)fn->c.f : (uintptr_t)fn;
      }
      if (tvistab(tv) && tabref(tabV(tv)->metatable))
        return (uintptr_t)tabref(tabV(tv)->metatable);
    }
    break;
  }
  case BC_ITERC: case BC_ITERN: {
    BCReg a = bc_a(*pc);
    if (a >= 3 && L->base + (a - 3) < lim) {
      cTValue *tv = L->base + (a - 3);
      if (tvisfunc(tv)) {
        GCfunc *fn = funcV(tv);
        if (isluafunc(fn))
          return (pic_kind == 1) ? (uintptr_t)fn : (uintptr_t)proto_bc(funcproto(fn));
        return fn->c.f ? (uintptr_t)fn->c.f : (uintptr_t)fn;
      }
    }
    break;
  }
  case BC_TGETV: case BC_TGETS: case BC_TGETB: case BC_TGETR:
  case BC_TSETV: case BC_TSETS: case BC_TSETB: case BC_TSETR: {
    BCReg b = bc_b(*pc);
    if (L->base + b < lim) {
      cTValue *tv = L->base + b;
      if (tvistab(tv)) {
        GCtab *t = tabV(tv);
        GCtab *mt = tabref(t->metatable);
        if (mt) return (uintptr_t)mt;
        return ((uintptr_t)(t->hmask + 1u) << 16) ^ (uintptr_t)(t->asize + 1u);
      } else if (tvisudata(tv)) {
        GCtab *mt = tabref(udataV(tv)->metatable);
        if (mt) return (uintptr_t)mt;
      }
    }
    break;
  }
  default:
    if (op >= BC_FUNCF && L->base > tvref(L->stack) + LJ_FR2) {
      if (sj_frame_is_func(L, L->base - 1)) {
        GCfunc *fn = frame_func(L->base - 1);
        if (isluafunc(fn))
          return (pic_kind == 1) ? (uintptr_t)fn : (uintptr_t)proto_bc(funcproto(fn));
        return fn->c.f ? (uintptr_t)fn->c.f : (uintptr_t)fn;
      }
    }
    break;
  }
  return 0;
}

static void sj_emit_rec_span(uint64_t t0_wall, uint64_t dur_ns, uint64_t work_ns,
                             uint32_t traceno, uint32_t parent, uint32_t exitno,
                             uint32_t loc_id, uint32_t reason_id,
                             uint32_t nins, uint32_t nsnap, uint32_t bc_count,
                             uint32_t retries, uint8_t outcome)
{
  if (!g_sjprof.rec_spans || g_sjprof.num_rec_spans >= g_sjprof.rec_spans_cap)
    return;
  SJProfJitRecSpan *sp = &g_sjprof.rec_spans[g_sjprof.num_rec_spans++];
  sp->ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
  sp->dur_ns = dur_ns;
  sp->work_ns = work_ns;
  sp->traceno = traceno;
  sp->parent = parent;
  sp->exitno = exitno;
  sp->loc_str_id = loc_id;
  sp->reason_str_id = reason_id;
  sp->nins = (nins > 65535u) ? 65535u : (uint16_t)nins;
  sp->nsnap = (nsnap > 65535u) ? 65535u : (uint16_t)nsnap;
  sp->bc_count = (bc_count > 65535u) ? 65535u : (uint16_t)bc_count;
  sp->retries = (retries > 255u) ? 255u : (uint8_t)retries;
  sp->outcome = outcome;
}

static void sj_populate_trace_meta(jit_State *J, GCtrace *T, SJProfThread *th,
                                   int is_new_compile)
{
  if (!T || !g_sjprof.trace_meta) return;
  TraceNo tr = T->traceno;
  if (tr == 0 || tr >= SJ_PROF_MAX_TRACES) return;

  SJProfTraceMeta *tm = &g_sjprof.trace_meta[tr];
  if (is_new_compile && tm->seen)
    tm->gen++;
  char loc[160];
  GCproto *pt = gcref(T->startpt) ? &gcref(T->startpt)->pt : NULL;
  const BCIns *spc = mref(T->startpc, const BCIns);
  BCLine line = (pt && spc && spc >= proto_bc(pt) && spc < proto_bc(pt) + pt->sizebc)
                  ? lj_debug_line(pt, proto_bcpos(pt, spc))
                  : (pt ? pt->firstline : 0);
  sj_format_proto_loc(pt, line, loc, sizeof(loc));

  tm->loc_str_id = sj_str_intern_th(th, loc, strlen(loc));
  tm->parent = T->root ? (uint32_t)T->root : 0;
  tm->imm_parent = J->parent;
  tm->exitno = (uint16_t)J->exitno;
  tm->linktype = T->linktype;
  tm->pic_hub = T->sj_pic ? 1 : 0;
  tm->nins = (uint32_t)(T->nins > REF_BIAS ? (T->nins - REF_BIAS) : 0);
  tm->szmcode = (uint32_t)T->szmcode;
  tm->last_abort_reason_id = 0;
  tm->last_abort_err = 0;
  /* If this is a side-trace LJ_TRLINK_INTERP fallback stub, link its parent exit's last abort reason
     and mark the parent exit's final frozen state (since the stub jumps straight to vm_exit_interp!). */
  if (is_new_compile && J->parent != 0 && T->linktype == LJ_TRLINK_INTERP) {
    SJProfTExitEntry *pte = sj_texit_find(J->parent, J->exitno, sj_trace_gen(J->parent), 0, NULL);
    if (pte) {
      if (pte->last_abort_reason_id != 0) {
        tm->last_abort_reason_id = pte->last_abort_reason_id;
        tm->last_abort_err = pte->last_abort_err;
      }
      GCtrace *R = (T->root && T->root < J->sizetrace) ? traceref(J, T->root) : NULL;
      if (R && R->nchild >= (uint16_t)J->param[JIT_P_maxside])
        pte->exit_state = SJ_PROF_EXIT_MAXSIDE;
      else if (pte->abort_count > 0)
        pte->exit_state = SJ_PROF_EXIT_SNAP_DONE_ABORT;
      else
        pte->exit_state = SJ_PROF_EXIT_SNAP_DONE_TAIL;
    }
  }
  tm->seen = 1;
}

void sj_prof_trace_record_begin(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  uint64_t now = sj_wall_ns();
  g_sjprof.jit_rec_sess_active = 1;
  g_sjprof.jit_rec_is_side = J->parent ? 1 : (J->exitno ? 2 : 0);
  g_sjprof.jit_rec_cur_retries = 0;
  g_sjprof.jit_rec_cur_traceno = J->cur.traceno;
  g_sjprof.jit_rec_cur_parent = J->parent;
  g_sjprof.jit_rec_cur_exitno = J->exitno;
  g_sjprof.jit_rec_cur_bc_count = 0;
  g_sjprof.jit_rec_sess_start_wall = now;
  g_sjprof.jit_rec_sess_end_wall = 0;
  g_sjprof.jit_rec_sess_gc_wall_ns = 0;
  g_sjprof.jit_rec_sess_work_ns = 0;
  g_sjprof.jit_rec_step_t0 = now;
  g_sjprof.jit_rec_cur_loc_id = 0;

  SJProfThread *th = g_sjprof.main_thread;
  if (th && sj_load_acq(&g_sjprof.active)) {
    GCproto *pt = J->pt;
    const BCIns *pc = J->pc;
    if (!pt && gcref(J->cur.startpt)) {
      pt = &gcref(J->cur.startpt)->pt;
      pc = mref(J->cur.startpc, const BCIns);
    }
    if (pt) {
      char loc[160];
      BCLine line = (pc && pc >= proto_bc(pt) && pc < proto_bc(pt) + pt->sizebc)
                      ? lj_debug_line(pt, proto_bcpos(pt, pc))
                      : pt->firstline;
      sj_format_proto_loc(pt, line, loc, sizeof(loc));
      g_sjprof.jit_rec_cur_loc_id = sj_str_intern_th(th, loc, strlen(loc));
    }
  }
}

void sj_prof_trace_record_setup_end(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  if (g_sjprof.jit_rec_step_t0 != 0) {
    uint64_t now = sj_wall_ns();
    if (now > g_sjprof.jit_rec_step_t0)
      g_sjprof.jit_rec_sess_work_ns += (now - g_sjprof.jit_rec_step_t0);
    g_sjprof.jit_rec_step_t0 = 0;
  }
}

void sj_prof_trace_record_step_begin(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  g_sjprof.jit_rec_step_t0 = sj_wall_ns();
}

void sj_prof_trace_record_step_end(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  if (g_sjprof.jit_rec_step_t0 != 0) {
    uint64_t now = sj_wall_ns();
    if (now > g_sjprof.jit_rec_step_t0)
      g_sjprof.jit_rec_sess_work_ns += (now - g_sjprof.jit_rec_step_t0);
    g_sjprof.jit_rec_step_t0 = 0;
  }
  if (g_sjprof.jit_rec_sess_active)
    g_sjprof.jit_rec_cur_bc_count++;
}

void sj_prof_trace_compile_begin(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  uint64_t now = sj_wall_ns();
  if (g_sjprof.jit_rec_step_t0 != 0) {
    if (now > g_sjprof.jit_rec_step_t0)
      g_sjprof.jit_rec_sess_work_ns += (now - g_sjprof.jit_rec_step_t0);
    g_sjprof.jit_rec_step_t0 = 0;
  }
  if (g_sjprof.jit_rec_sess_active)
    g_sjprof.jit_rec_sess_end_wall = now;
  g_sjprof.jit_rec_active = 1;
  g_sjprof.jit_rec_start_wall = now;
  g_sjprof.jit_rec_start_cpu  = sj_prof_fast_cpu_ns();
  g_sjprof.jit_rec_gc_wall_ns = 0;
  g_sjprof.jit_rec_gc_cpu_ns  = 0;
}

void sj_prof_trace_compile_cancel(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  g_sjprof.jit_rec_retries++;
  if (g_sjprof.jit_rec_sess_active) {
    g_sjprof.jit_rec_cur_retries++;
    g_sjprof.jit_rec_sess_end_wall = 0;
  }
  if (g_sjprof.jit_rec_active) {
    uint64_t now_wall = sj_wall_ns();
    uint64_t d = (now_wall >= g_sjprof.jit_rec_start_wall)
                   ? (now_wall - g_sjprof.jit_rec_start_wall) : 0;
    uint64_t self_d = (d >= g_sjprof.jit_rec_gc_wall_ns)
                        ? (d - g_sjprof.jit_rec_gc_wall_ns) : 0;
    g_sjprof.jit_compile_wall_ns += self_d;
    if (g_sjprof.jit_rec_sess_active)
      g_sjprof.jit_rec_sess_work_ns += self_d;
    g_sjprof.jit_rec_active = 0;
    g_sjprof.jit_rec_gc_wall_ns = 0;
    g_sjprof.jit_rec_gc_cpu_ns  = 0;
  }
}

void sj_prof_trace_retry(jit_State *J, TraceError e)
{
  UNUSED(e);
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  g_sjprof.jit_rec_retries++;
  if (g_sjprof.jit_rec_sess_active)
    g_sjprof.jit_rec_cur_retries++;
}

void sj_prof_pic_event(jit_State *J, TraceNo hub, ExitNo exitno,
                       uint8_t ev_kind, uint16_t pic_count)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  switch (ev_kind) {
  case SJ_PROF_PIC_EV_ARM:
    g_sjprof.jit_pic_armed++;
    if (g_sjprof.trace_meta && hub > 0 && hub < SJ_PROF_MAX_TRACES)
      g_sjprof.trace_meta[hub].pic_hub = 1;
    break;
  case SJ_PROF_PIC_EV_PROMOTE:
    g_sjprof.jit_pic_promoted++;
    g_sjprof.jit_pic_inserts += 2;
    if (g_sjprof.trace_meta && hub > 0 && hub < SJ_PROF_MAX_TRACES)
      g_sjprof.trace_meta[hub].pic_hub = 1;
    break;
  case SJ_PROF_PIC_EV_INSERT:
    g_sjprof.jit_pic_inserts++;
    break;
  case SJ_PROF_PIC_EV_FULL:
    break;
  case SJ_PROF_PIC_EV_CLOSE:
    break;
  default:
    break;
  }
  SJProfTExitEntry *te = sj_texit_find(hub, exitno, sj_trace_gen(hub), 0, NULL);
  if (te) {
    te->pic_count = pic_count;
    if (ev_kind == SJ_PROF_PIC_EV_PROMOTE || ev_kind == SJ_PROF_PIC_EV_INSERT ||
        ev_kind == SJ_PROF_PIC_EV_FULL)
      te->pic_has_stub = 1;
    if (ev_kind == SJ_PROF_PIC_EV_ARM)
      te->exit_state = SJ_PROF_EXIT_PIC_WARMING;
    else if (ev_kind == SJ_PROF_PIC_EV_PROMOTE)
      te->exit_state = SJ_PROF_EXIT_PIC_MISS;
    else if (ev_kind == SJ_PROF_PIC_EV_FULL)
      te->exit_state = SJ_PROF_EXIT_PIC_FULL;
    else if (ev_kind == SJ_PROF_PIC_EV_CLOSE)
      te->exit_state = SJ_PROF_EXIT_PIC_CLOSED;
  }
}

void sj_prof_trace_stop(jit_State *J, GCtrace *T)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;

  uint64_t t1_wall = sj_wall_ns();
  uint64_t t1_cpu  = sj_prof_fast_cpu_ns();
  uint64_t t0_wall = g_sjprof.jit_rec_active ? g_sjprof.jit_rec_start_wall : t1_wall;
  uint64_t t0_cpu  = g_sjprof.jit_rec_active ? g_sjprof.jit_rec_start_cpu  : t1_cpu;
  uint64_t gc_sub_w = g_sjprof.jit_rec_active ? g_sjprof.jit_rec_gc_wall_ns : 0;
  uint64_t gc_sub_c = g_sjprof.jit_rec_active ? g_sjprof.jit_rec_gc_cpu_ns  : 0;
  uint64_t dur_wall = (t1_wall >= t0_wall) ? (t1_wall - t0_wall) : 0;
  uint64_t dur_cpu  = (t1_cpu  >= t0_cpu)  ? (t1_cpu  - t0_cpu)  : 0;
  uint64_t self_wall = (dur_wall >= gc_sub_w) ? (dur_wall - gc_sub_w) : 0;
  uint64_t self_cpu  = (dur_cpu  >= gc_sub_c) ? (dur_cpu  - gc_sub_c) : 0;
  g_sjprof.jit_rec_active = 0;
  g_sjprof.jit_rec_gc_wall_ns = 0;
  g_sjprof.jit_rec_gc_cpu_ns  = 0;

  uint32_t tr_nins = (T && T->nins > REF_BIAS) ? (uint32_t)(T->nins - REF_BIAS) : 0u;
  uint32_t tr_nsnap = T ? (uint32_t)T->nsnap : 0u;

  /* Close successful recording phase session */
  if (g_sjprof.jit_rec_sess_active) {
    uint64_t rec_t0 = g_sjprof.jit_rec_sess_start_wall;
    uint64_t rec_t1 = g_sjprof.jit_rec_sess_end_wall ? g_sjprof.jit_rec_sess_end_wall : t0_wall;
    if (rec_t1 < rec_t0) rec_t1 = rec_t0;
    uint64_t rec_dur = rec_t1 - rec_t0;
    uint64_t rec_self = (rec_dur >= g_sjprof.jit_rec_sess_gc_wall_ns)
                          ? (rec_dur - g_sjprof.jit_rec_sess_gc_wall_ns) : 0;
    uint64_t rec_work = g_sjprof.jit_rec_sess_work_ns;
    if (rec_work > rec_self) rec_work = rec_self;
    g_sjprof.jit_rec_ok_count++;
    g_sjprof.jit_rec_ok_wall_ns += rec_self;
    g_sjprof.jit_rec_ok_work_ns += rec_work;
    g_sjprof.jit_rec_ok_ir += tr_nins;
    g_sjprof.jit_rec_ok_snap += tr_nsnap;
    sj_emit_rec_span(rec_t0, rec_dur, rec_work,
                     T ? (uint32_t)T->traceno : g_sjprof.jit_rec_cur_traceno,
                     g_sjprof.jit_rec_cur_parent, g_sjprof.jit_rec_cur_exitno,
                     g_sjprof.jit_rec_cur_loc_id, 0,
                     tr_nins, tr_nsnap, g_sjprof.jit_rec_cur_bc_count,
                     g_sjprof.jit_rec_cur_retries, g_sjprof.jit_rec_is_side);
    g_sjprof.jit_rec_sess_active = 0;
    g_sjprof.jit_rec_step_t0 = 0;
    g_sjprof.jit_rec_sess_end_wall = 0;
  }

  g_sjprof.jit_compiles++;
  if (J->parent != 0) g_sjprof.jit_side_traces++;
  g_sjprof.jit_active_traces++;
  g_sjprof.jit_compile_wall_ns += self_wall;
  if (dur_wall > g_sjprof.jit_compile_max_ns)
    g_sjprof.jit_compile_max_ns = dur_wall;

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    sj_populate_trace_meta(J, T, th, 1);
    uint32_t name_id = sj_str_intern_cstr(th, J->parent ? "JIT:compile_side" : "JIT:compile");
    sj_thread_record_zstat(th, name_id, SJ_PROF_CAT_VM_JIT, dur_wall, self_wall, dur_cpu, self_cpu, 0);
    if (th->depth > 0) {
      th->stack[th->depth - 1].child_wall_ns += self_wall;
      th->stack[th->depth - 1].child_cpu_ns  += self_cpu;
    }

    if (dur_wall >= g_sjprof.opt_min_zone_ns) {
      uint32_t trno = T ? (uint32_t)T->traceno : 0u;
      SJProfEvent ev;
      ev.ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
      ev.dur_ns = dur_wall;
      ev.cpu_ns = dur_cpu;
      ev.name_id = name_id;
      ev.arg_id = (trno > 0u && trno < SJ_PROF_MAX_TRACES && g_sjprof.trace_meta)
                    ? g_sjprof.trace_meta[trno].loc_str_id : 0;
      ev.aux = trno;
      ev.depth = (uint16_t)th->depth;
      ev.kind = SJ_PROF_EV_ZONE;
      ev.cat = SJ_PROF_CAT_VM_JIT;
      sj_thread_emit_event(th, &ev);
    }
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_trace_abort(jit_State *J, TraceError e)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;

  uint64_t now_wall = sj_wall_ns();
  if (g_sjprof.jit_rec_step_t0 != 0) {
    if (now_wall > g_sjprof.jit_rec_step_t0)
      g_sjprof.jit_rec_sess_work_ns += (now_wall - g_sjprof.jit_rec_step_t0);
    g_sjprof.jit_rec_step_t0 = 0;
    if (g_sjprof.jit_rec_sess_active)
      g_sjprof.jit_rec_cur_bc_count++;
  }
  if (e == LJ_TRERR_RETRY) {
    g_sjprof.jit_rec_retries++;
    if (g_sjprof.jit_rec_sess_active)
      g_sjprof.jit_rec_cur_retries++;
  }
  if (g_sjprof.jit_rec_active) {
    uint64_t d = (now_wall >= g_sjprof.jit_rec_start_wall)
                   ? (now_wall - g_sjprof.jit_rec_start_wall) : 0;
    uint64_t self_d = (d >= g_sjprof.jit_rec_gc_wall_ns) ? (d - g_sjprof.jit_rec_gc_wall_ns) : 0;
    g_sjprof.jit_compile_wall_ns += self_d;
    if (g_sjprof.jit_rec_sess_active)
      g_sjprof.jit_rec_sess_work_ns += self_d;
    g_sjprof.jit_rec_active = 0;
    g_sjprof.jit_rec_gc_wall_ns = 0;
    g_sjprof.jit_rec_gc_cpu_ns  = 0;
  }

  uint32_t wasted_ir = (J->cur.nins > REF_BIAS) ? (uint32_t)(J->cur.nins - REF_BIAS) : 0u;
  uint32_t wasted_snap = (uint32_t)J->cur.nsnap;
  uint64_t rec_t0 = now_wall, rec_dur = 0, rec_self = 0, rec_work = 0;
  uint32_t cur_retries = 0, cur_bc = 0, cur_tr = J->cur.traceno;
  uint32_t cur_par = J->parent, cur_ex = J->exitno;
  uint8_t cur_is_side = J->parent ? 1 : (J->exitno ? 2 : 0);
  int had_sess = 0;

  if (g_sjprof.jit_rec_sess_active) {
    had_sess = 1;
    rec_t0 = g_sjprof.jit_rec_sess_start_wall;
    rec_dur = (now_wall >= rec_t0) ? (now_wall - rec_t0) : 0;
    rec_self = (rec_dur >= g_sjprof.jit_rec_sess_gc_wall_ns)
                 ? (rec_dur - g_sjprof.jit_rec_sess_gc_wall_ns) : 0;
    rec_work = g_sjprof.jit_rec_sess_work_ns;
    if (rec_work > rec_self) rec_work = rec_self;
    cur_retries = g_sjprof.jit_rec_cur_retries;
    cur_bc = g_sjprof.jit_rec_cur_bc_count;
    cur_is_side = g_sjprof.jit_rec_is_side;

    g_sjprof.jit_rec_abort_count++;
    g_sjprof.jit_rec_abort_wall_ns += rec_self;
    g_sjprof.jit_rec_abort_work_ns += rec_work;
    g_sjprof.jit_rec_abort_ir += wasted_ir;
    g_sjprof.jit_rec_abort_snap += wasted_snap;
    if (rec_self > g_sjprof.jit_rec_max_abort_ns)
      g_sjprof.jit_rec_max_abort_ns = rec_self;
    g_sjprof.jit_rec_sess_active = 0;
    g_sjprof.jit_rec_sess_end_wall = 0;
  }

  g_sjprof.jit_aborts++;

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    char loc[160];
    char reason[128];
    GCproto *pt = J->pt;
    const BCIns *pc = J->pc;
    if (!pt && gcref(J->cur.startpt)) {
      pt = &gcref(J->cur.startpt)->pt;
      pc = mref(J->cur.startpc, const BCIns);
    }
    BCLine line = (pt && pc && pc >= proto_bc(pt) && pc < proto_bc(pt) + pt->sizebc)
                    ? lj_debug_line(pt, proto_bcpos(pt, pc))
                    : (pt ? pt->firstline : 0);
    sj_format_proto_loc(pt, line, loc, sizeof(loc));

    if (e == LJ_TRERR_NYIBC && tvisnumber(&J->errinfo)) {
      int op = numberVint(&J->errinfo);
      const char *bcn = (op >= 0 && op < (int)BC__MAX) ? sj_bc_names[op] : "?";
      snprintf(reason, sizeof(reason), "NYI: bytecode %s", bcn);
    } else if (e == LJ_TRERR_NYIFFU) {
      int ffid = -1;
      if (tvisnumber(&J->errinfo)) ffid = numberVint(&J->errinfo);
      else if (tvisfunc(&J->errinfo) && !isluafunc(funcV(&J->errinfo))) ffid = (int)funcV(&J->errinfo)->c.ffid;
      else if (J->fn && !isluafunc(J->fn)) ffid = (int)J->fn->c.ffid;
      if (ffid >= 2 && ffid < (int)FF__MAX && sj_ff_names[ffid])
        snprintf(reason, sizeof(reason), "NYI: unsupported FastFunc %s", sj_ff_names[ffid]);
      else if (tvisstr(&J->errinfo))
        snprintf(reason, sizeof(reason), "NYI: unsupported FastFunc %s", strVdata(&J->errinfo));
      else
        snprintf(reason, sizeof(reason), "NYI: unsupported FastFunc");
    } else if (e == LJ_TRERR_NYIIR && tvisnumber(&J->errinfo)) {
      snprintf(reason, sizeof(reason), "NYI: IR #%d", numberVint(&J->errinfo));
    } else if ((uint32_t)e < (uint32_t)LJ_TRERR__MAX && sj_trerr_names[e]) {
      snprintf(reason, sizeof(reason), "%s", sj_trerr_names[e]);
    } else {
      snprintf(reason, sizeof(reason), "trace error #%d", (int)e);
    }

    uint32_t loc_id = sj_str_intern_th(th, loc, strlen(loc));
    uint32_t rsn_id = sj_str_intern_th(th, reason, strlen(reason));

    if (had_sess) {
      sj_emit_rec_span(rec_t0, rec_dur, rec_work,
                       cur_tr, cur_par, cur_ex,
                       loc_id ? loc_id : g_sjprof.jit_rec_cur_loc_id, rsn_id,
                       wasted_ir, wasted_snap, cur_bc, cur_retries,
                       (uint8_t)(3u + cur_is_side));
    }

    /* Link last abort reason onto parent side-exit hotspot! */
    if (J->parent != 0) {
      SJProfTExitEntry *te = sj_texit_find(J->parent, J->exitno, sj_trace_gen(J->parent), 1, NULL);
      if (te) {
        te->abort_count++;
        te->last_abort_err = (uint16_t)e;
        te->last_abort_reason_id = rsn_id;
        if (te->snap_loc_str_id == 0)
          te->snap_loc_str_id = g_sjprof.jit_rec_cur_loc_id ? g_sjprof.jit_rec_cur_loc_id : loc_id;
        if (J->parent < J->sizetrace) {
          GCtrace *P = traceref(J, J->parent);
          if (P && J->exitno < P->nsnap && P->snap[J->exitno].count == SNAPCOUNT_DONE)
            te->exit_state = te->pic_has_stub ? SJ_PROF_EXIT_PIC_CLOSED : SJ_PROF_EXIT_SNAP_DONE_ABORT;
        }
      }
    }

    /* Aggregate into aborts hash table with wasted recording cost */
    if (g_sjprof.aborts) {
      uint32_t mask = SJ_PROF_ABORT_SLOTS - 1u;
      uint32_t slot = ((loc_id * 2654435761u) ^ (rsn_id * 2246822519u)) & mask;
      uint32_t i;
      for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++) {
        SJProfAbortEntry *ae = &g_sjprof.aborts[(slot + i) & mask];
        if (ae->count == 0) {
          ae->loc_str_id = loc_id;
          ae->reason_str_id = rsn_id;
          ae->err_code = (uint32_t)e;
          ae->count = 1;
          ae->wasted_wall_ns = rec_self;
          ae->wasted_work_ns = rec_work;
          ae->wasted_ir = wasted_ir;
          ae->wasted_snap = wasted_snap;
          ae->retries = cur_retries;
          break;
        }
        if (ae->loc_str_id == loc_id && ae->reason_str_id == rsn_id) {
          ae->count++;
          ae->wasted_wall_ns += rec_self;
          ae->wasted_work_ns += rec_work;
          ae->wasted_ir += wasted_ir;
          ae->wasted_snap += wasted_snap;
          ae->retries += cur_retries;
          break;
        }
      }
    }

    if (g_sjprof.jit_abort_instants < SJ_PROF_MAX_ABORT_INSTANTS) {
      char detail[256];
      snprintf(detail, sizeof(detail), "%s @ %s (ir=%u snap=%u work=%.1fus)",
               reason, loc, wasted_ir, wasted_snap, (double)rec_work / 1000.0);
      SJProfEvent ev;
      ev.ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
      ev.dur_ns = 0;
      ev.cpu_ns = 0;
      ev.name_id = sj_str_intern_cstr(th, "JIT:abort");
      ev.arg_id = sj_str_intern_th(th, detail, strlen(detail));
      ev.aux = (uint32_t)e;
      ev.depth = (uint16_t)th->depth;
      ev.kind = SJ_PROF_EV_INSTANT;
      ev.cat = SJ_PROF_CAT_VM_JIT;
      sj_thread_emit_event(th, &ev);
      g_sjprof.jit_abort_instants++;
    }
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_set_flush_reason(jit_State *J, uint8_t reason)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  if (reason < SJ_PROF_FLUSH__MAX)
    g_sjprof.jit_pending_flush_reason = reason;
}

void sj_prof_set_flush_reason_default(jit_State *J, uint8_t reason)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;
  if (g_sjprof.jit_pending_flush_reason == SJ_PROF_FLUSH_UNKNOWN &&
      reason < SJ_PROF_FLUSH__MAX)
    g_sjprof.jit_pending_flush_reason = reason;
}

void sj_prof_trace_flush_begin(jit_State *J)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;

  uint8_t reason = g_sjprof.jit_pending_flush_reason;
  g_sjprof.jit_pending_flush_reason = SJ_PROF_FLUSH_UNKNOWN;
  if (reason >= SJ_PROF_FLUSH__MAX) reason = SJ_PROF_FLUSH_UNKNOWN;

  /* Snapshot live MCode slabs & blockers BEFORE lj_mcode_free destroys them! */
  uint32_t total_slabs = 0, slabs_exitstub = 0, slabs_pic_stub = 0;
  uint64_t mcode_bytes = (uint64_t)J->szallmcarea;
  MCode *mc;
  for (mc = J->mcarea; mc; mc = ((MCLink *)mc)->next) {
    uintptr_t base = (uintptr_t)mc;
    uintptr_t end = base + ((MCLink *)mc)->size;
    uint32_t g;
    int has_estub = 0, has_pic = 0;
    total_slabs++;
    for (g = 0; g < LJ_MAX_EXITSTUBGR; g++) {
      uintptr_t eg = (uintptr_t)J->exitstubgroup[g];
      if (eg >= base && eg < end) { has_estub = 1; break; }
    }
    if (has_estub) slabs_exitstub++;
    {
      MSize ti;
      for (ti = 1; ti < J->sizetrace; ti++) {
        GCtrace *T = traceref(J, ti);
        if (!T || T == &J->cur) continue;
        SJPIC *pic;
        for (pic = T->sj_pic; pic; pic = pic->next) {
          uintptr_t sa = (uintptr_t)pic->stub;
          if (sa >= base && sa < end) { has_pic = 1; break; }
        }
        if (has_pic) break;
      }
    }
    if (has_pic) slabs_pic_stub++;
  }

  uint32_t prev_traces = g_sjprof.jit_active_traces;
  uint64_t now_wall = sj_wall_ns();
  g_sjprof.jit_flushes++;
  g_sjprof.jit_flush_reasons[reason]++;
  g_sjprof.jit_active_traces = 0;
  g_sjprof.jit_rec_active = 0;
  g_sjprof.jit_rec_sess_active = 0;
  g_sjprof.jit_rec_step_t0 = 0;

  if (g_sjprof.flush_diags && g_sjprof.num_flush_diags < g_sjprof.flush_diags_cap) {
    SJProfFlushRecord *fr = &g_sjprof.flush_diags[g_sjprof.num_flush_diags++];
    fr->ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
    fr->mcode_bytes = mcode_bytes;
    fr->prev_traces = prev_traces;
    fr->total_slabs = total_slabs;
    fr->slabs_exitstub = slabs_exitstub;
    fr->slabs_pic_stub = slabs_pic_stub;
    fr->reason = reason;
    fr->pad[0] = fr->pad[1] = fr->pad[2] = 0;
  }

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    char det[192];
    snprintf(det, sizeof(det),
             "reason=%s traces=%u mcode=%lluKB slabs=%u (exitstub=%u picstub=%u)",
             sj_flush_reason_names[reason], prev_traces,
             (unsigned long long)(mcode_bytes >> 10),
             total_slabs, slabs_exitstub, slabs_pic_stub);
    SJProfEvent ev;
    ev.ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = 0;
    ev.cpu_ns = 0;
    ev.name_id = sj_str_intern_cstr(th, "JIT:flush");
    ev.arg_id = sj_str_intern_th(th, det, strlen(det));
    ev.aux = prev_traces;
    ev.depth = (uint16_t)th->depth;
    ev.kind = SJ_PROF_EV_INSTANT;
    ev.cat = SJ_PROF_CAT_VM_JIT;
    sj_thread_emit_event(th, &ev);
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_trace_evict_diag(jit_State *J, const SJProfEvictDiag *diag,
                              uint64_t t0_wall, uint64_t t0_cpu)
{
  if (!diag || t0_wall == 0) return;
  if (J2G(J) != g_sjprof.g) return;
  if (LJ_UNLIKELY(!sj_load_acq(&sj_prof_vm_flag) || !sj_load_acq(&g_sjprof.active))) return;

  uint64_t t1_wall = sj_wall_ns();
  uint64_t t1_cpu  = sj_prof_fast_cpu_ns();
  uint64_t dur_wall = (t1_wall >= t0_wall) ? (t1_wall - t0_wall) : 0;
  uint64_t dur_cpu  = (t1_cpu  >= t0_cpu)  ? (t1_cpu  - t0_cpu)  : 0;
  uint64_t reclaimed = (diag->mcode_before > diag->mcode_after)
                         ? (diag->mcode_before - diag->mcode_after) : 0;

  if (g_sjprof.jit_rec_active) {
    g_sjprof.jit_rec_gc_wall_ns += dur_wall;
    g_sjprof.jit_rec_gc_cpu_ns  += dur_cpu;
  }

  g_sjprof.jit_evict_attempts++;
  if (diag->need_mcode) g_sjprof.jit_evict_mcode_attempts++;
  if (!diag->succeeded) {
    g_sjprof.jit_evict_failures++;
    if (diag->need_mcode) g_sjprof.jit_evict_mcode_failures++;
  }
  if (diag->fail_stage == SJ_PROF_EVICT_RECLAIM_ONLY)
    g_sjprof.jit_evict_reclaim_only++;

  g_sjprof.jit_evict_slabs_picked += diag->picked_slabs;
  g_sjprof.jit_evict_slabs_reclaimed += diag->reclaimed_slabs;
  g_sjprof.jit_evict_blk_exitstub += diag->blk_exitstub;
  g_sjprof.jit_evict_blk_pinned += diag->blk_pinned;
  g_sjprof.jit_evict_blk_pic_stub += diag->blk_pic_stub;
  g_sjprof.jit_evict_blk_cross_link += diag->blk_cross_link;

  if (diag->evicted_traces > 0) {
    g_sjprof.jit_evicts++;
    g_sjprof.jit_evicted_traces += diag->evicted_traces;
    g_sjprof.jit_evicted_mcode_bytes += reclaimed;
    if (g_sjprof.jit_active_traces >= diag->evicted_traces)
      g_sjprof.jit_active_traces -= diag->evicted_traces;
    else
      g_sjprof.jit_active_traces = 0;
  }

  if (g_sjprof.evict_diags && g_sjprof.num_evict_diags < g_sjprof.evict_diags_cap) {
    SJProfEvictRecord *er = &g_sjprof.evict_diags[g_sjprof.num_evict_diags++];
    er->ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
    er->dur_ns = dur_wall;
    er->mcode_before = diag->mcode_before;
    er->mcode_after = diag->mcode_after;
    er->live_traces = diag->live_traces;
    er->evicted_traces = diag->evicted_traces;
    er->total_slabs = diag->total_slabs;
    er->reclaimable_slabs = diag->reclaimable_slabs;
    er->picked_slabs = diag->picked_slabs;
    er->reclaimed_slabs = diag->reclaimed_slabs;
    er->blk_exitstub = diag->blk_exitstub;
    er->blk_pinned = diag->blk_pinned;
    er->blk_pic_stub = diag->blk_pic_stub;
    er->blk_cross_link = diag->blk_cross_link;
    er->need_mcode = diag->need_mcode;
    er->succeeded = diag->succeeded;
    er->fail_stage = diag->fail_stage;
    er->pad = 0;
  }

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !sj_load_acq(&g_sjprof.active)) return;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    const char *zname = diag->succeeded ? "JIT:evict" : "JIT:evict_fail";
    uint32_t name_id = sj_str_intern_cstr(th, zname);
    sj_thread_record_zstat(th, name_id, SJ_PROF_CAT_VM_JIT, dur_wall, dur_wall, dur_cpu, dur_cpu, 0);
    if (th->depth > 0) {
      th->stack[th->depth - 1].child_wall_ns += dur_wall;
      th->stack[th->depth - 1].child_cpu_ns  += dur_cpu;
    }
    const char *stg = (diag->fail_stage < sizeof(sj_evict_stage_names)/sizeof(sj_evict_stage_names[0]))
                        ? sj_evict_stage_names[diag->fail_stage] : "?";
    char det[224];
    snprintf(det, sizeof(det),
             "%s %s(%s) evict=%u/%u slabs=%u recl=%u/%u blk[estub=%u pin=%u pic=%u xlink=%u] mc=%llu->%lluKB",
             diag->need_mcode ? "mcode" : "slots",
             diag->succeeded ? "OK" : "FAIL", stg,
             diag->evicted_traces, diag->live_traces,
             diag->total_slabs, diag->reclaimed_slabs, diag->picked_slabs,
             diag->blk_exitstub, diag->blk_pinned, diag->blk_pic_stub, diag->blk_cross_link,
             (unsigned long long)(diag->mcode_before >> 10),
             (unsigned long long)(diag->mcode_after >> 10));
    SJProfEvent ev;
    ev.ts_ns = (t0_wall >= g_sjprof.start_wall_ns) ? (t0_wall - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = dur_wall;
    ev.cpu_ns = dur_cpu;
    ev.name_id = name_id;
    ev.arg_id = sj_str_intern_th(th, det, strlen(det));
    ev.aux = diag->evicted_traces;
    ev.depth = (uint16_t)(th->depth + (g_sjprof.jit_rec_active ? 1 : 0));
    ev.kind = SJ_PROF_EV_ZONE;
    ev.cat = SJ_PROF_CAT_VM_JIT;
    sj_thread_emit_event(th, &ev);
  }
  sj_dec_seq(&th->in_hook);
}

void sj_prof_trace_exit(jit_State *J, TraceNo traceno, ExitNo exitno,
                        const BCIns *exit_pc, uint8_t exit_hint)
{
  if (LJ_LIKELY(!sj_load_acq(&sj_prof_vm_flag))) return;
  if (J2G(J) != g_sjprof.g) return;

  g_sjprof.jit_total_exits++;
  if (g_sjprof.trace_meta && (uint32_t)traceno < SJ_PROF_MAX_TRACES)
    g_sjprof.trace_meta[traceno].total_exits++;

  int is_new = 0;
  SJProfTExitEntry *te = sj_texit_find((uint32_t)traceno, (uint32_t)exitno,
                                       sj_trace_gen((uint32_t)traceno), 1, &is_new);
  if (!te) return;
  te->count++;

  /* Resolve exact exit location on first encounter */
  if (te->snap_loc_str_id == 0) {
    GCproto *pt = NULL;
    const BCIns *pc = exit_pc;
    BCLine resolved_line = -1;
    if (pc && J->L) {
      lua_State *L = J->L;
      cTValue *bot = tvref(L->stack) + LJ_FR2;
      cTValue *frame, *nextframe = NULL;
      for (frame = L->base - 1; frame > bot; ) {
        if (frame_gc(frame) != obj2gco(L) &&
            isluafunc(frame_func(frame))) {
          pt = funcproto(frame_func(frame));
          if (nextframe != NULL) {
            if (frame_iscont(nextframe) && frame_contpc(nextframe)) {
              pc = frame_contpc(nextframe) - 1;
            } else if (frame_islua(nextframe) && frame_pc(nextframe)) {
              pc = frame_pc(nextframe) - 1;
            } else {
              pc = NULL;
              resolved_line = lj_debug_frameline(L, frame_func(frame), nextframe);
            }
          }
          break;
        }
        nextframe = frame;
        if (frame_islua(frame)) {
          uintptr_t pcv = (uintptr_t)frame_pc(frame);
          if ((pcv >> 48) != 0 || pcv < 0x10000u) break;
          frame = frame_prevl(frame);
        } else {
          frame = frame_prevd(frame);
        }
      }
    }
    if (!pt) {
      GCtrace *T = (traceno > 0 && traceno < J->sizetrace) ? traceref(J, traceno) : NULL;
      if (T && exitno < T->nsnap && gcref(T->startpt)) {
        SnapShot *snap = &T->snap[exitno];
        SnapEntry *map = &T->snapmap[snap->mapofs];
        pc = snap_pc(&map[snap->nent]);
        pt = &gcref(T->startpt)->pt;
      }
    }
    if (pt) {
      char loc[160];
      if (resolved_line >= 0) {
        sj_format_proto_loc(pt, resolved_line, loc, sizeof(loc));
      } else if (pc && pc >= proto_bc(pt) && pc < proto_bc(pt) + pt->sizebc) {
        sj_format_proto_loc(pt, lj_debug_line(pt, proto_bcpos(pt, pc)), loc, sizeof(loc));
      } else {
        sj_format_proto_loc(pt, pt->firstline, loc, sizeof(loc));
      }
      te->snap_loc_str_id = sj_str_intern_th(g_sjprof.main_thread, loc, strlen(loc));
    }
  }

  /* Classify exit state & SJPIC health */
  GCtrace *T = (traceno > 0 && traceno < J->sizetrace) ? traceref(J, traceno) : NULL;
  SnapShot *snap = (T && exitno < T->nsnap) ? &T->snap[exitno] : NULL;
  uint8_t pic_kind = snap ? snap->sj_pic_kind : 0;
  uint8_t st = SJ_PROF_EXIT_WARMING;

  if (exit_hint != 0 && exit_hint < SJ_PROF_EXIT__MAX) {
    st = exit_hint;
  } else if (T && snap) {
#if LJ_TARGET_X64 && LJ_GC64
    SJPIC *pic = NULL;
    for (pic = T->sj_pic; pic; pic = pic->next) {
      if (pic->exitno == exitno) break;
    }
    if (pic) {
      pic_kind = pic->kind;
      te->pic_kind = pic->kind;
      te->pic_has_stub = pic->stub ? 1 : 0;
      te->pic_count = pic->count;
      if (pic->stub == NULL) {
        st = (snap->count == SNAPCOUNT_DONE) ? SJ_PROF_EXIT_PIC_CLOSED : SJ_PROF_EXIT_PIC_WARMING;
      } else if (pic->count >= SJPIC_MAX) {
        st = SJ_PROF_EXIT_PIC_FULL;
        g_sjprof.jit_pic_full_exits++;
      } else if (snap->count == SNAPCOUNT_DONE) {
        st = SJ_PROF_EXIT_PIC_CLOSED;
        g_sjprof.jit_pic_closed_exits++;
      } else {
        st = SJ_PROF_EXIT_PIC_MISS;
        g_sjprof.jit_pic_miss_exits++;
      }
      goto state_done;
    }
    if (exitno == 0 && T->sj_pic_hub != 0 && T->sj_pic_hub < J->sizetrace) {
      GCtrace *H = traceref(J, T->sj_pic_hub);
      if (H) {
        SJPIC *hpic;
        for (hpic = H->sj_pic; hpic; hpic = hpic->next) {
          if (hpic->exitno == T->sj_pic_exit) break;
        }
        if (hpic) {
          pic_kind = hpic->kind;
          te->pic_kind = hpic->kind;
          te->pic_has_stub = hpic->stub ? 1 : 0;
          te->pic_count = hpic->stub ? hpic->count : 1;
          if (hpic->stub == NULL) {
            st = (snap->count == SNAPCOUNT_DONE) ? SJ_PROF_EXIT_PIC_CLOSED : SJ_PROF_EXIT_PIC_WARMING;
          } else if (hpic->count >= SJPIC_MAX) {
            st = SJ_PROF_EXIT_PIC_FULL;
            g_sjprof.jit_pic_full_exits++;
          } else {
            st = SJ_PROF_EXIT_PIC_MISS;
            g_sjprof.jit_pic_miss_exits++;
          }
          goto state_done;
        }
      }
    }
    if (!(T->linktype == LJ_TRLINK_STITCH && exitno == (ExitNo)(T->nsnap - 1))) {
      TraceNo rootno = T->root ? T->root : traceno;
      GCtrace *R = (rootno > 0 && rootno < J->sizetrace) ? traceref(J, rootno) : NULL;
      if (R && R->nchild >= (uint16_t)J->param[JIT_P_maxside]) {
        if (snap->sj_pic_kind != 0) te->pic_kind = snap->sj_pic_kind;
        st = SJ_PROF_EXIT_MAXSIDE;
        goto state_done;
      }
    }
    if (snap->sj_pic_kind != 0 && snap->sj_pic_reg >= 16) {
      te->pic_kind = snap->sj_pic_kind;
      st = SJ_PROF_EXIT_PIC_DISQUAL;
      g_sjprof.jit_pic_disqual_exits++;
      goto state_done;
    }
#endif
    if (T->linktype == LJ_TRLINK_STITCH && exitno == (ExitNo)(T->nsnap - 1)) {
      st = SJ_PROF_EXIT_STITCH;
    } else if (snap->count == SNAPCOUNT_DONE) {
      TraceNo rootno = T->root ? T->root : traceno;
      GCtrace *R = (rootno > 0 && rootno < J->sizetrace) ? traceref(J, rootno) : NULL;
      if (R && R->nchild >= (uint16_t)J->param[JIT_P_maxside]) {
        st = SJ_PROF_EXIT_MAXSIDE;
      } else if (T->root != 0 && T->linktype == LJ_TRLINK_INTERP) {
        st = SJ_PROF_EXIT_SNAP_DONE_ABORT;
        if (te->last_abort_reason_id == 0 && g_sjprof.trace_meta &&
            (uint32_t)traceno < SJ_PROF_MAX_TRACES &&
            g_sjprof.trace_meta[traceno].last_abort_reason_id != 0) {
          te->last_abort_reason_id = g_sjprof.trace_meta[traceno].last_abort_reason_id;
          te->last_abort_err = g_sjprof.trace_meta[traceno].last_abort_err;
        }
      } else if (exitno == (ExitNo)(T->nsnap - 1) &&
                 (T->linktype == LJ_TRLINK_RETURN || T->linktype == LJ_TRLINK_INTERP)) {
        st = SJ_PROF_EXIT_SNAP_DONE_TAIL;
      } else {
        st = SJ_PROF_EXIT_SNAP_DONE_ABORT;
      }
    } else if (T->root != 0 && T->root < J->sizetrace &&
               traceref(J, T->root) &&
               traceref(J, T->root)->nchild >= (uint16_t)J->param[JIT_P_maxside]) {
      st = SJ_PROF_EXIT_MAXSIDE;
    } else if (snap->count >= (uint8_t)J->param[JIT_P_hotexit]) {
      st = SJ_PROF_EXIT_COMPILING;
    } else {
      st = SJ_PROF_EXIT_WARMING;
    }
  }
#if LJ_TARGET_X64 && LJ_GC64
state_done:
#endif
  /* Don't overwrite a sticky degradation state (PIC/abort/maxside) with transient profile/GC ticks */
  if (is_new || (st != SJ_PROF_EXIT_PROFILE && st != SJ_PROF_EXIT_GC) ||
      te->exit_state == SJ_PROF_EXIT_WARMING) {
    te->exit_state = st;
  }

  /* Track distinct polymorphic keys at this side-exit site */
  if (exit_pc && exit_hint == 0 && J->L) {
    uintptr_t pkey = sj_extract_exit_poly_key(J->L, exit_pc, pic_kind);
    if (pkey != 0)
      sj_texit_record_key(te, pkey);
  }
}

#endif /* LJ_HASJIT */

/* ---- Byte-Interval Sampled Lua Allocation Profiler ---------------------- */

static uint32_t sj_format_alloc_frame(lua_State *L, SJProfThread *th,
                                      cTValue *frame, cTValue *nextframe,
                                      int on_jit_trace)
{
  GCfunc *fn = frame_func(frame);
  char buf[224];
  const char *fname = NULL;
  /* Only call lj_debug_funcname when it takes the direct frame_islua/frame_iscont
     fast path (avoids walking L->base/L->cframe while on a JIT trace!). */
  if (frame > tvref(L->stack) + LJ_FR2 &&
      (frame_islua(frame) || frame_iscont(frame) || !on_jit_trace)) {
    cTValue *cf_chk = frame;
    if (frame_isvarg(cf_chk)) cf_chk = frame_prevd(cf_chk);
    if (cf_chk > tvref(L->stack) + LJ_FR2) {
      uintptr_t pcv = frame_islua(cf_chk) ? (uintptr_t)frame_pc(cf_chk) : 0x10000u;
      cTValue *pf = ((pcv >> 48) == 0 && pcv >= 0x10000u)
                      ? (frame_islua(cf_chk) ? frame_prevl(cf_chk) : frame_prevd(cf_chk))
                      : NULL;
      if (pf && pf > tvref(L->stack) + LJ_FR2 &&
          sj_frame_is_func(L, pf) &&
          isluafunc(frame_func(pf)) &&
          (frame_islua(cf_chk) || frame_iscont(cf_chk))) {
        const char *what = lj_debug_funcname(L, frame, &fname);
        if (!what) fname = NULL;
      }
    }
  }

  if (isluafunc(fn)) {
    GCproto *pt = funcproto(fn);
    char loc[160];
    BCLine line = pt->firstline;
    const BCIns *ins = NULL;
    if (nextframe != NULL) {
      if (frame_islua(nextframe))
        ins = frame_pc(nextframe);
      else if (frame_iscont(nextframe))
        ins = frame_contpc(nextframe);
    } else if (!on_jit_trace && L->cframe != NULL) {
      void *cf = cframe_raw(L->cframe);
      if (cf && (char *)cframe_pc(cf) != (char *)cframe_L(cf))
        ins = cframe_pc(cf);
    }
    /* Pointer-range check ONLY (never dereferences ins or runs trace pointer math!) */
    if (ins && ins > proto_bc(pt) && ins <= proto_bc(pt) + pt->sizebc) {
      BCLine dl = lj_debug_line(pt, (BCPos)(ins - proto_bc(pt)) - 1u);
      if (dl >= 0) line = dl;
    }
    sj_format_proto_loc(pt, line, loc, sizeof(loc));
    if (fname && fname[0])
      snprintf(buf, sizeof(buf), "%s (%s)", loc, fname);
    else
      snprintf(buf, sizeof(buf), "%s", loc);
  } else if (isffunc(fn)) {
    if (fname && fname[0])
      snprintf(buf, sizeof(buf), "[builtin:%s]", fname);
    else
      snprintf(buf, sizeof(buf), "[builtin#%d]", (int)fn->c.ffid);
  } else {
    void *cptr = (void *)fn->c.f;
    if ((uintptr_t)cptr >= g_sjprof.exe_base && (uintptr_t)cptr < g_sjprof.exe_end) {
      uintptr_t rva = (uintptr_t)cptr - g_sjprof.exe_base;
      if (fname && fname[0])
        snprintf(buf, sizeof(buf), "[C] %s (exe+0x%lx)", fname, (unsigned long)rva);
      else
        snprintf(buf, sizeof(buf), "[C] exe+0x%lx", (unsigned long)rva);
    } else {
      if (fname && fname[0])
        snprintf(buf, sizeof(buf), "[C] %s (%p)", fname, cptr);
      else
        snprintf(buf, sizeof(buf), "[C] %p", cptr);
    }
  }
  return sj_str_intern_th(th, buf, strlen(buf));
}

void sj_prof_alloc_sample_slow(lua_State *L, size_t bytes, uint8_t obj_type)
{
  if (LJ_UNLIKELY(!sj_load_acq(&sj_prof_alloc_flag) || !sj_load_acq(&g_sjprof.active)))
    return;
  if (!L) return;
  global_State *g = G(L);
  if (g != g_sjprof.g) {
    g->sj_prof_alloc_countdown = (int64_t)(g_sjprof.opt_alloc_bytes
                                            ? g_sjprof.opt_alloc_bytes
                                            : SJ_PROF_DEFAULT_ALLOC_BYTES);
    return;
  }
  if (g_sjprof.in_alloc_hook) return;
  g_sjprof.in_alloc_hook = 1;

  int64_t interval = (int64_t)g_sjprof.opt_alloc_bytes;
  if (interval < (int64_t)SJ_PROF_MIN_ALLOC_BYTES)
    interval = (int64_t)SJ_PROF_DEFAULT_ALLOC_BYTES;
  int64_t cd = g->sj_prof_alloc_countdown;
  uint64_t sampled_bytes = (cd < interval) ? (uint64_t)(interval - cd) : (uint64_t)bytes;
  if (sampled_bytes == 0) sampled_bytes = (uint64_t)bytes;
  g->sj_prof_alloc_countdown = interval;

  uint8_t otype = (obj_type < SJ_PROF_ALLOC__MAX) ? obj_type : SJ_PROF_ALLOC_OTHER;
  g_sjprof.alloc_total_bytes += sampled_bytes;
  g_sjprof.alloc_total_samples++;
  g_sjprof.alloc_bytes_by_type[otype] += sampled_bytes;
  g_sjprof.alloc_count_by_type[otype]++;

  SJProfThread *th = g_sjprof.main_thread;
  if (!th || !g_sjprof.alloc_samples || g_sjprof.num_alloc_samples >= g_sjprof.alloc_samples_cap) {
    g_sjprof.alloc_dropped_samples++;
    g_sjprof.in_alloc_hook = 0;
    return;
  }

  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    uint32_t raw_ids[SJ_PROF_MAX_SAMPLE_DEPTH];
    int nframes = 0;
    int32_t vmst = g->vmstate;
    int on_jit = (!g->sj_in_jit_ccall && tvref(g->jit_base) != NULL);
    uint32_t traceno = (vmst >= 0 && !g->sj_in_jit_ccall) ? (uint32_t)vmst : 0u;

    /* Safely locate top Lua frame without trusting stale L->base on trace */
    if (tvref(L->stack) != NULL) {
      cTValue *bot = tvref(L->stack) + LJ_FR2;
      cTValue *lim = tvref(L->maxstack);
      cTValue *start_base = (on_jit && obj2gco(L) == gcref(g->cur_L))
                              ? tvref(g->jit_base) : L->base;
      if (start_base > bot && start_base <= lim) {
        cTValue *frame = start_base - 1;
        cTValue *nextframe = NULL;
        int skip_varg_base = 0;
        while (frame > bot && nframes < SJ_PROF_MAX_SAMPLE_DEPTH - 2) {
          if (skip_varg_base) {
            skip_varg_base = 0;
          } else {
            if (sj_frame_is_func(L, frame)) {
              raw_ids[nframes++] = sj_format_alloc_frame(L, th, frame, nextframe, on_jit);
            }
          }
          nextframe = frame;
          cTValue *prev;
          if (frame_islua(frame)) {
            uintptr_t pcv = (uintptr_t)frame_pc(frame);
            if ((pcv >> 48) != 0 || pcv < 0x10000u) break;
            prev = frame_prevl(frame);
          } else {
            if (frame_isvarg(frame))
              skip_varg_base = 1;
            prev = frame_prevd(frame);
          }
          if (prev >= frame || prev < tvref(L->stack))
            break;
          frame = prev;
        }
      }
    }

    /* Reverse into root -> leaf order */
    {
      int l = 0, r = nframes - 1;
      while (l < r) {
        uint32_t tmp = raw_ids[l];
        raw_ids[l] = raw_ids[r];
        raw_ids[r] = tmp;
        l++; r--;
      }
    }

    /* Append JIT trace leaf or JIT compiler tag when applicable */
    if (traceno > 0 && traceno < SJ_PROF_MAX_TRACES && nframes < SJ_PROF_MAX_SAMPLE_DEPTH) {
      char tbuf[192];
      const char *tloc = (g_sjprof.trace_meta && g_sjprof.trace_meta[traceno].seen)
                           ? sj_str_get(g_sjprof.trace_meta[traceno].loc_str_id)
                           : "";
      if (tloc[0])
        snprintf(tbuf, sizeof(tbuf), "[JIT #%u] %s", traceno, tloc);
      else
        snprintf(tbuf, sizeof(tbuf), "[JIT #%u]", traceno);
      raw_ids[nframes++] = sj_str_intern_th(th, tbuf, strlen(tbuf));
    } else if ((vmst == ~LJ_VMST_RECORD || vmst == ~LJ_VMST_OPT || vmst == ~LJ_VMST_ASM) &&
               nframes < SJ_PROF_MAX_SAMPLE_DEPTH) {
      raw_ids[nframes++] = sj_str_intern_cstr(th, "[JIT Compiler]");
    } else if (nframes == 0) {
      raw_ids[nframes++] = sj_str_intern_cstr(th, "[VM/C Root]");
    }

    if (g_sjprof.num_alloc_frames + (uint32_t)nframes > g_sjprof.alloc_frames_cap) {
      uint32_t ncap = g_sjprof.alloc_frames_cap ? g_sjprof.alloc_frames_cap * 2u : 65536u;
      while (ncap < g_sjprof.num_alloc_frames + (uint32_t)nframes) ncap *= 2u;
      if (ncap <= 16777216u) {
        uint32_t *nb = (uint32_t *)realloc(g_sjprof.alloc_frames, (size_t)ncap * sizeof(uint32_t));
        if (nb) {
          g_sjprof.alloc_frames = nb;
          g_sjprof.alloc_frames_cap = ncap;
        }
      }
    }

    if (g_sjprof.num_alloc_frames + (uint32_t)nframes <= g_sjprof.alloc_frames_cap) {
      uint64_t now_wall = sj_wall_ns();
      SJProfAllocSample *as = &g_sjprof.alloc_samples[g_sjprof.num_alloc_samples++];
      as->ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
      as->bytes = sampled_bytes;
      as->obj_bytes = (bytes > 0xffffffffu) ? 0xffffffffu : (uint32_t)bytes;
      as->traceno = traceno;
      as->cpp_zone_id = th->snap_name_id;
      as->frame_off = g_sjprof.num_alloc_frames;
      as->obj_type = otype;
      as->depth = (uint8_t)nframes;
      if (nframes > 0) {
        memcpy(&g_sjprof.alloc_frames[g_sjprof.num_alloc_frames],
               raw_ids, (size_t)nframes * sizeof(uint32_t));
        g_sjprof.num_alloc_frames += (uint32_t)nframes;
      }
    } else {
      g_sjprof.alloc_dropped_samples++;
    }
  }
  sj_dec_seq(&th->in_hook);
  g_sjprof.in_alloc_hook = 0;
}

/* ---- Async Timer-Thread Tick Hook (Wall-Clock Stall & Trace Sampler) ---- */

int sj_prof_on_timer_tick(global_State *g, int raw_vmstate)
{
  if (!sj_load_acq(&g_sjprof.active)) return 0;
  sj_inc_seq(&g_sjprof.timer_in_tick);
  if (!sj_load_acq(&g_sjprof.active) || g != g_sjprof.g) {
    sj_dec_seq(&g_sjprof.timer_in_tick);
    return 0;
  }

  int lua_d = __atomic_load_n(&g_sjprof.lua_depth, __ATOMIC_RELAXED);
  void *main_cf = __atomic_load_n(&mainthread(g)->cframe, __ATOMIC_RELAXED);
  int in_lua = (main_cf != NULL) || (lua_d > 0);
  uint8_t bucket;
  if (raw_vmstate >= 0) {
    if (__atomic_load_n(&g->sj_in_jit_ccall, __ATOMIC_RELAXED) != 0) {
      /* Stage B recff_c direct leaf C call from JIT machine code */
      bucket = 2;
    } else {
      bucket = 0; /* Native JIT */
      if (g_sjprof.trace_timer_hits && (uint32_t)raw_vmstate < SJ_PROF_MAX_TRACES)
        g_sjprof.trace_timer_hits[(uint32_t)raw_vmstate]++;
    }
  } else if (raw_vmstate == ~LJ_VMST_INTERP) {
    bucket = 1; /* Interpreter */
  } else if (raw_vmstate == ~LJ_VMST_C) {
    /* Distinguish C called FROM Lua vs Engine C++ outside Lua! */
    bucket = in_lua ? 2 : 5;
  } else if (raw_vmstate == ~LJ_VMST_GC) {
    bucket = 3; /* GC */
  } else {
    bucket = 4; /* JIT Compiler (RECORD/OPT/ASM) */
  }
  g_sjprof.async_vm_ticks[bucket]++;

  /* Read main thread's active C++ zone via lock-free seqlock */
  SJProfThread *mth = g_sjprof.main_thread;
  uint32_t zone_id = 0;
  if (mth) {
    int tries;
    for (tries = 0; tries < 4; tries++) {
      uint32_t s1 = sj_load_acq(&mth->snap_seq);
      if (s1 & 1u) continue;
      uint32_t zid = mth->snap_name_id;
      sj_fence_acq();
      uint32_t s2 = sj_load_acq(&mth->snap_seq);
      if (s1 == s2) {
        zone_id = zid;
        break;
      }
    }
  }

  /* Aggregate (zone_id, bucket) tick count (only written by this timer thread!) */
  if (g_sjprof.async_zones) {
    uint32_t mask = SJ_PROF_AZONE_SLOTS - 1u;
    uint32_t slot = ((zone_id * 2654435761u) ^ ((uint32_t)bucket * 1315423911u)) & mask;
    uint32_t i;
    for (i = 0; i < SJ_PROF_AZONE_SLOTS; i++) {
      SJProfAsyncZoneEntry *az = &g_sjprof.async_zones[(slot + i) & mask];
      if (az->ticks == 0) {
        az->zone_str_id = zone_id;
        az->vm_bucket = bucket;
        az->ticks = 1;
        break;
      }
      if (az->zone_str_id == zone_id && az->vm_bucket == bucket) {
        az->ticks++;
        break;
      }
    }
  }
  sj_dec_seq(&g_sjprof.timer_in_tick);
  /* Only arm Lua HOOK_PROFILE when the VM is actually executing Lua!
     Otherwise C++ engine sleeps between ticks wrongly attribute sleep ticks
     to the first Lua bytecode of the next frame. */
  return (in_lua || raw_vmstate != ~LJ_VMST_C) ? 1 : 0;
}

/* ---- Synchronous Pure-C Lua Call-Stack Sampler -------------------------- */

#if LJ_HASPROFILE
static uint32_t sj_format_frame(lua_State *L, SJProfThread *th,
                                cTValue *frame, cTValue *nextframe)
{
  GCfunc *fn = frame_func(frame);
  char buf[224];
  const char *fname = NULL;
  const char *what = lj_debug_funcname(L, frame, &fname);
  if (!what) fname = NULL;

  if (isluafunc(fn)) {
    GCproto *pt = funcproto(fn);
    char loc[160];
    BCLine line = lj_debug_frameline(L, fn, nextframe);
    if (line < 0) line = pt->firstline;
    sj_format_proto_loc(pt, line, loc, sizeof(loc));
    if (fname && fname[0])
      snprintf(buf, sizeof(buf), "%s (%s)", loc, fname);
    else
      snprintf(buf, sizeof(buf), "%s", loc);
  } else if (isffunc(fn)) {
    if (fname && fname[0])
      snprintf(buf, sizeof(buf), "[builtin:%s]", fname);
    else
      snprintf(buf, sizeof(buf), "[builtin#%d]", (int)fn->c.ffid);
  } else {
    void *cptr = (void *)fn->c.f;
    if ((uintptr_t)cptr >= g_sjprof.exe_base && (uintptr_t)cptr < g_sjprof.exe_end) {
      uintptr_t rva = (uintptr_t)cptr - g_sjprof.exe_base;
      if (fname && fname[0])
        snprintf(buf, sizeof(buf), "[C] %s (exe+0x%lx)", fname, (unsigned long)rva);
      else
        snprintf(buf, sizeof(buf), "[C] exe+0x%lx", (unsigned long)rva);
    } else {
#ifndef _WIN32
      Dl_info dli;
      if (dladdr(cptr, &dli) && dli.dli_sname) {
        if (fname && fname[0])
          snprintf(buf, sizeof(buf), "[C] %s (%s)", fname, dli.dli_sname);
        else
          snprintf(buf, sizeof(buf), "[C] %s", dli.dli_sname);
      } else
#endif
      {
        if (fname && fname[0])
          snprintf(buf, sizeof(buf), "[C] %s (%p)", fname, cptr);
        else
          snprintf(buf, sizeof(buf), "[C] %p", cptr);
      }
    }
  }
  return sj_str_intern_th(th, buf, strlen(buf));
}

static void sj_prof_sample_cb(void *data, lua_State *L, int samples, int vmstate)
{
  UNUSED(data);
  if (LJ_UNLIKELY(!sj_load_acq(&g_sjprof.active))) return;
  if (G(L) != g_sjprof.g) return;

  SJProfThread *th = g_sjprof.main_thread;
  uint32_t raw_ids[SJ_PROF_MAX_SAMPLE_DEPTH];
  int nframes = 0;
  cTValue *bot = tvref(L->stack) + LJ_FR2;
  cTValue *frame, *nextframe = NULL;
  int raw_st = lj_profile_last_vmstate();
  uint32_t traceno = (raw_st >= 0) ? (uint32_t)raw_st : 0;

  /* Walk Lua frames top-down in a single O(depth) pass, ZERO Lua allocations!
     Matches lj_debug_frame(): a FRAME_VARG entry IS the vararg function's own
     frame (its nextframe holds the call PC), while the slot directly below it
     is the vararg pseudo-frame holding the link back to the caller. */
  int skip_varg_base = 0;
  for (frame = L->base - 1; frame > bot && nframes < SJ_PROF_MAX_SAMPLE_DEPTH - 1; ) {
    if (skip_varg_base) {
      skip_varg_base = 0;
    } else if (frame_gc(frame) != obj2gco(L)) {
      raw_ids[nframes++] = sj_format_frame(L, th, frame, nextframe);
    }
    nextframe = frame;
    if (frame_islua(frame)) {
      uintptr_t pcv = (uintptr_t)frame_pc(frame);
      if ((pcv >> 48) != 0 || pcv < 0x10000u) break;
      frame = frame_prevl(frame);
    } else {
      if (frame_isvarg(frame))
        skip_varg_base = 1;
      frame = frame_prevd(frame);
    }
  }

  /* Reverse into root -> leaf order */
  int l = 0, r = nframes - 1;
  while (l < r) {
    uint32_t tmp = raw_ids[l];
    raw_ids[l] = raw_ids[r];
    raw_ids[r] = tmp;
    l++; r--;
  }

  /* Append exact JIT Trace leaf when executing compiled machine code */
  if (traceno > 0 && traceno < SJ_PROF_MAX_TRACES && nframes < SJ_PROF_MAX_SAMPLE_DEPTH) {
    char tbuf[192];
    const char *tloc = (g_sjprof.trace_meta && g_sjprof.trace_meta[traceno].seen)
                         ? sj_str_get(g_sjprof.trace_meta[traceno].loc_str_id)
                         : "";
    if (tloc[0])
      snprintf(tbuf, sizeof(tbuf), "[JIT #%u] %s", traceno, tloc);
    else
      snprintf(tbuf, sizeof(tbuf), "[JIT #%u]", traceno);
    raw_ids[nframes++] = sj_str_intern_th(th, tbuf, strlen(tbuf));
  }

  g_sjprof.total_sample_weight += (uint64_t)(samples > 0 ? samples : 1);

  if (g_sjprof.num_samples >= g_sjprof.samples_cap) {
    g_sjprof.dropped_samples++;
    return;
  }

  /* Ensure space in flat frame-ID buffer */
  if (g_sjprof.num_sample_frames + (uint32_t)nframes > g_sjprof.sample_frames_cap) {
    uint32_t ncap = g_sjprof.sample_frames_cap ? g_sjprof.sample_frames_cap * 2 : 65536u;
    while (ncap < g_sjprof.num_sample_frames + (uint32_t)nframes) ncap *= 2;
    if (ncap > 16777216u) {
      g_sjprof.dropped_samples++;
      return;
    }
    uint32_t *nb = (uint32_t *)realloc(g_sjprof.sample_frames, (size_t)ncap * sizeof(uint32_t));
    if (!nb) {
      g_sjprof.dropped_samples++;
      return;
    }
    g_sjprof.sample_frames = nb;
    g_sjprof.sample_frames_cap = ncap;
  }

  uint64_t now_wall = sj_wall_ns();
  SJProfSample *sp = &g_sjprof.samples[g_sjprof.num_samples++];
  sp->ts_ns = (now_wall >= g_sjprof.start_wall_ns) ? (now_wall - g_sjprof.start_wall_ns) : 0;
  sp->weight = (uint32_t)(samples > 0 ? samples : 1);
  sp->traceno = traceno;
  sp->cpp_zone_id = th ? th->snap_name_id : 0;
  sp->frame_off = g_sjprof.num_sample_frames;
  sp->vmstate = (uint8_t)vmstate;
  sp->depth = (uint8_t)nframes;
  if (nframes > 0) {
    memcpy(&g_sjprof.sample_frames[g_sjprof.num_sample_frames],
           raw_ids, (size_t)nframes * sizeof(uint32_t));
    g_sjprof.num_sample_frames += (uint32_t)nframes;
  }
}
#endif /* LJ_HASPROFILE */

/* ---- Session Lifecycle: Free, Reset, Start, Stop ------------------------ */

static void sj_drain_all_threads(void)
{
  while (__atomic_load_n(&g_sjprof.timer_in_tick, __ATOMIC_SEQ_CST) > 0)
    sj_cpu_yield();
  uint32_t n = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t i;
  for (i = 0; i < n; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (!th) continue;
    while (__atomic_load_n(&th->in_hook, __ATOMIC_SEQ_CST) > 0)
      sj_cpu_yield();
  }
}

static void sj_free_session_buffers(void)
{
  sj_platform_init();
  uint32_t n = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t i;
  for (i = 0; i < n; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (!th) continue;
    free(th->events); th->events = NULL; th->ev_cap = 0;
    th->ev_count = 0; th->ev_head = 0; th->ev_dropped = 0; th->ev_wrapped = 0;
    free(th->zstats); th->zstats = NULL;
    th->depth = 0; th->overflow = 0;
    th->snap_name_id = 0; th->snap_depth = 0; th->snap_cat = 0;
    memset(th->static_cache, 0, sizeof(th->static_cache));
    memset(th->dyn_cache, 0, sizeof(th->dyn_cache));
  }

  sj_mutex_lock(&g_str_lock);
  SJProfStrChunk *c = g_sjprof.str_chunks;
  while (c) {
    SJProfStrChunk *next = c->next;
    free(c);
    c = next;
  }
  g_sjprof.str_chunks = NULL;
  free(g_sjprof.str_buckets); g_sjprof.str_buckets = NULL;
  memset(g_sjprof.str_ptrs, 0, sizeof(g_sjprof.str_ptrs));
  memset(g_sjprof.str_lens, 0, sizeof(g_sjprof.str_lens));
  g_sjprof.num_strings = 0;
  sj_mutex_unlock(&g_str_lock);

  free(g_sjprof.frames); g_sjprof.frames = NULL;
  free(g_sjprof.frame_ext); g_sjprof.frame_ext = NULL;
  g_sjprof.num_frames = 0; g_sjprof.frames_cap = 0;

  free(g_sjprof.trace_meta); g_sjprof.trace_meta = NULL;
  free(g_sjprof.trace_timer_hits); g_sjprof.trace_timer_hits = NULL;
  free(g_sjprof.aborts); g_sjprof.aborts = NULL;
  free(g_sjprof.texits); g_sjprof.texits = NULL;
  free(g_sjprof.rec_spans); g_sjprof.rec_spans = NULL;
  g_sjprof.num_rec_spans = 0; g_sjprof.rec_spans_cap = 0;
  free(g_sjprof.evict_diags); g_sjprof.evict_diags = NULL;
  g_sjprof.num_evict_diags = 0; g_sjprof.evict_diags_cap = 0;
  free(g_sjprof.flush_diags); g_sjprof.flush_diags = NULL;
  g_sjprof.num_flush_diags = 0; g_sjprof.flush_diags_cap = 0;
  free(g_sjprof.alloc_samples); g_sjprof.alloc_samples = NULL;
  g_sjprof.num_alloc_samples = 0; g_sjprof.alloc_samples_cap = 0;
  free(g_sjprof.alloc_frames); g_sjprof.alloc_frames = NULL;
  g_sjprof.num_alloc_frames = 0; g_sjprof.alloc_frames_cap = 0;
  free(g_sjprof.async_zones); g_sjprof.async_zones = NULL;

  free(g_sjprof.samples); g_sjprof.samples = NULL;
  g_sjprof.num_samples = 0; g_sjprof.samples_cap = 0;
  free(g_sjprof.sample_frames); g_sjprof.sample_frames = NULL;
  g_sjprof.num_sample_frames = 0; g_sjprof.sample_frames_cap = 0;

  g_sjprof.has_data = 0;
}

static void sj_stop_internal(lua_State *L)
{
  if (!sj_load_acq(&g_sjprof.active))
    return;

  /* 1. Stop sampler thread first so it cannot tick during teardown */
#if LJ_HASPROFILE
  if (g_sjprof.opt_sample_us > 0 && L) {
    lj_profile_set_tick_hook(NULL);
    luaJIT_profile_stop(L);
  }
#endif

  /* 2. Flip global flags off and wait for any in-flight worker zone push/pop */
  g_sjprof.stop_wall_ns = sj_wall_ns();
  g_sjprof.stop_cpu_ns  = sj_prof_thread_cpu_ns();
  sj_store_rel(&sj_prof_alloc_flag, 0);
  if (g_sjprof.g) __atomic_store_n(&g_sjprof.g->sj_prof_alloc_on, 0, __ATOMIC_RELEASE);
  sj_store_rel(&sj_prof_vm_flag, 0);
  sj_store_rel(&sj_prof_active_flag, 0);
  sj_store_rel(&g_sjprof.active, 0);
  sj_drain_all_threads();
  sj_store_rel(&sj_prof_alloc_g, NULL);
  if (g_sjprof.network_observer > 0 && g_sjprof.g)
    luaL_unref(mainthread(g_sjprof.g), LUA_REGISTRYINDEX, g_sjprof.network_observer);
  g_sjprof.network_observer = LUA_NOREF;
  g_sjprof.network_zone_id = 0;

  if (g_sjprof.g) {
    g_sjprof.gc_end_bytes = (uint64_t)g_sjprof.g->gc.total;
    if (g_sjprof.gc_end_bytes > g_sjprof.gc_peak_bytes)
      g_sjprof.gc_peak_bytes = g_sjprof.gc_end_bytes;
  }
  g_sjprof.has_data = 1;
}

void sj_prof_on_state_close(lua_State *L)
{
  if (g_sjprof.g == G(L)) {
    sj_stop_internal(L);
    g_sjprof.g = NULL;
  }
}

static int sj_start_internal(lua_State *L, uint32_t sample_us, uint8_t sample_mode,
                             uint32_t max_events, uint64_t min_zone_ns,
                             uint8_t ring, uint8_t zones, uint8_t vm,
                             uint8_t frames, uint32_t alloc_bytes,
                             const char *label, const char *frame_zone)
{
  sj_platform_init();
  if (sj_load_acq(&g_sjprof.active))
    sj_stop_internal(L);

  sj_free_session_buffers();

  global_State *g = G(L);
  g_sjprof.g = g;
  g_sjprof.observer_errors = 0;
  g_sjprof.budget_intervals = g_sjprof.budget_overruns = 0;
  g_sjprof.budget_limit_ns = g_sjprof.budget_max_ns = g_sjprof.budget_total_ns = 0;
  g_sjprof.main_tid = sj_get_tid();
  g_sjprof.session_gen++;
  if (g_sjprof.session_gen == 0) g_sjprof.session_gen = 1;

  g_sjprof.opt_sample_us = sample_us;
  g_sjprof.opt_sample_mode = sample_mode;
  g_sjprof.opt_max_events = (max_events >= 16u) ? max_events : SJ_PROF_DEFAULT_MAX_EVENTS;
  g_sjprof.opt_min_zone_ns = min_zone_ns;
  g_sjprof.opt_ring = ring ? 1 : 0;
  g_sjprof.opt_zones = zones ? 1 : 0;
  g_sjprof.opt_vm = vm ? 1 : 0;
  g_sjprof.opt_frames = frames ? 1 : 0;
  g_sjprof.opt_alloc_bytes = alloc_bytes;

  if (g_sjprof.proc_name[0] == '\0')
    snprintf(g_sjprof.proc_name, sizeof(g_sjprof.proc_name), "StarveJIT");
  if (label && label[0])
    snprintf(g_sjprof.label, sizeof(g_sjprof.label), "%s", label);
  else
    g_sjprof.label[0] = '\0';
  if (frame_zone && frame_zone[0])
    snprintf(g_sjprof.frame_zone_name, sizeof(g_sjprof.frame_zone_name), "%s", frame_zone);
  else
    snprintf(g_sjprof.frame_zone_name, sizeof(g_sjprof.frame_zone_name), "Update");

  /* Allocate session tables */
  sj_mutex_lock(&g_str_lock);
  g_sjprof.str_buckets = (SJProfStrBucket *)calloc(SJ_PROF_STR_BUCKETS, sizeof(SJProfStrBucket));
  g_sjprof.num_strings = 0;
  sj_mutex_unlock(&g_str_lock);

  g_sjprof.frames_cap = frames ? SJ_PROF_MAX_FRAMES : 0;
  g_sjprof.frames = frames ? (SJProfFrameRecord *)malloc((size_t)g_sjprof.frames_cap * sizeof(SJProfFrameRecord)) : NULL;
  g_sjprof.frame_ext = frames ? (SJProfFrameExt *)calloc(g_sjprof.frames_cap, sizeof(SJProfFrameExt)) : NULL;
  g_sjprof.num_frames = 0;

  g_sjprof.trace_meta = (SJProfTraceMeta *)calloc(SJ_PROF_MAX_TRACES, sizeof(SJProfTraceMeta));
  g_sjprof.trace_timer_hits = (uint32_t *)calloc(SJ_PROF_MAX_TRACES, sizeof(uint32_t));
  g_sjprof.aborts = (SJProfAbortEntry *)calloc(SJ_PROF_ABORT_SLOTS, sizeof(SJProfAbortEntry));
  g_sjprof.texits = (SJProfTExitEntry *)calloc(SJ_PROF_TEXIT_SLOTS, sizeof(SJProfTExitEntry));
  g_sjprof.async_zones = (SJProfAsyncZoneEntry *)calloc(SJ_PROF_AZONE_SLOTS, sizeof(SJProfAsyncZoneEntry));

  g_sjprof.rec_spans_cap = vm ? SJ_PROF_MAX_REC_SPANS : 0;
  g_sjprof.rec_spans = g_sjprof.rec_spans_cap
                         ? (SJProfJitRecSpan *)malloc((size_t)g_sjprof.rec_spans_cap * sizeof(SJProfJitRecSpan))
                         : NULL;
  g_sjprof.num_rec_spans = 0;

  g_sjprof.evict_diags_cap = vm ? SJ_PROF_MAX_EVICT_DIAGS : 0;
  g_sjprof.evict_diags = g_sjprof.evict_diags_cap
                           ? (SJProfEvictRecord *)malloc((size_t)g_sjprof.evict_diags_cap * sizeof(SJProfEvictRecord))
                           : NULL;
  g_sjprof.num_evict_diags = 0;

  g_sjprof.flush_diags_cap = vm ? SJ_PROF_MAX_FLUSH_DIAGS : 0;
  g_sjprof.flush_diags = g_sjprof.flush_diags_cap
                           ? (SJProfFlushRecord *)malloc((size_t)g_sjprof.flush_diags_cap * sizeof(SJProfFlushRecord))
                           : NULL;
  g_sjprof.num_flush_diags = 0;

  g_sjprof.alloc_samples_cap = (alloc_bytes > 0) ? SJ_PROF_MAX_ALLOC_SAMPLES : 0;
  g_sjprof.alloc_samples = g_sjprof.alloc_samples_cap
                             ? (SJProfAllocSample *)malloc((size_t)g_sjprof.alloc_samples_cap * sizeof(SJProfAllocSample))
                             : NULL;
  g_sjprof.num_alloc_samples = 0;
  g_sjprof.alloc_frames = NULL;
  g_sjprof.num_alloc_frames = 0;
  g_sjprof.alloc_frames_cap = 0;
  g_sjprof.in_alloc_hook = 0;
  g_sjprof.alloc_total_bytes = 0;
  g_sjprof.alloc_total_samples = 0;
  g_sjprof.alloc_dropped_samples = 0;
  memset(g_sjprof.alloc_bytes_by_type, 0, sizeof(g_sjprof.alloc_bytes_by_type));
  memset(g_sjprof.alloc_count_by_type, 0, sizeof(g_sjprof.alloc_count_by_type));

  g_sjprof.samples_cap = (sample_us > 0) ? SJ_PROF_MAX_SAMPLES : 0;
  g_sjprof.samples = (sample_us > 0) ? (SJProfSample *)malloc((size_t)g_sjprof.samples_cap * sizeof(SJProfSample)) : NULL;
  g_sjprof.num_samples = 0;
  g_sjprof.sample_frames = NULL;
  g_sjprof.num_sample_frames = 0;
  g_sjprof.sample_frames_cap = 0;
  g_sjprof.total_sample_weight = 0;
  g_sjprof.dropped_samples = 0;

  /* Reset counters */
  memset(g_sjprof.async_vm_ticks, 0, sizeof(g_sjprof.async_vm_ticks));
  g_sjprof.cum_lua_wall_ns = 0;
  g_sjprof.prev_frame_lua_ns = 0;
  g_sjprof.prev_frame_gc_ns = 0;
  g_sjprof.prev_frame_jit_ns = 0;
  g_sjprof.prev_frame_alloc_bytes = 0;
  g_sjprof.prev_frame_rec_abort_ns = 0;
  g_sjprof.prev_frame_rec_work_ns = 0;
  g_sjprof.prev_frame_compiles = 0;
  g_sjprof.prev_frame_aborts = 0;
  g_sjprof.prev_frame_flushes = 0;
  g_sjprof.prev_frame_evicts = 0;
  g_sjprof.prev_frame_texits = 0;

  g_sjprof.gc_nest = 0;
  memset(g_sjprof.gc_base_depth, 0, sizeof(g_sjprof.gc_base_depth));
  memset(g_sjprof.gc_child_wall_ns, 0, sizeof(g_sjprof.gc_child_wall_ns));
  memset(g_sjprof.gc_child_cpu_ns, 0, sizeof(g_sjprof.gc_child_cpu_ns));
  g_sjprof.gc_total_wall_ns = 0;
  g_sjprof.gc_minor_count = 0; g_sjprof.gc_minor_wall_ns = 0; g_sjprof.gc_minor_max_ns = 0; g_sjprof.gc_minor_freed = 0;
  g_sjprof.gc_minor_nursery_scanned = 0;
  g_sjprof.gc_minor_remset_scanned = 0;
  g_sjprof.gc_minor_remset_bytes = 0;
  g_sjprof.gc_minor_oldweak_scanned = 0;
  g_sjprof.gc_minor_oldthreads_scanned = 0;
  g_sjprof.gc_minor_str_dirty_buckets = 0;
  g_sjprof.gc_minor_promoted_bytes = 0;
  g_sjprof.gc_minor_promoted_objs = 0;
  g_sjprof.gc_minor_freed_bytes = 0;
  g_sjprof.gc_minor_freed_objs = 0;
  g_sjprof.gc_major_step_count = 0; g_sjprof.gc_major_step_wall_ns = 0; g_sjprof.gc_major_step_max_ns = 0;
  g_sjprof.gc_atomic_count = 0; g_sjprof.gc_atomic_wall_ns = 0; g_sjprof.gc_atomic_max_ns = 0;
  g_sjprof.gc_full_count = 0; g_sjprof.gc_full_wall_ns = 0; g_sjprof.gc_full_max_ns = 0;
  g_sjprof.gc_start_bytes = (uint64_t)g->gc.total;
  g_sjprof.gc_peak_bytes  = (uint64_t)g->gc.total;
  g_sjprof.gc_end_bytes   = (uint64_t)g->gc.total;

  g_sjprof.jit_rec_active = 0;
  g_sjprof.jit_rec_gc_wall_ns = 0;
  g_sjprof.jit_rec_gc_cpu_ns  = 0;
  g_sjprof.jit_rec_sess_active = 0;
  g_sjprof.jit_rec_is_side = 0;
  g_sjprof.jit_rec_cur_retries = 0;
  g_sjprof.jit_rec_cur_traceno = 0;
  g_sjprof.jit_rec_cur_parent = 0;
  g_sjprof.jit_rec_cur_exitno = 0;
  g_sjprof.jit_rec_cur_loc_id = 0;
  g_sjprof.jit_rec_cur_bc_count = 0;
  g_sjprof.jit_rec_sess_start_wall = 0;
  g_sjprof.jit_rec_sess_end_wall = 0;
  g_sjprof.jit_rec_sess_gc_wall_ns = 0;
  g_sjprof.jit_rec_sess_work_ns = 0;
  g_sjprof.jit_rec_step_t0 = 0;
  g_sjprof.jit_rec_ok_count = 0;
  g_sjprof.jit_rec_ok_wall_ns = 0;
  g_sjprof.jit_rec_ok_work_ns = 0;
  g_sjprof.jit_rec_ok_ir = 0;
  g_sjprof.jit_rec_ok_snap = 0;
  g_sjprof.jit_rec_abort_count = 0;
  g_sjprof.jit_rec_abort_wall_ns = 0;
  g_sjprof.jit_rec_abort_work_ns = 0;
  g_sjprof.jit_rec_abort_ir = 0;
  g_sjprof.jit_rec_abort_snap = 0;
  g_sjprof.jit_rec_retries = 0;
  g_sjprof.jit_rec_max_abort_ns = 0;

  g_sjprof.jit_compiles = 0; g_sjprof.jit_side_traces = 0;
  g_sjprof.jit_compile_wall_ns = 0; g_sjprof.jit_compile_max_ns = 0;
  g_sjprof.jit_aborts = 0; g_sjprof.jit_abort_instants = 0;
  g_sjprof.jit_flushes = 0;
  g_sjprof.jit_pending_flush_reason = SJ_PROF_FLUSH_UNKNOWN;
  memset(g_sjprof.jit_flush_reasons, 0, sizeof(g_sjprof.jit_flush_reasons));
  g_sjprof.jit_evicts = 0;
  g_sjprof.jit_evicted_traces = 0; g_sjprof.jit_evicted_mcode_bytes = 0;
  g_sjprof.jit_evict_attempts = 0;
  g_sjprof.jit_evict_failures = 0;
  g_sjprof.jit_evict_reclaim_only = 0;
  g_sjprof.jit_evict_mcode_attempts = 0;
  g_sjprof.jit_evict_mcode_failures = 0;
  g_sjprof.jit_evict_slabs_picked = 0;
  g_sjprof.jit_evict_slabs_reclaimed = 0;
  g_sjprof.jit_evict_blk_exitstub = 0;
  g_sjprof.jit_evict_blk_pinned = 0;
  g_sjprof.jit_evict_blk_pic_stub = 0;
  g_sjprof.jit_evict_blk_cross_link = 0;
  g_sjprof.jit_pic_armed = 0;
  g_sjprof.jit_pic_promoted = 0;
  g_sjprof.jit_pic_inserts = 0;
  g_sjprof.jit_pic_full_exits = 0;
  g_sjprof.jit_pic_miss_exits = 0;
  g_sjprof.jit_pic_closed_exits = 0;
  g_sjprof.jit_pic_disqual_exits = 0;
  g_sjprof.jit_total_exits = 0;
  g_sjprof.jit_active_traces = 0;

  /* Register & prepare main thread */
  SJProfThread *mth = sj_prof_get_thread();
  if (mth) {
    mth->is_main = 1;
    g_sjprof.main_thread = mth;
    sj_thread_prepare_session(mth, g_sjprof.session_gen);
  }
  /* Update is_main on any previously registered threads */
  {
    uint32_t nt = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
    uint32_t i;
    for (i = 0; i < nt; i++) {
      if (g_sjprof.threads[i])
        g_sjprof.threads[i]->is_main = (g_sjprof.threads[i]->tid == g_sjprof.main_tid) ? 1u : 0u;
    }
  }

  /* Intern well-known DST frame/Lua zone names */
  g_sjprof.frame_zone_id      = sj_str_intern_cstr(mth, g_sjprof.frame_zone_name);
  g_sjprof.lua_update_id      = sj_str_intern_cstr(mth, "Simulation::luaUpdate");
  g_sjprof.lua_wall_update_id = sj_str_intern_cstr(mth, "Lua Wall Update");
  g_sjprof.lua_post_phys_id   = sj_str_intern_cstr(mth, "Simulation::luaPostPhysicsWallUpdate");

  /* Snapshot all already-compiled JIT traces so samples/exits resolve cleanly */
#if LJ_HASJIT
  {
    jit_State *J = G2J(g);
    g_sjprof.jit_enabled_at_start = (J->flags & JIT_F_ON) ? 1 : 0;
    MSize i;
    for (i = 1; i < J->sizetrace && i < SJ_PROF_MAX_TRACES; i++) {
      GCtrace *T = traceref(J, i);
      if (T && T != &J->cur) {
        g_sjprof.jit_active_traces++;
        sj_populate_trace_meta(J, T, mth, 0);
      }
    }
  }
#else
  g_sjprof.jit_enabled_at_start = 0;
#endif

  g_sjprof.start_realtime_ns = sj_realtime_ns();
  g_sjprof.start_wall_ns = sj_wall_ns();
  g_sjprof.start_cpu_ns  = sj_prof_thread_cpu_ns();
  g_sjprof.stop_wall_ns  = g_sjprof.start_wall_ns;
  g_sjprof.stop_cpu_ns   = g_sjprof.start_cpu_ns;
  g_sjprof.last_manual_frame_wall_ns = g_sjprof.start_wall_ns;
  g_sjprof.last_manual_frame_cpu_ns  = g_sjprof.start_cpu_ns;

  /* Publish active flags with release semantics */
  sj_store_rel(&sj_prof_alloc_g, g);
  g->sj_prof_alloc_countdown = (int64_t)(alloc_bytes ? alloc_bytes : SJ_PROF_DEFAULT_ALLOC_BYTES);
  sj_store_rel(&g_sjprof.active, 1);
  if (zones || frames) sj_store_rel(&sj_prof_active_flag, 1);
  if (vm) sj_store_rel(&sj_prof_vm_flag, 1);
  if (alloc_bytes > 0) {
    __atomic_store_n(&g->sj_prof_alloc_on, 1, __ATOMIC_RELEASE);
    sj_store_rel(&sj_prof_alloc_flag, 1);
  } else {
    __atomic_store_n(&g->sj_prof_alloc_on, 0, __ATOMIC_RELEASE);
  }

  /* Start native C sampler (zero Lua callbacks, zero trace flush in 'z' mode!) */
#if LJ_HASPROFILE
  if (sample_us > 0) {
    char mode_buf[32];
    if (sample_mode == 'f' || sample_mode == 'l')
      snprintf(mode_buf, sizeof(mode_buf), "%cu%u", (char)sample_mode, sample_us);
    else
      snprintf(mode_buf, sizeof(mode_buf), "u%u", sample_us);
    /* Stop any pre-existing starvejit.profile session BEFORE setting our tick hook. */
    luaJIT_profile_stop(L);
    lj_profile_set_tick_hook(sj_prof_on_timer_tick);
    luaJIT_profile_start(L, mode_buf, sj_prof_sample_cb, NULL);
  }
#endif
  return 1;
}

/* ---- Binary (.sjprof v2) Writer ----------------------------------------- */

static void wr_u8(FILE *fp, uint8_t v)   { fwrite(&v, 1, 1, fp); }
static void wr_u16(FILE *fp, uint16_t v) { fwrite(&v, 2, 1, fp); }
static void wr_u32(FILE *fp, uint32_t v) { fwrite(&v, 4, 1, fp); }
static void wr_u64(FILE *fp, uint64_t v) { fwrite(&v, 8, 1, fp); }

static uint32_t sj_thread_zstat_count(const SJProfThread *th)
{
  uint32_t nz = 0, k;
  if (!th || !th->zstats) return 0;
  for (k = 0; k < SJ_PROF_ZSTAT_SLOTS; k++)
    if (th->zstats[k].name_id != 0) nz++;
  return nz;
}

static int sj_write_sjprof(const char *path, uint64_t wall_end, uint64_t cpu_end,
                           uint64_t gc_end_bytes, char *errbuf, size_t errsz)
{
  FILE *fp = fopen(path, "wb");
  if (!fp) {
    snprintf(errbuf, errsz, "cannot open '%s' for writing", path);
    return 0;
  }
  char *io_buf = (char *)malloc(65536);
  if (io_buf) setvbuf(fp, io_buf, _IOFBF, 65536);

  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t active_threads = 0, i;
  for (i = 0; i < nthreads; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (th && (th->ev_count > 0 || th->is_main || sj_thread_zstat_count(th) > 0))
      active_threads++;
  }

  /* Count populated tables */
  uint32_t num_traces = 0, num_aborts = 0, num_texits = 0, num_azones = 0;
  if (g_sjprof.trace_meta) {
    for (i = 1; i < SJ_PROF_MAX_TRACES; i++) {
      if (g_sjprof.trace_meta[i].seen ||
          (g_sjprof.trace_timer_hits && g_sjprof.trace_timer_hits[i] > 0))
        num_traces++;
    }
  }
  if (g_sjprof.aborts) {
    for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++)
      if (g_sjprof.aborts[i].count > 0) num_aborts++;
  }
  if (g_sjprof.texits) {
    for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++)
      if (g_sjprof.texits[i].count > 0 || g_sjprof.texits[i].abort_count > 0) num_texits++;
  }
  if (g_sjprof.async_zones) {
    for (i = 0; i < SJ_PROF_AZONE_SLOTS; i++)
      if (g_sjprof.async_zones[i].ticks > 0) num_azones++;
  }

  uint64_t dur_wall = (wall_end >= g_sjprof.start_wall_ns) ? (wall_end - g_sjprof.start_wall_ns) : 0;
  uint64_t dur_cpu  = (cpu_end  >= g_sjprof.start_cpu_ns)  ? (cpu_end  - g_sjprof.start_cpu_ns)  : 0;
  uint64_t peak_bytes = g_sjprof.gc_peak_bytes;
  if (gc_end_bytes > peak_bytes) peak_bytes = gc_end_bytes;

  /* 1. Header */
  fwrite("SJPROF01", 1, 8, fp);
  wr_u32(fp, 2u); /* version 2 (Sections 1..9 identical to v1 + Section 10 extended diagnostics) */
  wr_u32(fp, sj_prof_cpu_is_coarse() ? SJ_PROF_FLAG_COARSE_CPU : 0u); /* flags */
  wr_u64(fp, g_sjprof.start_realtime_ns);
  wr_u64(fp, dur_wall);
  wr_u64(fp, dur_cpu);
  wr_u64(fp, (uint64_t)g_sjprof.exe_base);
  wr_u32(fp, sj_get_pid());
  wr_u32(fp, g_sjprof.opt_sample_us);
  wr_u8(fp, g_sjprof.opt_sample_mode);
#ifdef _WIN32
  wr_u8(fp, 1u);
#else
  wr_u8(fp, 0u);
#endif
  wr_u8(fp, g_sjprof.jit_enabled_at_start);
  wr_u8(fp, 0u);
  fwrite(g_sjprof.proc_name, 1, 64, fp);
  fwrite(g_sjprof.label, 1, 64, fp);

  /* Section counts */
  wr_u32(fp, g_sjprof.num_strings);
  wr_u32(fp, active_threads);
  wr_u32(fp, g_sjprof.num_frames);
  wr_u32(fp, g_sjprof.num_samples);
  wr_u32(fp, num_traces);
  wr_u32(fp, num_aborts);
  wr_u32(fp, num_texits);
  wr_u32(fp, num_azones);

  /* Summary aggregate block */
  wr_u64(fp, g_sjprof.gc_total_wall_ns);
  wr_u64(fp, g_sjprof.gc_minor_count);
  wr_u64(fp, g_sjprof.gc_minor_wall_ns);
  wr_u64(fp, g_sjprof.gc_minor_max_ns);
  wr_u64(fp, g_sjprof.gc_minor_freed);
  wr_u64(fp, g_sjprof.gc_major_step_count);
  wr_u64(fp, g_sjprof.gc_major_step_wall_ns);
  wr_u64(fp, g_sjprof.gc_major_step_max_ns);
  wr_u64(fp, g_sjprof.gc_atomic_count);
  wr_u64(fp, g_sjprof.gc_atomic_wall_ns);
  wr_u64(fp, g_sjprof.gc_atomic_max_ns);
  wr_u64(fp, g_sjprof.gc_full_count);
  wr_u64(fp, g_sjprof.gc_full_wall_ns);
  wr_u64(fp, g_sjprof.gc_full_max_ns);
  wr_u64(fp, g_sjprof.gc_start_bytes);
  wr_u64(fp, peak_bytes);
  wr_u64(fp, gc_end_bytes);

  wr_u32(fp, g_sjprof.jit_compiles);
  wr_u32(fp, g_sjprof.jit_side_traces);
  wr_u64(fp, g_sjprof.jit_compile_wall_ns);
  wr_u64(fp, g_sjprof.jit_compile_max_ns);
  wr_u32(fp, g_sjprof.jit_aborts);
  wr_u32(fp, g_sjprof.jit_flushes);
  wr_u32(fp, g_sjprof.jit_evicts);
  wr_u32(fp, g_sjprof.jit_active_traces);
  wr_u64(fp, g_sjprof.jit_evicted_traces);
  wr_u64(fp, g_sjprof.jit_evicted_mcode_bytes);
  wr_u64(fp, g_sjprof.jit_total_exits);
  wr_u64(fp, g_sjprof.total_sample_weight);
  wr_u32(fp, g_sjprof.dropped_samples);
  wr_u32(fp, 0u);
  for (i = 0; i < 6; i++)
    wr_u64(fp, g_sjprof.async_vm_ticks[i]);

  /* 2. String Table (IDs 1..num_strings) */
  for (i = 1; i <= g_sjprof.num_strings; i++) {
    uint16_t len = g_sjprof.str_lens[i];
    const char *s = sj_str_get(i);
    wr_u16(fp, len);
    if (len > 0) fwrite(s, 1, len, fp);
  }

  /* 3. Threads */
  for (i = 0; i < nthreads; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    uint32_t nz = sj_thread_zstat_count(th), k;
    if (!th || (th->ev_count == 0 && !th->is_main && nz == 0)) continue;
    wr_u64(fp, th->tid);
    fwrite(th->name, 1, 32, fp);
    wr_u32(fp, th->is_main);
    wr_u32(fp, nz);
    wr_u32(fp, th->ev_count);
    wr_u32(fp, th->ev_dropped);

    if (th->zstats) {
      for (k = 0; k < SJ_PROF_ZSTAT_SLOTS; k++) {
        SJProfZoneStat *zs = &th->zstats[k];
        if (zs->name_id == 0) continue;
        wr_u32(fp, zs->name_id);
        wr_u8(fp, zs->cat);
        wr_u8(fp, 0); wr_u16(fp, 0);
        wr_u64(fp, zs->count);
        wr_u64(fp, zs->total_wall_ns);
        wr_u64(fp, zs->self_wall_ns);
        wr_u64(fp, zs->total_cpu_ns);
        wr_u64(fp, zs->self_cpu_ns);
        wr_u64(fp, zs->max_wall_ns);
        wr_u64(fp, zs->min_wall_ns);
      }
    }

    if (th->events && th->ev_count > 0) {
      if (th->ev_wrapped && th->ev_count == th->ev_cap) {
        /* Unroll ring buffer in chronological order */
        uint32_t first = th->ev_cap - th->ev_head;
        if (first > 0)
          fwrite(&th->events[th->ev_head], sizeof(SJProfEvent), first, fp);
        if (th->ev_head > 0)
          fwrite(&th->events[0], sizeof(SJProfEvent), th->ev_head, fp);
      } else {
        fwrite(th->events, sizeof(SJProfEvent), th->ev_count, fp);
      }
    }
  }

  /* 4. Frames */
  if (g_sjprof.frames && g_sjprof.num_frames > 0) {
    for (i = 0; i < g_sjprof.num_frames; i++) {
      const SJProfFrameRecord *fr = &g_sjprof.frames[i];
      wr_u64(fp, fr->ts_ns);
      wr_u64(fp, fr->wall_ns);
      wr_u64(fp, fr->cpu_ns);
      wr_u64(fp, fr->lua_wall_ns);
      wr_u64(fp, fr->gc_wall_ns);
      wr_u64(fp, fr->jit_wall_ns);
      wr_u64(fp, fr->heap_bytes);
      wr_u64(fp, fr->old_bytes);
      wr_u64(fp, fr->mcode_bytes);
      wr_u32(fp, fr->active_traces);
      wr_u32(fp, fr->compiles);
      wr_u32(fp, fr->aborts);
      wr_u32(fp, fr->flushes);
      wr_u32(fp, fr->evictions);
      wr_u32(fp, fr->texits);
    }
  }

  /* 5. Traces */
  if (g_sjprof.trace_meta) {
    for (i = 1; i < SJ_PROF_MAX_TRACES; i++) {
      SJProfTraceMeta *tm = &g_sjprof.trace_meta[i];
      uint32_t thits = g_sjprof.trace_timer_hits ? g_sjprof.trace_timer_hits[i] : 0;
      if (!tm->seen && thits == 0) continue;
      wr_u32(fp, i);
      wr_u32(fp, tm->parent);
      wr_u16(fp, tm->exitno);
      wr_u8(fp, tm->linktype);
      wr_u8(fp, tm->pic_hub);
      wr_u32(fp, tm->nins);
      wr_u32(fp, tm->szmcode);
      wr_u32(fp, tm->loc_str_id);
      wr_u64(fp, (uint64_t)thits);
      wr_u64(fp, tm->total_exits);
    }
  }

  /* 6. Aborts */
  if (g_sjprof.aborts) {
    for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++) {
      SJProfAbortEntry *ae = &g_sjprof.aborts[i];
      if (ae->count == 0) continue;
      wr_u32(fp, ae->loc_str_id);
      wr_u32(fp, ae->reason_str_id);
      wr_u32(fp, ae->err_code);
      wr_u32(fp, ae->count);
    }
  }

  /* 7. Trace Exits */
  if (g_sjprof.texits) {
    for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++) {
      SJProfTExitEntry *te = &g_sjprof.texits[i];
      if (te->count == 0 && te->abort_count == 0) continue;
      wr_u32(fp, te->traceno);
      wr_u32(fp, te->exitno);
      wr_u32(fp, te->snap_loc_str_id);
      wr_u64(fp, te->count);
    }
  }

  /* 8. Lua Stack Samples */
  if (g_sjprof.samples && g_sjprof.num_samples > 0) {
    for (i = 0; i < g_sjprof.num_samples; i++) {
      const SJProfSample *sp = &g_sjprof.samples[i];
      wr_u64(fp, sp->ts_ns);
      wr_u32(fp, sp->weight);
      wr_u32(fp, sp->traceno);
      wr_u32(fp, sp->cpp_zone_id);
      wr_u8(fp, sp->vmstate);
      wr_u8(fp, sp->depth);
      if (sp->depth > 0)
        fwrite(&g_sjprof.sample_frames[sp->frame_off], sizeof(uint32_t), sp->depth, fp);
    }
  }

  /* 9. Async Timer Zones */
  if (g_sjprof.async_zones) {
    for (i = 0; i < SJ_PROF_AZONE_SLOTS; i++) {
      SJProfAsyncZoneEntry *az = &g_sjprof.async_zones[i];
      if (az->ticks == 0) continue;
      wr_u32(fp, az->zone_str_id);
      wr_u8(fp, az->vm_bucket);
      wr_u8(fp, 0); wr_u16(fp, 0);
      wr_u64(fp, az->ticks);
    }
  }

  /* 10. v2 Extended Diagnostics */
  {
    uint32_t num_frame_ext = (g_sjprof.frame_ext && g_sjprof.num_frames > 0) ? g_sjprof.num_frames : 0u;
    /* 10a. Extended summary & section counts */
    fwrite("SJV2", 1, 4, fp);
    wr_u32(fp, g_sjprof.num_rec_spans);
    wr_u32(fp, g_sjprof.num_alloc_samples);
    wr_u32(fp, g_sjprof.num_evict_diags);
    wr_u32(fp, g_sjprof.num_flush_diags);
    wr_u32(fp, num_aborts);
    wr_u32(fp, num_texits);
    wr_u32(fp, num_frame_ext);
    wr_u32(fp, g_sjprof.opt_alloc_bytes);

    /* Minor GC internal counters (10 x u64) */
    wr_u64(fp, g_sjprof.gc_minor_nursery_scanned);
    wr_u64(fp, g_sjprof.gc_minor_remset_scanned);
    wr_u64(fp, g_sjprof.gc_minor_remset_bytes);
    wr_u64(fp, g_sjprof.gc_minor_oldweak_scanned);
    wr_u64(fp, g_sjprof.gc_minor_oldthreads_scanned);
    wr_u64(fp, g_sjprof.gc_minor_str_dirty_buckets);
    wr_u64(fp, g_sjprof.gc_minor_promoted_bytes);
    wr_u64(fp, g_sjprof.gc_minor_promoted_objs);
    wr_u64(fp, g_sjprof.gc_minor_freed_bytes);
    wr_u64(fp, g_sjprof.gc_minor_freed_objs);

    /* JIT recording phase aggregates (12 x u64) */
    wr_u64(fp, g_sjprof.jit_rec_ok_count);
    wr_u64(fp, g_sjprof.jit_rec_ok_wall_ns);
    wr_u64(fp, g_sjprof.jit_rec_ok_work_ns);
    wr_u64(fp, g_sjprof.jit_rec_ok_ir);
    wr_u64(fp, g_sjprof.jit_rec_ok_snap);
    wr_u64(fp, g_sjprof.jit_rec_abort_count);
    wr_u64(fp, g_sjprof.jit_rec_abort_wall_ns);
    wr_u64(fp, g_sjprof.jit_rec_abort_work_ns);
    wr_u64(fp, g_sjprof.jit_rec_abort_ir);
    wr_u64(fp, g_sjprof.jit_rec_abort_snap);
    wr_u64(fp, g_sjprof.jit_rec_retries);
    wr_u64(fp, g_sjprof.jit_rec_max_abort_ns);

    /* SJPIC aggregates (7 x u64) */
    wr_u64(fp, g_sjprof.jit_pic_armed);
    wr_u64(fp, g_sjprof.jit_pic_promoted);
    wr_u64(fp, g_sjprof.jit_pic_inserts);
    wr_u64(fp, g_sjprof.jit_pic_full_exits);
    wr_u64(fp, g_sjprof.jit_pic_miss_exits);
    wr_u64(fp, g_sjprof.jit_pic_closed_exits);
    wr_u64(fp, g_sjprof.jit_pic_disqual_exits);

    /* Eviction & Flush aggregates (11 x u64 + SJ_PROF_FLUSH__MAX x u32) */
    wr_u64(fp, g_sjprof.jit_evict_attempts);
    wr_u64(fp, g_sjprof.jit_evict_failures);
    wr_u64(fp, g_sjprof.jit_evict_reclaim_only);
    wr_u64(fp, g_sjprof.jit_evict_mcode_attempts);
    wr_u64(fp, g_sjprof.jit_evict_mcode_failures);
    wr_u64(fp, g_sjprof.jit_evict_slabs_picked);
    wr_u64(fp, g_sjprof.jit_evict_slabs_reclaimed);
    wr_u64(fp, g_sjprof.jit_evict_blk_exitstub);
    wr_u64(fp, g_sjprof.jit_evict_blk_pinned);
    wr_u64(fp, g_sjprof.jit_evict_blk_pic_stub);
    wr_u64(fp, g_sjprof.jit_evict_blk_cross_link);
    for (i = 0; i < SJ_PROF_FLUSH__MAX; i++)
      wr_u32(fp, g_sjprof.jit_flush_reasons[i]);

    /* Allocation profiler aggregates */
    wr_u64(fp, g_sjprof.alloc_total_bytes);
    wr_u64(fp, g_sjprof.alloc_total_samples);
    wr_u32(fp, g_sjprof.alloc_dropped_samples);
    wr_u32(fp, (uint32_t)SJ_PROF_ALLOC__MAX);
    for (i = 0; i < SJ_PROF_ALLOC__MAX; i++) {
      wr_u64(fp, g_sjprof.alloc_bytes_by_type[i]);
      wr_u64(fp, g_sjprof.alloc_count_by_type[i]);
    }

    /* 10b. JIT Recording Spans */
    if (g_sjprof.rec_spans && g_sjprof.num_rec_spans > 0) {
      for (i = 0; i < g_sjprof.num_rec_spans; i++) {
        const SJProfJitRecSpan *rs = &g_sjprof.rec_spans[i];
        wr_u64(fp, rs->ts_ns);
        wr_u64(fp, rs->dur_ns);
        wr_u64(fp, rs->work_ns);
        wr_u32(fp, rs->traceno);
        wr_u32(fp, rs->parent);
        wr_u32(fp, rs->exitno);
        wr_u32(fp, rs->loc_str_id);
        wr_u32(fp, rs->reason_str_id);
        wr_u16(fp, rs->nins);
        wr_u16(fp, rs->nsnap);
        wr_u16(fp, rs->bc_count);
        wr_u8(fp, rs->retries);
        wr_u8(fp, rs->outcome);
      }
    }

    /* 10c. Sampled Lua Allocations */
    if (g_sjprof.alloc_samples && g_sjprof.num_alloc_samples > 0) {
      for (i = 0; i < g_sjprof.num_alloc_samples; i++) {
        const SJProfAllocSample *as = &g_sjprof.alloc_samples[i];
        wr_u64(fp, as->ts_ns);
        wr_u64(fp, as->bytes);
        wr_u32(fp, as->obj_bytes);
        wr_u32(fp, as->traceno);
        wr_u32(fp, as->cpp_zone_id);
        wr_u8(fp, as->obj_type);
        wr_u8(fp, as->depth);
        if (as->depth > 0 && g_sjprof.alloc_frames)
          fwrite(&g_sjprof.alloc_frames[as->frame_off], sizeof(uint32_t), as->depth, fp);
      }
    }

    /* 10d. Abort Extended Info (1-to-1 with Section 6) */
    if (g_sjprof.aborts) {
      for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++) {
        const SJProfAbortEntry *ae = &g_sjprof.aborts[i];
        if (ae->count == 0) continue;
        wr_u64(fp, ae->wasted_wall_ns);
        wr_u64(fp, ae->wasted_work_ns);
        wr_u64(fp, ae->wasted_ir);
        wr_u64(fp, ae->wasted_snap);
        wr_u32(fp, ae->retries);
      }
    }

    /* 10e. Trace Exit Extended Info (1-to-1 with Section 7) */
    if (g_sjprof.texits) {
      for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++) {
        const SJProfTExitEntry *te = &g_sjprof.texits[i];
        if (te->count == 0 && te->abort_count == 0) continue;
        wr_u8(fp, te->exit_state);
        wr_u8(fp, te->pic_kind);
        wr_u8(fp, te->pic_has_stub);
        wr_u8(fp, te->key_overflow);
        wr_u16(fp, te->pic_count);
        wr_u16(fp, te->distinct_keys);
        wr_u16(fp, te->last_abort_err);
        wr_u32(fp, te->abort_count);
        wr_u32(fp, te->last_abort_reason_id);
      }
    }

    /* 10f. Eviction Diagnostic Records */
    if (g_sjprof.evict_diags && g_sjprof.num_evict_diags > 0) {
      for (i = 0; i < g_sjprof.num_evict_diags; i++) {
        const SJProfEvictRecord *er = &g_sjprof.evict_diags[i];
        wr_u64(fp, er->ts_ns);
        wr_u64(fp, er->dur_ns);
        wr_u64(fp, er->mcode_before);
        wr_u64(fp, er->mcode_after);
        wr_u32(fp, er->live_traces);
        wr_u32(fp, er->evicted_traces);
        wr_u32(fp, er->total_slabs);
        wr_u32(fp, er->reclaimable_slabs);
        wr_u32(fp, er->picked_slabs);
        wr_u32(fp, er->reclaimed_slabs);
        wr_u32(fp, er->blk_exitstub);
        wr_u32(fp, er->blk_pinned);
        wr_u32(fp, er->blk_pic_stub);
        wr_u32(fp, er->blk_cross_link);
        wr_u8(fp, er->need_mcode);
        wr_u8(fp, er->succeeded);
        wr_u8(fp, er->fail_stage);
        wr_u8(fp, 0u);
      }
    }

    /* 10g. Flush Diagnostic Records */
    if (g_sjprof.flush_diags && g_sjprof.num_flush_diags > 0) {
      for (i = 0; i < g_sjprof.num_flush_diags; i++) {
        const SJProfFlushRecord *fr = &g_sjprof.flush_diags[i];
        wr_u64(fp, fr->ts_ns);
        wr_u64(fp, fr->mcode_bytes);
        wr_u32(fp, fr->prev_traces);
        wr_u32(fp, fr->total_slabs);
        wr_u32(fp, fr->slabs_exitstub);
        wr_u32(fp, fr->slabs_pic_stub);
        wr_u8(fp, fr->reason);
        wr_u8(fp, 0u); wr_u8(fp, 0u); wr_u8(fp, 0u);
      }
    }

    /* 10h. Frame Extended Info (1-to-1 with Section 4) */
    if (num_frame_ext > 0) {
      for (i = 0; i < num_frame_ext; i++) {
        const SJProfFrameExt *fe = &g_sjprof.frame_ext[i];
        wr_u64(fp, fe->alloc_bytes);
        wr_u64(fp, fe->rec_abort_ns);
        wr_u64(fp, fe->rec_work_ns);
      }
    }
  }

  int ok = !ferror(fp);
  if (fclose(fp) != 0) ok = 0;
  free(io_buf);
  if (!ok) {
    snprintf(errbuf, errsz, "I/O error writing '%s'", path);
    return 0;
  }
  return 1;
}

/* ---- Direct Chrome Trace / Perfetto JSON Writer ------------------------- */

static void json_write_str(FILE *fp, const char *s)
{
  fputc('"', fp);
  if (s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
      unsigned char c = *p++;
      if (c == '"')       fputs("\\\"", fp);
      else if (c == '\\') fputs("\\\\", fp);
      else if (c == '\n') fputs("\\n", fp);
      else if (c == '\r') fputs("\\r", fp);
      else if (c == '\t') fputs("\\t", fp);
      else if (c < 0x20)  fprintf(fp, "\\u%04x", c);
      else if (c < 0x80)  fputc(c, fp);
      else if ((c & 0xE0) == 0xC0 && c >= 0xC2 && (p[0] & 0xC0) == 0x80) {
        fputc(c, fp); fputc(*p++, fp);
      } else if ((c & 0xF0) == 0xE0 && (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80 &&
                 !(c == 0xE0 && p[0] < 0xA0) && !(c == 0xED && p[0] >= 0xA0)) {
        fputc(c, fp); fputc(*p++, fp); fputc(*p++, fp);
      } else if ((c & 0xF8) == 0xF0 && c <= 0xF4 &&
                 (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
                 !(c == 0xF0 && p[0] < 0x90) && !(c == 0xF4 && p[0] >= 0x90)) {
        fputc(c, fp); fputc(*p++, fp); fputc(*p++, fp); fputc(*p++, fp);
      } else {
        /* Replace invalid UTF-8 byte with U+FFFD so output is always valid RFC 8259 JSON */
        fputs("\\ufffd", fp);
      }
    }
  }
  fputc('"', fp);
}

static const char *sj_cat_name(uint8_t cat)
{
  switch (cat) {
  case SJ_PROF_CAT_DST_CPP: return "dst_cpp";
  case SJ_PROF_CAT_DST_LUA: return "dst_lua";
  case SJ_PROF_CAT_VM_GC:   return "vm_gc";
  case SJ_PROF_CAT_VM_JIT:  return "vm_jit";
  case SJ_PROF_CAT_USER:    return "user";
  case SJ_PROF_CAT_FRAME:   return "frame";
  default:                  return "other";
  }
}

static int sj_write_perfetto_json(const char *path, char *errbuf, size_t errsz)
{
  FILE *fp = fopen(path, "wb");
  if (!fp) {
    snprintf(errbuf, errsz, "cannot open '%s' for writing", path);
    return 0;
  }
  char *io_buf = (char *)malloc(65536);
  if (io_buf) setvbuf(fp, io_buf, _IOFBF, 65536);

  uint32_t pid = sj_get_pid();
  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t i, k;
  int first = 1;

  fputs("{\"displayTimeUnit\":\"ms\",\"traceEvents\":[\n", fp);

  /* Process metadata */
  fprintf(fp, "{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":%u,\"tid\":0,\"args\":{\"name\":", pid);
  json_write_str(fp, g_sjprof.label[0] ? g_sjprof.label : g_sjprof.proc_name);
  fputs("}}", fp);
  first = 0;

  /* Thread metadata + events */
  for (i = 0; i < nthreads; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (!th || (th->ev_count == 0 && !th->is_main)) continue;
    fprintf(fp, ",\n{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":%u,\"tid\":%llu,\"args\":{\"name\":",
            pid, (unsigned long long)th->tid);
    json_write_str(fp, th->is_main ? "Main/Sim" : th->name);
    fputs("}}", fp);

    uint32_t start = (th->ev_wrapped && th->ev_count == th->ev_cap) ? th->ev_head : 0;
    for (k = 0; k < th->ev_count; k++) {
      const SJProfEvent *ev = &th->events[(start + k) % th->ev_cap];
      double ts_us  = (double)ev->ts_ns / 1000.0;
      double dur_us = (double)ev->dur_ns / 1000.0;
      double cpu_us = (double)ev->cpu_ns / 1000.0;
      const char *name = sj_str_get(ev->name_id);

      fputs(",\n{\"name\":", fp);
      json_write_str(fp, name);
      if (ev->kind == SJ_PROF_EV_ZONE) {
        if (sj_prof_cpu_is_coarse()) {
          fprintf(fp, ",\"cat\":\"%s\",\"ph\":\"X\",\"pid\":%u,\"tid\":%llu,\"ts\":%.3f,\"dur\":%.3f",
                  sj_cat_name(ev->cat), pid, (unsigned long long)th->tid, ts_us, dur_us);
        } else {
          fprintf(fp, ",\"cat\":\"%s\",\"ph\":\"X\",\"pid\":%u,\"tid\":%llu,\"ts\":%.3f,\"dur\":%.3f,\"tdur\":%.3f",
                  sj_cat_name(ev->cat), pid, (unsigned long long)th->tid, ts_us, dur_us, cpu_us);
        }
        if (ev->arg_id || ev->aux) {
          fputs(",\"args\":{", fp);
          int fa = 1;
          if (ev->arg_id) {
            fputs("\"detail\":", fp);
            json_write_str(fp, sj_str_get(ev->arg_id));
            fa = 0;
          }
          if (ev->aux) {
            if (!fa) fputc(',', fp);
            fprintf(fp, "\"aux\":%u", ev->aux);
          }
          fputc('}', fp);
        }
        fputc('}', fp);
      } else if (ev->kind == SJ_PROF_EV_INSTANT) {
        fprintf(fp, ",\"cat\":\"%s\",\"ph\":\"i\",\"s\":\"t\",\"pid\":%u,\"tid\":%llu,\"ts\":%.3f",
                sj_cat_name(ev->cat), pid, (unsigned long long)th->tid, ts_us);
        if (ev->arg_id || ev->aux) {
          fputs(",\"args\":{", fp);
          int fa = 1;
          if (ev->arg_id) {
            fputs("\"detail\":", fp);
            json_write_str(fp, sj_str_get(ev->arg_id));
            fa = 0;
          }
          if (ev->aux) {
            if (!fa) fputc(',', fp);
            fprintf(fp, "\"aux\":%u", ev->aux);
          }
          fputc('}', fp);
        }
        fputc('}', fp);
      } else if (ev->kind == SJ_PROF_EV_COUNTER) {
        float fval;
        memcpy(&fval, &ev->aux, sizeof(fval));
        double dval = isfinite((double)fval) ? (double)fval : 0.0;
        fprintf(fp, ",\"cat\":\"%s\",\"ph\":\"C\",\"pid\":%u,\"tid\":%llu,\"ts\":%.3f,\"args\":{\"v\":%.4f}}",
                sj_cat_name(ev->cat), pid, (unsigned long long)th->tid, ts_us, dval);
      }
    }
  }

  /* Independent JIT:record virtual track (never overlaps Main/Sim spans!) */
  if (g_sjprof.rec_spans && g_sjprof.num_rec_spans > 0) {
    const uint32_t rec_tid = 0x70000002u;
    fprintf(fp, ",\n{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":%u,\"tid\":%u,\"args\":{\"name\":\"JIT:record\"}}",
            pid, rec_tid);
    for (i = 0; i < g_sjprof.num_rec_spans; i++) {
      const SJProfJitRecSpan *rs = &g_sjprof.rec_spans[i];
      const char *rname = (rs->outcome < 6u) ? sj_rec_outcome_names[rs->outcome] : "JIT:record";
      double ts_us = (double)rs->ts_ns / 1000.0;
      double dur_us = (double)rs->dur_ns / 1000.0;
      fputs(",\n{\"name\":", fp);
      json_write_str(fp, rname);
      fprintf(fp, ",\"cat\":\"vm_jit\",\"ph\":\"X\",\"pid\":%u,\"tid\":%u,\"ts\":%.3f,\"dur\":%.3f,\"args\":{",
              pid, rec_tid, ts_us, dur_us);
      fputs("\"detail\":", fp);
      json_write_str(fp, sj_str_get(rs->loc_str_id));
      if (rs->reason_str_id) {
        fputs(",\"reason\":", fp);
        json_write_str(fp, sj_str_get(rs->reason_str_id));
      }
      fprintf(fp, ",\"work_ms\":%.4f,\"ir\":%u,\"snap\":%u,\"bc\":%u,\"retries\":%u,\"traceno\":%u",
              (double)rs->work_ns / 1e6, (unsigned)rs->nins, (unsigned)rs->nsnap,
              (unsigned)rs->bc_count, (unsigned)rs->retries, (unsigned)rs->traceno);
      if (rs->parent)
        fprintf(fp, ",\"parent\":%u,\"exitno\":%u", (unsigned)rs->parent, (unsigned)rs->exitno);
      fputs("}}", fp);
    }
  }

  /* Frame counter tracks */
  for (i = 0; i < g_sjprof.num_frames; i++) {
    const SJProfFrameRecord *fr = &g_sjprof.frames[i];
    double ts_us = (double)fr->ts_ns / 1000.0;
    if (sj_prof_cpu_is_coarse()) {
      fprintf(fp, ",\n{\"name\":\"Frame MSPT\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"wall_ms\":%.3f,\"lua_ms\":%.3f,\"gc_ms\":%.3f,\"jit_ms\":%.3f}}",
              pid, ts_us,
              (double)fr->wall_ns / 1e6,
              (double)fr->lua_wall_ns / 1e6, (double)fr->gc_wall_ns / 1e6,
              (double)fr->jit_wall_ns / 1e6);
    } else {
      fprintf(fp, ",\n{\"name\":\"Frame MSPT\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"wall_ms\":%.3f,\"cpu_ms\":%.3f,\"lua_ms\":%.3f,\"gc_ms\":%.3f,\"jit_ms\":%.3f}}",
              pid, ts_us,
              (double)fr->wall_ns / 1e6, (double)fr->cpu_ns / 1e6,
              (double)fr->lua_wall_ns / 1e6, (double)fr->gc_wall_ns / 1e6,
              (double)fr->jit_wall_ns / 1e6);
    }
    fprintf(fp, ",\n{\"name\":\"Lua Heap (KB)\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"total_kb\":%.1f,\"old_kb\":%.1f}}",
            pid, ts_us, (double)fr->heap_bytes / 1024.0, (double)fr->old_bytes / 1024.0);
    fprintf(fp, ",\n{\"name\":\"JIT Traces\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"active\":%u,\"mcode_kb\":%.1f,\"exits\":%u}}",
            pid, ts_us, fr->active_traces, (double)fr->mcode_bytes / 1024.0, fr->texits);
    if (g_sjprof.frame_ext && (g_sjprof.opt_alloc_bytes > 0 || g_sjprof.alloc_total_bytes > 0 ||
                               g_sjprof.jit_rec_abort_wall_ns > 0 || g_sjprof.jit_rec_ok_work_ns > 0)) {
      const SJProfFrameExt *fe = &g_sjprof.frame_ext[i];
      fprintf(fp, ",\n{\"name\":\"Lua Alloc (KB)\",\"ph\":\"C\",\"pid\":%u,\"ts\":%.3f,\"args\":{\"alloc_kb\":%.1f,\"rec_abort_ms\":%.3f,\"rec_work_ms\":%.3f}}",
              pid, ts_us, (double)fe->alloc_bytes / 1024.0,
              (double)fe->rec_abort_ns / 1e6, (double)fe->rec_work_ns / 1e6);
    }
  }

  (void)first;
  fputs("\n]}\n", fp);
  int ok = !ferror(fp);
  if (fclose(fp) != 0) ok = 0;
  free(io_buf);
  if (!ok) {
    snprintf(errbuf, errsz, "I/O error writing '%s'", path);
    return 0;
  }
  return 1;
}

static int sj_dump_auto(const char *path, uint64_t wall_end, uint64_t cpu_end,
                        uint64_t gc_end_bytes, char *errbuf, size_t errsz)
{
  size_t len = strlen(path);
  if (len >= 5 && strcmp(path + len - 5, ".json") == 0)
    return sj_write_perfetto_json(path, errbuf, errsz);
  return sj_write_sjprof(path, wall_end, cpu_end, gc_end_bytes, errbuf, errsz);
}

static void sj_pause_for_snapshot(int *was_active, uint64_t *wall_end,
                                  uint64_t *cpu_end, uint64_t *gc_end_bytes)
{
  int act = (sj_load_acq(&g_sjprof.active) != 0);
  *was_active = act;
  if (act) {
    *wall_end = sj_wall_ns();
    *cpu_end  = sj_prof_thread_cpu_ns();
    *gc_end_bytes = g_sjprof.g ? (uint64_t)g_sjprof.g->gc.total : g_sjprof.gc_end_bytes;
    sj_store_rel(&sj_prof_alloc_flag, 0);
    if (g_sjprof.g) __atomic_store_n(&g_sjprof.g->sj_prof_alloc_on, 0, __ATOMIC_RELEASE);
    sj_store_rel(&sj_prof_vm_flag, 0);
    sj_store_rel(&sj_prof_active_flag, 0);
    sj_store_rel(&g_sjprof.active, 0);
    sj_drain_all_threads();
  } else {
    *wall_end = g_sjprof.stop_wall_ns;
    *cpu_end  = g_sjprof.stop_cpu_ns;
    *gc_end_bytes = g_sjprof.gc_end_bytes;
  }
}

static void sj_resume_after_snapshot(int was_active)
{
  if (!was_active) return;
  /* Reset non-main worker thread shadow stacks so any push/pop skipped during
     the snapshot pause cannot desynchronize subsequent pops. */
  uint32_t n = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t i;
  for (i = 0; i < n; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (th && !th->is_main) {
      th->depth = 0;
      th->overflow = 0;
      th->snap_name_id = 0;
      th->snap_depth = 0;
      th->snap_cat = 0;
    }
  }
  sj_store_rel(&sj_prof_alloc_g, g_sjprof.g);
  sj_store_rel(&g_sjprof.active, 1);
  if (g_sjprof.opt_zones || g_sjprof.opt_frames) sj_store_rel(&sj_prof_active_flag, 1);
  if (g_sjprof.opt_vm) sj_store_rel(&sj_prof_vm_flag, 1);
  if (g_sjprof.opt_alloc_bytes > 0) {
    if (g_sjprof.g) __atomic_store_n(&g_sjprof.g->sj_prof_alloc_on, 1, __ATOMIC_RELEASE);
    sj_store_rel(&sj_prof_alloc_flag, 1);
  }
}

/* ---- Summary Helpers for Lua API ---------------------------------------- */

typedef struct SJZoneAgg {
  uint32_t name_id;
  uint8_t  cat;
  uint64_t count;
  uint64_t total_wall_ns;
  uint64_t self_wall_ns;
  uint64_t total_cpu_ns;
  uint64_t self_cpu_ns;
  uint64_t max_wall_ns;
} SJZoneAgg;

static int cmp_zagg_self(const void *a, const void *b)
{
  const SJZoneAgg *x = (const SJZoneAgg *)a;
  const SJZoneAgg *y = (const SJZoneAgg *)b;
  if (y->self_wall_ns > x->self_wall_ns) return 1;
  if (y->self_wall_ns < x->self_wall_ns) return -1;
  return 0;
}

typedef struct SJFuncHit {
  uint32_t name_id;
  uint64_t self_w;
  uint64_t total_w;
} SJFuncHit;

static int cmp_fhit_self(const void *a, const void *b)
{
  const SJFuncHit *x = (const SJFuncHit *)a;
  const SJFuncHit *y = (const SJFuncHit *)b;
  if (y->self_w > x->self_w) return 1;
  if (y->self_w < x->self_w) return -1;
  if (y->total_w > x->total_w) return 1;
  if (y->total_w < x->total_w) return -1;
  return 0;
}

static int cmp_abort_cnt(const void *a, const void *b)
{
  const SJProfAbortEntry *x = (const SJProfAbortEntry *)a;
  const SJProfAbortEntry *y = (const SJProfAbortEntry *)b;
  if (y->count > x->count) return 1;
  if (y->count < x->count) return -1;
  return 0;
}

static int cmp_texit_cnt(const void *a, const void *b)
{
  const SJProfTExitEntry *x = (const SJProfTExitEntry *)a;
  const SJProfTExitEntry *y = (const SJProfTExitEntry *)b;
  if (y->count > x->count) return 1;
  if (y->count < x->count) return -1;
  if (y->abort_count > x->abort_count) return 1;
  if (y->abort_count < x->abort_count) return -1;
  return 0;
}

static int cmp_u64_asc(const void *a, const void *b)
{
  uint64_t x = *(const uint64_t *)a;
  uint64_t y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static void sj_push_summary_table(lua_State *L, int top_n, int is_active,
                                  uint64_t wall_end, uint64_t cpu_end,
                                  uint64_t gc_end_bytes)
{
  if (top_n <= 0) top_n = 15;
  if (top_n > 100) top_n = 100;

  double dur_ms = (g_sjprof.start_wall_ns && wall_end >= g_sjprof.start_wall_ns)
                    ? (double)(wall_end - g_sjprof.start_wall_ns) / 1e6 : 0.0;
  double cpu_ms = (g_sjprof.start_wall_ns && cpu_end >= g_sjprof.start_cpu_ns)
                    ? (double)(cpu_end - g_sjprof.start_cpu_ns) / 1e6 : 0.0;
  uint64_t peak_bytes = g_sjprof.gc_peak_bytes;
  if (gc_end_bytes > peak_bytes) peak_bytes = gc_end_bytes;

  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint64_t total_events = 0, dropped_events = 0;
  uint32_t i, k;
  for (i = 0; i < nthreads; i++) {
    SJProfThread *th = g_sjprof.threads[i];
    if (!th) continue;
    total_events += th->ev_count;
    dropped_events += th->ev_dropped;
  }

  lua_createtable(L, 0, 20);
  lua_pushboolean(L, is_active != 0); lua_setfield(L, -2, "active");
  lua_pushboolean(L, sj_prof_cpu_is_coarse()); lua_setfield(L, -2, "coarse_cpu");
  lua_pushstring(L, g_sjprof.proc_name); lua_setfield(L, -2, "proc_name");
  lua_pushstring(L, g_sjprof.label); lua_setfield(L, -2, "label");
  lua_pushnumber(L, dur_ms); lua_setfield(L, -2, "duration_ms");
  lua_pushnumber(L, cpu_ms); lua_setfield(L, -2, "cpu_ms");
  lua_pushnumber(L, dur_ms > 0.0 ? (cpu_ms * 100.0 / dur_ms) : 0.0); lua_setfield(L, -2, "cpu_pct");
  lua_pushnumber(L, (double)total_events); lua_setfield(L, -2, "events");
  lua_pushnumber(L, (double)dropped_events); lua_setfield(L, -2, "dropped_events");
  lua_pushnumber(L, (double)g_sjprof.num_samples); lua_setfield(L, -2, "samples");
  lua_pushnumber(L, (double)g_sjprof.total_sample_weight); lua_setfield(L, -2, "sample_weight");
  lua_pushnumber(L, (double)g_sjprof.num_frames); lua_setfield(L, -2, "frame_count");
  lua_pushnumber(L, (double)g_sjprof.num_alloc_samples); lua_setfield(L, -2, "alloc_samples");
  lua_pushnumber(L, (double)g_sjprof.alloc_total_bytes); lua_setfield(L, -2, "alloc_total_bytes");
  lua_pushnumber(L, (double)g_sjprof.num_rec_spans); lua_setfield(L, -2, "rec_spans");
  lua_pushnumber(L, (double)g_sjprof.num_evict_diags); lua_setfield(L, -2, "evict_diags");
  lua_pushnumber(L, (double)g_sjprof.num_flush_diags); lua_setfield(L, -2, "flush_diags");

  /* Frame MSPT stats */
  lua_createtable(L, 0, 14);
  if (g_sjprof.num_frames > 0 && g_sjprof.frames) {
    uint64_t *ws = (uint64_t *)malloc((size_t)g_sjprof.num_frames * sizeof(uint64_t));
    uint64_t sum = 0, sum_cpu = 0, sum_lua = 0, sum_gc = 0, sum_jit = 0;
    uint32_t over33 = 0, over100 = 0;
    for (i = 0; i < g_sjprof.num_frames; i++) {
      uint64_t w = g_sjprof.frames[i].wall_ns;
      if (ws) ws[i] = w;
      sum += w;
      sum_cpu += g_sjprof.frames[i].cpu_ns;
      sum_lua += g_sjprof.frames[i].lua_wall_ns;
      sum_gc  += g_sjprof.frames[i].gc_wall_ns;
      sum_jit += g_sjprof.frames[i].jit_wall_ns;
      if (w >= 33333333ULL) over33++;
      if (w >= 100000000ULL) over100++;
    }
    lua_pushnumber(L, (double)g_sjprof.num_frames); lua_setfield(L, -2, "count");
    lua_pushnumber(L, ((double)sum / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "avg_ms");
    lua_pushnumber(L, ((double)sum_cpu / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "cpu_avg_ms");
    lua_pushnumber(L, ((double)sum_lua / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "lua_avg_ms");
    lua_pushnumber(L, ((double)sum_gc / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "gc_avg_ms");
    lua_pushnumber(L, ((double)sum_jit / (double)g_sjprof.num_frames) / 1e6); lua_setfield(L, -2, "jit_avg_ms");
    lua_pushnumber(L, (double)over33); lua_setfield(L, -2, "over_33ms");
    lua_pushnumber(L, (double)over100); lua_setfield(L, -2, "over_100ms");
    if (ws) {
      qsort(ws, g_sjprof.num_frames, sizeof(uint64_t), cmp_u64_asc);
      uint32_t n = g_sjprof.num_frames;
      lua_pushnumber(L, (double)ws[n / 2] / 1e6); lua_setfield(L, -2, "p50_ms");
      lua_pushnumber(L, (double)ws[(n * 90) / 100] / 1e6); lua_setfield(L, -2, "p90_ms");
      lua_pushnumber(L, (double)ws[(n * 95) / 100] / 1e6); lua_setfield(L, -2, "p95_ms");
      lua_pushnumber(L, (double)ws[(n * 99) / 100] / 1e6); lua_setfield(L, -2, "p99_ms");
      lua_pushnumber(L, (double)ws[n - 1] / 1e6); lua_setfield(L, -2, "max_ms");
      free(ws);
    }
  } else {
    lua_pushnumber(L, 0); lua_setfield(L, -2, "count");
  }
  lua_setfield(L, -2, "frames");

  /* GC stats */
  lua_createtable(L, 0, 26);
  lua_pushnumber(L, (double)g_sjprof.gc_total_wall_ns / 1e6); lua_setfield(L, -2, "total_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_count); lua_setfield(L, -2, "minor_count");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_wall_ns / 1e6); lua_setfield(L, -2, "minor_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_max_ns / 1e6); lua_setfield(L, -2, "minor_max_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_freed / 1024.0); lua_setfield(L, -2, "minor_freed_kb");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_nursery_scanned); lua_setfield(L, -2, "minor_nursery_scanned");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_remset_scanned); lua_setfield(L, -2, "minor_remset_scanned");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_remset_bytes / 1024.0); lua_setfield(L, -2, "minor_remset_kb");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_oldweak_scanned); lua_setfield(L, -2, "minor_oldweak_scanned");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_oldthreads_scanned); lua_setfield(L, -2, "minor_oldthreads_scanned");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_str_dirty_buckets); lua_setfield(L, -2, "minor_str_dirty_buckets");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_promoted_bytes); lua_setfield(L, -2, "minor_promoted_bytes");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_promoted_bytes / 1024.0); lua_setfield(L, -2, "minor_promoted_kb");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_promoted_objs); lua_setfield(L, -2, "minor_promoted_objs");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_freed_bytes); lua_setfield(L, -2, "minor_freed_bytes");
  lua_pushnumber(L, (double)g_sjprof.gc_minor_freed_objs); lua_setfield(L, -2, "minor_freed_objs");
  lua_pushnumber(L, (double)g_sjprof.gc_major_step_count); lua_setfield(L, -2, "major_step_count");
  lua_pushnumber(L, (double)g_sjprof.gc_major_step_wall_ns / 1e6); lua_setfield(L, -2, "major_step_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_atomic_count); lua_setfield(L, -2, "atomic_count");
  lua_pushnumber(L, (double)g_sjprof.gc_atomic_wall_ns / 1e6); lua_setfield(L, -2, "atomic_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_atomic_max_ns / 1e6); lua_setfield(L, -2, "atomic_max_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_full_count); lua_setfield(L, -2, "full_count");
  lua_pushnumber(L, (double)g_sjprof.gc_full_wall_ns / 1e6); lua_setfield(L, -2, "full_ms");
  lua_pushnumber(L, (double)g_sjprof.gc_start_bytes / 1024.0); lua_setfield(L, -2, "start_kb");
  lua_pushnumber(L, (double)peak_bytes / 1024.0); lua_setfield(L, -2, "peak_kb");
  lua_pushnumber(L, (double)gc_end_bytes / 1024.0); lua_setfield(L, -2, "end_kb");
  lua_setfield(L, -2, "gc");

  /* JIT stats */
  lua_createtable(L, 0, 44);
  lua_pushnumber(L, (double)g_sjprof.jit_compiles); lua_setfield(L, -2, "compiles");
  lua_pushnumber(L, (double)g_sjprof.jit_side_traces); lua_setfield(L, -2, "side_traces");
  lua_pushnumber(L, (double)g_sjprof.jit_compile_wall_ns / 1e6); lua_setfield(L, -2, "compile_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_compile_max_ns / 1e6); lua_setfield(L, -2, "compile_max_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_aborts); lua_setfield(L, -2, "aborts");
  lua_pushnumber(L, (double)g_sjprof.jit_flushes); lua_setfield(L, -2, "flushes");
  lua_pushnumber(L, (double)g_sjprof.jit_evicts); lua_setfield(L, -2, "evicts");
  lua_pushnumber(L, (double)g_sjprof.jit_evicted_traces); lua_setfield(L, -2, "evicted_traces");
  lua_pushnumber(L, (double)g_sjprof.jit_evicted_mcode_bytes / 1024.0); lua_setfield(L, -2, "evicted_mcode_kb");
  lua_pushnumber(L, (double)g_sjprof.jit_total_exits); lua_setfield(L, -2, "total_exits");
  lua_pushnumber(L, (double)g_sjprof.jit_active_traces); lua_setfield(L, -2, "active_traces");
  /* Recording phase & wasted time */
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_count); lua_setfield(L, -2, "rec_ok_count");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_wall_ns / 1e6); lua_setfield(L, -2, "rec_ok_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_work_ns / 1e6); lua_setfield(L, -2, "rec_ok_work_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_ir); lua_setfield(L, -2, "rec_ok_ir");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_ok_snap); lua_setfield(L, -2, "rec_ok_snap");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_count); lua_setfield(L, -2, "rec_abort_count");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_wall_ns / 1e6); lua_setfield(L, -2, "rec_abort_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_work_ns / 1e6); lua_setfield(L, -2, "rec_abort_work_ms");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_ir); lua_setfield(L, -2, "rec_abort_ir");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_abort_snap); lua_setfield(L, -2, "rec_abort_snap");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_retries); lua_setfield(L, -2, "rec_retries");
  lua_pushnumber(L, (double)g_sjprof.jit_rec_max_abort_ns / 1e6); lua_setfield(L, -2, "rec_max_abort_ms");
  /* SJPIC degradation */
  lua_pushnumber(L, (double)g_sjprof.jit_pic_armed); lua_setfield(L, -2, "pic_armed");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_promoted); lua_setfield(L, -2, "pic_promoted");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_inserts); lua_setfield(L, -2, "pic_inserts");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_full_exits); lua_setfield(L, -2, "pic_full_exits");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_miss_exits); lua_setfield(L, -2, "pic_miss_exits");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_closed_exits); lua_setfield(L, -2, "pic_closed_exits");
  lua_pushnumber(L, (double)g_sjprof.jit_pic_disqual_exits); lua_setfield(L, -2, "pic_disqual_exits");
  /* Eviction & MCode slab failure diagnostics */
  lua_pushnumber(L, (double)g_sjprof.jit_evict_attempts); lua_setfield(L, -2, "evict_attempts");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_failures); lua_setfield(L, -2, "evict_failures");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_reclaim_only); lua_setfield(L, -2, "evict_reclaim_only");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_mcode_attempts); lua_setfield(L, -2, "evict_mcode_attempts");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_mcode_failures); lua_setfield(L, -2, "evict_mcode_failures");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_slabs_picked); lua_setfield(L, -2, "evict_slabs_picked");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_slabs_reclaimed); lua_setfield(L, -2, "evict_slabs_reclaimed");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_blk_exitstub); lua_setfield(L, -2, "evict_blk_exitstub");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_blk_pinned); lua_setfield(L, -2, "evict_blk_pinned");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_blk_pic_stub); lua_setfield(L, -2, "evict_blk_pic_stub");
  lua_pushnumber(L, (double)g_sjprof.jit_evict_blk_cross_link); lua_setfield(L, -2, "evict_blk_cross_link");
  lua_createtable(L, 0, SJ_PROF_FLUSH__MAX);
  for (i = 0; i < SJ_PROF_FLUSH__MAX; i++) {
    if (g_sjprof.jit_flush_reasons[i] > 0) {
      lua_pushnumber(L, (double)g_sjprof.jit_flush_reasons[i]);
      lua_setfield(L, -2, sj_flush_reason_names[i]);
    }
  }
  lua_setfield(L, -2, "flush_reasons");
  lua_setfield(L, -2, "jit");

  /* Allocation Profiler stats */
  lua_createtable(L, 0, 8);
  lua_pushnumber(L, (double)g_sjprof.opt_alloc_bytes); lua_setfield(L, -2, "interval_bytes");
  lua_pushnumber(L, (double)g_sjprof.alloc_total_bytes); lua_setfield(L, -2, "total_bytes");
  lua_pushnumber(L, (double)g_sjprof.alloc_total_bytes / 1024.0); lua_setfield(L, -2, "total_kb");
  lua_pushnumber(L, (double)g_sjprof.alloc_total_samples); lua_setfield(L, -2, "samples");
  lua_pushnumber(L, (double)g_sjprof.num_alloc_samples); lua_setfield(L, -2, "stored_samples");
  lua_pushnumber(L, (double)g_sjprof.alloc_dropped_samples); lua_setfield(L, -2, "dropped_samples");
  lua_createtable(L, 0, SJ_PROF_ALLOC__MAX);
  for (i = 0; i < SJ_PROF_ALLOC__MAX; i++) {
    if (g_sjprof.alloc_bytes_by_type[i] > 0 || g_sjprof.alloc_count_by_type[i] > 0) {
      lua_createtable(L, 0, 3);
      lua_pushnumber(L, (double)g_sjprof.alloc_bytes_by_type[i]); lua_setfield(L, -2, "bytes");
      lua_pushnumber(L, (double)g_sjprof.alloc_bytes_by_type[i] / 1024.0); lua_setfield(L, -2, "kb");
      lua_pushnumber(L, (double)g_sjprof.alloc_count_by_type[i]); lua_setfield(L, -2, "samples");
      lua_setfield(L, -2, sj_alloc_type_names[i]);
    }
  }
  lua_setfield(L, -2, "by_type");
  /* Top allocation sites (leaf frame) */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.alloc_samples && g_sjprof.num_alloc_samples > 0 && g_sjprof.num_strings > 0) {
    uint32_t ns = g_sjprof.num_strings + 1;
    uint64_t *ab = (uint64_t *)calloc(ns, sizeof(uint64_t));
    uint64_t *ac = (uint64_t *)calloc(ns, sizeof(uint64_t));
    if (ab && ac) {
      for (i = 0; i < g_sjprof.num_alloc_samples; i++) {
        const SJProfAllocSample *as = &g_sjprof.alloc_samples[i];
        if (as->depth == 0 || !g_sjprof.alloc_frames) continue;
        uint32_t leaf = g_sjprof.alloc_frames[as->frame_off + as->depth - 1];
        if (leaf < ns) {
          ab[leaf] += as->bytes;
          ac[leaf] += 1;
        }
      }
      uint32_t nf = 0;
      for (i = 1; i < ns; i++) if (ab[i] > 0) nf++;
      SJFuncHit *ah = nf ? (SJFuncHit *)malloc((size_t)nf * sizeof(SJFuncHit)) : NULL;
      if (ah) {
        uint32_t idx = 0;
        for (i = 1; i < ns; i++) {
          if (ab[i] > 0) {
            ah[idx].name_id = i;
            ah[idx].self_w = ab[i];
            ah[idx].total_w = ac[i];
            idx++;
          }
        }
        qsort(ah, nf, sizeof(SJFuncHit), cmp_fhit_self);
        uint32_t lim = (nf < (uint32_t)top_n) ? nf : (uint32_t)top_n;
        double tb = g_sjprof.alloc_total_bytes ? (double)g_sjprof.alloc_total_bytes : 1.0;
        for (i = 0; i < lim; i++) {
          lua_createtable(L, 0, 5);
          lua_pushstring(L, sj_str_get(ah[i].name_id)); lua_setfield(L, -2, "name");
          lua_pushnumber(L, (double)ah[i].self_w); lua_setfield(L, -2, "bytes");
          lua_pushnumber(L, (double)ah[i].self_w / 1024.0); lua_setfield(L, -2, "kb");
          lua_pushnumber(L, (double)ah[i].self_w * 100.0 / tb); lua_setfield(L, -2, "pct");
          lua_pushnumber(L, (double)ah[i].total_w); lua_setfield(L, -2, "samples");
          lua_rawseti(L, -2, (int)(i + 1));
        }
        free(ah);
      }
    }
    free(ab);
    free(ac);
  }
  lua_setfield(L, -2, "top_sites");
  lua_setfield(L, -2, "alloc");

  /* Async VM state ticks */
  lua_createtable(L, 0, 7);
  uint64_t tot_ticks = 0;
  for (i = 0; i < 6; i++) tot_ticks += g_sjprof.async_vm_ticks[i];
  lua_pushnumber(L, (double)tot_ticks); lua_setfield(L, -2, "total_ticks");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[0]); lua_setfield(L, -2, "jit_native");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[1]); lua_setfield(L, -2, "interp");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[2]); lua_setfield(L, -2, "c_from_lua");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[3]); lua_setfield(L, -2, "gc");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[4]); lua_setfield(L, -2, "jit_compile");
  lua_pushnumber(L, (double)g_sjprof.async_vm_ticks[5]); lua_setfield(L, -2, "cpp_outside_lua");
  lua_setfield(L, -2, "vm_states");

  /* Top Zones (merged across threads, sorted by self_wall_ns) */
  lua_createtable(L, top_n, 0);
  {
    uint32_t cap = 256, nz = 0;
    SJZoneAgg *arr = (SJZoneAgg *)malloc((size_t)cap * sizeof(SJZoneAgg));
    if (arr) {
      for (i = 0; i < nthreads; i++) {
        SJProfThread *th = g_sjprof.threads[i];
        if (!th || !th->zstats) continue;
        for (k = 0; k < SJ_PROF_ZSTAT_SLOTS; k++) {
          SJProfZoneStat *zs = &th->zstats[k];
          if (zs->name_id == 0) continue;
          uint32_t j, found = 0;
          for (j = 0; j < nz; j++) {
            if (arr[j].name_id == zs->name_id) {
              arr[j].count += zs->count;
              arr[j].total_wall_ns += zs->total_wall_ns;
              arr[j].self_wall_ns += zs->self_wall_ns;
              arr[j].total_cpu_ns += zs->total_cpu_ns;
              arr[j].self_cpu_ns += zs->self_cpu_ns;
              if (zs->max_wall_ns > arr[j].max_wall_ns) arr[j].max_wall_ns = zs->max_wall_ns;
              found = 1;
              break;
            }
          }
          if (!found) {
            if (nz >= cap) {
              cap *= 2;
              SJZoneAgg *na = (SJZoneAgg *)realloc(arr, (size_t)cap * sizeof(SJZoneAgg));
              if (!na) break;
              arr = na;
            }
            arr[nz].name_id = zs->name_id;
            arr[nz].cat = zs->cat;
            arr[nz].count = zs->count;
            arr[nz].total_wall_ns = zs->total_wall_ns;
            arr[nz].self_wall_ns = zs->self_wall_ns;
            arr[nz].total_cpu_ns = zs->total_cpu_ns;
            arr[nz].self_cpu_ns = zs->self_cpu_ns;
            arr[nz].max_wall_ns = zs->max_wall_ns;
            nz++;
          }
        }
      }
      qsort(arr, nz, sizeof(SJZoneAgg), cmp_zagg_self);
      uint32_t lim = (nz < (uint32_t)top_n) ? nz : (uint32_t)top_n;
      for (i = 0; i < lim; i++) {
        lua_createtable(L, 0, 8);
        lua_pushstring(L, sj_str_get(arr[i].name_id)); lua_setfield(L, -2, "name");
        lua_pushstring(L, sj_cat_name(arr[i].cat)); lua_setfield(L, -2, "cat");
        lua_pushnumber(L, (double)arr[i].count); lua_setfield(L, -2, "calls");
        lua_pushnumber(L, (double)arr[i].total_wall_ns / 1e6); lua_setfield(L, -2, "total_ms");
        lua_pushnumber(L, (double)arr[i].self_wall_ns / 1e6); lua_setfield(L, -2, "self_ms");
        if (!sj_prof_cpu_is_coarse()) {
          lua_pushnumber(L, (double)arr[i].total_cpu_ns / 1e6); lua_setfield(L, -2, "cpu_ms");
          lua_pushnumber(L, (double)arr[i].self_cpu_ns / 1e6); lua_setfield(L, -2, "self_cpu_ms");
        }
        lua_pushnumber(L, (double)arr[i].max_wall_ns / 1e6); lua_setfield(L, -2, "max_ms");
        lua_rawseti(L, -2, (int)(i + 1));
      }
      free(arr);
    }
  }
  lua_setfield(L, -2, "top_zones");

  /* Top Sampled Lua Functions */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.samples && g_sjprof.num_samples > 0 && g_sjprof.num_strings > 0) {
    uint32_t ns = g_sjprof.num_strings + 1;
    uint64_t *self_w = (uint64_t *)calloc(ns, sizeof(uint64_t));
    uint64_t *tot_w  = (uint64_t *)calloc(ns, sizeof(uint64_t));
    if (self_w && tot_w) {
      for (i = 0; i < g_sjprof.num_samples; i++) {
        const SJProfSample *sp = &g_sjprof.samples[i];
        if (sp->depth == 0) continue;
        uint32_t leaf = g_sjprof.sample_frames[sp->frame_off + sp->depth - 1];
        if (leaf < ns) self_w[leaf] += sp->weight;
        uint32_t d;
        for (d = 0; d < sp->depth; d++) {
          uint32_t fid = g_sjprof.sample_frames[sp->frame_off + d];
          /* Avoid double-counting recursive frames in same sample */
          uint32_t prev, dup = 0;
          for (prev = 0; prev < d; prev++) {
            if (g_sjprof.sample_frames[sp->frame_off + prev] == fid) { dup = 1; break; }
          }
          if (!dup && fid < ns) tot_w[fid] += sp->weight;
        }
      }
      uint32_t nf = 0;
      for (i = 1; i < ns; i++) if (self_w[i] > 0 || tot_w[i] > 0) nf++;
      SJFuncHit *fh = nf ? (SJFuncHit *)malloc((size_t)nf * sizeof(SJFuncHit)) : NULL;
      if (fh) {
        uint32_t idx = 0;
        for (i = 1; i < ns; i++) {
          if (self_w[i] > 0 || tot_w[i] > 0) {
            fh[idx].name_id = i;
            fh[idx].self_w = self_w[i];
            fh[idx].total_w = tot_w[i];
            idx++;
          }
        }
        qsort(fh, nf, sizeof(SJFuncHit), cmp_fhit_self);
        uint32_t lim = (nf < (uint32_t)top_n) ? nf : (uint32_t)top_n;
        double tw = g_sjprof.total_sample_weight ? (double)g_sjprof.total_sample_weight : 1.0;
        for (i = 0; i < lim; i++) {
          lua_createtable(L, 0, 5);
          lua_pushstring(L, sj_str_get(fh[i].name_id)); lua_setfield(L, -2, "name");
          lua_pushnumber(L, (double)fh[i].self_w); lua_setfield(L, -2, "self_samples");
          lua_pushnumber(L, (double)fh[i].self_w * 100.0 / tw); lua_setfield(L, -2, "self_pct");
          lua_pushnumber(L, (double)fh[i].total_w); lua_setfield(L, -2, "total_samples");
          lua_pushnumber(L, (double)fh[i].total_w * 100.0 / tw); lua_setfield(L, -2, "total_pct");
          lua_rawseti(L, -2, (int)(i + 1));
        }
        free(fh);
      }
    }
    free(self_w);
    free(tot_w);
  }
  lua_setfield(L, -2, "top_lua");

  /* Top JIT Aborts */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.aborts) {
    uint32_t na = 0;
    for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++)
      if (g_sjprof.aborts[i].count > 0) na++;
    SJProfAbortEntry *arr = na ? (SJProfAbortEntry *)malloc((size_t)na * sizeof(SJProfAbortEntry)) : NULL;
    if (arr) {
      uint32_t idx = 0;
      for (i = 0; i < SJ_PROF_ABORT_SLOTS; i++)
        if (g_sjprof.aborts[i].count > 0) arr[idx++] = g_sjprof.aborts[i];
      qsort(arr, na, sizeof(SJProfAbortEntry), cmp_abort_cnt);
      uint32_t lim = (na < (uint32_t)top_n) ? na : (uint32_t)top_n;
      for (i = 0; i < lim; i++) {
        lua_createtable(L, 0, 8);
        lua_pushstring(L, sj_str_get(arr[i].loc_str_id)); lua_setfield(L, -2, "loc");
        lua_pushstring(L, sj_str_get(arr[i].reason_str_id)); lua_setfield(L, -2, "reason");
        lua_pushnumber(L, (double)arr[i].count); lua_setfield(L, -2, "count");
        lua_pushnumber(L, (double)arr[i].wasted_wall_ns / 1e6); lua_setfield(L, -2, "wasted_ms");
        lua_pushnumber(L, (double)arr[i].wasted_work_ns / 1e6); lua_setfield(L, -2, "wasted_work_ms");
        lua_pushnumber(L, (double)arr[i].wasted_ir); lua_setfield(L, -2, "wasted_ir");
        lua_pushnumber(L, (double)arr[i].wasted_snap); lua_setfield(L, -2, "wasted_snap");
        lua_pushnumber(L, (double)arr[i].retries); lua_setfield(L, -2, "retries");
        lua_rawseti(L, -2, (int)(i + 1));
      }
      free(arr);
    }
  }
  lua_setfield(L, -2, "top_aborts");

  /* Top Trace Exits */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.texits) {
    uint32_t nt = 0;
    for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++)
      if (g_sjprof.texits[i].count > 0 || g_sjprof.texits[i].abort_count > 0) nt++;
    SJProfTExitEntry *arr = nt ? (SJProfTExitEntry *)malloc((size_t)nt * sizeof(SJProfTExitEntry)) : NULL;
    if (arr) {
      uint32_t idx = 0;
      for (i = 0; i < SJ_PROF_TEXIT_SLOTS; i++)
        if (g_sjprof.texits[i].count > 0 || g_sjprof.texits[i].abort_count > 0) arr[idx++] = g_sjprof.texits[i];
      qsort(arr, nt, sizeof(SJProfTExitEntry), cmp_texit_cnt);
      uint32_t lim = (nt < (uint32_t)top_n) ? nt : (uint32_t)top_n;
      for (i = 0; i < lim; i++) {
        uint8_t st = (arr[i].exit_state < SJ_PROF_EXIT__MAX) ? arr[i].exit_state : 0;
        lua_createtable(L, 0, 12);
        lua_pushnumber(L, (double)arr[i].traceno); lua_setfield(L, -2, "trace");
        lua_pushnumber(L, (double)arr[i].exitno); lua_setfield(L, -2, "exitno");
        lua_pushstring(L, sj_str_get(arr[i].snap_loc_str_id)); lua_setfield(L, -2, "loc");
        lua_pushnumber(L, (double)arr[i].count); lua_setfield(L, -2, "count");
        lua_pushstring(L, sj_exit_state_names[st]); lua_setfield(L, -2, "state");
        lua_pushnumber(L, (double)arr[i].pic_kind); lua_setfield(L, -2, "pic_kind");
        lua_pushboolean(L, arr[i].pic_has_stub != 0); lua_setfield(L, -2, "pic_has_stub");
        lua_pushnumber(L, (double)arr[i].pic_count); lua_setfield(L, -2, "pic_count");
        lua_pushnumber(L, (double)arr[i].distinct_keys); lua_setfield(L, -2, "distinct_keys");
        lua_pushboolean(L, arr[i].key_overflow != 0); lua_setfield(L, -2, "key_overflow");
        lua_pushnumber(L, (double)arr[i].abort_count); lua_setfield(L, -2, "abort_count");
        if (arr[i].last_abort_reason_id) {
          lua_pushstring(L, sj_str_get(arr[i].last_abort_reason_id));
          lua_setfield(L, -2, "last_abort");
        }
        lua_rawseti(L, -2, (int)(i + 1));
      }
      free(arr);
    }
  }
  lua_setfield(L, -2, "top_texits");

  /* Eviction Diagnostic Log (up to top_n entries) */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.evict_diags && g_sjprof.num_evict_diags > 0) {
    uint32_t lim = (g_sjprof.num_evict_diags < (uint32_t)top_n)
                     ? g_sjprof.num_evict_diags : (uint32_t)top_n;
    for (i = 0; i < lim; i++) {
      const SJProfEvictRecord *er = &g_sjprof.evict_diags[i];
      const char *fs = (er->fail_stage <= SJ_PROF_EVICT_RECLAIM_ONLY)
                         ? sj_evict_stage_names[er->fail_stage] : "unknown";
      lua_createtable(L, 0, 16);
      lua_pushboolean(L, er->need_mcode != 0); lua_setfield(L, -2, "need_mcode");
      lua_pushboolean(L, er->succeeded != 0); lua_setfield(L, -2, "succeeded");
      lua_pushstring(L, fs); lua_setfield(L, -2, "fail_stage");
      lua_pushnumber(L, (double)er->dur_ns / 1e6); lua_setfield(L, -2, "dur_ms");
      lua_pushnumber(L, (double)er->live_traces); lua_setfield(L, -2, "live_traces");
      lua_pushnumber(L, (double)er->evicted_traces); lua_setfield(L, -2, "evicted_traces");
      lua_pushnumber(L, (double)er->total_slabs); lua_setfield(L, -2, "total_slabs");
      lua_pushnumber(L, (double)er->reclaimable_slabs); lua_setfield(L, -2, "reclaimable_slabs");
      lua_pushnumber(L, (double)er->picked_slabs); lua_setfield(L, -2, "picked_slabs");
      lua_pushnumber(L, (double)er->reclaimed_slabs); lua_setfield(L, -2, "reclaimed_slabs");
      lua_pushnumber(L, (double)er->blk_exitstub); lua_setfield(L, -2, "blk_exitstub");
      lua_pushnumber(L, (double)er->blk_pinned); lua_setfield(L, -2, "blk_pinned");
      lua_pushnumber(L, (double)er->blk_pic_stub); lua_setfield(L, -2, "blk_pic_stub");
      lua_pushnumber(L, (double)er->blk_cross_link); lua_setfield(L, -2, "blk_cross_link");
      lua_pushnumber(L, (double)er->mcode_before / 1024.0); lua_setfield(L, -2, "mcode_before_kb");
      lua_pushnumber(L, (double)er->mcode_after / 1024.0); lua_setfield(L, -2, "mcode_after_kb");
      lua_rawseti(L, -2, (int)(i + 1));
    }
  }
  lua_setfield(L, -2, "evict_log");

  /* Flush Diagnostic Log (up to top_n entries) */
  lua_createtable(L, top_n, 0);
  if (g_sjprof.flush_diags && g_sjprof.num_flush_diags > 0) {
    uint32_t lim = (g_sjprof.num_flush_diags < (uint32_t)top_n)
                     ? g_sjprof.num_flush_diags : (uint32_t)top_n;
    for (i = 0; i < lim; i++) {
      const SJProfFlushRecord *fr = &g_sjprof.flush_diags[i];
      const char *rn = (fr->reason < SJ_PROF_FLUSH__MAX)
                         ? sj_flush_reason_names[fr->reason] : "unknown";
      lua_createtable(L, 0, 6);
      lua_pushstring(L, rn); lua_setfield(L, -2, "reason");
      lua_pushnumber(L, (double)fr->prev_traces); lua_setfield(L, -2, "prev_traces");
      lua_pushnumber(L, (double)fr->mcode_bytes / 1024.0); lua_setfield(L, -2, "mcode_kb");
      lua_pushnumber(L, (double)fr->total_slabs); lua_setfield(L, -2, "total_slabs");
      lua_pushnumber(L, (double)fr->slabs_exitstub); lua_setfield(L, -2, "slabs_exitstub");
      lua_pushnumber(L, (double)fr->slabs_pic_stub); lua_setfield(L, -2, "slabs_pic_stub");
      lua_rawseti(L, -2, (int)(i + 1));
    }
  }
  lua_setfield(L, -2, "flush_log");
}

/* ---- Lua Module API: starvejit.profiler.* ------------------------------- */

static int l_prof_start(lua_State *L)
{
  if (g_sjprof.observing_network) return luaL_error(L, "profiler observer is active");
  uint32_t sample_us = SJ_PROF_DEFAULT_SAMPLE_US;
  uint8_t sample_mode = 'z';
  uint32_t max_events = SJ_PROF_DEFAULT_MAX_EVENTS;
  uint64_t min_zone_ns = 0;
  uint8_t ring = 0, zones = 1, vm = 1, frames = 1;
  uint32_t alloc_bytes = SJ_PROF_DEFAULT_ALLOC_BYTES;
  int alloc_bytes_explicit = 0;
  int observer = LUA_NOREF;
  char label_buf[64];
  char fz_buf[64];
  const char *label = NULL;
  const char *frame_zone = NULL;
  label_buf[0] = '\0';
  fz_buf[0] = '\0';

  if (lua_istable(L, 1)) {
    lua_getfield(L, 1, "sample_us");
    if (lua_isnumber(L, -1)) {
      double v = lua_tonumber(L, -1);
      if (isfinite(v)) {
        if (v <= 0.0) {
          sample_us = 0u;
        } else if (v < (double)SJ_PROF_MIN_SAMPLE_US) {
          sample_us = SJ_PROF_MIN_SAMPLE_US;
        } else if (v > (double)SJ_PROF_MAX_SAMPLE_US) {
          sample_us = SJ_PROF_MAX_SAMPLE_US;
        } else {
          sample_us = (uint32_t)v;
        }
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "mode");
    if (lua_isstring(L, -1)) {
      const char *m = lua_tostring(L, -1);
      if (m && (m[0] == 'z' || m[0] == 'f' || m[0] == 'l'))
        sample_mode = (uint8_t)m[0];
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "max_events");
    if (lua_isnumber(L, -1)) {
      double v = lua_tonumber(L, -1);
      if (isfinite(v) && v >= 16.0) {
        max_events = (v > (double)SJ_PROF_MAX_EVENTS_LIMIT)
                       ? SJ_PROF_MAX_EVENTS_LIMIT : (uint32_t)v;
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "min_zone_ns");
    if (lua_isnumber(L, -1)) {
      double v = lua_tonumber(L, -1);
      if (isfinite(v) && v > 0.0)
        min_zone_ns = (v > 1e18) ? 1000000000000000000ULL : (uint64_t)v;
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "ring");
    if (!lua_isnil(L, -1)) ring = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "zones");
    if (!lua_isnil(L, -1)) zones = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "vm");
    if (!lua_isnil(L, -1)) vm = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "frames");
    if (!lua_isnil(L, -1)) frames = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "alloc_bytes");
    if (lua_isboolean(L, -1)) {
      alloc_bytes_explicit = 1;
      alloc_bytes = lua_toboolean(L, -1) ? SJ_PROF_DEFAULT_ALLOC_BYTES : 0u;
    } else if (lua_isnumber(L, -1)) {
      double v = lua_tonumber(L, -1);
      if (isfinite(v)) {
        alloc_bytes_explicit = 1;
        if (v <= 0.0)
          alloc_bytes = 0u;
        else if (v < (double)SJ_PROF_MIN_ALLOC_BYTES)
          alloc_bytes = SJ_PROF_MIN_ALLOC_BYTES;
        else if (v > (double)SJ_PROF_MAX_ALLOC_BYTES)
          alloc_bytes = SJ_PROF_MAX_ALLOC_BYTES;
        else
          alloc_bytes = (uint32_t)v;
      }
    }
    lua_pop(L, 1);

    /* Copy string options BEFORE lua_pop so __index/GC cannot collect them! */
    lua_getfield(L, 1, "label");
    if (lua_isstring(L, -1)) {
      const char *s = lua_tostring(L, -1);
      if (s) {
        snprintf(label_buf, sizeof(label_buf), "%s", s);
        label = label_buf;
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "frame_zone");
    if (lua_isstring(L, -1)) {
      const char *s = lua_tostring(L, -1);
      if (s) {
        snprintf(fz_buf, sizeof(fz_buf), "%s", s);
        frame_zone = fz_buf;
      }
    }
    lua_pop(L, 1);
  }

  if (lua_istable(L, 1)) {
    lua_getfield(L, 1, "network_observer");
    if (lua_isfunction(L, -1))
      observer = luaL_ref(L, LUA_REGISTRYINDEX);
    else
      lua_pop(L, 1);
  }
  if (!alloc_bytes_explicit && !vm)
    alloc_bytes = 0u;

  sj_start_internal(L, sample_us, sample_mode, max_events, min_zone_ns,
                    ring, zones, vm, frames, alloc_bytes, label, frame_zone);
  if (observer > 0) {
    SJProfThread *th = sj_prof_get_thread();
    g_sjprof.network_observer = observer;
    if (th) g_sjprof.network_zone_id = sj_str_intern_cstr(th, "cNetworkManager::Update");
  }
  lua_pushboolean(L, 1);
  return 1;
}

static int l_prof_stop(lua_State *L)
{
  if (g_sjprof.observing_network) return luaL_error(L, "profiler observer is active");
  const char *out_path = luaL_optstring(L, 1, NULL);
  sj_stop_internal(L);

  if (out_path && out_path[0]) {
    char errbuf[256];
    if (!sj_dump_auto(out_path, g_sjprof.stop_wall_ns, g_sjprof.stop_cpu_ns,
                      g_sjprof.gc_end_bytes, errbuf, sizeof(errbuf))) {
      lua_pushnil(L);
      lua_pushstring(L, errbuf);
      return 2;
    }
  }
  sj_push_summary_table(L, 15, 0, g_sjprof.stop_wall_ns, g_sjprof.stop_cpu_ns,
                        g_sjprof.gc_end_bytes);
  lua_pushinteger(L, g_sjprof.observer_errors);
  lua_setfield(L, -2, "observer_errors");
  if (g_sjprof.budget_intervals) {
    lua_createtable(L, 0, 5);
    lua_pushnumber(L, (double)g_sjprof.budget_intervals);
    lua_setfield(L, -2, "intervals");
    lua_pushnumber(L, (double)g_sjprof.budget_overruns);
    lua_setfield(L, -2, "overruns");
    lua_pushnumber(L, (double)g_sjprof.budget_limit_ns);
    lua_setfield(L, -2, "limit_ns");
    lua_pushnumber(L, (double)g_sjprof.budget_max_ns);
    lua_setfield(L, -2, "max_ns");
    lua_pushnumber(L, (double)g_sjprof.budget_total_ns);
    lua_setfield(L, -2, "total_ns");
    lua_setfield(L, -2, "compile_budget");
  }
  return 1;
}

static int l_prof_dump(lua_State *L)
{
  if (g_sjprof.observing_network) return luaL_error(L, "profiler observer is active");
  const char *out_path = luaL_checkstring(L, 1);
  char errbuf[256];
  int was_active = 0;
  uint64_t wall_end = 0, cpu_end = 0, gc_end = 0;
  sj_pause_for_snapshot(&was_active, &wall_end, &cpu_end, &gc_end);
  int ok = sj_dump_auto(out_path, wall_end, cpu_end, gc_end, errbuf, sizeof(errbuf));
  sj_resume_after_snapshot(was_active);
  if (!ok) {
    lua_pushnil(L);
    lua_pushstring(L, errbuf);
    return 2;
  }
  lua_pushboolean(L, 1);
  return 1;
}

static int l_prof_status(lua_State *L)
{
  int active = (sj_load_acq(&g_sjprof.active) != 0);
  uint64_t wall_end = active ? sj_wall_ns() : g_sjprof.stop_wall_ns;
  double elapsed_ms = (g_sjprof.start_wall_ns && wall_end >= g_sjprof.start_wall_ns)
                        ? (double)(wall_end - g_sjprof.start_wall_ns) / 1e6 : 0.0;
  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint64_t events = 0, dropped = 0;
  uint32_t i;
  for (i = 0; i < nthreads; i++) {
    if (g_sjprof.threads[i]) {
      events += g_sjprof.threads[i]->ev_count;
      dropped += g_sjprof.threads[i]->ev_dropped;
    }
  }
  global_State *g = G(L);
  lua_createtable(L, 0, 16);
  lua_pushboolean(L, active); lua_setfield(L, -2, "active");
  lua_pushboolean(L, g_sjprof.has_data != 0); lua_setfield(L, -2, "has_data");
  lua_pushnumber(L, elapsed_ms); lua_setfield(L, -2, "elapsed_ms");
  lua_pushnumber(L, (double)events); lua_setfield(L, -2, "events");
  lua_pushnumber(L, (double)dropped); lua_setfield(L, -2, "dropped");
  lua_pushnumber(L, (double)g_sjprof.num_samples); lua_setfield(L, -2, "samples");
  lua_pushnumber(L, (double)g_sjprof.num_alloc_samples); lua_setfield(L, -2, "alloc_samples");
  lua_pushnumber(L, (double)g_sjprof.opt_alloc_bytes); lua_setfield(L, -2, "alloc_bytes");
  lua_pushnumber(L, (double)g_sjprof.num_frames); lua_setfield(L, -2, "frames");
  lua_pushnumber(L, (double)nthreads); lua_setfield(L, -2, "threads");
  lua_pushnumber(L, (double)g_sjprof.opt_sample_us); lua_setfield(L, -2, "sample_us");
  {
    char mbuf[2] = { g_sjprof.opt_sample_mode ? (char)g_sjprof.opt_sample_mode : 'z', '\0' };
    lua_pushstring(L, mbuf); lua_setfield(L, -2, "mode");
  }
  lua_pushnumber(L, (double)g->gc.total / 1024.0); lua_setfield(L, -2, "heap_kb");
#if LJ_HASJIT
  lua_pushnumber(L, (double)G2J(g)->szallmcarea / 1024.0); lua_setfield(L, -2, "mcode_kb");
#else
  lua_pushnumber(L, 0); lua_setfield(L, -2, "mcode_kb");
#endif
  lua_pushnumber(L, (double)g_sjprof.jit_active_traces); lua_setfield(L, -2, "traces");
  return 1;
}

static int sj_opt_top_n(lua_State *L, int idx, int def_val)
{
  if (lua_isnoneornil(L, idx)) return def_val;
  double v = luaL_checknumber(L, idx);
  if (!isfinite(v) || v < 1.0) return def_val;
  if (v > 100.0) return 100;
  return (int)v;
}

static int l_prof_summary(lua_State *L)
{
  int top_n = sj_opt_top_n(L, 1, 15);
  int was_active = 0;
  uint64_t wall_end = 0, cpu_end = 0, gc_end = 0;
  sj_pause_for_snapshot(&was_active, &wall_end, &cpu_end, &gc_end);
  sj_push_summary_table(L, top_n, was_active, wall_end, cpu_end, gc_end);
  sj_resume_after_snapshot(was_active);
  return 1;
}

static int l_prof_format_summary(lua_State *L)
{
  int top_n = lua_istable(L, 1) ? sj_opt_top_n(L, 2, 10)
                                : sj_opt_top_n(L, 1, 10);
  int was_active = 0;
  uint64_t wall_end = 0, cpu_end = 0, gc_end = 0;
  sj_pause_for_snapshot(&was_active, &wall_end, &cpu_end, &gc_end);
  luaL_Buffer b;
  char line[256];
  double dur_ms = (g_sjprof.start_wall_ns && wall_end >= g_sjprof.start_wall_ns)
                    ? (double)(wall_end - g_sjprof.start_wall_ns) / 1e6 : 0.0;
  double cpu_ms = (g_sjprof.start_wall_ns && cpu_end >= g_sjprof.start_cpu_ns)
                    ? (double)(cpu_end - g_sjprof.start_cpu_ns) / 1e6 : 0.0;
  uint64_t peak_bytes = g_sjprof.gc_peak_bytes;
  if (gc_end > peak_bytes) peak_bytes = gc_end;

  luaL_buffinit(L, &b);
  snprintf(line, sizeof(line),
           "[StarveJIT Profiler] %s (%s) wall=%.1fms cpu=%.1fms (%.1f%%) frames=%u samples=%u\n",
           g_sjprof.proc_name, g_sjprof.label[0] ? g_sjprof.label : "default",
           dur_ms, cpu_ms, dur_ms > 0.0 ? cpu_ms * 100.0 / dur_ms : 0.0,
           g_sjprof.num_frames, g_sjprof.num_samples);
  luaL_addstring(&b, line);
  snprintf(line, sizeof(line),
           "  GC: total=%.2fms minor=%llu(%.2fms,max=%.2fms) atomic=%llu(%.2fms) full=%llu(%.2fms) heap=%.0f->%.0fKB(peak %.0fKB)\n",
           (double)g_sjprof.gc_total_wall_ns / 1e6,
           (unsigned long long)g_sjprof.gc_minor_count, (double)g_sjprof.gc_minor_wall_ns / 1e6,
           (double)g_sjprof.gc_minor_max_ns / 1e6,
           (unsigned long long)g_sjprof.gc_atomic_count, (double)g_sjprof.gc_atomic_wall_ns / 1e6,
           (unsigned long long)g_sjprof.gc_full_count, (double)g_sjprof.gc_full_wall_ns / 1e6,
           (double)g_sjprof.gc_start_bytes / 1024.0, (double)gc_end / 1024.0,
           (double)peak_bytes / 1024.0);
  luaL_addstring(&b, line);
  if (g_sjprof.gc_minor_count > 0) {
    snprintf(line, sizeof(line),
             "    Minor GC internals: nursery_scan=%llu remset_scan=%llu(%.1fKB) promoted=%.1fKB(%llu) freed=%.1fKB(%llu)\n",
             (unsigned long long)g_sjprof.gc_minor_nursery_scanned,
             (unsigned long long)g_sjprof.gc_minor_remset_scanned,
             (double)g_sjprof.gc_minor_remset_bytes / 1024.0,
             (double)g_sjprof.gc_minor_promoted_bytes / 1024.0,
             (unsigned long long)g_sjprof.gc_minor_promoted_objs,
             (double)g_sjprof.gc_minor_freed_bytes / 1024.0,
             (unsigned long long)g_sjprof.gc_minor_freed_objs);
    luaL_addstring(&b, line);
  }
  snprintf(line, sizeof(line),
           "  JIT: compiles=%u(side=%u,%.2fms,max=%.2fms) aborts=%u flushes=%u evicts=%u(fail=%llu) exits=%llu active=%u\n",
           g_sjprof.jit_compiles, g_sjprof.jit_side_traces,
           (double)g_sjprof.jit_compile_wall_ns / 1e6, (double)g_sjprof.jit_compile_max_ns / 1e6,
           g_sjprof.jit_aborts, g_sjprof.jit_flushes, g_sjprof.jit_evicts,
           (unsigned long long)g_sjprof.jit_evict_failures,
           (unsigned long long)g_sjprof.jit_total_exits, g_sjprof.jit_active_traces);
  luaL_addstring(&b, line);
  if (g_sjprof.jit_rec_ok_count > 0 || g_sjprof.jit_rec_abort_count > 0 ||
      g_sjprof.jit_pic_armed > 0 || g_sjprof.jit_pic_full_exits > 0) {
    snprintf(line, sizeof(line),
             "    JIT Rec: ok=%llu(%.2fms,work=%.2fms) abort=%llu(%.2fms,work=%.2fms,ir=%llu,snap=%llu,retry=%llu) PIC(arm=%llu,prom=%llu,full=%llu,miss=%llu)\n",
             (unsigned long long)g_sjprof.jit_rec_ok_count,
             (double)g_sjprof.jit_rec_ok_wall_ns / 1e6,
             (double)g_sjprof.jit_rec_ok_work_ns / 1e6,
             (unsigned long long)g_sjprof.jit_rec_abort_count,
             (double)g_sjprof.jit_rec_abort_wall_ns / 1e6,
             (double)g_sjprof.jit_rec_abort_work_ns / 1e6,
             (unsigned long long)g_sjprof.jit_rec_abort_ir,
             (unsigned long long)g_sjprof.jit_rec_abort_snap,
             (unsigned long long)g_sjprof.jit_rec_retries,
             (unsigned long long)g_sjprof.jit_pic_armed,
             (unsigned long long)g_sjprof.jit_pic_promoted,
             (unsigned long long)g_sjprof.jit_pic_full_exits,
             (unsigned long long)g_sjprof.jit_pic_miss_exits);
    luaL_addstring(&b, line);
  }
  if (g_sjprof.alloc_total_bytes > 0) {
    snprintf(line, sizeof(line),
             "  Alloc: %.1fKB sampled (%llu samples @ %uB/sample)\n",
             (double)g_sjprof.alloc_total_bytes / 1024.0,
             (unsigned long long)g_sjprof.alloc_total_samples,
             g_sjprof.opt_alloc_bytes);
    luaL_addstring(&b, line);
  }

  /* Append top zones from main/all threads */
  uint32_t nthreads = __atomic_load_n(&g_sjprof.num_threads, __ATOMIC_ACQUIRE);
  uint32_t cap = 256, nz = 0, i, k;
  SJZoneAgg *arr = (SJZoneAgg *)malloc((size_t)cap * sizeof(SJZoneAgg));
  if (arr) {
    for (i = 0; i < nthreads; i++) {
      SJProfThread *th = g_sjprof.threads[i];
      if (!th || !th->zstats) continue;
      for (k = 0; k < SJ_PROF_ZSTAT_SLOTS; k++) {
        SJProfZoneStat *zs = &th->zstats[k];
        if (zs->name_id == 0) continue;
        uint32_t j, found = 0;
        for (j = 0; j < nz; j++) {
          if (arr[j].name_id == zs->name_id) {
            arr[j].count += zs->count;
            arr[j].total_wall_ns += zs->total_wall_ns;
            arr[j].self_wall_ns += zs->self_wall_ns;
            arr[j].total_cpu_ns += zs->total_cpu_ns;
            arr[j].self_cpu_ns += zs->self_cpu_ns;
            if (zs->max_wall_ns > arr[j].max_wall_ns) arr[j].max_wall_ns = zs->max_wall_ns;
            found = 1; break;
          }
        }
        if (!found) {
          if (nz >= cap) {
            cap *= 2;
            SJZoneAgg *na = (SJZoneAgg *)realloc(arr, (size_t)cap * sizeof(SJZoneAgg));
            if (!na) break;
            arr = na;
          }
          arr[nz].name_id = zs->name_id; arr[nz].cat = zs->cat;
          arr[nz].count = zs->count; arr[nz].total_wall_ns = zs->total_wall_ns;
          arr[nz].self_wall_ns = zs->self_wall_ns; arr[nz].total_cpu_ns = zs->total_cpu_ns;
          arr[nz].self_cpu_ns = zs->self_cpu_ns; arr[nz].max_wall_ns = zs->max_wall_ns;
          nz++;
        }
      }
    }
    qsort(arr, nz, sizeof(SJZoneAgg), cmp_zagg_self);
    uint32_t lim = (nz < (uint32_t)top_n) ? nz : (uint32_t)top_n;
    if (lim > 0) luaL_addstring(&b, "  Top Zones (by self wall):\n");
    for (i = 0; i < lim; i++) {
      double tot_w = (double)arr[i].total_wall_ns / 1e6;
      double slf_w = (double)arr[i].self_wall_ns / 1e6;
      if (sj_prof_cpu_is_coarse()) {
        snprintf(line, sizeof(line),
                 "    %-34s self=%7.2fms total=%7.2fms cpu=      n/a calls=%llu max=%.2fms\n",
                 sj_str_get(arr[i].name_id), slf_w, tot_w,
                 (unsigned long long)arr[i].count, (double)arr[i].max_wall_ns / 1e6);
      } else {
        double tot_c = (double)arr[i].total_cpu_ns / 1e6;
        snprintf(line, sizeof(line),
                 "    %-34s self=%7.2fms total=%7.2fms cpu=%7.2fms calls=%llu max=%.2fms\n",
                 sj_str_get(arr[i].name_id), slf_w, tot_w, tot_c,
                 (unsigned long long)arr[i].count, (double)arr[i].max_wall_ns / 1e6);
      }
      luaL_addstring(&b, line);
    }
    free(arr);
  }
  luaL_pushresult(&b);
  sj_resume_after_snapshot(was_active);
  return 1;
}

static int l_prof_push(lua_State *L)
{
  const char *name = luaL_checkstring(L, 1);
  starvejit_profiler_zone_push(name, NULL, 0, SJ_PROF_CAT_USER);
  return 0;
}

static int l_prof_pop(lua_State *L)
{
  UNUSED(L);
  starvejit_profiler_zone_pop();
  return 0;
}

static int l_prof_mark(lua_State *L)
{
  const char *name = luaL_checkstring(L, 1);
  const char *detail = luaL_optstring(L, 2, NULL);
  if (LJ_LIKELY(!sj_load_acq(&g_sjprof.active))) return 0;
  SJProfThread *th = sj_prof_get_thread();
  if (!th) return 0;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    uint64_t now = sj_wall_ns();
    SJProfEvent ev;
    ev.ts_ns = (now >= g_sjprof.start_wall_ns) ? (now - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = 0;
    ev.cpu_ns = 0;
    ev.name_id = sj_str_intern_cstr(th, name);
    ev.arg_id = detail ? sj_str_intern_cstr(th, detail) : 0;
    ev.aux = 0;
    ev.depth = (uint16_t)th->depth;
    ev.kind = SJ_PROF_EV_INSTANT;
    ev.cat = SJ_PROF_CAT_USER;
    sj_thread_emit_event(th, &ev);
  }
  sj_dec_seq(&th->in_hook);
  return 0;
}

static int l_prof_counter(lua_State *L)
{
  const char *name = luaL_checkstring(L, 1);
  float val = (float)luaL_checknumber(L, 2);
  if (LJ_LIKELY(!sj_load_acq(&g_sjprof.active))) return 0;
  SJProfThread *th = sj_prof_get_thread();
  if (!th) return 0;
  sj_inc_seq(&th->in_hook);
  if (sj_load_acq(&g_sjprof.active)) {
    sj_thread_prepare_session(th, g_sjprof.session_gen);
    uint64_t now = sj_wall_ns();
    SJProfEvent ev;
    ev.ts_ns = (now >= g_sjprof.start_wall_ns) ? (now - g_sjprof.start_wall_ns) : 0;
    ev.dur_ns = 0;
    ev.cpu_ns = 0;
    ev.name_id = sj_str_intern_cstr(th, name);
    ev.arg_id = 0;
    memcpy(&ev.aux, &val, sizeof(ev.aux));
    ev.depth = (uint16_t)th->depth;
    ev.kind = SJ_PROF_EV_COUNTER;
    ev.cat = SJ_PROF_CAT_USER;
    sj_thread_emit_event(th, &ev);
  }
  sj_dec_seq(&th->in_hook);
  return 0;
}

static int l_prof_frame(lua_State *L)
{
  UNUSED(L);
  if (LJ_LIKELY(!sj_load_acq(&g_sjprof.active))) return 0;
  uint64_t now_wall = sj_wall_ns();
  uint64_t now_cpu  = sj_prof_thread_cpu_ns();
  uint64_t dw = (now_wall >= g_sjprof.last_manual_frame_wall_ns)
                  ? (now_wall - g_sjprof.last_manual_frame_wall_ns) : 0;
  uint64_t dc = (now_cpu >= g_sjprof.last_manual_frame_cpu_ns)
                  ? (now_cpu - g_sjprof.last_manual_frame_cpu_ns) : 0;
  g_sjprof.last_manual_frame_wall_ns = now_wall;
  g_sjprof.last_manual_frame_cpu_ns  = now_cpu;
  sj_record_frame_snapshot(now_wall, dw, dc);
  return 0;
}

static int l_prof_reset(lua_State *L)
{
  if (g_sjprof.observing_network) return luaL_error(L, "profiler observer is active");
  if (sj_load_acq(&g_sjprof.active))
    sj_stop_internal(L);
  sj_free_session_buffers();
  lua_pushboolean(L, 1);
  return 1;
}

static int l_prof_clock_ns(lua_State *L)
{
  sj_platform_init();
  lua_pushnumber(L, (lua_Number)sj_wall_ns());
  return 1;
}

static int l_prof_cpu_ns(lua_State *L)
{
  sj_platform_init();
  lua_pushnumber(L, (lua_Number)sj_prof_thread_cpu_ns());
  return 1;
}

static const luaL_Reg sj_profiler_funcs[] = {
  { "start",          l_prof_start },
  { "stop",           l_prof_stop },
  { "dump",           l_prof_dump },
  { "status",         l_prof_status },
  { "summary",        l_prof_summary },
  { "format_summary", l_prof_format_summary },
  { "push",           l_prof_push },
  { "pop",            l_prof_pop },
  { "mark",           l_prof_mark },
  { "counter",        l_prof_counter },
  { "frame",          l_prof_frame },
  { "reset",          l_prof_reset },
  { "clock_ns",       l_prof_clock_ns },
  { "cpu_ns",         l_prof_cpu_ns },
  { NULL, NULL }
};

int sj_profiler_open(lua_State *L)
{
  sj_platform_init();
  lua_createtable(L, 0, 14);
  const luaL_Reg *r;
  for (r = sj_profiler_funcs; r->name; r++) {
    lua_pushcfunction(L, r->func);
    lua_setfield(L, -2, r->name);
  }
  return 1;
}
