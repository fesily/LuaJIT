/*
** Table handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_TAB_H
#define _LJ_TAB_H

#include "lj_obj.h"

/* Hash constants. Tuned using a brute force search. */
#define HASH_BIAS	(-0x04c11db7)
#define HASH_ROT1	14
#define HASH_ROT2	5
#define HASH_ROT3	13

/* Scramble the bits of numbers and pointers. */
static LJ_AINLINE uint32_t hashrot(uint32_t lo, uint32_t hi)
{
#if LJ_TARGET_X86ORX64
  /* Prefer variant that compiles well for a 2-operand CPU. */
  lo ^= hi; hi = lj_rol(hi, HASH_ROT1);
  lo -= hi; hi = lj_rol(hi, HASH_ROT2);
  hi ^= lo; hi -= lj_rol(lo, HASH_ROT3);
#else
  lo ^= hi;
  lo = lo - lj_rol(hi, HASH_ROT1);
  hi = lo ^ lj_rol(hi, HASH_ROT1 + HASH_ROT2);
  hi = hi - lj_rol(lo, HASH_ROT3);
#endif
  return hi;
}

/* Hash values are masked with the table hash mask and used as an index. */
static LJ_AINLINE Node *hashmask(const GCtab *t, uint32_t hash)
{
  Node *n = noderef(t->node);
  return &n[hash & t->hmask];
}

/* String IDs are generated when a string is interned. */
#define hashstr(t, s)		hashmask(t, (s)->sid)

#define hashlohi(t, lo, hi)	hashmask((t), hashrot((lo), (hi)))
#ifdef STARVEJIT
static LJ_AINLINE Node *hashnum(const GCtab *t, cTValue *o)
{
  if (numV(o) == 0.0) return noderef(t->node);
  return &noderef(t->node)[(o->u32.lo + o->u32.hi) % (t->hmask | 1u)];
}
#else
#define hashnum(t, o)		hashlohi((t), (o)->u32.lo, ((o)->u32.hi << 1))
#endif
#if LJ_GC64
#define hashgcref(t, r) \
  hashlohi((t), (uint32_t)gcrefu(r), (uint32_t)(gcrefu(r) >> 32))
#else
#define hashgcref(t, r)		hashlohi((t), gcrefu(r), gcrefu(r) + HASH_BIAS)
#endif

#define hsize2hbits(s)	((s) ? ((s)==1 ? 1 : 1+lj_fls((uint32_t)((s)-1))) : 0)

#ifdef STARVEJIT
LJ_FUNC GCtab *lj_tab_new_reserved(lua_State *L, uint32_t hbits);
#endif
LJ_FUNCA GCtab *lj_tab_new(lua_State *L, uint32_t asize, uint32_t hbits);
#ifdef STARVEJIT
LJ_FUNCA void LJ_FASTCALL lj_tab_new_arg(lua_State *L);
#if LJ_GC64
LJ_FUNCA GCtab *lj_tab_new_fb(lua_State *L, const BCIns *pc);
LJ_FUNC GCtab *lj_tab_new_fb_jit(lua_State *L, GCfunc *fn, const BCIns *pc);
LJ_FUNC GCtab * LJ_FASTCALL lj_tab_dup_skel(lua_State *L, const SJProtoTpl *ptpl);
#if LJ_HASJIT
LJ_FUNC GCtab *lj_tab_tnew_fb_hint(global_State *g, GCfunc *fn, const BCIns *pc,
				   uint32_t *asize, uint32_t *hbits);
#if defined(SJ_USE_SLAB) && LJ_TARGET_X64
LJ_FUNCA GCtab * LJ_FASTCALL lj_tab_new1_slab_slow(lua_State *L, uint32_t ahsize);
LJ_FUNCA GCtab * LJ_FASTCALL lj_tab_dup_slab_slow(lua_State *L, const GCtab *kt);
LJ_FUNCA TValue * LJ_FASTCALL lj_tab_newkey_str_slow(lua_State *L, GCtab *t, GCstr *key);
LJ_FUNCA TValue * LJ_FASTCALL lj_tab_newkey_gc_slow(lua_State *L, GCtab *t, GCobj *key);
#endif
#endif
LJ_FUNC void LJ_FASTCALL sj_tab_mark_ever_mt(global_State *g, GCtab *t);
LJ_FUNC void LJ_FASTCALL sj_tab_mark_oop_inst(global_State *g, GCtab *t, GCtab *mt);
LJ_FUNC void LJ_FASTCALL sj_tab_mark_oop_inst_jit(lua_State *L, GCtab *t);
LJ_FUNC void sj_shape_freeall(global_State *g);
LJ_FUNC int32_t sj_shape_find_slot(const SJShape *sh, const GCstr *key);
LJ_FUNC GCtab *sj_tab_new_shaped(lua_State *L, uint32_t cap_cls, uint16_t shape_id);
LJ_FUNC void sj_tab_unshape(lua_State *L, GCtab *t);
LJ_FUNC TValue *sj_tab_shape_setstr(lua_State *L, GCtab *t, const GCstr *key);
LJ_FUNCA TValue * LJ_FASTCALL sj_tab_shape_getstr_asm(GCtab *t, const GCstr *key);
#else
LJ_FUNC GCtab *lj_tab_new_fb_jit(lua_State *L, GCfunc *fn, const BCIns *pc);
#define sj_tab_mark_ever_mt(g, t)	((void)0)
#define sj_tab_mark_oop_inst(g, t, mt)	((void)0)
#endif
#endif
LJ_FUNC GCtab *lj_tab_new_ah(lua_State *L, uint32_t a, uint32_t h);
#if LJ_HASJIT
LJ_FUNC GCtab * LJ_FASTCALL lj_tab_new1(lua_State *L, uint32_t ahsize);
#endif
LJ_FUNCA GCtab * LJ_FASTCALL lj_tab_dup(lua_State *L, const GCtab *kt);
LJ_FUNC void LJ_FASTCALL lj_tab_clear(GCtab *t);
#ifdef STARVEJIT
LJ_FUNC void lj_tab_remove_shift(GCtab *t, int32_t pos, int32_t len);
#endif
LJ_FUNC void LJ_FASTCALL lj_tab_free(global_State *g, GCtab *t);
LJ_FUNC void lj_tab_resize(lua_State *L, GCtab *t, uint32_t asize, uint32_t hbits);
LJ_FUNCA void lj_tab_reasize(lua_State *L, GCtab *t, uint32_t nasize);

/* Caveat: all getters except lj_tab_get() can return NULL! */

LJ_FUNCA cTValue * LJ_FASTCALL lj_tab_getinth(GCtab *t, int32_t key);
LJ_FUNC cTValue *lj_tab_getstr(GCtab *t, const GCstr *key);
LJ_FUNCA cTValue *lj_tab_get(lua_State *L, GCtab *t, cTValue *key);

/* Caveat: all setters require a write barrier for the stored value. */

LJ_FUNCA TValue *lj_tab_newkey(lua_State *L, GCtab *t, cTValue *key);
LJ_FUNCA TValue *lj_tab_setinth(lua_State *L, GCtab *t, int32_t key);
LJ_FUNC TValue *lj_tab_setstr(lua_State *L, GCtab *t, const GCstr *key);
LJ_FUNC TValue *lj_tab_set(lua_State *L, GCtab *t, cTValue *key);

#ifdef STARVEJIT
#define inarray(t, key)		((MSize)(key) > 0u && (MSize)(key) < (MSize)(t)->asize)
#else
#define inarray(t, key)		((MSize)(key) < (MSize)(t)->asize)
#endif
#define arrayslot(t, i)		(&tvref((t)->array)[(i)])
#define lj_tab_getint(t, key) \
  (inarray((t), (key)) ? arrayslot((t), (key)) : lj_tab_getinth((t), (key)))
#define lj_tab_setint(L, t, key) \
  (inarray((t), (key)) ? arrayslot((t), (key)) : lj_tab_setinth(L, (t), (key)))

LJ_FUNC uint32_t LJ_FASTCALL lj_tab_keyindex(GCtab *t, cTValue *key);
LJ_FUNCA int lj_tab_next(GCtab *t, cTValue *key, TValue *o);
#ifdef STARVEJIT
LJ_FUNC int32_t LJ_FASTCALL lj_tab_isempty(GCtab *t);
#endif
LJ_FUNCA MSize LJ_FASTCALL lj_tab_len(GCtab *t);
#if LJ_HASJIT
LJ_FUNC MSize LJ_FASTCALL lj_tab_len_hint(GCtab *t, size_t hint);
#endif

#endif
