/*
** StarveJIT: Native PUC-Rio Lua 5.1 bytecode (\x1bLuaQ) frontend & emitter.
*/

#ifndef _SJ_LUAC51_H
#define _SJ_LUAC51_H

#include "lj_obj.h"
#include "lj_lex.h"

/* Read and transpile a PUC-Rio Lua 5.1 bytecode stream (\x1bLuaQ) into a
** native LuaJIT 2 GCproto (with full JIT support, >65k constants, debug info,
** VARARG_NEEDSARG, and obfuscated bytecode compatibility).
** Called from lj_bcread() after '\x1b' is in ls->c and "Lua" is peeked.
*/
LJ_FUNC GCproto *sj_luac51_read(LexState *ls);

/* Unwind-safe cleanup for partial Lua 5.1 bytecode reader/transpiler state.
** Called from lj_lex_cleanup() if a streaming reader or allocator throws.
*/
LJ_FUNC void sj_luac51_cleanup(LexState *ls);

/* Emit a GCproto as standard PUC-Rio Lua 5.1 bytecode (\x1bLuaQ).
** Works for both .luac-loaded prototypes and Lua-source-compiled prototypes.
*/
LJ_FUNC int sj_luac51_dump(lua_State *L, GCproto *pt,
                           lua_Writer writer, void *data, int strip);

#endif
