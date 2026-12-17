/*
** Lua parser (source code -> bytecode).
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Major portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#define lj_parse_c
#define LUA_CORE

#ifdef STARVEJIT
#include <stdlib.h>
#include <string.h>
#endif

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_debug.h"
#include "lj_buf.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_func.h"
#include "lj_state.h"
#include "lj_bc.h"
#if LJ_HASFFI
#include "lj_ctype.h"
#endif
#include "lj_strfmt.h"
#include "lj_lex.h"
#include "lj_parse.h"
#include "lj_vm.h"
#include "lj_vmevent.h"
#ifdef SJ_VERIFIER
#include "sj_bc_verify.h"
#endif

/* -- Parser structures and definitions ----------------------------------- */

/* Expression kinds. */
typedef enum {
  /* Constant expressions must be first and in this order: */
  VKNIL,
  VKFALSE,
  VKTRUE,
  VKSTR,	/* sval = string value */
  VKNUM,	/* nval = number value */
  VKLAST = VKNUM,
  VKCDATA,	/* nval = cdata value, not treated as a constant expression */
  /* Non-constant expressions follow: */
  VLOCAL,	/* info = local register, aux = vstack index */
  VUPVAL,	/* info = upvalue index, aux = vstack index */
  VGLOBAL,	/* sval = string value */
  VINDEXED,	/* info = table register, aux = index reg/byte/string const */
  VJMP,		/* info = instruction PC */
  VRELOCABLE,	/* info = instruction PC */
  VNONRELOC,	/* info = result register */
  VCALL,	/* info = instruction PC, aux = base */
  VCALLNAV,	/* info = instruction PC, aux = base */
  VVOID
} ExpKind;

/* Expression descriptor. */
typedef struct ExpDesc {
  union {
    struct {
      uint32_t info;	/* Primary info. */
      uint32_t aux;	/* Secondary info. */
    } s;
    TValue nval;	/* Number value. */
    GCstr *sval;	/* String value. */
  } u;
  ExpKind k;
  BCPos t;		/* True condition jump list. */
  BCPos f;		/* False condition jump list. */
} ExpDesc;

/* Macros for expressions. */
#define expr_hasjump(e)		((e)->t != (e)->f)

#define expr_isk(e)		((e)->k <= VKLAST)
#define expr_isk_nojump(e)	(expr_isk(e) && !expr_hasjump(e))
#define expr_isnumk(e)		((e)->k == VKNUM)
#define expr_isnumk_nojump(e)	(expr_isnumk(e) && !expr_hasjump(e))
#define expr_isstrk(e)		((e)->k == VKSTR)

#define expr_numtv(e)		check_exp(expr_isnumk((e)), &(e)->u.nval)
#define expr_numberV(e)		numberVnum(expr_numtv((e)))

/* Expression flags. */
#define EXPR_F_NORES		0x01	/* Result will not be used. */
#define EXPR_F_NOCOLON		0x02	/* Disallow colon for method call.*/
#define EXPR_F_NONAV		0x04	/* Disallow safe navigation. */
#define EXPR_F_RET1		0x08	/* Return a single expr. */

static LJ_AINLINE int32_t expr_bitV(ExpDesc *e)
{
  TValue *o = expr_numtv(e);
  return tvisint(o) ? intV(o) : lj_num2bit(numV(o));
}

/* Initialize expression. */
static LJ_AINLINE void expr_init(ExpDesc *e, ExpKind k, uint32_t info)
{
  e->k = k;
  e->u.s.info = info;
  e->f = e->t = NO_JMP;
}

/* Check number constant for +-0. */
static int expr_numiszero(ExpDesc *e)
{
  TValue *o = expr_numtv(e);
  return tvisint(o) ? (intV(o) == 0) : tviszero(o);
}

/* Per-function linked list of scope blocks. */
typedef struct FuncScope {
  struct FuncScope *prev;	/* Link to outer scope. */
  MSize vstart;			/* Start of block-local variables. */
  uint8_t nactvar;		/* Number of active vars outside the scope. */
  uint8_t flags;		/* Scope flags. */
} FuncScope;

#define FSCOPE_LOOP		0x01	/* Scope is a (breakable) loop. */
#define FSCOPE_BREAK		0x02	/* Break used in scope. */
#define FSCOPE_GOLA		0x04	/* Goto or label used in scope. */
#define FSCOPE_UPVAL		0x08	/* Upvalue in scope. */
#define FSCOPE_NOCLOSE		0x10	/* Do not close upvalues. */
#define FSCOPE_CONT		0x20	/* Continue used in scope. */

#define NAME_BREAK		((GCstr *)(uintptr_t)1)
#define NAME_CONT		((GCstr *)(uintptr_t)2)

/* Index into variable stack. See VarIndex in lj_lex.h. */
#define VINDEX_NONE		0xffff
#define LJ_MAX_VSTACK		(65536 - LJ_MAX_UPVAL)

#define LJ_HASH_VSTACK		0x20	/* Must be a power of 2. */

/* Variable/goto/label info. */
#define VSTACK_VAR_RW		0x01	/* R/W variable. */
#define VSTACK_GOTO		0x02	/* Pending goto. */
#define VSTACK_LABEL		0x04	/* Label. */
#define VSTACK_CONST		0x08	/* Constant variable. */
#ifdef STARVEJIT
#define VSTACK_SELF_FN		0x10	/* local function f() being parsed. */
#define VSTACK_UV_RW		0x20	/* Local is written via BC_USET* by a child. */
#define VSTACK_UV_CAP1		0x40	/* Local captured by >= 1 child closure. */
#define VSTACK_UV_CAPM		0x80	/* Local captured by >= 2 child closures. */
#endif

#ifdef STARVEJIT
typedef struct SJWideJmp {
  BCPos pc;		/* 0 = empty, ~(BCPos)0 = tombstone. */
  BCPos dest;
} SJWideJmp;

typedef struct SJWideJmpList {
  struct SJWideJmpList *prev;
  SJWideJmp *tab;
  uint32_t mask;
  uint32_t count;	/* Live entries. */
  uint32_t used;	/* Live + tombstones. */
  /* Temp output buffers parked here during fs_relax_wide_jmps bcstack grow
  ** so lj_lex_cleanup frees them even if lj_mem_growvec throws LUA_ERRMEM. */
  BCIns *tmp_bc;
  BCLine *tmp_lines;
  uint32_t *tmp_map;
} SJWideJmpList;
#endif

/* Per-function state. */
typedef struct FuncState {
  GCtab *kt;			/* Hash table for constants. */
  LexState *ls;			/* Lexer state. */
  lua_State *L;			/* Lua state. */
  FuncScope *bl;		/* Current scope. */
  struct FuncState *prev;	/* Enclosing function. */
  BCInsLine *bcbase;		/* Base of bytecode stack. */
  BCPos bclim;			/* Limit of bytecode stack. */
  BCPos pc;			/* Next bytecode position. */
  BCPos lasttarget;		/* Bytecode position of last jump target. */
  BCPos jpc;			/* Pending jump list to next bytecode. */
  BCReg freereg;		/* First free register. */
  BCReg nactvar;		/* Number of active local variables. */
  BCReg nkn, nkgc;		/* Number of lua_Number/GCobj constants */
#ifdef STARVEJIT
  uint32_t nkext;		/* Number of extended constants (>65,535). */
  uint32_t nkpinned;		/* Count of constants pinned to low 16-bit k. */
  uint32_t capkpinned;
  struct { TValue tv; uint16_t slot; uint8_t is_num; } *kpinned;
  SJWideJmpList *sj_wide_jmps;	/* Lazily allocated ONLY if a jump overflows BCMAX_D. */
#endif
  BCLine minline, maxline;	/* Min/max line number. */
  MSize vbase;			/* Base of variable stack for this function. */
  uint8_t flags;		/* Prototype flags. */
#ifdef STARVEJIT
  uint8_t sj_flags;		/* StarveJIT prototype flags. */
#endif
  uint8_t numparams;		/* Number of parameters. */
  uint8_t framesize;		/* Fixed frame size. */
  uint8_t nuv;			/* Number of upvalues */
  VarIndex varmap[LJ_MAX_LOCVAR];  /* Map from register to variable idx. */
  VarIndex uvmap[LJ_MAX_UPVAL];	/* Map from upvalue to variable idx. */
  VarIndex uvtmp[LJ_MAX_UPVAL];	/* Temporary upvalue map. */
} FuncState;

/* Binary and unary operators. ORDER OPR */
typedef enum BinOpr {
  OPR_ADD, OPR_SUB, OPR_MUL, OPR_DIV, OPR_MOD, OPR_POW,  /* ORDER ARITH */
  OPR_BAND, OPR_BOR, OPR_BXOR, OPR_BSHL, OPR_BSHR, OPR_BSAR, /* ORDER BIT */
  OPR_CONCAT,
  OPR_NE, OPR_EQ,
  OPR_LT, OPR_GE, OPR_LE, OPR_GT,
  OPR_AND, OPR_OR, OPR_COAL,
  OPR_NOBINOPR
} BinOpr;

LJ_STATIC_ASSERT((int)BC_ISGE-(int)BC_ISLT == (int)OPR_GE-(int)OPR_LT);
LJ_STATIC_ASSERT((int)BC_ISLE-(int)BC_ISLT == (int)OPR_LE-(int)OPR_LT);
LJ_STATIC_ASSERT((int)BC_ISGT-(int)BC_ISLT == (int)OPR_GT-(int)OPR_LT);
LJ_STATIC_ASSERT((int)BC_SUBVV-(int)BC_ADDVV == (int)OPR_SUB-(int)OPR_ADD);
LJ_STATIC_ASSERT((int)BC_MULVV-(int)BC_ADDVV == (int)OPR_MUL-(int)OPR_ADD);
LJ_STATIC_ASSERT((int)BC_DIVVV-(int)BC_ADDVV == (int)OPR_DIV-(int)OPR_ADD);
LJ_STATIC_ASSERT((int)BC_MODVV-(int)BC_ADDVV == (int)OPR_MOD-(int)OPR_ADD);

#ifdef LUA_USE_ASSERT
#define lj_assertFS(c, ...)	(lj_assertG_(G(fs->L), (c), __VA_ARGS__))
#else
#define lj_assertFS(c, ...)	((void)fs)
#endif

/* -- Error handling ------------------------------------------------------ */

#ifdef STARVEJIT
static void fs_cleanup_kpinned(LexState *ls)
{
  FuncState *fs;
  for (fs = ls->fs; fs != NULL; fs = fs->prev) {
    if (fs->kpinned) {
      lj_mem_free(G(fs->L), fs->kpinned, fs->capkpinned * sizeof(*fs->kpinned));
      fs->kpinned = NULL;
      fs->nkpinned = fs->capkpinned = 0;
    }
  }
}
#endif

LJ_NORET LJ_NOINLINE static void err_syntax(LexState *ls, ErrMsg em)
{
#ifdef STARVEJIT
  fs_cleanup_kpinned(ls);
#endif
  lj_lex_error(ls, ls->tok, em);
}

LJ_NORET LJ_NOINLINE static void err_token(LexState *ls, LexToken tok)
{
#ifdef STARVEJIT
  fs_cleanup_kpinned(ls);
#endif
  lj_lex_error(ls, ls->tok, LJ_ERR_XTOKEN, lj_lex_token2str(ls, tok));
}

LJ_NORET static void err_limit(FuncState *fs, uint32_t limit, const char *what)
{
#ifdef STARVEJIT
  fs_cleanup_kpinned(fs->ls);
#endif
  if (fs->minline == 0)
    lj_lex_error(fs->ls, 0, LJ_ERR_XLIMM, limit, what);
  else
    lj_lex_error(fs->ls, 0, LJ_ERR_XLIMF, fs->minline, limit, what);
}

#define checklimit(fs, v, l, m)		if ((v) >= (l)) err_limit(fs, l, m)
#define checklimitgt(fs, v, l, m)	if ((v) > (l)) err_limit(fs, l, m)
#define checkcond(ls, c, em)		{ if (!(c)) err_syntax(ls, em); }

/* -- Management of constants --------------------------------------------- */

/* Return bytecode encoding for primitive constant. */
#define const_pri(e)		check_exp((e)->k <= VKTRUE, (e)->k)

#define tvhaskslot(o)	((o)->u32.hi == 0)
#define tvkslot(o)	((o)->u32.lo)

#ifdef STARVEJIT
#define SJ_KEXT_FLAG		0x40000000u
#define SJ_KEXT_MASK		0x1fffffu
#define SJ_KBASE_STR_LIMIT	61440u
#define SJ_KBASE_NUM_LIMIT	65000u
#define SJ_KEXT_MAX		2097152u

static LJ_AINLINE BCIns bcins_kext(BCReg reg, uint32_t idx)
{
  uint32_t k = idx & SJ_KEXT_MASK;
  return BCINS_AD((BCOp)(BC_KEXT0 + (k >> 16)), reg, k & 0xffffu);
}

static uint32_t const_num_ext(FuncState *fs, ExpDesc *e)
{
  lua_State *L = fs->L;
  TValue *o;
  lj_assertFS(expr_isnumk(e), "bad usage");
  o = lj_tab_set(L, fs->kt, &e->u.nval);
  if (tvhaskslot(o))
    return tvkslot(o);
  if (fs->nkn < SJ_KBASE_NUM_LIMIT) {
    o->u64 = fs->nkn;
    return fs->nkn++;
  }
  checklimit(fs, fs->nkext, SJ_KEXT_MAX, "constants");
  o->u64 = SJ_KEXT_FLAG | fs->nkext;
  return SJ_KEXT_FLAG | (fs->nkext++);
}

static uint32_t const_str_ext(FuncState *fs, ExpDesc *e)
{
  lua_State *L = fs->L;
  TValue key, *o;
  lj_assertFS(expr_isstrk(e) || e->k == VGLOBAL, "bad usage");
  setgcV(L, &key, obj2gco(e->u.sval), LJ_TSTR);
  o = lj_tab_set(L, fs->kt, &key);
  if (tvhaskslot(o))
    return tvkslot(o);
  if (fs->nkgc < SJ_KBASE_STR_LIMIT) {
    o->u64 = fs->nkgc;
    return fs->nkgc++;
  }
  checklimit(fs, fs->nkext, SJ_KEXT_MAX, "constants");
  o->u64 = SJ_KEXT_FLAG | fs->nkext;
  return SJ_KEXT_FLAG | (fs->nkext++);
}
#endif

/* Add a number constant. */
static BCReg const_num(FuncState *fs, ExpDesc *e)
{
  lua_State *L = fs->L;
  TValue *o;
  lj_assertFS(expr_isnumk(e), "bad usage");
  o = lj_tab_set(L, fs->kt, &e->u.nval);
  if (tvhaskslot(o)) {
#ifdef STARVEJIT
    if ((tvkslot(o) & SJ_KEXT_FLAG)) {
      uint32_t i;
      for (i = 0; i < fs->nkpinned; i++)
	if (fs->kpinned[i].is_num && fs->kpinned[i].tv.u64 == e->u.nval.u64)
	  return fs->kpinned[i].slot;
      checklimit(fs, fs->nkn, BCMAX_D+1, "constants");
      if (fs->nkpinned >= fs->capkpinned) {
	uint32_t ncap = fs->capkpinned ? fs->capkpinned * 2 : 16;
	fs->kpinned = lj_mem_realloc(L, fs->kpinned,
	  fs->capkpinned * sizeof(*fs->kpinned),
	  ncap * sizeof(*fs->kpinned));
	fs->capkpinned = ncap;
      }
      fs->kpinned[fs->nkpinned].tv = e->u.nval;
      fs->kpinned[fs->nkpinned].slot = (uint16_t)fs->nkn;
      fs->kpinned[fs->nkpinned].is_num = 1;
      fs->nkpinned++;
      return fs->nkn++;
    }
#endif
    return tvkslot(o);
  }
#ifdef STARVEJIT
  checklimit(fs, fs->nkn, BCMAX_D+1, "constants");
#endif
  o->u64 = fs->nkn;
  return fs->nkn++;
}

/* Add a GC object constant (pinned to low 16-bit pool for GGET/GSET/FNEW). */
static BCReg const_gc(FuncState *fs, GCobj *gc, uint32_t itype)
{
  lua_State *L = fs->L;
  TValue key, *o;
  setgcV(L, &key, gc, itype);
  /* NOBARRIER: the key is new or kept alive. */
  o = lj_tab_set(L, fs->kt, &key);
  if (tvhaskslot(o)) {
#ifdef STARVEJIT
    if ((tvkslot(o) & SJ_KEXT_FLAG)) {
      uint32_t i;
      for (i = 0; i < fs->nkpinned; i++)
	if (!fs->kpinned[i].is_num && gcV(&fs->kpinned[i].tv) == gc)
	  return fs->kpinned[i].slot;
      checklimit(fs, fs->nkgc, BCMAX_D+1, "constants");
      if (fs->nkpinned >= fs->capkpinned) {
	uint32_t ncap = fs->capkpinned ? fs->capkpinned * 2 : 16;
	fs->kpinned = lj_mem_realloc(L, fs->kpinned,
	  fs->capkpinned * sizeof(*fs->kpinned),
	  ncap * sizeof(*fs->kpinned));
	fs->capkpinned = ncap;
      }
      fs->kpinned[fs->nkpinned].tv = key;
      fs->kpinned[fs->nkpinned].slot = (uint16_t)fs->nkgc;
      fs->kpinned[fs->nkpinned].is_num = 0;
      fs->nkpinned++;
      return fs->nkgc++;
    }
#endif
    return tvkslot(o);
  }
#ifdef STARVEJIT
  checklimit(fs, fs->nkgc, BCMAX_D+1, "constants");
#endif
  o->u64 = fs->nkgc;
  return fs->nkgc++;
}

/* Add a string constant. */
static BCReg const_str(FuncState *fs, ExpDesc *e)
{
  lj_assertFS(expr_isstrk(e) || e->k == VGLOBAL, "bad usage");
  return const_gc(fs, obj2gco(e->u.sval), LJ_TSTR);
}

/* Anchor string constant to avoid GC. */
GCstr *lj_parse_keepstr(LexState *ls, const char *str, size_t len)
{
  /* NOBARRIER: the key is new or kept alive. */
  lua_State *L = ls->L;
  GCstr *s = lj_str_new(L, str, len);
  TValue *tv = lj_tab_setstr(L, ls->fs->kt, s);
  if (tvisnil(tv)) setboolV(tv, 1);
  lj_gc_check(L);
  return s;
}

#if LJ_HASFFI
/* Anchor cdata to avoid GC. */
void lj_parse_keepcdata(LexState *ls, TValue *tv, GCcdata *cd)
{
  /* NOBARRIER: the key is new or kept alive. */
  lua_State *L = ls->L;
  setcdataV(L, tv, cd);
  setboolV(lj_tab_set(L, ls->fs->kt, tv), 1);
}
#endif

#ifdef STARVEJIT
static void sj_wide_jmp_free_one(SJWideJmpList *wj)
{
  free(wj->tmp_bc);
  free(wj->tmp_lines);
  free(wj->tmp_map);
  free(wj->tab);
  free(wj);
}

void sj_parse_cleanup_wide_jmps(LexState *ls)
{
  SJWideJmpList *wj = (SJWideJmpList *)ls->sj_wide_jmps;
  ls->sj_wide_jmps = NULL;
  while (wj) {
    SJWideJmpList *prev = wj->prev;
    sj_wide_jmp_free_one(wj);
    wj = prev;
  }
}

static void sj_wide_jmp_unlink(LexState *ls, SJWideJmpList *target)
{
  SJWideJmpList **pp = (SJWideJmpList **)&ls->sj_wide_jmps;
  while (*pp) {
    if (*pp == target) {
      *pp = target->prev;
      break;
    }
    pp = &(*pp)->prev;
  }
}

static LJ_AINLINE uint32_t sj_wj_hash(BCPos pc)
{
  return (uint32_t)(pc * 2654435761u);
}

static void sj_wide_jmp_rehash(FuncState *fs, SJWideJmpList *wj, uint32_t ncap)
{
  SJWideJmp *ntab = (SJWideJmp *)calloc(ncap, sizeof(SJWideJmp));
  uint32_t nmask = ncap - 1u;
  if (!ntab) lj_err_mem(fs->L);
  if (wj->tab) {
    uint32_t i, ocap = wj->mask + 1u;
    for (i = 0; i < ocap; i++) {
      BCPos pc = wj->tab[i].pc;
      if (pc != 0 && pc != ~(BCPos)0) {
	uint32_t idx = sj_wj_hash(pc) & nmask;
	while (ntab[idx].pc != 0) idx = (idx + 1u) & nmask;
	ntab[idx] = wj->tab[i];
      }
    }
    free(wj->tab);
  }
  wj->tab = ntab;
  wj->mask = nmask;
  wj->used = wj->count;
}

static void sj_wide_jmp_set(FuncState *fs, BCPos pc, BCPos dest)
{
  SJWideJmpList *wj = fs->sj_wide_jmps;
  uint32_t idx, tomb = ~(uint32_t)0;
  lj_assertFS(pc != 0 && pc != ~(BCPos)0, "bad wide jmp pc");
  if (!wj) {
    wj = (SJWideJmpList *)calloc(1, sizeof(SJWideJmpList));
    if (!wj) lj_err_mem(fs->L);
    wj->prev = (SJWideJmpList *)fs->ls->sj_wide_jmps;
    fs->ls->sj_wide_jmps = wj;
    fs->sj_wide_jmps = wj;
    sj_wide_jmp_rehash(fs, wj, 16u);
  } else if ((wj->used + 1u) * 2u > wj->mask + 1u) {
    uint32_t ncap = (wj->count * 4u > wj->mask + 1u) ? (wj->mask + 1u) * 2u : (wj->mask + 1u);
    sj_wide_jmp_rehash(fs, wj, ncap);
  }
  idx = sj_wj_hash(pc) & wj->mask;
  for (;;) {
    BCPos k = wj->tab[idx].pc;
    if (k == pc) {
      wj->tab[idx].dest = dest;
      return;
    }
    if (k == 0) {
      uint32_t dst_idx = (tomb != ~(uint32_t)0) ? tomb : idx;
      if (tomb == ~(uint32_t)0) wj->used++;
      wj->tab[dst_idx].pc = pc;
      wj->tab[dst_idx].dest = dest;
      wj->count++;
      return;
    }
    if (k == ~(BCPos)0 && tomb == ~(uint32_t)0) tomb = idx;
    idx = (idx + 1u) & wj->mask;
  }
}

static int sj_wide_jmp_get(const FuncState *fs, BCPos pc, BCPos *out_dest)
{
  const SJWideJmpList *wj = fs->sj_wide_jmps;
  uint32_t idx;
  if (!wj || !wj->count) return 0;
  idx = sj_wj_hash(pc) & wj->mask;
  for (;;) {
    BCPos k = wj->tab[idx].pc;
    if (k == pc) {
      *out_dest = wj->tab[idx].dest;
      return 1;
    }
    if (k == 0) return 0;
    idx = (idx + 1u) & wj->mask;
  }
}

static void sj_wide_jmp_clear(FuncState *fs, BCPos pc)
{
  SJWideJmpList *wj = fs->sj_wide_jmps;
  uint32_t idx;
  if (!wj || !wj->count) return;
  idx = sj_wj_hash(pc) & wj->mask;
  for (;;) {
    BCPos k = wj->tab[idx].pc;
    if (k == pc) {
      wj->tab[idx].pc = ~(BCPos)0;
      wj->tab[idx].dest = 0;
      wj->count--;
      return;
    }
    if (k == 0) return;
    idx = (idx + 1u) & wj->mask;
  }
}
#endif

/* -- Jump list handling -------------------------------------------------- */

/* Get next element in jump list. */
static BCPos jmp_next(FuncState *fs, BCPos pc)
{
#ifdef STARVEJIT
  if (LJ_UNLIKELY(fs->sj_wide_jmps != NULL)) {
    BCPos wdest;
    if (sj_wide_jmp_get(fs, pc, &wdest))
      return wdest;
  }
#endif
  {
    ptrdiff_t delta = bc_j(fs->bcbase[pc].ins);
    if ((BCPos)delta == NO_JMP)
      return NO_JMP;
    else
      return (BCPos)(((ptrdiff_t)pc+1)+delta);
  }
}

/* Check if any of the instructions on the jump list produce no value. */
static int jmp_novalue(FuncState *fs, BCPos list)
{
  for (; list != NO_JMP; list = jmp_next(fs, list)) {
    BCIns p = fs->bcbase[list >= 1 ? list-1 : list].ins;
    if (!(bc_op(p) == BC_ISTC || bc_op(p) == BC_ISFC || bc_a(p) == NO_REG))
      return 1;
  }
  return 0;
}

/* Patch register of test instructions. */
static int jmp_patchtestreg(FuncState *fs, BCPos pc, BCReg reg)
{
  BCInsLine *ilp = &fs->bcbase[pc >= 1 ? pc-1 : pc];
  BCOp op = bc_op(ilp->ins);
  if (op == BC_ISTC || op == BC_ISFC) {
    if (reg != NO_REG && reg != bc_d(ilp->ins)) {
      setbc_a(&ilp->ins, reg);
    } else {  /* Nothing to store or already in the right register. */
      setbc_op(&ilp->ins, op+(BC_IST-BC_ISTC));
      setbc_a(&ilp->ins, 0);
    }
  } else if (bc_a(ilp->ins) == NO_REG) {
    if (reg == NO_REG) {
      ilp->ins = BCINS_AJ(BC_JMP, bc_a(fs->bcbase[pc].ins), 0);
    } else {
      setbc_a(&ilp->ins, reg);
      if (reg >= bc_a(ilp[1].ins))
	setbc_a(&ilp[1].ins, reg+1);
    }
  } else {
    return 0;  /* Cannot patch other instructions. */
  }
  return 1;
}

/* Drop values for all instructions on jump list. */
static void jmp_dropval(FuncState *fs, BCPos list)
{
  for (; list != NO_JMP; list = jmp_next(fs, list))
    jmp_patchtestreg(fs, list, NO_REG);
}

/* Patch jump instruction to target. */
static void jmp_patchins(FuncState *fs, BCPos pc, BCPos dest)
{
  BCIns *jmp = &fs->bcbase[pc].ins;
  BCPos offset = dest-(pc+1)+BCBIAS_J;
  lj_assertFS(dest != NO_JMP, "uninitialized jump target");
#ifdef STARVEJIT
  if (LJ_UNLIKELY(offset > BCMAX_D)) {
    sj_wide_jmp_set(fs, pc, dest);
    setbc_j(jmp, NO_JMP);
    return;
  }
  if (LJ_UNLIKELY(fs->sj_wide_jmps != NULL))
    sj_wide_jmp_clear(fs, pc);
#else
  if (offset > BCMAX_D)
    err_syntax(fs->ls, LJ_ERR_XJUMP);
#endif
  setbc_d(jmp, offset);
}

/* Append to jump list. */
static void jmp_append(FuncState *fs, BCPos *l1, BCPos l2)
{
  if (l2 == NO_JMP) {
    return;
  } else if (*l1 == NO_JMP) {
    *l1 = l2;
  } else {
    BCPos list = *l1;
    BCPos next;
    while ((next = jmp_next(fs, list)) != NO_JMP)  /* Find last element. */
      list = next;
    jmp_patchins(fs, list, l2);
  }
}

/* Patch jump list and preserve produced values. */
static void jmp_patchval(FuncState *fs, BCPos list, BCPos vtarget,
			 BCReg reg, BCPos dtarget)
{
  while (list != NO_JMP) {
    BCPos next = jmp_next(fs, list);
    if (jmp_patchtestreg(fs, list, reg))
      jmp_patchins(fs, list, vtarget);  /* Jump to target with value. */
    else
      jmp_patchins(fs, list, dtarget);  /* Jump to default target. */
    list = next;
  }
}

/* Jump to following instruction. Append to list of pending jumps. */
static void jmp_tohere(FuncState *fs, BCPos list)
{
  fs->lasttarget = fs->pc;
  jmp_append(fs, &fs->jpc, list);
}

/* Patch jump list to target. */
static void jmp_patch(FuncState *fs, BCPos list, BCPos target)
{
  if (target == fs->pc) {
    jmp_tohere(fs, list);
  } else {
    lj_assertFS(target < fs->pc, "bad jump target");
    jmp_patchval(fs, list, target, NO_REG, target);
  }
}

/* -- Bytecode register allocator ----------------------------------------- */

/* Bump frame size. */
static void bcreg_bump(FuncState *fs, BCReg n)
{
  BCReg sz = fs->freereg + n;
  if (sz > fs->framesize) {
#ifdef STARVEJIT
    if (sz > LJ_MAX_SLOTS)
#else
    if (sz >= LJ_MAX_SLOTS)
#endif
      err_syntax(fs->ls, LJ_ERR_XSLOTS);
    fs->framesize = (uint8_t)sz;
  }
}

/* Reserve registers. */
static void bcreg_reserve(FuncState *fs, BCReg n)
{
  bcreg_bump(fs, n);
  fs->freereg += n;
}

/* Free register. */
static void bcreg_free(FuncState *fs, BCReg reg)
{
  if (reg >= fs->nactvar) {
    fs->freereg--;
    lj_assertFS(reg == fs->freereg, "bad regfree");
  }
}

/* Free register for expression. */
static void expr_free(FuncState *fs, ExpDesc *e)
{
  if (e->k == VNONRELOC)
    bcreg_free(fs, e->u.s.info);
}

/* -- Bytecode emitter ---------------------------------------------------- */

static LJ_AINLINE void bcemit_update_line(FuncState *fs, BCLine line)
{
  fs->minline = line < fs->minline ? line : fs->minline;
  fs->maxline = line > fs->maxline ? line : fs->maxline;
}

/* Emit bytecode instruction. */
static BCPos bcemit_INS(FuncState *fs, BCIns ins)
{
  BCPos pc = fs->pc;
  LexState *ls = fs->ls;
  jmp_patchval(fs, fs->jpc, pc, NO_REG, pc);
  fs->jpc = NO_JMP;
  if (LJ_UNLIKELY(pc >= fs->bclim)) {
    ptrdiff_t base = fs->bcbase - ls->bcstack;
    checklimit(fs, ls->sizebcstack, LJ_MAX_BCINS, "bytecode instructions");
    lj_mem_growvec(fs->L, ls->bcstack, ls->sizebcstack, LJ_MAX_BCINS,BCInsLine);
    fs->bclim = (BCPos)(ls->sizebcstack - base);
    fs->bcbase = ls->bcstack + base;
  }
  fs->bcbase[pc].ins = ins;
  fs->bcbase[pc].line = ls->lastline;
  bcemit_update_line(fs, ls->lastline);
  fs->pc = pc+1;
  return pc;
}

#define bcemit_ABC(fs, o, a, b, c)	bcemit_INS(fs, BCINS_ABC(o, a, b, c))
#define bcemit_AD(fs, o, a, d)		bcemit_INS(fs, BCINS_AD(o, a, d))
#define bcemit_AJ(fs, o, a, j)		bcemit_INS(fs, BCINS_AJ(o, a, j))

#define bcptr(fs, e)			(&(fs)->bcbase[(e)->u.s.info].ins)

/* -- Bytecode emitter for expressions ------------------------------------ */

/* Discharge non-constant expression to any register. */
static void expr_discharge(FuncState *fs, ExpDesc *e)
{
  BCIns ins;
  if (e->k == VUPVAL) {
    ins = BCINS_AD(BC_UGET, 0, e->u.s.info);
  } else if (e->k == VGLOBAL) {
    ins = BCINS_AD(BC_GGET, 0, const_str(fs, e));
  } else if (e->k == VINDEXED) {
    BCReg rc = e->u.s.aux;
    if ((int32_t)rc < 0) {
      ins = BCINS_ABC(BC_TGETS, 0, e->u.s.info, ~rc);
    } else if (rc > BCMAX_C) {
      ins = BCINS_ABC(BC_TGETB, 0, e->u.s.info, rc-(BCMAX_C+1));
    } else {
      bcreg_free(fs, rc);
      ins = BCINS_ABC(BC_TGETV, 0, e->u.s.info, rc);
    }
    bcreg_free(fs, e->u.s.info);
  } else if (e->k == VCALL || e->k == VCALLNAV) {
    e->u.s.info = e->u.s.aux;
    e->k = VNONRELOC;
    return;
  } else if (e->k == VLOCAL) {
    e->k = VNONRELOC;
    return;
  } else {
    return;
  }
  e->u.s.info = bcemit_INS(fs, ins);
  e->k = VRELOCABLE;
}

/* Emit bytecode to set a range of registers to nil. */
static void bcemit_nil(FuncState *fs, BCReg from, BCReg n)
{
  if (fs->pc > fs->lasttarget) {  /* No jumps to current position? */
    BCIns *ip = &fs->bcbase[fs->pc-1].ins;
    BCReg pto, pfrom = bc_a(*ip);
    switch (bc_op(*ip)) {  /* Try to merge with the previous instruction. */
    case BC_KPRI:
      if (bc_d(*ip) != ~LJ_TNIL) break;
      if (from == pfrom) {
	if (n == 1) return;
      } else if (from == pfrom+1) {
	from = pfrom;
	n++;
      } else {
	break;
      }
      *ip = BCINS_AD(BC_KNIL, from, from+n-1);  /* Replace KPRI. */
      return;
    case BC_KNIL:
      pto = bc_d(*ip);
      if (pfrom <= from && from <= pto+1) {  /* Can we connect both ranges? */
	if (from+n-1 > pto)
	  setbc_d(ip, from+n-1);  /* Patch previous instruction range. */
	return;
      }
      break;
    default:
      break;
    }
  }
  /* Emit new instruction or replace old instruction. */
  bcemit_INS(fs, n == 1 ? BCINS_AD(BC_KPRI, from, VKNIL) :
			  BCINS_AD(BC_KNIL, from, from+n-1));
}

/* Discharge an expression to a specific register. Ignore branches. */
static void expr_toreg_nobranch(FuncState *fs, ExpDesc *e, BCReg reg)
{
  BCIns ins;
  expr_discharge(fs, e);
  if (e->k == VKSTR) {
#ifdef STARVEJIT
    uint32_t idx = const_str_ext(fs, e);
    ins = (idx & SJ_KEXT_FLAG) ? bcins_kext(reg, idx) : BCINS_AD(BC_KSTR, reg, idx);
#else
    ins = BCINS_AD(BC_KSTR, reg, const_str(fs, e));
#endif
  } else if (e->k == VKNUM) {
#if LJ_DUALNUM
    cTValue *tv = expr_numtv(e);
    if (tvisint(tv) && checki16(intV(tv)))
      ins = BCINS_AD(BC_KSHORT, reg, (BCReg)(uint16_t)intV(tv));
    else
#else
    int64_t i64;
    int32_t k;
    if (lj_num2int_cond(expr_numberV(e), i64, k, checki16((int32_t)i64)))
      ins = BCINS_AD(BC_KSHORT, reg, (BCReg)(uint16_t)k);
    else
#endif
    {
#ifdef STARVEJIT
      uint32_t idx = const_num_ext(fs, e);
      ins = (idx & SJ_KEXT_FLAG) ? bcins_kext(reg, idx) : BCINS_AD(BC_KNUM, reg, idx);
#else
      ins = BCINS_AD(BC_KNUM, reg, const_num(fs, e));
#endif
    }
#if LJ_HASFFI
  } else if (e->k == VKCDATA) {
    fs->flags |= PROTO_FFI;
    ins = BCINS_AD(BC_KCDATA, reg,
		   const_gc(fs, obj2gco(cdataV(&e->u.nval)), LJ_TCDATA));
#endif
  } else if (e->k == VRELOCABLE) {
    setbc_a(bcptr(fs, e), reg);
    goto noins;
  } else if (e->k == VNONRELOC) {
    if (reg == e->u.s.info)
      goto noins;
    ins = BCINS_AD(BC_MOV, reg, e->u.s.info);
  } else if (e->k == VKNIL) {
    bcemit_nil(fs, reg, 1);
    goto noins;
  } else if (e->k <= VKTRUE) {
    ins = BCINS_AD(BC_KPRI, reg, const_pri(e));
  } else {
    lj_assertFS(e->k == VVOID || e->k == VJMP, "bad expr type %d", e->k);
    return;
  }
  bcemit_INS(fs, ins);
noins:
  e->u.s.info = reg;
  e->k = VNONRELOC;
}

/* Forward declaration. */
static BCPos bcemit_jmp(FuncState *fs);

/* Discharge an expression to a specific register. */
static void expr_toreg(FuncState *fs, ExpDesc *e, BCReg reg)
{
  expr_toreg_nobranch(fs, e, reg);
  if (e->k == VJMP)
    jmp_append(fs, &e->t, e->u.s.info);  /* Add it to the true jump list. */
  if (expr_hasjump(e)) {  /* Discharge expression with branches. */
    BCPos jend, jfalse = NO_JMP, jtrue = NO_JMP;
    if (jmp_novalue(fs, e->t) || jmp_novalue(fs, e->f)) {
      BCPos jval = (e->k == VJMP) ? NO_JMP : bcemit_jmp(fs);
      jfalse = bcemit_AD(fs, BC_KPRI, reg, VKFALSE);
      bcemit_AJ(fs, BC_JMP, fs->freereg, 1);
      jtrue = bcemit_AD(fs, BC_KPRI, reg, VKTRUE);
      jmp_tohere(fs, jval);
    }
    jend = fs->pc;
    fs->lasttarget = jend;
    jmp_patchval(fs, e->f, jend, reg, jfalse);
    jmp_patchval(fs, e->t, jend, reg, jtrue);
  }
  e->f = e->t = NO_JMP;
  e->u.s.info = reg;
  e->k = VNONRELOC;
}

/* Discharge an expression to the next free register. */
static void expr_tonextreg(FuncState *fs, ExpDesc *e)
{
  expr_discharge(fs, e);
  expr_free(fs, e);
  bcreg_reserve(fs, 1);
  expr_toreg(fs, e, fs->freereg - 1);
}

/* Discharge an expression to any register. */
static BCReg expr_toanyreg(FuncState *fs, ExpDesc *e)
{
  expr_discharge(fs, e);
  if (e->k == VNONRELOC) {
    if (!expr_hasjump(e)) return e->u.s.info;  /* Already in a register. */
    if (e->u.s.info >= fs->nactvar) {
      expr_toreg(fs, e, e->u.s.info);  /* Discharge to temp. register. */
      return e->u.s.info;
    }
  }
  expr_tonextreg(fs, e);  /* Discharge to next register. */
  return e->u.s.info;
}

/* Partially discharge expression to a value. */
static void expr_toval(FuncState *fs, ExpDesc *e)
{
  if (expr_hasjump(e))
    expr_toanyreg(fs, e);
  else
    expr_discharge(fs, e);
}

/* Emit store for LHS expression. */
static void bcemit_store(FuncState *fs, ExpDesc *var, ExpDesc *e)
{
  BCIns ins;
  if (var->k == VLOCAL) {
    lj_assertFS(!(fs->ls->vstack[var->u.s.aux].info & VSTACK_CONST), "unchecked const assignment");
    fs->ls->vstack[var->u.s.aux].info |= VSTACK_VAR_RW;
#ifdef STARVEJIT
    {
      BCPos wpc = fs->pc;
      BCPos endpc;
      expr_free(fs, e);
      expr_toreg(fs, e, var->u.s.info);
      endpc = (fs->pc > wpc) ? (fs->pc - 1) : (wpc > 0 ? (wpc - 1) : 0);
      if (endpc > fs->ls->vstack[var->u.s.aux].last_write_pc)
	fs->ls->vstack[var->u.s.aux].last_write_pc = endpc;
    }
#else
    expr_free(fs, e);
    expr_toreg(fs, e, var->u.s.info);
#endif
    return;
  } else if (var->k == VUPVAL) {
    lj_assertFS(!(fs->ls->vstack[var->u.s.aux].info & VSTACK_CONST), "unchecked const assignment");
#ifdef STARVEJIT
    fs->ls->vstack[var->u.s.aux].info |= (VSTACK_VAR_RW | VSTACK_UV_RW);
#else
    fs->ls->vstack[var->u.s.aux].info |= VSTACK_VAR_RW;
#endif
    expr_toval(fs, e);
    if (e->k <= VKTRUE)
      ins = BCINS_AD(BC_USETP, var->u.s.info, const_pri(e));
    else if (e->k == VKSTR) {
#ifdef STARVEJIT
      uint32_t idx = const_str_ext(fs, e);
      if (idx & SJ_KEXT_FLAG)
	ins = BCINS_AD(BC_USETV, var->u.s.info, expr_toanyreg(fs, e));
      else
	ins = BCINS_AD(BC_USETS, var->u.s.info, idx);
#else
      ins = BCINS_AD(BC_USETS, var->u.s.info, const_str(fs, e));
#endif
    } else if (e->k == VKNUM) {
#ifdef STARVEJIT
      uint32_t idx = const_num_ext(fs, e);
      if (idx & SJ_KEXT_FLAG)
	ins = BCINS_AD(BC_USETV, var->u.s.info, expr_toanyreg(fs, e));
      else
	ins = BCINS_AD(BC_USETN, var->u.s.info, idx);
#else
      ins = BCINS_AD(BC_USETN, var->u.s.info, const_num(fs, e));
#endif
    } else
      ins = BCINS_AD(BC_USETV, var->u.s.info, expr_toanyreg(fs, e));
  } else if (var->k == VGLOBAL) {
    BCReg ra = expr_toanyreg(fs, e);
    ins = BCINS_AD(BC_GSET, ra, const_str(fs, var));
  } else {
    BCReg ra, rc;
    lj_assertFS(var->k == VINDEXED, "bad expr type %d", var->k);
    ra = expr_toanyreg(fs, e);
    rc = var->u.s.aux;
    if ((int32_t)rc < 0) {
      ins = BCINS_ABC(BC_TSETS, ra, var->u.s.info, ~rc);
    } else if (rc > BCMAX_C) {
      ins = BCINS_ABC(BC_TSETB, ra, var->u.s.info, rc-(BCMAX_C+1));
    } else {
#ifdef LUA_USE_ASSERT
      /* Free late alloced key reg to avoid assert on free of value reg. */
      /* This can only happen when called from expr_table(). */
      if (e->k == VNONRELOC && ra >= fs->nactvar && rc >= ra)
	bcreg_free(fs, rc);
#endif
      ins = BCINS_ABC(BC_TSETV, ra, var->u.s.info, rc);
    }
  }
  bcemit_INS(fs, ins);
  expr_free(fs, e);
}

/* Emit method lookup expression. */
static void bcemit_method(FuncState *fs, ExpDesc *e, ExpDesc *key)
{
  BCReg idx, func, fr2, obj = expr_toanyreg(fs, e);
  expr_free(fs, e);
  func = fs->freereg;
  fr2 = fs->ls->fr2;
  bcemit_AD(fs, BC_MOV, func+1+fr2, obj);  /* Copy object to 1st argument. */
  lj_assertFS(expr_isstrk(key), "bad usage");
#ifdef STARVEJIT
  idx = const_str_ext(fs, key);
  if (idx <= BCMAX_C) {
    bcreg_reserve(fs, 2+fr2);
    bcemit_ABC(fs, BC_TGETS, func, obj, idx);
  } else {
    bcreg_reserve(fs, 3+fr2);
    if (idx & SJ_KEXT_FLAG)
      bcemit_INS(fs, bcins_kext(func+2+fr2, idx));
    else
      bcemit_AD(fs, BC_KSTR, func+2+fr2, idx);
    bcemit_ABC(fs, BC_TGETV, func, obj, func+2+fr2);
    fs->freereg--;
  }
#else
  idx = const_str(fs, key);
  if (idx <= BCMAX_C) {
    bcreg_reserve(fs, 2+fr2);
    bcemit_ABC(fs, BC_TGETS, func, obj, idx);
  } else {
    bcreg_reserve(fs, 3+fr2);
    bcemit_AD(fs, BC_KSTR, func+2+fr2, idx);
    bcemit_ABC(fs, BC_TGETV, func, obj, func+2+fr2);
    fs->freereg--;
  }
#endif
  e->u.s.info = func;
  e->k = VNONRELOC;
}

/* -- Bytecode emitter for branches --------------------------------------- */

/* Emit unconditional branch. */
static BCPos bcemit_jmp(FuncState *fs)
{
  BCPos jpc = fs->jpc;
  BCPos j = fs->pc - 1;
  BCIns *ip = &fs->bcbase[j].ins;
  fs->jpc = NO_JMP;
  if ((int32_t)j >= (int32_t)fs->lasttarget && bc_op(*ip) == BC_UCLO) {
    setbc_j(ip, NO_JMP);
#ifdef STARVEJIT
    if (LJ_UNLIKELY(fs->sj_wide_jmps != NULL))
      sj_wide_jmp_clear(fs, j);
#endif
    fs->lasttarget = j+1;
  } else {
    j = bcemit_AJ(fs, BC_JMP, fs->freereg, NO_JMP);
  }
  jmp_append(fs, &j, jpc);
  return j;
}

/* Invert branch condition of bytecode instruction. */
static void invertcond(FuncState *fs, ExpDesc *e)
{
  BCIns *ip = &fs->bcbase[e->u.s.info - 1].ins;
  setbc_op(ip, bc_op(*ip)^1);
}

/* Emit conditional branch. */
static BCPos bcemit_branch(FuncState *fs, ExpDesc *e, int cond)
{
  BCPos pc;
  if (e->k == VRELOCABLE) {
    BCIns *ip = bcptr(fs, e);
    if (bc_op(*ip) == BC_NOT) {
      *ip = BCINS_AD(cond ? BC_ISF : BC_IST, 0, bc_d(*ip));
      return bcemit_jmp(fs);
    }
  }
  if (e->k != VNONRELOC) {
    bcreg_reserve(fs, 1);
    expr_toreg_nobranch(fs, e, fs->freereg-1);
  }
  bcemit_AD(fs, cond ? BC_ISTC : BC_ISFC, NO_REG, e->u.s.info);
  pc = bcemit_jmp(fs);
  expr_free(fs, e);
  return pc;
}

/* Emit branch on true condition. */
static void bcemit_branch_t(FuncState *fs, ExpDesc *e)
{
  BCPos pc;
  expr_discharge(fs, e);
  if (e->k == VKSTR || e->k == VKNUM || e->k == VKTRUE)
    pc = NO_JMP;  /* Never jump. */
  else if (e->k == VJMP)
    invertcond(fs, e), pc = e->u.s.info;
  else if (e->k == VKFALSE || e->k == VKNIL)
    expr_toreg_nobranch(fs, e, NO_REG), pc = bcemit_jmp(fs);
  else
    pc = bcemit_branch(fs, e, 0);
  jmp_append(fs, &e->f, pc);
  jmp_tohere(fs, e->t);
  e->t = NO_JMP;
}

/* Emit branch on false condition. */
static void bcemit_branch_f(FuncState *fs, ExpDesc *e)
{
  BCPos pc;
  expr_discharge(fs, e);
  if (e->k == VKNIL || e->k == VKFALSE)
    pc = NO_JMP;  /* Never jump. */
  else if (e->k == VJMP)
    pc = e->u.s.info;
  else if (e->k == VKSTR || e->k == VKNUM || e->k == VKTRUE)
    expr_toreg_nobranch(fs, e, NO_REG), pc = bcemit_jmp(fs);
  else
    pc = bcemit_branch(fs, e, 1);
  jmp_append(fs, &e->t, pc);
  jmp_tohere(fs, e->f);
  e->f = NO_JMP;
}

/* -- Bytecode emitter for operators -------------------------------------- */

/* Try constant-folding of arithmetic operators. */
static int foldarith(BinOpr opr, ExpDesc *e1, ExpDesc *e2)
{
  TValue o;
  lua_Number n;
  if (!expr_isnumk_nojump(e1) || !expr_isnumk_nojump(e2)) return 0;
  n = lj_vm_foldarith(expr_numberV(e1), expr_numberV(e2), (int)opr-OPR_ADD);
  setnumV(&o, n);
  if (tvisnan(&o) || tvismzero(&o)) return 0;  /* Avoid NaN and -0 as consts. */
  if (LJ_DUALNUM) {
    int64_t i64;
    int32_t k;
    if (lj_num2int_check(n, i64, k)) {
      setintV(&e1->u.nval, k);
      return 1;
    }
  }
  setnumV(&e1->u.nval, n);
  return 1;
}

/* Try constant-folding of bit operators. */
static int foldbitop(BinOpr opr, ExpDesc *e1, ExpDesc *e2)
{
  if (expr_isnumk_nojump(e1) && expr_isnumk_nojump(e2)) {
    int32_t k1 = expr_bitV(e1), k2 = expr_bitV(e2);
    switch (opr) {
    case OPR_BAND: k1 &= k2; break;
    case OPR_BOR: k1 |= k2; break;
    case OPR_BXOR: k1 ^= k2; break;
    case OPR_BSHL: k1 <<= (k2 & 31); break;
    case OPR_BSHR: k1 = (int32_t)((uint32_t)k1 >> (k2 & 31)); break;
    case OPR_BSAR: k1 >>= (k2 & 31); break;
    default: lj_assertX(0, "bad OPR %d", opr); break;
    }
    setintV(&e1->u.nval, k1);
    return 1;
  }
  return 0;
}

/* Emit arithmetic operator. */
static void bcemit_arith(FuncState *fs, BinOpr opr, ExpDesc *e1, ExpDesc *e2)
{
  BCReg rb, rc, t;
  uint32_t op;
  if (opr == OPR_POW) {
    op = BC_POW;
    rc = expr_toanyreg(fs, e2);
    rb = expr_toanyreg(fs, e1);
  } else if (opr >= OPR_BAND) {
    op = opr-OPR_BAND+BC_BAND;
    rc = expr_toanyreg(fs, e2);
    rb = expr_toanyreg(fs, e1);
  } else {
    op = opr-OPR_ADD+BC_ADDVV;
    /* Must discharge 2nd operand first since VINDEXED might free regs. */
    expr_toval(fs, e2);
#ifdef STARVEJIT
    if (expr_isnumk(e2) && (rc = const_num_ext(fs, e2)) <= BCMAX_C)
#else
    if (expr_isnumk(e2) && (rc = const_num(fs, e2)) <= BCMAX_C)
#endif
      op -= BC_ADDVV-BC_ADDVN;
    else
      rc = expr_toanyreg(fs, e2);
    /* 1st operand discharged by bcemit_binop_left, but need KNUM/KSHORT. */
    lj_assertFS(expr_isnumk(e1) || e1->k == VNONRELOC,
		"bad expr type %d", e1->k);
    expr_toval(fs, e1);
    /* Avoid two consts to satisfy bytecode constraints. */
#ifdef STARVEJIT
    if (expr_isnumk(e1) && !expr_isnumk(e2) &&
	(t = const_num_ext(fs, e1)) <= BCMAX_B) {
#else
    if (expr_isnumk(e1) && !expr_isnumk(e2) &&
	(t = const_num(fs, e1)) <= BCMAX_B) {
#endif
      rb = rc; rc = t; op -= BC_ADDVV-BC_ADDNV;
    } else {
      rb = expr_toanyreg(fs, e1);
    }
  }
  /* Using expr_free might cause asserts if the order is wrong. */
  if (e1->k == VNONRELOC && e1->u.s.info >= fs->nactvar) fs->freereg--;
  if (e2->k == VNONRELOC && e2->u.s.info >= fs->nactvar) fs->freereg--;
  e1->u.s.info = bcemit_ABC(fs, op, 0, rb, rc);
  e1->k = VRELOCABLE;
}

/* Emit comparison operator. */
static void bcemit_comp(FuncState *fs, BinOpr opr, ExpDesc *e1, ExpDesc *e2)
{
  ExpDesc *eret = e1;
  BCIns ins;
  expr_toval(fs, e1);
  if (opr == OPR_EQ || opr == OPR_NE) {
    BCOp op = opr == OPR_EQ ? BC_ISEQV : BC_ISNEV;
    BCReg ra;
    if (expr_isk(e1)) { e1 = e2; e2 = eret; }  /* Need constant in 2nd arg. */
    ra = expr_toanyreg(fs, e1);  /* First arg must be in a reg. */
    expr_toval(fs, e2);
    switch (e2->k) {
    case VKNIL: case VKFALSE: case VKTRUE:
      ins = BCINS_AD(op+(BC_ISEQP-BC_ISEQV), ra, const_pri(e2));
      break;
    case VKSTR: {
#ifdef STARVEJIT
      uint32_t idx = const_str_ext(fs, e2);
      if (idx & SJ_KEXT_FLAG)
	ins = BCINS_AD(op, ra, expr_toanyreg(fs, e2));
      else
	ins = BCINS_AD(op+(BC_ISEQS-BC_ISEQV), ra, idx);
#else
      ins = BCINS_AD(op+(BC_ISEQS-BC_ISEQV), ra, const_str(fs, e2));
#endif
      break;
    }
    case VKNUM: {
#ifdef STARVEJIT
      uint32_t idx = const_num_ext(fs, e2);
      if (idx & SJ_KEXT_FLAG)
	ins = BCINS_AD(op, ra, expr_toanyreg(fs, e2));
      else
	ins = BCINS_AD(op+(BC_ISEQN-BC_ISEQV), ra, idx);
#else
      ins = BCINS_AD(op+(BC_ISEQN-BC_ISEQV), ra, const_num(fs, e2));
#endif
      break;
    }
    default:
      ins = BCINS_AD(op, ra, expr_toanyreg(fs, e2));
      break;
    }
  } else {
    uint32_t op = opr-OPR_LT+BC_ISLT;
    BCReg ra, rd;
    if ((op-BC_ISLT) & 1) {  /* GT -> LT, GE -> LE */
      e1 = e2; e2 = eret;  /* Swap operands. */
      op = ((op-BC_ISLT)^3)+BC_ISLT;
      expr_toval(fs, e1);
      ra = expr_toanyreg(fs, e1);
      rd = expr_toanyreg(fs, e2);
    } else {
      rd = expr_toanyreg(fs, e2);
      ra = expr_toanyreg(fs, e1);
    }
    ins = BCINS_AD(op, ra, rd);
  }
  /* Using expr_free might cause asserts if the order is wrong. */
  if (e1->k == VNONRELOC && e1->u.s.info >= fs->nactvar) fs->freereg--;
  if (e2->k == VNONRELOC && e2->u.s.info >= fs->nactvar) fs->freereg--;
  bcemit_INS(fs, ins);
  eret->u.s.info = bcemit_jmp(fs);
  eret->k = VJMP;
}

/* Fixup left side of binary operator. */
static void bcemit_binop_left(FuncState *fs, BinOpr op, ExpDesc *e)
{
  if (op == OPR_AND) {
    bcemit_branch_t(fs, e);
  } else if (op == OPR_OR) {
    bcemit_branch_f(fs, e);
  } else if (op == OPR_COAL) {
    BCReg reg;
    expr_tonextreg(fs, e);
    reg = e->u.s.info;
    bcemit_INS(fs, BCINS_AD(BC_ISNEP, reg, VKNIL));
    e->u.s.aux = bcemit_jmp(fs);
    bcreg_free(fs, reg);
  } else if (op == OPR_CONCAT) {
    expr_tonextreg(fs, e);
  } else if (op == OPR_EQ || op == OPR_NE) {
    if (!expr_isk_nojump(e)) expr_toanyreg(fs, e);
  } else {
    if (!expr_isnumk_nojump(e)) expr_toanyreg(fs, e);
  }
}

/* Emit binary operator. */
static void bcemit_binop(FuncState *fs, BinOpr op, ExpDesc *e1, ExpDesc *e2)
{
  if (op <= OPR_POW) {
    if (!foldarith(op, e1, e2)) bcemit_arith(fs, op, e1, e2);
  } else if (op <= OPR_BSAR) {
    if (!foldbitop(op, e1, e2)) {
      fs->flags |= PROTO_BITOP;
      bcemit_arith(fs, op, e1, e2);
    }
  } else if (op == OPR_AND) {
    lj_assertFS(e1->t == NO_JMP, "jump list not closed");
    expr_discharge(fs, e2);
    jmp_append(fs, &e2->f, e1->f);
    *e1 = *e2;
  } else if (op == OPR_OR) {
    lj_assertFS(e1->f == NO_JMP, "jump list not closed");
    expr_discharge(fs, e2);
    jmp_append(fs, &e2->t, e1->t);
    *e1 = *e2;
  } else if (op == OPR_COAL) {
    expr_tonextreg(fs, e2);
    jmp_tohere(fs, e1->u.s.aux);
  } else if (op == OPR_CONCAT) {
    expr_toval(fs, e2);
    if (e2->k == VRELOCABLE && bc_op(*bcptr(fs, e2)) == BC_CAT) {
      lj_assertFS(e1->u.s.info == bc_b(*bcptr(fs, e2))-1,
		  "bad CAT stack layout");
      expr_free(fs, e1);
      setbc_b(bcptr(fs, e2), e1->u.s.info);
      e1->u.s.info = e2->u.s.info;
    } else {
      expr_tonextreg(fs, e2);
      expr_free(fs, e2);
      expr_free(fs, e1);
      e1->u.s.info = bcemit_ABC(fs, BC_CAT, 0, e1->u.s.info, e2->u.s.info);
    }
    e1->k = VRELOCABLE;
  } else {
    lj_assertFS(op == OPR_NE || op == OPR_EQ ||
	       op == OPR_LT || op == OPR_GE || op == OPR_LE || op == OPR_GT,
	       "bad binop %d", op);
    bcemit_comp(fs, op, e1, e2);
  }
}

/* Emit unary operator. */
static void bcemit_unop(FuncState *fs, BCOp op, ExpDesc *e)
{
  if (op == BC_NOT) {
    /* Swap true and false lists. */
    { BCPos temp = e->f; e->f = e->t; e->t = temp; }
    jmp_dropval(fs, e->f);
    jmp_dropval(fs, e->t);
    expr_discharge(fs, e);
    if (e->k == VKNIL || e->k == VKFALSE) {
      e->k = VKTRUE;
      return;
    } else if (expr_isk(e) || (LJ_HASFFI && e->k == VKCDATA)) {
      e->k = VKFALSE;
      return;
    } else if (e->k == VJMP) {
      invertcond(fs, e);
      return;
    } else if (e->k == VRELOCABLE) {
      bcreg_reserve(fs, 1);
      setbc_a(bcptr(fs, e), fs->freereg-1);
      e->u.s.info = fs->freereg-1;
      e->k = VNONRELOC;
    } else {
      lj_assertFS(e->k == VNONRELOC, "bad expr type %d", e->k);
    }
  } else {
    lj_assertFS(op == BC_UNM || op == BC_LEN || op == BC_BNOT, "bad unop %d", op);
    if (!expr_hasjump(e)) {
      if (op == BC_UNM) {  /* Constant-fold negations. */
#if LJ_HASFFI
	if (e->k == VKCDATA) {  /* Fold in-place since cdata is not interned. */
	  GCcdata *cd = cdataV(&e->u.nval);
	  uint64_t *p = (uint64_t *)cdataptr(cd);
	  if (cd->ctypeid == CTID_COMPLEX_DOUBLE)
	    p[1] ^= U64x(80000000,00000000);
	  else
	    *p = ~*p+1u;
	  return;
	} else
#endif
	if (expr_isnumk(e) && !expr_numiszero(e)) {  /* Avoid folding to -0. */
	  TValue *o = expr_numtv(e);
	  if (tvisint(o)) {
	    int32_t k = intV(o), negk = (int32_t)(~(uint32_t)k+1u);
	    if (k == negk)
	      setnumV(o, -(lua_Number)k);
	    else
	      setintV(o, negk);
	    return;
	  } else {
	    o->u64 ^= U64x(80000000,00000000);
	    return;
	  }
	}
      } else if (op == BC_BNOT && expr_isnumk(e)) {
	/* Constant-fold bitwise not. */
	setintV(&e->u.nval, (int32_t)~(uint32_t)expr_bitV(e));
	return;
      }
    }
    if (op == BC_BNOT) fs->flags |= PROTO_BITOP;
    expr_toanyreg(fs, e);
  }
  expr_free(fs, e);
  e->u.s.info = bcemit_AD(fs, op, 0, e->u.s.info);
  e->k = VRELOCABLE;
}

/* -- Lexer support ------------------------------------------------------- */

/* Check and consume optional token. */
static int lex_opt(LexState *ls, LexToken tok)
{
  if (ls->tok == tok) {
    lj_lex_next(ls);
    return 1;
  }
  return 0;
}

/* Check and consume token. */
static void lex_check(LexState *ls, LexToken tok)
{
  if (ls->tok != tok)
    err_token(ls, tok);
  lj_lex_next(ls);
}

/* Check for matching token. */
static void lex_match(LexState *ls, LexToken what, LexToken who, BCLine line)
{
  if (!lex_opt(ls, what)) {
    if (line == ls->linenumber) {
      err_token(ls, what);
    } else {
      const char *swhat = lj_lex_token2str(ls, what);
      const char *swho = lj_lex_token2str(ls, who);
      lj_lex_error(ls, ls->tok, LJ_ERR_XMATCH, swhat, swho, line);
    }
  }
}

/* Check for a name, including soft keywords. */
static LJ_AINLINE int lex_isname(LexToken tok)
{
  return (tok == TK_name ||
	  (!LJ_52 && tok == TK_goto) ||
	  tok == TK_continue ||
	  tok == TK_const);
}

/* Check for string token. */
static GCstr *lex_str(LexState *ls)
{
  GCstr *s;
  if (!lex_isname(ls->tok))
    err_token(ls, TK_name);
  s = strV(&ls->tokval);
  lj_lex_next(ls);
  return s;
}

/* -- Variable handling --------------------------------------------------- */

#define var_get(ls, fs, i)	((ls)->vstack[(fs)->varmap[(i)]])

typedef intptr_t VarHash;	/* For performance reasons. */

/* Hash of a variable name. */
static LJ_AINLINE VarHash var_hash(GCstr *name)
{
  if ((uintptr_t)name < VARNAME__MAX)
    return -1;
  else
    return (name->sid & LJ_VINDEX_MASK);  /* Immutable id, not name->hash! */
}

/* Define a new local variable. */
static MSize var_new(LexState *ls, BCReg n, GCstr *name)
{
  FuncState *fs = ls->fs;
  MSize vtop = ls->vtop;
  if ((uintptr_t)name >= VARNAME__MAX) {  /* Check for const re-declaration. */
    MSize vidx = ls->vhash[var_hash(name)];
    while (vidx != VINDEX_NONE) {
      VarInfo *v = &ls->vstack[vidx];
      if (strref(v->name) == name && (v->info & VSTACK_CONST))
       lj_lex_error(ls, 0, LJ_ERR_XCONSTR, strdata(name));
      vidx = v->prev;
    }
  }
  checklimit(fs, fs->nactvar+n, LJ_MAX_LOCVAR, "local variables");
  if (LJ_UNLIKELY(vtop >= ls->sizevstack)) {
    if (ls->sizevstack >= LJ_MAX_VSTACK)
      lj_lex_error(ls, 0, LJ_ERR_XLIMC, LJ_MAX_VSTACK);
    lj_mem_growvec(ls->L, ls->vstack, ls->sizevstack, LJ_MAX_VSTACK, VarInfo);
  }
  lj_assertFS((uintptr_t)name < VARNAME__MAX ||
	      lj_tab_getstr(fs->kt, name) != NULL,
	      "unanchored variable name");
  /* NOBARRIER: name is anchored in fs->kt and ls->vstack is not a GCobj. */
  setgcref(ls->vstack[vtop].name, obj2gco(name));
  ls->vstack[vtop].info = 0;
#ifdef STARVEJIT
  ls->vstack[vtop].last_write_pc = 0;
#endif
  /* The other VarInfo fields are filled in by var_add and var_remove. */
  fs->varmap[fs->nactvar+n] = (uint16_t)vtop;
  ls->vtop = vtop+1;
  return vtop;
}

#define var_new_lit(ls, n, v) \
  var_new(ls, (n), lj_parse_keepstr(ls, "" v, sizeof(v)-1))

#define var_new_fixed(ls, n, vn) \
  var_new(ls, (n), (GCstr *)(uintptr_t)(vn))

/* Add local variables. */
static void var_add(LexState *ls, BCReg nvars)
{
  FuncState *fs = ls->fs;
  BCReg nactvar = fs->nactvar;
  while (nvars--) {
    intptr_t vidx = fs->varmap[nactvar];
    VarInfo *v = &ls->vstack[vidx];
    VarHash hash = var_hash(strref(v->name));
    v->startpc = fs->pc;
    v->slot = nactvar++;
    if (hash != -1) {
      v->prev = ls->vhash[hash];
      ls->vhash[hash] = vidx;
    }
  }
  fs->nactvar = nactvar;
}

/* Remove local variables. */
static void var_remove(LexState *ls, BCReg tolevel)
{
  FuncState *fs = ls->fs;
  while (fs->nactvar > tolevel) {
    VarInfo *v = &var_get(ls, fs, --fs->nactvar);
    VarHash hash = var_hash(strref(v->name));
    v->endpc = fs->pc;
    if (hash != -1) {
      ls->vhash[hash] = v->prev;
    }
  }
}

/* Forward declaration. */
static void fscope_uvmark(FuncState *fs, BCReg level);

/* Lookup variable name. */
static MSize var_lookup(LexState *ls, ExpDesc *e, GCstr *name)
{
  MSize vidx = ls->vhash[var_hash(name)];
  while (vidx != VINDEX_NONE) {
    VarInfo *v = &ls->vstack[vidx];
    if (strref(v->name) == name) {
      FuncState *fs = ls->fs;
      if (vidx >= fs->vbase) {
	expr_init(e, VLOCAL, v->slot);
	e->u.s.aux = vidx;
      } else {
	MSize uvidx, nuv = fs->nuv;
	e->u.s.aux = vidx;
	for (uvidx = 0; uvidx < nuv; uvidx++) {
	  if (fs->uvmap[uvidx] == vidx) {  /* Upvalue already exists. */
	    expr_init(e, VUPVAL, uvidx);
	    return vidx;
	  }
	}
	expr_init(e, VUPVAL, nuv);
	for (;;) {
	  /* Create a new upvalue. */
	  VarIndex *puvtmp;
	  checklimit(fs, nuv, LJ_MAX_UPVAL, "upvalues");
	  fs->uvmap[nuv] = (uint16_t)vidx;
	  fs->nuv = nuv + 1;
	  puvtmp = &fs->uvtmp[nuv];  /* Set below. */
	  fs = fs->prev;  /* Continue in parent. */
	  lj_assertLS(fs != NULL, "variable hash chain broken");
	  if (vidx >= fs->vbase) {  /* Local in that function. */
	    *puvtmp = vidx;
#ifdef STARVEJIT
	    if ((v->info & VSTACK_UV_CAP1)) v->info |= VSTACK_UV_CAPM;
	    else v->info |= VSTACK_UV_CAP1;
#endif
	    fscope_uvmark(fs, v->slot);
	    return vidx;
	  }
	  /* Not a local in that function. Find or create upvalue. */
	  nuv = fs->nuv;
	  for (uvidx = 0; uvidx < nuv; uvidx++) {
	    if (fs->uvmap[uvidx] == vidx) {  /* Upvalue already exists. */
	      *puvtmp = LJ_MAX_VSTACK + uvidx;
	      return vidx;
	    }
	  }
	  /* Not yet an upvalue. Create it and continue. */
	  *puvtmp = LJ_MAX_VSTACK + nuv;
	}
      }
      return vidx;
    }
    vidx = v->prev;
  }
  expr_init(e, VGLOBAL, 0);
  e->u.sval = name;
  return vidx;
}

/* Check for const variable assignment. */
static void var_assign(LexState *ls, ExpDesc *e)
{
  if (e->k == VLOCAL || e->k == VUPVAL) {
    VarInfo *v = &ls->vstack[e->u.s.aux];
    if ((v->info & VSTACK_CONST))
      lj_lex_error(ls, 0, LJ_ERR_XCONSTA, strdata(strref(v->name)));
  }
}

/* -- Goto and label handling --------------------------------------------- */

/* Add a new goto or label. */
static MSize gola_new(LexState *ls, GCstr *name, uint8_t info, BCPos pc)
{
  FuncState *fs = ls->fs;
  MSize vtop = ls->vtop;
  if (LJ_UNLIKELY(vtop >= ls->sizevstack)) {
    if (ls->sizevstack >= LJ_MAX_VSTACK)
      lj_lex_error(ls, 0, LJ_ERR_XLIMC, LJ_MAX_VSTACK);
    lj_mem_growvec(ls->L, ls->vstack, ls->sizevstack, LJ_MAX_VSTACK, VarInfo);
  }
  lj_assertFS(name == NAME_BREAK || name == NAME_CONT ||
	      lj_tab_getstr(fs->kt, name) != NULL,
	      "unanchored label name");
  /* NOBARRIER: name is anchored in fs->kt and ls->vstack is not a GCobj. */
  setgcref(ls->vstack[vtop].name, obj2gco(name));
  ls->vstack[vtop].startpc = pc;
  ls->vstack[vtop].slot = (uint8_t)fs->nactvar;
  ls->vstack[vtop].info = info;
  ls->vtop = vtop+1;
  return vtop;
}

#define gola_isgoto(v)		((v)->info & VSTACK_GOTO)
#define gola_islabel(v)		((v)->info & VSTACK_LABEL)
#define gola_isgotolabel(v)	((v)->info & (VSTACK_GOTO|VSTACK_LABEL))

/* Patch goto to jump to label. */
static void gola_patch(LexState *ls, VarInfo *vg, VarInfo *vl)
{
  FuncState *fs = ls->fs;
  BCPos pc = vg->startpc;
  setgcrefnull(vg->name);  /* Invalidate pending goto. */
  setbc_a(&fs->bcbase[pc].ins, vl->slot);
  jmp_patch(fs, pc, vl->startpc);
}

/* Patch goto to close upvalues. */
static void gola_close(LexState *ls, VarInfo *vg)
{
  FuncState *fs = ls->fs;
  BCPos pc = vg->startpc;
  BCIns *ip = &fs->bcbase[pc].ins;
  lj_assertFS(gola_isgoto(vg), "expected goto");
  lj_assertFS(bc_op(*ip) == BC_JMP || bc_op(*ip) == BC_UCLO,
	      "bad bytecode op %d", bc_op(*ip));
  setbc_a(ip, vg->slot);
  if (bc_op(*ip) == BC_JMP) {
    BCPos next = jmp_next(fs, pc);
    if (next != NO_JMP) jmp_patch(fs, next, pc);  /* Jump to UCLO. */
    setbc_op(ip, BC_UCLO);  /* Turn into UCLO. */
    setbc_j(ip, NO_JMP);
#ifdef STARVEJIT
    if (LJ_UNLIKELY(fs->sj_wide_jmps != NULL))
      sj_wide_jmp_clear(fs, pc);
#endif
  }
}

/* Resolve pending forward gotos for label. */
static void gola_resolve(LexState *ls, FuncScope *bl, MSize idx)
{
  VarInfo *vg = ls->vstack + bl->vstart;
  VarInfo *vl = ls->vstack + idx;
  for (; vg < vl; vg++)
    if (gcrefeq(vg->name, vl->name) && gola_isgoto(vg)) {
      if (vg->slot < vl->slot) {
	GCstr *name = strref(var_get(ls, ls->fs, vg->slot).name);
	lj_assertLS((uintptr_t)name >= VARNAME__MAX, "expected goto name");
	ls->linenumber = ls->fs->bcbase[vg->startpc].line;
	lj_assertLS(strref(vg->name) != NAME_BREAK, "unexpected break");
	if (strref(vg->name) == NAME_CONT) {
	  lj_lex_error(ls, 0, LJ_ERR_XCSCOPE, strdata(name));
	} else {
	  lj_lex_error(ls, 0, LJ_ERR_XGSCOPE,
		       strdata(strref(vg->name)), strdata(name));
	}
      }
      gola_patch(ls, vg, vl);
    }
}

/* Fixup remaining gotos and labels for scope. */
static void gola_fixup(LexState *ls, FuncScope *bl)
{
  VarInfo *v = ls->vstack + bl->vstart;
  VarInfo *ve = ls->vstack + ls->vtop;
  for (; v < ve; v++) {
    GCstr *name = strref(v->name);
    if (name != NULL) {  /* Only consider remaining valid gotos/labels. */
      if (gola_islabel(v)) {
	VarInfo *vg;
	setgcrefnull(v->name);  /* Invalidate label that goes out of scope. */
	for (vg = v+1; vg < ve; vg++)  /* Resolve pending backward gotos. */
	  if (strref(vg->name) == name && gola_isgoto(vg)) {
	    if ((bl->flags&FSCOPE_UPVAL) && vg->slot > v->slot)
	      gola_close(ls, vg);
	    gola_patch(ls, vg, v);
	  }
      } else if (gola_isgoto(v)) {
	if (bl->prev) {  /* Propagate goto, break or continue to outer scope. */
	  bl->prev->flags |= name == NAME_BREAK ? FSCOPE_BREAK :
			     name == NAME_CONT ? FSCOPE_CONT :
			     FSCOPE_GOLA;
	  v->slot = bl->nactvar;
	  if ((bl->flags & FSCOPE_UPVAL))
	    gola_close(ls, v);
	} else {  /* No outer scope: undefined goto label or no loop. */
	  ls->linenumber = ls->fs->bcbase[v->startpc].line;
	  if (name == NAME_BREAK)
	    lj_lex_error(ls, 0, LJ_ERR_XBREAK);
	  else if (name == NAME_CONT)
	    lj_lex_error(ls, 0, LJ_ERR_XCONT);
	  else
	    lj_lex_error(ls, 0, LJ_ERR_XLUNDEF, strdata(name));
	}
      }
    }
  }
}

/* Find existing label. */
static VarInfo *gola_findlabel(LexState *ls, GCstr *name)
{
  VarInfo *v = ls->vstack + ls->fs->bl->vstart;
  VarInfo *ve = ls->vstack + ls->vtop;
  for (; v < ve; v++)
    if (strref(v->name) == name && gola_islabel(v))
      return v;
  return NULL;
}

/* -- Scope handling ------------------------------------------------------ */

/* Begin a scope. */
static void fscope_begin(FuncState *fs, FuncScope *bl, int flags)
{
  bl->nactvar = (uint8_t)fs->nactvar;
  bl->flags = flags;
  bl->vstart = fs->ls->vtop;
  bl->prev = fs->bl;
  fs->bl = bl;
  lj_assertFS(fs->freereg == fs->nactvar, "bad regalloc");
}

/* End a scope. */
static void fscope_end(FuncState *fs)
{
  FuncScope *bl = fs->bl;
  LexState *ls = fs->ls;
  fs->bl = bl->prev;
  var_remove(ls, bl->nactvar);
  fs->freereg = fs->nactvar;
  lj_assertFS(bl->nactvar == fs->nactvar, "bad regalloc");
  if ((bl->flags & (FSCOPE_UPVAL|FSCOPE_NOCLOSE)) == FSCOPE_UPVAL)
    bcemit_AJ(fs, BC_UCLO, bl->nactvar, 0);
  lj_assertFS((bl->flags & (FSCOPE_LOOP|FSCOPE_CONT)) != (FSCOPE_LOOP|FSCOPE_CONT), "dangling continue");
  if ((bl->flags & (FSCOPE_LOOP|FSCOPE_BREAK)) == (FSCOPE_LOOP|FSCOPE_BREAK)) {
    MSize idx;
    bl->flags &= ~FSCOPE_BREAK;
    idx = gola_new(ls, NAME_BREAK, VSTACK_LABEL, fs->pc);
    ls->vtop = idx;  /* Drop break label immediately. */
    gola_resolve(ls, bl, idx);
  }
  if ((bl->flags & (FSCOPE_GOLA|FSCOPE_BREAK|FSCOPE_CONT))) {
    gola_fixup(ls, bl);
  }
}

/* Add continue label. */
static void fscope_continue(FuncState *fs, BCPos cont)
{
  FuncScope *bl = fs->bl;
  if ((bl->flags & FSCOPE_CONT)) {
    LexState *ls = fs->ls;
    MSize idx;
    bl->flags &= ~FSCOPE_CONT;
    idx = gola_new(ls, NAME_CONT, VSTACK_LABEL, cont);
    ls->vtop = idx;  /* Drop continue label immediately. */
    gola_resolve(ls, bl, idx);
  }
}

/* Mark scope as having an upvalue. */
static void fscope_uvmark(FuncState *fs, BCReg level)
{
  FuncScope *bl;
  for (bl = fs->bl; bl && bl->nactvar > level; bl = bl->prev)
    ;
  if (bl)
    bl->flags |= FSCOPE_UPVAL;
}

/* -- Function state management ------------------------------------------- */

/* Fixup bytecode for prototype. */
static void fs_fixup_bc(FuncState *fs, GCproto *pt, BCIns *bc, MSize n)
{
  BCInsLine *base = fs->bcbase;
  MSize i;
  BCIns op;
  pt->sizebc = n;
  if (fs->ls->fr2 != LJ_FR2) op = BC_NOT;  /* Mark non-native prototype. */
  else if ((fs->flags & PROTO_VARARG)) op = BC_FUNCV;
  else op = BC_FUNCF;
  bc[0] = BCINS_AD(op, fs->framesize, 0);
  for (i = 1; i < n; i++)
    bc[i] = base[i].ins;
}

/* Fixup upvalues for child prototype, step #2. */
#ifdef STARVEJIT
/* Verify local register `slot` is never read or written in parent bytecode
** across [fnew_pc + 1, endpc) so a single-closure mutable upvalue can be
** safely preclosed (handles deferred VLOCAL expressions and multi-reg ops). */
static int sj_slot_unused_after(FuncState *fs, uint8_t slot,
				BCPos fnew_pc, BCPos endpc)
{
  BCPos p, lim = (endpc > 0 && endpc < fs->pc) ? endpc : fs->pc;
  for (p = fnew_pc + 1; p < lim; p++) {
    BCIns ins = fs->bcbase[p].ins;
    BCOp op = bc_op(ins);
    uint32_t ra = bc_a(ins);
    if (op == BC_UCLO || op == BC_JMP || op == BC_RET0)
      continue;
    if (op == BC_RET1) {
      if (ra == slot) return 0;
      continue;
    }
    if (op == BC_RET || op == BC_RETM ||
	op == BC_CALL || op == BC_CALLM ||
	op == BC_CALLT || op == BC_CALLMT ||
	op == BC_ITERC || op == BC_ITERN ||
	op == BC_FORI || op == BC_FORL || op == BC_ITERL ||
	op == BC_TSETM) {
      if (slot >= ra) return 0;
      continue;
    }
    if (op == BC_CAT) {
      if (slot >= bc_b(ins) && slot <= bc_c(ins)) return 0;
      continue;
    }
    if (bcmode_a(op) != BCMnone && bcmode_a(op) != BCMdst &&
	bcmode_a(op) != BCMuv && ra == slot)
      return 0;
    if (bcmode_b(op) == BCMvar && bc_b(ins) == slot)
      return 0;
    if (bcmode_c(op) == BCMvar && bc_c(ins) == slot)
      return 0;
    if (bcmode_d(op) == BCMvar && bc_d(ins) == slot)
      return 0;
  }
  return 1;
}

static int sj_uv_survives_loop(FuncState *fs, BCPos fnew_pc,
                               BCPos startpc, BCPos endpc)
{
  BCPos p, lim = endpc < fs->pc ? endpc : fs->pc;
  for (p = fnew_pc; p < lim; p++) {
    BCIns ins = fs->bcbase[p].ins;
    if (bcmode_d(bc_op(ins)) == BCMjump) {
      ptrdiff_t j = bc_j(ins);
      if (j < 0) {
        ptrdiff_t tgt = (ptrdiff_t)p + 1 + j;
        BCPos ntgt = tgt > 0 ? (BCPos)tgt : 0;
        if (ntgt <= fnew_pc && startpc <= ntgt)
          return 1;
      }
    }
  }
  return 0;
}

static void fs_fixup_uv2(FuncState *fs, GCproto *pt, ptrdiff_t kidx)
{
  VarInfo *vstack = fs->ls->vstack;
  uint16_t *uv = proto_uv(pt);
  MSize i, n = pt->sizeuv;
  BCPos fnew_pc = 0, min_pc = 0;
  int in_loop = 0;
  if (kidx >= 0) {
    BCPos p;
    for (p = 1; p < fs->pc; p++) {
      BCIns ins = fs->bcbase[p].ins;
      if (bc_op(ins) == BC_FNEW && (ptrdiff_t)bc_d(ins) == kidx) {
	fnew_pc = p;
	break;
      }
    }
    if (fnew_pc != 0) {
      int changed;
      min_pc = fnew_pc;
      /* Fixed-point lower bound of all PCs reachable from fnew_pc via any
      ** chain of forward and backward jumps (loops, repeat..until, gotos).
      */
      do {
	changed = 0;
	for (p = min_pc; p < fs->pc; p++) {
	  BCIns ins = fs->bcbase[p].ins;
	  if (bcmode_d(bc_op(ins)) == BCMjump) {
	    ptrdiff_t j = bc_j(ins);
	    if (j < 0) {
	      ptrdiff_t tgt = (ptrdiff_t)p + 1 + j;
	      BCPos ntgt = tgt > 0 ? (BCPos)tgt : 0;
	      if (ntgt <= fnew_pc)
		in_loop = 1;
	      if (ntgt < min_pc) {
		min_pc = ntgt;
		changed = 1;
	      }
	    }
	  }
	}
      } while (changed);
    }
  }
  for (i = 0; i < n; i++) {
    VarIndex vidx = uv[i];
    if (vidx >= LJ_MAX_VSTACK) {
      uv[i] = vidx - LJ_MAX_VSTACK;
    } else if ((vstack[vidx].info & VSTACK_VAR_RW)) {
      uint16_t pre = 0;
      if (fnew_pc != 0 &&
	  !(vstack[vidx].info & (VSTACK_SELF_FN | VSTACK_UV_CAPM)) &&
	  fnew_pc >= vstack[vidx].startpc &&
	  vstack[vidx].last_write_pc < min_pc) {
	if (!(vstack[vidx].info & VSTACK_UV_RW)) {
	  if (!in_loop ||
	      !sj_uv_survives_loop(fs, fnew_pc, vstack[vidx].startpc,
				   vstack[vidx].endpc))
	    pre = PROTO_UV_PRECLOSE;
	} else if (!in_loop &&
		   sj_slot_unused_after(fs, vstack[vidx].slot,
					fnew_pc, vstack[vidx].endpc)) {
	  pre = PROTO_UV_PRECLOSE;
	}
      }
      uv[i] = vstack[vidx].slot | PROTO_UV_LOCAL | pre;
    } else {
      uint16_t pre = ((vstack[vidx].info & (VSTACK_SELF_FN | VSTACK_UV_CAPM)) ||
		      (fnew_pc != 0 && fnew_pc < vstack[vidx].startpc) ||
		      (in_loop &&
		       sj_uv_survives_loop(fs, fnew_pc, vstack[vidx].startpc,
					   vstack[vidx].endpc)))
		     ? 0 : PROTO_UV_PRECLOSE;
      uv[i] = vstack[vidx].slot | PROTO_UV_LOCAL | PROTO_UV_IMMUTABLE | pre;
    }
  }
}
#else
static void fs_fixup_uv2(FuncState *fs, GCproto *pt)
{
  VarInfo *vstack = fs->ls->vstack;
  uint16_t *uv = proto_uv(pt);
  MSize i, n = pt->sizeuv;
  for (i = 0; i < n; i++) {
    VarIndex vidx = uv[i];
    if (vidx >= LJ_MAX_VSTACK)
      uv[i] = vidx - LJ_MAX_VSTACK;
    else if ((vstack[vidx].info & VSTACK_VAR_RW))
      uv[i] = vstack[vidx].slot | PROTO_UV_LOCAL;
    else
      uv[i] = vstack[vidx].slot | PROTO_UV_LOCAL | PROTO_UV_IMMUTABLE;
  }
}
#endif

/* Fixup constants for prototype. */
static void fs_fixup_k(FuncState *fs, GCproto *pt, void *kptr)
{
  GCtab *kt;
  TValue *array;
  Node *node;
  MSize i, hmask;
  checklimitgt(fs, fs->nkn, BCMAX_D+1, "constants");
  checklimitgt(fs, fs->nkgc, BCMAX_D+1, "constants");
#ifdef STARVEJIT
  checklimitgt(fs, fs->nkext, SJ_KEXT_MAX, "constants");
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
  if (fs->nkext > 0) {
    pt->kext = lj_mem_newvec_t(fs->L, fs->nkext, TValue, SJ_PROF_ALLOC_PROTO);
    pt->sizekext = fs->nkext;
    for (i = 0; i < fs->nkext; i++)
      setnilV(&pt->kext[i]);
  }
#endif
  setmref(pt->k, kptr);
  pt->sizekn = fs->nkn;
  pt->sizekgc = fs->nkgc;
  kt = fs->kt;
  array = tvref(kt->array);
  for (i = 0; i < kt->asize; i++)
    if (tvhaskslot(&array[i])) {
#ifdef STARVEJIT
      uint32_t slot = tvkslot(&array[i]);
      TValue *tv = (slot & SJ_KEXT_FLAG)
	? &pt->kext[slot & SJ_KEXT_MASK]
	: &((TValue *)kptr)[slot];
#else
      TValue *tv = &((TValue *)kptr)[tvkslot(&array[i])];
#endif
      if (LJ_DUALNUM)
	setintV(tv, (int32_t)i);
      else
	setnumV(tv, (lua_Number)i);
    }
  node = noderef(kt->node);
  hmask = kt->hmask;
#if defined(STARVEJIT) && LJ_GC64
  lj_assertFS(!sj_tab_is_shaped(kt), "parser kt must not be shaped");
#endif
  for (i = 0; i <= hmask; i++) {
    Node *n = &node[i];
    if (tvhaskslot(&n->val)) {
#ifdef STARVEJIT
      uint32_t rawslot = tvkslot(&n->val);
      if (rawslot & SJ_KEXT_FLAG) {
	TValue *tv = &pt->kext[rawslot & SJ_KEXT_MASK];
	*tv = n->key;
	if (tvisgcv(&n->key)) {
	  lj_gc_objbarrier(fs->L, pt, gcV(&n->key));
	  if (tvisproto(&n->key))
	    fs_fixup_uv2(fs, gco2pt(gcV(&n->key)), -1);
	}
	continue;
      }
      ptrdiff_t kidx = (ptrdiff_t)rawslot;
#else
      ptrdiff_t kidx = (ptrdiff_t)tvkslot(&n->val);
#endif
      lj_assertFS(!tvisint(&n->key), "unexpected integer key");
      if (tvisnum(&n->key)) {
	TValue *tv = &((TValue *)kptr)[kidx];
	if (LJ_DUALNUM) {
	  int64_t i64;
	  int32_t k;
	  lj_assertFS(!tvismzero(&n->key), "unexpected -0 key");
	  if (lj_num2int_check(numV(&n->key), i64, k))
	    setintV(tv, k);
	  else
	    *tv = n->key;
	} else {
	  *tv = n->key;
	}
      } else {
	GCobj *o = gcV(&n->key);
	setgcref(((GCRef *)kptr)[~kidx], o);
	lj_gc_objbarrier(fs->L, pt, o);
	if (tvisproto(&n->key))
#ifdef STARVEJIT
	  fs_fixup_uv2(fs, gco2pt(o), kidx);
#else
	  fs_fixup_uv2(fs, gco2pt(o));
#endif
      }
    }
  }
#ifdef STARVEJIT
  if (fs->kpinned) {
    for (i = 0; i < fs->nkpinned; i++) {
      if (fs->kpinned[i].is_num) {
	TValue *tv = &((TValue *)kptr)[fs->kpinned[i].slot];
	if (LJ_DUALNUM) {
	  int64_t i64;
	  int32_t k;
	  if (lj_num2int_check(numV(&fs->kpinned[i].tv), i64, k))
	    setintV(tv, k);
	  else
	    *tv = fs->kpinned[i].tv;
	} else {
	  *tv = fs->kpinned[i].tv;
	}
      } else {
	GCobj *o = gcV(&fs->kpinned[i].tv);
	setgcref(((GCRef *)kptr)[~(ptrdiff_t)fs->kpinned[i].slot], o);
	lj_gc_objbarrier(fs->L, pt, o);
      }
    }
    lj_mem_free(G(fs->L), fs->kpinned, fs->capkpinned * sizeof(*fs->kpinned));
    fs->kpinned = NULL;
    fs->nkpinned = fs->capkpinned = 0;
  }
#endif
}

/* Fixup upvalues for prototype, step #1. */
static void fs_fixup_uv1(FuncState *fs, GCproto *pt, uint16_t *uv)
{
  setmref(pt->uv, uv);
  pt->sizeuv = fs->nuv;
  memcpy(uv, fs->uvtmp, fs->nuv*sizeof(VarIndex));
}

#ifndef LUAJIT_DISABLE_DEBUGINFO
/* Prepare lineinfo for prototype. */
static size_t fs_prep_line(FuncState *fs, BCLine numline)
{
  lj_assertFS(numline >= 0, "prototype with bad line number range");
  return (fs->pc-1) << (numline < 256 ? 0 : numline < 65536 ? 1 : 2);
}

/* Fixup lineinfo for prototype. */
static void fs_fixup_line(FuncState *fs, GCproto *pt,
			  void *lineinfo, BCLine numline)
{
  BCInsLine *base = fs->bcbase + 1;
  BCLine first = fs->minline;
  MSize i = 0, n = fs->pc-1;
  pt->firstline = first;
  pt->numline = numline;
  setmref(pt->lineinfo, lineinfo);
  if (LJ_LIKELY(numline < 256)) {
    uint8_t *li = (uint8_t *)lineinfo;
    do {
      BCLine delta = base[i].line - first;
      lj_assertFS(delta >= 0 && delta < 256, "bad line delta");
      li[i] = (uint8_t)delta;
    } while (++i < n);
  } else if (LJ_LIKELY(numline < 65536)) {
    uint16_t *li = (uint16_t *)lineinfo;
    do {
      BCLine delta = base[i].line - first;
      lj_assertFS(delta >= 0 && delta < 65536, "bad line delta");
      li[i] = (uint16_t)delta;
    } while (++i < n);
  } else {
    uint32_t *li = (uint32_t *)lineinfo;
    do {
      BCLine delta = base[i].line - first;
      lj_assertFS(delta >= 0, "bad line delta");
      li[i] = (uint32_t)delta;
    } while (++i < n);
  }
}

/* Prepare variable info for prototype. */
static size_t fs_prep_var(LexState *ls, FuncState *fs, size_t *ofsvar)
{
  VarInfo *vs = ls->vstack, *ve;
  MSize i, n;
  BCPos lastpc;
  lj_buf_reset(&ls->sb);  /* Copy to temp. string buffer. */
  /* Store upvalue names. */
  for (i = 0, n = fs->nuv; i < n; i++) {
    GCstr *s = strref(vs[fs->uvmap[i]].name);
    MSize len = s->len+1;
    char *p = lj_buf_more(&ls->sb, len);
    p = lj_buf_wmem(p, strdata(s), len);
    ls->sb.w = p;
  }
  *ofsvar = sbuflen(&ls->sb);
  lastpc = 0;
  /* Store local variable names and compressed ranges. */
  for (ve = vs + ls->vtop, vs += fs->vbase; vs < ve; vs++) {
    if (!gola_isgotolabel(vs)) {
      GCstr *s = strref(vs->name);
      BCPos startpc;
      char *p;
      if ((uintptr_t)s < VARNAME__MAX) {
	p = lj_buf_more(&ls->sb, 1 + 2*5);
	*p++ = (char)(uintptr_t)s;
      } else {
	MSize len = s->len+1;
	p = lj_buf_more(&ls->sb, len + 2*5);
	p = lj_buf_wmem(p, strdata(s), len);
      }
      startpc = vs->startpc;
      p = lj_strfmt_wuleb128(p, startpc-lastpc);
      p = lj_strfmt_wuleb128(p, vs->endpc-startpc);
      ls->sb.w = p;
      lastpc = startpc;
    }
  }
  lj_buf_putb(&ls->sb, '\0');  /* Terminator for varinfo. */
  return sbuflen(&ls->sb);
}

/* Fixup variable info for prototype. */
static void fs_fixup_var(LexState *ls, GCproto *pt, uint8_t *p, size_t ofsvar)
{
  setmref(pt->uvinfo, p);
  setmref(pt->varinfo, (char *)p + ofsvar);
  memcpy(p, ls->sb.b, sbuflen(&ls->sb));  /* Copy from temp. buffer. */
}
#else

/* Initialize with empty debug info, if disabled. */
#define fs_prep_line(fs, numline)		(UNUSED(numline), 0)
#define fs_fixup_line(fs, pt, li, numline) \
  pt->firstline = pt->numline = 0, setmref((pt)->lineinfo, NULL)
#define fs_prep_var(ls, fs, ofsvar)		(UNUSED(ofsvar), 0)
#define fs_fixup_var(ls, pt, p, ofsvar) \
  setmref((pt)->uvinfo, NULL), setmref((pt)->varinfo, NULL)

#endif

/* Fixup return instruction for prototype. */
static void fs_fixup_ret(FuncState *fs)
{
  BCPos lastpc = fs->pc;
  if (lastpc <= fs->lasttarget || !bc_isret_or_tail(bc_op(fs->bcbase[lastpc-1].ins))) {
    if ((fs->bl->flags & FSCOPE_UPVAL))
      bcemit_AJ(fs, BC_UCLO, 0, 0);
    bcemit_AD(fs, BC_RET0, 0, 1);  /* Need final return. */
  }
  fs->bl->flags |= FSCOPE_NOCLOSE;  /* Handled above. */
  fscope_end(fs);
  lj_assertFS(fs->bl == NULL, "bad scope nesting");
  /* May need to fixup returns encoded before first function was created. */
  if (fs->flags & PROTO_FIXUP_RETURN) {
    BCPos pc;
    for (pc = 1; pc < lastpc; pc++) {
      BCIns ins = fs->bcbase[pc].ins;
      BCPos offset;
      switch (bc_op(ins)) {
#ifdef STARVEJIT
      case BC_CALLMT: case BC_CALLT:
	/* StarveJIT closes open upvalues dynamically in BC_CALLT (before Lua
	** frame collapse) and in the paired BC_RETM (after C/fast return).
	*/
	if (pc + 1 < lastpc && bc_op(fs->bcbase[pc + 1].ins) == BC_RETM &&
	    bc_a(fs->bcbase[pc + 1].ins) == bc_a(ins) &&
	    bc_d(fs->bcbase[pc + 1].ins) == 0)
	  pc++;  /* Skip paired RETM after CALLT/CALLMT. */
	break;
      case BC_RETM:
	/* BC_RETM closes open upvalues dynamically at runtime, preserving
	** MULTRES producer->BC_RETM adjacency without a UCLO trampoline.
	*/
	break;
#else
      case BC_CALLMT: case BC_CALLT:
      case BC_RETM:
#endif
      case BC_RET: case BC_RET0: case BC_RET1:
	offset = bcemit_INS(fs, ins);  /* Copy original instruction. */
	fs->bcbase[offset].line = fs->bcbase[pc].line;
#ifdef STARVEJIT
	fs->bcbase[pc].ins = BCINS_AD(BC_UCLO, 0, 0);
	jmp_patchins(fs, pc, offset);
#else
	offset = offset-(pc+1)+BCBIAS_J;
	if (offset > BCMAX_D)
	  err_syntax(fs->ls, LJ_ERR_XFIXUP);
	/* Replace with UCLO plus branch. */
	fs->bcbase[pc].ins = BCINS_AD(BC_UCLO, 0, offset);
#endif
	break;
      case BC_FNEW:
	return;  /* We're done. */
      default:
	break;
      }
    }
  }
}

#ifdef STARVEJIT
/* -- Zero-overhead Jump-Island Relaxation (STARVEJIT-3Z) ----------------- */

enum {
  SJ_LK_NONE = 0,
  SJ_LK_FORI,
  SJ_LK_FORL,
  SJ_LK_ITER_HEAD,
  SJ_LK_ITER_CALL,
  SJ_LK_ITER_LOOP,
  SJ_LK_ITER_ORPHAN
};

typedef struct SJIsland {
  int32_t *dsts;
  uint32_t len;
  uint32_t cap;
  uint32_t *ht;		/* Open-addressed index table: 0 = empty, slot+1. */
  uint32_t ht_mask;
} SJIsland;

static int sj_island_grow_ht(SJIsland *isl, uint32_t ncap)
{
  uint32_t *nht = (uint32_t *)calloc(ncap, sizeof(uint32_t));
  uint32_t nmask = ncap - 1u, i;
  if (!nht) return 0;
  for (i = 0; i < isl->len; i++) {
    uint32_t idx = ((uint32_t)isl->dsts[i] * 2654435761u) & nmask;
    while (nht[idx] != 0) idx = (idx + 1u) & nmask;
    nht[idx] = i + 1u;
  }
  free(isl->ht);
  isl->ht = nht;
  isl->ht_mask = nmask;
  return 1;
}

static int sj_island_intern(SJIsland *isl, int32_t dst)
{
  uint32_t idx;
  if (!isl->ht) {
    if (!sj_island_grow_ht(isl, 16u)) return 0;
  } else if ((isl->len + 1u) * 2u > isl->ht_mask + 1u) {
    if (!sj_island_grow_ht(isl, (isl->ht_mask + 1u) * 2u)) return 0;
  }
  idx = ((uint32_t)dst * 2654435761u) & isl->ht_mask;
  for (;;) {
    uint32_t v = isl->ht[idx];
    if (v == 0) break;
    if (isl->dsts[v - 1u] == dst) return 1;
    idx = (idx + 1u) & isl->ht_mask;
  }
  if (isl->len >= isl->cap) {
    uint32_t ncap = isl->cap ? isl->cap * 2u : 8u;
    int32_t *nd = (int32_t *)realloc(isl->dsts, ncap * sizeof(int32_t));
    if (!nd) return 0;
    isl->dsts = nd;
    isl->cap = ncap;
  }
  isl->dsts[isl->len] = dst;
  isl->ht[idx] = isl->len + 1u;
  isl->len++;
  return 1;
}

static uint32_t sj_island_find(const SJIsland *isl, int32_t dst)
{
  uint32_t idx = ((uint32_t)dst * 2654435761u) & isl->ht_mask;
  for (;;) {
    uint32_t v = isl->ht[idx];
    if (v == 0) return ~(uint32_t)0;
    if (isl->dsts[v - 1u] == dst) return v - 1u;
    idx = (idx + 1u) & isl->ht_mask;
  }
}

/* Safe bytecode boundary before instruction p where inserting a skip-guarded
** BC_JMP island never splits paired LuaJIT bytecodes or canonical loop headers. */
static int sj_is_safe_island_pos(const BCIns *bc, uint32_t n, uint32_t p)
{
  BCOp prev_op, cur_op;
  if (p < 2u || p >= n) return 0;
  prev_op = bc_op(bc[p - 1u]);
  cur_op = bc_op(bc[p]);
  if (prev_op <= BC_ISNUM) return 0;
  if (prev_op == BC_CALLM || prev_op == BC_CALLMT || prev_op == BC_CALLT ||
      prev_op == BC_ITERC || prev_op == BC_ITERN ||
      (prev_op == BC_CALL && bc_b(bc[p - 1u]) == 0) ||
      (prev_op == BC_VARG && bc_b(bc[p - 1u]) == 0))
    return 0;
  if (cur_op == BC_RETM || cur_op == BC_TSETM ||
      cur_op == BC_CALLM || cur_op == BC_CALLMT ||
      cur_op == BC_ITERL || cur_op == BC_IITERL || cur_op == BC_JITERL ||
      cur_op == BC_FORL || cur_op == BC_IFORL || cur_op == BC_JFORL ||
      cur_op == BC_ITERN || cur_op == BC_ITERC)
    return 0;
  if (prev_op == BC_UCLO ||
      prev_op == BC_FORI || prev_op == BC_JFORI ||
      prev_op == BC_FORL || prev_op == BC_IFORL || prev_op == BC_JFORL ||
      prev_op == BC_ISNEXT ||
      prev_op == BC_ITERL || prev_op == BC_IITERL || prev_op == BC_JITERL)
    return 0;
  if (p + 1u < n) {
    BCOp next_op = bc_op(bc[p + 1u]);
    if (next_op == BC_ITERN || next_op == BC_ITERC || next_op == BC_FORL)
      return 0;
  }
  return 1;
}

int sj_relax_wide_jmps(const BCIns *bc_in, const BCLine *lines_in,
		       const int32_t *tgt_in, uint32_t nbc,
		       uint8_t framesize,
		       BCIns **bc_out, BCLine **lines_out,
		       uint32_t *nbc_out, uint32_t **orig_to_new_out)
{
  BCIns *cur_bc = NULL;
  BCLine *cur_lines = NULL;
  int32_t *cur_tgt = NULL;
  uint32_t *cum_map = NULL;
  uint32_t cur_n = nbc;
  int pass, rc = 0;

  *bc_out = NULL;
  *lines_out = NULL;
  *nbc_out = 0;
  if (orig_to_new_out) *orig_to_new_out = NULL;

  cur_bc = (BCIns *)malloc(nbc * sizeof(BCIns));
  cur_lines = (BCLine *)malloc(nbc * sizeof(BCLine));
  cur_tgt = (int32_t *)malloc(nbc * sizeof(int32_t));
  cum_map = (uint32_t *)malloc((nbc + 1u) * sizeof(uint32_t));
  if (!cur_bc || !cur_lines || !cur_tgt || !cum_map) {
    rc = -1;
    goto fail;
  }
  memcpy(cur_bc, bc_in, nbc * sizeof(BCIns));
  memcpy(cur_lines, lines_in, nbc * sizeof(BCLine));
  memcpy(cur_tgt, tgt_in, nbc * sizeof(int32_t));
  {
    uint32_t i;
    for (i = 0; i <= nbc; i++) cum_map[i] = i;
  }

  for (pass = 0; pass < 10; pass++) {
    uint32_t pc;
    int has_wide_loop = 0;
    int has_wide_jmp = 0;
    uint8_t *lkind = NULL;
    uint32_t *lpair = NULL;

    /* 1. Scan for any out-of-range jumps (and demote wide BC_LOOP to bc_j=0 sentinel). */
    for (pc = 1u; pc < cur_n; pc++) {
      BCOp op = bc_op(cur_bc[pc]);
      int32_t dst, delta;
      if (bcmode_d(op) != BCMjump) continue;
      dst = cur_tgt[pc];
      if (op == BC_LOOP && dst < 0) continue;
      /* Demote BC_LOOP whenever its paired back-edge jump at dst-1 is wide,
      ** so Step B rerouting that back-edge to an island never leaves rec_setup_root
      ** reading an island-targeted jump as J->bc_min. */
      if (op == BC_LOOP && dst >= 2 && (uint32_t)dst <= cur_n) {
	uint32_t end_pc = (uint32_t)(dst - 1);
	BCOp eop = bc_op(cur_bc[end_pc]);
	if ((eop == BC_JMP || eop == BC_UCLO) && cur_tgt[end_pc] >= 0) {
	  int32_t edelta = cur_tgt[end_pc] - (int32_t)(end_pc + 1u);
	  if (edelta < -32768 || edelta > 32767) {
	    cur_tgt[pc] = -1;
	    continue;
	  }
	}
      }
      delta = dst - (int32_t)(pc + 1u);
      if (delta >= -32768 && delta <= 32767) continue;
      if (op == BC_LOOP) {
	cur_tgt[pc] = -1;
	continue;
      }
      if (op == BC_JMP || op == BC_UCLO) {
	has_wide_jmp = 1;
	continue;
      }
      has_wide_loop = 1;
    }

    /* Check if any paired loop header/tail needs canonical widening (even if only
    ** one of the pair overflowed, e.g. FORI forward or FORL backward). */
    if (has_wide_loop) {
      lkind = (uint8_t *)calloc(cur_n, 1);
      lpair = (uint32_t *)calloc(cur_n, sizeof(uint32_t));
      if (!lkind || !lpair) {
	free(lkind); free(lpair);
	rc = -1;
	goto fail;
      }
      for (pc = 1u; pc < cur_n; pc++) {
	BCOp op = bc_op(cur_bc[pc]);
	if (op == BC_FORI) {
	  int32_t after_loop = cur_tgt[pc];
	  if (after_loop >= (int32_t)pc + 2 && (uint32_t)after_loop <= cur_n) {
	    uint32_t forl_pc = (uint32_t)(after_loop - 1);
	    if (bc_op(cur_bc[forl_pc]) == BC_FORL &&
		cur_tgt[forl_pc] == (int32_t)(pc + 1u)) {
	      int32_t d1 = after_loop - (int32_t)(pc + 1u);
	      int32_t d2 = (int32_t)(pc + 1u) - (int32_t)(forl_pc + 1u);
	      if (d1 < -32768 || d1 > 32767 || d2 < -32768 || d2 > 32767) {
		lkind[pc] = SJ_LK_FORI; lpair[pc] = forl_pc;
		lkind[forl_pc] = SJ_LK_FORL; lpair[forl_pc] = pc;
	      }
	    }
	  }
	} else if (op == BC_ITERL) {
	  int32_t body_start = cur_tgt[pc];
	  int32_t d_back = body_start - (int32_t)(pc + 1u);
	  int matched = 0;
	  if (pc >= 3u &&
	      (bc_op(cur_bc[pc - 1u]) == BC_ITERN || bc_op(cur_bc[pc - 1u]) == BC_ITERC) &&
	      body_start >= 2 && (uint32_t)body_start <= pc - 1u) {
	    uint32_t iter_pc = pc - 1u;
	    uint32_t head_pc = (uint32_t)(body_start - 1);
	    BCOp hop = bc_op(cur_bc[head_pc]);
	    if ((hop == BC_ISNEXT || hop == BC_JMP) &&
		cur_tgt[head_pc] == (int32_t)iter_pc) {
	      int32_t d_fwd = (int32_t)iter_pc - (int32_t)(head_pc + 1u);
	      if (d_fwd < -32768 || d_fwd > 32767 || d_back < -32768 || d_back > 32767) {
		lkind[head_pc] = SJ_LK_ITER_HEAD; lpair[head_pc] = iter_pc;
		lkind[iter_pc] = SJ_LK_ITER_CALL; lpair[iter_pc] = head_pc;
		lkind[pc] = SJ_LK_ITER_LOOP; lpair[pc] = head_pc;
	      }
	      matched = 1;
	    }
	  }
	  if (!matched && (d_back < -32768 || d_back > 32767))
	    lkind[pc] = SJ_LK_ITER_ORPHAN;
	}
      }
      /* Verify every overflowing non-JMP/UCLO loop op was matched. */
      for (pc = 1u; pc < cur_n; pc++) {
	BCOp op = bc_op(cur_bc[pc]);
	int32_t delta;
	if (bcmode_d(op) != BCMjump || op == BC_JMP || op == BC_UCLO || op == BC_LOOP)
	  continue;
	delta = cur_tgt[pc] - (int32_t)(pc + 1u);
	if ((delta < -32768 || delta > 32767) && lkind[pc] == SJ_LK_NONE) {
	  free(lkind); free(lpair);
	  rc = -2;
	  goto fail;
	}
      }

      /* Step A: Emit canonical 4/5-insn trampolines for wide loops. */
      {
	uint32_t *step_map = (uint32_t *)malloc((cur_n + 1u) * sizeof(uint32_t));
	uint32_t new_n = 1u;
	BCIns *next_bc = NULL;
	BCLine *next_lines = NULL;
	int32_t *next_tgt = NULL;
	if (!step_map) {
	  free(lkind); free(lpair);
	  rc = -1;
	  goto fail;
	}
	step_map[0] = 0;
	for (pc = 1u; pc < cur_n; pc++) {
	  step_map[pc] = new_n;
	  switch (lkind[pc]) {
	  case SJ_LK_FORI: new_n += 4u; break;
	  case SJ_LK_ITER_HEAD: new_n += 5u; break;
	  case SJ_LK_ITER_LOOP: break;  /* Removed; maps to after_loop. */
	  case SJ_LK_ITER_ORPHAN: new_n += 3u; break;
	  default: new_n += 1u; break;
	  }
	}
	step_map[cur_n] = new_n;
	if (new_n >= LJ_MAX_BCINS) {
	  free(step_map); free(lkind); free(lpair);
	  rc = -2;
	  goto fail;
	}
	next_bc = (BCIns *)malloc(new_n * sizeof(BCIns));
	next_lines = (BCLine *)malloc(new_n * sizeof(BCLine));
	next_tgt = (int32_t *)malloc(new_n * sizeof(int32_t));
	if (!next_bc || !next_lines || !next_tgt) {
	  free(next_bc); free(next_lines); free(next_tgt);
	  free(step_map); free(lkind); free(lpair);
	  rc = -1;
	  goto fail;
	}
	next_bc[0] = cur_bc[0];
	next_lines[0] = cur_lines[0];
	next_tgt[0] = -1;
	for (pc = 1u; pc < cur_n; pc++) {
	  uint32_t np = step_map[pc];
	  switch (lkind[pc]) {
	  case SJ_LK_FORI: {
	    uint32_t forl_pc = lpair[pc];
	    BCReg base = bc_a(cur_bc[pc]);
	    next_bc[np + 0u] = BCINS_AJ(BC_FORI, base, 2);
	    next_lines[np + 0u] = cur_lines[pc];
	    next_tgt[np + 0u] = (int32_t)(np + 3u);
	    next_bc[np + 1u] = BCINS_AJ(BC_JMP, framesize, 2);
	    next_lines[np + 1u] = cur_lines[pc];
	    next_tgt[np + 1u] = (int32_t)(np + 4u);
	    next_bc[np + 2u] = BCINS_AJ(BC_FORL, base, -2);
	    next_lines[np + 2u] = cur_lines[forl_pc];
	    next_tgt[np + 2u] = (int32_t)(np + 1u);
	    next_bc[np + 3u] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np + 3u] = cur_lines[pc];
	    next_tgt[np + 3u] = (int32_t)step_map[forl_pc + 1u];
	    break;
	  }
	  case SJ_LK_FORL: {
	    uint32_t fori_pc = lpair[pc];
	    next_bc[np] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np] = cur_lines[pc];
	    next_tgt[np] = (int32_t)(step_map[fori_pc] + 2u);
	    break;
	  }
	  case SJ_LK_ITER_HEAD: {
	    uint32_t iter_pc = lpair[pc];
	    uint32_t iterl_pc = iter_pc + 1u;
	    next_bc[np + 0u] = BCINS_AJ(bc_op(cur_bc[pc]), bc_a(cur_bc[pc]), 1);
	    next_lines[np + 0u] = cur_lines[pc];
	    next_tgt[np + 0u] = (int32_t)(np + 2u);
	    next_bc[np + 1u] = BCINS_AJ(BC_JMP, framesize, 3);
	    next_lines[np + 1u] = cur_lines[pc];
	    next_tgt[np + 1u] = (int32_t)(np + 5u);
	    next_bc[np + 2u] = cur_bc[iter_pc];
	    next_lines[np + 2u] = cur_lines[iter_pc];
	    next_tgt[np + 2u] = -1;
	    next_bc[np + 3u] = BCINS_AJ(BC_ITERL, bc_a(cur_bc[iterl_pc]), -3);
	    next_lines[np + 3u] = cur_lines[iterl_pc];
	    next_tgt[np + 3u] = (int32_t)(np + 1u);
	    next_bc[np + 4u] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np + 4u] = cur_lines[iterl_pc];
	    next_tgt[np + 4u] = (int32_t)step_map[iterl_pc + 1u];
	    break;
	  }
	  case SJ_LK_ITER_CALL: {
	    uint32_t head_pc = lpair[pc];
	    next_bc[np] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np] = cur_lines[pc];
	    next_tgt[np] = (int32_t)(step_map[head_pc] + 2u);
	    break;
	  }
	  case SJ_LK_ITER_LOOP:
	    break;
	  case SJ_LK_ITER_ORPHAN: {
	    next_bc[np + 0u] = BCINS_AJ(BC_IITERL, bc_a(cur_bc[pc]), 1);
	    next_lines[np + 0u] = cur_lines[pc];
	    next_tgt[np + 0u] = (int32_t)(np + 2u);
	    next_bc[np + 1u] = BCINS_AJ(BC_JMP, framesize, 1);
	    next_lines[np + 1u] = cur_lines[pc];
	    next_tgt[np + 1u] = (int32_t)(np + 3u);
	    next_bc[np + 2u] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[np + 2u] = cur_lines[pc];
	    next_tgt[np + 2u] = (int32_t)step_map[cur_tgt[pc]];
	    break;
	  }
	  default:
	    next_bc[np] = cur_bc[pc];
	    next_lines[np] = cur_lines[pc];
	    if (cur_tgt[pc] >= 0)
	      next_tgt[np] = (int32_t)step_map[cur_tgt[pc]];
	    else
	      next_tgt[np] = -1;
	    break;
	  }
	}
	{
	  uint32_t i;
	  for (i = 0; i <= nbc; i++) cum_map[i] = step_map[cum_map[i]];
	}
	free(step_map); free(lkind); free(lpair);
	free(cur_bc); free(cur_lines); free(cur_tgt);
	cur_bc = next_bc; cur_lines = next_lines; cur_tgt = next_tgt; cur_n = new_n;
	continue;
      }
    }

    if (!has_wide_jmp)
      break;  /* Converged: every jump strictly fits in [-32768..+32767]! */

      /* Step B: Place stepping-stone BC_JMP islands for all wide BC_JMP / BC_UCLO. */
    {
      uint32_t step = (pass <= 1) ? 24000u : (pass <= 3) ? 16000u : 8000u;
      uint32_t search_rad = (step >= 16000u) ? 8000u : 2600u;
      uint32_t max_anchors = cur_n / step + 4u;
      uint32_t *anchors = (uint32_t *)malloc(max_anchors * sizeof(uint32_t));
      uint8_t *unsafe = (uint8_t *)calloc(cur_n, 1);
      SJIsland *isl = NULL;
      uint32_t *isl_base = NULL;
      uint32_t *step_map = NULL;
      BCIns *next_bc = NULL;
      BCLine *next_lines = NULL;
      int32_t *next_tgt = NULL;
      uint32_t n_anchors = 0, pos = step, prev_a = 1u, ai, new_n;
      uint64_t new_n64;
      if (!anchors || !unsafe) { rc = -1; goto stepb_fail; }

      /* Forbid island anchors that would detach a custom-iterator BC_JMP header
      ** from BC_ITERL's body_start, split SJ_LK_ITER_ORPHAN's np+2 target, or
      ** detach a BC_LOOP's after_loop target from its paired backward BC_JMP. */
      for (pc = 1u; pc < cur_n; pc++) {
	BCOp op = bc_op(cur_bc[pc]);
	if ((op == BC_ITERL || op == BC_IITERL || op == BC_JITERL || op == BC_LOOP) &&
	    cur_tgt[pc] >= 1 && (uint32_t)cur_tgt[pc] < cur_n) {
	  unsafe[(uint32_t)cur_tgt[pc]] = 1;
	}
      }

      while (pos < cur_n - 1u) {
	uint32_t found = 0, d;
	for (d = 0; d <= search_rad; d++) {
	  if (pos + d < cur_n && pos + d > prev_a + 1u &&
	      !unsafe[pos + d] &&
	      sj_is_safe_island_pos(cur_bc, cur_n, pos + d)) {
	    found = pos + d; break;
	  }
	  if (d > 0 && pos > d && pos - d > prev_a + 1u &&
	      !unsafe[pos - d] &&
	      sj_is_safe_island_pos(cur_bc, cur_n, pos - d)) {
	    found = pos - d; break;
	  }
	}
	if (!found) {
	  rc = -2;
	  goto stepb_fail;
	}
	if (n_anchors >= max_anchors) {
	  uint32_t nm = max_anchors * 2u;
	  uint32_t *na = (uint32_t *)realloc(anchors, nm * sizeof(uint32_t));
	  if (!na) { rc = -1; goto stepb_fail; }
	  anchors = na; max_anchors = nm;
	}
	anchors[n_anchors++] = found;
	prev_a = found;
	pos = found + step;
      }
      free(unsafe);
      unsafe = NULL;

      if (n_anchors == 0) {
	rc = -2;
	goto stepb_fail;
      }

      isl = (SJIsland *)calloc(n_anchors, sizeof(SJIsland));
      isl_base = (uint32_t *)calloc(n_anchors, sizeof(uint32_t));
      step_map = (uint32_t *)malloc((cur_n + 1u) * sizeof(uint32_t));
      if (!isl || !isl_base || !step_map) {
	rc = -1;
	goto stepb_fail;
      }

      /* Collect deduplicated destinations at each crossed anchor. */
      for (pc = 1u; pc < cur_n; pc++) {
	BCOp op = bc_op(cur_bc[pc]);
	int32_t dst, delta;
	if ((op != BC_JMP && op != BC_UCLO) || cur_tgt[pc] < 0) continue;
	dst = cur_tgt[pc];
	delta = dst - (int32_t)(pc + 1u);
	if (delta >= -32768 && delta <= 32767) continue;
	if (dst > (int32_t)pc) {
	  uint32_t k, added = 0;
	  for (k = 0; k < n_anchors; k++) {
	    if ((int32_t)anchors[k] <= (int32_t)pc) continue;
	    if ((int32_t)anchors[k] >= dst) break;
	    if (!sj_island_intern(&isl[k], dst)) { rc = -1; goto stepb_fail; }
	    added = 1;
	  }
	  if (!added) { rc = -2; goto stepb_fail; }
	} else {
	  uint32_t k, added = 0;
	  for (k = n_anchors; k > 0; k--) {
	    uint32_t idx = k - 1u;
	    if ((int32_t)anchors[idx] >= (int32_t)pc) continue;
	    if ((int32_t)anchors[idx] <= dst) break;
	    if (!sj_island_intern(&isl[idx], dst)) { rc = -1; goto stepb_fail; }
	    added = 1;
	  }
	  if (!added) { rc = -2; goto stepb_fail; }
	}
      }

      /* Build step_map[0..cur_n] and island base PCs (64-bit checked against LJ_MAX_BCINS). */
      step_map[0] = 0;
      new_n64 = 1u;
      ai = 0;
      for (pc = 1u; pc < cur_n; pc++) {
	if (ai < n_anchors && pc == anchors[ai]) {
	  if (isl[ai].len > 0) {
	    /* [new_n] = skip BC_JMP, [new_n+1 .. new_n+len] = stepping stones. */
	    if (new_n64 + 1u + (uint64_t)isl[ai].len >= (uint64_t)LJ_MAX_BCINS) {
	      rc = -2;
	      goto stepb_fail;
	    }
	    isl_base[ai] = (uint32_t)(new_n64 + 1u);
	    new_n64 += 1u + (uint64_t)isl[ai].len;
	  }
	  ai++;
	}
	if (new_n64 >= (uint64_t)LJ_MAX_BCINS) { rc = -2; goto stepb_fail; }
	step_map[pc] = (uint32_t)(new_n64++);
      }
      if (new_n64 >= (uint64_t)LJ_MAX_BCINS) { rc = -2; goto stepb_fail; }
      new_n = (uint32_t)new_n64;
      step_map[cur_n] = new_n;

      next_bc = (BCIns *)malloc(new_n * sizeof(BCIns));
      next_lines = (BCLine *)malloc(new_n * sizeof(BCLine));
      next_tgt = (int32_t *)malloc(new_n * sizeof(int32_t));
      if (!next_bc || !next_lines || !next_tgt) { rc = -1; goto stepb_fail; }
      next_bc[0] = cur_bc[0];
      next_lines[0] = cur_lines[0];
      next_tgt[0] = -1;

      /* Emit skip-guarded islands + remapped original instructions. */
      ai = 0;
      for (pc = 1u; pc < cur_n; pc++) {
	uint32_t np;
	if (ai < n_anchors && pc == anchors[ai]) {
	  if (isl[ai].len > 0) {
	    uint32_t skip_pc = isl_base[ai] - 1u;
	    uint32_t s;
	    BCLine ln = cur_lines[pc];
	    next_bc[skip_pc] = BCINS_AJ(BC_JMP, framesize, 0);
	    next_lines[skip_pc] = ln;
	    next_tgt[skip_pc] = (int32_t)step_map[pc];
	    for (s = 0; s < isl[ai].len; s++) {
	      int32_t old_dst = isl[ai].dsts[s];
	      uint32_t slot_pc = isl_base[ai] + s;
	      uint32_t hop_pc;
	      if ((int32_t)anchors[ai] < old_dst) {
		if (ai + 1u < n_anchors && (int32_t)anchors[ai + 1u] < old_dst) {
		  uint32_t s2 = sj_island_find(&isl[ai + 1u], old_dst);
		  hop_pc = isl_base[ai + 1u] + s2;
		} else {
		  hop_pc = step_map[old_dst];
		}
	      } else {
		if (ai > 0 && (int32_t)anchors[ai - 1u] > old_dst) {
		  uint32_t s2 = sj_island_find(&isl[ai - 1u], old_dst);
		  hop_pc = isl_base[ai - 1u] + s2;
		} else {
		  hop_pc = step_map[old_dst];
		}
	      }
	      next_bc[slot_pc] = BCINS_AJ(BC_JMP, framesize, 0);
	      next_lines[slot_pc] = ln;
	      next_tgt[slot_pc] = (int32_t)hop_pc;
	    }
	  }
	  ai++;
	}
	np = step_map[pc];
	next_bc[np] = cur_bc[pc];
	next_lines[np] = cur_lines[pc];
	if (cur_tgt[pc] < 0) {
	  next_tgt[np] = -1;
	} else {
	  int32_t old_dst = cur_tgt[pc];
	  int32_t old_delta = old_dst - (int32_t)(pc + 1u);
	  BCOp op = bc_op(cur_bc[pc]);
	  if ((op == BC_JMP || op == BC_UCLO) &&
	      (old_delta < -32768 || old_delta > 32767)) {
	    uint32_t k_first = ~(uint32_t)0;
	    if (old_dst > (int32_t)pc) {
	      uint32_t k;
	      for (k = 0; k < n_anchors; k++) {
		if ((int32_t)anchors[k] > (int32_t)pc) { k_first = k; break; }
	      }
	    } else {
	      uint32_t k;
	      for (k = n_anchors; k > 0; k--) {
		if ((int32_t)anchors[k - 1u] < (int32_t)pc) { k_first = k - 1u; break; }
	      }
	    }
	    if (k_first == ~(uint32_t)0) { rc = -2; goto stepb_fail; }
	    next_tgt[np] = (int32_t)(isl_base[k_first] + sj_island_find(&isl[k_first], old_dst));
	  } else {
	    next_tgt[np] = (int32_t)step_map[old_dst];
	  }
	}
      }

      {
	uint32_t i;
	for (i = 0; i <= nbc; i++) cum_map[i] = step_map[cum_map[i]];
      }
      for (ai = 0; ai < n_anchors; ai++) {
	free(isl[ai].dsts);
	free(isl[ai].ht);
      }
      free(isl); free(isl_base); free(step_map); free(anchors);
      free(cur_bc); free(cur_lines); free(cur_tgt);
      cur_bc = next_bc; cur_lines = next_lines; cur_tgt = next_tgt; cur_n = new_n;
      continue;

    stepb_fail:
      if (isl) {
	for (ai = 0; ai < n_anchors; ai++) {
	  free(isl[ai].dsts);
	  free(isl[ai].ht);
	}
	free(isl);
      }
      free(isl_base); free(step_map); free(unsafe); free(anchors);
      free(next_bc); free(next_lines); free(next_tgt);
      goto fail;
    }
  }

  /* Verify convergence and write final 16-bit biased jump displacements. */
  {
    uint32_t pc;
    for (pc = 1u; pc < cur_n; pc++) {
      BCOp op = bc_op(cur_bc[pc]);
      if (bcmode_d(op) != BCMjump) continue;
      if (op == BC_LOOP && cur_tgt[pc] < 0) {
	setbc_j(&cur_bc[pc], 0);
      } else {
	int32_t delta = cur_tgt[pc] - (int32_t)(pc + 1u);
	if (delta < -32768 || delta > 32767) {
	  rc = -2;
	  goto fail;
	}
	setbc_j(&cur_bc[pc], delta);
      }
    }
  }

  free(cur_tgt);
  *bc_out = cur_bc;
  *lines_out = cur_lines;
  *nbc_out = cur_n;
  if (orig_to_new_out) *orig_to_new_out = cum_map;
  else free(cum_map);
  return 0;

fail:
  free(cur_bc);
  free(cur_lines);
  free(cur_tgt);
  free(cum_map);
  return rc;
}

/* Relax wide jumps (> +-32767) for a finished FuncState (cold path: only
** invoked when at least one jump actually overflowed BCMAX_D). */
static LJ_NOINLINE void fs_relax_wide_jmps(LexState *ls, FuncState *fs)
{
  SJWideJmpList *wj = fs->sj_wide_jmps;
  uint32_t old_nbc = fs->pc;
  BCIns *bc_in = NULL, *bc_out = NULL;
  BCLine *lines_in = NULL, *lines_out = NULL;
  int32_t *tgt_in = NULL;
  uint32_t *orig_to_new = NULL;
  uint32_t new_nbc = 0, pc;
  int rc;

  if (!wj) return;
  if (wj->count == 0) {
    sj_wide_jmp_unlink(ls, wj);
    sj_wide_jmp_free_one(wj);
    fs->sj_wide_jmps = NULL;
    return;
  }

  bc_in = (BCIns *)malloc(old_nbc * sizeof(BCIns));
  lines_in = (BCLine *)malloc(old_nbc * sizeof(BCLine));
  tgt_in = (int32_t *)malloc(old_nbc * sizeof(int32_t));
  if (!bc_in || !lines_in || !tgt_in) {
    free(bc_in); free(lines_in); free(tgt_in);
    lj_err_mem(fs->L);
  }
  for (pc = 0; pc < old_nbc; pc++) {
    bc_in[pc] = fs->bcbase[pc].ins;
    lines_in[pc] = fs->bcbase[pc].line;
    tgt_in[pc] = -1;
  }
  for (pc = 1u; pc < old_nbc; pc++) {
    BCOp op = bc_op(bc_in[pc]);
    if (bcmode_d(op) == BCMjump) {
      BCPos wdest;
      if (sj_wide_jmp_get(fs, pc, &wdest)) {
	tgt_in[pc] = (int32_t)wdest;
      } else {
	int32_t j = (int32_t)bc_j(bc_in[pc]);
	if (op == BC_LOOP && (j == -1 || j == 0))
	  tgt_in[pc] = -1;
	else
	  tgt_in[pc] = (int32_t)(pc + 1u) + j;
      }
    }
  }

  rc = sj_relax_wide_jmps(bc_in, lines_in, tgt_in, old_nbc, fs->framesize,
			  &bc_out, &lines_out, &new_nbc, &orig_to_new);
  free(bc_in); free(lines_in); free(tgt_in);
  if (rc == -1) lj_err_mem(fs->L);
  if (rc != 0) err_syntax(ls, LJ_ERR_XJUMP);

  /* Park output buffers on wj before growing ls->bcstack so LUA_ERRMEM
  ** unwind frees them cleanly via sj_parse_cleanup_wide_jmps(). */
  wj->tmp_bc = bc_out;
  wj->tmp_lines = lines_out;
  wj->tmp_map = orig_to_new;
  while (new_nbc > fs->bclim) {
    ptrdiff_t base = fs->bcbase - ls->bcstack;
    checklimit(fs, ls->sizebcstack, LJ_MAX_BCINS, "bytecode instructions");
    lj_mem_growvec(fs->L, ls->bcstack, ls->sizebcstack, LJ_MAX_BCINS, BCInsLine);
    fs->bclim = (BCPos)(ls->sizebcstack - base);
    fs->bcbase = ls->bcstack + base;
  }
  for (pc = 0; pc < new_nbc; pc++) {
    fs->bcbase[pc].ins = bc_out[pc];
    fs->bcbase[pc].line = lines_out[pc];
  }
  fs->pc = new_nbc;

  /* Remap local variable extents (startpc/endpc/last_write_pc) monotonically. */
  {
    VarInfo *v, *ve;
    for (v = ls->vstack + fs->vbase, ve = ls->vstack + ls->vtop; v < ve; v++) {
      if (!gola_isgotolabel(v)) {
	if (v->startpc <= old_nbc) v->startpc = orig_to_new[v->startpc];
	if (v->endpc <= old_nbc) v->endpc = orig_to_new[v->endpc];
	if (v->last_write_pc <= old_nbc) v->last_write_pc = orig_to_new[v->last_write_pc];
      }
    }
  }

  sj_wide_jmp_unlink(ls, wj);
  sj_wide_jmp_free_one(wj);
  fs->sj_wide_jmps = NULL;
}
#endif

/* Finish a FuncState and return the new prototype. */
static GCproto *fs_finish(LexState *ls)
{
  lua_State *L = ls->L;
  FuncState *fs = ls->fs;
  BCLine numline = fs->maxline - fs->minline;
  size_t sizept, ofsk, ofsuv, ofsli, ofsdbg, ofsvar;
  GCproto *pt;

  /* Apply final fixups. */
  fs_fixup_ret(fs);
#ifdef STARVEJIT
  if (LJ_UNLIKELY(fs->sj_wide_jmps != NULL))
    fs_relax_wide_jmps(ls, fs);
#endif

  /* Calculate total size of prototype including all colocated arrays. */
  sizept = sizeof(GCproto) + fs->pc*sizeof(BCIns) + fs->nkgc*sizeof(GCRef);
  sizept = (sizept + sizeof(TValue)-1) & ~(sizeof(TValue)-1);
  ofsk = sizept; sizept += fs->nkn*sizeof(TValue);
  ofsuv = sizept; sizept += ((fs->nuv+1)&~1)*2;
  ofsli = sizept; sizept += fs_prep_line(fs, numline);
  ofsdbg = sizept; sizept += fs_prep_var(ls, fs, &ofsvar);

  /* Allocate prototype and initialize its fields. */
  pt = (GCproto *)lj_mem_newgco_t(L, (MSize)sizept, SJ_PROF_ALLOC_PROTO);
  pt->gct = ~LJ_TPROTO;
  pt->sizept = (MSize)sizept;
  pt->trace = 0;
  pt->flags = (uint8_t)(fs->flags & ~(PROTO_HAS_RETURN|PROTO_FIXUP_RETURN));
#ifdef STARVEJIT
  pt->sj_flags = fs->sj_flags;
#endif
  pt->numparams = fs->numparams;
  pt->framesize = fs->framesize;
  setgcref(pt->chunkname, obj2gco(ls->chunkname));

  /* Close potentially uninitialized gap between bc and kgc. */
  *(uint32_t *)((char *)pt + ofsk - sizeof(GCRef)*(fs->nkgc+1)) = 0;
  fs_fixup_bc(fs, pt, (BCIns *)((char *)pt + sizeof(GCproto)), fs->pc);
  fs_fixup_k(fs, pt, (void *)((char *)pt + ofsk));
  fs_fixup_uv1(fs, pt, (uint16_t *)((char *)pt + ofsuv));
  fs_fixup_line(fs, pt, (void *)((char *)pt + ofsli), numline);
  fs_fixup_var(ls, pt, (uint8_t *)((char *)pt + ofsdbg), ofsvar);

  lj_vmevent_send(G(L), BC,
    setprotoV(V, V->top++, pt);
  );

  L->top--;  /* Pop table of constants. */
  ls->vtop = fs->vbase;  /* Reset variable stack. */
  ls->fs = fs->prev;
  lj_assertL(ls->fs != NULL || ls->tok == TK_eof, "bad parser state");
#ifdef SJ_VERIFIER
  sj_bc_verify_proto(pt, "lj_parse");
#endif
  return pt;
}

/* Initialize a new FuncState. */
static void fs_init(LexState *ls, FuncState *fs)
{
  lua_State *L = ls->L;
  fs->prev = ls->fs; ls->fs = fs;  /* Append to list. */
  fs->ls = ls;
  fs->vbase = ls->vtop;
  fs->L = L;
  fs->pc = 0;
  fs->lasttarget = 0;
  fs->jpc = NO_JMP;
  fs->minline = fs->maxline = ls->linenumber;
  fs->freereg = 0;
  fs->nkgc = 0;
  fs->nkn = 0;
#ifdef STARVEJIT
  fs->nkext = 0;
  fs->nkpinned = 0;
  fs->capkpinned = 0;
  fs->kpinned = NULL;
  fs->sj_wide_jmps = NULL;
#endif
  fs->nactvar = 0;
  fs->nuv = 0;
  fs->bl = NULL;
  fs->flags = 0;
#ifdef STARVEJIT
  fs->sj_flags = 0;
#endif
  fs->framesize = 1;  /* Minimum frame size. */
  fs->kt = lj_tab_new(L, 0, 0);
#if defined(STARVEJIT) && LJ_GC64
  fs->kt->sj_fb_slot |= (uint16_t)SJ_TAB_IS_TPL;
#endif
  /* Anchor table of constants in stack to avoid being collected. */
  settabV(L, L->top, fs->kt);
  incr_top(L);
}

/* -- Expressions --------------------------------------------------------- */

/* Forward declaration. */
static void expr(LexState *ls, ExpDesc *v, int nocolon);

/* Return string expression. */
static void expr_str(LexState *ls, ExpDesc *e)
{
  expr_init(e, VKSTR, 0);
  e->u.sval = lex_str(ls);
}

/* Return index expression. */
static void expr_index(FuncState *fs, ExpDesc *t, ExpDesc *e)
{
  /* Already called: expr_toval(fs, e). */
  t->k = VINDEXED;
  if (expr_isnumk(e)) {
#if LJ_DUALNUM
    if (tvisint(expr_numtv(e))) {
      int32_t k = intV(expr_numtv(e));
      if (checku8(k)) {
	t->u.s.aux = BCMAX_C+1+(uint32_t)k;  /* 256..511: const byte key */
	return;
      }
    }
#else
    int64_t i64;
    int32_t k;
    if (lj_num2int_cond(expr_numberV(e), i64, k, checku8((int32_t)i64))) {
      t->u.s.aux = BCMAX_C+1+(uint32_t)k;  /* 256..511: const byte key */
      return;
    }
#endif
  } else if (expr_isstrk(e)) {
#ifdef STARVEJIT
    uint32_t idx = const_str_ext(fs, e);
#else
    BCReg idx = const_str(fs, e);
#endif
    if (idx <= BCMAX_C) {
      t->u.s.aux = ~idx;  /* -256..-1: const string key */
      return;
    }
  }
  t->u.s.aux = expr_toanyreg(fs, e);  /* 0..255: register */
}

/* Parse index expression with named field. */
static void expr_field(LexState *ls, ExpDesc *v)
{
  FuncState *fs = ls->fs;
  ExpDesc key;
  expr_toanyreg(fs, v);
  expr_str(ls, &key);
  expr_index(fs, v, &key);
}

/* Parse index expression with brackets. */
static void expr_bracket(LexState *ls, ExpDesc *v)
{
  lj_lex_next(ls);  /* Skip '['. */
  expr(ls, v, 0);
  expr_toval(ls->fs, v);
  lex_check(ls, ']');
}

#ifndef STARVEJIT
/* Get value of constant expression. */
static void expr_kvalue(FuncState *fs, TValue *v, ExpDesc *e)
{
  UNUSED(fs);
  if (e->k <= VKTRUE) {
    setpriV(v, ~(uint32_t)e->k);
  } else if (e->k == VKSTR) {
    setgcVraw(v, obj2gco(e->u.sval), LJ_TSTR);
  } else {
    lj_assertFS(tvisnumber(expr_numtv(e)), "bad number constant");
    *v = *expr_numtv(e);
  }
}
#endif

/* Parse table constructor expression. */
static void expr_table(LexState *ls, ExpDesc *e)
{
  FuncState *fs = ls->fs;
  BCLine line = ls->linenumber;
  GCtab *t = NULL;
  int vcall = 0, needarr = 0;
  uint32_t narr = 1;  /* First array index. */
  uint32_t nhash = 0;  /* Number of hash entries. */
  BCReg freg = fs->freereg;
#ifdef STARVEJIT
  BCReg orig_treg = freg;
  BCReg treg = freg;
  int has_ireg = 0;
  int last_use_ireg = 0;
#endif
  BCPos pc = bcemit_AD(fs, BC_TNEW, freg, 0);
  expr_init(e, VNONRELOC, freg);
  bcreg_reserve(fs, 1);
  freg++;
  lex_check(ls, '{');
  while (ls->tok != '}') {
    ExpDesc key, val;
#ifdef STARVEJIT
    int use_ireg = 0;
    last_use_ireg = 0;
#endif
    vcall = 0;
    if (ls->tok == '[') {
      expr_bracket(ls, &key);  /* Already calls expr_toval. */
      if (!expr_isk(&key)) expr_index(fs, e, &key);
#ifdef STARVEJIT
      nhash++;
#else
      if (expr_isnumk(&key) && expr_numiszero(&key)) needarr = 1; else nhash++;
#endif
      lex_check(ls, '=');
    } else if (lex_isname(ls->tok) && lj_lex_lookahead(ls) == '=') {
      expr_str(ls, &key);
      lex_check(ls, '=');
      nhash++;
    } else {
#ifdef STARVEJIT
      /* For giant table constructors (e.g., 20MB+ DST Cave map_fn saves with
      ** 1M+ array elements), synthesize sequential indices >= 32768 via a
      ** running register counter (orig_treg = 1, orig_treg+1 = narr,
      ** orig_treg+2 = table) so 0 constant-pool entries are consumed.
      */
      if (narr >= 32768u) {
	if (!has_ireg && fs->freereg + 3 < LJ_MAX_SLOTS) {
	  bcreg_reserve(fs, 2);
	  treg = orig_treg + 2;
	  freg = orig_treg + 3;
	  bcemit_AD(fs, BC_MOV, treg, orig_treg);
	  bcemit_AD(fs, BC_KSHORT, orig_treg, 1);
	  bcemit_AD(fs, BC_KSHORT, orig_treg + 1, 32767);
	  bcemit_ABC(fs, BC_ADDVV, orig_treg + 1, orig_treg + 1, orig_treg);
	  e->u.s.info = treg;
	  has_ireg = 1;
	  use_ireg = 1;
	} else if (has_ireg) {
	  bcemit_ABC(fs, BC_ADDVV, orig_treg + 1, orig_treg + 1, orig_treg);
	  use_ireg = 1;
	}
      }
      if (!use_ireg)
#endif
      {
	expr_init(&key, VKNUM, 0);
	setintV(&key.u.nval, (int)narr);
      }
      narr++;
      needarr = vcall = 1;
#ifdef STARVEJIT
      last_use_ireg = use_ireg;
#endif
    }
    expr(ls, &val, 0);
#ifndef STARVEJIT
    if (expr_isk(&key) && key.k != VKNIL &&
	(key.k == VKSTR || expr_isk_nojump(&val))) {
      TValue k, *v;
      if (!t) {  /* Create template table on demand. */
	BCReg kidx;
	t = lj_tab_new(fs->L, needarr ? narr : 0, hsize2hbits(nhash));
	kidx = const_gc(fs, obj2gco(t), LJ_TTAB);
	fs->bcbase[pc].ins = BCINS_AD(BC_TDUP, freg-1, kidx);
      }
      vcall = 0;
      expr_kvalue(fs, &k, &key);
      v = lj_tab_set(fs->L, t, &k);
      lj_gc_anybarriert(fs->L, t);
      if (expr_isk_nojump(&val)) {  /* Add const key/value to template table. */
	expr_kvalue(fs, v, &val);
	/* Mark nil value with table value itself to preserve the key. */
	if (key.k == VKSTR && tvisnil(v)) settabV(fs->L, v, t);
      } else {  /* Preserve the key for the following non-const store.  */
	settabV(fs->L, v, t);
	goto nonconst;
      }
    } else
#endif
    {
#ifndef STARVEJIT
    nonconst:
#endif
      if (val.k != VCALL) {
	expr_toanyreg(fs, &val);
	vcall = 0;
      }
#ifdef STARVEJIT
      if (use_ireg) {
	e->k = VINDEXED;
	e->u.s.info = treg;
	e->u.s.aux = orig_treg + 1;
      } else
#endif
      if (expr_isk(&key)) expr_index(fs, e, &key);
      bcemit_store(fs, e, &val);
    }
    fs->freereg = freg;
    if (!lex_opt(ls, ',') && !lex_opt(ls, ';')) break;
  }
  lex_match(ls, '}', '{', line);
  if (vcall) {
    BCInsLine *ilp = &fs->bcbase[fs->pc-1];
    ExpDesc en;
    lj_assertFS(bc_a(ilp->ins) == freg &&
		bc_op(ilp->ins) == (narr > 256 ? BC_TSETV : BC_TSETB),
		"bad CALL code generation");
    expr_init(&en, VKNUM, 0);
    en.u.nval.u32.lo = narr-1;
    en.u.nval.u32.hi = 0x43300000;  /* Biased integer to avoid denormals. */
#ifdef STARVEJIT
    if (narr > 256 && !last_use_ireg) { fs->pc--; ilp--; }
#else
    if (narr > 256) { fs->pc--; ilp--; }
#endif
    ilp->ins = BCINS_AD(BC_TSETM, freg, const_num(fs, &en));
    setbc_b(&ilp[-1].ins, 0);
  }
#ifdef STARVEJIT
  if (has_ireg) {
    bcemit_AD(fs, BC_MOV, orig_treg, treg);
    fs->freereg = orig_treg + 1;
    e->u.s.info = orig_treg;
    e->k = VNONRELOC;
  } else
#endif
  if (pc == fs->pc-1) {  /* Make expr relocable if possible. */
    e->u.s.info = pc;
    fs->freereg--;
    e->k = VRELOCABLE;
  } else {
    e->k = VNONRELOC;  /* May have been changed by expr_index. */
  }
  if (!t) {  /* Construct TNEW RD: hhhhhaaaaaaaaaaa. */
    BCIns *ip = &fs->bcbase[pc].ins;
#ifdef STARVEJIT
    /* Match PUC-Rio Lua 5.1 luaO_fb2int(luaO_int2fb(x)) table constructor sizing.
    ** Do not count a trailing multret expression (vcall) in NEWTABLE's na.
    */
    uint32_t na = needarr ? (narr - 1 - (uint32_t)vcall) : 0;
    uint32_t nh = nhash;
    if (na >= 8) {
      uint32_t e_na = 0, x = na;
      while (x >= 16) { x = (x + 1) >> 1; e_na++; }
      na = (x < 8) ? x : (((x & 7) + 8) << e_na);
    }
    if (nh >= 8) {
      uint32_t e_nh = 0, x = nh;
      while (x >= 16) { x = (x + 1) >> 1; e_nh++; }
      nh = (x < 8) ? x : (((x & 7) + 8) << e_nh);
    }
    narr = na ? (na + 1) : 0;
    if (narr > 0x7ff) narr = 0x7ff;
    setbc_d(ip, narr|(hsize2hbits(nh)<<11));
#else
    if (!needarr) narr = 0;
    else if (narr < 3) narr = 3;
    else if (narr > 0x7ff) narr = 0x7ff;
    setbc_d(ip, narr|(hsize2hbits(nhash)<<11));
#endif
  } else {
    if (needarr && t->asize < narr)
      lj_tab_reasize(fs->L, t, narr-1);
    lj_gc_check(fs->L);
  }
}

/* Parse function parameters. */
static BCReg parse_params(LexState *ls, int needself,
			  LexToken before, LexToken after)
{
  FuncState *fs = ls->fs;
  BCReg nparams = 0;
  lex_check(ls, before);
  if (needself)
    var_new_lit(ls, nparams++, "self");
  if (ls->tok != after) {
    do {
      if (lex_isname(ls->tok)) {
	var_new(ls, nparams++, lex_str(ls));
      } else if (ls->tok == TK_dots) {
	lj_lex_next(ls);
	fs->flags |= PROTO_VARARG;
#ifdef STARVEJIT
	fs->sj_flags |= (SJ_PROTO_HASARG | SJ_PROTO_NEEDSARG);
#endif
	break;
      } else {
	err_syntax(ls, LJ_ERR_XPARAM);
      }
    } while (lex_opt(ls, ','));
  }
  var_add(ls, nparams);
  lj_assertFS(fs->nactvar == nparams, "bad regalloc");
  bcreg_reserve(fs, nparams);
  lex_check(ls, after);
  return nparams;
}

/* Forward declarations. */
static void parse_chunk(LexState *ls);
static void parse_return(LexState *ls, int eflags);

/* Begin a new function prototype. */
static void proto_begin(FuncState *fs, BCLine line, BCReg nparams)
{
  FuncState *pfs = fs->prev;
  fs->maxline = fs->minline = line;
  fs->numparams = (uint8_t)nparams;
  fs->bcbase = pfs->bcbase + pfs->pc;
  fs->bclim = pfs->bclim - pfs->pc;
  bcemit_AD(fs, BC_FUNCF, 0, 0);  /* Placeholder. */
#ifdef STARVEJIT
  if ((fs->sj_flags & SJ_PROTO_HASARG)) {
    var_new_lit(fs->ls, 0, "arg");
    var_add(fs->ls, 1);
    bcreg_reserve(fs, 1);
  }
#endif
}

/* Finish a function prototype. */
static void proto_finish(LexState *ls, ExpDesc *e, ptrdiff_t oldbase)
{
  MSize flags = (ls->fs->flags & (PROTO_FFI|PROTO_BITOP));
  GCproto *pt;
  FuncState *pfs;
  ls->lastline = ls->linenumber;
  bcemit_update_line(ls->fs, ls->lastline);
  pt = fs_finish(ls);
  pfs = ls->fs;
  pfs->bcbase = ls->bcstack + oldbase;  /* May have been reallocated. */
  pfs->bclim = (BCPos)(ls->sizebcstack - oldbase);
  /* Store new prototype in the constant array of the parent. */
  expr_init(e, VRELOCABLE,
	    bcemit_AD(pfs, BC_FNEW, 0, const_gc(pfs, obj2gco(pt), LJ_TPROTO)));
  pfs->flags |= (uint8_t)flags;  /* Inherited flags. */
  if (!(pfs->flags & PROTO_CHILD)) {
    if (pfs->flags & PROTO_HAS_RETURN)
      pfs->flags |= PROTO_FIXUP_RETURN;
    pfs->flags |= PROTO_CHILD;
  }
}

/* Parse body of a function. */
static void parse_body(LexState *ls, ExpDesc *e, int needself, BCLine line)
{
  ptrdiff_t oldbase = ls->fs->bcbase - ls->bcstack;
  FuncState fs;
  FuncScope bl;
  fs_init(ls, &fs);
  fs.maxline = fs.minline = line;
  fscope_begin(&fs, &bl, 0);
  proto_begin(&fs, line, parse_params(ls, needself, '(', ')'));
  parse_chunk(ls);
  if (ls->tok != TK_end) lex_match(ls, TK_end, TK_function, line);
  proto_finish(ls, e, oldbase);
  lj_lex_next(ls);
}

/* Parse short function. */
static void parse_shortfunc(LexState *ls, ExpDesc *e, GCstr *name,
			    int eflags, BCLine line)
{
  ptrdiff_t oldbase = ls->fs->bcbase - ls->bcstack;
  FuncState fs;
  FuncScope bl;
  BCReg nparams = 0;
  fs_init(ls, &fs);
  fs.maxline = fs.minline = line;
  fscope_begin(&fs, &bl, 0);
  if (name != NULL) {
    setboolV(lj_tab_setstr(ls->L, fs.kt, name), 1);  /* Anchor in new proto. */
    var_new(ls, nparams++, name);
    var_add(ls, nparams);
    bcreg_reserve(&fs, 1);
  } else if (!lex_opt(ls, TK_or_)) {
    nparams = parse_params(ls, 0, '|', '|');
  }
  lex_check(ls, TK_arrow);
  proto_begin(&fs, line, nparams);
  if (lex_opt(ls, TK_do)) {
    parse_chunk(ls);
    if (!lex_opt(ls, TK_end)) lex_match(ls, TK_end, TK_do, line);
  } else {
    parse_return(ls, (eflags | EXPR_F_RET1));
  }
  proto_finish(ls, e, oldbase);
}

/* Parse expression list. Last expression is left open. */
static BCReg expr_list(LexState *ls, ExpDesc *v)
{
  BCReg n = 1;
  expr(ls, v, 0);
  while (lex_opt(ls, ',')) {
    expr_tonextreg(ls->fs, v);
    expr(ls, v, 0);
    n++;
  }
  return n;
}

/* Parse function argument list. */
static void parse_args(LexState *ls, ExpDesc *e)
{
  FuncState *fs = ls->fs;
  ExpDesc args;
  BCIns ins;
  BCReg base;
  BCLine line = ls->linenumber;
  if (ls->tok == '(') {
#if !LJ_52
    if (line != ls->lastline)
      err_syntax(ls, LJ_ERR_XAMBIG);
#endif
    lj_lex_next(ls);
    if (ls->tok == ')') {  /* f(). */
      args.k = VVOID;
    } else {
      expr_list(ls, &args);
      if (args.k == VCALL)  /* f(a, b, g()) or f(a, b, ...). */
	setbc_b(bcptr(fs, &args), 0);  /* Pass on multiple results. */
    }
    lex_match(ls, ')', '(', line);
  } else if (ls->tok == '{') {
    expr_table(ls, &args);
  } else if (ls->tok == TK_string) {
    expr_init(&args, VKSTR, 0);
    args.u.sval = strV(&ls->tokval);
    lj_lex_next(ls);
  } else {
    err_syntax(ls, LJ_ERR_XFUNARG);
    return;  /* Silence compiler. */
  }
  lj_assertFS(e->k == VNONRELOC, "bad expr type %d", e->k);
  base = e->u.s.info;  /* Base register for call. */
  if (args.k == VCALL) {
    ins = BCINS_ABC(BC_CALLM, base, 2, args.u.s.aux - base - 1 - ls->fr2);
  } else {
    if (args.k != VVOID)
      expr_tonextreg(fs, &args);
    ins = BCINS_ABC(BC_CALL, base, 2, fs->freereg - base - ls->fr2);
  }
  expr_init(e, VCALL, bcemit_INS(fs, ins));
  e->u.s.aux = base;
  fs->bcbase[fs->pc - 1].line = line;
  bcemit_update_line(fs, line);
  fs->freereg = base+1;  /* Leave one result by default. */
}

/* Parse primary expression with safe navigation. */
static BCPos expr_primary_nav(LexState *ls, ExpDesc *v, int eflags)
{
  FuncState *fs = ls->fs;
  BCPos xpc = NO_JMP;
  /* Parse prefix expression. */
  if (ls->tok == '(') {
    BCLine line = ls->linenumber;
    lj_lex_next(ls);
    expr(ls, v, 0);  /* Don't propagate eflags. */
    lex_match(ls, ')', '(', line);
    expr_discharge(ls->fs, v);
  } else if (lex_isname(ls->tok)) {
    BCLine line = ls->linenumber;
    GCstr *name = lex_str(ls);
    if (!(eflags & EXPR_F_NORES) && ls->tok == TK_arrow) {
      parse_shortfunc(ls, v, name, eflags, line);
      return xpc;
    }
    var_lookup(ls, v, name);
  } else {
  err:
    err_syntax(ls, LJ_ERR_XSYMBOL);
  }
  for (;;) {  /* Parse multiple expression suffixes. */
    int nav = 0;
    if (!(eflags & EXPR_F_NONAV) && lex_opt(ls, TK_nav)) {
      nav = 1;
      expr_toanyreg(fs, v);
      bcemit_INS(fs, BCINS_AD(BC_ISEQP, v->u.s.info, VKNIL));
      jmp_append(fs, &xpc, bcemit_jmp(fs));
    }
    if (ls->tok == '[') {
      ExpDesc key;
      expr_toanyreg(fs, v);
      expr_bracket(ls, &key);
      expr_index(fs, v, &key);
    } else if (ls->tok == ':') {
      ExpDesc key;
      if ((eflags & EXPR_F_NOCOLON)) {
	if (nav) goto err;
	break;
      }
      lj_lex_next(ls);  /* Skip ':'. */
      expr_str(ls, &key);
      bcemit_method(fs, v, &key);
      nav = 0;
      if (!(eflags & EXPR_F_NONAV) && lex_opt(ls, TK_nav)) {
	nav = 1;
	bcemit_INS(fs, BCINS_AD(BC_ISEQP, v->u.s.info, VKNIL));
	jmp_append(fs, &xpc, bcemit_jmp(fs));
      }
      goto call;
    } else if (ls->tok == '(' || ls->tok == TK_string || ls->tok == '{') {
      expr_tonextreg(fs, v);
      if (ls->fr2) bcreg_reserve(fs, 1);
    call:
      parse_args(ls, v);
      /* Keep nav VCALL if no suffix follows. */
      if (nav && !(eflags & EXPR_F_NORES) &&
	  !(ls->tok == TK_nav || ls->tok == '[' || ls->tok == ':' ||
	    ls->tok == '(' || ls->tok == TK_string || ls->tok == '{' ||
	    ls->tok == '.')) break;
    } else if (nav || lex_opt(ls, '.')) {
      expr_field(ls, v);
    } else {
      break;
    }
    if (nav && !(eflags & EXPR_F_NORES)) {
      expr_tonextreg(fs, v);
    }
  }
  return xpc;
}

/* Parse primary expression. */
static void expr_primary(LexState *ls, ExpDesc *v, int eflags)
{
  BCPos xpc = expr_primary_nav(ls, v, eflags);
  if (xpc != NO_JMP) {
    FuncState *fs = ls->fs;
    BCPos around;
    if (v->k == VINDEXED) expr_tonextreg(fs, v);
    around = bcemit_jmp(fs);
    jmp_tohere(fs, xpc);
    if (v->k == VCALL) {  /* Change to VCALLNAV. Still points to CALL/CALLM. */
      v->k = VCALLNAV;
      bcemit_AD(fs, BC_KPRI, v->u.s.aux, VKNIL);
    } else {
      bcemit_AD(fs, BC_KPRI, v->u.s.info, VKNIL);
    }
    jmp_tohere(fs, around);
  }
}

/* Parse simple expression. */
static void expr_simple(LexState *ls, ExpDesc *v, int eflags)
{
  switch (ls->tok) {
  case TK_number:
    expr_init(v, (LJ_HASFFI && tviscdata(&ls->tokval)) ? VKCDATA : VKNUM, 0);
    copyTV(ls->L, &v->u.nval, &ls->tokval);
    break;
  case TK_string:
    expr_init(v, VKSTR, 0);
    v->u.sval = strV(&ls->tokval);
    break;
  case TK_nil:
    expr_init(v, VKNIL, 0);
    break;
  case TK_true:
    expr_init(v, VKTRUE, 0);
    break;
  case TK_false:
    expr_init(v, VKFALSE, 0);
    break;
  case TK_dots: {  /* Vararg. */
    FuncState *fs = ls->fs;
    BCReg base;
    checkcond(ls, fs->flags & PROTO_VARARG, LJ_ERR_XDOTS);
#ifdef STARVEJIT
    fs->sj_flags &= ~SJ_PROTO_NEEDSARG;
#endif
    bcreg_reserve(fs, 1);
    base = fs->freereg-1;
    expr_init(v, VCALL, bcemit_ABC(fs, BC_VARG, base, 2, fs->numparams));
    v->u.s.aux = base;
    break;
  }
  case '{':  /* Table constructor. */
    expr_table(ls, v);
    return;
  case TK_function:
    lj_lex_next(ls);
    parse_body(ls, v, 0, ls->linenumber);
    return;
  case '|': case TK_or_:
    parse_shortfunc(ls, v, NULL, eflags, ls->linenumber);
    return;
  default:
    expr_primary(ls, v, eflags);
    return;
  }
  lj_lex_next(ls);
}

/* Manage syntactic levels to avoid blowing up the stack. */
static void synlevel_begin(LexState *ls)
{
  if (++ls->level >= LJ_MAX_XLEVEL)
    lj_lex_error(ls, 0, LJ_ERR_XLEVELS);
}

#define synlevel_end(ls)	((ls)->level--)

/* Convert token to binary operator. */
static BinOpr token2binop(LexToken tok)
{
  switch (tok) {
  case '+':	return OPR_ADD;
  case '-':	return OPR_SUB;
  case '*':	return OPR_MUL;
  case '/':	return OPR_DIV;
  case '%':	return OPR_MOD;
  case '^':	return OPR_POW;
  case '&':	return OPR_BAND;
  case '|':	return OPR_BOR;
  case '~':	return OPR_BXOR;
  case TK_shl:	return OPR_BSHL;
  case TK_shr:	return OPR_BSHR;
  case TK_sar:	return OPR_BSAR;
  case TK_concat: return OPR_CONCAT;
  case TK_ne:	case TK_ne_: return OPR_NE;
  case TK_eq:	return OPR_EQ;
  case '<':	return OPR_LT;
  case TK_le:	return OPR_LE;
  case '>':	return OPR_GT;
  case TK_ge:	return OPR_GE;
  case TK_and:	case TK_and_: return OPR_AND;
  case TK_or:	case TK_or_: return OPR_OR;
  case TK_coal:	return OPR_COAL;
  default:	return OPR_NOBINOPR;
  }
}

/* Priorities for each binary operator. ORDER OPR. */
static const struct {
  uint8_t left;		/* Left priority. */
  uint8_t right;	/* Right priority. */
} priority[] = {
  {10,10}, {10,10}, {11,11}, {11,11}, {11,11},	/* ADD SUB MUL DIV MOD */
  {14,13},				/* POW (right associative) */
  {6,6}, {4,4}, {5,5},			/* BAND BOR BXOR */
  {7,7}, {7,7}, {7,7},			/* BSHL BSHR BSAR */
  {9,8},				/* CONCAT (right associative) */
  {3,3}, {3,3},				/* EQ NE */
  {3,3}, {3,3}, {3,3}, {3,3},		/* LT GE GT LE */
  {2,2}, {1,1}, {1,1}			/* AND OR COAL */
};

#define UNARY_PRIORITY		12  /* Priority for unary operators. */

/* Forward declaration. */
static BinOpr expr_binop(LexState *ls, ExpDesc *v, uint32_t limit, int eflags);

/* Parse unary expression. */
static void expr_unop(LexState *ls, ExpDesc *v, int eflags)
{
  BCOp op;
  if (ls->tok == TK_not || ls->tok == '!') {
    op = BC_NOT;
  } else if (ls->tok == '-') {
    op = BC_UNM;
  } else if (ls->tok == '#') {
    op = BC_LEN;
  } else if (ls->tok == '~') {
    op = BC_BNOT;
  } else {
    expr_simple(ls, v, eflags);
    return;
  }
  lj_lex_next(ls);
  expr_binop(ls, v, UNARY_PRIORITY, eflags);
  bcemit_unop(ls->fs, op, v);
}

/* Parse binary expressions with priority higher than the limit. */
static BinOpr expr_binop(LexState *ls, ExpDesc *v, uint32_t limit, int eflags)
{
  BinOpr opr;
  synlevel_begin(ls);
  expr_unop(ls, v, eflags);
  opr = token2binop(ls->tok);
  while (opr != OPR_NOBINOPR && priority[opr].left > limit) {
    ExpDesc v2;
    BinOpr nextop;
    lj_lex_next(ls);
    bcemit_binop_left(ls->fs, opr, v);
    /* Parse binary expression with higher priority. */
    nextop = expr_binop(ls, &v2, priority[opr].right, eflags);
    bcemit_binop(ls->fs, opr, v, &v2);
    opr = nextop;
  }
  synlevel_end(ls);
  return opr;  /* Return unconsumed binary operator (if any). */
}

/* Parse expression. */
static void expr(LexState *ls, ExpDesc *v, int eflags)
{
  expr_binop(ls, v, 0, eflags);  /* Priority 0: parse whole expression. */
  if (lex_opt(ls, '?')) {  /* Ternary ?: conditional operator. Right-assoc. */
    FuncState *fs = ls->fs;
    BCPos escapelist = NO_JMP, cond;
    BCReg reg;
    synlevel_begin(ls);
    bcemit_branch_t(fs, v);
    cond = v->f;
    expr(ls, v, EXPR_F_NOCOLON);  /* Prevent method parsing. Use parentheses. */
    expr_tonextreg(fs, v);
    reg = v->u.s.info;
    jmp_append(fs, &escapelist, bcemit_jmp(fs));
    jmp_tohere(fs, cond);
    lex_check(ls, ':');
    bcreg_free(fs, reg);
    expr(ls, v, 0);
    expr_tonextreg(fs, v);
    jmp_tohere(fs, escapelist);
    synlevel_end(ls);
  }
}

/* Assign expression to the next register. */
static void expr_next(LexState *ls)
{
  ExpDesc e;
  expr(ls, &e, 0);
  expr_tonextreg(ls->fs, &e);
}

/* Parse conditional expression. */
static BCPos expr_cond(LexState *ls)
{
  ExpDesc v;
  expr(ls, &v, 0);
  if (v.k == VKNIL) v.k = VKFALSE;
  bcemit_branch_t(ls->fs, &v);
  return v.f;
}

/* -- Assignments --------------------------------------------------------- */

/* List of LHS variables. */
typedef struct LHSVarList {
  ExpDesc v;			/* LHS variable. */
  struct LHSVarList *prev;	/* Link to previous LHS variable. */
} LHSVarList;

/* Parse compound assignment. */
static int parse_compound(LexState *ls, ExpDesc *e)
{
  FuncState *fs;
  ExpDesc estore, v;
  BinOpr opr;
  if (!(e->k >= VLOCAL && e->k <= VINDEXED)) return 0;
  opr = token2binop(ls->tok);
  /* '^=' aka exponentiation assignment is deliberately omitted to avoid
  ** confusion with xor assignment in other computer languages.
  ** Use 'a ~= b' for xor assignment. The unequal operator is only valid
  ** in expression contexts and assignments are statements.
  */
  if (opr > OPR_NE || opr == OPR_POW) return 0;  /* ORDER OPR */
  var_assign(ls, e);
  if (opr == OPR_NE) {
    if (ls->tok != TK_ne) lj_lex_error(ls, '!', LJ_ERR_XTOKEN, "=");
    opr = OPR_BXOR;
  } else {  /* Can't use lex_check() here. Only allow '+=', not '+ ='. */
    if (ls->c != '=') err_token(ls, '=');
    lj_lex_next(ls);  /* Skip operator. */
  }
  lj_lex_next(ls);  /* Skip '=' or '~=' aka TOK_ne. */
  fs = ls->fs;
  estore = *e;
  if (e->k == VINDEXED) {  /* Preserve the base and key for the store. */
    BCReg freg = fs->freereg;
    expr_discharge(fs, e);
    fs->freereg = freg;  /* Undo bcreg_free of info and/or aux. */
  }
  if (opr == OPR_CONCAT) expr_tonextreg(fs, e); else expr_toanyreg(fs, e);
  expr(ls, &v, 0);
  bcemit_binop(fs, opr, e, &v);
  bcemit_store(fs, &estore, e);
  /* Don't bother to free VINDEXED info+aux. Done by parse_chunk(). */
  return 1;
}

/* Eliminate write-after-read hazards for local variable assignment. */
static void assign_hazard(LexState *ls, LHSVarList *lh, const ExpDesc *v)
{
  FuncState *fs = ls->fs;
  BCReg reg = v->u.s.info;  /* Check against this variable. */
  BCReg tmp = fs->freereg;  /* Rename to this temp. register (if needed). */
  int hazard = 0;
  for (; lh; lh = lh->prev) {
    if (lh->v.k == VINDEXED) {
      if (lh->v.u.s.info == reg) {  /* t[i], t = 1, 2 */
	hazard = 1;
	lh->v.u.s.info = tmp;
      }
      if (lh->v.u.s.aux == reg) {  /* t[i], i = 1, 2 */
	hazard = 1;
	lh->v.u.s.aux = tmp;
      }
    }
  }
  if (hazard) {
    bcemit_AD(fs, BC_MOV, tmp, reg);  /* Rename conflicting variable. */
    bcreg_reserve(fs, 1);
  }
}

/* Adjust LHS/RHS of an assignment. */
static void assign_adjust(LexState *ls, BCReg nvars, BCReg nexps, ExpDesc *e)
{
  FuncState *fs = ls->fs;
  int32_t extra = (int32_t)nvars - (int32_t)nexps;
  if (e->k == VCALL || e->k == VCALLNAV) {
    BCInsLine *ilp = &fs->bcbase[e->u.s.info];
    extra++;  /* Compensate for the VCALL itself. */
    if (extra < 0) extra = 0;
    setbc_b(&ilp->ins, extra+1);  /* Fixup call results. */
    if (extra > 1) bcreg_reserve(fs, (BCReg)extra-1);
    if (e->k == VCALLNAV) {  /* Safe navigation result. */
      BCPos base = e->u.s.aux;
      lj_assertFS((bc_op(ilp[0].ins) == BC_CALL ||
		   bc_op(ilp[0].ins) == BC_CALLM) &&
		  bc_op(ilp[1].ins) == BC_JMP &&
		  bc_op(ilp[2].ins) == BC_KPRI,
		  "expected CALL|CALLM, JMP, KPRI inside safe navigation");
      setbc_a(&ilp[1].ins, base + extra);  /* Fixup JMP nactvar. */
      if (extra > 1)  /* Need more nils. Case extra == 0 is harmless. */
	ilp[2].ins = BCINS_AD(BC_KNIL, base, base + extra-1);
    }
  } else {
    if (e->k != VVOID)
      expr_tonextreg(fs, e);  /* Close last expression. */
    if (extra > 0) {  /* Leftover LHS are set to nil. */
      BCReg reg = fs->freereg;
      bcreg_reserve(fs, (BCReg)extra);
      bcemit_nil(fs, reg, (BCReg)extra);
    }
  }
  if (nexps > nvars)
    ls->fs->freereg -= nexps - nvars;  /* Drop leftover regs. */
}

/* Recursively parse assignment statement. */
static void parse_assignment(LexState *ls, LHSVarList *lh, BCReg nvars)
{
  ExpDesc e;
  checkcond(ls, VLOCAL <= lh->v.k && lh->v.k <= VINDEXED, LJ_ERR_XSYNTAX);
  var_assign(ls, &lh->v);
  if (lex_opt(ls, ',')) {  /* Collect LHS list and recurse upwards. */
    LHSVarList vl;
    vl.prev = lh;
    expr_primary(ls, &vl.v, EXPR_F_NONAV);
    if (vl.v.k == VLOCAL)
      assign_hazard(ls, lh, &vl.v);
    checklimit(ls->fs, ls->level + nvars, LJ_MAX_XLEVEL, "variable names");
    parse_assignment(ls, &vl, nvars+1);
  } else {  /* Parse RHS. */
    BCReg nexps;
    lex_check(ls, '=');
    nexps = expr_list(ls, &e);
    if (nexps == nvars) {
      if (e.k == VCALL) {
	if (bc_op(*bcptr(ls->fs, &e)) == BC_VARG) {  /* Vararg assignment. */
	  ls->fs->freereg--;
	  e.k = VRELOCABLE;
	} else {  /* Multiple call results. */
	  lj_assertLS(bc_op(*bcptr(ls->fs, &e)) == BC_CALL ||
		      bc_op(*bcptr(ls->fs, &e)) == BC_CALLM ||
		      bc_op(*bcptr(ls->fs, &e)) == BC_KPRI,
		      "unexpected call expression bytecode %d in assignment",
		      bc_op(*bcptr(ls->fs, &e)));
	  e.u.s.info = e.u.s.aux;  /* Base of call is not relocatable. */
	  e.k = VNONRELOC;
	}
      }
      bcemit_store(ls->fs, &lh->v, &e);
      return;
    }
    assign_adjust(ls, nvars, nexps, &e);
  }
  /* Assign RHS to LHS and recurse downwards. */
  expr_init(&e, VNONRELOC, ls->fs->freereg-1);
  bcemit_store(ls->fs, &lh->v, &e);
}

/* Parse call statement or assignment. */
static void parse_call_assign(LexState *ls)
{
  FuncState *fs = ls->fs;
  LHSVarList vl;
  BCReg xpc = expr_primary_nav(ls, &vl.v, EXPR_F_NORES);
  if (vl.v.k == VCALL) {  /* Function call statement. */
    setbc_b(bcptr(fs, &vl.v), 1);  /* No results. */
  } else {  /* Start of an assignment. */
    lj_assertFS(vl.v.k != VCALLNAV, "unexpected VCALLNAV in statement");
    /* Safe navigation is incompatible with parallel assignment. */
    checkcond(ls, xpc == NO_JMP || ls->tok != ',', LJ_ERR_XSYNTAX);
    if (!parse_compound(ls, &vl.v)) {
      vl.prev = NULL;
      parse_assignment(ls, &vl, 1);
    }
  }
  if (xpc != NO_JMP) jmp_tohere(fs, xpc);
}

/* Parse 'local' or 'const' statement. */
static void parse_local(LexState *ls, int vinfo)
{
  lj_lex_next(ls);  /* Skip local or const. */
  if (lex_opt(ls, TK_function)) {  /* Local function declaration. */
    ExpDesc v, b;
    FuncState *fs = ls->fs;
    MSize vidx = var_new(ls, 0, lex_str(ls));
#ifdef STARVEJIT
    ls->vstack[vidx].info = (uint8_t)(vinfo | VSTACK_SELF_FN);
#else
    ls->vstack[vidx].info = (uint8_t)vinfo;
#endif
    expr_init(&v, VLOCAL, fs->freereg);
    v.u.s.aux = fs->varmap[fs->freereg];
    bcreg_reserve(fs, 1);
    var_add(ls, 1);
    parse_body(ls, &b, 0, ls->linenumber);
#ifdef STARVEJIT
    ls->vstack[vidx].info &= (uint8_t)~VSTACK_SELF_FN;
#endif
    /* bcemit_store(fs, &v, &b) without setting VSTACK_VAR_RW. */
    expr_free(fs, &b);
    expr_toreg(fs, &b, v.u.s.info);
    /* The upvalue is in scope, but the local is only valid after the store. */
    var_get(ls, fs, fs->nactvar - 1).startpc = fs->pc;
  } else {  /* Local variable declaration. */
    ExpDesc e;
    BCReg nexps, nvars = 0;
    if (vinfo) {  /* Multiple consts need to be checked against each other. */
      VarIndex vhsave[LJ_VINDEX_HSIZE];
      memcpy(vhsave, ls->vhash, sizeof(vhsave));
      do {  /* Collect LHS. */
	MSize vidx = var_new(ls, nvars++, lex_str(ls));
	VarInfo *v = &ls->vstack[vidx];
	VarHash hash = var_hash(strref(v->name));
	v->prev = ls->vhash[hash];  /* Temporarily add to hash. */
	ls->vhash[hash] = vidx;
	v->info = (uint8_t)vinfo;
      } while (lex_opt(ls, ','));
      memcpy(ls->vhash, vhsave, sizeof(vhsave));  /* Restore hash anchors. */
    } else {
      do {  /* Collect LHS. */
	var_new(ls, nvars++, lex_str(ls));
      } while (lex_opt(ls, ','));
    }
    if (lex_opt(ls, '=')) {  /* Optional RHS. */
      nexps = expr_list(ls, &e);
    } else {  /* Or implicitly set to nil. */
      e.k = VVOID;
      nexps = 0;
    }
    assign_adjust(ls, nvars, nexps, &e);
    var_add(ls, nvars);
  }
}

/* Parse 'function' statement. */
static void parse_func(LexState *ls, BCLine line)
{
  FuncState *fs;
  ExpDesc v, b;
  int needself = 0;
  lj_lex_next(ls);  /* Skip 'function'. */
  var_lookup(ls, &v, lex_str(ls));  /* Parse function name. */
  while (lex_opt(ls, '.'))  /* Multiple dot-separated fields. */
    expr_field(ls, &v);
  if (lex_opt(ls, ':')) {  /* Optional colon to signify method call. */
    needself = 1;
    expr_field(ls, &v);
  }
  var_assign(ls, &v);
  parse_body(ls, &b, needself, line);
  fs = ls->fs;
  bcemit_store(fs, &v, &b);
  fs->bcbase[fs->pc - 1].line = line;  /* Set line for the store. */
  bcemit_update_line(fs, line);
}

/* -- Control transfer statements ----------------------------------------- */

/* Check for end of block. */
static int parse_isend(LexToken tok)
{
  switch (tok) {
  case TK_else: case TK_elseif: case TK_end: case TK_until: case TK_eof:
    return 1;
  default:
    return 0;
  }
}

/* Parse 'return' statement. */
static void parse_return(LexState *ls, int eflags)
{
  BCIns ins;
  FuncState *fs = ls->fs;
  fs->flags |= PROTO_HAS_RETURN;
  if (!(eflags & EXPR_F_RET1) && (parse_isend(ls->tok) || ls->tok == ';')) {
    ins = BCINS_AD(BC_RET0, 0, 1);  /* Bare return. */
  } else {  /* Return with one or more values. */
    ExpDesc e;  /* Receives the _last_ expression in the list. */
    BCReg nret;
    if ((eflags & EXPR_F_RET1)) {
      expr(ls, &e, eflags);
      nret = 1;
    } else {
      nret = expr_list(ls, &e);
    }
    if (nret == 1) {  /* Return one result. */
      /* Check for tail call. */
      if (e.k == VCALL) {
#ifdef LUAJIT_DISABLE_TAILCALL
	goto notailcall;
#else
	BCIns *ip = bcptr(fs, &e);
	/* It doesn't pay off to add BC_VARGT just for 'return ...'. */
	if (bc_op(*ip) == BC_VARG) goto notailcall;
	fs->pc--;
	ins = BCINS_AD(bc_op(*ip)-BC_CALL+BC_CALLT, bc_a(*ip), bc_c(*ip));
#endif
      } else {  /* Can return the result from any register. */
	ins = BCINS_AD(BC_RET1, expr_toanyreg(fs, &e), 2);
      }
    } else {
      if (e.k == VCALL) {
	/* Append all results from a call. */
      notailcall:
	setbc_b(bcptr(fs, &e), 0);
	ins = BCINS_AD(BC_RETM, fs->nactvar, e.u.s.aux - fs->nactvar);
      } else {
	expr_tonextreg(fs, &e);  /* Force contiguous registers. */
	ins = BCINS_AD(BC_RET, fs->nactvar, nret+1);
      }
    }
  }
#ifdef STARVEJIT
  if ((fs->flags & PROTO_CHILD) &&
      bc_op(ins) != BC_CALLT && bc_op(ins) != BC_CALLMT &&
      bc_op(ins) != BC_RETM)
    bcemit_AJ(fs, BC_UCLO, 0, 0);  /* May need to close upvalues first. */
#else
  if (fs->flags & PROTO_CHILD)
    bcemit_AJ(fs, BC_UCLO, 0, 0);  /* May need to close upvalues first. */
#endif
  bcemit_INS(fs, ins);
#ifdef STARVEJIT
  if (bc_op(ins) == BC_CALLT || bc_op(ins) == BC_CALLMT)
    bcemit_AD(fs, BC_RETM, bc_a(ins), 0);
#endif
}

/* Parse 'break' statement. */
static void parse_break(LexState *ls)
{
  ls->fs->bl->flags |= FSCOPE_BREAK;
  gola_new(ls, NAME_BREAK, VSTACK_GOTO, bcemit_jmp(ls->fs));
}

/* Parse 'continue' statement. */
static void parse_continue(LexState *ls)
{
  ls->fs->bl->flags |= FSCOPE_CONT;
  gola_new(ls, NAME_CONT, VSTACK_GOTO, bcemit_jmp(ls->fs));
}

/* Parse 'goto' statement. */
static void parse_goto(LexState *ls)
{
  FuncState *fs = ls->fs;
  GCstr *name = lex_str(ls);
  VarInfo *vl = gola_findlabel(ls, name);
  if (vl)  /* Treat backwards goto within same scope like a loop. */
    bcemit_AJ(fs, BC_LOOP, vl->slot, -1);  /* No BC range check. */
  fs->bl->flags |= FSCOPE_GOLA;
  gola_new(ls, name, VSTACK_GOTO, bcemit_jmp(fs));
}

/* Parse label. */
static void parse_label(LexState *ls)
{
  FuncState *fs = ls->fs;
  GCstr *name;
  MSize idx;
  fs->lasttarget = fs->pc;
  fs->bl->flags |= FSCOPE_GOLA;
  lj_lex_next(ls);  /* Skip '::'. */
  name = lex_str(ls);
  if (gola_findlabel(ls, name))
    lj_lex_error(ls, 0, LJ_ERR_XLDUP, strdata(name));
  idx = gola_new(ls, name, VSTACK_LABEL, fs->pc);
  lex_check(ls, TK_label);
  /* Recursively parse trailing statements: labels and ';'. */
  for (;;) {
    if (ls->tok == TK_label) {
      synlevel_begin(ls);
      parse_label(ls);
      synlevel_end(ls);
    } else if (ls->tok == ';') {
      lj_lex_next(ls);
    } else {
      break;
    }
  }
  /* Trailing label is considered to be outside of scope. */
  if (parse_isend(ls->tok) && ls->tok != TK_until)
    ls->vstack[idx].slot = fs->bl->nactvar;
  gola_resolve(ls, fs->bl, idx);
}

/* -- Blocks, loops and conditional statements ---------------------------- */

/* Parse a block. */
static void parse_block(LexState *ls)
{
  FuncState *fs = ls->fs;
  FuncScope bl;
  fscope_begin(fs, &bl, 0);
  parse_chunk(ls);
  fscope_end(fs);
}

/* Parse 'while' statement. */
static void parse_while(LexState *ls, BCLine line)
{
  FuncState *fs = ls->fs;
  BCPos start, loop, condexit;
  FuncScope bl;
  lj_lex_next(ls);  /* Skip 'while'. */
  start = fs->lasttarget = fs->pc;
  condexit = expr_cond(ls);
  fscope_begin(fs, &bl, FSCOPE_LOOP);
  lex_check(ls, TK_do);
  loop = bcemit_AD(fs, BC_LOOP, fs->nactvar, 0);
  parse_block(ls);
  jmp_patch(fs, bcemit_jmp(fs), start);
  lex_match(ls, TK_end, TK_while, line);
  fscope_continue(fs, start);
  fscope_end(fs);
  jmp_tohere(fs, condexit);
  jmp_patchins(fs, loop, fs->pc);
}

/* Parse 'repeat' statement. */
static void parse_repeat(LexState *ls, BCLine line)
{
  FuncState *fs = ls->fs;
  BCPos loop = fs->lasttarget = fs->pc;
  BCPos condexit;
  FuncScope bl1, bl2;
  fscope_begin(fs, &bl1, FSCOPE_LOOP);  /* Breakable loop scope. */
  fscope_begin(fs, &bl2, 0);  /* Inner scope. */
  lj_lex_next(ls);  /* Skip 'repeat'. */
  bcemit_AD(fs, BC_LOOP, fs->nactvar, 0);
  parse_chunk(ls);
  lex_match(ls, TK_until, TK_repeat, line);
  fscope_continue(fs, fs->pc);
  condexit = expr_cond(ls);  /* Parse condition (still inside inner scope). */
  if (!(bl2.flags & FSCOPE_UPVAL)) {  /* No upvalues? Just end inner scope. */
    fscope_end(fs);
  } else {  /* Otherwise generate: cond: UCLO+JMP out, !cond: UCLO+JMP loop. */
    parse_break(ls);  /* Break from loop and close upvalues. */
    jmp_tohere(fs, condexit);
    fscope_end(fs);  /* End inner scope and close upvalues. */
    condexit = bcemit_jmp(fs);
  }
  jmp_patch(fs, condexit, loop);  /* Jump backwards if !cond. */
  jmp_patchins(fs, loop, fs->pc);
  fscope_end(fs);  /* End loop scope. */
}

/* Parse numeric 'for'. */
static void parse_for_num(LexState *ls, GCstr *varname, BCLine line)
{
  FuncState *fs = ls->fs;
  BCReg base = fs->freereg;
  FuncScope bl;
  BCPos loop, loopend;
  /* Hidden control variables. */
  var_new_fixed(ls, FORL_IDX, VARNAME_FOR_IDX);
  var_new_fixed(ls, FORL_STOP, VARNAME_FOR_STOP);
  var_new_fixed(ls, FORL_STEP, VARNAME_FOR_STEP);
  /* Visible copy of index variable. */
  var_new(ls, FORL_EXT, varname);
  lex_check(ls, '=');
  expr_next(ls);
  lex_check(ls, ',');
  expr_next(ls);
  if (lex_opt(ls, ',')) {
    expr_next(ls);
  } else {
    bcemit_AD(fs, BC_KSHORT, fs->freereg, 1);  /* Default step is 1. */
    bcreg_reserve(fs, 1);
  }
  var_add(ls, 3);  /* Hidden control variables. */
  lex_check(ls, TK_do);
  loop = bcemit_AJ(fs, BC_FORI, base, NO_JMP);
  fscope_begin(fs, &bl, 0);  /* Scope for visible variables. */
  var_add(ls, 1);
  bcreg_reserve(fs, 1);
  parse_block(ls);
  fscope_end(fs);
  fscope_continue(fs, fs->pc);
  /* Perform loop inversion. Loop control instructions are at the end. */
  loopend = bcemit_AJ(fs, BC_FORL, base, NO_JMP);
  fs->bcbase[loopend].line = line;  /* Fix line for control ins. */
  bcemit_update_line(fs, line);
  jmp_patchins(fs, loopend, loop+1);
  jmp_patchins(fs, loop, fs->pc);
}

/* Try to predict whether the iterator is next() and specialize the bytecode.
** Detecting next() and pairs() by name is simplistic, but quite effective.
** The interpreter backs off if the check for the closure fails at runtime.
*/
static int predict_next(LexState *ls, FuncState *fs, BCPos pc)
{
  BCIns ins = fs->bcbase[pc].ins;
  GCstr *name;
  cTValue *o;
  switch (bc_op(ins)) {
  case BC_MOV:
    if (bc_d(ins) >= fs->nactvar) return 0;
    name = gco2str(gcref(var_get(ls, fs, bc_d(ins)).name));
    break;
  case BC_UGET:
    name = gco2str(gcref(ls->vstack[fs->uvmap[bc_d(ins)]].name));
    break;
  case BC_GGET:
    /* There's no inverse index (yet), so lookup the strings. */
    o = lj_tab_getstr(fs->kt, lj_str_newlit(ls->L, "pairs"));
    if (o && tvhaskslot(o) && tvkslot(o) == bc_d(ins))
      return 1;
    o = lj_tab_getstr(fs->kt, lj_str_newlit(ls->L, "next"));
    if (o && tvhaskslot(o) && tvkslot(o) == bc_d(ins))
      return 1;
    return 0;
  default:
    return 0;
  }
  return (name->len == 5 && !strcmp(strdata(name), "pairs")) ||
	 (name->len == 4 && !strcmp(strdata(name), "next"));
}

/* Parse 'for' iterator. */
static void parse_for_iter(LexState *ls, GCstr *indexname)
{
  FuncState *fs = ls->fs;
  ExpDesc e;
  BCReg nvars = 0;
  BCLine line;
  BCReg base = fs->freereg + 3;
  BCPos loop, loopend, exprpc = fs->pc;
  FuncScope bl;
  int isnext;
  /* Hidden control variables. */
  var_new_fixed(ls, nvars++, VARNAME_FOR_GEN);
  var_new_fixed(ls, nvars++, VARNAME_FOR_STATE);
  var_new_fixed(ls, nvars++, VARNAME_FOR_CTL);
  /* Visible variables returned from iterator. */
  var_new(ls, nvars++, indexname);
  while (lex_opt(ls, ','))
    var_new(ls, nvars++, lex_str(ls));
  lex_check(ls, TK_in);
  line = ls->linenumber;
  assign_adjust(ls, 3, expr_list(ls, &e), &e);
  /* The iterator needs another 3 [4] slots (func [pc] | state ctl). */
  bcreg_bump(fs, 3+ls->fr2);
  isnext = (nvars <= 5 && fs->pc > exprpc && predict_next(ls, fs, exprpc));
  var_add(ls, 3);  /* Hidden control variables. */
  lex_check(ls, TK_do);
  loop = bcemit_AJ(fs, isnext ? BC_ISNEXT : BC_JMP, base, NO_JMP);
  fscope_begin(fs, &bl, 0);  /* Scope for visible variables. */
  var_add(ls, nvars-3);
  bcreg_reserve(fs, nvars-3);
  parse_block(ls);
  fscope_end(fs);
  /* Perform loop inversion. Loop control instructions are at the end. */
  jmp_patchins(fs, loop, fs->pc);
  fscope_continue(fs, fs->pc);
  bcemit_ABC(fs, isnext ? BC_ITERN : BC_ITERC, base, nvars-3+1, 2+1);
  loopend = bcemit_AJ(fs, BC_ITERL, base, NO_JMP);
  fs->bcbase[loopend-1].line = line;  /* Fix line for control ins. */
  fs->bcbase[loopend].line = line;
  bcemit_update_line(fs, line);
  jmp_patchins(fs, loopend, loop+1);
}

/* Parse 'for' statement. */
static void parse_for(LexState *ls, BCLine line)
{
  FuncState *fs = ls->fs;
  GCstr *varname;
  FuncScope bl;
  fscope_begin(fs, &bl, FSCOPE_LOOP);
  lj_lex_next(ls);  /* Skip 'for'. */
  varname = lex_str(ls);  /* Get first variable name. */
  if (ls->tok == '=')
    parse_for_num(ls, varname, line);
  else if (ls->tok == ',' || ls->tok == TK_in)
    parse_for_iter(ls, varname);
  else
    err_syntax(ls, LJ_ERR_XFOR);
  lex_match(ls, TK_end, TK_for, line);
  fscope_end(fs);  /* Resolve break list. */
}

/* Parse condition and 'then' block. */
static BCPos parse_then(LexState *ls)
{
  BCPos condexit;
  lj_lex_next(ls);  /* Skip 'if' or 'elseif'. */
  condexit = expr_cond(ls);
  lex_check(ls, TK_then);
  parse_block(ls);
  return condexit;
}

/* Parse 'if' statement. */
static void parse_if(LexState *ls, BCLine line)
{
  FuncState *fs = ls->fs;
  BCPos flist;
  BCPos escapelist = NO_JMP;
  flist = parse_then(ls);
  while (ls->tok == TK_elseif) {  /* Parse multiple 'elseif' blocks. */
    jmp_append(fs, &escapelist, bcemit_jmp(fs));
    jmp_tohere(fs, flist);
    flist = parse_then(ls);
  }
  if (ls->tok == TK_else) {  /* Parse optional 'else' block. */
    jmp_append(fs, &escapelist, bcemit_jmp(fs));
    jmp_tohere(fs, flist);
    lj_lex_next(ls);  /* Skip 'else'. */
    parse_block(ls);
  } else {
    jmp_append(fs, &escapelist, flist);
  }
  jmp_tohere(fs, escapelist);
  lex_match(ls, TK_end, TK_if, line);
}

/* -- Parse statements ---------------------------------------------------- */

/* Parse a statement. Returns 1 if it must be the last one in a chunk. */
static int parse_stmt(LexState *ls)
{
  BCLine line = ls->linenumber;
  switch (ls->tok) {
  case TK_if:
    parse_if(ls, line);
    break;
  case TK_while:
    parse_while(ls, line);
    break;
  case TK_do:
    lj_lex_next(ls);
    parse_block(ls);
    lex_match(ls, TK_end, TK_do, line);
    break;
  case TK_for:
    parse_for(ls, line);
    break;
  case TK_repeat:
    parse_repeat(ls, line);
    break;
  case TK_function:
    parse_func(ls, line);
    break;
  case TK_local:
    parse_local(ls, 0);
    break;
  case TK_const: {
    LexToken tokx = lj_lex_lookahead(ls);
    if (!(lex_isname(tokx) || tokx == TK_function))
      goto assign;  /* Soft keyword. */
    parse_local(ls, VSTACK_CONST);
    break;
  }
  case TK_return:
    lj_lex_next(ls);
    parse_return(ls, 0);
    return 1;  /* Must be last. */
  case TK_break:
    lj_lex_next(ls);
    parse_break(ls);
    return !LJ_52;  /* Must be last in Lua 5.1. */
  case TK_continue: {
    LexToken tokx = lj_lex_lookahead(ls);
    if (!(parse_isend(tokx) || tokx == ';'))
      goto assign;  /* Soft keyword. */
    lj_lex_next(ls);
    parse_continue(ls);
    return 1;  /* Must be last. */
  }
  case ';':
    lj_lex_next(ls);
    break;
  case TK_label:
    parse_label(ls);
    break;
  case TK_goto:
    if (LJ_52 || lex_isname(lj_lex_lookahead(ls))) {  /* 5.1 soft keyword. */
      lj_lex_next(ls);
      parse_goto(ls);
      break;
    }
    /* fallthrough */
  default:
  assign:
    parse_call_assign(ls);
    break;
  }
  return 0;
}

/* A chunk is a list of statements optionally separated by semicolons. */
static void parse_chunk(LexState *ls)
{
  int islast = 0;
  synlevel_begin(ls);
  while (!islast && !parse_isend(ls->tok)) {
    islast = parse_stmt(ls);
    while (ls->tok == ';') lj_lex_next(ls);
    lj_assertLS(ls->fs->framesize >= ls->fs->freereg &&
		ls->fs->freereg >= ls->fs->nactvar,
		"bad regalloc");
    ls->fs->freereg = ls->fs->nactvar;  /* Free registers after each stmt. */
  }
  synlevel_end(ls);
}

/* Entry point of bytecode parser. */
GCproto *lj_parse(LexState *ls)
{
  FuncState fs;
  FuncScope bl;
  GCproto *pt;
  lua_State *L = ls->L;
#ifdef LUAJIT_DISABLE_DEBUGINFO
  ls->chunkname = lj_str_newlit(L, "=");
#else
  ls->chunkname = lj_str_newz(L, ls->chunkarg);
#endif
  ls->chunkslot = savestack(L, L->top);
  setstrV(L, L->top, ls->chunkname);  /* Anchor chunkname string. */
  incr_top(L);
  ls->level = 0;
  memset(ls->vhash, 0xff, sizeof(ls->vhash));
  fs_init(ls, &fs);
  fs.maxline = fs.minline = 0;
  fs.numparams = 0;
  fs.bcbase = NULL;
  fs.bclim = 0;
  fs.flags |= PROTO_VARARG;  /* Main chunk is always a vararg func. */
  fscope_begin(&fs, &bl, 0);
  bcemit_AD(&fs, BC_FUNCV, 0, 0);  /* Placeholder. */
  lj_lex_next(ls);  /* Read-ahead first token. */
  parse_chunk(ls);
  if (ls->tok != TK_eof)
    err_token(ls, TK_eof);
  bcemit_update_line(&fs, ls->linenumber);
  pt = fs_finish(ls);
  L->top--;  /* Drop chunkname. */
  lj_assertL(fs.prev == NULL && ls->fs == NULL, "mismatched frame nesting");
  lj_assertL(pt->sizeuv == 0, "toplevel proto has upvalues");
  return pt;
}

