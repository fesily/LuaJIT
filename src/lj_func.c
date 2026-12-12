/*
** Function handling (prototypes, functions and upvalues).
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#define lj_func_c
#define LUA_CORE

#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_func.h"
#include "lj_trace.h"
#ifdef STARVEJIT
#include "lj_mjit.h"
#endif
#include "lj_vm.h"

/* -- Prototypes ---------------------------------------------------------- */

void LJ_FASTCALL lj_func_freeproto(global_State *g, GCproto *pt)
{
#ifdef STARVEJIT
  lj_mjit_freeproto(g, pt);
  if (pt->kext)
    lj_mem_freevec(g, pt->kext, pt->sizekext, TValue);
  if (pt->sj_luac51 && --pt->sj_luac51->refs == 0)
    lj_mem_free(g, pt->sj_luac51, pt->sj_luac51->bytes);
#endif
  lj_mem_free(g, pt, pt->sizept);
}

/* -- Upvalues ------------------------------------------------------------ */

static void unlinkuv(global_State *g, GCupval *uv)
{
  UNUSED(g);
  lj_assertG(uvprev(uvnext(uv)) == uv && uvnext(uvprev(uv)) == uv,
	     "broken upvalue chain");
  setgcrefr(uvnext(uv)->prev, uv->prev);
  setgcrefr(uvprev(uv)->next, uv->next);
}

/* Find existing open upvalue for a stack slot or create a new one. */
static GCupval *func_finduv(lua_State *L, TValue *slot)
{
  global_State *g = G(L);
  GCRef *pp = &L->openupval;
  GCupval *p;
  GCupval *uv;
  /* Search the sorted list of open upvalues. */
  while (gcref(*pp) != NULL && uvval((p = gco2uv(gcref(*pp)))) >= slot) {
    lj_assertG(!p->closed && uvval(p) != &p->tv, "closed upvalue in chain");
    if (uvval(p) == slot) {  /* Found open upvalue pointing to same slot? */
      if (isdead(g, obj2gco(p)))  /* Resurrect it, if it's dead. */
	flipwhite(obj2gco(p));
      return p;
    }
    pp = &p->nextgc;
  }
  /* No matching upvalue found. Create a new one. */
  uv = lj_mem_newt_t(L, sizeof(GCupval), GCupval, SJ_PROF_ALLOC_UPVAL);
  newwhite(g, uv);
  uv->gct = ~LJ_TUPVAL;
  uv->closed = 0;  /* Still open. */
  setmref(uv->v, slot);  /* Pointing to the stack slot. */
  /* NOBARRIER: The GCupval is new (marked white) and open. */
  setgcrefr(uv->nextgc, *pp);  /* Insert into sorted list of open upvalues. */
  setgcref(*pp, obj2gco(uv));
  setgcref(uv->prev, obj2gco(&g->uvhead));  /* Insert into GC list, too. */
  setgcrefr(uv->next, g->uvhead.next);
  setgcref(uvnext(uv)->prev, obj2gco(uv));
  setgcref(g->uvhead.next, obj2gco(uv));
  lj_assertG(uvprev(uvnext(uv)) == uv && uvnext(uvprev(uv)) == uv,
	     "broken upvalue chain");
  return uv;
}

/* Create an empty and closed upvalue. */
static GCupval *func_emptyuv(lua_State *L)
{
  GCupval *uv = (GCupval *)lj_mem_newgco_t(L, sizeof(GCupval), SJ_PROF_ALLOC_UPVAL);
  uv->gct = ~LJ_TUPVAL;
  uv->closed = 1;
  setnilV(&uv->tv);
  setmref(uv->v, &uv->tv);
  return uv;
}

/* Close all open upvalues pointing to some stack level or above. */
void LJ_FASTCALL lj_func_closeuv(lua_State *L, TValue *level)
{
  GCupval *uv;
  global_State *g = G(L);
  while (gcref(L->openupval) != NULL &&
	 uvval((uv = gco2uv(gcref(L->openupval)))) >= level) {
    GCobj *o = obj2gco(uv);
    lj_assertG(!isblack(o), "bad black upvalue");
    lj_assertG(!uv->closed && uvval(uv) != &uv->tv, "closed upvalue in chain");
    setgcrefr(L->openupval, uv->nextgc);  /* No longer in open list. */
    if (isdead(g, o)) {
      lj_func_freeuv(g, uv);
    } else {
      unlinkuv(g, uv);
      lj_gc_closeuv(g, uv);
    }
  }
}

void LJ_FASTCALL lj_func_freeuv(global_State *g, GCupval *uv)
{
  if (!uv->closed)
    unlinkuv(g, uv);
  lj_mem_freet(g, uv);
}

/* -- Functions (closures) ------------------------------------------------ */

GCfunc *lj_func_newC(lua_State *L, MSize nelems, GCtab *env)
{
  GCfunc *fn = (GCfunc *)lj_mem_newgco_t(L, sizeCfunc(nelems), SJ_PROF_ALLOC_FUNC);
  fn->c.gct = ~LJ_TFUNC;
  fn->c.ffid = FF_C;
  fn->c.nupvalues = (uint8_t)nelems;
#if defined(STARVEJIT) && LJ_GC64
  fn->c.sj_tnew_slot = 0;
  fn->c.sj_tnew_pcoffs = 0;
#endif
  /* NOBARRIER: The GCfunc is new (marked white). */
  setmref(fn->c.pc, &G(L)->bc_cfunc_ext);
  setgcref(fn->c.env, obj2gco(env));
  return fn;
}

static GCfunc *func_newL(lua_State *L, GCproto *pt, GCtab *env)
{
  uint32_t count;
  GCfunc *fn = (GCfunc *)lj_mem_newgco_t(L, sizeLfunc((MSize)pt->sizeuv), SJ_PROF_ALLOC_FUNC);
  fn->l.gct = ~LJ_TFUNC;
  fn->l.ffid = FF_LUA;
  fn->l.nupvalues = 0;  /* Set to zero until upvalues are initialized. */
#if defined(STARVEJIT) && LJ_GC64
  fn->l.sj_tnew_slot = 0;
  fn->l.sj_tnew_pcoffs = 0;
#endif
  /* NOBARRIER: Really a setgcref. But the GCfunc is new (marked white). */
  setmref(fn->l.pc, proto_bc(pt));
  setgcref(fn->l.env, obj2gco(env));
  /* Saturating 3 bit counter (0..7) for created closures. */
  count = (uint32_t)pt->flags + PROTO_CLCOUNT;
  pt->flags = (uint8_t)(count - ((count >> PROTO_CLC_BITS) & PROTO_CLCOUNT));
  return fn;
}

/* Create a new Lua function with empty upvalues. */
GCfunc *lj_func_newL_empty(lua_State *L, GCproto *pt, GCtab *env)
{
  GCfunc *fn = func_newL(L, pt, env);
  MSize i, nuv = pt->sizeuv;
  /* NOBARRIER: The GCfunc is new (marked white). */
  for (i = 0; i < nuv; i++) {
    GCupval *uv = func_emptyuv(L);
    int32_t v = proto_uv(pt)[i];
    uv->immutable = ((v / PROTO_UV_IMMUTABLE) & 1);
    uv->dhash = (uint32_t)(uintptr_t)pt ^ (v << 24);
    setgcref(fn->l.uvptr[i], obj2gco(uv));
  }
  fn->l.nupvalues = (uint8_t)nuv;
  return fn;
}

/* Do a GC check and create a new Lua function with inherited upvalues. */
GCfunc *lj_func_newL_gc(lua_State *L, GCproto *pt, GCfuncL *parent)
{
  GCfunc *fn;
  GCRef *puv;
  MSize i, nuv;
  TValue *base;
  lj_gc_check_fixtop(L);
  fn = func_newL(L, pt, tabref(parent->env));
  /* NOBARRIER: The GCfunc is new (marked white). */
  puv = parent->uvptr;
  nuv = pt->sizeuv;
  base = L->base;
  for (i = 0; i < nuv; i++) {
    uint32_t v = proto_uv(pt)[i];
    GCupval *uv;
    if ((v & PROTO_UV_LOCAL)) {
      uv = func_finduv(L, base + (v & 0xff));
      uv->immutable = ((v / PROTO_UV_IMMUTABLE) & 1);
      uv->dhash = (uint32_t)(uintptr_t)mref(parent->pc, char) ^ (v << 24);
    } else {
      uv = &gcref(puv[v])->uv;
    }
    setgcref(fn->l.uvptr[i], obj2gco(uv));
  }
  fn->l.nupvalues = (uint8_t)nuv;
  return fn;
}

#ifdef STARVEJIT
/* JIT helper: create closure whose local upvalues are all PROTO_UV_PRECLOSE.
** Trace populates each preclosed uv->tv via IR_UREFC + IR_USTORE right after.
*/
GCfunc *sj_func_newL_imm(lua_State *L, GCproto *pt, GCfuncL *parent)
{
#if LJ_GC64
  LJ_STATIC_ASSERT(sizeLfunc(0) == 40 && sizeLfunc(1) == 48 &&
		   sizeLfunc(2) == 56 && sizeof(GCupval) == 48);
#endif
  GCfunc *fn = func_newL(L, pt, tabref(parent->env));
  GCRef *puv = parent->uvptr;
  MSize i, nuv = pt->sizeuv;
  /* NOBARRIER: The GCfunc and newly allocated GCupvals are white. */
  for (i = 0; i < nuv; i++) {
    uint32_t v = proto_uv(pt)[i];
    GCupval *uv;
    if ((v & PROTO_UV_LOCAL)) {
      uv = func_emptyuv(L);
      uv->immutable = ((v / PROTO_UV_IMMUTABLE) & 1);
      uv->dhash = (uint32_t)(uintptr_t)mref(parent->pc, char) ^ (v << 24);
    } else {
      uv = &gcref(puv[v])->uv;
    }
    setgcref(fn->l.uvptr[i], obj2gco(uv));
  }
  fn->l.nupvalues = (uint8_t)nuv;
  return fn;
}

#if defined(SJ_USE_SLAB) && LJ_GC64 && LJ_TARGET_X64 && LJ_HASJIT
#include "sj_profiler.h"
/* Non-throwing slab-refill slow path for ->vm_fnew_imm_fast (nuv <= 2).
** Returns NULL ONLY on OOM so Tier-2 never side-exits on normal slab refills
** or when profiler alloc sampling is enabled. */
GCfunc *sj_func_newL_imm_slab_slow(lua_State *L, GCproto *pt, GCfuncL *parent)
{
  global_State *g = G(L);
  MSize i, nuv = pt->sizeuv;
  GCSize fsz = sizeLfunc(nuv);
  GCfunc *fn;
  GCupval *loc_uv[2] = { NULL, NULL };
  MSize nlocal = 0;
  uint32_t count;
  GCRef *puv = parent->uvptr;

  lj_assertL(nuv <= 2u, "bad sj_func_newL_imm_slab_slow nuv");
  fn = (GCfunc *)sj_slab_alloc_nothrow(g, fsz);
  if (LJ_UNLIKELY(fn == NULL))
    return NULL;
  for (i = 0; i < nuv; i++) {
    uint32_t v = proto_uv(pt)[i];
    if ((v & PROTO_UV_LOCAL)) {
      GCupval *uv = (GCupval *)sj_slab_alloc_nothrow(g, sizeof(GCupval));
      if (LJ_UNLIKELY(uv == NULL)) {
        MSize j;
        for (j = 0; j < i; j++) {
          if (loc_uv[j]) sj_slab_free_raw(g, loc_uv[j], sizeof(GCupval));
        }
        sj_slab_free_raw(g, fn, fsz);
        return NULL;
      }
      loc_uv[i] = uv;
      nlocal++;
    }
  }
  for (i = 0; i < nuv; i++) {
    uint32_t v = proto_uv(pt)[i];
    GCupval *uv;
    if ((v & PROTO_UV_LOCAL)) {
      uv = loc_uv[i];
      setgcrefr(uv->nextgc, g->gc.root);
      setgcref(g->gc.root, obj2gco(uv));
      uv->marked = curwhite(g);
      uv->gct = ~LJ_TUPVAL;
      uv->closed = 1;
      uv->immutable = ((v / PROTO_UV_IMMUTABLE) & 1);
      setnilV(&uv->tv);
      setmref(uv->v, &uv->tv);
      uv->dhash = (uint32_t)(uintptr_t)mref(parent->pc, char) ^ (v << 24);
      g->gc.total += sizeof(GCupval);
      g->gcgen.young_objs++;
    } else {
      uv = &gcref(puv[v])->uv;
    }
    setgcref(fn->l.uvptr[i], obj2gco(uv));
  }
  setgcrefr(fn->l.nextgc, g->gc.root);
  setgcref(g->gc.root, obj2gco(fn));
  fn->l.marked = curwhite(g);
  fn->l.gct = ~LJ_TFUNC;
  fn->l.ffid = FF_LUA;
  fn->l.nupvalues = (uint8_t)nuv;
  fn->l.sj_tnew_slot = 0;
  fn->l.sj_tnew_pcoffs = 0;
  setmref(fn->l.pc, proto_bc(pt));
  setgcrefr(fn->l.env, parent->env);
  count = (uint32_t)pt->flags + PROTO_CLCOUNT;
  pt->flags = (uint8_t)(count - ((count >> PROTO_CLC_BITS) & PROTO_CLCOUNT));
  g->gc.total += fsz;
  g->gcgen.young_objs++;
  if (LJ_UNLIKELY(g->sj_prof_alloc_on)) {
    size_t tot = (size_t)fsz + (size_t)nlocal * sizeof(GCupval);
    g->sj_prof_alloc_countdown -= (int64_t)tot;
    if (g->sj_prof_alloc_countdown <= 0)
      sj_prof_alloc_sample_slow(L, tot, SJ_PROF_ALLOC_FUNC);
  }
  return fn;
}
#endif
#endif

void LJ_FASTCALL lj_func_free(global_State *g, GCfunc *fn)
{
  /* Use funcproto(fn)->sizeuv for Lua closures so OOM during upvalue init
  ** (while fn->l.nupvalues is still 0) frees the exact allocated sizeLfunc! */
  MSize size = isluafunc(fn) ? sizeLfunc((MSize)funcproto(fn)->sizeuv) :
			       sizeCfunc((MSize)fn->c.nupvalues);
  lj_mem_free(g, fn, size);
}

