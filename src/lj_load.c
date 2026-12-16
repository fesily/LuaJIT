/*
** Load and dump code.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#include <errno.h>
#include <stdio.h>

#define lj_load_c
#define LUA_CORE

#include "lua.h"
#include "lauxlib.h"

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_buf.h"
#include "lj_func.h"
#include "lj_frame.h"
#include "lj_vm.h"
#include "lj_lex.h"
#include "lj_bcdump.h"
#include "lj_parse.h"
#ifdef STARVEJIT
#include "lj_strfmt.h"
#include "sj_luac51.h"
#if LJ_HASJIT
#include "lj_dispatch.h"
#include "lj_jit.h"
#include "lj_ffrecord.h"
#endif
#endif

/* -- Load Lua source code and bytecode ----------------------------------- */

static TValue *cpparser(lua_State *L, lua_CFunction dummy, void *ud)
{
  LexState *ls = (LexState *)ud;
  GCproto *pt;
  GCfunc *fn;
  int bc;
  UNUSED(dummy);
  cframe_errfunc(L->cframe) = -1;  /* Inherit error function. */
  bc = lj_lex_setup(L, ls);
  if (ls->mode) {
    int xmode = 1;
    const char *mode = ls->mode;
    char c;
    while ((c = *mode++)) {
      if (c == (bc ? 'b' : 't')) xmode = 0;
      if (c == (LJ_FR2 ? 'W' : 'X')) ls->fr2 = !LJ_FR2;
    }
    if (xmode) {
      setstrV(L, L->top++, lj_err_str(L, LJ_ERR_XMODE));
      lj_err_throw(L, LUA_ERRSYNTAX);
    }
  }
#ifdef STARVEJIT
  if (bc && LJ_UNLIKELY(G(L)->sj_disallow_bytecode)) {
    const char *name = ls->chunkarg;
    if (*name == '@' || *name == '=')
      name++;
    else if (*name == LUA_SIGNATURE[0])
      name = "binary string";
    lj_strfmt_pushf(L, "%s: Disallowed functionality in precompiled chunk", name);
    lj_err_throw(L, LUA_ERRSYNTAX);
  }
#endif
  pt = bc ? lj_bcread(ls) : lj_parse(ls);
  if (ls->fr2 == LJ_FR2) {
    fn = lj_func_newL_empty(L, pt, tabref(L->env));
    /* Don't combine above/below into one statement. */
    setfuncV(L, L->top++, fn);
  } else {
    /* Non-native generation returns a dumpable, but non-runnable prototype. */
    setprotoV(L, L->top++, pt);
  }
  return NULL;
}

LUA_API int lua_loadx(lua_State *L, lua_Reader reader, void *data,
		      const char *chunkname, const char *mode)
{
  LexState ls;
  int status;
#if defined(STARVEJIT) && LJ_HASJIT
  global_State *g = G(L);
  int sj_in = 0;
  uint8_t sj_was_direct = 0;
  int32_t sj_vmstate = 0;
  uint32_t sj_jflags = 0;
  lua_State *sj_saved_L = NULL;
  MRef sj_saved_jb = { 0 };
  TValue *sj_saved_st = NULL;
  GCSize sj_saved_gcthr = 0;
  if (LJ_UNLIKELY(g->sj_recording_ccall)) {
    g->sj_ccall_reentered = 1;
    sj_ccall_blacklist(L, g->sj_active_ccall_fn);
  }
  if (LJ_UNLIKELY(g->sj_in_jit_ccall || tvref(g->jit_base) != NULL)) {
    jit_State *J = G2J(g);
    sj_in = 1;
    sj_vmstate = g->vmstate;
    sj_jflags = J->flags;
    if (g->sj_in_jit_ccall) {
      sj_saved_L = gcref(g->sj_active_ccall_L)
                     ? gco2th(gcref(g->sj_active_ccall_L))
                     : gco2th(gcref(g->cur_L));
      sj_ccall_blacklist(L, g->sj_active_ccall_fn);
      g->sj_ccall_force_exit = 1;
      g->sj_in_jit_ccall = 0;
    } else {
      sj_was_direct = 1;
      sj_saved_L = gco2th(gcref(g->cur_L));
      sj_saved_jb = g->jit_base;
      sj_saved_st = tvref(sj_saved_L->stack);
      sj_saved_gcthr = g->gc.threshold;
      g->gc.threshold = LJ_MAX_MEM;
    }
    setvmstate(g, INTERP);
    setmref(g->jit_base, NULL);
    J->flags &= ~JIT_F_ON;
    lj_dispatch_update(g, 0);
  }
#endif
  ls.rfunc = reader;
  ls.rdata = data;
  ls.chunkarg = chunkname ? chunkname : "?";
  ls.mode = mode;
#ifdef STARVEJIT
  ls.sj_l51_root = NULL;
  ls.sj_l51_tr = NULL;
  ls.sj_wide_jmps = NULL;
#endif
  lj_buf_init(L, &ls.sb);
  status = lj_vm_cpcall(L, NULL, &ls, cpparser);
  lj_lex_cleanup(L, &ls);
#if defined(STARVEJIT) && LJ_HASJIT
  if (LJ_UNLIKELY(sj_in)) {
    jit_State *J = G2J(g);
    g->vmstate = sj_vmstate;
    setgcref(g->cur_L, obj2gco(sj_saved_L));
    {
      TValue *cur_st = tvref(sj_saved_L->stack);
      if (sj_was_direct) {
        setmref(g->jit_base,
                (TValue *)((char *)tvref(sj_saved_jb) +
                           ((char *)cur_st - (char *)sj_saved_st)));
        g->gc.threshold = sj_saved_gcthr;
      } else {
        setmref(g->jit_base,
                (TValue *)((char *)g->sj_saved_jit_base +
                           ((char *)cur_st - (char *)g->sj_saved_stack)));
      }
    }
    J->flags = sj_jflags;
    lj_dispatch_update(g, 0);
    if (!sj_was_direct)
      g->sj_in_jit_ccall = 1;
  }
#endif
  lj_gc_check(L);
  return status;
}

LUA_API int lua_load(lua_State *L, lua_Reader reader, void *data,
		     const char *chunkname)
{
  return lua_loadx(L, reader, data, chunkname, NULL);
}

#ifdef STARVEJIT
LUA_API void starvejit_set_disallow_bytecode(lua_State *L, int enabled)
{
  if (!L) return;
  G(L)->sj_disallow_bytecode = enabled ? 1u : 0u;
}

LUA_API int starvejit_get_disallow_bytecode(lua_State *L)
{
  if (!L) return 0;
  return (int)G(L)->sj_disallow_bytecode;
}
#endif

typedef struct FileReaderCtx {
  FILE *fp;
  char buf[LUAL_BUFFERSIZE];
} FileReaderCtx;

static const char *reader_file(lua_State *L, void *ud, size_t *size)
{
  FileReaderCtx *ctx = (FileReaderCtx *)ud;
  UNUSED(L);
  if (feof(ctx->fp)) return NULL;
  *size = fread(ctx->buf, 1, sizeof(ctx->buf), ctx->fp);
  return *size > 0 ? ctx->buf : NULL;
}

LUALIB_API int luaL_loadfilex(lua_State *L, const char *filename,
			      const char *mode)
{
  FileReaderCtx ctx;
  int status;
  const char *chunkname;
  int err = 0;
  if (filename) {
    chunkname = lua_pushfstring(L, "@%s", filename);
    ctx.fp = fopen(filename, "rb");
    if (ctx.fp == NULL) {
      L->top--;
      lua_pushfstring(L, "cannot open %s: %s", filename, strerror(errno));
      return LUA_ERRFILE;
    }
  } else {
    ctx.fp = stdin;
    chunkname = "=stdin";
  }
  status = lua_loadx(L, reader_file, &ctx, chunkname, mode);
  if (ferror(ctx.fp)) err = errno;
  if (filename) {
    fclose(ctx.fp);
    L->top--;
    copyTV(L, L->top-1, L->top);
  }
  if (err) {
    const char *fname = filename ? filename : "stdin";
    L->top--;
    lua_pushfstring(L, "cannot read %s: %s", fname, strerror(err));
    return LUA_ERRFILE;
  }
  return status;
}

LUALIB_API int luaL_loadfile(lua_State *L, const char *filename)
{
  return luaL_loadfilex(L, filename, NULL);
}

typedef struct StringReaderCtx {
  const char *str;
  size_t size;
} StringReaderCtx;

static const char *reader_string(lua_State *L, void *ud, size_t *size)
{
  StringReaderCtx *ctx = (StringReaderCtx *)ud;
  UNUSED(L);
  if (ctx->size == 0) return NULL;
  *size = ctx->size;
  ctx->size = 0;
  return ctx->str;
}

LUALIB_API int luaL_loadbufferx(lua_State *L, const char *buf, size_t size,
				const char *name, const char *mode)
{
  StringReaderCtx ctx;
  ctx.str = buf;
  ctx.size = size;
  return lua_loadx(L, reader_string, &ctx, name, mode);
}

LUALIB_API int luaL_loadbuffer(lua_State *L, const char *buf, size_t size,
			       const char *name)
{
  return luaL_loadbufferx(L, buf, size, name, NULL);
}

LUALIB_API int luaL_loadstring(lua_State *L, const char *s)
{
  return luaL_loadbuffer(L, s, strlen(s), s);
}

/* -- Dump bytecode ------------------------------------------------------- */

LUA_API int lua_dump(lua_State *L, lua_Writer writer, void *data)
{
  cTValue *o = L->top-1;
  uint32_t flags = LJ_FR2*BCDUMP_F_FR2;  /* Default mode for legacy C API. */
  lj_checkapi(L->top > L->base, "top slot empty");
#ifdef STARVEJIT
  if (tvisfunc(o) && isluafunc(funcV(o)) && !islibluafunc(funcV(o)))
  {
    UNUSED(flags);
    return sj_luac51_dump(L, funcproto(funcV(o)), writer, data, 0);
  }
#else
  if (tvisfunc(o) && isluafunc(funcV(o)))
    return lj_bcwrite(L, funcproto(funcV(o)), writer, data, flags);
#endif
  else
    return 1;
}

