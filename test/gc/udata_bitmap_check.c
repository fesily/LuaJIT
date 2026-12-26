/*
** From repository root, using a clean src directory:
** make -C src BUILDMODE=static XCFLAGS="-DLJ_OPT_UDATA_BITMAP=1 -DLUA_USE_ASSERT"
** cc -Isrc -DLJ_OPT_UDATA_BITMAP=1 test/gc/udata_bitmap_check.c src/libluajit.a -lm -ldl -o check-ud
** ./check-ud && ./check-ud off
*/
#include <stdio.h>
#include "lj_gc.h"
#include "lj_udata.h"
#include "lualib.h"
#include "lauxlib.h"

/* Fill the head block, then fail each allocation on the next insertion.
** A reserved but empty block must survive the error and remain reusable. */
static lua_Alloc allocf;
static void *allocdata;
static size_t fail_size;

static void *fail_once(void *ud, void *p, size_t old, size_t size)
{
  (void)ud;
  if (!p && size && size == fail_size) {
    fail_size = 0;
    return NULL;
  }
  return allocf(allocdata, p, old, size);
}

static int allocate(lua_State *L)
{
  lua_newuserdata(L, 123);
  return 1;
}

static int test_oom(lua_State *L)
{
  global_State *g = G(L);
  UDBlock *b;
  int i;
  lua_gc(L, LUA_GCSTOP, 0);
  do {
    lua_newuserdata(L, 1);
    lua_pop(L, 1);
    b = mref(g->gc.udblocks, UDBlock);
  } while (b->top != 64);
  for (i = 0; i < 2; i++) {
    int rc;
    lua_pushcfunction(L, allocate);
    allocf = lua_getallocf(L, &allocdata);
    fail_size = i ? sizeof(GCudata) + 123 : sizeof(UDBlock);
    lua_setallocf(L, fail_once, NULL);
    rc = lua_pcall(L, 0, 1, 0);
    lua_setallocf(L, allocf, allocdata);
    if (rc != LUA_ERRMEM || fail_size) return 1;
    lua_pop(L, 1);
    if (!i && mref(g->gc.udblocks, UDBlock) != b) return 1;
  }
  b = mref(g->gc.udblocks, UDBlock);
  if (!b || b->top || b->active || b->pending) return 1;
  lua_newuserdata(L, 123);
  lua_pop(L, 1);
  if (b->top != 1 || b->active != 1 || b->pending != 1) return 1;
  lua_gc(L, LUA_GCCOLLECT, 0);
  return 0;
}

static int closed;
static int onclose(lua_State *L)
{
  (void)L;
  closed++;
  return 0;
}

/* Walk both structures in lockstep. The links include the head sentinel
** and can be changed by allocation, finalization or incremental sweep. */
static int audit(lua_State *L)
{
  global_State *g = G(L);
  GCRef *p = &mainthread(g)->nextgc;
  UDBlock *b;
  int count = 0;
  for (b = mref(g->gc.udblocks, UDBlock); b; b = b->older) {
    uint64_t bits = b->active;
    if (b->pending & ~bits) return luaL_error(L, "stale candidate bit");
    while (bits) {
      unsigned idx = lj_fls64(bits);
      GCudata *ud;
      while (gcref(*p) && (gcref(*p)->gch.marked & LJ_GC_FINALIZED))
	p = &gcref(*p)->gch.nextgc;
      if (!gcref(*p) || p != b->link[idx])
	return luaL_error(L, "wrong predecessor");
      ud = gco2ud(gcref(*p));
      if (mref(ud->udblock, UDBlock) != b || ud->udslot != idx)
	return luaL_error(L, "incorrect block index");
      bits ^= (uint64_t)1 << idx;
      p = &ud->nextgc;
      count++;
    }
  }
  for (; gcref(*p); p = &gcref(*p)->gch.nextgc)
    if (!(gcref(*p)->gch.marked & LJ_GC_FINALIZED))
      return luaL_error(L, "missing userdata");
  lua_pushinteger(L, count);
  return 1;
}

static int step(lua_State *L)
{
#if LJ_DS_ENABLE_GC_STEP_TIME
  lua_gc(L, LUA_GCSTEPTIME, 1);
  lua_gc(L, LUA_GCSTEP2, 0);
#else
  lua_gc(L, LUA_GCSETSTEPMUL, 1);
  lua_gc(L, LUA_GCSTEP, 0);
#endif
  lua_gc(L, LUA_GCSTOP, 0);
  lua_pushboolean(L, G(L)->gc.state == GCSpropagate);
  return 1;
}

int main(int argc, char **argv)
{
  lua_State *L = luaL_newstate();
  (void)argv;
  if (!L) return 1;
  luaL_openlibs(L);
  if (test_oom(L)) { lua_close(L); return 4; }
  lua_register(L, "audit", audit);
  lua_register(L, "onclose", onclose);
  lua_register(L, "slice", step);
  if (argc > 1 && luaL_dostring(L, "jit.off()")) return 2;
  if (luaL_dofile(L, "test/gc/udata_bitmap.lua")) {
    fprintf(stderr, "%s\n", lua_tostring(L, -1));
    return 3;
  }
  lua_close(L);
  printf("Close callbacks: %d\n", closed);
  return closed != 8193;
}
