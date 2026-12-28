/*
** Implementation of sysprof - platform and Lua profiler.
*/

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#define lj_sysprof_c
#define LUA_CORE

#include "lj_arch.h"
#include "lj_sysprof.h"

#if LJ_HASSYSPROF

#include "lj_obj.h"
#include "lj_debug.h"
#include "lj_dispatch.h"
#include "lj_frame.h"

#if LJ_HASJIT
#include "lj_jit.h"
#include "lj_trace.h"
#include "lj_target.h"
#endif

#include "lj_wbuf.h"
#include "lj_profile_timer.h"
#include "lj_symtab.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#if LJ_TARGET_WINDOWS
/*
** There is no async signal delivery on Windows: the profile timer runs in
** a separate thread which steals the sample point from the profiled thread
** (SuspendThread + GetThreadContext), so the profiled frames are unwound
** from a saved CONTEXT instead of from the current stack.
*/
#else
#include <pthread.h>
#include <ucontext.h>
#if LJ_TARGET_ARM
#include <execinfo.h>
#else
/* Use the same ABI declarations as lj_err.c. Including unwind.h would
** conflict with its private exception types in an amalgamated build. */
struct _Unwind_Context;
extern uintptr_t _Unwind_GetIPInfo(struct _Unwind_Context *, int *);
extern int _Unwind_Backtrace(int (*)(struct _Unwind_Context *, void *), void *);
enum { SYSPROF_UNWIND_GO = 0, SYSPROF_UNWIND_END = 5 };
#endif
#include <time.h>
#endif

#define SYSPROF_BACKTRACE_FRAME_MAX 512

/* Check that vmstate fits in 4 bits (see streaming format) */
#define vmstfit4(st) ((st & ~(uint32_t)((1 << 4) - 1)) == 0)

enum sysprof_state {
  /* Profiler is not running. */
  SPS_IDLE,
  /* Profiler is running. */
  SPS_PROFILE,
  /*
  ** Stopped in case of stopped or failed stream.
  ** Saved errno is set at luaM_sysprof_stop.
  */
  SPS_HALT
};

struct sysprof {
  global_State *g; /* Profiled VM. */
#if LJ_TARGET_WINDOWS
  DWORD thread; /* Id of the profiled thread. */
  HANDLE thread_handle; /* Handle to suspend/inspect the profiled thread. */
  uintptr_t stack_low; /* Stack bounds of the profiled thread. */
  uintptr_t stack_high;
  int frozen; /* The profiled thread is suspended by the sampler. */
  volatile int prologue_c_pending; /* C symbols are dumped by the profiler thread. */
  uintptr_t vm_func[4]; /* Function entries of the VM assembly. */
  int nvm_func;
  uint8_t *own_buf; /* Buffer owned by the deferred writer (or NULL). */
  uint8_t *spare_buf; /* Spare stream buffer for the deferred write. */
  uint8_t *pending_buf; /* Full buffer waiting for the writer. */
  size_t pending_len;
#else
  pthread_t thread; /* Profiled thread. */
  uintptr_t sample_pc; /* Interrupted instruction, when available. */
#endif
  volatile sig_atomic_t state; /* Internal state. */
  /* Sample clock: the start in 100ns units since 1601, and the elapsed time
  ** of the previous sample, so that every sample carries its own delay.
  */
  uint64_t time_base;
  uint64_t time_last;
#if LJ_TARGET_WINDOWS
  LARGE_INTEGER qpc_base; /* Performance counter at the start. */
  LARGE_INTEGER qpc_freq;
#else
  uint64_t mono_base; /* Monotonic clock at the start, in 100ns. */
#endif
  struct lj_wbuf out; /* Output accumulator. */
  struct luam_Sysprof_Counters counters; /* Profiling counters. */
  struct luam_Sysprof_Options opt; /* Profiling options. */
  luam_Sysprof_writer writer; /* Writer function for profile events. */
  luam_Sysprof_on_stop on_stop; /* Callback on profiling stopping. */
  luam_Sysprof_backtracer backtracer; /* Backtracing function for the host stack. */
  lj_profile_timer timer; /* Profiling timer. */
  int saved_errno; /* Saved errno when profiler failed. */
#if LJ_HASJIT
  /* Indexed by TraceNo, sized to the VM's actual slot array. Only the
  ** profiled thread mutates it, with sampling disabled during updates. */
  struct sysprof_mcode {
    uintptr_t start;
    lj_symtab_trace_iv *iv;
    uintptr_t pt;       /* Opaque symbol, never dereferenced by the sampler. */
    BCLine line;
    uint32_t size;
    uint32_t niv;
#if LJ_TARGET_WINDOWS
    int pending;        /* Created during the C symbol dump. */
#endif
  } *mcode;
  uint32_t mcode_cap;	/* Allocated entries; never shrinks while profiling. */
#endif
};
/*
** XXX: Only one VM can be profiled at a time.
*/

static struct sysprof sysprof = {0};

#if LJ_TARGET_WINDOWS
/* Context of the profiled thread captured at the current sample point. */
static CONTEXT sysprof_sample_ctx;
static int sysprof_sample_ctx_valid;
#endif

/* --- Stream ------------------------------------------------------------- */

static const uint8_t ljp_header[] = {'l', 'j', 'p', LJP_FORMAT_VERSION,
                                      0x0, 0x0, 0x0};

/*
** Time of a sample in 100ns units since the start of the profile.
**
** The monotonic performance counter drives the deltas (the wall clock may be
** stepped), the wall clock only dates the start: a profile is compared with
** other logs by the time of its samples, not by the drift of the clock.
*/
#if !LJ_TARGET_WINDOWS
/* Monotonic clock in 100ns units (the epoch is private to the process). */
static uint64_t sysprof_mono(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 10000000 + (uint64_t)ts.tv_nsec / 100;
}
#endif

static uint64_t sysprof_now(struct sysprof *sp)
{
#if LJ_TARGET_WINDOWS
  LARGE_INTEGER now;
  LONGLONG delta, freq;
  QueryPerformanceCounter(&now);
  delta = now.QuadPart - sp->qpc_base.QuadPart;
  freq = sp->qpc_freq.QuadPart;
  /* Split the division: a whole-day profile must not overflow the product. */
  return (uint64_t)(delta / freq) * 10000000 +
         (uint64_t)((delta % freq) * 10000000 / freq);
#else
  return sysprof_mono() - sp->mono_base;
#endif
}

/* Wall clock of the start of the profile in 100ns since 1601 (UTC). */
static uint64_t sysprof_wall_clock(void)
{
#if LJ_TARGET_WINDOWS
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
#else
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  /* 11644473600 seconds from 1601 to 1970. */
  return ((uint64_t)ts.tv_sec + UINT64_C(11644473600)) * 10000000 +
         (uint64_t)ts.tv_nsec / 100;
#endif
}

/* Start the clock of the stream: the base goes to the prologue. */
static void sysprof_clock_start(struct sysprof *sp)
{
  sp->time_base = sysprof_wall_clock();
  sp->time_last = 0;
#if LJ_TARGET_WINDOWS
  QueryPerformanceFrequency(&sp->qpc_freq);
  QueryPerformanceCounter(&sp->qpc_base);
#else
  sp->mono_base = sysprof_mono();
#endif
}

/* Write the wall clock of the start: a fixed 8-byte little endian value. */
static void stream_time_base(struct sysprof *sp)
{
  uint8_t bytes[8];
  uint64_t t = sp->time_base;
  int i;
  for (i = 0; i < 8; i++) {
    bytes[i] = (uint8_t)(t & 0xffu);
    t >>= 8;
  }
  lj_wbuf_addn(&sp->out, bytes, sizeof(bytes));
}

/* A sample starts with its vmstate and the time since the previous one. */
static void stream_sample_header(struct sysprof *sp, uint32_t vmstate)
{
  uint64_t now = sysprof_now(sp);
  lj_wbuf_addbyte(&sp->out, (uint8_t)vmstate);
  lj_wbuf_addu64(&sp->out, now - sp->time_last);
  sp->time_last = now;
}

static int stream_is_needed(struct sysprof *sp)
{
  return sp->opt.mode != LUAM_SYSPROF_DEFAULT;
}

static int is_unconfigured(struct sysprof *sp)
{
  return sp->backtracer == NULL || sp->on_stop == NULL || sp->writer == NULL;
}

static void stream_prologue(struct sysprof *sp)
{
#if LJ_TARGET_WINDOWS
  /*
  ** Only the Lua symbols are dumped here: the profiled thread owns the GC
  ** heap. The C symbols of the loaded images are dumped by the profiler
  ** thread before the first sample (see stream_prologue_c), which is the
  ** expensive part of the prologue.
  */
  lj_symtab_dump_lua(&sp->out, sp->g);
#else
  /*
  ** XXX: Must be zero for the symtab module to dump all loaded libraries.
  */
  uint32_t unused_lib_adds = 0;
  lj_symtab_dump(&sp->out, sp->g, &unused_lib_adds);
  lj_wbuf_addn(&sp->out, ljp_header, sizeof(ljp_header));
  stream_time_base(sp);
#endif
}

#if LJ_TARGET_WINDOWS
/* The rest of the stream prologue, called on the profiler thread. */
static void sysprof_flush_pending(struct sysprof *sp);

static void stream_prologue_c(struct sysprof *sp)
{
  lj_symtab_dump_c(&sp->out);
  lj_wbuf_addn(&sp->out, ljp_header, sizeof(ljp_header));
  stream_time_base(sp);
  /* Hand the stream to the VM after publishing all pending symbols. */
  profile_lock(sp);
  sysprof_flush_pending(sp);
  if (LJ_UNLIKELY(lj_wbuf_test_flag(&sp->out, STREAM_ERRIO | STREAM_STOP))) {
    sp->saved_errno = lj_wbuf_errno(&sp->out);
    sp->state = SPS_HALT;
  }
  sp->prologue_c_pending = 0;
  profile_unlock(sp);
}

static void sysprof_startup(void)
{
  struct sysprof *sp = &sysprof;
  if (stream_is_needed(sp) && sp->prologue_c_pending)
    stream_prologue_c(sp);
}
#endif

static void stream_epilogue(struct sysprof *sp)
{
  lj_wbuf_addbyte(&sp->out, LJP_EPILOGUE_BYTE);
}

static void stream_ffunc_impl(struct lj_wbuf *buf, uint8_t ffid)
{
  lj_wbuf_addbyte(buf, LJP_FRAME_FFUNC);
  lj_wbuf_addu64(buf, ffid);
}

static void stream_lfunc(struct lj_wbuf *buf, const GCfunc *func)
{
  lj_assertX(isluafunc(func), "bad lua function in sysprof stream");
  const GCproto *pt = funcproto(func);
  lj_assertX(pt != NULL, "bad lua function prototype in sysprof stream");
  lj_wbuf_addbyte(buf, LJP_FRAME_LFUNC);
  lj_wbuf_addu64(buf, (uintptr_t)pt);
  lj_wbuf_addu64(buf, (uint64_t)pt->firstline);
}

static void stream_cfunc(struct lj_wbuf *buf, const GCfunc *func)
{
  lj_assertX(iscfunc(func), "bad C function in sysprof stream");
  lj_wbuf_addbyte(buf, LJP_FRAME_CFUNC);
  lj_wbuf_addu64(buf, (uintptr_t)func->c.f);
}

static void stream_ffunc(struct lj_wbuf *buf, const GCfunc *func)
{
  lj_assertX(isffunc(func), "bad fast function in sysprof stream");
  stream_ffunc_impl(buf, func->c.ffid);
}

static void stream_frame_lua(struct lj_wbuf *buf, cTValue *frame)
{
  const GCfunc *func = frame_func(frame);
  lj_assertX(func != NULL, "bad function in sysprof stream");
  if (isluafunc(func))
    stream_lfunc(buf, func);
  else if (isffunc(func))
    stream_ffunc(buf, func);
  else if (iscfunc(func))
    stream_cfunc(buf, func);
  else
    /* Unreachable. */
    lj_assertX(0, "bad function type in sysprof stream");
}

static void stream_backtrace_lua(struct sysprof *sp, uint32_t vmstate)
{
  global_State *g = sp->g;
  struct lj_wbuf *buf = &sp->out;
  cTValue *top_frame = NULL, *frame = NULL, *bot = NULL, *end = NULL;
  lua_State *L = NULL;

  lj_assertX(g != NULL, "uninitialized global state in sysprof state");
  L = gco2th(gcref(g->cur_L));
  lj_assertG(L != NULL, "uninitialized Lua state in sysprof state");
  /*
  ** Lua stack may be inconsistent during the execution of a
  ** fast-function, so instead of updating the `top_frame` for
  ** it, its `ffid` is set instead. The first frame on the
  ** result stack is streamed manually, and the rest of the
  ** stack is streamed based on the previous `top_frame` value.
  */
  if (vmstate == LJ_VMST_FFUNC) {
    uint8_t ffid = g->top_frame_info.ffid;
    stream_ffunc_impl(buf, ffid);
  }

  /*
  ** The profiled thread may have been stopped before it reported its first
  ** frame (top_frame_info is only written on a vmstate transition), or right
  ** after a coroutine switch, when cur_L and top_frame_info disagree for a
  ** moment. Neither the sample point nor the stack belongs to us, so the
  ** frame pointer is validated before it is walked: a profiler must never
  ** crash the profiled VM.
  */
  bot = tvref(L->stack) + LJ_FR2;
  end = tvref(L->stack) + L->stacksize;
  top_frame = g->top_frame_info.top_frame;
#if LJ_TARGET_WINDOWS
  /*
  ** The VM does not save/restore the VM state around C calls on Windows
  ** (see save_vmstate/restore_vmstate in vm_x64.dasc), so while a C function
  ** runs the stashed base is not refreshed and may point at slots that have
  ** been reused since. L->base is kept up to date for the call itself, so it
  ** is the better starting point for a C sample.
  */
  if (vmstate == LJ_VMST_CFUNC)
    top_frame = L->base;
#endif
  /*
  ** A frame chain is only usable if it still lies inside the live part of the
  ** stack.
  */
  if (top_frame != NULL && top_frame <= L->top && --top_frame >= bot &&
      top_frame < end) {
    /* Traverse frames backwards. */
    for (frame = top_frame; frame > bot && frame < end;
	 frame = frame_prev(frame)) {
      if (frame_gc(frame) == obj2gco(L) || frame_isvarg(frame))
	continue;  /* Skip dummy frames. See lj_err_optype_call(). */
      /*
      ** The sample point is an arbitrary instruction, and on Windows the VM
      ** state is not restored around C calls (see save_vmstate in
      ** vm_x64.dasc), so a slot may already belong to the next frame. Only a
      ** function cell is dereferenced: anything else is a stale slot.
      */
      if (!tvisfunc((frame) - LJ_FR2))
	continue;
      stream_frame_lua(buf, frame);
    }
  }

  lj_wbuf_addbyte(buf, LJP_FRAME_LUA_LAST);
}

/*
** Start address of the function that contains pc, or 0 if it is unknown.
** Recorded with every host frame so that the two callchains of a sample can
** be merged without any symbol table: the profiles are usually collected
** from stripped binaries. On Windows the PE unwind info is always present,
** even in stripped images; elsewhere the function is left unknown for now
** and the merge falls back to a plain concatenation.
*/
static uintptr_t stream_func_begin(uintptr_t pc)
{
#if LJ_TARGET_WINDOWS
  DWORD64 base = 0;
  PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)pc, &base, NULL);
  return rf != NULL ? (uintptr_t)(base + rf->BeginAddress) : 0;
#else
  UNUSED(pc);
  return 0;
#endif
}

static void *stream_frame_host(int frame_no, void *addr)
{
  struct sysprof *sp = &sysprof;
  uintptr_t pc = (uintptr_t)addr;
  uintptr_t func;
  /* The backtracer already starts at the interrupted instruction. */
  if (!pc || (sp->opt.mode == LUAM_SYSPROF_LEAF && frame_no > 1))
    return NULL;

  lj_wbuf_addu64(&sp->out, pc);
  func = stream_func_begin(pc);
  /* Offset within the function, plus one; zero means "unknown". */
  lj_wbuf_addu64(&sp->out, func != 0 && pc >= func ? pc - func + 1 : 0);
  return sp->opt.mode == LUAM_SYSPROF_LEAF ? NULL : addr;
}

#if LJ_HASJIT
/* Trace numbers are reused, and maxtrace can change during a session. Grow
** with the VM's trace array, not the number of compilations. Takes
** ownership of iv only on success. */
static int sysprof_add_mcode(struct sysprof *sp, const GCtrace *tr,
                             lj_symtab_trace_iv *iv, uint32_t niv)
{
  uint32_t id = tr->traceno;
  struct sysprof_mcode *mc;
  if (id == 0 || !tr->szmcode) return 0;
  if (id >= sp->mcode_cap) {
    uint32_t n = G2J(sp->g)->sizetrace;
    if (id >= n) return 0;
    mc = (struct sysprof_mcode *)realloc(sp->mcode, n * sizeof(*mc));
    if (!mc) return 0;
    memset(mc + sp->mcode_cap, 0, (n - sp->mcode_cap) * sizeof(*mc));
    sp->mcode = mc;
    sp->mcode_cap = n;
  }
  mc = &sp->mcode[id];
  free(mc->iv);
  mc->start = (uintptr_t)tr->mcode;
  mc->size = tr->szmcode;
  {
    GCproto *pt = gco2pt(gcref(tr->startpt));
    mc->pt = (uintptr_t)pt;
    mc->line = lj_debug_line(pt, proto_bcpos(pt, mref(tr->startpc, const BCIns)));
  }
  mc->iv = iv;
  mc->niv = niv;
  return 1;
}

static const struct sysprof_mcode *sysprof_mcode_of(const struct sysprof *sp,
                                                   uint32_t id)
{
  return id < sp->mcode_cap && sp->mcode[id].size ? &sp->mcode[id] : NULL;
}

static void sysprof_collect_mcode(struct sysprof *sp)
{
  jit_State *J = G2J(sp->g);
  MSize n;
  for (n = 1; n < J->sizetrace; n++) {
    GCtrace *T = traceref(J, n);
    if (T != NULL && T != &J->cur && T->mcode != NULL) {
      lj_symtab_trace_iv *iv = NULL;
      int niv = lj_symtab_trace_intervals(T, &iv);
      if (!sysprof_add_mcode(sp, T, iv, (uint32_t)niv)) free(iv);
    }
  }
}

static void sysprof_free_mcode(struct sysprof *sp)
{
  uint32_t i;
  for (i = 1; i < sp->mcode_cap; i++) free(sp->mcode[i].iv);
  free(sp->mcode);
  sp->mcode = NULL;
  sp->mcode_cap = 0;
}

/* Lua position of an address inside a trace: the last interval whose offset
** is not greater than the address, the same mapping lj_trace_unwind() uses to
** pick the exit. Returns NULL when the trace has no interval table.
*/
static const lj_symtab_trace_iv *sysprof_iv_at(const struct sysprof_mcode *mc,
					       uintptr_t pc)
{
  uint32_t lo = 0, hi = mc->niv, found = 0;
  uint32_t off;
  if (mc->iv == NULL || mc->niv == 0)
    return NULL;
  off = (uint32_t)(pc - mc->start);
  while (lo < hi) {
    uint32_t mid = (lo + hi) >> 1;
    if (mc->iv[mid].off <= off) {
      found = mid;
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return &mc->iv[found];
}

#if LJ_TARGET_WINDOWS
/* A native caller can belong to a different trace from the sampled one. */
static const struct sysprof_mcode *sysprof_trace_at(const struct sysprof *sp,
                                                   uintptr_t pc)
{
  uint32_t i;
  for (i = 1; i < sp->mcode_cap; i++) {
    const struct sysprof_mcode *mc = &sp->mcode[i];
    if (pc - mc->start < mc->size) return mc;
  }
  return NULL;
}
#endif

#if defined(EXITSTUBS_PER_GROUP)
/*
** Exit stubs are shared by all traces: there is one group per
** EXITSTUBS_PER_GROUP exit numbers, and each stub only pushes its exit number
** and jumps to the shared exit handler (lj_asm_x86.h). The address therefore
** gives the exit number, but not the trace: the handler reads that from
** g->vmstate, which still holds the trace number while the stub runs (the
** handler switches it to EXIT itself). The interval of that exit is the
** attribution of a sample taken in the stub.
*/
static const lj_symtab_trace_iv *sysprof_iv_at_stub(const struct sysprof *sp,
						    uintptr_t pc)
{
  TraceNo traceno;
  jit_State *J;
  const struct sysprof_mcode *mc;
  uint32_t g;

  if (sp->g == NULL)
    return NULL;
  traceno = (TraceNo)sp->g->vmstate;
  if ((int32_t)traceno < 0)
    return NULL;  /* Not executing a trace, the stub is not ours. */
  J = G2J(sp->g);
  mc = sysprof_mcode_of(sp, (uint32_t)traceno);
  if (mc == NULL)
    return NULL;
  for (g = 0; g < LJ_MAX_EXITSTUBGR; g++) {
    uintptr_t base = (uintptr_t)J->exitstubgroup[g];
    uint32_t exitno;
    if (base == 0 || pc < base ||
	pc >= base + EXITSTUBS_PER_GROUP * EXITSTUB_SPACING)
      continue;
    exitno = g * EXITSTUBS_PER_GROUP +
	     (uint32_t)((pc - base) / EXITSTUB_SPACING);
    /*
    ** A root trace has one exit more than snapshots: the one back to its
    ** parent. It is attributed to the last position the trace was at.
    */
    if (mc->niv == 0)
      return NULL;
    return &mc->iv[exitno < mc->niv ? exitno : mc->niv - 1];
  }
  return NULL;
}

#endif
#endif

#if LJ_TARGET_WINDOWS && LJ_HASJIT
/*
** Skip a frame that cannot be unwound generically.
**
** JIT compiled code has no unwind information at all, and the hand-written
** data of the VM assembly is meant for the SEH dispatch path. Both are
** abandoned: the VM entry frame below them is exactly what the Win64 SEH
** contract describes (lj_err.c, buildvm_peobj.c), so its caller is reached
** at a fixed offset:
**
**   L->cframe      == RSP of the entry frame (establisher frame)
**   return address == [cframe + CFRAME_SIZE - 8]
**   caller's RSP   == cframe + CFRAME_SIZE
**
** This does not depend on the trace's own stack usage (spadjust), which is
** only an approximation at call sites inside the trace.
*/
static int sysprof_unwind_entry(const struct sysprof *sp, void **cfp,
				CONTEXT *ctx)
{
  uintptr_t cf = (uintptr_t)*cfp;
  uintptr_t ra, base;
  void *prev;

  if (cf == 0 || cf < sp->stack_low || cf + CFRAME_SIZE > sp->stack_high)
    return 0;
  ra = *(const uintptr_t *)(cf + CFRAME_SIZE - 8);
  if (ra == 0)
    return 0;
  if (RtlPcToFileHeader((PVOID)ra, (PVOID *)&base) == NULL &&
      sysprof_trace_at(sp, ra) == NULL)
    return 0;

  /*
  ** Each skipped frame consumes one entry frame: the next one, if any, is
  ** reached through the cframe chain. Without this the walk would jump back
  ** to the same caller every time the interpreter is entered again.
  */
  prev = cframe_prev(*cfp);
  *cfp = ((uintptr_t)prev >= sp->stack_low &&
	  (uintptr_t)prev + CFRAME_SIZE <= sp->stack_high) ? prev : NULL;

  ctx->Rip = ra;
  ctx->Rsp = cf + CFRAME_SIZE;
  return 1;
}
#endif

#if LJ_TARGET_WINDOWS
/* Is this address inside the VM assembly? */
static int sysprof_is_vm_func(const struct sysprof *sp, uintptr_t addr)
{
  uintptr_t fn = stream_func_begin(addr);
  int i;

  if (fn == 0)
    return 0;
  for (i = 0; i < sp->nvm_func; i++)
    if (sp->vm_func[i] == fn)
      return 1;
  return 0;
}

static void default_backtrace_host(
    void *(*writer)(int frame_no, void *addr))
{
  struct sysprof *sp = &sysprof;
  CONTEXT ctx = sysprof_sample_ctx;
  void *cf;
  DWORD64 frame_base;
  DWORD64 est_frame;
  void *handler_data;
  int level;

  if (!sysprof_sample_ctx_valid)
    return;

  {
    global_State *g = sp->g;
    cf = g != NULL && gcref(g->cur_L) != NULL ?
	 gco2th(gcref(g->cur_L))->cframe : NULL;
  }

  for (level = 0; level < SYSPROF_BACKTRACE_FRAME_MAX; level++) {
    uintptr_t addr = (uintptr_t)ctx.Rip;
    PRUNTIME_FUNCTION func;

    if (addr == 0)
      break;
    /*
    ** Stop at the first frame that does not belong to a PE image. JIT
    ** compiled code has no unwind information at all (see the comment in
    ** lj_err.c), so the chain cannot be continued past it; the frame itself
    ** is still reported, the parser resolves its trace.
    */
    if (RtlPcToFileHeader((PVOID)addr, (PVOID *)&frame_base) == NULL) {
#if LJ_HASJIT
      const void *entry_ = sysprof_trace_at(sp, addr);
      if (entry_ != NULL) {
	if (!writer(level + 1, (void *)addr))
	  return;
	/* Continue on the other side of the trace. */
	if (sysprof_unwind_entry(sp, &cf, &ctx))
	  continue;
      } else if (sp->g != NULL && sysprof_iv_at_stub(sp, addr) != NULL) {
	/*
	** An exit stub: the same position as the trace sample itself (which is
	** already streamed as the trace frame with its own line), so it is not
	** reported again; continue with the callers of the VM entry.
	*/
	if (sysprof_unwind_entry(sp, &cf, &ctx))
	  continue;
      }
#endif
      break;
    }

    if (!writer(level + 1, (void *)addr))
      return;

    /*
    ** The VM assembly is identified by its function entry (see
    ** lj_symtab_vm_functions): its hand-written unwind data is not meant
    ** for generic unwinding, a sample inside it is continued at the caller
    ** of the interpreter's entry frame instead.
    */
    if (sp->nvm_func > 0 && sysprof_is_vm_func(sp, addr)) {
      if (sysprof_unwind_entry(sp, &cf, &ctx))
	continue;
      break;
    }

    func = RtlLookupFunctionEntry(addr, &frame_base, NULL);
    if (func != NULL) {
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, frame_base, addr, func, &ctx,
                       &handler_data, &est_frame, NULL);
    } else {
      /*
      ** A leaf function without unwind data: its caller's return address
      ** is stored at the top of the stack.
      */
      void **retaddr = (void **)(uintptr_t)ctx.Rsp;
      if ((uintptr_t)retaddr < sp->stack_low ||
          (uintptr_t)retaddr + sizeof(void *) > sp->stack_high)
        break;
      ctx.Rip = (DWORD64)(uintptr_t)*retaddr;
      ctx.Rsp += sizeof(void *);
    }

    if ((uintptr_t)ctx.Rsp < sp->stack_low ||
        (uintptr_t)ctx.Rsp >= sp->stack_high)
      break;
  }
}
#elif LJ_TARGET_ARM
/* ARM EHABI does not expose _Unwind_GetIPInfo. */
static void default_backtrace_host(void *(*writer)(int, void *))
{
  enum { SYSPROF_HANDLER_STACK_DEPTH = 6 };
  static void *backtrace_buf[SYSPROF_BACKTRACE_FRAME_MAX] = {};

  struct sysprof *sp = &sysprof;
  int max_depth = sp->opt.mode == LUAM_SYSPROF_LEAF
                  ? SYSPROF_HANDLER_STACK_DEPTH + 1
                  : SYSPROF_BACKTRACE_FRAME_MAX;
  const int depth = backtrace(backtrace_buf, max_depth);
  int level;

  lj_assertX(depth <= max_depth, "depth of C stack is too big");
  for (level = SYSPROF_HANDLER_STACK_DEPTH; level < depth; ++level) {
    if (!writer(level - SYSPROF_HANDLER_STACK_DEPTH + 1, backtrace_buf[level]))
      return;
  }
}
#else
struct sysprof_walk {
  void *(*writer)(int frame_no, void *addr);
  int depth;
};

/* The JIT's DWARF registration is for exception dispatch, with no CFA
** instructions to unwind the frame (lj_err.c). Report the machine PC but
** never ask the unwinder to step through it. Check each frame, since a
** sample can land inside a native call made from a trace. */
static int sysprof_walk_native(struct _Unwind_Context *ctx, void *arg)
{
  struct sysprof_walk *w = arg;
  int before = 0;
  uintptr_t pc = _Unwind_GetIPInfo(ctx, &before);
  MCLink *area;
  if (!pc || !w->writer) return SYSPROF_UNWIND_END;
  /* An interrupted frame has an exact PC rather than a return address.
  ** Its depth varies with inlining and the signal trampoline. */
  if (!w->depth && !before && pc != sysprof.sample_pc)
    return SYSPROF_UNWIND_GO;
  if (w->depth >= SYSPROF_BACKTRACE_FRAME_MAX ||
      !w->writer(++w->depth, (void *)pc))
    return SYSPROF_UNWIND_END;
#if LJ_HASMCREUSE
  area = (MCLink *)G2J(sysprof.g)->mchead;  /* Active area may be older. */
#else
  area = (MCLink *)G2J(sysprof.g)->mcarea;
#endif
  for (; area; area = (MCLink *)area->next)
    if (pc - (uintptr_t)area < area->size)
      return SYSPROF_UNWIND_END;
  return SYSPROF_UNWIND_GO;
}

static void default_backtrace_host(
    void *(*writer)(int frame_no, void *addr))
{
  struct sysprof_walk walk = { writer, 0 };
  if (writer && sysprof.sample_pc && sysprof.opt.mode == LUAM_SYSPROF_LEAF) {
    writer(1, (void *)sysprof.sample_pc);
    return;
  }
  _Unwind_Backtrace(sysprof_walk_native, &walk);
}
#endif

static void stream_backtrace_host(struct sysprof *sp)
{
  lj_assertX(sp->backtracer != NULL, "uninitialized sysprof backtracer");
  sp->backtracer(stream_frame_host);
  lj_wbuf_addu64(&sp->out, (uintptr_t)LJP_FRAME_HOST_LAST);
}

#if LJ_HASJIT
static void stream_trace(struct sysprof *sp, uint32_t vmstate)
{
  struct lj_wbuf *out = &sp->out;
  uint32_t traceno = sp->g->vmstate;
  const struct sysprof_mcode *mc = sysprof_mcode_of(sp, traceno);
  uintptr_t pt = mc ? mc->pt : 0;
  BCLine line = mc ? mc->line : 0;
  const lj_symtab_trace_iv *iv = NULL;
#if LJ_TARGET_WINDOWS
  uintptr_t pc = sysprof_sample_ctx_valid ? (uintptr_t)sysprof_sample_ctx.Rip : 0;
  if (pc && (!mc || pc - mc->start >= mc->size)) mc = sysprof_trace_at(sp, pc);
#else
  uintptr_t pc = sp->sample_pc;
#endif
  if (mc && pc - mc->start < mc->size) iv = sysprof_iv_at(mc, pc);
#if defined(EXITSTUBS_PER_GROUP)
  if (pc && !iv) iv = sysprof_iv_at_stub(sp, pc);
#endif
  if (iv) {
    pt = (uintptr_t)iv->pt;
    line = iv->line;
  }

  stream_sample_header(sp, vmstate);
  lj_wbuf_addu64(out, traceno);
  lj_wbuf_addu64(out, pt);
  lj_wbuf_addu64(out, (uint64_t)line);
  stream_backtrace_host(sp);
}
#endif

static void stream_guest(struct sysprof *sp, uint32_t vmstate)
{
  stream_sample_header(sp, vmstate);
  stream_backtrace_lua(sp, vmstate);
  stream_backtrace_host(sp);
}

static void stream_host(struct sysprof *sp, uint32_t vmstate)
{
  stream_sample_header(sp, vmstate);
  stream_backtrace_host(sp);
}

typedef void (*event_streamer)(struct sysprof *sp, uint32_t vmstate);

static event_streamer event_streamers[] = {
  /* XXX: order is important */
  stream_host,  /* LJ_VMST_INTERP */
  stream_guest, /* LJ_VMST_LFUNC */
  stream_guest, /* LJ_VMST_FFUNC */
  stream_guest, /* LJ_VMST_CFUNC */
  stream_host,  /* LJ_VMST_GC */
  stream_host,  /* LJ_VMST_EXIT */
  stream_host,  /* LJ_VMST_RECORD */
  stream_host,  /* LJ_VMST_OPT */
  stream_host,  /* LJ_VMST_ASM */
#if LJ_HASJIT
  stream_trace  /* LJ_VMST_TRACE */
#endif
};

static void stream_event(struct sysprof *sp, uint32_t vmstate)
{
  event_streamer stream = NULL;

  lj_assertX(vmstfit4(vmstate), "vmstate don't fit in 4 bits");
  stream = event_streamers[vmstate];
  lj_assertX(stream != NULL, "uninitialized sysprof stream");
  stream(sp, vmstate);
}

/* -- Signal handler ------------------------------------------------------ */

/*
** Account the sample. The vmstate is a single aligned word written by the VM,
** so reading it from the sampler thread without stopping the profiled thread
** is as safe as reading it from a signal handler is on POSIX.
*/
static uint32_t sysprof_account(struct sysprof *sp)
{
  global_State *g = sp->g;
  uint32_t _vmstate = ~(uint32_t)(g->vmstate);
  uint32_t vmstate = _vmstate < LJ_VMST_TRACE ? _vmstate : LJ_VMST_TRACE;

  /* Caveat: order of counters must match vmstate order in <lj_obj.h>. */
  ((uint64_t *)&sp->counters)[vmstate]++;

  sp->counters.samples++;

  return vmstate;
}

#if LJ_TARGET_WINDOWS
/*
** Deferred stream writer.
**
** lj_wbuf flushes when it runs out of space, and the flush happens in the
** middle of a sample, i.e. while the profiled thread is stopped. A write()
** there would keep the thread stopped for the whole I/O, so the full buffer
** is swapped for a spare one and is written after the profiled thread has
** been resumed. The spare is the only extra memory the stream needs.
*/
static void sysprof_drain_stream(struct sysprof *sp)
{
  const void *data;
  size_t len, written;

  if (sp->pending_len == 0)
    return;

  data = sp->pending_buf;
  len = sp->pending_len;
  written = sp->writer(&data, len, sp->opt.ctx);

  if (LJ_UNLIKELY(written < len)) {
    sp->out.flags |= STREAM_ERRIO;
    sp->out.saved_errno = errno;
  }
  if (LJ_UNLIKELY(data == NULL)) {
    sp->out.flags |= STREAM_STOP;
    sp->out.saved_errno = errno;
  }

  sp->spare_buf = sp->pending_buf;
  sp->pending_buf = NULL;
  sp->pending_len = 0;
}

static size_t sysprof_deferred_writer(const void **data, size_t len, void *ctx)
{
  struct sysprof *sp = &sysprof;
  uint8_t *spare = sp->spare_buf;

  /*
  ** Outside the frozen window (prologue/epilogue), with no spare buffer or
  ** with a write already pending there is nothing to gain from deferring.
  */
  if (!sp->frozen || spare == NULL || sp->pending_len != 0)
    return sp->writer(data, len, ctx);

  sp->pending_buf = (uint8_t *)*data;
  sp->pending_len = len;
  sp->spare_buf = NULL;
  *data = spare;  /* lj_wbuf continues in the spare buffer. */

  return len;
}

/* Release the buffer owned by the deferred writer. */
static void sysprof_release_stream(struct sysprof *sp)
{
  sysprof_drain_stream(sp);
  free(sp->own_buf);
  sp->own_buf = sp->spare_buf = NULL;
}
#endif

#if LJ_TARGET_WINDOWS
static void sysprof_record_sample(struct sysprof *sp)
#else
static void sysprof_record_sample(struct sysprof *sp, siginfo_t *info)
#endif
{
  uint32_t vmstate;

#if !LJ_TARGET_WINDOWS
  UNUSED(info);
  lj_assertX(pthread_self() == sp->thread,
	     "bad thread during sysprof record sample");
#endif

  vmstate = sysprof_account(sp);

  if (!stream_is_needed(sp))
    return;

  stream_event(sp, vmstate);
  if (LJ_UNLIKELY(lj_wbuf_test_flag(&sp->out, STREAM_ERRIO|STREAM_STOP))) {
    sp->saved_errno = lj_wbuf_errno(&sp->out);
    sp->state = SPS_HALT;
  }
}

#if LJ_TARGET_WINDOWS
/*
** Take a sample of the profiled thread. The thread is stopped at an
** arbitrary instruction, its CONTEXT is saved for the host stack unwinder
** and the Lua stack is read from the global state, which the VM keeps
** consistent for the profiler at every vmstate transition (see vm_x64.dasc).
**
** The profiled thread is the only one mutating the Lua VM, so the state
** observed here is the same the POSIX backend observes from SIGPROF.
*/
static void sysprof_take_sample(struct sysprof *sp)
{
  if (SuspendThread(sp->thread_handle) == (DWORD)-1)
    return;

  sp->frozen = 1;

  /*
  ** The profiled thread writes the stream itself when it extends the symbol
  ** table (see lj_sysprof_add_proto): it announces that by leaving
  ** SPS_PROFILE. It is stopped now, so its state says whether the stream is
  ** ours: any other state means a symbol event may be half written.
  */
  if (sp->state != SPS_PROFILE) {
    sp->frozen = 0;
    ResumeThread(sp->thread_handle);
    return;
  }

  sysprof_sample_ctx_valid = 0;
  memset(&sysprof_sample_ctx, 0, sizeof(sysprof_sample_ctx));
  sysprof_sample_ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
  sysprof_sample_ctx_valid =
      GetThreadContext(sp->thread_handle, &sysprof_sample_ctx) != 0;

  sysprof_record_sample(sp);

  sp->frozen = 0;
  ResumeThread(sp->thread_handle);

  /*
  ** The buffer may have been flushed while the profiled thread was stopped:
  ** the write itself is deferred (see sysprof_deferred_writer) and is done
  ** here, when the profiled thread is running again.
  */
  sysprof_drain_stream(sp);
}
#endif

#if LJ_TARGET_WINDOWS
static void sysprof_signal_handler(void)
#else
static void sysprof_signal_handler(int sig, siginfo_t *info, void *ctx)
#endif
{
  struct sysprof *sp = &sysprof;
#if !LJ_TARGET_WINDOWS
  int saved_errno = errno;
  UNUSED(sig);
  if (!pthread_equal(pthread_self(), sp->thread)) return;
#if LJ_TARGET_X64 && defined(REG_RIP)
  sp->sample_pc = (uintptr_t)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP];
#elif LJ_TARGET_X86 && defined(REG_EIP)
  sp->sample_pc = (uintptr_t)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_EIP];
#elif LJ_TARGET_ARM64
  sp->sample_pc = (uintptr_t)((ucontext_t *)ctx)->uc_mcontext.pc;
#else
  UNUSED(ctx);
#endif
#endif

  switch (sp->state) {
    case SPS_PROFILE:
#if LJ_TARGET_WINDOWS
      /*
      ** Without a stream there is nothing to unwind for: the sample is the
      ** vmstate alone, so the profiled thread is not stopped at all.
      */
      if (stream_is_needed(sp))
	sysprof_take_sample(sp);
      else
	sysprof_account(sp);
#else
      sysprof_record_sample(sp, info);
#endif
      break;

    case SPS_IDLE:
    case SPS_HALT:
      /* noop */
      break;

    default:
      lj_assertX(0, "bad sysprof profiler state");
      break;
  }
#if !LJ_TARGET_WINDOWS
  errno = saved_errno;
#endif
}

#if LJ_TARGET_WINDOWS && LJ_HASJIT
/* The timer cannot sample until the C prologue is complete. Use the live
** index itself as the pending queue, so a GC or a reused ID also retires
** the pending symbol. No GC object or separate interval copy is needed. */
static void sysprof_flush_pending(struct sysprof *sp)
{
  uint32_t i;
  for (i = 1; i < sp->mcode_cap; i++) {
    struct sysprof_mcode *p = &sp->mcode[i];
    uint32_t k;
    if (!p->pending) continue;
    p->pending = 0;
    lj_wbuf_addbyte(&sp->out, LJP_SYMTAB_TRACE_EVENT);
    lj_wbuf_addu64(&sp->out, i);
    lj_wbuf_addu64(&sp->out, p->pt);
    lj_wbuf_addu64(&sp->out, (uint64_t)p->line);
    lj_wbuf_addu64(&sp->out, p->start);
    lj_wbuf_addu64(&sp->out, (uint64_t)p->size);
    lj_wbuf_addu64(&sp->out, (uint64_t)p->niv);
    for (k = 0; k < p->niv; k++) {
      lj_wbuf_addu64(&sp->out, (uint64_t)p->iv[k].off);
      lj_wbuf_addu64(&sp->out, (uintptr_t)p->iv[k].pt);
      lj_wbuf_addu64(&sp->out, (uint64_t)p->iv[k].line);
    }
  }
}
#endif

/* -- Internal ------------------------------------------------------------ */

static int sysprof_validate(struct sysprof *sp,
                            const struct luam_Sysprof_Options *opt)
{
  switch (sp->state) {
    case SPS_IDLE:
      if (opt->mode > LUAM_SYSPROF_CALLGRAPH) {
        return PROFILE_ERRUSE;
      } else if (opt->mode != LUAM_SYSPROF_DEFAULT &&
                 (opt->buf == NULL || opt->len == 0 || is_unconfigured(sp))) {
        return PROFILE_ERRUSE;
      } else if (opt->interval == 0) {
        return PROFILE_ERRUSE;
      }
      break;

    case SPS_PROFILE:
    case SPS_HALT:
      return PROFILE_ERRRUN;

    default:
      lj_assertX(0, "bad sysprof profiler state");
      break;
  }

  return PROFILE_SUCCESS;
}

static int sysprof_init(struct sysprof *sp, lua_State *L,
                        const struct luam_Sysprof_Options *opt)
{
  const int status = sysprof_validate(sp, opt);
  if (PROFILE_SUCCESS != status)
    return status;

  /* Copy validated options to sysprof state. */
  memcpy(&sp->opt, opt, sizeof(sp->opt));

  /* Init general fields. */
  sp->g = G(L);
#if LJ_TARGET_WINDOWS
  {
    PNT_TIB tib;
    sp->thread = GetCurrentThreadId();
    /*
    ** GetCurrentThread() is a pseudo handle which cannot be used from the
    ** timer thread, so duplicate it. THREAD_SUSPEND_RESUME and
    ** THREAD_GET_CONTEXT are granted by DuplicateHandle for own threads.
    */
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &sp->thread_handle, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
      sp->g = NULL;
      return PROFILE_ERRIO;
    }
    tib = (PNT_TIB)NtCurrentTeb();
    sp->stack_low = (uintptr_t)tib->StackLimit;
    sp->stack_high = (uintptr_t)tib->StackBase;
  }
#else
  sp->thread = pthread_self();
#endif

  /* Reset counters. */
  memset(&sp->counters, 0, sizeof(sp->counters));

  /* Reset saved errno. */
  sp->saved_errno = 0;

  if (stream_is_needed(sp))
    lj_wbuf_init(&sp->out, sp->writer, opt->ctx, opt->buf, opt->len);

  return PROFILE_SUCCESS;
}

/* -- Public profiling API ------------------------------------------------ */

int lj_sysprof_set_writer(luam_Sysprof_writer writer) {
  struct sysprof *sp = &sysprof;

  if (sp->state != SPS_IDLE || writer == NULL)
    return PROFILE_ERRUSE;

  sp->writer = writer;
  if (!is_unconfigured(sp)) {
    sp->state = SPS_IDLE;
  }
  return PROFILE_SUCCESS;
}

int lj_sysprof_set_on_stop(luam_Sysprof_on_stop on_stop) {
  struct sysprof *sp = &sysprof;

  if (sp->state != SPS_IDLE || on_stop == NULL)
    return PROFILE_ERRUSE;

  sp->on_stop = on_stop;
  if (!is_unconfigured(sp)) {
    sp->state = SPS_IDLE;
  }
  return PROFILE_SUCCESS;
}

int lj_sysprof_set_backtracer(luam_Sysprof_backtracer backtracer) {
  struct sysprof *sp = &sysprof;

  if (sp->state != SPS_IDLE)
    return PROFILE_ERRUSE;
  if (backtracer == NULL) {
    sp->backtracer = default_backtrace_host;
#if !LJ_TARGET_WINDOWS
    /* Resolve the unwind entry points before entering a signal handler. */
#if LJ_TARGET_ARM
    void *dummy = NULL;
    backtrace(&dummy, 1);
#else
    default_backtrace_host(NULL);
#endif
#endif
  }
  else {
    sp->backtracer = backtracer;
  }
  if (!is_unconfigured(sp)) {
    sp->state = SPS_IDLE;
  }
  return PROFILE_SUCCESS;
}

int lj_sysprof_start(lua_State *L, const struct luam_Sysprof_Options *opt)
{
  struct sysprof *sp = &sysprof;

  int status = sysprof_init(sp, L, opt);
  if (PROFILE_SUCCESS != status) {
    if (NULL != sp->on_stop) {
      /*
      ** Initialization may fail in case of unconfigured sysprof,
      ** so we cannot guarantee cleaning up resources in this case.
      */
      sp->on_stop(opt->ctx, opt->buf);
    }
    return status;
  }

  sp->state = SPS_PROFILE;

  if (stream_is_needed(sp)) {
    sysprof_clock_start(sp);
    stream_prologue(sp);
    if (LJ_UNLIKELY(lj_wbuf_test_flag(&sp->out, STREAM_ERRIO|STREAM_STOP))) {
      /* on_stop call may change errno value. */
      const int saved_errno = lj_wbuf_errno(&sp->out);
      /* The writer may have cleared out.buf. */
      sp->on_stop(opt->ctx, sp->out.buf);
      lj_wbuf_terminate(&sp->out);
      sp->state = SPS_IDLE;
      sp->g = NULL;
#if LJ_TARGET_WINDOWS
      if (sp->thread_handle != NULL) {
	CloseHandle(sp->thread_handle);
	sp->thread_handle = NULL;
      }
#endif
      errno = saved_errno;
      return PROFILE_ERRIO;
    }
  }

#if LJ_TARGET_WINDOWS
  if (stream_is_needed(sp)) {
    /*
    ** If the allocation fails the writer simply keeps writing in place:
    ** deferring is an optimisation, not a requirement.
    */
    sp->prologue_c_pending = 1;
    sp->own_buf = (uint8_t *)malloc(sp->opt.len);
    /* Touch the buffer now: its page faults must not hit the frozen window. */
    if (sp->own_buf != NULL)
      memset(sp->own_buf, 0, sp->opt.len);
    sp->spare_buf = sp->own_buf;
    sp->pending_buf = NULL;
    sp->pending_len = 0;
    sp->out.writer = sysprof_deferred_writer;
  }
#endif

#if LJ_TARGET_WINDOWS
  /* Frames of the interpreter are recognised by these entries. */
  sp->nvm_func = lj_symtab_vm_functions(sp->vm_func,
					(int)(sizeof(sp->vm_func) /
					      sizeof(sp->vm_func[0])));
#endif
  if (stream_is_needed(sp))
    sysprof_collect_mcode(sp);

  sp->timer.opt.interval_msec = (int)opt->interval;
  sp->timer.opt.handler = sysprof_signal_handler;
#if LJ_TARGET_WINDOWS
  sp->timer.opt.startup = sysprof_startup;
#endif
  lj_profile_timer_start(&sp->timer);
#if LJ_TARGET_WINDOWS
  if (!sp->timer.thread) {
    sp->saved_errno = EAGAIN;
    sp->state = SPS_HALT;
    return lj_sysprof_stop(L);
  }
#endif
  return PROFILE_SUCCESS;
}

int lj_sysprof_stop(lua_State *L)
{
  struct sysprof *sp = &sysprof;
  global_State *g = sp->g;
  struct lj_wbuf *out = &sp->out;

  if (SPS_IDLE == sp->state)
    return PROFILE_ERRRUN;
  else if (G(L) != g)
    return PROFILE_ERRUSE;

  lj_profile_timer_stop(&sp->timer);

#if LJ_TARGET_WINDOWS
  if (sp->thread_handle != NULL) {
    CloseHandle(sp->thread_handle);
    sp->thread_handle = NULL;
  }
  /* The timer thread is joined, so no sample can be in flight. */
  sysprof_drain_stream(sp);
#endif
  sysprof_free_mcode(sp);

  sp->g = NULL;
  if (SPS_HALT == sp->state) {
    /* Release the caller's resources even if the writer stopped early. */
    int saved_errno = sp->saved_errno;
    if (stream_is_needed(sp)) {
      sp->on_stop(sp->opt.ctx, out->buf);
      lj_wbuf_terminate(out);
    }
    sp->state = SPS_IDLE;
#if LJ_TARGET_WINDOWS
    sysprof_release_stream(sp);
#endif
    errno = saved_errno;
    return PROFILE_ERRIO;
  }

  sp->state = SPS_IDLE;

  if (stream_is_needed(sp)) {
    int cb_status = 0;

    stream_epilogue(sp);
    lj_wbuf_flush(out);

    cb_status = sp->on_stop(sp->opt.ctx, out->buf);
    if (LJ_UNLIKELY(lj_wbuf_test_flag(out, STREAM_ERRIO | STREAM_STOP)) ||
        cb_status != 0) {
      errno = lj_wbuf_errno(out);
      lj_wbuf_terminate(out);
#if LJ_TARGET_WINDOWS
      sysprof_release_stream(sp);
#endif
      return PROFILE_ERRIO;
    }

    lj_wbuf_terminate(out);
  }

#if LJ_TARGET_WINDOWS
  sysprof_release_stream(sp);
#endif
  return PROFILE_SUCCESS;
}

int lj_sysprof_report(struct luam_Sysprof_Counters *counters)
{
  const struct sysprof *sp = &sysprof;
  if (sp->state != SPS_IDLE)
    return PROFILE_ERRUSE;
  memcpy(counters, &sp->counters, sizeof(sp->counters));
  return PROFILE_SUCCESS;
}

void lj_sysprof_add_proto(global_State *g, const struct GCproto *pt)
{
  struct sysprof *sp = &sysprof;

  if (sp->state != SPS_PROFILE || sp->g != g || !stream_is_needed(sp))
    return;
#if LJ_TARGET_WINDOWS
  /* The profiler thread still owns the stream while it dumps the C symbols. */
  if (sp->prologue_c_pending)
    return;
#endif

  /*
  ** XXX: Avoid sampling during the symtab extension. That shouldn't have any
  ** significant effect on profile precision, but if it does, it's better to
  ** implement an async-safe queue for the symtab events.
  */
  sp->state = SPS_IDLE;
  lj_wbuf_addbyte(&sp->out, LJP_SYMTAB_LFUNC_EVENT);
  lj_symtab_dump_proto(&sp->out, pt);
  sp->state = SPS_PROFILE;
}

#if LJ_HASJIT
void lj_sysprof_add_trace(global_State *g, const struct GCtrace *tr)
{
  struct sysprof *sp = &sysprof;
  lj_symtab_trace_iv *iv = NULL;
  int indexed, niv;

  if (sp->state != SPS_PROFILE || sp->g != g || !stream_is_needed(sp))
    return;

  niv = lj_symtab_trace_intervals(tr, &iv);
#if LJ_TARGET_WINDOWS
  if (sp->prologue_c_pending) {
    profile_lock(sp);
    if (sp->prologue_c_pending) {
      if (sysprof_add_mcode(sp, tr, iv, (uint32_t)niv))
        sp->mcode[tr->traceno].pending = 1;
      else
        free(iv);
      profile_unlock(sp);
      return;
    }
    profile_unlock(sp);
    if (sp->state != SPS_PROFILE) { free(iv); return; }
  }
#endif
  /* The sampler checks this state after suspending the VM. The table and
  ** its intervals may be moved or freed only while it cannot read them. */
  sp->state = SPS_IDLE;
  indexed = sysprof_add_mcode(sp, tr, iv, (uint32_t)niv);
  lj_wbuf_addbyte(&sp->out, LJP_SYMTAB_TRACE_EVENT);
  lj_symtab_dump_trace(&sp->out, tr, iv, niv);
  if (!indexed) free(iv);
  sp->state = SPS_PROFILE;
}

void lj_sysprof_del_trace(global_State *g, const struct GCtrace *tr)
{
  struct sysprof *sp = &sysprof;
  uint32_t id = tr->traceno;
  if (sp->state == SPS_PROFILE && sp->g == g && id < sp->mcode_cap) {
    struct sysprof_mcode *mc = &sp->mcode[id];
    /* Serialize retirement with the one-time Windows prologue handoff. */
    profile_lock(sp);
    if (sp->state == SPS_PROFILE && mc->start == (uintptr_t)tr->mcode) {
      sp->state = SPS_IDLE;
      free(mc->iv);
      memset(mc, 0, sizeof(*mc));
      sp->state = SPS_PROFILE;
    }
    profile_unlock(sp);
  }
}
#endif /* LJ_HASJIT */

#else /* LJ_HASSYSPROF */

int lj_sysprof_set_writer(luam_Sysprof_writer writer) {
  UNUSED(writer);
  return PROFILE_ERRUSE;
}

int lj_sysprof_set_on_stop(luam_Sysprof_on_stop on_stop) {
  UNUSED(on_stop);
  return PROFILE_ERRUSE;
}

int lj_sysprof_set_backtracer(luam_Sysprof_backtracer backtracer) {
  UNUSED(backtracer);
  return PROFILE_ERRUSE;
}

int lj_sysprof_start(lua_State *L, const struct luam_Sysprof_Options *opt)
{
  UNUSED(L);
  return PROFILE_ERRUSE;
}

int lj_sysprof_stop(lua_State *L)
{
  UNUSED(L);
  return PROFILE_ERRUSE;
}

int lj_sysprof_report(struct luam_Sysprof_Counters *counters)
{
  UNUSED(counters);
  return PROFILE_ERRUSE;
}

void lj_sysprof_add_proto(global_State *g, const struct GCproto *pt)
{
  UNUSED(g);
  UNUSED(pt);
}

#if LJ_HASJIT
void lj_sysprof_add_trace(global_State *g, const struct GCtrace *tr)
{
  UNUSED(g);
  UNUSED(tr);
}

void lj_sysprof_del_trace(global_State *g, const struct GCtrace *tr)
{
  UNUSED(g);
  UNUSED(tr);
}
#endif /* LJ_HASJIT */

#endif /* LJ_HASSYSPROF */
