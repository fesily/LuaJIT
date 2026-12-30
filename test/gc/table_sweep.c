/* Exercise the linked collector. Build from the repo root:
** cc -Isrc -DLJ_OPT_TABLE_SWEEP=1 test/gc/table_sweep.c src/libluajit.a -lm -ldl
*/
#undef NDEBUG  /* Keep the checks active in Release builds. */
#include <assert.h>
#include "lj_gc.h"
#include "lj_dispatch.h"
#include "lauxlib.h"

enum { SWEEP_BATCH = 40 };

static unsigned pending(global_State *g)
{
  TabSweep *s = &G2GG(g)->ts;
  GCobj *o;
  unsigned i, n = 0;
  for (o = gcref(*mref(g->gc.sweep, GCRef)); o; o = gcnext(o)) n++;
  for (i = 0; i < LJ_TAB_CHAINS; i++) {
    if (!(s->active & (1u << i))) continue;
    for (o = gcref(*s->pos[i]); o; o = gcnext(o)) {
      assert(o->gch.gct == ~LJ_TTAB);
      n++;
    }
  }
  return n;
}

static void run(int stepmul, unsigned batch)
{
  lua_State *L = luaL_newstate();
  global_State *g;
  unsigned i, left;
  assert(L);
  g = G(L);
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_gc(L, LUA_GCSETSTEPMUL, 1);
  lua_gc(L, LUA_GCSTOP, 0);
  lua_createtable(L, 128, 0);
  for (i = 0; i < 513; i++) {
    lua_newtable(L);
    lua_pop(L, 1);
  }
  /* One string chain per step, so we stop at the start of object sweep. */
  while (g->gc.state != GCSsweep) lua_gc(L, LUA_GCSTEP, 0);
  assert(G2GG(g)->ts.active == (1u << 17)-1);
  left = pending(g);
  assert(left >= 514);
  lua_gc(L, LUA_GCSETSTEPMUL, stepmul);
  while (g->gc.state == GCSsweep) {
    lua_gc(L, LUA_GCSTEP, 0);
    lua_gc(L, LUA_GCSTOP, 0);  /* No implicit steps during insertion. */
    left = left > batch ? left-batch : 0;
    assert(pending(g) == left);
    if (left) {
      /* New objects must stay behind the cursor, even on all-dead lanes. */
      for (i = 1; i <= 34; i++) {
        lua_newtable(L);
        lua_pushinteger(L, i);
        lua_rawseti(L, -2, 1);
        lua_rawseti(L, -2, i);
      }
      assert(pending(g) == left);
    }
  }
  assert(left == 0);
  lua_gc(L, LUA_GCCOLLECT, 0);
  for (i = 1; i <= 34; i++) {
    lua_rawgeti(L, -1, i);
    lua_rawgeti(L, -1, 1);
    assert(lua_tointeger(L, -1) == (int)i);
    lua_pop(L, 2);
  }
  lua_close(L);
}

int main(void)
{
  /* Each stepmul unit buys 10 work units. A 40-object slice costs 400.
  ** Check both sides of the point where a second slice starts. */
  run(1, SWEEP_BATCH);
  run(40, SWEEP_BATCH);
  run(41, 2 * SWEEP_BATCH);
  return 0;
}
