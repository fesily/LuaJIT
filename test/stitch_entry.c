/* Host for the stitched C call regression. */
#include <stdio.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luajit.h"

static int calls, wrapped;

static int target(lua_State *L)
{
  int i = luaL_checkint(L, 1);
  if (lua_gettop(L) != 3 || !lua_istable(L, 2) || !lua_isnil(L, 3))
    return luaL_error(L, "wrong argument frame");
  calls++;
  lua_pushinteger(L, i);
  return 1;
}

static int wrapper(lua_State *L, lua_CFunction f)
{
  if (f != target) return f(L);
  wrapped++;
  f(L);
  lua_pushinteger(L, lua_tointeger(L, -1) + 1000);
  return 1;
}

static int configure(lua_State *L)
{
  int on = lua_toboolean(L, 1);
  int mode = LUAJIT_MODE_WRAPCFUNC | (on ? LUAJIT_MODE_ON : LUAJIT_MODE_OFF);
  if (on) lua_pushlightuserdata(L, (void *)wrapper);
  if (!luaJIT_setmode(L, on ? -1 : 0, mode))
    return luaL_error(L, "cannot switch wrapper");
  lua_pushinteger(L, calls);
  lua_pushinteger(L, wrapped);
  calls = wrapped = 0;
  return 2;
}

int main(int argc, char **argv)
{
  lua_State *L;
  int rc;
  if (argc != 2 || !(L = luaL_newstate())) return 1;
  luaL_openlibs(L);
  lua_register(L, "target", target);
  lua_register(L, "configure", configure);
  rc = luaL_dofile(L, argv[1]);
  if (rc) fprintf(stderr, "%s\n", lua_tostring(L, -1));
  lua_close(L);
  return rc != 0;
}
