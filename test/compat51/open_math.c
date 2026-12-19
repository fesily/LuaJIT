/* cc -Isrc test/compat51/open_math.c src/libluajit.a -lm -ldl -o open_math */
#include <stdio.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

int main(void)
{
  lua_State *L = luaL_newstate();
  int ok;
  if (!L) return 1;

  /* Embedders can load just math without calling luaL_openlibs. */
  lua_pushcfunction(L, luaopen_math);
  lua_pushliteral(L, LUA_MATHLIBNAME);
  lua_call(L, 1, 1);
  lua_getfield(L, -1, "fmod");
  lua_getfield(L, -2, "mod");
  ok = lua_isfunction(L, -1) && lua_rawequal(L, -1, -2);
  lua_close(L);
  if (!ok) fprintf(stderr, "luaopen_math did not register math.mod as math.fmod\n");
  return !ok;
}
