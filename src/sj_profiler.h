/*
** StarveJIT Advanced Profiler (SJProf)
**
** Ultra-low-overhead native C profiler integrated directly into StarveJIT:
**   - Lock-free per-thread zone stacks & event buffers (wall + thread CPU ns)
**   - Native DST C++ cProfiler::Push/Pop & Lua TheSim:ProfilerPush/Pop capture
**   - Zero-Lua-callback, zero-trace-flush C call-stack & VM-state sampler
**   - Async 1kHz wall-clock VM-state + active C++ zone sampling (catches stalls)
**   - StarveJIT VM instrumentation: GC (minor/major/atomic/full), JIT compiles,
**     trace aborts (location + exact reason), flushes, cold evictions, trace exits
**   - Per-frame MSPT & VM counter snapshots
**   - Direct binary (.sjprof) and Chrome Trace / Perfetto (.json) writers
*/

#ifndef _SJ_PROFILER_H
#define _SJ_PROFILER_H

#include <stdint.h>
#include <stddef.h>
#include "lj_obj.h"
#if LJ_HASJIT
#include "lj_jit.h"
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

/* Binary .sjprof header flags */
#define SJ_PROF_FLAG_COARSE_CPU  (1u << 0)  /* Per-zone thread CPU clock is coarse (e.g. Wine/Proton 10ms) */

/* Fast global active flag (checked inline on hot paths: 0 = completely off). */
LJ_DATA volatile uint32_t sj_prof_active_flag;
LJ_DATA volatile uint32_t sj_prof_vm_flag;

/* Lua module opener (exposed as starvejit.profiler, zero jit.* leakage). */
LJ_FUNC int sj_profiler_open(lua_State *L);

/* Clean shutdown hook called from close_state(L). */
LJ_FUNC void sj_prof_on_state_close(lua_State *L);

/* Async timer-thread tick hook called from lj_profile.c profile_trigger().
   Returns non-zero to arm Lua HOOK_PROFILE sampling, or 0 if outside Lua. */
LJ_FUNC int sj_prof_on_timer_tick(global_State *g, int raw_vmstate);

/* VM GC hooks (guarded by sj_prof_vm_flag). */
LJ_FUNC uint64_t sj_prof_gc_begin(global_State *g, int kind);
LJ_FUNC void sj_prof_gc_end(global_State *g, int kind,
                            uint64_t t0_wall, uint64_t t0_cpu,
                            size_t bytes_before);
LJ_FUNC uint64_t sj_prof_thread_cpu_ns(void);
LJ_FUNC uint64_t sj_prof_fast_cpu_ns(void);
LJ_FUNC uint64_t sj_prof_wall_ns(void);

#if LJ_HASJIT
/* VM JIT hooks (guarded by sj_prof_vm_flag). */
LJ_FUNC void sj_prof_trace_compile_begin(jit_State *J);
LJ_FUNC void sj_prof_trace_compile_cancel(jit_State *J);
LJ_FUNC void sj_prof_trace_stop(jit_State *J, GCtrace *T);
LJ_FUNC void sj_prof_trace_abort(jit_State *J, TraceError e);
LJ_FUNC void sj_prof_trace_flush(jit_State *J);
LJ_FUNC void sj_prof_trace_evict(jit_State *J, uint32_t evicted,
                                 size_t mcode_before, uint64_t t0_wall,
                                 uint64_t t0_cpu);
LJ_FUNC void sj_prof_trace_exit(jit_State *J, TraceNo traceno, ExitNo exitno,
                                const BCIns *exit_pc);
#endif

#endif /* _SJ_PROFILER_H */
