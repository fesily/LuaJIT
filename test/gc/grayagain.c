/*
** From the repository root with a clean src directory:
** flags="-DLJ_OPT_GC_GRAYAGAIN=1 -DLUA_USE_ASSERT"
** make -C src BUILDMODE=static XCFLAGS="$flags"
** cc -Isrc $flags test/gc/grayagain.c src/libluajit.a -lm -ldl -o check-gray
** ./check-gray && ./check-gray off
*/
#include <stdio.h>
#include "lj_gc.h"
#include "lualib.h"
#include "lauxlib.h"

#if !LJ_OPT_GC_GRAYAGAIN
#error "Build this test and the VM with LJ_OPT_GC_GRAYAGAIN=1"
#endif

/* A single small work allowance makes both propagation passes observable
** independently of the host clock. Stop automatic steps between observations. */
static int step(lua_State *L)
{
  global_State *g = G(L);
  luaL_checktype(L, 1, LUA_TTABLE);
  lj_gc_step(L);
  lua_gc(L, LUA_GCSTOP, 0);
  lua_pushboolean(L, g->gc.state == GCSpause);
  lua_pushboolean(L, g->gc.state == GCSpropagate);
  lua_pushboolean(L, g->gc.remarked);
  lua_pushboolean(L, isblack(gcV(L->base)));
  return 4;
}

int main(int argc, char **argv)
{
  lua_State *L = luaL_newstate();
  int rc;
  (void)argv;
  if (!L) return 1;
  luaL_openlibs(L);
  lua_register(L, "gcstep", step);
  lua_gc(L, LUA_GCSETSTEPMUL, 1);
  lua_gc(L, LUA_GCSTOP, 0);
  rc = (argc > 1 && luaL_dostring(L, "jit.off()")) ||
       luaL_dofile(L, "test/gc/grayagain.lua");
  if (rc) fprintf(stderr, "%s\n", lua_tostring(L, -1));
  lua_close(L);
  return rc;
}
