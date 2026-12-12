/*
** StarveJIT Advanced Profiler (SJProf)
**
** Ultra-low-overhead native C profiler integrated directly into StarveJIT:
**   - Lock-free per-thread zone stacks & event buffers (wall + thread CPU ns)
**   - Native DST C++ cProfiler::Push/Pop & Lua TheSim:ProfilerPush/Pop capture
**   - Zero-Lua-callback, zero-trace-flush C call-stack & VM-state sampler
**   - Async wall-clock VM-state + active C++ zone sampling (catches stalls)
**   - Byte-interval sampled Lua Allocation Profiler (stack, object type, bytes)
**   - Full StarveJIT VM instrumentation:
**       * GC (minor/major/atomic/full + minor GC nursery/remset/promoted/freed)
**       * JIT recording phase & wasted recording time (aborted vs ok, IR/snap,
**         retries, independent JIT:record virtual track)
**       * Side-exit & SJPIC degradation diagnostics (exit state, PIC state,
**         distinct polymorphic keys, linked last abort reason)
**       * MCode slab & eviction/flush failure diagnostics (flush reason, slab
**         counts blocked by exitstubgroup / pinned / sj_pic->stub / cross-links)
**   - Per-frame MSPT & VM counter snapshots
**   - Direct binary (.sjprof v2) and Chrome Trace / Perfetto (.json) writers
*/

#ifndef _SJ_PROFILER_H
#define _SJ_PROFILER_H

#include <stdint.h>
#include <stddef.h>
#include "lj_obj.h"
#if LJ_HASJIT
#include "lj_jit.h"
#endif

/* A build-time switch keeps code capture and its I/O out of timed builds. */
#if defined(STARVEJIT_MCODE_DIAGNOSTICS) && STARVEJIT_MCODE_DIAGNOSTICS && \
    LJ_TARGET_LINUX && LJ_TARGET_X64
#define SJ_PROF_MCODE 1
enum { SJ_CODE_METHOD = 1, SJ_CODE_TRACE, SJ_CODE_STUB };
LJ_FUNC void sj_prof_mcode(uint32_t kind, uint32_t id, const void *code, size_t size,
                          GCproto *pt, const int32_t *offsets, BCPos startpc);
#else
#define SJ_PROF_MCODE 0
#endif

/* Event kinds */
enum {
  SJ_PROF_EV_ZONE    = 1,  /* Complete duration span (wall + thread CPU) */
  SJ_PROF_EV_INSTANT = 2,  /* Point marker (flush, abort, custom mark) */
  SJ_PROF_EV_COUNTER = 3   /* Custom numeric counter sample */
};

/* Event categories */
enum {
  SJ_PROF_CAT_DST_CPP = 0, /* Native DST C++ engine zone */
  SJ_PROF_CAT_DST_LUA = 1, /* DST Lua TheSim:ProfilerPush zone */
  SJ_PROF_CAT_VM_GC   = 2, /* StarveJIT GC pause/step */
  SJ_PROF_CAT_VM_JIT  = 3, /* StarveJIT JIT compile/abort/evict/flush */
  SJ_PROF_CAT_USER    = 4, /* User starvejit.profiler.push/mark/counter */
  SJ_PROF_CAT_FRAME   = 5  /* Frame boundary */
};

/* GC pause kinds */
enum {
  SJ_PROF_GC_MINOR      = 0,
  SJ_PROF_GC_ATOMIC     = 1,
  SJ_PROF_GC_FULL       = 2,
  SJ_PROF_GC_MAJOR_STEP = 3
};

/* Allocation object types */
#ifndef _SJ_ALLOC_TYPES_DEFINED
#define _SJ_ALLOC_TYPES_DEFINED
enum {
  SJ_PROF_ALLOC_OTHER    = 0,
  SJ_PROF_ALLOC_TAB      = 1,  /* GCtab header (+ colocated array) */
  SJ_PROF_ALLOC_TAB_DATA = 2,  /* GCtab separate array / hash nodes / resize */
  SJ_PROF_ALLOC_STR      = 3,  /* GCstr interned string / string table */
  SJ_PROF_ALLOC_FUNC     = 4,  /* GCfunc Lua/C closure */
  SJ_PROF_ALLOC_UPVAL    = 5,  /* GCupval open/closed upvalue */
  SJ_PROF_ALLOC_UDATA    = 6,  /* GCudata userdata */
  SJ_PROF_ALLOC_THREAD   = 7,  /* lua_State / Lua stack growth */
  SJ_PROF_ALLOC_PROTO    = 8,  /* GCproto bytecode prototype */
  SJ_PROF_ALLOC_BUF      = 9,  /* SBuf buffer */
  SJ_PROF_ALLOC_TRACE    = 10, /* GCtrace / JIT buffers */
  SJ_PROF_ALLOC_CDATA    = 11, /* GCcdata (FFI) */
  SJ_PROF_ALLOC__MAX     = 12
};
#endif

/* Side-exit & SJPIC state classifications */
enum {
  SJ_PROF_EXIT_WARMING         = 0,  /* snap->count < hotexit */
  SJ_PROF_EXIT_COMPILING       = 1,  /* hotexit <= snap->count < hotexit+tryside */
  SJ_PROF_EXIT_SNAP_DONE_ABORT = 2,  /* SNAPCOUNT_DONE via side-trace abort / interp stub */
  SJ_PROF_EXIT_SNAP_DONE_TAIL  = 3,  /* Normal trace tail exit (RETURN/root INTERP) */
  SJ_PROF_EXIT_STITCH          = 4,  /* Trace stitch exit / blacklisted stitch */
  SJ_PROF_EXIT_PIC_WARMING     = 5,  /* PIC armed (1st child) / promoting bimorphic->PIC */
  SJ_PROF_EXIT_PIC_MISS        = 6,  /* Active O(1) PIC hub miss (warming new class) */
  SJ_PROF_EXIT_PIC_FULL        = 7,  /* Active O(1) PIC hub full (>= SJPIC_MAX) */
  SJ_PROF_EXIT_PIC_CLOSED      = 8,  /* PIC hub frozen (SNAPCOUNT_DONE while count < SJPIC_MAX) */
  SJ_PROF_EXIT_PIC_DISQUAL     = 9,  /* PIC candidate disqualified (sj_pic_reg == 0xfe/0xff) */
  SJ_PROF_EXIT_GC              = 10, /* GC-triggered exit (atomic/finalize/minorpend) */
  SJ_PROF_EXIT_CCALL_POLY      = 11, /* Stage-B recff_c polymorphic/grow/flush exit */
  SJ_PROF_EXIT_PROFILE         = 12, /* HOOK_PROFILE forced exit */
  SJ_PROF_EXIT_ERROR           = 13, /* Error/unwind exit */
  SJ_PROF_EXIT_MAXSIDE         = 14, /* Root trace hit maxside child limit */
  SJ_PROF_EXIT__MAX            = 15
};

/* JIT flush reasons */
enum {
  SJ_PROF_FLUSH_UNKNOWN     = 0,
  SJ_PROF_FLUSH_MAXTRACE    = 1, /* maxtrace full & eviction failed */
  SJ_PROF_FLUSH_MCODE_FULL  = 2, /* maxmcode full & eviction/reclaim failed */
  SJ_PROF_FLUSH_MCODE_OS    = 3, /* OS jump-range / mmap / VirtualAlloc failure */
  SJ_PROF_FLUSH_USER        = 4, /* jit.flush() / starvejit.flush() */
  SJ_PROF_FLUSH_HOOK        = 5, /* lua_sethook() */
  SJ_PROF_FLUSH_PROFILE     = 6, /* profile mode f/l start/stop */
  SJ_PROF_FLUSH_BASEMT      = 7, /* lua_setmetatable() on base type */
  SJ_PROF_FLUSH_SETUPVAL    = 8, /* lua_setupvalue() on immutable upvalue */
  SJ_PROF_FLUSH_CCALL_DEFER = 9, /* deferred flush from sj_jit_ccall */
  SJ_PROF_FLUSH__MAX        = 10
};

/* PIC lifecycle event kinds */
enum {
  SJ_PROF_PIC_EV_ARM     = 1,
  SJ_PROF_PIC_EV_PROMOTE = 2,
  SJ_PROF_PIC_EV_INSERT  = 3,
  SJ_PROF_PIC_EV_FULL    = 4,
  SJ_PROF_PIC_EV_CLOSE   = 5
};

/* Eviction failure stage codes */
enum {
  SJ_PROF_EVICT_OK           = 0,
  SJ_PROF_EVICT_FAIL_GC_TINY = 1, /* HOOK_GC active or sizetrace <= 2 */
  SJ_PROF_EVICT_FAIL_CCALL   = 2, /* sj_ccall_depth > 0 */
  SJ_PROF_EVICT_FAIL_LIVE    = 3, /* live_count < 2 */
  SJ_PROF_EVICT_FAIL_NROOTS  = 4, /* all roots pinned */
  SJ_PROF_EVICT_FAIL_NAREAS  = 5, /* zero reclaimable slabs (all blocked by exitstub/pinned) */
  SJ_PROF_EVICT_FAIL_NVICTIM = 6, /* evict_close_keep rescued every victim */
  SJ_PROF_EVICT_FAIL_RECLAIM = 7, /* evicted traces, but lj_mcode_reclaim freed 0 slabs */
  SJ_PROF_EVICT_RECLAIM_ONLY = 8  /* lj_mcode_reclaim freed empty slab(s) without evicting */
};

/* Minor GC per-cycle internal counters (populated only when sj_prof_vm_flag != 0). */
typedef struct SJProfMinorGCStats {
  uint64_t nursery_scanned;
  uint64_t remset_scanned;
  uint64_t remset_bytes;
  uint64_t oldweak_scanned;
  uint64_t oldthreads_scanned;
  uint64_t str_dirty_buckets;
  uint64_t promoted_bytes;
  uint64_t promoted_objs;
  uint64_t freed_bytes;
  uint64_t freed_objs;
} SJProfMinorGCStats;

/* Cold-trace eviction & MCode slab diagnostic snapshot (only when sj_prof_vm_flag != 0). */
typedef struct SJProfEvictDiag {
  uint8_t  need_mcode;
  uint8_t  succeeded;
  uint8_t  fail_stage;
  uint8_t  reserved;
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
  uint64_t mcode_before;
  uint64_t mcode_after;
} SJProfEvictDiag;

/* Binary .sjprof header flags */
#define SJ_PROF_FLAG_COARSE_CPU  (1u << 0)  /* Per-zone thread CPU clock is coarse (e.g. Wine/Proton 10ms) */

/* Fast global active flags (checked inline on hot paths: 0 = completely off). */
LJ_DATA volatile uint32_t sj_prof_active_flag;
LJ_DATA volatile uint32_t sj_prof_vm_flag;
LJ_DATA volatile uint32_t sj_prof_alloc_flag;
LJ_DATA global_State *sj_prof_alloc_g;

/* Report a complete trace + method admission interval before host reset. */
LJ_FUNC void sj_prof_budget_interval(global_State *g, uint64_t start_ns,
                                     uint64_t charged_ns, uint64_t limit_ns);

/* Lua module opener (exposed as starvejit.profiler, zero jit.* leakage). */
LJ_FUNC int sj_profiler_open(lua_State *L);

/* Clean shutdown hook called from close_state(L). */
LJ_FUNC void sj_prof_on_state_close(lua_State *L);

/* Async timer-thread tick hook called from lj_profile.c profile_trigger().
   Returns non-zero to arm Lua HOOK_PROFILE sampling, or 0 if outside Lua. */
LJ_FUNC int sj_prof_on_timer_tick(global_State *g, int raw_vmstate);

/* Byte-interval sampled Lua allocation profiler hook. */
LJ_FUNCA void sj_prof_alloc_sample_slow(lua_State *L, size_t bytes, uint8_t obj_type);

static LJ_AINLINE void sj_prof_on_alloc(lua_State *L, size_t bytes, uint8_t obj_type)
{
  if (LJ_UNLIKELY(sj_prof_alloc_flag)) {
    global_State *g = G(L);
    if (LJ_LIKELY(g->sj_prof_alloc_on)) {
      g->sj_prof_alloc_countdown -= (int64_t)bytes;
      if (LJ_UNLIKELY(g->sj_prof_alloc_countdown <= 0))
        sj_prof_alloc_sample_slow(L, bytes, obj_type);
    }
  }
}

/* VM GC hooks (guarded by sj_prof_vm_flag). */
LJ_FUNC uint64_t sj_prof_gc_begin(global_State *g, int kind);
LJ_FUNC void sj_prof_gc_end(global_State *g, int kind,
                            uint64_t t0_wall, uint64_t t0_cpu,
                            size_t bytes_before);
LJ_FUNC void sj_prof_gc_minor_end(global_State *g,
                                  uint64_t t0_wall, uint64_t t0_cpu,
                                  size_t bytes_before,
                                  const SJProfMinorGCStats *mstats);
LJ_FUNC uint64_t sj_prof_thread_cpu_ns(void);
LJ_FUNC uint64_t sj_prof_fast_cpu_ns(void);
LJ_FUNC uint64_t sj_prof_wall_ns(void);

#if LJ_HASJIT
/* VM JIT hooks (guarded by sj_prof_vm_flag). */
LJ_FUNC void sj_prof_trace_record_begin(jit_State *J);
LJ_FUNC void sj_prof_trace_record_setup_end(jit_State *J);
LJ_FUNC void sj_prof_trace_record_step_begin(jit_State *J);
LJ_FUNC void sj_prof_trace_record_step_end(jit_State *J);
LJ_FUNC void sj_prof_trace_compile_begin(jit_State *J);
LJ_FUNC void sj_prof_trace_compile_cancel(jit_State *J);
LJ_FUNC void sj_prof_trace_retry(jit_State *J, TraceError e);
LJ_FUNC void sj_prof_trace_stop(jit_State *J, GCtrace *T);
LJ_FUNC void sj_prof_trace_abort(jit_State *J, TraceError e);
LJ_FUNC void sj_prof_set_flush_reason(jit_State *J, uint8_t reason);
LJ_FUNC void sj_prof_set_flush_reason_default(jit_State *J, uint8_t reason);
LJ_FUNC void sj_prof_trace_flush_begin(jit_State *J);
LJ_FUNC void sj_prof_trace_evict_diag(jit_State *J, const SJProfEvictDiag *diag,
                                      uint64_t t0_wall, uint64_t t0_cpu);
LJ_FUNC void sj_prof_trace_exit(jit_State *J, TraceNo traceno, ExitNo exitno,
                                const BCIns *exit_pc, uint8_t exit_hint);
LJ_FUNC void sj_prof_pic_event(jit_State *J, TraceNo hub, ExitNo exitno,
                               uint8_t ev_kind, uint16_t pic_count);
#endif

#endif /* _SJ_PROFILER_H */
