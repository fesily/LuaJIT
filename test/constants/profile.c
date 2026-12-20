/* Linux x64 classic GC. Link the static build with GNU ld --wrap. */
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include "lj_obj.h"
#include "lj_lex.h"
#include "lauxlib.h"
#include "lualib.h"

static uint64_t gc, parse, grow, allocs, bytes, steps, grows, replay;
static int active;

static uint64_t now(void)
{
  struct timespec t;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec;
}

GCproto *__real_lj_parse(LexState *);
GCproto *__wrap_lj_parse(LexState *ls)
{
  uint64_t start = now();
  active = 1;
  GCproto *p = __real_lj_parse(ls);
  active = 0;
  parse = now() - start;
  return p;
}

int __real_lj_gc_step(lua_State *);
int __wrap_lj_gc_step(lua_State *L)
{
  uint64_t start = now();
  int r = __real_lj_gc_step(L);
  if (active) { steps++; gc += now() - start; }
  return r;
}

void *__real_lj_mem_grow(lua_State *, void *, MSize *, MSize, MSize);
void *__wrap_lj_mem_grow(lua_State *L, void *p, MSize *size, MSize max, MSize es)
{
  uint64_t start = now();
  void *q = __real_lj_mem_grow(L, p, size, max, es);
  if (active && max == LJ_MAX_BCINS) { grows++; grow += now() - start; }
  return q;
}

void *__real_lj_mem_newgco(lua_State *, GCSize);
void *__wrap_lj_mem_newgco(lua_State *L, GCSize n)
{
  if (active) { allocs++; bytes += n; }
  return __real_lj_mem_newgco(L, n);
}

void *__real_lj_mem_realloc(lua_State *, void *, GCSize, GCSize);
void *__wrap_lj_mem_realloc(lua_State *L, void *p, GCSize old, GCSize n)
{
  if (active && n) { allocs++; bytes += n; }
  return __real_lj_mem_realloc(L, p, old, n);
}

void __real_lj_tab_rehash_bykeys(lua_State *, GCtab *, cTValue *, MSize);
void __wrap_lj_tab_rehash_bykeys(lua_State *L, GCtab *t, cTValue *keys, MSize nkeys)
{
  if (active) replay++;
  __real_lj_tab_rehash_bykeys(L, t, keys, nkeys);
}

int main(void)
{
  const int n = 200000;
  char *s = malloc(n * 36 + 100);
  lua_State *L = luaL_newstate();
  if (!s || !L) return 1;
  char *p = s + sprintf(s, "return {");
  for (int i = 1; i <= n; i++) p += sprintf(p, "{x=%d.5,y=0},", i);
  *p++ = '}';
  luaL_openlibs(L);
  lua_getglobal(L, "loadstring");
  lua_pushlstring(L, s, p - s);
  lua_pushliteral(L, "=test");
  lua_gc(L, LUA_GCCOLLECT, 0);
  uint64_t start = now();
  lua_call(L, 2, 1);
  uint64_t elapsed = now() - start;
  if (!lua_isfunction(L, -1)) return 2;
  puts("load_ms parse_ms gc_ms grow_ms steps grows requests bytes replays");
  printf("%.4f %.4f %.4f %.4f %" PRIu64 " %" PRIu64 " %" PRIu64
         " %" PRIu64 " %" PRIu64 "\n", elapsed/1e6, parse/1e6, gc/1e6,
         grow/1e6, steps, grows, allocs, bytes, replay);
  lua_close(L);
  free(s);
  return 0;
}
