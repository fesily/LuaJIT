/*
** ABI compatibility for embedders that still call the retired DST
** installer. The VM never replaces Lua method table entries. Neither
** function inspects the stack, writes the registry or runs Lua.
*/
#define sj_dst_core_fast_c
#define LUA_CORE

#include "lua.h"
#include "luajit.h"

LUA_API int starvejit_install_dst_core_fast(lua_State *L)
{
  (void)L;
  return 0;
}

LUA_API int starvejit_is_dst_core_fast_fn(lua_State *L, int idx)
{
  (void)L;
  (void)idx;
  return 0;
}
