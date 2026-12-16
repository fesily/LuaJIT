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

#include "profiler/01_core_platform.inc"
#include "profiler/02_hooks_zone_gc_jit.inc"
#include "profiler/03_samplers_lifecycle.inc"
#include "profiler/04_writers.inc"
#include "profiler/05_lua_api.inc"
