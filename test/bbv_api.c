/*
** Public API, error paths and asynchronous hooks for the BBV JIT.
** Link this file with the newly built static library (make test-bbv).
*/

#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

#define check(cond) do { if (!(cond)) { \
  fprintf(stderr, "%s:%d failed check %s\n", __FILE__, __LINE__, #cond); \
  exit(1); \
} } while (0)
#define mode(L, op) luaJIT_setmode((L), 0, LUAJIT_MODE_BBV|LUAJIT_MODE_##op)

static void run(lua_State *L, const char *chunk)
{
  if (luaL_dostring(L, chunk)) {
    fprintf(stderr, "%s\n", lua_tostring(L, -1));
    exit(1);
  }
}

static void state_test(void)
{
  lua_State *L1 = luaL_newstate(), *L2 = luaL_newstate();
  check(L1 && L2);
  luaL_openlibs(L1);
  luaL_openlibs(L2);
  check(mode(L1, ON));
  run(L1, "assert(jit.bbv.status()) "
          "local s=0 for i=1,1000 do s=s+i end "
          "assert(s==500500 and jit.bbv.stats().compiled>0)");
  run(L2, "assert(not jit.bbv.status() and jit.bbv.stats().compiled==0)");
  check(mode(L2, ON));
  check(mode(L1, FLUSH));
  run(L1, "assert(jit.bbv.status() and jit.bbv.stats().mapped==0)");
  check(mode(L1, OFF));
  run(L1, "assert(not jit.bbv.status() and jit.status())");
  lua_close(L1);
  run(L2, "assert(jit.bbv.status())");
  lua_close(L2);
  puts("ok - independent states and public engine API");
}

static void bare_state_test(void)
{
  lua_State *L = luaL_newstate();
  check(L && mode(L, ON));
  run(L, "local s=0 for i=1,2000 do s=s+i end return s");
  check(lua_tointeger(L, -1) == 2001000);
  lua_pop(L, 1);
  luaL_openlibs(L);
  run(L, "assert(jit.bbv.status() and jit.bbv.stats().executed>1000)");
  lua_close(L);
  puts("ok - engine selected before opening the standard libraries");
}

static void tiered_state_test(void)
{
  lua_State *L = luaL_newstate();
  check(L && luaJIT_setmode(L, 0, LUAJIT_MODE_TIERED|LUAJIT_MODE_ON));
  luaL_openlibs(L);
  run(L, "assert(jit.bbv.status() and jit.bbv.stats().tiered) "
         "jit.opt.start('hotloop=56') "
         "local s=0.5 for i=1,10000 do s=s+i end "
         "local st=jit.bbv.stats() assert(s==50005000.5 and "
         "st.executed>0 and st.handoffs>0 and st.promotions>0)");
  check(luaJIT_setmode(L, 0, LUAJIT_MODE_TIERED|LUAJIT_MODE_FLUSH));
  run(L, "local s=jit.bbv.stats() "
         "assert(s.tiered and s.mapped==0 and s.trace_mapped>0)");
  check(luaJIT_setmode(L, 0, LUAJIT_MODE_HYBRID|LUAJIT_MODE_ON));
  run(L, "assert(jit.bbv.stats().hybrid and not jit.bbv.stats().tiered)");
  check(luaJIT_setmode(L, 0, LUAJIT_MODE_HYBRID|LUAJIT_MODE_OFF));
  run(L, "assert(jit.status() and not jit.bbv.status())");
  lua_close(L);
  puts("ok - tiered C API, promotion and independent flush");
}

typedef struct FailAlloc {
  int countdown, failed;
} FailAlloc;

/* Fail exactly one growth. Shrinks and frees must always succeed. */
static void *fail_alloc(void *ud, void *p, size_t oldsize, size_t size)
{
  FailAlloc *a = (FailAlloc *)ud;
  if (!size) { free(p); return NULL; }
  if (size > oldsize && a->countdown && !--a->countdown) {
    a->failed = 1;
    return NULL;
  }
  return realloc(p, size);
}

static void alloc_test(int keepir)
{
  int i, failures = 0;
  for (i = 1; i < 80; i++) {
    FailAlloc a = { 0, 0 };
    lua_State *L = lua_newstate(fail_alloc, &a);
    check(L);
    luaL_openlibs(L);
    check(lua_checkstack(L, 256));
    if (keepir) run(L, "assert(jit.bbv.keepir(true))");
    run(L, "jit.opt.start('hotloop=1') "
           "function sum(n) local s=0 "
           "for i=1,n do if i%2==0 then s=s-i else s=s+i end end "
           "return s end");
    lua_gc(L, LUA_GCSTOP, 0);
    lua_getglobal(L, "sum");
    lua_pushinteger(L, 1000);
    a.countdown = i;
    if (mode(L, ON)) {
      check(lua_pcall(L, 1, 1, 0) == 0 && lua_tointeger(L, -1) == -500);
    } else {
      check(a.failed);
    }
    a.countdown = 0;
    lua_settop(L, 0);
    check(mode(L, ON) && mode(L, FLUSH));
    run(L, "assert(sum(1000)==-500 and jit.bbv.stats().executed>0)");
    if (keepir) run(L, "assert(jit.bbv.ir(sum, 1))");
    lua_close(L);
    if (!a.failed) break;
    failures++;
  }
  check(failures >= 10 && i < 80);
  printf("ok - recovered from %d individual allocation failures%s\n",
         failures, keepir ? " with IR retention" : "");
}

#ifndef _WIN32
static lua_State *volatile running;
static volatile sig_atomic_t fired;
static int restored;

static void interrupt_hook(lua_State *L, lua_Debug *ar)
{
  const char *x, *y;
  lua_sethook(L, NULL, 0, 0);
  x = lua_getlocal(L, ar, 1);
  y = lua_getlocal(L, ar, 2);
  restored = x && y && lua_tonumber(L, -2) > 10 &&
	     lua_tonumber(L, -1) == 2*lua_tonumber(L, -2);
  luaL_error(L, "BBV interrupt");
}

/* lua_sethook is the VM's asynchronous interrupt API. A second alarm is
** a watchdog for a native loop that forgot to poll the hook mask. */
static void interrupt_signal(int sig)
{
  (void)sig;
  if (fired) _exit(2);
  fired = 1;
  lua_sethook(running, interrupt_hook, LUA_MASKCOUNT, 1);
}

static void interrupt_test(int linked)
{
  struct sigaction sa;
  struct itimerval timer = {{3, 0}, {0, 30000}};
  lua_State *L = luaL_newstate();
  check(L);
  luaL_openlibs(L);
  fired = restored = 0;
  run(L, "jit.bbv.on(8)");
  check(luaL_loadstring(L, linked ?
    "local x,y,n=0.75,1.5,1e300 while x<n do x=x+1 y=y+2 end" :
    "local x,y=0.5,1.0 while true do x=x+1 y=x+x end") == 0);
  memset(&sa, 0, sizeof(sa));
  sigemptyset(&sa.sa_mask);
  sa.sa_handler = interrupt_signal;
  running = L;
  check(sigaction(SIGALRM, &sa, NULL) == 0);
  check(setitimer(ITIMER_REAL, &timer, NULL) == 0);
  check(lua_pcall(L, 0, 0, 0) == LUA_ERRRUN);
  memset(&timer, 0, sizeof(timer));
  check(setitimer(ITIMER_REAL, &timer, NULL) == 0);
  check(fired && restored && strstr(lua_tostring(L, -1), "BBV interrupt"));
  lua_pop(L, 1);
  if (linked) run(L, "assert(jit.bbv.stats().forwarded>0)");
  run(L, "assert(jit.bbv.stats().executed>10) "
         "local n=0 for i=1,100 do n=n+i end assert(n==5050)");
  lua_close(L);
  puts(linked ? "ok - asynchronous hook recovered linked blocks" :
       "ok - asynchronous hook interrupted a native loop");
}
#endif

int main(void)
{
  state_test();
  bare_state_test();
  tiered_state_test();
  alloc_test(0);
  alloc_test(1);
#ifndef _WIN32
  interrupt_test(0);
  interrupt_test(1);
#endif
  return 0;
}
