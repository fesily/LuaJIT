/*
** Low-overhead profiling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_profile_c
#define LUA_CORE

#include "lj_obj.h"

#if LJ_HASPROFILE

#include "lj_buf.h"
#include "lj_frame.h"
#include "lj_debug.h"
#include "lj_dispatch.h"
#if LJ_HASJIT
#include "lj_jit.h"
#include "lj_trace.h"
#endif
#include "lj_profile.h"
#if defined(STARVEJIT) && LJ_HASJIT
#include "sj_profiler.h"
#endif

#include "luajit.h"

#if LJ_PROFILE_SIGPROF

#include <sys/time.h>
#include <signal.h>
#define profile_lock(ps)	UNUSED(ps)
#define profile_unlock(ps)	UNUSED(ps)

#elif LJ_PROFILE_PTHREAD

#include <pthread.h>
#include <time.h>
#if LJ_TARGET_PS3
#include <sys/timer.h>
#endif
#define profile_lock(ps)	pthread_mutex_lock(&ps->lock)
#define profile_unlock(ps)	pthread_mutex_unlock(&ps->lock)

#elif LJ_PROFILE_WTHREAD

#define WIN32_LEAN_AND_MEAN
#if LJ_TARGET_XBOX360
#include <xtl.h>
#include <xbox.h>
#else
#include <windows.h>
#endif
typedef unsigned int (WINAPI *WMM_TPFUNC)(unsigned int);
#define profile_lock(ps)	EnterCriticalSection(&ps->lock)
#define profile_unlock(ps)	LeaveCriticalSection(&ps->lock)

#endif

/* Profiler state. */
typedef struct ProfileState {
  global_State *g;		/* VM state that started the profiler. */
  luaJIT_profile_callback cb;	/* Profiler callback. */
  void *data;			/* Profiler callback data. */
  SBuf sb;			/* String buffer for stack dumps. */
  int interval;			/* Sample interval in milliseconds. */
#ifdef STARVEJIT
  int interval_us;		/* Sample interval in microseconds (if > 0). */
  int raw_vmstate;		/* Raw g->vmstate (TraceNo >= 0 or ~LJ_VMST_*). */
  sj_profile_tick_fn tick_hook;	/* Optional async timer-thread tick hook. */
#endif
  int samples;			/* Number of samples for next callback. */
  int vmstate;			/* VM state when profile timer triggered. */
#if LJ_PROFILE_SIGPROF
  struct sigaction oldsa;	/* Previous SIGPROF state. */
#elif LJ_PROFILE_PTHREAD
  pthread_mutex_t lock;		/* g->hookmask update lock. */
  pthread_t thread;		/* Timer thread. */
  int thread_started;		/* Non-zero if pthread_create succeeded. */
  int abort;			/* Abort timer thread. */
#elif LJ_PROFILE_WTHREAD
#if LJ_TARGET_WINDOWS
  HINSTANCE wmm;		/* WinMM library handle. */
  WMM_TPFUNC wmm_tbp;		/* WinMM timeBeginPeriod function. */
  WMM_TPFUNC wmm_tep;		/* WinMM timeEndPeriod function. */
#endif
  CRITICAL_SECTION lock;	/* g->hookmask update lock. */
  HANDLE thread;		/* Timer thread. */
  int abort;			/* Abort timer thread. */
#endif
} ProfileState;

/* Sadly, we have to use a static profiler state.
**
** The SIGPROF variant needs a static pointer to the global state, anyway.
** And it would be hard to extend for multiple threads. You can still use
** multiple VMs in multiple threads, but only profile one at a time.
*/
static ProfileState profile_state;

#ifdef STARVEJIT
void lj_profile_set_tick_hook(sj_profile_tick_fn fn)
{
  __atomic_store_n(&profile_state.tick_hook, fn, __ATOMIC_RELEASE);
}

int lj_profile_last_vmstate(void)
{
  return profile_state.raw_vmstate;
}
#endif

/* Default sample interval in milliseconds. */
#define LJ_PROFILE_INTERVAL_DEFAULT	10

/* -- Profiler/hook interaction ------------------------------------------- */

#if !LJ_PROFILE_SIGPROF
void LJ_FASTCALL lj_profile_hook_enter(global_State *g)
{
  ProfileState *ps = &profile_state;
  if (ps->g) {
    profile_lock(ps);
    hook_enter(g);
    profile_unlock(ps);
  } else {
    hook_enter(g);
  }
}

void LJ_FASTCALL lj_profile_hook_leave(global_State *g)
{
  ProfileState *ps = &profile_state;
  if (ps->g) {
    profile_lock(ps);
    hook_leave(g);
    profile_unlock(ps);
  } else {
    hook_leave(g);
  }
}

int lj_profile_lock(void)
{
  ProfileState *ps = &profile_state;
  if (ps->g) {
    profile_lock(ps);
    return 1;
  } else {
    return 0;
  }
}

void lj_profile_unlock(void)
{
  ProfileState *ps = &profile_state;
  profile_unlock(ps);
}
#endif

/* -- Profile callbacks --------------------------------------------------- */

/* Callback from profile hook (HOOK_PROFILE already cleared). */
void LJ_FASTCALL lj_profile_interpreter(lua_State *L)
{
  ProfileState *ps = &profile_state;
  global_State *g = G(L);
  uint8_t mask;
  profile_lock(ps);
  mask = (g->hookmask & ~HOOK_PROFILE);
  if (!(mask & HOOK_VMEVENT)) {
    int samples = ps->samples;
    ps->samples = 0;
    g->hookmask = HOOK_VMEVENT;
    lj_dispatch_update(g, 1);
    profile_unlock(ps);
    ps->cb(ps->data, L, samples, ps->vmstate);  /* Invoke user callback. */
    profile_lock(ps);
    mask |= (g->hookmask & HOOK_PROFILE);
  }
  g->hookmask = mask;
  lj_dispatch_update(g, 1);
  profile_unlock(ps);
}

/* Trigger profile hook. Asynchronous call from OS-specific profile timer. */
static void profile_trigger(ProfileState *ps)
{
  global_State *g;
  uint8_t mask;
#ifdef STARVEJIT
  int st_snap = ~LJ_VMST_C;
  sj_profile_tick_fn thook = NULL;
  int arm_lua = 1;
#endif
  profile_lock(ps);
  g = ps->g;
  if (!g) {
    profile_unlock(ps);
    return;
  }
#ifdef STARVEJIT
  st_snap = g->vmstate;
  thook = __atomic_load_n(&ps->tick_hook, __ATOMIC_ACQUIRE);
  if (thook) arm_lua = thook(g, st_snap);
  if (!arm_lua) {
    profile_unlock(ps);
    return;
  }
#endif
  ps->samples++;  /* Always increment number of samples. */
  mask = g->hookmask;
  if (!(mask & (HOOK_PROFILE|HOOK_VMEVENT|HOOK_GC))) {  /* Set profile hook. */
    int st = g->vmstate;
#ifdef STARVEJIT
    if (st >= 0 && __atomic_load_n(&g->sj_in_jit_ccall, __ATOMIC_RELAXED) != 0)
      st = ~LJ_VMST_C;
    ps->raw_vmstate = st;
#endif
    ps->vmstate = st >= 0 ? 'N' :
		  st == ~LJ_VMST_INTERP ? 'I' :
		  st == ~LJ_VMST_C ? 'C' :
		  st == ~LJ_VMST_GC ? 'G' : 'J';
    g->hookmask = (mask | HOOK_PROFILE);
    lj_dispatch_update(g, 1);
  }
  profile_unlock(ps);
}

/* -- OS-specific profile timer handling ---------------------------------- */

#if LJ_PROFILE_SIGPROF

/* SIGPROF handler. */
static void profile_signal(int sig)
{
  UNUSED(sig);
  profile_trigger(&profile_state);
}

/* Start profiling timer. */
static void profile_timer_start(ProfileState *ps)
{
  int interval = ps->interval;
  struct itimerval tm;
  struct sigaction sa;
  tm.it_value.tv_sec = tm.it_interval.tv_sec = interval / 1000;
  tm.it_value.tv_usec = tm.it_interval.tv_usec = (interval % 1000) * 1000;
  setitimer(ITIMER_PROF, &tm, NULL);
#if LJ_TARGET_QNX
  sa.sa_flags = 0;
#else
  sa.sa_flags = SA_RESTART;
#endif
  sa.sa_handler = profile_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGPROF, &sa, &ps->oldsa);
}

/* Stop profiling timer. */
static void profile_timer_stop(ProfileState *ps)
{
  struct itimerval tm;
  tm.it_value.tv_sec = tm.it_interval.tv_sec = 0;
  tm.it_value.tv_usec = tm.it_interval.tv_usec = 0;
  setitimer(ITIMER_PROF, &tm, NULL);
  sigaction(SIGPROF, &ps->oldsa, NULL);
}

#elif LJ_PROFILE_PTHREAD

/* POSIX timer thread. */
static void *profile_thread(ProfileState *ps)
{
#if !LJ_TARGET_PS3
  struct timespec ts;
#ifdef STARVEJIT
  int us = ps->interval_us > 0 ? ps->interval_us : ps->interval * 1000;
  ts.tv_sec = us / 1000000;
  ts.tv_nsec = (us % 1000000) * 1000L;
#else
  int interval = ps->interval;
  ts.tv_sec = interval / 1000;
  ts.tv_nsec = (interval % 1000) * 1000000;
#endif
#else
  int interval = ps->interval;
#endif
  while (1) {
#if LJ_TARGET_PS3
    sys_timer_usleep(interval * 1000);
#else
    nanosleep(&ts, NULL);
#endif
    if (__atomic_load_n(&ps->abort, __ATOMIC_ACQUIRE)) break;
    profile_trigger(ps);
  }
  return NULL;
}

/* Start profiling timer thread. */
static void profile_timer_start(ProfileState *ps)
{
  pthread_mutex_init(&ps->lock, 0);
  __atomic_store_n(&ps->abort, 0, __ATOMIC_RELEASE);
  ps->thread_started = (pthread_create(&ps->thread, NULL,
                        (void *(*)(void *))profile_thread, ps) == 0);
}

/* Stop profiling timer thread. */
static void profile_timer_stop(ProfileState *ps)
{
  __atomic_store_n(&ps->abort, 1, __ATOMIC_RELEASE);
  if (ps->thread_started) {
    pthread_join(ps->thread, NULL);
    ps->thread_started = 0;
  }
  pthread_mutex_destroy(&ps->lock);
}

#elif LJ_PROFILE_WTHREAD

/* Windows timer thread. */
static DWORD WINAPI profile_thread(void *psx)
{
  ProfileState *ps = (ProfileState *)psx;
  int interval = ps->interval;
#ifdef STARVEJIT
  if (ps->interval_us > 0) {
    interval = (ps->interval_us + 999) / 1000;
    if (interval < 1) interval = 1;
  }
#endif
#if LJ_TARGET_WINDOWS && !LJ_TARGET_UWP
  if (ps->wmm_tbp) ps->wmm_tbp(interval);
#endif
  while (1) {
    Sleep(interval);
    if (__atomic_load_n(&ps->abort, __ATOMIC_ACQUIRE)) break;
    profile_trigger(ps);
  }
#if LJ_TARGET_WINDOWS && !LJ_TARGET_UWP
  if (ps->wmm_tep) ps->wmm_tep(interval);
#endif
  return 0;
}

/* Start profiling timer thread. */
static void profile_timer_start(ProfileState *ps)
{
#if LJ_TARGET_WINDOWS && !LJ_TARGET_UWP
  if (!ps->wmm) {  /* Load WinMM library on-demand. */
    ps->wmm = LJ_WIN_LOADLIBA("winmm.dll");
    if (ps->wmm) {
      ps->wmm_tbp = (WMM_TPFUNC)GetProcAddress(ps->wmm, "timeBeginPeriod");
      ps->wmm_tep = (WMM_TPFUNC)GetProcAddress(ps->wmm, "timeEndPeriod");
      if (!ps->wmm_tbp || !ps->wmm_tep) {
	ps->wmm = NULL;
	ps->wmm_tbp = NULL;
	ps->wmm_tep = NULL;
      }
    }
  }
#endif
  InitializeCriticalSection(&ps->lock);
  __atomic_store_n(&ps->abort, 0, __ATOMIC_RELEASE);
  ps->thread = CreateThread(NULL, 0, profile_thread, ps, 0, NULL);
}

/* Stop profiling timer thread. */
static void profile_timer_stop(ProfileState *ps)
{
  __atomic_store_n(&ps->abort, 1, __ATOMIC_RELEASE);
  if (ps->thread) {
    WaitForSingleObject(ps->thread, INFINITE);
    CloseHandle(ps->thread);
    ps->thread = NULL;
  }
  DeleteCriticalSection(&ps->lock);
}

#endif

/* -- Public profiling API ------------------------------------------------ */

/* Start profiling. */
LUA_API void luaJIT_profile_start(lua_State *L, const char *mode,
				  luaJIT_profile_callback cb, void *data)
{
  ProfileState *ps = &profile_state;
  int interval = LJ_PROFILE_INTERVAL_DEFAULT;
#ifdef STARVEJIT
  int interval_us = 0;
#endif
  while (*mode) {
    int m = *mode++;
    switch (m) {
    case 'i':
      interval = 0;
      while (*mode >= '0' && *mode <= '9')
	interval = interval * 10 + (*mode++ - '0');
      if (interval <= 0) interval = 1;
      break;
#ifdef STARVEJIT
    case 'u':
      interval_us = 0;
      while (*mode >= '0' && *mode <= '9')
	interval_us = interval_us * 10 + (*mode++ - '0');
      if (interval_us < 100) interval_us = 100;
      interval = (interval_us + 999) / 1000;
      break;
#endif
#if LJ_HASJIT
    case 'l': case 'f':
      L2J(L)->prof_mode = m;
#ifdef STARVEJIT
      if (LJ_UNLIKELY(sj_prof_vm_flag))
	sj_prof_set_flush_reason(L2J(L), SJ_PROF_FLUSH_PROFILE);
#endif
      lj_trace_flushall(L);
      break;
#endif
    default:  /* Ignore unknown mode chars. */
      break;
    }
  }
  if (ps->g) {
    luaJIT_profile_stop(L);
    if (ps->g) return;  /* Profiler in use by another VM. */
  }
  ps->interval = interval;
#ifdef STARVEJIT
  ps->interval_us = interval_us;
  ps->raw_vmstate = ~LJ_VMST_C;
#endif
  ps->cb = cb;
  ps->data = data;
  ps->samples = 0;
  lj_buf_init(L, &ps->sb);
#ifdef STARVEJIT
  /* Publish ps->g on main thread before spawning timer thread (pthread_create
     / CreateThread provides the release barrier for timer thread visibility). */
  ps->g = G(L);
  profile_timer_start(ps);
#else
  ps->g = G(L);
  profile_timer_start(ps);
#endif
}

/* Stop profiling. */
LUA_API void luaJIT_profile_stop(lua_State *L)
{
  ProfileState *ps = &profile_state;
  global_State *g = ps->g;
  if (G(L) == g) {  /* Only stop profiler if started by this VM. */
#ifdef STARVEJIT
    /* Join timer thread BEFORE clearing ps->g, tick_hook, and ps->lock! */
    profile_timer_stop(ps);
    __atomic_store_n(&ps->tick_hook, NULL, __ATOMIC_RELEASE);
    ps->g = NULL;
#else
    ps->g = NULL;
    profile_timer_stop(ps);
#endif
    g->hookmask &= ~HOOK_PROFILE;
    lj_dispatch_update(g, 0);
#if LJ_HASJIT
#ifdef STARVEJIT
    if (G2J(g)->prof_mode) {
      G2J(g)->prof_mode = 0;
      if (LJ_UNLIKELY(sj_prof_vm_flag))
	sj_prof_set_flush_reason(G2J(g), SJ_PROF_FLUSH_PROFILE);
      lj_trace_flushall(L);
    }
#else
    G2J(g)->prof_mode = 0;
    lj_trace_flushall(L);
#endif
#endif
    lj_buf_free(g, &ps->sb);
    ps->sb.w = ps->sb.e = NULL;
  }
}

/* Return a compact stack dump. */
LUA_API const char *luaJIT_profile_dumpstack(lua_State *L, const char *fmt,
					     int depth, size_t *len)
{
  ProfileState *ps = &profile_state;
  SBuf *sb = &ps->sb;
  setsbufL(sb, L);
  lj_buf_reset(sb);
  lj_debug_dumpstack(L, sb, fmt, depth);
  *len = (size_t)sbuflen(sb);
  return sb->b;
}

#endif
