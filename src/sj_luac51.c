/*
** StarveJIT: Native PUC-Rio Lua 5.1 bytecode (\x1bLuaQ) frontend & transpiler.
**
** Transpiles standard and obfuscated/anti-decompiler PUC-Rio Lua 5.1 binary
** chunks directly into native LuaJIT 2 GCproto bytecode so both the assembly
** interpreter and the tracing JIT compiler execute .luac at full speed.
*/

#define sj_luac51_c
#define LUA_CORE

#include <string.h>
#include <stdlib.h>

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_buf.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_bc.h"
#include "lj_lex.h"
#include "lj_parse.h"
#include "lj_strfmt.h"
#include "lj_debug.h"
#if LJ_HASJIT
#include "lj_jit.h"
#include "lj_dispatch.h"
#endif
#include "sj_luac51.h"

#include "luac51/01_format_reader.inc"
#include "luac51/02_transpiler.inc"
#include "luac51/03_emitter_dump.inc"
