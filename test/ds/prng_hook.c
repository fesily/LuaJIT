/* Host PRNG API. Run the same loop before and after replacing its source. */
#include <stdio.h>
#include <stdlib.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

typedef struct {
  unsigned int value, calls, seeds;
} Source;

static void seed(void *ud, unsigned int value)
{
  Source *s = (Source *)ud;
  s->value = value;
  s->seeds++;
}

static unsigned int draw(void *ud)
{
  Source *s = (Source *)ud;
  s->calls++;
  return s->value;
}

static unsigned int step(void *ud)
{
  Source *s = (Source *)ud;
  s->calls++;
  return s->value++;
}

static void run(lua_State *L, const char *chunk)
{
  if (luaL_dostring(L, chunk)) {
    fprintf(stderr, "%s\n", lua_tostring(L, -1));
    exit(1);
  }
}

int main(int argc, char **argv)
{
  lua_State *L = luaL_newstate(), *B = luaL_newstate();
  Source a = {0, 0, 0}, b = {0, 0, 0};
  lua_PRNG h = {&a, seed, draw};
  CHECK(L && B);
  CHECK(lua_setprng(B, &h));  /* Registration before opening math. */
  luaL_openlibs(L);
  luaL_openlibs(B);
  if (argc > 1 && argv[1][0] == '0') {
    run(L, "if jit then jit.off() end");
  } else {
    run(L, "assert(jit.status()); jit.opt.start('hotloop=5'); jit.flush()");
  }
  run(L, "local r=math.random; function loop() local x=0; "
         "for i=1,10000 do x=x+r() end; return x end; "
         "math.randomseed(123); expected=loop(); math.randomseed(123); "
         "if jit and jit.status() then "
         "util=require('jit.util'); assert(util.traceinfo(1).linktype=='loop'); "
         "mc=util.tracemc(1) end");
  CHECK(a.calls == 0 && a.seeds == 0);
  run(B, "math.randomseed(2147483648); assert(math.random()==0.5)");
  CHECK(lua_setprng(lua_newthread(L), &h));
  lua_pop(L, 1);
  h.ud = &b;  /* Registration copies the descriptor. */
  run(L, "assert(loop()==5000); math.randomseed(-1.75); "
         "assert(math.random()==1-2^-32 and math.random(10)==10 and "
         "math.random(-3,5)==5)");
  CHECK(a.calls == 10004 && a.value == 0xffffffffu && a.seeds == 2);
  run(B, "assert(math.random()==1-2^-32)");
  CHECK(lua_setprng(L, &h));
  h.seed = NULL;
  CHECK(!lua_setprng(L, &h));
  h.seed = seed;
  h.next = NULL;
  CHECK(!lua_setprng(L, &h));
  run(L, "math.randomseed(4294967296); assert(loop()==0); "
         "assert(math.random(10)==1 and math.random(-3,5)==-3); "
         "assert(not pcall(math.randomseed,0/0)); "
         "assert(not pcall(math.randomseed,math.huge))");
  CHECK(b.value == 0 && b.calls == 10002 && b.seeds == 1);
  run(L, "math.randomseed()");
  CHECK(b.seeds == 2 && a.calls == 10005);
  /* Changing the callback must affect a live trace, even with the same ud. */
  h.next = step;
  CHECK(lua_setprng(L, &h));
  run(L, "math.randomseed(0); assert(loop()==49995000*2^-32); "
         "assert(math.random()==10000*2^-32)");
  CHECK(b.calls == 20003 && b.seeds == 3);
  CHECK(lua_setprng(L, NULL));
  run(L, "assert(loop()==expected); "
         "if mc then assert(util.tracemc(1)==mc) end");
  CHECK(b.calls == 20003);
  /* Independent fallback streams, including writes between two draws. */
  CHECK(lua_setprng(B, NULL));
  run(L, "math.randomseed(12345); math.random(); second=math.random(); "
         "math.randomseed(12345); math.random()");
  run(B, "math.randomseed(98765); math.random()");
  run(L, "assert(math.random()==second)");
  lua_close(B);
  lua_close(L);
  return 0;
}
