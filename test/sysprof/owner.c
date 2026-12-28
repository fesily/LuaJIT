/* Linux. Exercise the public sysprof API with two independent Lua states. */
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include "lauxlib.h"
#include "lualib.h"
#include "lmisclib.h"

static uint8_t buf[512];
static int stops;
static volatile sig_atomic_t fail;

static size_t write_sample(const void **data, size_t len, void *ctx)
{
  (void)ctx;
  if (fail) {
    *data = NULL;  /* Same stop request as the default file writer. */
    errno = EIO;
    return 0;
  }
  return len;
}

static int stopped(void *ctx, uint8_t *data)
{
  assert(ctx == &stops && data == (fail ? NULL : buf));
  stops++;
  return 0;
}

int main(void)
{
  lua_State *a = luaL_newstate(), *b = luaL_newstate();
  struct luam_Sysprof_Options opt = {
    LUAM_SYSPROF_CALLGRAPH, 60000, buf, sizeof(buf), &stops
  };
  struct luam_Sysprof_Counters counters;
  int i;
  assert(a && b);
  luaL_openlibs(a);
  luaL_openlibs(b);
  assert(luaM_sysprof_set_backtracer(NULL) == PROFILE_SUCCESS);
  assert(luaM_sysprof_set_writer(write_sample) == PROFILE_SUCCESS);
  assert(luaM_sysprof_set_on_stop(stopped) == PROFILE_SUCCESS);
  assert(luaM_sysprof_start(a, &opt) == PROFILE_SUCCESS);
  assert(luaM_sysprof_stop(b) == PROFILE_ERRUSE);
  assert(luaL_dostring(b, "for i=1,10000 do end jit.flush()") == 0);
  assert(luaL_dostring(a, "for i=1,10000 do end") == 0);
  lua_close(a);  /* No explicit stop. */
  assert(stops == 1 && luaM_sysprof_report(&counters) == PROFILE_SUCCESS);

  assert(luaM_sysprof_start(b, &opt) == PROFILE_SUCCESS);
  fail = 1;
  for (i = 0; i < 128; i++) raise(SIGPROF);
  assert(luaM_sysprof_stop(b) == PROFILE_ERRIO && errno == EIO);
  assert(stops == 2);
  assert(luaM_sysprof_report(&counters) == PROFILE_SUCCESS);
  assert(counters.samples > 0 && counters.samples < 128);
  fail = 0;
  assert(luaM_sysprof_start(b, &opt) == PROFILE_SUCCESS);
  assert(luaM_sysprof_stop(b) == PROFILE_SUCCESS);
  lua_close(b);
  assert(stops == 3);
  puts("sysprof owner: ok");
  return 0;
}
