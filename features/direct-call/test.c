#include "luajit.h"
#include "lauxlib.h"
#include "lualib.h"
#include <stdio.h>
#include <assert.h>
static int calls;
static double leaf(double a, double b) {return a*2+b;}
static int wrap(lua_State *L) {
  calls++;
  lua_pushnumber(L,leaf(luaL_checknumber(L,1),luaL_checknumber(L,2)));
  return 1;
}
static int mixed_calls;
static double mixed(int32_t a, int32_t b, double c) { return a + b*3 + c; }
static int mixwrap(lua_State *L) {
  mixed_calls++;
  lua_pushnumber(L,mixed((int32_t)luaL_checknumber(L,2),lua_toboolean(L,3),luaL_checknumber(L,1)));
  return 1;
}
int main(void) {
  lua_State *L=luaL_newstate();
  SJDirectCFuncDesc d={0};
  luaL_openlibs(L);
  lua_register(L,"f",wrap);
  d.lua_cfunc=wrap; d.native_fn=(void *)leaf;
  d.nlua_args=d.nnative_args=2;
  d.arg_kinds[0]=d.arg_kinds[1]=SJ_DARG_NUM;
  d.ret_kind=SJ_DRET_NUM;
  assert(starvejit_register_direct_cfunc(L,&d)<0);
  d.flags=SJ_DCALL_PURE_READ;
  assert(!starvejit_register_direct_cfunc(L,&d));
  assert(starvejit_register_direct_cfunc(L,&d)<0);
  if (luaL_dostring(L,"jit.opt.start('hotloop=5'); local sum=0; for i=1,10000 do sum=sum+f(i,3) end assert(sum==100040000);assert(f('4',1)==9)")) {
    puts(lua_tostring(L,-1)); return 1;
  }
  printf("wrapper calls %d\n",calls);
  assert(calls>0 && calls<200);
  calls=0;
  assert(!luaL_dostring(L,"jit.off();for i=1,500 do assert(f(i,1)==2*i+1) end"));
  assert(calls==500);
  lua_register(L,"mix",mixwrap);
  d.lua_cfunc=mixwrap; d.native_fn=(void *)mixed;
  d.nlua_args=d.nnative_args=3;
  d.arg_kinds[0]=SJ_DARG_INT32; d.arg_lua_pos[0]=2;
  d.arg_kinds[1]=SJ_DARG_STRICT_BOOL; d.arg_lua_pos[1]=3;
  d.arg_kinds[2]=SJ_DARG_NUM; d.arg_lua_pos[2]=1;
  assert(!starvejit_register_direct_cfunc(L,&d));
  assert(!luaL_dostring(L,"jit.on(); for i=1,5000 do assert(mix(0.5,i,true)==i+3.5) end; assert(mix(0.5,2.7,false)==2.5)"));
  assert(mixed_calls>0 && mixed_calls<200);
  lua_close(L);
  return 0;
}
