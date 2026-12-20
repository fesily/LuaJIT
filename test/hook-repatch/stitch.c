/* Arm a hook inside a C function called by a warmed, stitched loop. */
#include "lua.h"
#include "lauxlib.h"

static int armed, calls;
static void hook(lua_State *L, lua_Debug *ar)
{
  if (ar->event == LUA_HOOKCALL && lua_getinfo(L, "S", ar) &&
      ar->what[0] == 'L') calls++;
}

int step(lua_State *L)
{
  if (armed) {
    armed = 0;
    calls = 0;
    lua_sethook(L, hook, LUA_MASKCALL, 0);
  }
  return 1;
}

int arm(lua_State *L)
{
  (void)L;
  armed = 1;
  return 0;
}

int finish(lua_State *L)
{
  lua_sethook(L, NULL, 0, 0);
  lua_pushinteger(L, calls);
  return 1;
}
