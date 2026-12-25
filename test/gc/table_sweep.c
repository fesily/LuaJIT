/* Exercise the private single-step collector. Build from the repo root:
** cc -Isrc -DLJ_OPT_TABLE_SWEEP=1 test/gc/table_sweep.c src/libluajit.a -lm -ldl
*/
#include <assert.h>
#include "lj_gc.c"
#include "lauxlib.h"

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

int main(void)
{
  lua_State *L = luaL_newstate();
  global_State *g;
  unsigned i, left;
  assert(L);
  g = G(L);
  lj_gc_fullgc(L);
  lua_gc(L, LUA_GCSTOP, 0);
  lua_createtable(L, 128, 0);
  for (i = 0; i < 513; i++) {
    lua_newtable(L);
    lua_pop(L, 1);
  }
  while (g->gc.state != GCSsweep) gc_onestep(L);
  assert(G2GG(g)->ts.active == (1u << 17)-1);
  left = pending(g);
  assert(left >= 514);
  while (g->gc.state == GCSsweep) {
    size_t cost = gc_onestep(L);
    assert(cost == GCSWEEPCOST*GCSWEEPMAX);
    left = left > GCSWEEPMAX ? left-GCSWEEPMAX : 0;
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
  lj_gc_fullgc(L);
  for (i = 1; i <= 34; i++) {
    lua_rawgeti(L, -1, i);
    lua_rawgeti(L, -1, 1);
    assert(lua_tointeger(L, -1) == (int)i);
    lua_pop(L, 2);
  }
  lua_close(L);
  return 0;
}
