/* cc -Isrc test/compat51/getinfo_preserve.c src/libluajit.a -lm -ldl -o getinfo_preserve
** Add -DTEST_GETINFO_GAME to also check lua_getinfo_game().
** lua_getinfo() only overwrites the fields selected by 'what' (Lua 5.1).
** lua_getinfo_game() also sets source to NULL unless 'S' is requested. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#ifdef TEST_GETINFO_GAME
LUA_API int lua_getinfo_game(lua_State *L, const char *what, lua_Debug *ar);
#endif

typedef int (*GetInfo)(lua_State *L, const char *what, lua_Debug *ar);

static const char *api = "lua_getinfo";
static int game = 0;
static int hook_calls = 0;

#define CHECK(c) do { if (!(c)) { \
  fprintf(stderr, "%s, line %d: %s\n", api, __LINE__, #c); exit(1); \
} } while (0)

#define SAME(field) do { if (ar->field != before->field) { \
  fprintf(stderr, "%s(\"%s\") changed %s\n", api, what, #field); exit(1); \
} } while (0)

/* Distinct, valid sentinels for every field the caller may carry over. */
static void init(lua_Debug *ar)
{
  memset(ar, 0, sizeof(*ar));
  ar->event = LUA_HOOKLINE;
  ar->name = "previous name";
  ar->namewhat = "previous namewhat";
  ar->what = "previous what";
  ar->source = game ? "@sentinel" : "previous source";
  ar->currentline = 1234;
  ar->nups = 1235;
  ar->linedefined = 1236;
  ar->lastlinedefined = 1237;
  strcpy(ar->short_src, "previous short source");
}

/* Compare fields separately; padding bytes are not part of the API. */
static void preserved(const lua_Debug *ar, const lua_Debug *before,
                      const char *what)
{
  const char *opts = *what == '>' ? what + 1 : what;
  SAME(event);
  if (*what != '>') SAME(i_ci);
  if (!strchr(opts, 'n')) {
    SAME(name);
    SAME(namewhat);
  }
  if (!strchr(opts, 'S')) {
    SAME(what);
    if (game) {
      if (ar->source != NULL) {
        fprintf(stderr, "%s(\"%s\") did not clear source\n", api, what);
        exit(1);
      }
    } else {
      SAME(source);
    }
    SAME(linedefined);
    SAME(lastlinedefined);
    if (memcmp(ar->short_src, before->short_src, sizeof(ar->short_src)) != 0) {
      fprintf(stderr, "%s(\"%s\") changed short_src\n", api, what);
      exit(1);
    }
  }
  if (!strchr(opts, 'l')) SAME(currentline);
  if (!strchr(opts, 'u')) SAME(nups);
}

static void check_source(const lua_Debug *ar)
{
  CHECK(ar->source != NULL);
  CHECK(strcmp(ar->source, game ? "getinfo_preserve.lua" :
                                 "@getinfo_preserve.lua") == 0);
  CHECK(strcmp(ar->short_src, "getinfo_preserve.lua") == 0);
  CHECK(strcmp(ar->what, "Lua") == 0);
  CHECK(ar->linedefined == 1);
}

static void check_partial(lua_State *L, GetInfo getinfo, const lua_Debug *frame)
{
  static const char *const options[] = {
    "", "S", "l", "u", "n", "f", "L", "Sl", "nu", "z", "lz"
  };
  unsigned int i;
  lua_Debug ar, before;
  for (i = 0; i < sizeof(options)/sizeof(options[0]); i++) {
    const char *what = options[i];
    int top = lua_gettop(L), res;
    init(&ar);
    ar.i_ci = frame->i_ci;
    before = ar;
    res = getinfo(L, what, &ar);
    CHECK(res == (strchr(what, 'z') ? 0 : 1));
    preserved(&ar, &before, what);
    if (strchr(what, 'S')) {
      check_source(&ar);
    } else if (strcmp(what, "l") == 0) {
      CHECK(ar.currentline == 3);
    } else if (strcmp(what, "u") == 0) {
      CHECK(ar.nups == 1);
    } else if (strcmp(what, "f") == 0) {
      CHECK(lua_gettop(L) == top + 1 && lua_isfunction(L, -1));
    } else if (strcmp(what, "L") == 0) {
      CHECK(lua_gettop(L) == top + 1 && lua_istable(L, -1));
    }
    lua_settop(L, top);
  }

  /* Successive partial queries on the same record accumulate their results. */
  init(&ar);
  ar.i_ci = frame->i_ci;
  CHECK(getinfo(L, "S", &ar));
  check_source(&ar);
  CHECK(getinfo(L, "l", &ar));
  if (game) CHECK(ar.source == NULL);
  else check_source(&ar);
  CHECK(ar.currentline == 3);
  ar.source = "sentinel";
  CHECK(getinfo(L, "S", &ar));
  check_source(&ar);
  if (game) ar.source = "@sentinel";
  CHECK(getinfo(L, "u", &ar));
  if (game) CHECK(ar.source == NULL);
  else check_source(&ar);
  CHECK(ar.currentline == 3 && ar.nups == 1);
  CHECK(ar.i_ci == frame->i_ci && ar.event == LUA_HOOKLINE);

  if (game) {
    /* The game API must not read the caller's source unless 'S' is requested. */
    init(&ar);
    ar.i_ci = frame->i_ci;
    ar.source = NULL;
    CHECK(getinfo(L, "l", &ar));
    CHECK(ar.source == NULL && ar.currentline == 3);
    ar.source = (const char *)(uintptr_t)1;  /* Unreadable poison pointer. */
    CHECK(getinfo(L, "l", &ar));
    CHECK(ar.source == NULL && ar.currentline == 3);
  }
}

static int dummy(lua_State *L)
{
  (void)L;
  return 0;
}

static void check_function(lua_State *L, GetInfo getinfo)
{
  static const char *const options[] = { ">", ">S", ">l", ">u", ">n", ">f", ">L" };
  unsigned int i;
  int islua;
  for (islua = 0; islua < 2; islua++) {
    for (i = 0; i < sizeof(options)/sizeof(options[0]); i++) {
      const char *what = options[i];
      lua_Debug ar, before;
      int top = lua_gettop(L);
      init(&ar);
      before = ar;
      if (islua) lua_getglobal(L, "inner");
      else lua_pushcfunction(L, dummy);
      CHECK(getinfo(L, what, &ar));
      preserved(&ar, &before, what);
      if (strcmp(what, ">S") == 0) {
        if (islua) {
          check_source(&ar);
        } else {
          CHECK(strcmp(ar.source, "=[C]") == 0);
          CHECK(strcmp(ar.what, "C") == 0);
        }
      } else if (strcmp(what, ">l") == 0) {
        CHECK(ar.currentline == -1);
      } else if (strcmp(what, ">u") == 0) {
        CHECK(ar.nups == islua);
      }
      lua_settop(L, top);
    }
  }
}

static void hook(lua_State *L, lua_Debug *ar)
{
  lua_Debug before;
  if (ar->event == LUA_HOOKLINE && ar->currentline == 3) {
    GetInfo getinfo = lua_getinfo;
#ifdef TEST_GETINFO_GAME
    if (game) getinfo = lua_getinfo_game;
#endif
    before = *ar;
    CHECK(getinfo(L, "S", ar));
    CHECK(ar->event == before.event);
    CHECK(ar->currentline == before.currentline);
    CHECK(ar->i_ci == before.i_ci);
    check_source(ar);
    ar->source = "@sentinel";
    CHECK(getinfo(L, "l", ar));
    if (game) CHECK(ar->source == NULL);
    else CHECK(ar->source != NULL && strcmp(ar->source, "@sentinel") == 0);
    CHECK(ar->event == before.event);
    CHECK(ar->currentline == before.currentline);
    CHECK(ar->i_ci == before.i_ci);
    hook_calls++;
  }
}

static lua_State *new_state(void)
{
  static const char code[] =
    "local upvalue = 42; inner = function()\n"
    "  local x = upvalue\n"
    "  coroutine.yield(x)\n"
    "end\n";
  lua_State *L = luaL_newstate();
  CHECK(L != NULL);
  luaL_openlibs(L);
  CHECK(luaL_loadbuffer(L, code, sizeof(code)-1, "@getinfo_preserve.lua") == 0);
  CHECK(lua_pcall(L, 0, 0, 0) == 0);
  return L;
}

static void run(GetInfo getinfo)
{
  lua_State *L = new_state();
  lua_State *co = lua_newthread(L);
  lua_Debug frame;
  hook_calls = 0;

  lua_getglobal(co, "inner");
  CHECK(lua_resume(co, 0) == LUA_YIELD);
  memset(&frame, 0, sizeof(frame));
  /* coroutine.yield() remains a C frame in some configurations. */
  {
    int level = 0;
    for (;; level++) {
      CHECK(lua_getstack(co, level, &frame));
      CHECK(lua_getinfo(co, "f", &frame));
      lua_getglobal(co, "inner");
      if (lua_rawequal(co, -1, -2)) {
        lua_pop(co, 2);
        break;
      }
      lua_pop(co, 2);
    }
  }
  check_partial(co, getinfo, &frame);
  check_function(L, getinfo);

  lua_sethook(L, hook, LUA_MASKLINE, 0);
  lua_getglobal(L, "coroutine");
  lua_getfield(L, -1, "wrap");
  lua_getglobal(L, "inner");
  lua_call(L, 1, 1);
  lua_call(L, 0, 0);
  lua_sethook(L, hook, 0, 0);
  CHECK(hook_calls > 0);

  lua_close(L);
}

int main(void)
{
  run(lua_getinfo);
#ifdef TEST_GETINFO_GAME
  api = "lua_getinfo_game";
  game = 1;
  run(lua_getinfo_game);
#endif
  return 0;
}
