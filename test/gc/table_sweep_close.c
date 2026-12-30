/* Regression: lua_close() while the collector is in the sweep phase, with
** __gc userdata whose finalizer calls collectgarbage(). With table chains the
** main list can be fully swept while GCSsweep is still active; separating the
** userdata then rewrites the link the sweep cursor sits on.
** Build from the repo root (works with and without -DLJ_OPT_TABLE_SWEEP=1):
** cc -Isrc [-DLJ_OPT_TABLE_SWEEP=1] test/gc/table_sweep_close.c src/libluajit.a -lm -ldl
*/
#include <stdio.h>
#include <stdlib.h>
#include "lj_gc.h"
#include "lauxlib.h"

static int calls;

static int fin(lua_State *L)
{
  calls++;
  lua_gc(L, LUA_GCCOLLECT, 0);
  return 0;
}

static void make_ud(lua_State *L, int k)
{
  lua_newuserdata(L, 8);
  lua_newtable(L);
  lua_pushcfunction(L, fin);
  lua_setfield(L, -2, "__gc");
  lua_setmetatable(L, -2);
  lua_pushfstring(L, "ud%d", k);
  lua_insert(L, -2);
  lua_settable(L, LUA_REGISTRYINDEX);
}

/* mode 0: main list fully swept (cursor at its end).
** mode 1: cursor is the nextgc of a userdata that still has userdata after it. */
static void run(int nud, int mode)
{
  lua_State *L = luaL_newstate();
  global_State *g = G(L);
  int k, found = 0;
  unsigned i;
  calls = 0;
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSETSTEPMUL, 1);  /* Stop after each sweep slice. */
  lua_gc(L, LUA_GCSTOP, 0);
  for (k = 0; k < nud; k++) make_ud(L, k);
  for (i = 0; i < 4000; i++) { lua_newtable(L); lua_pop(L, 1); }
  while (g->gc.state != GCSsweep) lua_gc(L, LUA_GCSTEP, 0);
  while (g->gc.state == GCSsweep) {
    GCRef *sw = mref(g->gc.sweep, GCRef);
    if (mode == 0) {
      if (!gcref(*sw)) { found = 1; break; }
    } else {
      GCobj *o;
      for (o = gcref(g->gc.root); o; o = gcnext(o)) {
	if (&o->gch.nextgc == sw) {
	  if (o->gch.gct == ~LJ_TUDATA && gcref(*sw) != NULL) found = 1;
	  break;
	}
      }
      if (found || !gcref(*sw)) break;
    }
    lua_gc(L, LUA_GCSTEP, 0);
  }
#if !LJ_OPT_TABLE_SWEEP
  /* Without table chains the sweep phase ends with the main list. */
  if (!found && mode == 0 && g->gc.state != GCSsweep) found = 1;
#endif
  if (!found) {
    fprintf(stderr, "setup failed: nud=%d mode=%d state=%d\n", nud, mode, g->gc.state);
    exit(1);
  }
  lua_close(L);  /* Hangs here without the fix. */
  if (calls != nud) {
    fprintf(stderr, "nud=%d mode=%d: %d finalizers ran\n", nud, mode, calls);
    exit(1);
  }
  printf("ok nud=%d mode=%d\n", nud, mode);
}

int main(void)
{
  run(2, 0);
  run(3, 0);
#if LJ_OPT_TABLE_SWEEP
  /* Cursor in the middle of the userdata part of the main list. */
  run(200, 1);
#endif
  return 0;
}
