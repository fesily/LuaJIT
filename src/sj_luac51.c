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

/* -- PUC-Rio Lua 5.1 bytecode format constants --------------------------- */

#define L51_SIGNATURE		"\x1bLua"
#define L51_VERSION		0x51
#define L51_FORMAT		0

#define L51_TNIL		0
#define L51_TBOOLEAN		1
#define L51_TNUMBER		3
#define L51_TSTRING		4

#define L51_VARARG_HASARG	1
#define L51_VARARG_ISVARARG	2
#define L51_VARARG_NEEDSARG	4

/* Lua 5.1 instruction bitfields. */
#define L51_GET_OP(i)		((uint32_t)((i) & 0x3fu))
#define L51_GET_A(i)		((uint32_t)(((i) >> 6) & 0xffu))
#define L51_GET_C(i)		((uint32_t)(((i) >> 14) & 0x1ffu))
#define L51_GET_B(i)		((uint32_t)(((i) >> 23) & 0x1ffu))
#define L51_GET_Bx(i)		((uint32_t)(((i) >> 14) & 0x3ffffu))
#define L51_GET_sBx(i)		((int32_t)L51_GET_Bx(i) - 131071)

#define L51_BITRK		256u
#define L51_ISK(x)		(((x) & L51_BITRK) != 0)
#define L51_INDEXK(x)		((x) & ~L51_BITRK)

/* PUC-Rio Lua 5.1 opcodes (38 total). */
enum {
  L51_OP_MOVE = 0,
  L51_OP_LOADK,
  L51_OP_LOADBOOL,
  L51_OP_LOADNIL,
  L51_OP_GETUPVAL,
  L51_OP_GETGLOBAL,
  L51_OP_GETTABLE,
  L51_OP_SETGLOBAL,
  L51_OP_SETUPVAL,
  L51_OP_SETTABLE,
  L51_OP_NEWTABLE,
  L51_OP_SELF,
  L51_OP_ADD,
  L51_OP_SUB,
  L51_OP_MUL,
  L51_OP_DIV,
  L51_OP_MOD,
  L51_OP_POW,
  L51_OP_UNM,
  L51_OP_NOT,
  L51_OP_LEN,
  L51_OP_CONCAT,
  L51_OP_JMP,
  L51_OP_EQ,
  L51_OP_LT,
  L51_OP_LE,
  L51_OP_TEST,
  L51_OP_TESTSET,
  L51_OP_CALL,
  L51_OP_TAILCALL,
  L51_OP_RETURN,
  L51_OP_FORLOOP,
  L51_OP_FORPREP,
  L51_OP_TFORLOOP,
  L51_OP_SETLIST,
  L51_OP_CLOSE,
  L51_OP_CLOSURE,
  L51_OP_VARARG,
  L51_NUM_OPCODES
};

/* -- Parsed Lua 5.1 prototype structures --------------------------------- */

typedef struct L51Const {
  uint8_t type;
  uint8_t bval;
  lua_Number nval;
  GCstr *sval;
} L51Const;

typedef struct L51LocVar {
  GCstr *varname;
  uint32_t startpc;
  uint32_t endpc;
} L51LocVar;

typedef struct L51Proto {
  GCstr *source;
  int32_t linedefined;
  int32_t lastlinedefined;
  uint8_t nups;
  uint8_t numparams;
  uint8_t is_vararg;
  uint8_t maxstacksize;
  uint32_t sizecode;
  uint32_t *code;
  uint32_t sizek;
  L51Const *k;
  uint32_t sizep;
  struct L51Proto **p;
  uint32_t sizelineinfo;
  int32_t *lineinfo;
  uint32_t sizelocvars;
  L51LocVar *locvars;
  uint32_t sizeupvalues;
  GCstr **upvalues;
  /* Raw slice of original Lua 5.1 bytecode for this proto (for string.dump). */
  size_t raw_start;
  size_t raw_end;
  uint8_t raw_src_empty;
} L51Proto;

struct TrCtx;

/* -- Stream buffer reader ------------------------------------------------ */

typedef struct L51Reader {
  lua_State *L;
  LexState *ls;
  const uint8_t *data;
  size_t len;
  size_t pos;
  int swap;
  int native_hdr;
  uint8_t sz_int;
  uint8_t sz_sizet;
  uint8_t sz_ins;
  uint8_t sz_num;
  uint8_t eof;
  uint8_t raw_header[12];
  L51Proto *root;
  SJChunk51 *shared;
  SBuf *full_buf;
  struct TrCtx *active_tr;
  /* Anchor table on Lua stack to prevent GC of parsed strings/protos. */
  GCtab *anchor;
  uint32_t anchor_n;
} L51Reader;

static void tr_free_chain(struct TrCtx *T);

static void l51_free_proto(L51Proto *p)
{
  uint32_t i;
  if (!p) return;
  if (p->p) {
    for (i = 0; i < p->sizep; i++)
      l51_free_proto(p->p[i]);
    free(p->p);
  }
  free(p->code);
  free(p->k);
  free(p->lineinfo);
  free(p->locvars);
  free(p->upvalues);
  free(p);
}

void sj_luac51_cleanup(LexState *ls)
{
  if (ls->sj_l51_tr) {
    tr_free_chain((struct TrCtx *)ls->sj_l51_tr);
    ls->sj_l51_tr = NULL;
  }
  if (ls->sj_l51_root) {
    l51_free_proto((L51Proto *)ls->sj_l51_root);
    ls->sj_l51_root = NULL;
  }
}

static LJ_NOINLINE void l51_error(L51Reader *R, const char *msg)
{
  lua_State *L = R->L;
  if (R->ls) {
    sj_luac51_cleanup(R->ls);
    R->active_tr = NULL;
    R->root = NULL;
  } else {
    if (R->active_tr) {
      tr_free_chain(R->active_tr);
      R->active_tr = NULL;
    }
    if (R->root) {
      l51_free_proto(R->root);
      R->root = NULL;
    }
  }
  /* R->full_buf aliases &ls->sb, which lj_lex_cleanup() frees unconditionally. */
  R->full_buf = NULL;
  lua_pushstring(L, msg);
  lj_err_throw(L, LUA_ERRSYNTAX);
}

static void l51_anchor_obj(L51Reader *R, GCobj *o, uint32_t itype)
{
  TValue *tv = lj_tab_setint(R->L, R->anchor, (int32_t)(++R->anchor_n));
  setgcV(R->L, tv, o, itype);
  lj_gc_anybarriert(R->L, R->anchor);
}

/* Demand-fill full_buf from ls->rfunc only when needed (matches PUC-Rio
** Lua 5.1 luaU_undump exact reader call counts and avoids OOM on infinite
** bytecode readers). */
static void l51_ensure(L51Reader *R, size_t n, const char *errmsg)
{
  while (n > R->len - R->pos) {
    size_t sz = 0;
    const char *chunk;
    if (R->eof)
      l51_error(R, errmsg);
    chunk = R->ls->rfunc(R->L, R->ls->rdata, &sz);
    if (!chunk || sz == 0) {
      R->eof = 1;
      l51_error(R, errmsg);
    }
    if (sz > (size_t)LJ_MAX_BUF || sbuflen(R->full_buf) > (MSize)(LJ_MAX_BUF - sz))
      l51_error(R, errmsg);
    lj_buf_putmem(R->full_buf, chunk, (MSize)sz);
    R->data = (const uint8_t *)R->full_buf->b;
    R->len = sbuflen(R->full_buf);
  }
}

static void l51_read_bytes(L51Reader *R, void *dst, size_t n)
{
  l51_ensure(R, n, "truncated Lua 5.1 bytecode");
  if (n) memcpy(dst, R->data + R->pos, n);
  R->pos += n;
}

static uint8_t l51_read_byte(L51Reader *R)
{
  uint8_t b;
  l51_read_bytes(R, &b, 1);
  return b;
}

static uint32_t l51_swap32(uint32_t v)
{
  return ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) |
         ((v >> 8) & 0xff00u) | ((v >> 24) & 0xffu);
}

static uint64_t l51_swap64(uint64_t v)
{
  return ((uint64_t)l51_swap32((uint32_t)v) << 32) |
         (uint64_t)l51_swap32((uint32_t)(v >> 32));
}

static int32_t l51_read_int(L51Reader *R)
{
  if (R->sz_int == 4) {
    uint32_t v;
    l51_read_bytes(R, &v, 4);
    if (R->swap) v = l51_swap32(v);
    return (int32_t)v;
  } else if (R->sz_int == 8) {
    uint64_t v;
    l51_read_bytes(R, &v, 8);
    if (R->swap) v = l51_swap64(v);
    return (int32_t)v;
  }
  l51_error(R, "unsupported Lua 5.1 int size");
  return 0;
}

static uint64_t l51_read_sizet(L51Reader *R)
{
  if (R->sz_sizet == 8) {
    uint64_t v;
    l51_read_bytes(R, &v, 8);
    if (R->swap) v = l51_swap64(v);
    return v;
  } else if (R->sz_sizet == 4) {
    uint32_t v;
    l51_read_bytes(R, &v, 4);
    if (R->swap) v = l51_swap32(v);
    return (uint64_t)v;
  }
  l51_error(R, "unsupported Lua 5.1 size_t size");
  return 0;
}

static lua_Number l51_read_number(L51Reader *R)
{
  union { uint64_t u; double d; } u;
  l51_read_bytes(R, &u.u, 8);
  if (R->swap) u.u = l51_swap64(u.u);
  return u.d;
}

static GCstr *l51_read_string(L51Reader *R)
{
  uint64_t sz = l51_read_sizet(R);
  GCstr *s;
  if (sz == 0) return NULL;
  if (sz > (uint64_t)LJ_MAX_BUF)
    l51_error(R, "truncated string in Lua 5.1 bytecode");
  l51_ensure(R, (size_t)sz, "truncated string in Lua 5.1 bytecode");
  /* PUC-Rio Lua 5.1 includes trailing NUL in stored length. */
  s = lj_str_new(R->L, (const char *)(R->data + R->pos), (size_t)(sz - 1));
  R->pos += (size_t)sz;
  l51_anchor_obj(R, obj2gco(s), LJ_TSTR);
  return s;
}

static void l51_read_proto(L51Reader *R, GCstr *parent_src, int depth,
                           L51Proto **out_slot)
{
  L51Proto *p;
  int32_t n;
  uint32_t i;

  if (depth > 200)
    l51_error(R, "Lua 5.1 bytecode nesting too deep");

  p = (L51Proto *)calloc(1, sizeof(L51Proto));
  if (!p) l51_error(R, "out of memory reading Lua 5.1 bytecode");
  *out_slot = p;
  if (depth == 0)
    R->ls->sj_l51_root = p;

  p->raw_start = R->pos;
  p->source = l51_read_string(R);
  if (p->source == NULL) {
    p->raw_src_empty = 1;
    p->source = parent_src;
  }
  p->linedefined = l51_read_int(R);
  p->lastlinedefined = l51_read_int(R);
  p->nups = l51_read_byte(R);
  p->numparams = l51_read_byte(R);
  p->is_vararg = l51_read_byte(R);
  p->maxstacksize = l51_read_byte(R);
  if (p->nups > LJ_MAX_UPVAL)
    l51_error(R, "invalid upvalue count in Lua 5.1 bytecode");
  if (p->numparams > 200)
    l51_error(R, "invalid parameter count in Lua 5.1 bytecode");

  /* Read instructions. */
  n = l51_read_int(R);
  if (n < 0 || (uint64_t)(uint32_t)n > (uint64_t)LJ_MAX_BUF / 4u)
    l51_error(R, "invalid code size in Lua 5.1 bytecode");
  l51_ensure(R, (size_t)(uint32_t)n * 4u, "invalid code size in Lua 5.1 bytecode");
  p->sizecode = (uint32_t)n;
  if (p->sizecode > 0) {
    p->code = (uint32_t *)malloc(p->sizecode * sizeof(uint32_t));
    if (!p->code) l51_error(R, "out of memory");
    l51_read_bytes(R, p->code, p->sizecode * sizeof(uint32_t));
    if (R->swap) {
      for (i = 0; i < p->sizecode; i++)
        p->code[i] = l51_swap32(p->code[i]);
    }
  }

  /* Read constants. */
  n = l51_read_int(R);
  if (n < 0 || n > 262144)
    l51_error(R, "invalid constant count in Lua 5.1 bytecode");
  p->sizek = (uint32_t)n;
  if (p->sizek > 0) {
    p->k = (L51Const *)calloc(p->sizek, sizeof(L51Const));
    if (!p->k) l51_error(R, "out of memory");
    for (i = 0; i < p->sizek; i++) {
      uint8_t t = l51_read_byte(R);
      p->k[i].type = t;
      switch (t) {
      case L51_TNIL:
        break;
      case L51_TBOOLEAN:
        p->k[i].bval = l51_read_byte(R) != 0 ? 1 : 0;
        break;
      case L51_TNUMBER:
        p->k[i].nval = l51_read_number(R);
        break;
      case L51_TSTRING:
        p->k[i].sval = l51_read_string(R);
        if (!p->k[i].sval) p->k[i].sval = lj_str_newlit(R->L, "");
        break;
      default:
        l51_error(R, "bad constant type in Lua 5.1 bytecode");
      }
    }
  }

  /* Read child prototypes. */
  n = l51_read_int(R);
  if (n < 0 || n > 65536)
    l51_error(R, "invalid child proto count in Lua 5.1 bytecode");
  p->sizep = (uint32_t)n;
  if (p->sizep > 0) {
    p->p = (L51Proto **)calloc(p->sizep, sizeof(L51Proto *));
    if (!p->p) l51_error(R, "out of memory");
    for (i = 0; i < p->sizep; i++)
      l51_read_proto(R, p->source, depth + 1, &p->p[i]);
  }

  /* Read debug: lineinfo. */
  n = l51_read_int(R);
  if (n < 0 || (uint64_t)(uint32_t)n > (uint64_t)LJ_MAX_BUF / (uint64_t)R->sz_int)
    l51_error(R, "invalid lineinfo size in Lua 5.1 bytecode");
  l51_ensure(R, (size_t)(uint32_t)n * (size_t)R->sz_int, "invalid lineinfo size in Lua 5.1 bytecode");
  p->sizelineinfo = (uint32_t)n;
  if (p->sizelineinfo > 0) {
    p->lineinfo = (int32_t *)malloc(p->sizelineinfo * sizeof(int32_t));
    if (!p->lineinfo) l51_error(R, "out of memory");
    for (i = 0; i < p->sizelineinfo; i++)
      p->lineinfo[i] = l51_read_int(R);
  }

  /* Read debug: locvars. */
  n = l51_read_int(R);
  if (n < 0 || n > 65536)
    l51_error(R, "invalid locvars size in Lua 5.1 bytecode");
  p->sizelocvars = (uint32_t)n;
  if (p->sizelocvars > 0) {
    p->locvars = (L51LocVar *)calloc(p->sizelocvars, sizeof(L51LocVar));
    if (!p->locvars) l51_error(R, "out of memory");
    for (i = 0; i < p->sizelocvars; i++) {
      p->locvars[i].varname = l51_read_string(R);
      p->locvars[i].startpc = (uint32_t)l51_read_int(R);
      p->locvars[i].endpc = (uint32_t)l51_read_int(R);
    }
  }

  /* Read debug: upvalue names. */
  n = l51_read_int(R);
  if (n < 0 || n > 256)
    l51_error(R, "invalid upvalues size in Lua 5.1 bytecode");
  p->sizeupvalues = (uint32_t)n;
  if (p->sizeupvalues > 0) {
    p->upvalues = (GCstr **)calloc(p->sizeupvalues, sizeof(GCstr *));
    if (!p->upvalues) l51_error(R, "out of memory");
    for (i = 0; i < p->sizeupvalues; i++)
      p->upvalues[i] = l51_read_string(R);
  }

  p->raw_end = R->pos;
}

/* -- Lua 5.1 -> LuaJIT 2 Transpiler -------------------------------------- */

#define TR_KEXT_FLAG		0x40000000u
#define TR_KEXT_MASK		0x7ffffu
#define TR_KBASE_STR_LIM	61440u
#define TR_KBASE_NUM_LIM	65000u
#define TR_KEXT_MAX		524288u

typedef struct TrJmpFixup {
  uint32_t lj_pc;      /* Index in T->bc of the jump/for/iter instruction. */
  int32_t target51;    /* Target Lua 5.1 pc (0..sizecode). */
} TrJmpFixup;

typedef struct TrCtx {
  struct TrCtx *prev;
  L51Reader *R;
  lua_State *L;
  L51Proto *p;
  /* Emitted LuaJIT bytecode (bc[0] is FUNCF/FUNCV placeholder). */
  BCIns *bc;
  int32_t *bcline;
  uint32_t nbc;
  uint32_t capbc;
  /* Constant pools. */
  GCobj **kgc;
  uint32_t nkgc;
  uint32_t capkgc;
  uint32_t *global_slots;  /* Lua 5.1 Bx -> pinned slot + 1, per translation. */
  TValue *kn;
  uint32_t nkn;
  uint32_t capkn;
  TValue *kext;
  uint32_t nkext;
  uint32_t capkext;
  /* Jump fixups. */
  TrJmpFixup *fixups;
  uint32_t nfixups;
  uint32_t capfixups;
  /* Map from Lua 5.1 PC -> emitted LuaJIT PC. */
  uint32_t *pcmap;
  /* Pass-1 analysis buffers (owned by TrCtx for leak-free error unwind). */
  uint8_t *is_jtarget;
  int32_t *back_loop_end;
  int32_t *for_pair;
  uint8_t *mr_shift;
  int32_t *mr_prod_reg;
  uint8_t *mr_chain_head;
  uint8_t *mr_chain_member;
  int32_t *mr_chain_next;
  /* Scratch registers & frame size. */
  uint32_t tmp0, tmp1, tmp2;
  uint32_t framesize;
  /* Proto flags. */
  uint8_t lj_flags;
  /* Upvalue descriptors for this proto (from enclosing CLOSURE). */
  const uint16_t *uv_desc;
  uint8_t uv_count;
  /* Debug uvinfo/varinfo assembly buffer (freed in tr_free on unwind). */
  SBuf dbg_sb;
} TrCtx;

static void tr_free(TrCtx *T)
{
  if (T->dbg_sb.b) {
    lj_buf_free(G(T->L), &T->dbg_sb);
    T->dbg_sb.w = T->dbg_sb.e = T->dbg_sb.b = NULL;
  }
  free(T->bc);
  free(T->bcline);
  free(T->kgc);
  free(T->global_slots);
  free(T->kn);
  free(T->kext);
  free(T->fixups);
  free(T->pcmap);
  free(T->is_jtarget);
  free(T->back_loop_end);
  free(T->for_pair);
  free(T->mr_shift);
  free(T->mr_prod_reg);
  free(T->mr_chain_head);
  free(T->mr_chain_member);
  free(T->mr_chain_next);
  free(T);
}

static void tr_free_chain(TrCtx *T)
{
  while (T) {
    TrCtx *prev = T->prev;
    tr_free(T);
    T = prev;
  }
}

static LJ_NOINLINE void tr_error(TrCtx *T, const char *msg)
{
  l51_error(T->R, msg);
}

static uint32_t tr_emit(TrCtx *T, BCIns ins, int32_t line)
{
  if (T->nbc >= T->capbc) {
    uint32_t ncap = T->capbc ? T->capbc * 2 : 64;
    T->bc = (BCIns *)realloc(T->bc, ncap * sizeof(BCIns));
    T->bcline = (int32_t *)realloc(T->bcline, ncap * sizeof(int32_t));
    if (!T->bc || !T->bcline) tr_error(T, "out of memory transpiling Lua 5.1");
    T->capbc = ncap;
  }
  T->bc[T->nbc] = ins;
  T->bcline[T->nbc] = line;
  return T->nbc++;
}

static void tr_add_fixup(TrCtx *T, uint32_t lj_pc, int32_t target51)
{
  if (T->nfixups >= T->capfixups) {
    uint32_t ncap = T->capfixups ? T->capfixups * 2 : 32;
    T->fixups = (TrJmpFixup *)realloc(T->fixups, ncap * sizeof(TrJmpFixup));
    if (!T->fixups) tr_error(T, "out of memory");
    T->capfixups = ncap;
  }
  T->fixups[T->nfixups].lj_pc = lj_pc;
  T->fixups[T->nfixups].target51 = target51;
  T->nfixups++;
}

static uint32_t tr_add_kext(TrCtx *T, const TValue *tv)
{
  if (T->nkext >= TR_KEXT_MAX)
    tr_error(T, "too many constants in Lua 5.1 function");
  if (T->nkext >= T->capkext) {
    uint32_t ncap = T->capkext ? T->capkext * 2 : 64;
    T->kext = (TValue *)realloc(T->kext, ncap * sizeof(TValue));
    if (!T->kext) tr_error(T, "out of memory");
    T->capkext = ncap;
  }
  T->kext[T->nkext] = *tv;
  return TR_KEXT_FLAG | (T->nkext++);
}

static uint32_t tr_add_kgc_pinned(TrCtx *T, GCobj *o)
{
  /* Deduplicate small pools for fast BC_TGETS/BC_TSETS/BC_GGET. */
  uint32_t i;
  uint32_t limit = T->nkgc < 256 ? T->nkgc : 256;
  for (i = 0; i < limit; i++) {
    if (T->kgc[i] == o) return i;
  }
  if (T->nkgc >= 65536)
    tr_error(T, "too many GC constants in Lua 5.1 function");
  if (T->nkgc >= T->capkgc) {
    uint32_t ncap = T->capkgc ? T->capkgc * 2 : 32;
    T->kgc = (GCobj **)realloc(T->kgc, ncap * sizeof(GCobj *));
    if (!T->kgc) tr_error(T, "out of memory");
    T->capkgc = ncap;
  }
  T->kgc[T->nkgc] = o;
  return T->nkgc++;
}

/* Reuse previously emitted global name slots beyond the small-pool scan.
** The caller has already validated the index and constant type. */
static uint32_t tr_global_slot(TrCtx *T, uint32_t bx)
{
  uint32_t slot;
  if (T->nkgc < 256)
    return tr_add_kgc_pinned(T, obj2gco(T->p->k[bx].sval));
  if (!T->global_slots) {
    T->global_slots = (uint32_t *)calloc(T->p->sizek, sizeof(uint32_t));
    if (!T->global_slots) tr_error(T, "out of memory");
  }
  if (T->global_slots[bx])
    return T->global_slots[bx] - 1u;
  slot = tr_add_kgc_pinned(T, obj2gco(T->p->k[bx].sval));
  T->global_slots[bx] = slot + 1u;
  return slot;
}

static uint32_t tr_add_str(TrCtx *T, GCstr *s)
{
  uint32_t i, limit = T->nkgc < 256 ? T->nkgc : 256;
  for (i = 0; i < limit; i++) {
    if (T->kgc[i] == obj2gco(s)) return i;
  }
  if (T->nkgc < TR_KBASE_STR_LIM)
    return tr_add_kgc_pinned(T, obj2gco(s));
  {
    TValue tv;
    setstrV(T->L, &tv, s);
    return tr_add_kext(T, &tv);
  }
}

static uint32_t tr_add_num_pinned(TrCtx *T, TValue tv)
{
  uint32_t i, limit = T->nkn < 256 ? T->nkn : 256;
  for (i = 0; i < limit; i++) {
    if (T->kn[i].u64 == tv.u64) return i;
  }
  if (T->nkn >= 65536)
    tr_error(T, "too many number constants in Lua 5.1 function");
  if (T->nkn >= T->capkn) {
    uint32_t ncap = T->capkn ? T->capkn * 2 : 32;
    T->kn = (TValue *)realloc(T->kn, ncap * sizeof(TValue));
    if (!T->kn) tr_error(T, "out of memory");
    T->capkn = ncap;
  }
  T->kn[T->nkn] = tv;
  return T->nkn++;
}

static uint32_t tr_add_num(TrCtx *T, lua_Number n)
{
  TValue tv;
  uint32_t i, limit = T->nkn < 256 ? T->nkn : 256;
  setnumV(&tv, n);
  for (i = 0; i < limit; i++) {
    if (T->kn[i].u64 == tv.u64) return i;
  }
  if (T->nkn < TR_KBASE_NUM_LIM)
    return tr_add_num_pinned(T, tv);
  return tr_add_kext(T, &tv);
}

static void tr_emit_kext(TrCtx *T, uint32_t reg, uint32_t idx, int32_t line)
{
  uint32_t k = idx & TR_KEXT_MASK;
  tr_emit(T, BCINS_AD((BCOp)(BC_KEXT0 + (k >> 16)), reg, k & 0xffffu), line);
}

static void tr_emit_loadk(TrCtx *T, uint32_t dst, uint32_t kidx, int32_t line)
{
  const L51Const *kc;
  if (kidx >= T->p->sizek)
    tr_error(T, "constant index out of bounds in Lua 5.1 bytecode");
  kc = &T->p->k[kidx];
  switch (kc->type) {
  case L51_TNIL:
    tr_emit(T, BCINS_AD(BC_KPRI, dst, 0), line);
    break;
  case L51_TBOOLEAN:
    tr_emit(T, BCINS_AD(BC_KPRI, dst, kc->bval ? 2 : 1), line);
    break;
  case L51_TNUMBER: {
    lua_Number n = kc->nval;
    int32_t i32 = (int32_t)n;
    /* Preserve -0.0 via KNUM (not KSHORT 0). */
    union { double d; uint64_t u; } u;
    u.d = n;
    if ((lua_Number)i32 == n && i32 >= -32768 && i32 <= 32767 &&
        u.u != U64x(80000000,00000000)) {
      tr_emit(T, BCINS_AD(BC_KSHORT, dst, (uint16_t)(int16_t)i32), line);
    } else {
      uint32_t idx = tr_add_num(T, n);
      if (idx & TR_KEXT_FLAG) tr_emit_kext(T, dst, idx, line);
      else tr_emit(T, BCINS_AD(BC_KNUM, dst, idx), line);
    }
    break;
  }
  case L51_TSTRING: {
    uint32_t idx = tr_add_str(T, kc->sval);
    if (idx & TR_KEXT_FLAG) tr_emit_kext(T, dst, idx, line);
    else tr_emit(T, BCINS_AD(BC_KSTR, dst, idx), line);
    break;
  }
  default:
    tr_error(T, "bad constant type");
  }
}

static uint32_t tr_mat_rk(TrCtx *T, uint32_t rk, uint32_t tmp, int32_t line)
{
  if (!L51_ISK(rk)) return rk;
  tr_emit_loadk(T, tmp, L51_INDEXK(rk), line);
  return tmp;
}

static uint32_t l51_fb2int(uint32_t x)
{
  uint32_t e = (x >> 3) & 31u;
  if (e == 0) return x;
  return ((x & 7u) + 8u) << (e - 1u);
}

static int32_t tr_line(const L51Proto *p, uint32_t pc51)
{
  if (p->lineinfo && pc51 < p->sizelineinfo)
    return p->lineinfo[pc51];
  return p->linedefined > 0 ? p->linedefined : 0;
}

/* Forward declaration for recursive child proto transpilation. */
static GCproto *tr_proto(L51Reader *R, L51Proto *p,
                         const uint16_t *uv_desc, uint8_t uv_count);

static GCproto *tr_proto(L51Reader *R, L51Proto *p,
                         const uint16_t *uv_desc, uint8_t uv_count)
{
  TrCtx *T;
  uint32_t pc51;
  uint8_t *is_jtarget = NULL;
  int32_t *back_loop_end = NULL;
  int32_t *for_pair = NULL;
  uint8_t *mr_shift = NULL;
  int32_t *mr_prod_reg = NULL;
  uint8_t *mr_chain_head = NULL;
  uint8_t *mr_chain_member = NULL;
  int32_t *mr_chain_next = NULL;
  uint32_t max_shift = 0;
  uint32_t max_reg = p->maxstacksize;
  GCproto *pt;

  T = (TrCtx *)calloc(1, sizeof(TrCtx));
  if (!T) l51_error(R, "out of memory");
  T->prev = R->active_tr;
  R->active_tr = T;
  R->ls->sj_l51_tr = T;
  T->R = R;
  T->L = R->L;
  T->p = p;
  T->uv_desc = uv_desc;
  T->uv_count = uv_count;
  lj_buf_init(T->L, &T->dbg_sb);

  T->pcmap = (uint32_t *)calloc(p->sizecode + 1, sizeof(uint32_t));
  T->is_jtarget = is_jtarget = (uint8_t *)calloc(p->sizecode + 1, 1);
  T->back_loop_end = back_loop_end = (int32_t *)calloc(p->sizecode + 1, sizeof(int32_t));
  T->for_pair = for_pair = (int32_t *)malloc((p->sizecode + 1) * sizeof(int32_t));
  T->mr_shift = mr_shift = (uint8_t *)calloc(p->sizecode + 1, 1);
  T->mr_prod_reg = mr_prod_reg = (int32_t *)malloc((p->sizecode + 1) * sizeof(int32_t));
  T->mr_chain_head = mr_chain_head = (uint8_t *)calloc(p->sizecode + 1, 1);
  T->mr_chain_member = mr_chain_member = (uint8_t *)calloc(p->sizecode + 1, 1);
  T->mr_chain_next = mr_chain_next = (int32_t *)malloc((p->sizecode + 1) * sizeof(int32_t));
  if (!T->pcmap || !is_jtarget || !back_loop_end || !for_pair || !mr_shift || !mr_prod_reg ||
      !mr_chain_head || !mr_chain_member || !mr_chain_next) {
    tr_error(T, "out of memory");
  }
  for (pc51 = 0; pc51 <= p->sizecode; pc51++) {
    for_pair[pc51] = -1;
    mr_prod_reg[pc51] = -1;
    mr_chain_next[pc51] = -1;
  }

  /* -- Pass 1: CFG jump targets, validation, canonical FOR pairs, MULTRES - */
  for (pc51 = 0; pc51 < p->sizecode; pc51++) {
    uint32_t ins = p->code[pc51];
    uint32_t op = L51_GET_OP(ins);
    uint32_t a = L51_GET_A(ins);
    uint32_t b = L51_GET_B(ins);
    uint32_t c = L51_GET_C(ins);
    if (op >= L51_NUM_OPCODES)
      tr_error(T, "unknown opcode in Lua 5.1 bytecode");
    switch (op) {
    case L51_OP_MOVE:
    case L51_OP_UNM: case L51_OP_NOT: case L51_OP_LEN:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b + 1 > max_reg) max_reg = b + 1;
      break;
    case L51_OP_LOADK: case L51_OP_LOADBOOL:
    case L51_OP_GETGLOBAL: case L51_OP_SETGLOBAL:
    case L51_OP_NEWTABLE: case L51_OP_CLOSE:
      if (a + 1 > max_reg) max_reg = a + 1;
      break;
    case L51_OP_LOADNIL:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b + 1 > max_reg) max_reg = b + 1;
      break;
    case L51_OP_GETUPVAL:
    case L51_OP_SETUPVAL:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b >= p->nups)
        tr_error(T, "upvalue index out of bounds in Lua 5.1 bytecode");
      break;
    case L51_OP_GETTABLE:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_SETTABLE:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (!L51_ISK(b) && b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_SELF:
      if (a + 2 > max_reg) max_reg = a + 2;
      if (b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_ADD: case L51_OP_SUB: case L51_OP_MUL:
    case L51_OP_DIV: case L51_OP_MOD: case L51_OP_POW:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (!L51_ISK(b) && b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_CONCAT:
      if (b > c)
        tr_error(T, "invalid CONCAT range in Lua 5.1 bytecode");
      if (a + 1 > max_reg) max_reg = a + 1;
      if (c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_JMP:
    case L51_OP_FORLOOP:
    case L51_OP_FORPREP: {
      int32_t tgt = (int32_t)pc51 + 1 + L51_GET_sBx(ins);
      if (op != L51_OP_JMP && a + 4 > max_reg) max_reg = a + 4;
      if (tgt < 0 || (uint32_t)tgt > p->sizecode)
        tr_error(T, "jump target out of bounds in Lua 5.1 bytecode");
      is_jtarget[tgt] = 1;
      if (op == L51_OP_JMP && tgt <= (int32_t)pc51) {
        /* Backward JMP target -> emit BC_LOOP so while/repeat loops JIT! */
        if ((int32_t)pc51 + 1 > back_loop_end[tgt])
          back_loop_end[tgt] = (int32_t)pc51 + 1;
      }
      break;
    }
    case L51_OP_EQ: case L51_OP_LT: case L51_OP_LE:
      if (!L51_ISK(b) && b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      if (pc51 + 2 <= p->sizecode) is_jtarget[pc51 + 2] = 1;
      break;
    case L51_OP_TEST:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (pc51 + 2 <= p->sizecode) is_jtarget[pc51 + 2] = 1;
      break;
    case L51_OP_TESTSET:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b + 1 > max_reg) max_reg = b + 1;
      if (pc51 + 2 <= p->sizecode) is_jtarget[pc51 + 2] = 1;
      break;
    case L51_OP_TFORLOOP:
      if (a + 7 > max_reg) max_reg = a + 7;
      if (a + 3 + c > max_reg) max_reg = a + 3 + c;
      if (pc51 + 2 <= p->sizecode) is_jtarget[pc51 + 2] = 1;
      break;
    case L51_OP_CALL:
    case L51_OP_TAILCALL:
      if (a + 2 > max_reg) max_reg = a + 2;
      if (b > 0 && a + b + 1 > max_reg) max_reg = a + b + 1;
      if (op == L51_OP_CALL && c > 1 && a + c - 1 > max_reg) max_reg = a + c - 1;
      break;
    case L51_OP_RETURN:
      if (b > 1 && a + b - 1 > max_reg) max_reg = a + b - 1;
      break;
    case L51_OP_VARARG:
      if (b > 1 && a + b - 1 > max_reg) max_reg = a + b - 1;
      else if (a + 1 > max_reg) max_reg = a + 1;
      break;
    case L51_OP_SETLIST:
      if (a + 1 + b > max_reg) max_reg = a + 1 + b;
      if (c == 0) {
        if (pc51 + 1 >= p->sizecode)
          tr_error(T, "truncated SETLIST in Lua 5.1 bytecode");
        pc51++;
      }
      break;
    case L51_OP_CLOSURE: {
      uint32_t bx = L51_GET_Bx(ins);
      if (a + 1 > max_reg) max_reg = a + 1;
      if (bx >= p->sizep || pc51 + p->p[bx]->nups >= p->sizecode)
        tr_error(T, "invalid CLOSURE in Lua 5.1 bytecode");
      pc51 += p->p[bx]->nups;
      break;
    }
    default: break;
    }
    if (op == L51_OP_LOADBOOL && c != 0 && pc51 + 2 <= p->sizecode)
      is_jtarget[pc51 + 2] = 1;
  }

  /* Detect canonical FORPREP <-> FORLOOP pairs for native BC_FORI/BC_FORL. */
  for (pc51 = 0; pc51 < p->sizecode; pc51++) {
    uint32_t ins = p->code[pc51];
    uint32_t op = L51_GET_OP(ins);
    if (op == L51_OP_SETLIST && L51_GET_C(ins) == 0 && pc51 + 1 < p->sizecode) {
      pc51++; continue;
    }
    if (op == L51_OP_CLOSURE) {
      uint32_t bx = L51_GET_Bx(ins);
      if (bx < p->sizep) pc51 += p->p[bx]->nups;
      continue;
    }
    if (op == L51_OP_FORPREP) {
      int32_t tgt = (int32_t)pc51 + 1 + L51_GET_sBx(ins);
      if (tgt > (int32_t)pc51 && (uint32_t)tgt < p->sizecode) {
        uint32_t loop_ins = p->code[tgt];
        if (L51_GET_OP(loop_ins) == L51_OP_FORLOOP &&
            L51_GET_A(loop_ins) == L51_GET_A(ins) &&
            tgt + 1 + L51_GET_sBx(loop_ins) == (int32_t)pc51 + 1 &&
            for_pair[tgt] == -1) {
          for_pair[pc51] = tgt;
          for_pair[tgt] = (int32_t)pc51;
        }
      }
    }
  }

  /* Track MULTRES producer register for each consumer (CALL B=0, TAILCALL B=0,
  ** RETURN B=0, SETLIST B=0), and compute LJ_FR2 register shift chain.
  */
  {
    int32_t cur_mr_reg = -1;
    int32_t cur_mr_pc = -1;
    for (pc51 = 0; pc51 < p->sizecode; pc51++) {
      uint32_t ins = p->code[pc51];
      uint32_t op = L51_GET_OP(ins);
      uint32_t a = L51_GET_A(ins);
      uint32_t b = L51_GET_B(ins);
      uint32_t c = L51_GET_C(ins);
      if (is_jtarget[pc51]) { cur_mr_reg = -1; cur_mr_pc = -1; }
      if ((op == L51_OP_CALL || op == L51_OP_TAILCALL ||
           op == L51_OP_RETURN || op == L51_OP_SETLIST) && b == 0) {
        mr_prod_reg[pc51] = cur_mr_reg;
      }
      if ((op == L51_OP_CALL && c == 0) || (op == L51_OP_VARARG && b == 0)) {
        cur_mr_reg = (int32_t)a;
        cur_mr_pc = (int32_t)pc51;
      } else {
        cur_mr_reg = -1;
        cur_mr_pc = -1;
      }
      if (op == L51_OP_SETLIST && c == 0 && pc51 + 1 < p->sizecode) pc51++;
      else if (op == L51_OP_CLOSURE) {
        uint32_t bx = L51_GET_Bx(ins);
        if (bx < p->sizep) pc51 += p->p[bx]->nups;
      }
    }
    (void)cur_mr_pc;

    /* Backward pass: propagate +1 shift through CALL/TAILCALL B==0 chains,
    ** and mark MULTRES chains so all fixed-arg MOVEs are emitted BEFORE the
    ** chain head (preserving LuaJIT's invariant that a MULTRES producer is
    ** immediately followed by its consumer with zero intervening instructions).
    */
    for (pc51 = p->sizecode; pc51-- > 1; ) {
      uint32_t ins = p->code[pc51];
      uint32_t op = L51_GET_OP(ins);
      uint32_t b = L51_GET_B(ins);
      if ((op == L51_OP_CALL || op == L51_OP_TAILCALL || op == L51_OP_SETLIST) &&
          b == 0 && !is_jtarget[pc51] && mr_prod_reg[pc51] >= 0) {
        uint32_t prev_op = L51_GET_OP(p->code[pc51 - 1]);
        if ((prev_op == L51_OP_CALL && L51_GET_C(p->code[pc51 - 1]) == 0) ||
            (prev_op == L51_OP_VARARG && L51_GET_B(p->code[pc51 - 1]) == 0)) {
          if (op != L51_OP_SETLIST) {
            uint8_t s = (uint8_t)(mr_shift[pc51] + 1);
            mr_shift[pc51 - 1] = s;
            if (s > max_shift) max_shift = s;
          }
          mr_chain_next[pc51 - 1] = (int32_t)pc51;
          mr_chain_member[pc51] = 1;
        }
      }
    }
    for (pc51 = 0; pc51 < p->sizecode; pc51++) {
      if (mr_chain_next[pc51] >= 0 && !mr_chain_member[pc51])
        mr_chain_head[pc51] = 1;
    }
  }

  /* Compute frame size and scratch registers (stay within LJ_MAX_SLOTS=250). */
  if (max_reg < p->numparams + ((p->is_vararg & L51_VARARG_HASARG) ? 1u : 0u))
    max_reg = p->numparams + ((p->is_vararg & L51_VARARG_HASARG) ? 1u : 0u);
  if (max_reg < 2) max_reg = 2;
  max_reg += max_shift + 1;
  if (max_reg > 246)
    tr_error(T, "register overflow in Lua 5.1 bytecode");
  T->tmp0 = max_reg;
  T->tmp1 = max_reg + 1;
  T->tmp2 = max_reg + 2;
  T->framesize = max_reg + 3;

  /* Emit function header placeholder at bc[0]. */
  if (p->is_vararg) T->lj_flags |= PROTO_VARARG;
  tr_emit(T, BCINS_AD((T->lj_flags & PROTO_VARARG) ? BC_FUNCV : BC_FUNCF,
                       T->framesize, 0),
          p->linedefined > 0 ? p->linedefined : 0);

  /* PUC-Rio Lua 5.1 guarantees fresh stack slots [first_nonparam..maxstack-1]
  ** start as nil, and luac5.1 elides OP_LOADNIL at pc==0. Clear them once on
  ** entry (before pcmap[0]) so transpiled .luac never reads stale stack slots.
  */
  {
    uint32_t first_nonparam = p->numparams + ((p->is_vararg & L51_VARARG_HASARG) ? 1u : 0u);
    uint32_t clear_lim = p->maxstacksize > max_reg ? max_reg : p->maxstacksize;
    int32_t pline = p->linedefined > 0 ? p->linedefined : 0;
    if (clear_lim > first_nonparam) {
      if (clear_lim == first_nonparam + 1)
        tr_emit(T, BCINS_AD(BC_KPRI, first_nonparam, 0), pline);
      else
        tr_emit(T, BCINS_AD(BC_KNIL, first_nonparam, clear_lim - 1), pline);
    }
  }

  /* -- Pass 2: Emit LuaJIT 2 bytecode for all 38 Lua 5.1 opcodes ---------- */
  for (pc51 = 0; pc51 < p->sizecode; pc51++) {
    uint32_t ins = p->code[pc51];
    uint32_t op = L51_GET_OP(ins);
    uint32_t a = L51_GET_A(ins);
    uint32_t b = L51_GET_B(ins);
    uint32_t c = L51_GET_C(ins);
    uint32_t bx = L51_GET_Bx(ins);
    int32_t sbx = L51_GET_sBx(ins);
    int32_t line = tr_line(p, pc51);

    T->pcmap[pc51] = T->nbc;

    /* Emit BC_LOOP header for while/repeat loops (backward JMP targets)
    ** that aren't already canonical FORLOOP/TFORLOOP headers.
    */
    if (back_loop_end[pc51] > 0 &&
        !(pc51 > 0 && for_pair[pc51 - 1] >= 0)) {
      uint32_t lpc = tr_emit(T, BCINS_AJ(BC_LOOP, T->framesize, 0), line);
      tr_add_fixup(T, lpc, back_loop_end[pc51]);
    }

    switch (op) {
    case L51_OP_MOVE:
      tr_emit(T, BCINS_AD(BC_MOV, a, b), line);
      break;

    case L51_OP_LOADK:
      tr_emit_loadk(T, a, bx, line);
      break;

    case L51_OP_LOADBOOL:
      tr_emit(T, BCINS_AD(BC_KPRI, a, b ? 2 : 1), line);
      if (c != 0) {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
      }
      break;

    case L51_OP_LOADNIL:
      if (a == b)
        tr_emit(T, BCINS_AD(BC_KPRI, a, 0), line);
      else if (a < b)
        tr_emit(T, BCINS_AD(BC_KNIL, a, b), line);
      break;

    case L51_OP_GETUPVAL:
      tr_emit(T, BCINS_AD(BC_UGET, a, b), line);
      break;

    case L51_OP_GETGLOBAL: {
      if (bx >= p->sizek || p->k[bx].type != L51_TSTRING)
        tr_error(T, "bad GETGLOBAL constant in Lua 5.1 bytecode");
      tr_emit(T, BCINS_AD(BC_GGET, a, tr_global_slot(T, bx)), line);
      break;
    }

    case L51_OP_GETTABLE: {
      if (L51_ISK(c)) {
        uint32_t kidx = L51_INDEXK(c);
        if (kidx >= p->sizek) tr_error(T, "bad GETTABLE constant");
        if (p->k[kidx].type == L51_TSTRING) {
          uint32_t sidx = tr_add_str(T, p->k[kidx].sval);
          if (sidx <= 255) {
            tr_emit(T, BCINS_ABC(BC_TGETS, a, b, sidx), line);
            break;
          }
        } else if (p->k[kidx].type == L51_TNUMBER) {
          lua_Number n = p->k[kidx].nval;
          int32_t iv = (int32_t)n;
          /* Key 0 lives in hash part (PR-6), so only use TGETB for 1..255. */
          if ((lua_Number)iv == n && iv >= 1 && iv <= 255) {
            tr_emit(T, BCINS_ABC(BC_TGETB, a, b, (uint32_t)iv), line);
            break;
          }
        }
        tr_emit_loadk(T, T->tmp0, kidx, line);
        tr_emit(T, BCINS_ABC(BC_TGETV, a, b, T->tmp0), line);
      } else {
        tr_emit(T, BCINS_ABC(BC_TGETV, a, b, c), line);
      }
      break;
    }

    case L51_OP_SETGLOBAL: {
      if (bx >= p->sizek || p->k[bx].type != L51_TSTRING)
        tr_error(T, "bad SETGLOBAL constant in Lua 5.1 bytecode");
      tr_emit(T, BCINS_AD(BC_GSET, a, tr_global_slot(T, bx)), line);
      break;
    }

    case L51_OP_SETUPVAL:
      tr_emit(T, BCINS_AD(BC_USETV, b, a), line);
      break;

    case L51_OP_SETTABLE: {
      uint32_t rv = tr_mat_rk(T, c, T->tmp1, line);
      if (L51_ISK(b)) {
        uint32_t kidx = L51_INDEXK(b);
        if (kidx >= p->sizek) tr_error(T, "bad SETTABLE constant");
        if (p->k[kidx].type == L51_TSTRING) {
          uint32_t sidx = tr_add_str(T, p->k[kidx].sval);
          if (sidx <= 255) {
            tr_emit(T, BCINS_ABC(BC_TSETS, rv, a, sidx), line);
            break;
          }
        } else if (p->k[kidx].type == L51_TNUMBER) {
          lua_Number n = p->k[kidx].nval;
          int32_t iv = (int32_t)n;
          if ((lua_Number)iv == n && iv >= 1 && iv <= 255) {
            tr_emit(T, BCINS_ABC(BC_TSETB, rv, a, (uint32_t)iv), line);
            break;
          }
        }
        tr_emit_loadk(T, T->tmp0, kidx, line);
        tr_emit(T, BCINS_ABC(BC_TSETV, rv, a, T->tmp0), line);
      } else {
        tr_emit(T, BCINS_ABC(BC_TSETV, rv, a, b), line);
      }
      break;
    }

    case L51_OP_NEWTABLE: {
      uint32_t na = l51_fb2int(b);
      uint32_t nh = l51_fb2int(c);
      uint32_t asize = na ? (na + 1u) : 0u;
      uint32_t hbits = hsize2hbits(nh);
      if (asize > 0x7ffu) asize = 0x7ffu;
      if (hbits > 31u) hbits = 31u;
      tr_emit(T, BCINS_AD(BC_TNEW, a, asize | (hbits << 11)), line);
      break;
    }

    case L51_OP_SELF: {
      /* R(A+1) := R(B); R(A) := R(B)[RK(C)] */
      uint32_t rc = c;
      if (!L51_ISK(c) && c == a + 1) {
        tr_emit(T, BCINS_AD(BC_MOV, T->tmp2, c), line);
        rc = T->tmp2;
      }
      tr_emit(T, BCINS_AD(BC_MOV, a + 1, b), line);
      if (L51_ISK(rc)) {
        uint32_t kidx = L51_INDEXK(rc);
        if (kidx >= p->sizek) tr_error(T, "bad SELF constant");
        if (p->k[kidx].type == L51_TSTRING) {
          uint32_t sidx = tr_add_str(T, p->k[kidx].sval);
          if (sidx <= 255) {
            tr_emit(T, BCINS_ABC(BC_TGETS, a, a + 1, sidx), line);
            break;
          }
        }
        tr_emit_loadk(T, T->tmp0, kidx, line);
        tr_emit(T, BCINS_ABC(BC_TGETV, a, a + 1, T->tmp0), line);
      } else {
        tr_emit(T, BCINS_ABC(BC_TGETV, a, a + 1, rc), line);
      }
      break;
    }

    case L51_OP_ADD: case L51_OP_SUB: case L51_OP_MUL:
    case L51_OP_DIV: case L51_OP_MOD: {
      uint32_t delta = op - L51_OP_ADD;
      if (!L51_ISK(b) && L51_ISK(c)) {
        uint32_t kidx = L51_INDEXK(c);
        if (kidx < p->sizek && p->k[kidx].type == L51_TNUMBER) {
          uint32_t nidx = tr_add_num(T, p->k[kidx].nval);
          if (nidx <= 255) {
            tr_emit(T, BCINS_ABC((BCOp)(BC_ADDVN + delta), a, b, nidx), line);
            break;
          }
        }
      } else if (L51_ISK(b) && !L51_ISK(c)) {
        uint32_t kidx = L51_INDEXK(b);
        if (kidx < p->sizek && p->k[kidx].type == L51_TNUMBER) {
          uint32_t nidx = tr_add_num(T, p->k[kidx].nval);
          if (nidx <= 255) {
            tr_emit(T, BCINS_ABC((BCOp)(BC_ADDNV + delta), a, c, nidx), line);
            break;
          }
        }
      }
      {
        uint32_t rb = tr_mat_rk(T, b, T->tmp0, line);
        uint32_t rc = tr_mat_rk(T, c, T->tmp1, line);
        tr_emit(T, BCINS_ABC((BCOp)(BC_ADDVV + delta), a, rb, rc), line);
      }
      break;
    }

    case L51_OP_POW: {
      uint32_t rb = tr_mat_rk(T, b, T->tmp0, line);
      uint32_t rc = tr_mat_rk(T, c, T->tmp1, line);
      tr_emit(T, BCINS_ABC(BC_POW, a, rb, rc), line);
      break;
    }

    case L51_OP_UNM:
      tr_emit(T, BCINS_AD(BC_UNM, a, b), line);
      break;

    case L51_OP_NOT:
      tr_emit(T, BCINS_AD(BC_NOT, a, b), line);
      break;

    case L51_OP_LEN:
      tr_emit(T, BCINS_AD(BC_LEN, a, b), line);
      break;

    case L51_OP_CONCAT:
      tr_emit(T, BCINS_ABC(BC_CAT, a, b, c), line);
      break;

    case L51_OP_JMP: {
      uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
      tr_add_fixup(T, jpc, (int32_t)pc51 + 1 + sbx);
      break;
    }

    case L51_OP_EQ: case L51_OP_LT: case L51_OP_LE: {
      uint32_t rb = tr_mat_rk(T, b, T->tmp0, line);
      uint32_t rc = tr_mat_rk(T, c, T->tmp1, line);
      int next_is_jmp = (pc51 + 1 < p->sizecode &&
                         L51_GET_OP(p->code[pc51 + 1]) == L51_OP_JMP &&
                         !is_jtarget[pc51 + 1]);
      BCOp cmp_op;
      int want_true = (a != 0);
      int cond_jump = next_is_jmp ? want_true : !want_true;
      if (op == L51_OP_EQ)
        cmp_op = cond_jump ? BC_ISEQV : BC_ISNEV;
      else if (op == L51_OP_LT)
        cmp_op = cond_jump ? BC_ISLT : BC_ISGE;
      else
        cmp_op = cond_jump ? BC_ISLE : BC_ISGT;

      tr_emit(T, BCINS_AD(cmp_op, rb, rc), line);
      {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        if (next_is_jmp) {
          int32_t tgt = (int32_t)pc51 + 2 + L51_GET_sBx(p->code[pc51 + 1]);
          tr_add_fixup(T, jpc, tgt);
          pc51++;
          T->pcmap[pc51] = T->nbc;
        } else {
          tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
        }
      }
      break;
    }

    case L51_OP_TEST: {
      int next_is_jmp = (pc51 + 1 < p->sizecode &&
                         L51_GET_OP(p->code[pc51 + 1]) == L51_OP_JMP &&
                         !is_jtarget[pc51 + 1]);
      int want_true = (c != 0);
      int cond_jump = next_is_jmp ? want_true : !want_true;
      tr_emit(T, BCINS_AD(cond_jump ? BC_IST : BC_ISF, 0, a), line);
      {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        if (next_is_jmp) {
          int32_t tgt = (int32_t)pc51 + 2 + L51_GET_sBx(p->code[pc51 + 1]);
          tr_add_fixup(T, jpc, tgt);
          pc51++;
          T->pcmap[pc51] = T->nbc;
        } else {
          tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
        }
      }
      break;
    }

    case L51_OP_TESTSET: {
      int next_is_jmp = (pc51 + 1 < p->sizecode &&
                         L51_GET_OP(p->code[pc51 + 1]) == L51_OP_JMP &&
                         !is_jtarget[pc51 + 1]);
      int want_true = (c != 0);
      if (next_is_jmp) {
        tr_emit(T, BCINS_AD(want_true ? BC_ISTC : BC_ISFC, a, b), line);
        {
          uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          int32_t tgt = (int32_t)pc51 + 2 + L51_GET_sBx(p->code[pc51 + 1]);
          tr_add_fixup(T, jpc, tgt);
          pc51++;
          T->pcmap[pc51] = T->nbc;
        }
      } else {
        tr_emit(T, BCINS_AD(want_true ? BC_ISF : BC_IST, 0, b), line);
        {
          uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
        }
        tr_emit(T, BCINS_AD(BC_MOV, a, b), line);
      }
      break;
    }

    case L51_OP_CALL:
    case L51_OP_TAILCALL: {
      uint32_t sh = mr_shift[pc51];
      uint32_t dst = a + sh;
      int is_tail = (op == L51_OP_TAILCALL);
      if (b > 0) {
        uint32_t nargs = b - 1;
        uint32_t k;
        /* Shift args up by (sh + LJ_FR2) in reverse order. */
        for (k = nargs; k >= 1; k--)
          tr_emit(T, BCINS_AD(BC_MOV, dst + LJ_FR2 + k, a + k), line);
        if (sh > 0)
          tr_emit(T, BCINS_AD(BC_MOV, dst, a), line);
        /* If this CALL is the head of a MULTRES chain, pre-align all outer
        ** CALLM/CALLMT fixed args NOW (before BC_CALL) so BC_CALL is
        ** immediately followed by BC_CALLM with zero intervening MOVEs!
        */
        if (mr_chain_head[pc51]) {
          int32_t cur = mr_chain_next[pc51];
          while (cur >= 0) {
            uint32_t cins = p->code[cur];
            uint32_t cop = L51_GET_OP(cins);
            if ((cop == L51_OP_CALL || cop == L51_OP_TAILCALL) && L51_GET_B(cins) == 0) {
              uint32_t ca = L51_GET_A(cins);
              uint32_t csh = mr_shift[cur];
              uint32_t cdst = ca + csh;
              int32_t cm = mr_prod_reg[cur];
              uint32_t cnfixed = (cm > (int32_t)ca) ? (uint32_t)(cm - (int32_t)ca - 1) : 0u;
              uint32_t ck;
              for (ck = cnfixed; ck >= 1; ck--)
                tr_emit(T, BCINS_AD(BC_MOV, cdst + LJ_FR2 + ck, ca + ck), line);
              if (csh > 0)
                tr_emit(T, BCINS_AD(BC_MOV, cdst, ca), line);
            } else if (cop == L51_OP_SETLIST && L51_GET_B(cins) == 0) {
              uint32_t sa = L51_GET_A(cins);
              uint32_t sc = L51_GET_C(cins);
              uint32_t sidx0, smreg, snfixed, si;
              int32_t sm = mr_prod_reg[cur];
              if (sc == 0 && (uint32_t)cur + 1 < p->sizecode)
                sc = p->code[cur + 1];
              sidx0 = (sc - 1u) * 50u + 1u;
              smreg = (sm > (int32_t)sa) ? (uint32_t)sm : (sa + 1u);
              snfixed = smreg - sa - 1u;
              for (si = 1; si <= snfixed; si++) {
                uint32_t sk = sidx0 + si - 1u;
                if (sk <= 255u) {
                  tr_emit(T, BCINS_ABC(BC_TSETB, sa + si, sa, sk), line);
                } else {
                  uint32_t nidx = tr_add_num(T, (lua_Number)sk);
                  if (nidx & TR_KEXT_FLAG) tr_emit_kext(T, T->tmp0, nidx, line);
                  else tr_emit(T, BCINS_AD(BC_KNUM, T->tmp0, nidx), line);
                  tr_emit(T, BCINS_ABC(BC_TSETV, sa + si, sa, T->tmp0), line);
                }
              }
              if (smreg - 1u != sa)
                tr_emit(T, BCINS_AD(BC_MOV, smreg - 1u, sa), line);
            }
            cur = mr_chain_next[cur];
          }
        }
        if (is_tail) {
          tr_emit(T, BCINS_AD(BC_CALLT, dst, b), line);
          tr_emit(T, BCINS_AD(BC_RETM, dst, 0), line);
        } else {
          tr_emit(T, BCINS_ABC(BC_CALL, dst, c, b), line);
        }
      } else {
        /* B == 0: MULTRES arguments starting at M = mr_prod_reg[pc51]. */
        int32_t m = mr_prod_reg[pc51];
        uint32_t nfixed = (m > (int32_t)a) ? (uint32_t)(m - (int32_t)a - 1) : 0u;
        if (!mr_chain_member[pc51]) {
          uint32_t k;
          for (k = nfixed; k >= 1; k--)
            tr_emit(T, BCINS_AD(BC_MOV, dst + LJ_FR2 + k, a + k), line);
          if (sh > 0)
            tr_emit(T, BCINS_AD(BC_MOV, dst, a), line);
        }
        if (is_tail) {
          tr_emit(T, BCINS_AD(BC_CALLMT, dst, nfixed), line);
          tr_emit(T, BCINS_AD(BC_RETM, dst, 0), line);
        } else {
          tr_emit(T, BCINS_ABC(BC_CALLM, dst, c, nfixed), line);
        }
      }
      break;
    }

    case L51_OP_RETURN: {
      if (b > 0 && p->sizep > 0) tr_emit(T, BCINS_AJ(BC_UCLO, 0, 0), line);
      if (b == 1) {
        tr_emit(T, BCINS_AD(BC_RET0, a, 1), line);
      } else if (b == 2) {
        tr_emit(T, BCINS_AD(BC_RET1, a, 2), line);
      } else if (b > 2) {
        tr_emit(T, BCINS_AD(BC_RET, a, b), line);
      } else {
        int32_t m = mr_prod_reg[pc51];
        uint32_t nfixed = (m >= (int32_t)a) ? (uint32_t)(m - (int32_t)a) : 0u;
        tr_emit(T, BCINS_AD(BC_RETM, a, nfixed), line);
      }
      break;
    }

    case L51_OP_FORPREP: {
      if (for_pair[pc51] >= 0) {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_FORI, a, 0), line);
        tr_add_fixup(T, jpc, for_pair[pc51] + 1);
      } else {
        /* Non-canonical/obfuscated FORPREP fallback. */
        tr_emit(T, BCINS_ABC(BC_SUBVV, a, a, a + 2), line);
        {
          uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          tr_add_fixup(T, jpc, (int32_t)pc51 + 1 + sbx);
        }
      }
      break;
    }

    case L51_OP_FORLOOP: {
      if (for_pair[pc51] >= 0) {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_FORL, a, 0), line);
        tr_add_fixup(T, jpc, (int32_t)pc51 + 1 + sbx);
      } else {
        /* Non-canonical/obfuscated FORLOOP fallback:
        ** R(A) += R(A+2)
        ** if (step > 0 ? idx <= stop : stop <= idx) { R(A+3)=R(A); goto tgt; }
        */
        uint32_t j_neg, j_exit1, j_exit2, j_ok, pc_neg, pc_ok, pc_exit;
        tr_emit(T, BCINS_ABC(BC_ADDVV, a, a, a + 2), line);
        tr_emit(T, BCINS_AD(BC_KSHORT, T->tmp0, 0), line);
        tr_emit(T, BCINS_AD(BC_ISLT, a + 2, T->tmp0), line);
        j_neg = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        /* step >= 0: if not (idx <= stop) goto exit */
        tr_emit(T, BCINS_AD(BC_ISGT, a, a + 1), line);
        j_exit1 = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        j_ok = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        /* step < 0: if not (stop <= idx) goto exit */
        pc_neg = T->nbc;
        tr_emit(T, BCINS_AD(BC_ISGT, a + 1, a), line);
        j_exit2 = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        pc_ok = T->nbc;
        tr_emit(T, BCINS_AD(BC_MOV, a + 3, a), line);
        {
          uint32_t j_back = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          tr_add_fixup(T, j_back, (int32_t)pc51 + 1 + sbx);
        }
        pc_exit = T->nbc;
        setbc_j(&T->bc[j_neg], (int32_t)pc_neg - (int32_t)(j_neg + 1));
        setbc_j(&T->bc[j_ok], (int32_t)pc_ok - (int32_t)(j_ok + 1));
        setbc_j(&T->bc[j_exit1], (int32_t)pc_exit - (int32_t)(j_exit1 + 1));
        setbc_j(&T->bc[j_exit2], (int32_t)pc_exit - (int32_t)(j_exit2 + 1));
      }
      break;
    }

    case L51_OP_TFORLOOP: {
      int next_is_jmp = (pc51 + 1 < p->sizecode &&
                         L51_GET_OP(p->code[pc51 + 1]) == L51_OP_JMP &&
                         L51_GET_sBx(p->code[pc51 + 1]) < 0 &&
                         !is_jtarget[pc51 + 1]);
      tr_emit(T, BCINS_ABC(BC_ITERC, a + 3, c + 1, 3), line);
      if (next_is_jmp) {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_ITERL, a + 3, 0), line);
        int32_t tgt = (int32_t)pc51 + 2 + L51_GET_sBx(p->code[pc51 + 1]);
        tr_add_fixup(T, jpc, tgt);
        pc51++;
        T->pcmap[pc51] = T->nbc;
      } else {
        /* Non-canonical TFORLOOP: if R(A+3) ~= nil then R(A+2)=R(A+3) else skip next. */
        tr_emit(T, BCINS_AD(BC_ISEQP, a + 3, 0), line);
        {
          uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
        }
        tr_emit(T, BCINS_AD(BC_MOV, a + 2, a + 3), line);
      }
      break;
    }

    case L51_OP_SETLIST: {
      uint32_t cval = c;
      uint32_t idx0;
      if (cval == 0) {
        if (pc51 + 1 >= p->sizecode)
          tr_error(T, "truncated SETLIST in Lua 5.1 bytecode");
        pc51++;
        cval = p->code[pc51];
        T->pcmap[pc51] = T->nbc;
      }
      idx0 = (cval - 1u) * 50u + 1u;
      if (b > 0) {
        uint32_t i;
        for (i = 1; i <= b; i++) {
          uint32_t k = idx0 + i - 1u;
          if (k <= 255u) {
            tr_emit(T, BCINS_ABC(BC_TSETB, a + i, a, k), line);
          } else if (k <= 32767u) {
            tr_emit(T, BCINS_AD(BC_KSHORT, T->tmp0, k), line);
            tr_emit(T, BCINS_ABC(BC_TSETV, a + i, a, T->tmp0), line);
          } else {
            uint32_t nidx = tr_add_num(T, (lua_Number)k);
            if (nidx & TR_KEXT_FLAG) tr_emit_kext(T, T->tmp0, nidx, line);
            else tr_emit(T, BCINS_AD(BC_KNUM, T->tmp0, nidx), line);
            tr_emit(T, BCINS_ABC(BC_TSETV, a + i, a, T->tmp0), line);
          }
        }
      } else {
        /* B == 0: store fixed items a+1..m-1 (if not already pre-emitted before
        ** the MULTRES chain head), then BC_TSETM for MULTRES at m.
        */
        int32_t m = mr_prod_reg[pc51];
        uint32_t mreg = (m > (int32_t)a) ? (uint32_t)m : (a + 1u);
        uint32_t nfixed = mreg - a - 1u;
        uint32_t i;
        TValue biased;
        if (!mr_chain_member[pc51]) {
          for (i = 1; i <= nfixed; i++) {
            uint32_t k = idx0 + i - 1u;
            if (k <= 255u) {
              tr_emit(T, BCINS_ABC(BC_TSETB, a + i, a, k), line);
            } else {
              uint32_t nidx = tr_add_num(T, (lua_Number)k);
              if (nidx & TR_KEXT_FLAG) tr_emit_kext(T, T->tmp0, nidx, line);
              else tr_emit(T, BCINS_AD(BC_KNUM, T->tmp0, nidx), line);
              tr_emit(T, BCINS_ABC(BC_TSETV, a + i, a, T->tmp0), line);
            }
          }
          if (mreg - 1u != a)
            tr_emit(T, BCINS_AD(BC_MOV, mreg - 1u, a), line);
        }
        biased.u32.lo = idx0 + nfixed;
        biased.u32.hi = 0x43300000u;
        tr_emit(T, BCINS_AD(BC_TSETM, mreg, tr_add_num_pinned(T, biased)), line);
      }
      break;
    }

    case L51_OP_CLOSE:
      tr_emit(T, BCINS_AJ(BC_UCLO, a, 0), line);
      break;

    case L51_OP_CLOSURE: {
      L51Proto *child;
      uint16_t child_uv[256];
      uint32_t u;
      GCproto *cpt;
      uint32_t cidx;
      if (bx >= p->sizep)
        tr_error(T, "bad CLOSURE proto index in Lua 5.1 bytecode");
      child = p->p[bx];
      if (pc51 + child->nups >= p->sizecode)
        tr_error(T, "truncated CLOSURE pseudo-ops in Lua 5.1 bytecode");
      for (u = 0; u < child->nups; u++) {
        uint32_t pins = p->code[++pc51];
        uint32_t pop = L51_GET_OP(pins);
        uint32_t pb = L51_GET_B(pins);
        T->pcmap[pc51] = T->nbc;
        if (pop == L51_OP_MOVE)
          child_uv[u] = (uint16_t)(pb | PROTO_UV_LOCAL);
        else if (pop == L51_OP_GETUPVAL)
          child_uv[u] = (uint16_t)pb;
        else
          tr_error(T, "invalid CLOSURE upvalue pseudo-op in Lua 5.1 bytecode");
      }
      cpt = tr_proto(R, child, child_uv, child->nups);
      l51_anchor_obj(R, obj2gco(cpt), LJ_TPROTO);
      cidx = tr_add_kgc_pinned(T, obj2gco(cpt));
      T->lj_flags |= PROTO_CHILD;
      tr_emit(T, BCINS_AD(BC_FNEW, a, cidx), line);
      break;
    }

    case L51_OP_VARARG: {
      uint32_t sh = mr_shift[pc51];
      if (mr_chain_head[pc51]) {
        int32_t cur = mr_chain_next[pc51];
        while (cur >= 0) {
          uint32_t cins = p->code[cur];
          uint32_t cop = L51_GET_OP(cins);
          if ((cop == L51_OP_CALL || cop == L51_OP_TAILCALL) && L51_GET_B(cins) == 0) {
            uint32_t ca = L51_GET_A(cins);
            uint32_t csh = mr_shift[cur];
            uint32_t cdst = ca + csh;
            int32_t cm = mr_prod_reg[cur];
            uint32_t cnfixed = (cm > (int32_t)ca) ? (uint32_t)(cm - (int32_t)ca - 1) : 0u;
            uint32_t ck;
            for (ck = cnfixed; ck >= 1; ck--)
              tr_emit(T, BCINS_AD(BC_MOV, cdst + LJ_FR2 + ck, ca + ck), line);
            if (csh > 0)
              tr_emit(T, BCINS_AD(BC_MOV, cdst, ca), line);
          } else if (cop == L51_OP_SETLIST && L51_GET_B(cins) == 0) {
            uint32_t sa = L51_GET_A(cins);
            uint32_t sc = L51_GET_C(cins);
            uint32_t sidx0, smreg, snfixed, si;
            int32_t sm = mr_prod_reg[cur];
            if (sc == 0 && (uint32_t)cur + 1 < p->sizecode)
              sc = p->code[cur + 1];
            sidx0 = (sc - 1u) * 50u + 1u;
            smreg = (sm > (int32_t)sa) ? (uint32_t)sm : (sa + 1u);
            snfixed = smreg - sa - 1u;
            for (si = 1; si <= snfixed; si++) {
              uint32_t sk = sidx0 + si - 1u;
              if (sk <= 255u) {
                tr_emit(T, BCINS_ABC(BC_TSETB, sa + si, sa, sk), line);
              } else {
                uint32_t nidx = tr_add_num(T, (lua_Number)sk);
                if (nidx & TR_KEXT_FLAG) tr_emit_kext(T, T->tmp0, nidx, line);
                else tr_emit(T, BCINS_AD(BC_KNUM, T->tmp0, nidx), line);
                tr_emit(T, BCINS_ABC(BC_TSETV, sa + si, sa, T->tmp0), line);
              }
            }
            if (smreg - 1u != sa)
              tr_emit(T, BCINS_AD(BC_MOV, smreg - 1u, sa), line);
          }
          cur = mr_chain_next[cur];
        }
      }
      tr_emit(T, BCINS_ABC(BC_VARG, a + sh, b, p->numparams), line);
      break;
    }

    default:
      tr_error(T, "unknown opcode in Lua 5.1 bytecode");
    }
  }

  T->pcmap[p->sizecode] = T->nbc;

  /* Ensure function ends with a return instruction. */
  if (T->nbc <= 1 || !bc_isret_or_tail(bc_op(T->bc[T->nbc - 1]))) {
    int32_t lline = tr_line(p, p->sizecode ? p->sizecode - 1 : 0);
    if (p->sizep > 0) tr_emit(T, BCINS_AJ(BC_UCLO, 0, 0), lline);
    tr_emit(T, BCINS_AD(BC_RET0, 0, 1), lline);
  }

  /* -- Pass 3: Resolve all jump targets ----------------------------------- */
  {
    uint32_t i;
    int need_relax = 0;
    LJ_STATIC_ASSERT(sizeof(BCLine) == sizeof(int32_t));
    for (i = 0; i < T->nfixups; i++) {
      uint32_t lj_pc = T->fixups[i].lj_pc;
      int32_t tgt51 = T->fixups[i].target51;
      uint32_t tgt_lj;
      int32_t delta;
      if (tgt51 < 0 || (uint32_t)tgt51 > p->sizecode)
        tr_error(T, "jump target out of bounds in Lua 5.1 bytecode");
      tgt_lj = T->pcmap[tgt51];
      delta = (int32_t)tgt_lj - (int32_t)(lj_pc + 1);
      if (LJ_UNLIKELY(delta < -32768 || delta > 32767)) {
        if (bc_op(T->bc[lj_pc]) == BC_LOOP)
          setbc_j(&T->bc[lj_pc], 0);
        else
          need_relax = 1;
      } else {
        setbc_j(&T->bc[lj_pc], delta);
      }
    }
    if (LJ_UNLIKELY(need_relax)) {
      int32_t *tgt_in = (int32_t *)malloc(T->nbc * sizeof(int32_t));
      BCIns *bc_out = NULL;
      BCLine *lines_out = NULL;
      uint32_t *orig_to_new = NULL;
      uint32_t new_nbc = 0, pc;
      int rc;
      if (!tgt_in) tr_error(T, "out of memory");
      for (pc = 0; pc < T->nbc; pc++) {
        BCOp op = (pc > 0) ? bc_op(T->bc[pc]) : BC_FUNCF;
        if (pc > 0 && bcmode_d(op) == BCMjump) {
          int32_t j = (int32_t)bc_j(T->bc[pc]);
          if (op == BC_LOOP && (j == -1 || j == 0)) tgt_in[pc] = -1;
          else tgt_in[pc] = (int32_t)(pc + 1u) + j;
        } else {
          tgt_in[pc] = -1;
        }
      }
      for (i = 0; i < T->nfixups; i++) {
        uint32_t lj_pc = T->fixups[i].lj_pc;
        uint32_t tgt_lj = T->pcmap[T->fixups[i].target51];
        int32_t delta = (int32_t)tgt_lj - (int32_t)(lj_pc + 1);
        if (bc_op(T->bc[lj_pc]) == BC_LOOP && (delta < -32768 || delta > 32767))
          tgt_in[lj_pc] = -1;
        else
          tgt_in[lj_pc] = (int32_t)tgt_lj;
      }
      rc = sj_relax_wide_jmps(T->bc, (const BCLine *)T->bcline, tgt_in, T->nbc,
                              (uint8_t)T->framesize,
                              &bc_out, &lines_out, &new_nbc, &orig_to_new);
      free(tgt_in);
      if (rc == -1) tr_error(T, "out of memory");
      if (rc != 0) tr_error(T, "control structure too long in Lua 5.1 bytecode");
      free(T->bc);
      free(T->bcline);
      T->bc = bc_out;
      T->bcline = (int32_t *)lines_out;
      T->nbc = new_nbc;
      T->capbc = new_nbc;
      for (pc = 0; pc <= p->sizecode; pc++)
        T->pcmap[pc] = orig_to_new[T->pcmap[pc]];
      free(orig_to_new);
    }
  }

  /* If this function has child protos, ensure returns close open upvalues via UCLO
  ** (or LuaJIT's BC_RET* handles closing if needed? In LuaJIT, lj_parse emits
  ** BC_UCLO before RET when PROTO_CHILD is set; Lua 5.1 emits OP_CLOSE for blocks
  ** and relies on luaF_close on return! In LuaJIT vm_x64.dasc, BC_RET* does NOT
  ** auto-close upvalues unless BC_UCLO was emitted! So prepend BC_UCLO 0, 0 before
  ** every RET* when PROTO_CHILD is set — wait: inserting changes PCs, so even
  ** cleaner: emit BC_UCLO right in L51_OP_RETURN? Better: check if we know
  ** has_child before Pass 2 — WE DO! p->sizep > 0 tells us BEFORE Pass 2!!).
  */
  /* Note: handle PROTO_CHILD upvalue closing cleanly by checking p->sizep in
  ** a dedicated post-check or patching: actually if we didn't emit UCLO before
  ** RET when p->sizep > 0, upvalues captured from function-level locals wouldn't
  ** close on return! Let's check: we can do a clean tiny check below? No, even
  ** better — check right in L51_OP_RETURN using (p->sizep > 0)! Let's patch
  ** L51_OP_RETURN/L51_OP_TAILCALL below if needed! */

  /* -- Build native LuaJIT GCproto ---------------------------------------- */
  {
    MSize sizebc = T->nbc;
    MSize sizekgc = T->nkgc;
    MSize sizekn = T->nkn;
    MSize sizeuv = T->uv_count;
    BCLine firstline = p->linedefined > 0 ? p->linedefined : 0;
    BCLine maxline = firstline;
    BCLine numline;
    MSize i;
    size_t sizept, ofsk, ofsuv, ofsli, ofsdbg, ofsvar;
    SBuf *sb = &T->dbg_sb;
    int has_dbg = (p->sizelineinfo > 0 || p->sizelocvars > 0 || p->sizeupvalues > 0);

    for (i = 1; i < sizebc; i++) {
      if (firstline > 0 && T->bcline[i] > 0 && T->bcline[i] < firstline)
        firstline = T->bcline[i];
      if (T->bcline[i] > maxline)
        maxline = T->bcline[i];
    }
    if (p->lastlinedefined > maxline) maxline = p->lastlinedefined;
    numline = (maxline >= firstline) ? (maxline - firstline) : 0;
    /* In LuaJIT, main chunks are identified by (firstline == 0 && numline > 0). */
    if (firstline == 0 && numline == 0) numline = 1;

    /* Build uvinfo + varinfo buffer (owned by T->dbg_sb for unwind safety). */
    for (i = 0; i < sizeuv; i++) {
      GCstr *uvs = (i < p->sizeupvalues && p->upvalues[i]) ? p->upvalues[i] : NULL;
      if (uvs) {
        lj_buf_putmem(sb, strdata(uvs), uvs->len + 1);
      } else {
        lj_buf_putb(sb, '\0');
      }
    }
    ofsvar = sbuflen(sb);
    if (p->sizelocvars > 0) {
      BCPos lastpc = 0;
      for (i = 0; i < p->sizelocvars; i++) {
        GCstr *vn = p->locvars[i].varname;
        uint32_t spc51 = p->locvars[i].startpc;
        uint32_t epc51 = p->locvars[i].endpc;
        BCPos spc, epc;
        char *wp;
        if (spc51 > p->sizecode) spc51 = p->sizecode;
        if (epc51 > p->sizecode) epc51 = p->sizecode;
        spc = (spc51 == 0) ? 0 : T->pcmap[spc51];
        epc = T->pcmap[epc51];
        if (spc < lastpc) spc = lastpc;
        if (epc < spc) epc = spc;
        if (vn && vn->len > 0) {
          lj_buf_putmem(sb, strdata(vn), vn->len + 1);
        } else {
          lj_buf_putmem(sb, "(*local)", 9);
        }
        wp = lj_buf_more(sb, 10);
        wp = lj_strfmt_wuleb128(wp, spc - lastpc);
        wp = lj_strfmt_wuleb128(wp, epc - spc);
        sb->w = wp;
        lastpc = spc;
      }
    }
    lj_buf_putb(sb, '\0');

    {
      MSize sizeli = has_dbg
        ? ((sizebc - 1) << (numline < 256 ? 0 : numline < 65536 ? 1 : 2))
        : 0;
      size_t sizevar = has_dbg ? sbuflen(sb) : 0;

      sizept = sizeof(GCproto) + sizebc * sizeof(BCIns) + sizekgc * sizeof(GCRef);
      sizept = (sizept + sizeof(TValue) - 1) & ~(sizeof(TValue) - 1);
      ofsk = sizept; sizept += sizekn * sizeof(TValue);
      ofsuv = sizept; sizept += ((sizeuv + 1) & ~1u) * 2;
      ofsli = sizept; sizept += sizeli;
      ofsdbg = sizept; sizept += sizevar;

      pt = (GCproto *)lj_mem_newgco_t(T->L, (MSize)sizept, SJ_PROF_ALLOC_PROTO);
      pt->gct = ~LJ_TPROTO;
      pt->sizept = (MSize)sizept;
      pt->numparams = p->numparams;
      pt->framesize = (uint8_t)T->framesize;
      pt->sizebc = sizebc;
      pt->sizekgc = sizekgc;
      pt->sizekn = sizekn;
      pt->sizeuv = (uint8_t)sizeuv;
      pt->flags = T->lj_flags;
      pt->sj_flags = 0;
      if (p->is_vararg & L51_VARARG_HASARG) pt->sj_flags |= SJ_PROTO_HASARG;
      if (p->is_vararg & L51_VARARG_NEEDSARG) pt->sj_flags |= SJ_PROTO_NEEDSARG;
      pt->trace = 0;
      pt->kext = NULL;
      pt->sizekext = 0;
      pt->sj_luac51 = NULL;
      pt->sj_luac51_len = 0;
      pt->sj_mjit_entry = NULL;
      pt->sj_mjit_meta = NULL;
      pt->sj_mjit_calls = 0;
      pt->sj_mjit_flags = 0;
      pt->sj_mjit_t2_cnt = 0;
      pt->sj_mjit_t2_tries = 0;
      setgcref(pt->chunkname, obj2gco(p->source ? p->source : lj_str_newlit(T->L, "=?")));

      /* Copy bytecode. */
      *(uint32_t *)((char *)pt + ofsk - sizeof(GCRef) * (sizekgc + 1)) = 0;
      memcpy((char *)pt + sizeof(GCproto), T->bc, sizebc * sizeof(BCIns));

      /* Copy constants. */
      setmref(pt->k, (char *)pt + ofsk);
      for (i = 0; i < sizekgc; i++) {
        setgcref(((GCRef *)((char *)pt + ofsk))[~(ptrdiff_t)i], T->kgc[i]);
        lj_gc_objbarrier(T->L, pt, T->kgc[i]);
      }
      for (i = 0; i < sizekn; i++)
        ((TValue *)((char *)pt + ofsk))[i] = T->kn[i];

      /* Copy extended constants if any. */
      if (T->nkext > 0) {
        pt->kext = lj_mem_newvec_t(T->L, T->nkext, TValue, SJ_PROF_ALLOC_PROTO);
        pt->sizekext = T->nkext;
        for (i = 0; i < T->nkext; i++) {
          pt->kext[i] = T->kext[i];
          if (tvisgcv(&pt->kext[i]))
            lj_gc_objbarrier(T->L, pt, gcV(&pt->kext[i]));
        }
      }

      /* Copy upvalue descriptors. */
      setmref(pt->uv, (char *)pt + ofsuv);
      if (sizeuv > 0)
        memcpy((char *)pt + ofsuv, T->uv_desc, sizeuv * sizeof(uint16_t));

      /* Copy debug metadata. */
      pt->firstline = firstline;
      pt->numline = numline;
      if (has_dbg) {
        void *liptr = (char *)pt + ofsli;
        setmref(pt->lineinfo, liptr);
        for (i = 0; i < sizebc - 1; i++) {
          BCLine ln = T->bcline[i + 1];
          BCLine d = (ln >= firstline) ? (ln - firstline) : 0;
          if (numline < 256) ((uint8_t *)liptr)[i] = (uint8_t)d;
          else if (numline < 65536) ((uint16_t *)liptr)[i] = (uint16_t)d;
          else ((uint32_t *)liptr)[i] = (uint32_t)d;
        }
        setmref(pt->uvinfo, (char *)pt + ofsdbg);
        setmref(pt->varinfo, (char *)pt + ofsdbg + ofsvar);
        memcpy((char *)pt + ofsdbg, sb->b, sizevar);
      } else {
        setmref(pt->lineinfo, NULL);
        setmref(pt->uvinfo, NULL);
        setmref(pt->varinfo, NULL);
      }

      if (sb->b) {
        lj_buf_free(G(T->L), sb);
        sb->w = sb->e = sb->b = NULL;
      }

      /* Children are translated first and anchored for the remainder of
      ** translation. Attach storage directly to the first completed proto,
      ** so a later error cannot strand a separate reader-owned reference. */
      if (R->native_hdr && p->raw_end > p->raw_start) {
        size_t body = p->raw_end - p->raw_start;
        size_t chunk = R->root->raw_end;
        /* Avoid retaining a whole large chunk for a tiny escaping closure. */
        int separate = body < 4096 && body < chunk / 16;
        SJChunk51 *buf = separate ? NULL : R->shared;
        if (!buf) {
          size_t size = offsetof(SJChunk51, data) + (separate ? 12 + body : chunk);
          if (size > LJ_MAX_MEM) tr_error(T, "bytecode chunk too large");
          buf = (SJChunk51 *)lj_mem_new_t(T->L, (MSize)size, SJ_PROF_ALLOC_PROTO);
          buf->refs = 0;
          buf->bytes = (MSize)size;
          if (separate) {
            memcpy(buf->data, R->raw_header, 12);
            memcpy(buf->data + 12, R->data + p->raw_start, body);
          } else {
            memcpy(buf->data, R->data, chunk);
            R->shared = buf;
          }
        }
        buf->refs++;
        pt->sj_luac51 = buf;
        pt->sj_luac51_len = (MSize)body;
        pt->sj_luac51_offset = separate ? 12 : (MSize)p->raw_start;
      }
    }
  }

  R->active_tr = T->prev;
  R->ls->sj_l51_tr = R->active_tr;
  tr_free(T);
#ifdef SJ_VERIFIER
  sj_bc_verify_proto(pt, "sj_luac51");
#endif
  return pt;
}

/* -- Entry point called from lj_bcread() --------------------------------- */

GCproto *sj_luac51_read(LexState *ls)
{
  lua_State *L = ls->L;
  L51Reader R;
  uint8_t hdr[12];
  GCproto *pt;
  GCstr *chunkname;

  /* Reuse ls->sb as the contiguous stream buffer so lj_lex_cleanup() frees it
  ** unconditionally even if a streaming lua_Reader callback or allocator throws.
  ** Note: bcread_want(ls, 3) may have already copied ls->p..ls->pe into ls->sb
  ** when chunk #1 had <4 bytes (e.g. "\x1bL" + "uaQ..."); handle that overlap
  ** in-place before prepending the leading '\x1b'. */
  {
    MSize tail_len = (ls->p < ls->pe) ? (MSize)(ls->pe - ls->p) : 0;
    if (sbuflen(&ls->sb) > 0) {
      size_t p_ofs = (size_t)(ls->p - ls->sb.b);
      lj_assertLS(ls->pe == ls->sb.w, "bad luac51 input buffer");
      lj_buf_more(&ls->sb, 1);
      memmove(ls->sb.b + 1, ls->sb.b + p_ofs, tail_len);
      ls->sb.b[0] = (char)(uint8_t)L51_SIGNATURE[0];
      ls->sb.w = ls->sb.b + 1 + tail_len;
    } else {
      lj_buf_reset(&ls->sb);
      lj_buf_putb(&ls->sb, (uint8_t)L51_SIGNATURE[0]);
      if (tail_len > 0)
        lj_buf_putmem(&ls->sb, ls->p, tail_len);
    }
    ls->p = ls->pe;
  }

  memset(&R, 0, sizeof(R));
  R.L = L;
  R.ls = ls;
  R.full_buf = &ls->sb;
  R.data = (const uint8_t *)ls->sb.b;
  R.len = sbuflen(&ls->sb);
  R.pos = 0;

  /* Anchor table on stack to protect parsed strings & child protos from GC. */
  R.anchor = lj_tab_new(L, 0, 0);
  settabV(L, L->top++, R.anchor);

  /* Validate 12-byte PUC-Rio Lua 5.1 header. */
  l51_ensure(&R, 12, "truncated Lua 5.1 bytecode header");
  l51_read_bytes(&R, hdr, 12);
  memcpy(R.raw_header, hdr, 12);
  if (memcmp(hdr, L51_SIGNATURE, 4) != 0 ||
      hdr[4] != L51_VERSION ||
      hdr[5] != L51_FORMAT ||
      hdr[9] != 4 || hdr[10] != 8 || hdr[11] != 0)
    l51_error(&R, "incompatible Lua 5.1 bytecode header");
  {
    int host_le = LJ_LE ? 1 : 0;
    R.swap = (hdr[6] != host_le);
  }
  R.sz_int = hdr[7];
  R.sz_sizet = hdr[8];
  R.sz_ins = hdr[9];
  R.sz_num = hdr[10];
  R.native_hdr = (!R.swap && R.sz_int == 4 && R.sz_sizet == (uint8_t)sizeof(size_t) &&
                  R.sz_ins == 4 && R.sz_num == (uint8_t)sizeof(lua_Number));

  chunkname = lj_str_newz(L, (ls->chunkarg && ls->chunkarg[0] != 0x1b) ? ls->chunkarg : "=?");
  l51_anchor_obj(&R, obj2gco(chunkname), LJ_TSTR);

  l51_read_proto(&R, chunkname, 0, &R.root);
  {
    uint16_t top_uv[256];
    memset(top_uv, 0, sizeof(top_uv));
    pt = tr_proto(&R, R.root, top_uv, R.root->nups);
  }

  l51_free_proto(R.root);
  R.root = NULL;
  ls->sj_l51_root = NULL;
  ls->sj_l51_tr = NULL;
  R.full_buf = NULL;
  lj_buf_reset(&ls->sb);
  L->top--; /* Pop anchor table. */
  return pt;
}

/* ========================================================================
** PR-4: Standard PUC-Rio Lua 5.1 (\x1bLuaQ) bytecode emitter (string.dump)
** ======================================================================== */

#define L51_PACK_ABC(op, a, b, c) \
  (((uint32_t)(op) & 0x3fu) | (((uint32_t)(a) & 0xffu) << 6) | \
   (((uint32_t)(c) & 0x1ffu) << 14) | (((uint32_t)(b) & 0x1ffu) << 23))
#define L51_PACK_ABx(op, a, bx) \
  (((uint32_t)(op) & 0x3fu) | (((uint32_t)(a) & 0xffu) << 6) | \
   (((uint32_t)(bx) & 0x3ffffu) << 14))
#define L51_PACK_AsBx(op, a, sbx) \
  L51_PACK_ABx((op), (a), (uint32_t)((int32_t)(sbx) + 131071))

typedef struct DumpBuf {
  uint8_t *buf;
  size_t len;
  size_t cap;
  int oom;
} DumpBuf;

static void db_write(DumpBuf *D, const void *src, size_t n)
{
  if (D->oom || n == 0) return;
  if (D->len + n > D->cap) {
    size_t ncap = D->cap ? D->cap * 2 : 256;
    while (ncap < D->len + n) ncap *= 2;
    {
      uint8_t *nb = (uint8_t *)realloc(D->buf, ncap);
      if (!nb) { D->oom = 1; return; }
      D->buf = nb;
      D->cap = ncap;
    }
  }
  memcpy(D->buf + D->len, src, n);
  D->len += n;
}

static void db_byte(DumpBuf *D, uint8_t v) { db_write(D, &v, 1); }
static void db_int(DumpBuf *D, int32_t v) { db_write(D, &v, 4); }
static void db_u32(DumpBuf *D, uint32_t v) { db_write(D, &v, 4); }
static void db_sizet(DumpBuf *D, size_t v) { db_write(D, &v, sizeof(size_t)); }
static void db_num(DumpBuf *D, lua_Number v) { db_write(D, &v, sizeof(lua_Number)); }

static void db_str(DumpBuf *D, const char *s, size_t len)
{
  if (!s) {
    db_sizet(D, 0);
  } else {
    db_sizet(D, len + 1);
    if (len) db_write(D, s, len);
    db_byte(D, 0);
  }
}

static uint32_t l51_int2fb(uint32_t x)
{
  uint32_t e = 0;
  while (x >= 16) {
    x = (x + 1) >> 1;
    e++;
  }
  if (x < 8) return x;
  return ((e + 1) << 3) | (x - 8);
}

typedef struct RevFixup {
  uint32_t pc51;
  uint32_t tgt_lj;  /* Target LuaJIT pc (1..sizebc-1, or sizebc for end). */
  int is_forprep;   /* If 1, jump to target's FORLOOP (tgt_lj - 1). */
} RevFixup;

typedef struct RevCtx {
  lua_State *L;
  GCproto *pt;
  int strip;
  int err;
  uint32_t *code;
  int32_t *lines;
  uint32_t ncode, capcode;
  L51Const *k;
  uint32_t nk, capk;
  uint32_t *khash;
  uint32_t khash_mask;
  GCproto **children;
  uint32_t nchildren, capchildren;
  RevFixup *fixups;
  uint32_t nfixups, capfixups;
  uint32_t *pcmap; /* lj_pc (0..sizebc) -> pc51 */
  uint32_t tmp0, tmp1, tmp2, tmp3;
  uint32_t maxstack;
} RevCtx;

static void rev_free(RevCtx *C)
{
  free(C->code);
  free(C->lines);
  free(C->k);
  free(C->khash);
  free(C->children);
  free(C->fixups);
  free(C->pcmap);
}

static uint32_t rev_emit(RevCtx *C, uint32_t ins, int32_t line)
{
  if (C->err) return 0;
  if (C->ncode >= C->capcode) {
    uint32_t ncap = C->capcode ? C->capcode * 2 : 64;
    uint32_t *nc = (uint32_t *)realloc(C->code, ncap * sizeof(uint32_t));
    int32_t *nl = (int32_t *)realloc(C->lines, ncap * sizeof(int32_t));
    if (!nc || !nl) { C->err = 1; free(nc); free(nl); return 0; }
    C->code = nc; C->lines = nl; C->capcode = ncap;
  }
  C->code[C->ncode] = ins;
  C->lines[C->ncode] = line;
  return C->ncode++;
}

static void rev_fixup(RevCtx *C, uint32_t pc51, uint32_t tgt_lj, int is_forprep)
{
  if (C->err) return;
  if (C->nfixups >= C->capfixups) {
    uint32_t ncap = C->capfixups ? C->capfixups * 2 : 32;
    RevFixup *nf = (RevFixup *)realloc(C->fixups, ncap * sizeof(RevFixup));
    if (!nf) { C->err = 1; return; }
    C->fixups = nf; C->capfixups = ncap;
  }
  C->fixups[C->nfixups].pc51 = pc51;
  C->fixups[C->nfixups].tgt_lj = tgt_lj;
  C->fixups[C->nfixups].is_forprep = is_forprep;
  C->nfixups++;
}

static uint32_t rev_khash_val(L51Const kc)
{
  uint64_t h = (uint64_t)kc.type + 1u;
  if (kc.type == L51_TBOOLEAN) {
    h ^= (uint64_t)kc.bval << 8;
  } else if (kc.type == L51_TNUMBER) {
    uint64_t bits = 0;
    memcpy(&bits, &kc.nval, sizeof(lua_Number));
    h ^= bits;
  } else if (kc.type == L51_TSTRING) {
    h ^= (uintptr_t)kc.sval;
  }
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  return (uint32_t)h;
}

static int rev_k_eq(const L51Const *a, const L51Const *b)
{
  if (a->type != b->type) return 0;
  if (a->type == L51_TNIL) return 1;
  if (a->type == L51_TBOOLEAN) return a->bval == b->bval;
  if (a->type == L51_TNUMBER)
    return memcmp(&a->nval, &b->nval, sizeof(lua_Number)) == 0;
  if (a->type == L51_TSTRING) return a->sval == b->sval;
  return 0;
}

static int rev_khash_grow(RevCtx *C, uint32_t nsize)
{
  uint32_t *nh = (uint32_t *)calloc(nsize, sizeof(uint32_t));
  uint32_t mask = nsize - 1u;
  uint32_t i;
  if (!nh) { C->err = 1; return 0; }
  for (i = 0; i < C->nk; i++) {
    uint32_t pos = rev_khash_val(C->k[i]) & mask;
    while (nh[pos]) pos = (pos + 1u) & mask;
    nh[pos] = i + 1u;
  }
  free(C->khash);
  C->khash = nh;
  C->khash_mask = mask;
  return 1;
}

static uint32_t rev_add_k(RevCtx *C, L51Const kc)
{
  uint32_t h, pos;
  if (C->err) return 0;
  if (!C->khash) {
    if (!rev_khash_grow(C, 64)) return 0;
  }
  h = rev_khash_val(kc);
  pos = h & C->khash_mask;
  while (C->khash[pos]) {
    uint32_t idx = C->khash[pos] - 1u;
    if (rev_k_eq(&C->k[idx], &kc)) return idx;
    pos = (pos + 1u) & C->khash_mask;
  }
  if (C->nk >= 262144) { C->err = 1; return 0; }
  if (C->nk >= C->capk) {
    uint32_t ncap = C->capk ? C->capk * 2 : 32;
    L51Const *nk = (L51Const *)realloc(C->k, ncap * sizeof(L51Const));
    if (!nk) { C->err = 1; return 0; }
    C->k = nk; C->capk = ncap;
  }
  if ((C->nk + 1u) * 2u > C->khash_mask + 1u) {
    if (!rev_khash_grow(C, (C->khash_mask + 1u) * 2u)) return 0;
    pos = h & C->khash_mask;
    while (C->khash[pos]) pos = (pos + 1u) & C->khash_mask;
  }
  C->k[C->nk] = kc;
  C->khash[pos] = C->nk + 1u;
  return C->nk++;
}

static uint32_t rev_kstr(RevCtx *C, GCstr *s)
{
  L51Const kc;
  kc.type = L51_TSTRING; kc.bval = 0; kc.nval = 0; kc.sval = s;
  return rev_add_k(C, kc);
}

static uint32_t rev_knum(RevCtx *C, lua_Number n)
{
  L51Const kc;
  kc.type = L51_TNUMBER; kc.bval = 0; kc.nval = n; kc.sval = NULL;
  return rev_add_k(C, kc);
}

static uint32_t rev_ktv(RevCtx *C, cTValue *tv)
{
  L51Const kc;
  memset(&kc, 0, sizeof(kc));
  if (tvisnil(tv)) kc.type = L51_TNIL;
  else if (tvisbool(tv)) { kc.type = L51_TBOOLEAN; kc.bval = boolV(tv); }
  else if (tvisnum(tv)) { kc.type = L51_TNUMBER; kc.nval = numV(tv); }
  else if (tvisint(tv)) { kc.type = L51_TNUMBER; kc.nval = (lua_Number)intV(tv); }
  else if (tvisstr(tv)) { kc.type = L51_TSTRING; kc.sval = strV(tv); }
  else { C->err = 1; return 0; }
  return rev_add_k(C, kc);
}

static uint32_t rev_rk_or_load(RevCtx *C, uint32_t kidx, uint32_t tmp, int32_t line)
{
  if (kidx < 256) return kidx | L51_BITRK;
  rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, tmp, kidx), line);
  return tmp;
}

static void rev_load_tv(RevCtx *C, uint32_t reg, cTValue *v, int32_t line)
{
  if (tvisnil(v)) {
    rev_emit(C, L51_PACK_ABC(L51_OP_LOADNIL, reg, reg, 0), line);
  } else if (tvisbool(v)) {
    rev_emit(C, L51_PACK_ABC(L51_OP_LOADBOOL, reg, boolV(v) ? 1 : 0, 0), line);
  } else {
    rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, reg, rev_ktv(C, v)), line);
  }
}

static void rev_load_num_tracked(RevCtx *C, uint32_t a, lua_Number n, int32_t line,
                                 uint8_t *reg_int_valid, lua_Number *reg_int,
                                 const uint8_t *reg_captured)
{
  int is_exact_int = (n != 0.0 && n > -4503599627370496.0 &&
                      n < 4503599627370496.0 && (lua_Number)(int64_t)n == n);
  int track_ok = (is_exact_int && !reg_captured[a]);
  int high_k = (C->nk >= 32768u || C->pt->sizekn + C->pt->sizekext >= 65536u);
  if (track_ok && high_k && reg_int_valid[a] && reg_int[a] + 1.0 == n) {
    uint32_t rk1 = rev_rk_or_load(C, rev_knum(C, 1.0), C->tmp0, line);
    rev_emit(C, L51_PACK_ABC(L51_OP_ADD, a, a, rk1), line);
    reg_int[a] = n;
    reg_int_valid[a] = 1;
    return;
  }
  if (is_exact_int && C->nk >= 240000u) {
    /* Constant-pool pressure fallback: synthesize exact integer via base-4096
    ** (2-limb up to 4096^2, 3-limb up to 4096^3) using reusable constants.
    */
    int neg = (n < 0.0);
    double an = neg ? -n : n;
    if (an < 16777216.0) {
      uint32_t u = (uint32_t)an;
      uint32_t hi = (u / 4096u) * 4096u;
      uint32_t lo = u % 4096u;
      rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, a, rev_knum(C, (lua_Number)hi)), line);
      if (lo != 0u) {
        uint32_t rlo = rev_rk_or_load(C, rev_knum(C, (lua_Number)lo), C->tmp0, line);
        rev_emit(C, L51_PACK_ABC(L51_OP_ADD, a, a, rlo), line);
      }
      if (neg) rev_emit(C, L51_PACK_ABC(L51_OP_UNM, a, a, 0), line);
      if (track_ok) { reg_int[a] = n; reg_int_valid[a] = 1; }
      else reg_int_valid[a] = 0;
      return;
    } else if (an < 68719476736.0) {
      uint64_t u = (uint64_t)an;
      uint32_t q2 = (uint32_t)(u / 16777216ULL);
      uint32_t rem = (uint32_t)(u % 16777216ULL);
      uint32_t hi = (rem / 4096u) * 4096u;
      uint32_t lo = rem % 4096u;
      uint32_t rk_base = rev_rk_or_load(C, rev_knum(C, 16777216.0), C->tmp0, line);
      rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, a, rev_knum(C, (lua_Number)q2)), line);
      rev_emit(C, L51_PACK_ABC(L51_OP_MUL, a, a, rk_base), line);
      if (hi != 0u) {
        uint32_t rhi = rev_rk_or_load(C, rev_knum(C, (lua_Number)hi), C->tmp0, line);
        rev_emit(C, L51_PACK_ABC(L51_OP_ADD, a, a, rhi), line);
      }
      if (lo != 0u) {
        uint32_t rlo = rev_rk_or_load(C, rev_knum(C, (lua_Number)lo), C->tmp0, line);
        rev_emit(C, L51_PACK_ABC(L51_OP_ADD, a, a, rlo), line);
      }
      if (neg) rev_emit(C, L51_PACK_ABC(L51_OP_UNM, a, a, 0), line);
      if (track_ok) { reg_int[a] = n; reg_int_valid[a] = 1; }
      else reg_int_valid[a] = 0;
      return;
    }
  }
  rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, a, rev_knum(C, n)), line);
  if (track_ok) {
    reg_int[a] = n;
    reg_int_valid[a] = 1;
  } else {
    reg_int_valid[a] = 0;
  }
}

static uint32_t rev_add_child(RevCtx *C, GCproto *child)
{
  uint32_t i;
  for (i = 0; i < C->nchildren; i++)
    if (C->children[i] == child) return i;
  if (C->nchildren >= C->capchildren) {
    uint32_t ncap = C->capchildren ? C->capchildren * 2 : 8;
    GCproto **np = (GCproto **)realloc(C->children, ncap * sizeof(GCproto *));
    if (!np) { C->err = 1; return 0; }
    C->children = np; C->capchildren = ncap;
  }
  C->children[C->nchildren] = child;
  return C->nchildren++;
}

static int rev_dump_proto(lua_State *L, GCproto *pt, DumpBuf *D, int strip);

static int rev_dump_proto(lua_State *L, GCproto *pt, DumpBuf *D, int strip)
{
  if (pt->sj_luac51 && !strip) {
    const uint8_t *body = pt->sj_luac51->data + pt->sj_luac51_offset;
    size_t len = pt->sj_luac51_len, slen;
    memcpy(&slen, body, sizeof(slen));
    if (!slen) {
      /* The original parent supplied the source. Standalone dumps must
      ** carry it explicitly even after that parent has been collected. */
      GCstr *source = proto_chunkname(pt);
      slen = source->len + 1;
      db_write(D, &slen, sizeof(slen));
      db_write(D, strdata(source), slen);
      body += sizeof(slen);
      len -= sizeof(slen);
    }
    db_write(D, body, len);
    return D->oom ? 1 : 0;
  }

  {
    RevCtx C;
    MSize nbc = pt->sizebc;
    BCIns *insbuf;
    uint8_t *rev_shift;
    MSize pc;

    memset(&C, 0, sizeof(C));
    C.L = L;
    C.pt = pt;
    C.strip = strip;

    insbuf = (BCIns *)malloc(nbc * sizeof(BCIns));
    rev_shift = (uint8_t *)calloc(nbc + 1, 1);
    C.pcmap = (uint32_t *)calloc(nbc + 1, sizeof(uint32_t));
    if (!insbuf || !rev_shift || !C.pcmap) {
      free(insbuf); free(rev_shift); rev_free(&C);
      return 1;
    }

    /* Copy and unpatch any JIT-modified loop instructions. */
    memcpy(insbuf, proto_bc(pt), nbc * sizeof(BCIns));
#if LJ_HASJIT
    if ((pt->flags & PROTO_ILOOP) || pt->trace) {
      jit_State *J = L2J(L);
      for (pc = 1; pc < nbc; pc++) {
        BCOp op = bc_op(insbuf[pc]);
        if (op == BC_IFORL || op == BC_IITERL || op == BC_ILOOP || op == BC_JFORI) {
          setbc_op(&insbuf[pc], (BCOp)(op - BC_IFORL + BC_FORL));
          if (op == BC_JFORI) setbc_op(&insbuf[pc], BC_FORI);
        } else if (op == BC_JFORL || op == BC_JITERL || op == BC_JLOOP) {
          insbuf[pc] = traceref(J, bc_d(insbuf[pc]))->startins;
        }
      }
    }
#endif

    /* Identify MULTRES chains (skipping UCLO 0,0 before RET or CALLT).
    ** In PUC-Rio Lua 5.1 (ldebug.c:luaG_checkopenop), every MULTRES producer
    ** (CALL C=0 or VARARG B=0) MUST be immediately followed by its consumer
    ** (CALL B=0, TAILCALL B=0, RETURN B=0, SETLIST B=0) with ZERO instructions
    ** in between. We therefore emit all register-alignment MOVEs *before* the
    ** head of each MULTRES chain!
    */
    uint8_t *skip_uclo = (uint8_t *)calloc(nbc + 1, 1);
    uint8_t *mr_chain_head = (uint8_t *)calloc(nbc + 1, 1);
    uint8_t *mr_is_consumer = (uint8_t *)calloc(nbc + 1, 1);
    int32_t *mr_chain_next = (int32_t *)malloc((nbc + 1) * sizeof(int32_t));
    uint8_t *is_jtarget = (uint8_t *)calloc(nbc + 1, 1);
    uint8_t reg_int_valid[256];
    uint8_t reg_captured[256];
    lua_Number reg_int[256];
    if (!skip_uclo || !mr_chain_head || !mr_is_consumer || !mr_chain_next || !is_jtarget) {
      free(skip_uclo); free(mr_chain_head); free(mr_is_consumer);
      free(mr_chain_next); free(is_jtarget);
      free(insbuf); free(rev_shift); rev_free(&C);
      return 1;
    }
    for (pc = 0; pc <= nbc; pc++) mr_chain_next[pc] = -1;
    memset(reg_int_valid, 0, sizeof(reg_int_valid));
    memset(reg_captured, 0, sizeof(reg_captured));
    memset(reg_int, 0, sizeof(reg_int));
    if (pt->flags & PROTO_CHILD) {
      MSize kgc_i;
      for (kgc_i = 0; kgc_i < pt->sizekgc; kgc_i++) {
        GCobj *o = proto_kgc(pt, ~(ptrdiff_t)kgc_i);
        if (o->gch.gct == ~LJ_TPROTO) {
          GCproto *cpt = gco2pt(o);
          uint32_t u;
          for (u = 0; u < cpt->sizeuv; u++) {
            uint16_t uv = proto_uv(cpt)[u];
            if (uv & PROTO_UV_LOCAL)
              reg_captured[uv & 0xffu] = 1;
          }
        }
      }
    }

    for (pc = 1; pc < nbc; pc++) {
      BCIns ins = insbuf[pc];
      BCOp op = bc_op(ins);
      if (op <= BC_ISF) {
        if (pc + 2 <= nbc) is_jtarget[pc + 2] = 1;
      } else if (op == BC_JMP || op == BC_UCLO || op == BC_FORI ||
                 op == BC_FORL || op == BC_ITERL || op == BC_ISNEXT ||
                 op == BC_LOOP) {
        int32_t tgt = (int32_t)pc + 1 + bc_j(ins);
        if (tgt >= 0 && (MSize)tgt <= nbc) {
          if (is_jtarget[tgt] < 255) is_jtarget[tgt]++;
        }
      }
    }

    /* Inline PROTO_FIXUP_RETURN trampolines (BC_UCLO 0, +j -> RET/RETM/CALLT/CALLMT).
    ** In Lua 5.1, OP_RETURN and OP_TAILCALL implicitly close open upvalues, and
    ** luaG_checkopenop forbids OP_CLOSE/OP_JMP between a MULTRES producer and its
    ** consumer (BC_CALLMT / BC_RETM).
    */
    for (pc = 1; pc < nbc; pc++) {
      if (bc_op(insbuf[pc]) == BC_UCLO && bc_a(insbuf[pc]) == 0 && bc_j(insbuf[pc]) > 0) {
        MSize tgt = (MSize)((int32_t)pc + 1 + bc_j(insbuf[pc]));
        if (tgt < nbc && bc_isret_or_tail(bc_op(insbuf[tgt]))) {
          BCOp top = bc_op(insbuf[tgt]);
          insbuf[pc] = insbuf[tgt];
          if (is_jtarget[tgt] == 1 && tgt > 1 && bc_isret_or_tail(bc_op(insbuf[tgt - 1]))) {
            skip_uclo[tgt] = 1;
            if ((top == BC_CALLT || top == BC_CALLMT) && tgt + 1 < nbc &&
                bc_op(insbuf[tgt + 1]) == BC_RETM &&
                bc_a(insbuf[tgt + 1]) == bc_a(insbuf[tgt]) &&
                bc_d(insbuf[tgt + 1]) == 0 && is_jtarget[tgt + 1] == 0) {
              skip_uclo[tgt + 1] = 1;
            }
          }
        }
      }
    }

    for (pc = 1; pc + 1 < nbc; pc++) {
      if (bc_op(insbuf[pc]) == BC_UCLO && bc_a(insbuf[pc]) == 0 && bc_j(insbuf[pc]) == 0 &&
          bc_isret_or_tail(bc_op(insbuf[pc + 1]))) {
        skip_uclo[pc] = 1;
      }
    }

    /* Forward pass: link MULTRES producer -> consumer (skipping skip_uclo)
    ** and compute upward shift rev_shift[pc] for each consumer.
    */
    for (pc = 1; pc < nbc; pc++) {
      BCOp op = bc_op(insbuf[pc]);
      int is_mr_prod = ((op == BC_CALL && bc_b(insbuf[pc]) == 0) ||
                        (op == BC_CALLM && bc_b(insbuf[pc]) == 0) ||
                        (op == BC_VARG && bc_b(insbuf[pc]) == 0));
      if (is_mr_prod) {
        MSize next = pc + 1;
        while (next < nbc && skip_uclo[next]) next++;
        if (next < nbc) {
          BCOp nop = bc_op(insbuf[next]);
          if (nop == BC_CALLM || nop == BC_CALLMT) {
            mr_chain_next[pc] = (int32_t)next;
            mr_is_consumer[next] = 1;
            rev_shift[next] = (uint8_t)(rev_shift[pc] + LJ_FR2);
          } else if (nop == BC_RETM || nop == BC_TSETM) {
            mr_chain_next[pc] = (int32_t)next;
            mr_is_consumer[next] = 1;
            rev_shift[next] = rev_shift[pc];
          }
        }
      }
    }
    for (pc = 1; pc < nbc; pc++) {
      if (mr_chain_next[pc] >= 0 && !mr_is_consumer[pc])
        mr_chain_head[pc] = 1;
    }

    /* Propagate non-50-aligned BC_TSETM remainder shift backward onto all
    ** producers in that MULTRES chain so existing elements [blk_start..idx0-1]
    ** sit in tbl+1..tbl+rem and MULTRES lands at tbl+rem+1 for a single exact
    ** OP_SETLIST (preserving nil holes and never using a temp table or OP_LEN).
    */
    for (pc = 1; pc < nbc; pc++) {
      if (mr_chain_head[pc]) {
        MSize tail = pc;
        while (mr_chain_next[tail] >= 0) tail = (MSize)mr_chain_next[tail];
        if (bc_op(insbuf[tail]) == BC_TSETM) {
          uint32_t idx0 = proto_knumtv(pt, bc_d(insbuf[tail]))->u32.lo;
          uint32_t rem = (idx0 >= 1) ? ((idx0 - 1u) % 50u) : 0u;
          if (rem > 0) {
            MSize cur = pc;
            while (cur != tail) {
              rev_shift[cur] = (uint8_t)(rev_shift[cur] + rem);
              cur = (MSize)mr_chain_next[cur];
            }
          }
        }
      }
    }

    /* Scratch registers above pt->framesize + max upward shift. */
    {
      uint32_t max_up = 0;
      for (pc = 1; pc < nbc; pc++)
        if (rev_shift[pc] > max_up) max_up = rev_shift[pc];
      C.tmp0 = pt->framesize + max_up;
      C.tmp1 = C.tmp0 + 1;
      C.tmp2 = C.tmp0 + 2;
      C.tmp3 = C.tmp0 + 3;
      C.maxstack = C.tmp0 + 4;
      if (C.maxstack > 250) { C.err = 1; }
    }

    for (pc = 1; pc < nbc && !C.err; pc++) {
      BCIns ins = insbuf[pc];
      BCOp op = bc_op(ins);
      uint32_t a = bc_a(ins);
      uint32_t b = bc_b(ins);
      uint32_t c = bc_c(ins);
      uint32_t d = bc_d(ins);
      int32_t j = bc_j(ins);
      int32_t line = strip ? 0 : (int32_t)lj_debug_line(pt, (BCPos)pc);

      C.pcmap[pc] = C.ncode;

      if (is_jtarget[pc]) memset(reg_int_valid, 0, sizeof(reg_int_valid));

      if (skip_uclo[pc]) continue;

      /* Before the head of a MULTRES chain, pre-align the head (highest regs)
      ** and all outer consumers (innermost outward) so every MULTRES producer
      ** is IMMEDIATELY followed by its consumer (required by luaG_checkopenop).
      */
      if (mr_chain_head[pc]) {
        if (op == BC_CALL) {
          uint32_t sh0 = rev_shift[pc];
          uint32_t dst0 = a + sh0;
          uint32_t nargs = c - 1;
          uint32_t k;
          if (dst0 > a + LJ_FR2) {
            for (k = nargs; k >= 1; k--)
              rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst0 + k, a + LJ_FR2 + k, 0), line);
          } else if (dst0 < a + LJ_FR2) {
            for (k = 1; k <= nargs; k++)
              rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst0 + k, a + LJ_FR2 + k, 0), line);
          }
          if (sh0 > 0)
            rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst0, a, 0), line);
        }
        {
          int32_t nxt = mr_chain_next[pc];
          while (nxt >= 0) {
            {
              BCIns nins = insbuf[nxt];
              BCOp nop = bc_op(nins);
              uint32_t na = bc_a(nins);
              uint32_t sh = rev_shift[nxt];
              if (nop == BC_CALLM || nop == BC_CALLMT) {
                uint32_t dst = na + sh;
                uint32_t nfixed = (nop == BC_CALLM) ? bc_c(nins) : bc_d(nins);
                uint32_t k;
                for (k = nfixed; k >= 1; k--) {
                  if (dst + k != na + LJ_FR2 + k)
                    rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst + k, na + LJ_FR2 + k, 0), line);
                }
                if (sh > 0)
                  rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst, na, 0), line);
              } else if (nop == BC_RETM) {
                uint32_t nfixed = bc_d(nins);
                if (sh > 0 && nfixed > 0) {
                  uint32_t k;
                  for (k = nfixed; k-- > 0; )
                    rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, na + sh + k, na + k, 0), line);
                }
              } else if (nop == BC_TSETM) {
                uint32_t idx0 = proto_knumtv(pt, bc_d(nins))->u32.lo;
                uint32_t orig_tbl = na - 1;
                uint32_t tbl = orig_tbl + sh;
                uint32_t rem = (idx0 >= 1) ? ((idx0 - 1u) % 50u) : 0u;
                if (sh > 0)
                  rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, tbl, orig_tbl, 0), line);
                if (rem > 0) {
                  uint32_t base_idx = idx0 - rem;
                  uint32_t i;
                  for (i = 1; i <= rem; i++) {
                    uint32_t rk = rev_rk_or_load(&C, rev_knum(&C, (lua_Number)(base_idx + i - 1u)),
                                                 C.tmp0, line);
                    rev_emit(&C, L51_PACK_ABC(L51_OP_GETTABLE, tbl + i, tbl, rk), line);
                  }
                }
              }
            }
            nxt = mr_chain_next[nxt];
          }
        }
      }

      switch (op) {
      case BC_MOV:
        rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a, d, 0), line);
        reg_int_valid[a] = 0;
        break;
      case BC_KSTR:
        rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, a, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d)))), line);
        reg_int_valid[a] = 0;
        break;
      case BC_KSHORT:
        rev_load_num_tracked(&C, a, (lua_Number)(int16_t)d, line,
                             reg_int_valid, reg_int, reg_captured);
        break;
      case BC_KNUM: {
        cTValue *tv = proto_knumtv(pt, d);
        lua_Number n = tvisint(tv) ? (lua_Number)intV(tv) : numV(tv);
        rev_load_num_tracked(&C, a, n, line, reg_int_valid, reg_int, reg_captured);
        break;
      }
      case BC_KPRI:
        if (d == 0) rev_emit(&C, L51_PACK_ABC(L51_OP_LOADNIL, a, a, 0), line);
        else rev_emit(&C, L51_PACK_ABC(L51_OP_LOADBOOL, a, d == 2 ? 1 : 0, 0), line);
        reg_int_valid[a] = 0;
        break;
      case BC_KNIL:
        rev_emit(&C, L51_PACK_ABC(L51_OP_LOADNIL, a, d, 0), line);
        memset(reg_int_valid, 0, sizeof(reg_int_valid));
        break;
      case BC_KEXT0: case BC_KEXT1: case BC_KEXT2: case BC_KEXT3:
      case BC_KEXT4: case BC_KEXT5: case BC_KEXT6: case BC_KEXT7: {
        uint32_t kidx = ((uint32_t)(op - BC_KEXT0) << 16) + d;
        cTValue *tv = &pt->kext[kidx];
        if (tvisnum(tv) || tvisint(tv)) {
          lua_Number n = tvisint(tv) ? (lua_Number)intV(tv) : numV(tv);
          rev_load_num_tracked(&C, a, n, line, reg_int_valid, reg_int, reg_captured);
        } else {
          rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, a, rev_ktv(&C, tv)), line);
          reg_int_valid[a] = 0;
        }
        break;
      }
      case BC_UGET:
        rev_emit(&C, L51_PACK_ABC(L51_OP_GETUPVAL, a, d, 0), line);
        break;
      case BC_USETV:
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETUPVAL, d, a, 0), line);
        break;
      case BC_USETS:
        rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, C.tmp0, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d)))), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETUPVAL, C.tmp0, a, 0), line);
        break;
      case BC_USETN:
        rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, C.tmp0, rev_ktv(&C, proto_knumtv(pt, d))), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETUPVAL, C.tmp0, a, 0), line);
        break;
      case BC_USETP:
        if (d == 0) rev_emit(&C, L51_PACK_ABC(L51_OP_LOADNIL, C.tmp0, C.tmp0, 0), line);
        else rev_emit(&C, L51_PACK_ABC(L51_OP_LOADBOOL, C.tmp0, d == 2 ? 1 : 0, 0), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETUPVAL, C.tmp0, a, 0), line);
        break;
      case BC_UCLO:
        rev_emit(&C, L51_PACK_ABC(L51_OP_CLOSE, a, 0, 0), line);
        if (j != 0) {
          uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
          rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        }
        break;
      case BC_FNEW: {
        GCproto *cpt = gco2pt(proto_kgc(pt, ~(ptrdiff_t)d));
        uint32_t cidx = rev_add_child(&C, cpt);
        const uint16_t *cuv = proto_uv(cpt);
        uint32_t u;
        rev_emit(&C, L51_PACK_ABx(L51_OP_CLOSURE, a, cidx), line);
        for (u = 0; u < cpt->sizeuv; u++) {
          if (cuv[u] & PROTO_UV_LOCAL)
            rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, 0, cuv[u] & 0xffu, 0), line);
          else
            rev_emit(&C, L51_PACK_ABC(L51_OP_GETUPVAL, 0, cuv[u] & 0xffu, 0), line);
        }
        break;
      }
      case BC_TNEW: {
        uint32_t asize = d & 0x7ffu;
        uint32_t hbits = d >> 11;
        uint32_t na = asize ? (asize - 1u) : 0u;
        uint32_t nh = hbits ? (1u << hbits) : 0u;
        rev_emit(&C, L51_PACK_ABC(L51_OP_NEWTABLE, a, l51_int2fb(na), l51_int2fb(nh)), line);
        break;
      }
      case BC_TDUP: {
        GCtab *kt = gco2tab(proto_kgc(pt, ~(ptrdiff_t)d));
        uint32_t na = kt->asize ? kt->asize - 1 : 0;
        uint32_t nh = kt->hmask ? kt->hmask + 1 : 0;
        uint32_t i, last_arr = 0;
        for (i = 1; i < kt->asize; i++) {
          if (!tvisnil(arrayslot(kt, i))) last_arr = i;
        }
        if (last_arr > 0 && C.tmp0 + 51u <= 250u) {
          /* Populate array part via compact OP_SETLIST batches of 50 in C.tmp0
          ** so large static tables (e.g. 360k-entry DST layouts) consume zero
          ** index constants instead of blowing Lua 5.1's 2^18 constant limit.
          */
          uint32_t block, base;
          rev_emit(&C, L51_PACK_ABC(L51_OP_NEWTABLE, C.tmp0, l51_int2fb(na), l51_int2fb(nh)), line);
          for (block = 1, base = 1; base <= last_arr && !C.err; block++, base += 50u) {
            uint32_t lim = last_arr - base + 1u;
            uint32_t n = 0, j;
            if (lim > 50u) lim = 50u;
            for (j = 1; j <= lim; j++) {
              if (!tvisnil(arrayslot(kt, base + j - 1u))) n = j;
            }
            if (n == 0) continue;
            if (C.tmp0 + 1u + n > C.maxstack) C.maxstack = C.tmp0 + 1u + n;
            for (j = 1; j <= n && !C.err; ) {
              cTValue *v = arrayslot(kt, base + j - 1u);
              if (tvisnil(v)) {
                uint32_t j2 = j;
                while (j2 + 1u <= n && tvisnil(arrayslot(kt, base + j2))) j2++;
                rev_emit(&C, L51_PACK_ABC(L51_OP_LOADNIL, C.tmp0 + j, C.tmp0 + j2, 0), line);
                j = j2 + 1u;
              } else {
                rev_load_tv(&C, C.tmp0 + j, v, line);
                j++;
              }
            }
            if (block <= 511u) {
              rev_emit(&C, L51_PACK_ABC(L51_OP_SETLIST, C.tmp0, n, block), line);
            } else {
              rev_emit(&C, L51_PACK_ABC(L51_OP_SETLIST, C.tmp0, n, 0), line);
              rev_emit(&C, block, line);
            }
          }
          rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a, C.tmp0, 0), line);
        } else {
          rev_emit(&C, L51_PACK_ABC(L51_OP_NEWTABLE, a, l51_int2fb(na), l51_int2fb(nh)), line);
          if (last_arr > 0) {
            /* High register-pressure fallback: use running counter in C.tmp0
            ** to avoid allocating a constant for every array index.
            */
            uint32_t k1 = rev_knum(&C, 1.0);
            uint32_t rk1 = rev_rk_or_load(&C, k1, C.tmp2, line);
            uint32_t cur_idx = 0;
            for (i = 1; i <= last_arr && !C.err; i++) {
              cTValue *v = arrayslot(kt, i);
              if (!tvisnil(v)) {
                if (cur_idx == 0) {
                  rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, C.tmp0, rev_knum(&C, (lua_Number)i)), line);
                } else if (i == cur_idx + 1u) {
                  rev_emit(&C, L51_PACK_ABC(L51_OP_ADD, C.tmp0, C.tmp0, rk1), line);
                } else {
                  uint32_t rstep = rev_rk_or_load(&C, rev_knum(&C, (lua_Number)(i - cur_idx)), C.tmp1, line);
                  rev_emit(&C, L51_PACK_ABC(L51_OP_ADD, C.tmp0, C.tmp0, rstep), line);
                }
                cur_idx = i;
                {
                  uint32_t rv = rev_rk_or_load(&C, rev_ktv(&C, v), C.tmp1, line);
                  rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, a, C.tmp0, rv), line);
                }
              }
            }
          }
        }
        if (kt->asize > 0 && !tvisnil(arrayslot(kt, 0))) {
          uint32_t rk0 = rev_rk_or_load(&C, rev_knum(&C, 0.0), C.tmp0, line);
          uint32_t rv0 = rev_rk_or_load(&C, rev_ktv(&C, arrayslot(kt, 0)), C.tmp1, line);
          rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, a, rk0, rv0), line);
        }
        if (kt->hmask > 0) {
          Node *node = noderef(kt->node);
          for (i = 0; i <= kt->hmask && !C.err; i++) {
            if (!tvisnil(&node[i].val) && !tvistab(&node[i].val)) {
              uint32_t rk = rev_rk_or_load(&C, rev_ktv(&C, &node[i].key), C.tmp0, line);
              uint32_t rv = rev_rk_or_load(&C, rev_ktv(&C, &node[i].val), C.tmp1, line);
              rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, a, rk, rv), line);
            }
          }
        }
        break;
      }
      case BC_GGET:
        rev_emit(&C, L51_PACK_ABx(L51_OP_GETGLOBAL, a, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d)))), line);
        break;
      case BC_GSET:
        rev_emit(&C, L51_PACK_ABx(L51_OP_SETGLOBAL, a, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d)))), line);
        break;
      case BC_TGETV: case BC_TGETR:
        rev_emit(&C, L51_PACK_ABC(L51_OP_GETTABLE, a, b, c), line);
        break;
      case BC_TGETS: {
        uint32_t rk = rev_rk_or_load(&C, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)c))), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_GETTABLE, a, b, rk), line);
        break;
      }
      case BC_TGETB: {
        uint32_t rk = rev_rk_or_load(&C, rev_knum(&C, (lua_Number)c), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_GETTABLE, a, b, rk), line);
        break;
      }
      case BC_TSETV: case BC_TSETR:
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, b, c, a), line);
        break;
      case BC_TSETS: {
        uint32_t rk = rev_rk_or_load(&C, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)c))), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, b, rk, a), line);
        break;
      }
      case BC_TSETB: {
        uint32_t rk = rev_rk_or_load(&C, rev_knum(&C, (lua_Number)c), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, b, rk, a), line);
        break;
      }
      case BC_TSETM: {
        uint32_t sh = rev_shift[pc];
        uint32_t idx0 = proto_knumtv(pt, d)->u32.lo;
        uint32_t orig_tbl = a - 1;
        uint32_t tbl = orig_tbl + sh;
        uint32_t blk = (idx0 >= 1) ? (((idx0 - 1u) / 50u) + 1u) : 1u;
        if (blk <= 511) {
          rev_emit(&C, L51_PACK_ABC(L51_OP_SETLIST, tbl, 0, blk), line);
        } else {
          rev_emit(&C, L51_PACK_ABC(L51_OP_SETLIST, tbl, 0, 0), line);
          rev_emit(&C, blk, line);
        }
        if (sh > 0) rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, orig_tbl, tbl, 0), line);
        break;
      }
      case BC_ADDVV: case BC_SUBVV: case BC_MULVV: case BC_DIVVV: case BC_MODVV:
        rev_emit(&C, L51_PACK_ABC(L51_OP_ADD + (op - BC_ADDVV), a, b, c), line);
        break;
      case BC_ADDVN: case BC_SUBVN: case BC_MULVN: case BC_DIVVN: case BC_MODVN: {
        uint32_t rk = rev_rk_or_load(&C, rev_ktv(&C, proto_knumtv(pt, c)), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_ADD + (op - BC_ADDVN), a, b, rk), line);
        break;
      }
      case BC_ADDNV: case BC_SUBNV: case BC_MULNV: case BC_DIVNV: case BC_MODNV: {
        uint32_t rk = rev_rk_or_load(&C, rev_ktv(&C, proto_knumtv(pt, c)), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_ADD + (op - BC_ADDNV), a, rk, b), line);
        break;
      }
      case BC_POW:
        rev_emit(&C, L51_PACK_ABC(L51_OP_POW, a, b, c), line);
        break;
      case BC_UNM:
        rev_emit(&C, L51_PACK_ABC(L51_OP_UNM, a, d, 0), line);
        break;
      case BC_NOT:
        rev_emit(&C, L51_PACK_ABC(L51_OP_NOT, a, d, 0), line);
        break;
      case BC_LEN:
        rev_emit(&C, L51_PACK_ABC(L51_OP_LEN, a, d, 0), line);
        break;
      case BC_CAT:
        rev_emit(&C, L51_PACK_ABC(L51_OP_CONCAT, a, b, c), line);
        break;

      /* Comparisons + following BC_JMP. */
      case BC_ISLT: case BC_ISGE: case BC_ISLE: case BC_ISGT:
      case BC_ISEQV: case BC_ISNEV: case BC_ISEQS: case BC_ISNES:
      case BC_ISEQN: case BC_ISNEN: case BC_ISEQP: case BC_ISNEP: {
        uint32_t op51, cond_a, rb = a, rc = d;
        if (op == BC_ISLT || op == BC_ISGE) {
          op51 = L51_OP_LT; cond_a = (op == BC_ISLT) ? 1 : 0;
        } else if (op == BC_ISLE || op == BC_ISGT) {
          op51 = L51_OP_LE; cond_a = (op == BC_ISLE) ? 1 : 0;
        } else {
          op51 = L51_OP_EQ;
          cond_a = ((op == BC_ISEQV || op == BC_ISEQS || op == BC_ISEQN || op == BC_ISEQP) ? 1 : 0);
          if (op == BC_ISEQS || op == BC_ISNES) {
            rc = rev_rk_or_load(&C, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d))), C.tmp0, line);
          } else if (op == BC_ISEQN || op == BC_ISNEN) {
            rc = rev_rk_or_load(&C, rev_ktv(&C, proto_knumtv(pt, d)), C.tmp0, line);
          } else if (op == BC_ISEQP || op == BC_ISNEP) {
            L51Const kc;
            memset(&kc, 0, sizeof(kc));
            if (d == 0) kc.type = L51_TNIL;
            else { kc.type = L51_TBOOLEAN; kc.bval = (d == 2) ? 1 : 0; }
            rc = rev_rk_or_load(&C, rev_add_k(&C, kc), C.tmp0, line);
          }
        }
        rev_emit(&C, L51_PACK_ABC(op51, cond_a, rb, rc), line);
        if (pc + 1 < nbc && bc_op(insbuf[pc + 1]) == BC_JMP) {
          int32_t j2 = bc_j(insbuf[pc + 1]);
          uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
          rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 2 + j2), 0);
          pc++;
          C.pcmap[pc] = C.ncode;
        }
        break;
      }

      case BC_IST: case BC_ISF: case BC_ISTC: case BC_ISFC: {
        uint32_t want = (op == BC_IST || op == BC_ISTC) ? 1 : 0;
        if (op == BC_IST || op == BC_ISF)
          rev_emit(&C, L51_PACK_ABC(L51_OP_TEST, d, 0, want), line);
        else
          rev_emit(&C, L51_PACK_ABC(L51_OP_TESTSET, a, d, want), line);
        if (pc + 1 < nbc && bc_op(insbuf[pc + 1]) == BC_JMP) {
          int32_t j2 = bc_j(insbuf[pc + 1]);
          uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
          rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 2 + j2), 0);
          pc++;
          C.pcmap[pc] = C.ncode;
        }
        break;
      }

      case BC_JMP: {
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        break;
      }

      case BC_LOOP: case BC_ILOOP: case BC_JLOOP:
        /* No-op in Lua 5.1. */
        break;

      case BC_FORI: case BC_JFORI: {
        /* LuaJIT FORI target is (forl_pc + 1); Lua 5.1 FORPREP targets forl_pc. */
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_FORPREP, a, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 1);
        break;
      }

      case BC_FORL: case BC_IFORL: case BC_JFORL: {
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_FORLOOP, a, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        break;
      }

      case BC_ISNEXT: {
        /* Jump directly to the ITERC/ITERN instruction. */
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        break;
      }

      case BC_ITERC: case BC_ITERN: {
        /* LuaJIT ITERC/ITERN has RA = A_51 + 3, RB = C_51 + 1. */
        rev_emit(&C, L51_PACK_ABC(L51_OP_TFORLOOP, a - 3, 0, b - 1), line);
        if (pc + 1 < nbc) {
          BCOp nop = bc_op(insbuf[pc + 1]);
          if (nop == BC_ITERL || nop == BC_IITERL || nop == BC_JITERL) {
            int32_t j2 = bc_j(insbuf[pc + 1]);
            uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
            rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 2 + j2), 0);
            pc++;
            C.pcmap[pc] = C.ncode;
          }
        }
        break;
      }

      case BC_ITERL: case BC_IITERL: case BC_JITERL: {
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        break;
      }

      case BC_CALL: {
        if (mr_chain_head[pc]) {
          /* Args & func were already aligned before the MULTRES chain head! */
          rev_emit(&C, L51_PACK_ABC(L51_OP_CALL, a + rev_shift[pc], c, b), line);
        } else {
          uint32_t nargs = c - 1;
          uint32_t k;
          for (k = 1; k <= nargs; k++)
            rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a + k, a + LJ_FR2 + k, 0), line);
          rev_emit(&C, L51_PACK_ABC(L51_OP_CALL, a, c, b), line);
        }
        break;
      }

      case BC_CALLM: {
        uint32_t sh = rev_shift[pc];
        uint32_t dst = a + sh;
        uint32_t k;
        /* Fixed args & func were already aligned before the MULTRES chain head! */
        rev_emit(&C, L51_PACK_ABC(L51_OP_CALL, dst, 0, b), line);
        /* If fixed result count (b > 0), move results back down to a..a+b-2. */
        if (sh > 0 && b > 1) {
          for (k = 0; k < b - 1; k++)
            rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a + k, dst + k, 0), line);
        }
        break;
      }

      case BC_CALLT: {
        uint32_t nargs = d - 1;
        uint32_t k;
        for (k = 1; k <= nargs; k++)
          rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a + k, a + LJ_FR2 + k, 0), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_TAILCALL, a, d, 0), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a, 0, 0), line);
        if (pc + 1 < nbc && bc_op(insbuf[pc + 1]) == BC_RETM &&
            bc_a(insbuf[pc + 1]) == a && bc_d(insbuf[pc + 1]) == 0) {
          pc++;
          C.pcmap[pc] = C.ncode - 1u;
        }
        break;
      }

      case BC_CALLMT: {
        uint32_t sh = rev_shift[pc];
        uint32_t dst = a + sh;
        /* Fixed args & func were already aligned before the MULTRES chain head! */
        rev_emit(&C, L51_PACK_ABC(L51_OP_TAILCALL, dst, 0, 0), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, dst, 0, 0), line);
        if (pc + 1 < nbc && bc_op(insbuf[pc + 1]) == BC_RETM &&
            bc_a(insbuf[pc + 1]) == a && bc_d(insbuf[pc + 1]) == 0) {
          pc++;
          C.pcmap[pc] = C.ncode - 1u;
        }
        break;
      }

      case BC_VARG:
        rev_emit(&C, L51_PACK_ABC(L51_OP_VARARG, a + rev_shift[pc], b, 0), line);
        break;

      case BC_RET0:
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a, 1, 0), line);
        break;
      case BC_RET1:
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a, 2, 0), line);
        break;
      case BC_RET:
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a, d, 0), line);
        break;
      case BC_RETM: {
        uint32_t sh = rev_shift[pc];
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a + sh, 0, 0), line);
        break;
      }

      default:
        C.err = 1;
        break;
      }
      /* Conservatively invalidate tracked integer registers for any opcode
      ** outside the pure single-destination / store-only subset.
      */
      switch (op) {
      case BC_MOV: case BC_KSTR: case BC_KSHORT: case BC_KNUM: case BC_KPRI:
      case BC_KEXT0: case BC_KEXT1: case BC_KEXT2: case BC_KEXT3:
      case BC_KEXT4: case BC_KEXT5: case BC_KEXT6: case BC_KEXT7:
      case BC_TSETV: case BC_TSETS: case BC_TSETB: case BC_TSETR:
      case BC_GSET: case BC_USETV: case BC_USETS: case BC_USETN: case BC_USETP:
        break;
      case BC_UGET: case BC_TNEW: case BC_TDUP: case BC_GGET:
      case BC_TGETV: case BC_TGETS: case BC_TGETB: case BC_TGETR:
        reg_int_valid[a] = 0;
        break;
      default:
        memset(reg_int_valid, 0, sizeof(reg_int_valid));
        break;
      }
    }

    C.pcmap[nbc] = C.ncode;

    /* Resolve jump targets. */
    if (!C.err) {
      uint32_t i;
      for (i = 0; i < C.nfixups; i++) {
        uint32_t pc51 = C.fixups[i].pc51;
        uint32_t tgt_lj = C.fixups[i].tgt_lj;
        uint32_t tgt51;
        if (C.fixups[i].is_forprep && tgt_lj > 1) tgt_lj--;
        if (tgt_lj > nbc) tgt_lj = nbc;
        tgt51 = C.pcmap[tgt_lj];
        {
          uint32_t orig = C.code[pc51];
          C.code[pc51] = L51_PACK_AsBx(L51_GET_OP(orig), L51_GET_A(orig),
                                       (int32_t)tgt51 - (int32_t)(pc51 + 1));
        }
      }
    }

    if (!C.err) {
      GCstr *src = proto_chunkname(pt);
      uint8_t is_vararg = 0;
      uint32_t i;
      if (pt->flags & PROTO_VARARG) is_vararg |= L51_VARARG_ISVARARG;
      if (pt->sj_flags & SJ_PROTO_HASARG) is_vararg |= L51_VARARG_HASARG;
      if (pt->sj_flags & SJ_PROTO_NEEDSARG) is_vararg |= L51_VARARG_NEEDSARG;

      if (strip || !src) db_str(D, NULL, 0);
      else db_str(D, strdata(src), src->len);
      db_int(D, strip ? 0 : (int32_t)pt->firstline);
      db_int(D, (strip || pt->firstline == 0) ? 0 : (int32_t)(pt->firstline + pt->numline));
      db_byte(D, pt->sizeuv);
      db_byte(D, pt->numparams);
      db_byte(D, is_vararg);
      db_byte(D, (uint8_t)C.maxstack);

      /* Code. */
      db_int(D, (int32_t)C.ncode);
      for (i = 0; i < C.ncode; i++) db_u32(D, C.code[i]);

      /* Constants. */
      db_int(D, (int32_t)C.nk);
      for (i = 0; i < C.nk; i++) {
        db_byte(D, C.k[i].type);
        switch (C.k[i].type) {
        case L51_TNIL: break;
        case L51_TBOOLEAN: db_byte(D, C.k[i].bval); break;
        case L51_TNUMBER: db_num(D, C.k[i].nval); break;
        case L51_TSTRING: db_str(D, strdata(C.k[i].sval), C.k[i].sval->len); break;
        }
      }

      /* Child protos. */
      db_int(D, (int32_t)C.nchildren);
      for (i = 0; i < C.nchildren; i++) {
        if (rev_dump_proto(L, C.children[i], D, strip)) {
          C.err = 1;
          break;
        }
      }

      /* Debug: lineinfo. */
      if (strip) {
        db_int(D, 0);
        db_int(D, 0);
        db_int(D, 0);
      } else {
        db_int(D, (int32_t)C.ncode);
        for (i = 0; i < C.ncode; i++) db_int(D, C.lines[i]);
        /* locvars: export from proto_varinfo(pt) mapped via C.pcmap. */
        if (proto_varinfo(pt)) {
          const char *vp = (const char *)proto_varinfo(pt);
          uint32_t nloc = 0;
          {
            const char *p = vp;
            for (;;) {
              uint32_t vn = *(const uint8_t *)p;
              if (vn < VARNAME__MAX) {
                if (vn == VARNAME_END) break;
              } else {
                do { p++; } while (*(const uint8_t *)p);
              }
              p++;
              (void)lj_buf_ruleb128(&p);
              (void)lj_buf_ruleb128(&p);
              nloc++;
            }
          }
          db_int(D, (int32_t)nloc);
          {
            const char *p = vp;
            uint32_t lastpc = 0;
            for (;;) {
              const char *vname = p;
              uint32_t vn = *(const uint8_t *)p;
              uint32_t startpc, endpc, sp51, ep51;
              if (vn < VARNAME__MAX) {
                if (vn == VARNAME_END) break;
#define SJ_VARNAMESTR(name, str) str "\0"
                vname = VARNAMEDEF(SJ_VARNAMESTR);
#undef SJ_VARNAMESTR
                if (--vn) while (*vname++ || --vn) ;
              } else {
                do { p++; } while (*(const uint8_t *)p);
              }
              p++;
              lastpc = startpc = lastpc + lj_buf_ruleb128(&p);
              endpc = startpc + lj_buf_ruleb128(&p);
              sp51 = (startpc == 0) ? 0u : (startpc <= nbc ? C.pcmap[startpc] : C.ncode);
              ep51 = (endpc <= nbc) ? C.pcmap[endpc] : C.ncode;
              db_str(D, vname, strlen(vname));
              db_int(D, (int32_t)sp51);
              db_int(D, (int32_t)ep51);
            }
          }
        } else {
          db_int(D, 0);
        }
        /* upvalue names. */
        if (proto_uvinfo(pt) && pt->sizeuv > 0) {
          const char *uvp = (const char *)proto_uvinfo(pt);
          db_int(D, (int32_t)pt->sizeuv);
          for (i = 0; i < pt->sizeuv; i++) {
            size_t ulen = strlen(uvp);
            db_str(D, uvp, ulen);
            uvp += ulen + 1;
          }
        } else {
          db_int(D, 0);
        }
      }
    }

    free(skip_uclo);
    free(mr_chain_head);
    free(mr_is_consumer);
    free(mr_chain_next);
    free(is_jtarget);
    free(insbuf);
    free(rev_shift);
    {
      int failed = C.err || D->oom;
      rev_free(&C);
      return failed;
    }
  }
}

int sj_luac51_dump(lua_State *L, GCproto *pt,
                   lua_Writer writer, void *data, int strip)
{
  static const uint8_t l51_hdr[12] = {
    0x1b, 'L', 'u', 'a', L51_VERSION, L51_FORMAT,
    LJ_LE ? 1 : 0, 4, (uint8_t)sizeof(size_t), 4, (uint8_t)sizeof(lua_Number), 0
  };
  DumpBuf D;
  int status;

  if (!pt) return 1;

  if (pt->sj_luac51 && pt->sj_luac51_offset == 12 && !strip) {
    size_t slen;
    memcpy(&slen, pt->sj_luac51->data + 12, sizeof(slen));
    if (slen) return writer(L, pt->sj_luac51->data, 12 + pt->sj_luac51_len, data);
  }

  memset(&D, 0, sizeof(D));
  db_write(&D, l51_hdr, 12);
  if (rev_dump_proto(L, pt, &D, strip) || D.oom) {
    free(D.buf);
    return 1;
  }
  status = writer(L, D.buf, D.len, data);
  free(D.buf);
  return status;
}
