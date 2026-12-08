/*
** StarveJIT: DST VM Core Fast-Primitives Module (Track 13A).
**
** Accelerates 7 hot stock DST Lua core primitives directly in C using LuaJIT's
** internal GCtab/GCstr/GCfunc/GCproto structures with 100% vanilla DST
** semantics and automatic fallback to the original stock Lua function on any
** mod override, metatable, or unusual edge case.
**
** Zero modifications to DST scripts.zip.
*/

#define sj_dst_core_fast_c
#define LUA_CORE

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "luajit.h"
#include "lj_obj.h"
#include "lj_gc.h"
#include "lj_err.h"
#include "lj_char.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_func.h"
#include "lj_udata.h"
#include "lj_meta.h"
#include "lj_debug.h"
#include "lj_state.h"
#include "lj_frame.h"

/* -- Configuration & Limits ---------------------------------------------- */

#define SJ_BN_MAX_DEPTH          64
#define SJ_CLASS_SIZE_CACHE_SIZE 256
#define SJ_CLASS_SIZE_CACHE_MASK (SJ_CLASS_SIZE_CACHE_SIZE - 1u)
#define SJ_REPLICA_STR_MAX       64

/* Registry keys (unique addresses in this translation unit). */
static char sj_core_fast_ctx_key;
static char sj_core_fast_roots_key;

/* -- Per-VM Context (stored in a GCudata anchored in LUA_REGISTRYINDEX) -- */

typedef struct SJClassSizeEnt {
  const void *cls;
  uint8_t asize;
  uint8_t hbits;
  uint8_t samples;
} SJClassSizeEnt;

typedef struct SJReplicaStrEnt {
  GCstr *name;
  GCstr *s_u1;   /* "_" .. name */
  GCstr *s_u2;   /* "__" .. name */
  GCstr *s_rep;  /* name .. "_replica" */
} SJReplicaStrEnt;

#define SJ_CORE_FAST_CTX_MAGIC   0x534a434641535431ULL

typedef struct SJCoreFastCtx {
  uint64_t magic;
  GCtab *roots;
  uint32_t nroots;

  /* Interned & GC-rooted field-name strings. */
  GCstr *s_event_listeners;
  GCstr *s_event_listening;
  GCstr *s_sg;
  GCstr *s_brain;
  GCstr *s_currentstate;
  GCstr *s_events;
  GCstr *s_IsListeningForEvent;
  GCstr *s_HandleEvent;
  GCstr *s_PushEvent;
  GCstr *s_PushEvent_Internal;
  GCstr *s_OnPushEvent;
  GCstr *s_SGManager;
  GCstr *s_instances;
  GCstr *s_haveEvents;

  GCstr *s_OnStop;
  GCstr *s_children;
  GCstr *s_Stop;
  GCstr *s_underscore;

  GCstr *s_limit;
  GCstr *s_list;
  GCstr *s_onfinish;
  GCstr *s_fn;
  GCstr *s_arg;
  GCstr *s_nexttick;
  GCstr *s_id;
  GCstr *s_period;
  GCstr *s_isstatic;
  GCstr *s_attime;
  GCstr *s_GetListForTimeFromNow;
  GCstr *s_ExecutePeriodic;
  GCstr *s_Periodic;
  GCstr *s_GetTick;
  GCstr *s_GetTime;
  GCstr *s_GetTickTime;
  GCstr *s_TheSim;
  GCstr *s_toarrayornil;

  GCstr *s_enabledmods;
  GCstr *s_mods;
  GCstr *s_modname;
  GCstr *s_postinitfns;
  GCstr *s_GetMod;
  GCstr *s_GetPostInitFns;
  GCstr *s_ModManager;
  GCstr *s_ComponentPostInit;

  GCstr *s_lower_components_shadow;
  GCstr *s_components;
  GCstr *s_ReplicateComponent;
  GCstr *s_RegisterComponentActions;
  GCstr *s_actioncomponents;
  GCstr *s_actionreplica;
  GCstr *s_set;
  GCstr *s_ctor;
  GCstr *s_replica;
  GCstr *s_TheWorld;
  GCstr *s_ismastersim;
  GCstr *s_AddTag;
  GCstr *s_HasTag;
  GCstr *s_RemoveTag;

  /* Verified stock class tables & prototypes. */
  GCtab *entityscript_mt;
  GCtab *sg_mt;
  GCfunc *stock_sg_islistening_fn;
  GCtab *sg_manager;
  GCfunc *stock_sgm_onpushevent_fn;
  GCfunc *stock_brain_pushevent_fn;
  uint8_t sg_fast_ok;
  uint8_t sgm_fast_ok;
  uint8_t brain_fast_ok;

  /* Installed fast C closures (for dynamic override checks). */
  GCfunc *fn_listen_for_event;
  GCfunc *fn_remove_event_callback;
  GCfunc *fn_push_event_internal;
  GCfunc *fn_push_event;
  GCfunc *fn_push_event_immediate;
  GCfunc *fn_bn_stop;
  GCfunc *orig_bn_stop;
  GCfunc *fn_periodic_cancel;
  GCfunc *fn_sched_exec_periodic;
  GCfunc *fn_sched_exec_in_time;
  GCfunc *fn_mod_get_post_init_fns;
  GCfunc *fn_replicate_component;
  GCfunc *fn_register_component_actions;
  GCfunc *fn_add_component;

  /* Class.lua stock helpers. */
  GCproto *class_call_proto;
  uint8_t class_call_uv_c;
  uint8_t class_call_uv_props;
  uint8_t class_call_ok;
  GCfunc *class_prop_index_fn;

  /* Scheduler / Periodic stock references. */
  GCtab *periodic_mt;
  GCtab *scheduler_mt;
  GCfunc *orig_periodic_ctor;
  GCfunc *orig_periodic_call;
  GCfunc *orig_sched_getlist;
  GCfunc *orig_toarrayornil;
  uint8_t has_orig_toarrayornil;
  GCfunc *stock_gettick_fn;
  GCfunc *stock_gettime_fn;
  GCfunc *stock_getticktime_fn;
  double cached_ticktime;
  uint8_t sched_sim_fast_ok;

  /* ModManager stock references. */
  GCtab *mod_wrangler_mt;
  GCtab *mod_manager;
  GCfunc *stock_mod_getmod_fn;

  /* AddComponent / Replica / ComponentActions stock references. */
  GCfunc *orig_load_component;
  GCtab *components_cache;
  GCtab *replicatable_components;
  GCtab *replicas_cache;
  GCtab *action_component_ids;
  GCtab *mod_action_component_ids;
  GCfunc *orig_register_component_actions;
  GCfunc *orig_replicate_component;

  /* Per-class (asize, hbits) learning cache for AddComponent / Replicate. */
  SJClassSizeEnt class_size_cache[SJ_CLASS_SIZE_CACHE_SIZE];

  /* Cached replica strings ("_"..name, "__"..name, name.."_replica"). */
  SJReplicaStrEnt rep_strs[SJ_REPLICA_STR_MAX];
  uint32_t rep_str_count;
} SJCoreFastCtx;

/* -- Low-level Helpers --------------------------------------------------- */

static LJ_AINLINE SJCoreFastCtx *sj_get_ctx(lua_State *L)
{
  GCfunc *fn = curr_func(L);
  return (SJCoreFastCtx *)uddata(udataV(&fn->c.upvalue[1]));
}

/* Fallback to original stock Lua function stored in upvalue 1.
** Restores L->top to L->base + nargs and forwards all nargs arguments.
*/
static LJ_NOINLINE int sj_fallback_orig_n(lua_State *L, int nargs)
{
  L->top = L->base + nargs;
  lj_state_checkstack(L, 2);
  lua_pushvalue(L, lua_upvalueindex(1));
  lua_insert(L, 1);
  lua_call(L, nargs, LUA_MULTRET);
  return (int)(L->top - L->base);
}

static void sj_root_tv(lua_State *L, SJCoreFastCtx *ctx, cTValue *tv)
{
  TValue *slot;
  if (!tv || tvisnil(tv))
    return;
  ctx->nroots++;
  slot = lj_tab_setint(L, ctx->roots, (int32_t)ctx->nroots);
  copyTV(L, slot, tv);
  lj_gc_barriert(L, ctx->roots, tv);
}

static void sj_root_tab(lua_State *L, SJCoreFastCtx *ctx, GCtab *t)
{
  TValue tv;
  if (!t) return;
  settabV(L, &tv, t);
  sj_root_tv(L, ctx, &tv);
}

static void sj_root_func(lua_State *L, SJCoreFastCtx *ctx, GCfunc *fn)
{
  TValue tv;
  if (!fn) return;
  setfuncV(L, &tv, fn);
  sj_root_tv(L, ctx, &tv);
}

static GCstr *sj_intern_root(lua_State *L, SJCoreFastCtx *ctx,
                             const char *s, size_t len)
{
  GCstr *str = lj_str_new(L, s, len);
  TValue tv;
  setstrV(L, &tv, str);
  sj_root_tv(L, ctx, &tv);
  return str;
}

#define SJ_INTERN(L, ctx, lit) sj_intern_root((L), (ctx), (lit), sizeof(lit) - 1)

/* Fast emptiness check (fallback if !STARVEJIT). */
static LJ_AINLINE int sj_tab_is_empty(GCtab *t)
{
#ifdef STARVEJIT
  return lj_tab_isempty(t) != 0;
#else
  uint32_t i, asize = t->asize;
  if (asize > 0) {
    cTValue *arr = tvref(t->array);
    for (i = 0; i < asize; i++)
      if (!tvisnil(&arr[i])) return 0;
  }
  if (t->hmask > 0) {
    Node *node = noderef(t->node);
    for (i = 0; i <= t->hmask; i++)
      if (!tvisnil(&node[i].val)) return 0;
  }
  return 1;
#endif
}

/* Verify that tv is a stock Lua function whose chunkname ends with `filename`
** preceded by start-of-string, '@', '/', or '\\', and does NOT reside under a
** mod directory ("mods/" or "mods\\").
*/
static int sj_is_stock_lua_fn(cTValue *tv, const char *filename)
{
  GCfunc *fn;
  GCproto *pt;
  const char *cname;
  size_t clen, flen;

  if (!tv || !tvisfunc(tv))
    return 0;
  fn = funcV(tv);
  if (!isluafunc(fn))  /* guarantees fn->c.ffid == 0 (FF_LUA) */
    return 0;
  pt = funcproto(fn);
  cname = proto_chunknamestr(pt);
  if (!cname)
    return 0;
  if (strstr(cname, "mods/") != NULL || strstr(cname, "mods\\") != NULL)
    return 0;
  clen = proto_chunkname(pt)->len;
  flen = strlen(filename);
  if (clen < flen)
    return 0;
  if (memcmp(cname + clen - flen, filename, flen) != 0)
    return 0;
  if (clen > flen) {
    char prev = cname[clen - flen - 1];
    if (prev != '/' && prev != '\\' && prev != '@')
      return 0;
  }
  return 1;
}

/* Find a Lua upvalue by exact name on a Lua closure. */
static int sj_find_lua_upvalue(lua_State *L, GCfunc *fn,
                               const char *target_name,
                               TValue **out_val, uint32_t *out_idx)
{
  GCproto *pt;
  uint32_t i;
  TValue fntv;
  if (!fn || !isluafunc(fn))
    return 0;
  pt = funcproto(fn);
  setfuncV(L, &fntv, fn);
  for (i = 0; i < pt->sizeuv; i++) {
    TValue *uv_tv = NULL;
    GCobj *o = NULL;
    const char *name = lj_debug_uvnamev(&fntv, i, &uv_tv, &o);
    if (name && strcmp(name, target_name) == 0 && uv_tv) {
      if (out_val) *out_val = uv_tv;
      if (out_idx) *out_idx = i;
      return 1;
    }
  }
  return 0;
}

/* Check if table's metatable has NO __newindex metamethod. */
static LJ_AINLINE int sj_mt_has_no_newindex(global_State *g, GCtab *mt)
{
  cTValue *v;
  if (!mt) return 1;
  if (mt->nomm & (1u << MM_newindex)) return 1;
  v = lj_tab_getstr(mt, mmname_str(g, MM_newindex));
  return (!v || tvisnil(v));
}

/* Check if a missing raw string field `key` on `t` is guaranteed to read as
** nil in Lua (either no metatable, no __index, or self-indexed class table
** where mt[key] == nil).
*/
static LJ_AINLINE int sj_mt_allows_raw_nil_read(global_State *g, GCtab *t,
                                                const GCstr *key)
{
  GCtab *mt = tabref(t->metatable);
  cTValue *idx_mm;
  if (!mt) return 1;
  if (mt->nomm & (1u << MM_index)) return 1;
  idx_mm = lj_tab_getstr(mt, mmname_str(g, MM_index));
  if (!idx_mm || tvisnil(idx_mm)) return 1;
  if (tvistab(idx_mm) && tabV(idx_mm) == mt) {
    cTValue *mv = lj_tab_getstr(mt, key);
    return (!mv || tvisnil(mv));
  }
  return 0;
}

/* Check if `t[key]` can be safely read AND written raw when absent. */
static LJ_AINLINE int sj_mt_allows_raw_rw(global_State *g, GCtab *t,
                                          const GCstr *key)
{
  GCtab *mt = tabref(t->metatable);
  if (!mt) return 1;
  if (!sj_mt_has_no_newindex(g, mt)) return 0;
  return sj_mt_allows_raw_nil_read(g, t, key);
}

/* Resolve a string field on `t` following __index table chains and stock
** class.lua property __index without invoking arbitrary Lua functions.
** Returns: 1 = resolved (*out set, may be nil), 0 = needs Lua lua_getfield.
*/
static int sj_resolve_field(lua_State *L, const SJCoreFastCtx *ctx,
                            GCtab *t, const GCstr *key, TValue *out)
{
  global_State *g = G(L);
  GCstr *mm_idx = mmname_str(g, MM_index);
  int hop;
  GCtab *cur = t;

  for (hop = 0; hop < 8; hop++) {
    cTValue *v = lj_tab_getstr(cur, key);
    GCtab *mt;
    cTValue *idx_mm;
    if (v && !tvisnil(v)) {
      copyTV(L, out, v);
      return 1;
    }
    mt = tabref(cur->metatable);
    if (!mt) {
      setnilV(out);
      return 1;
    }
    if (mt->nomm & (1u << MM_index)) {
      setnilV(out);
      return 1;
    }
    idx_mm = lj_tab_getstr(mt, mm_idx);
    if (!idx_mm || tvisnil(idx_mm)) {
      setnilV(out);
      return 1;
    }
    if (tvistab(idx_mm)) {
      GCtab *next_t = tabV(idx_mm);
      if (next_t == mt) {
        /* Common single-level self-indexed Class table. */
        v = lj_tab_getstr(mt, key);
        if (v && !tvisnil(v)) {
          copyTV(L, out, v);
        } else {
          setnilV(out);
        }
        return 1;
      }
      cur = next_t;
      continue;
    }
    /* Stock class.lua:28 property __index(t, k). */
    if (ctx->class_prop_index_fn && tvisfunc(idx_mm) &&
        funcV(idx_mm) == ctx->class_prop_index_fn) {
      cTValue *u = lj_tab_getstr(cur, ctx->s_underscore);
      if (u && tvistab(u) && tabref(tabV(u)->metatable) == NULL) {
        cTValue *p = lj_tab_getstr(tabV(u), key);
        if (p && !tvisnil(p)) {
          if (tvistab(p) && tabref(tabV(p)->metatable) == NULL) {
            cTValue *p1 = lj_tab_getint(tabV(p), 1);
            if (p1 && !tvisnil(p1)) copyTV(L, out, p1);
            else setnilV(out);
            return 1;
          }
          return 0;
        }
        v = lj_tab_getstr(mt, key);
        if (v && !tvisnil(v)) copyTV(L, out, v);
        else setnilV(out);
        return 1;
      }
      return 0;
    }
    return 0;
  }
  return 0;
}

/* Check if `t[key]` resolves directly to `expected_fn` (without running Lua). */
static LJ_AINLINE int sj_method_is(lua_State *L, const SJCoreFastCtx *ctx,
                                   GCtab *t, const GCstr *key,
                                   const GCfunc *expected_fn)
{
  cTValue *v;
  GCtab *mt;
  cTValue *idx_mm;
  if (!expected_fn) return 0;
  v = lj_tab_getstr(t, key);
  if (v && !tvisnil(v))
    return tvisfunc(v) && funcV(v) == expected_fn;
  mt = tabref(t->metatable);
  if (!mt) return 0;
  idx_mm = lj_tab_getstr(mt, mmname_str(G(L), MM_index));
  if (idx_mm && tvistab(idx_mm) && tabV(idx_mm) == mt) {
    v = lj_tab_getstr(mt, key);
    return (v && tvisfunc(v) && funcV(v) == expected_fn);
  }
  if (ctx->class_prop_index_fn && idx_mm && tvisfunc(idx_mm) &&
      funcV(idx_mm) == ctx->class_prop_index_fn) {
    TValue res;
    if (sj_resolve_field(L, ctx, t, key, &res))
      return tvisfunc(&res) && funcV(&res) == expected_fn;
  }
  return 0;
}

static LJ_AINLINE int sj_is_nan(cTValue *tv)
{
  return tvisnum(tv) && (numV(tv) != numV(tv));
}

static LJ_AINLINE GCtab *sj_global_tab(lua_State *L)
{
  return tabref(L->env);
}

static LJ_AINLINE cTValue *sj_global_getstr(lua_State *L, const GCstr *key)
{
  return lj_tab_getstr(sj_global_tab(L), key);
}

static LJ_AINLINE void sj_tab_setstr_tv(lua_State *L, GCtab *t,
                                        const GCstr *key, cTValue *val)
{
  TValue *dst = lj_tab_setstr(L, t, key);
  copyTV(L, dst, val);
  if (!tvisnil(val))
    lj_gc_barriert(L, t, val);
}

static LJ_AINLINE void sj_tab_setstr_tab(lua_State *L, GCtab *t,
                                         const GCstr *key, GCtab *val)
{
  TValue *dst = lj_tab_setstr(L, t, key);
  settabV(L, dst, val);
  lj_gc_objbarriert(L, t, val);
}

/* ========================================================================
** PRIMITIVE 1: EntityScript.ListenForEvent(self, event, fn, source)
**   scripts/entityscript.lua:1198-1229
** ======================================================================== */

/* Pre-validate one side of AddListener(holder[field], event, inst, fn)
** without performing any mutations. Returns 1 if safe for C fast path.
*/
static int sj_listen_validate_side(lua_State *L, GCtab *holder,
                                   const GCstr *field,
                                   cTValue *event_tv, cTValue *inst_tv)
{
  global_State *g = G(L);
  cTValue *map_tv = lj_tab_getstr(holder, field);
  GCtab *map_t;
  cTValue *listeners_tv;
  cTValue *fns_tv;

  if (!map_tv || tvisnil(map_tv)) {
    return sj_mt_allows_raw_rw(g, holder, field);
  }
  if (tvisfalse(map_tv)) {
    return sj_mt_has_no_newindex(g, tabref(holder->metatable));
  }
  if (!tvistab(map_tv))
    return 0;
  map_t = tabV(map_tv);
  if (tabref(map_t->metatable) != NULL)
    return 0;

  listeners_tv = lj_tab_get(L, map_t, event_tv);
  if (!listeners_tv || !tvistruecond(listeners_tv))
    return 1;
  if (!tvistab(listeners_tv) || tabref(tabV(listeners_tv)->metatable) != NULL)
    return 0;

  fns_tv = lj_tab_get(L, tabV(listeners_tv), inst_tv);
  if (!fns_tv || !tvistruecond(fns_tv))
    return 1;
  if (!tvistab(fns_tv) || tabref(tabV(fns_tv)->metatable) != NULL)
    return 0;

  return 1;
}

static void sj_add_listener_fast(lua_State *L, GCtab *holder,
                                 const GCstr *field,
                                 cTValue *event_tv, cTValue *inst_tv,
                                 cTValue *fn_tv)
{
  cTValue *map_tv = lj_tab_getstr(holder, field);
  GCtab *map_t;
  cTValue *listeners_tv;
  GCtab *listeners_t;
  cTValue *fns_tv;
  GCtab *fns_t;

  if (map_tv && tvistruecond(map_tv)) {
    map_t = tabV(map_tv);
  } else {
    map_t = lj_tab_new(L, 0, 2);
    sj_tab_setstr_tab(L, holder, field, map_t);
  }

  listeners_tv = lj_tab_get(L, map_t, event_tv);
  if (listeners_tv && tvistruecond(listeners_tv)) {
    listeners_t = tabV(listeners_tv);
  } else {
    TValue *slot;
    listeners_t = lj_tab_new(L, 0, 1);  /* 2-slot hash */
    slot = lj_tab_set(L, map_t, event_tv);
    settabV(L, slot, listeners_t);
    lj_gc_objbarriert(L, map_t, listeners_t);
  }

  fns_tv = lj_tab_get(L, listeners_t, inst_tv);
  if (fns_tv && tvistruecond(fns_tv)) {
    MSize len;
    TValue *slot;
    fns_t = tabV(fns_tv);
    len = lj_tab_len(fns_t);
    slot = lj_tab_setint(L, fns_t, (int32_t)(len + 1));
    copyTV(L, slot, fn_tv);
    if (!tvisnil(fn_tv))
      lj_gc_barriert(L, fns_t, fn_tv);
  } else {
    TValue *slot;
    /* Colocated 1-slot array (asize=2 allocates slots 0..1). */
    fns_t = lj_tab_new(L, 2, 0);
    if (!tvisnil(fn_tv)) {
      TValue *a1 = arrayslot(fns_t, 1);
      copyTV(L, a1, fn_tv);
      lj_gc_barriert(L, fns_t, fn_tv);
    }
    slot = lj_tab_set(L, listeners_t, inst_tv);
    settabV(L, slot, fns_t);
    lj_gc_objbarriert(L, listeners_t, fns_t);
  }
}

static int sj_es_listen_for_event(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  cTValue *self_tv, *event_tv, *fn_tv, *source_tv;
  GCtab *self_t, *source_t;

  if (LJ_UNLIKELY(nargs < 2))
    return sj_fallback_orig_n(L, nargs);

  self_tv = &L->base[0];
  event_tv = &L->base[1];
  fn_tv = (nargs >= 3) ? &L->base[2] : niltv(L);
  source_tv = (nargs >= 4 && tvistruecond(&L->base[3])) ? &L->base[3] : self_tv;

  if (LJ_UNLIKELY(!tvistab(self_tv) || !tvistab(source_tv) ||
                  tvisnil(event_tv) || sj_is_nan(event_tv)))
    return sj_fallback_orig_n(L, nargs);

  self_t = tabV(self_tv);
  source_t = tabV(source_tv);

  /* Validate BOTH sides before mutating anything for 100% atomic fallback. */
  if (LJ_UNLIKELY(!sj_listen_validate_side(L, source_t, ctx->s_event_listeners,
                                           event_tv, self_tv) ||
                  !sj_listen_validate_side(L, self_t, ctx->s_event_listening,
                                           event_tv, source_tv)))
    return sj_fallback_orig_n(L, nargs);

  sj_add_listener_fast(L, source_t, ctx->s_event_listeners,
                       event_tv, self_tv, fn_tv);
  sj_add_listener_fast(L, self_t, ctx->s_event_listening,
                       event_tv, source_tv, fn_tv);

  lj_gc_check(L);
  return 0;
}

/* ========================================================================
** PRIMITIVE 2: EntityScript.RemoveEventCallback(self, event, fn, source)
**   scripts/entityscript.lua:1231-1256 & scripts/util.lua:238-246
** ======================================================================== */

/* Validate one side of RemoveListener without mutating.
** Also verifies listener_fns (if present) is a dense array in t->array with
** no holes so our C RemoveByValue matches Lua table.remove 100%.
*/
static int sj_remove_validate_side(lua_State *L, GCtab *holder,
                                   const GCstr *field,
                                   cTValue *event_tv, cTValue *inst_tv)
{
  global_State *g = G(L);
  cTValue *map_tv = lj_tab_getstr(holder, field);
  GCtab *map_t;
  cTValue *listeners_tv;
  cTValue *fns_tv;
  GCtab *fns_t;
  MSize len, i;

  if (!map_tv || tvisnil(map_tv))
    return sj_mt_allows_raw_nil_read(g, holder, field);
  if (tvisfalse(map_tv))
    return 1;
  if (!tvistab(map_tv))
    return 0;
  map_t = tabV(map_tv);
  if (tabref(map_t->metatable) != NULL)
    return 0;

  if (tvisnil(event_tv))
    return 1;
  listeners_tv = lj_tab_get(L, map_t, event_tv);
  if (!listeners_tv || !tvistruecond(listeners_tv))
    return 1;
  if (!tvistab(listeners_tv) || tabref(tabV(listeners_tv)->metatable) != NULL)
    return 0;

  fns_tv = lj_tab_get(L, tabV(listeners_tv), inst_tv);
  if (!fns_tv || !tvistruecond(fns_tv))
    return 1;
  if (!tvistab(fns_tv) || tabref(tabV(fns_tv)->metatable) != NULL)
    return 0;

  fns_t = tabV(fns_tv);
  len = lj_tab_len(fns_t);
  if (len >= fns_t->asize)
    return 0;  /* Hash-spilled array: fallback to Lua. */
  if (len > 0) {
    cTValue *arr = tvref(fns_t->array);
    for (i = 1; i <= len; i++) {
      if (tvisnil(&arr[i]))
        return 0;  /* Hole inside 1..#t: fallback to Lua. */
    }
  }
  return 1;
}

static void sj_remove_listener_fast(lua_State *L, GCtab *holder,
                                    const GCstr *field,
                                    cTValue *event_tv, cTValue *inst_tv,
                                    const GCfunc *fn_obj)
{
  cTValue *map_tv = lj_tab_getstr(holder, field);
  GCtab *map_t;
  cTValue *listeners_tv;
  GCtab *listeners_t;
  cTValue *fns_tv;

  if (!map_tv || !tvistruecond(map_tv) || tvisnil(event_tv))
    return;
  map_t = tabV(map_tv);
  listeners_tv = lj_tab_get(L, map_t, event_tv);
  if (!listeners_tv || !tvistruecond(listeners_tv))
    return;
  listeners_t = tabV(listeners_tv);

  fns_tv = lj_tab_get(L, listeners_t, inst_tv);
  if (fns_tv && tvistruecond(fns_tv)) {
    GCtab *fns_t = tabV(fns_tv);
    int32_t cur_len = (int32_t)lj_tab_len(fns_t);
    if (cur_len > 0) {
      TValue *arr = tvref(fns_t->array);
      int32_t i;
      /* Exact RemoveByValue: removes ALL occurrences from #t down to 1. */
      for (i = cur_len; i >= 1; i--) {
        if (tvisfunc(&arr[i]) && funcV(&arr[i]) == fn_obj) {
          if (i < cur_len) {
            memmove(&arr[i], &arr[i + 1],
                    (size_t)(cur_len - i) * sizeof(TValue));
          }
          setnilV(&arr[cur_len]);
          cur_len--;
        }
      }
    }
    if (sj_tab_is_empty(fns_t)) {
      TValue *slot = lj_tab_set(L, listeners_t, inst_tv);
      setnilV(slot);
    }
  }

  if (sj_tab_is_empty(listeners_t)) {
    TValue *slot = lj_tab_set(L, map_t, event_tv);
    setnilV(slot);
  }
}

static int sj_es_remove_event_callback(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  cTValue *self_tv, *event_tv, *fn_tv, *source_tv;
  GCtab *self_t, *source_t;
  const GCfunc *fn_obj;

  /* Exact assert(type(fn) == "function") -> fallback to orig on failure! */
  if (LJ_UNLIKELY(nargs < 3 || !tvisfunc(&L->base[2])))
    return sj_fallback_orig_n(L, nargs);

  self_tv = &L->base[0];
  event_tv = &L->base[1];
  fn_tv = &L->base[2];
  source_tv = (nargs >= 4 && tvistruecond(&L->base[3])) ? &L->base[3] : self_tv;

  if (LJ_UNLIKELY(!tvistab(self_tv) || !tvistab(source_tv) ||
                  sj_is_nan(event_tv)))
    return sj_fallback_orig_n(L, nargs);

  self_t = tabV(self_tv);
  source_t = tabV(source_tv);

  if (LJ_UNLIKELY(!sj_remove_validate_side(L, source_t, ctx->s_event_listeners,
                                           event_tv, self_tv) ||
                  !sj_remove_validate_side(L, self_t, ctx->s_event_listening,
                                           event_tv, source_tv)))
    return sj_fallback_orig_n(L, nargs);

  fn_obj = funcV(fn_tv);
  sj_remove_listener_fast(L, source_t, ctx->s_event_listeners,
                          event_tv, self_tv, fn_obj);
  sj_remove_listener_fast(L, self_t, ctx->s_event_listening,
                          event_tv, source_tv, fn_obj);
  return 0;
}

/* ========================================================================
** PRIMITIVE 3: EntityScript.PushEvent_Internal / PushEvent / PushEventImmediate
**   scripts/entityscript.lua:1312-1349
**   scripts/stategraph.lua:39-45, 401-403
**   scripts/brain.lua:261-267
** ======================================================================== */

/* Push all callbacks from a plain fns array (ipairs) onto L's stack.
** Returns 1 on success, 0 if fns is not a plain table.
*/
static int sj_push_fns_ipairs(lua_State *L, cTValue *fns_tv)
{
  GCtab *fns;
  uint32_t idx;
  if (!tvistab(fns_tv) || tabref(tabV(fns_tv)->metatable) != NULL)
    return 0;
  fns = tabV(fns_tv);
  for (idx = 1; ; idx++) {
    cTValue *v = (idx < fns->asize)
      ? arrayslot(fns, idx)
      : (fns->hmask ? lj_tab_getinth(fns, (int32_t)idx) : NULL);
    if (!v || tvisnil(v))
      break;
    lj_state_checkstack(L, 4);
    copyTV(L, L->top, v);
    L->top++;
  }
  return 1;
}

/* Helper: push L->base[idx] (or nil if idx >= nargs) onto stack. */
static LJ_AINLINE void sj_push_arg_or_nil(lua_State *L, int nargs, int idx)
{
  if (idx < nargs) {
    copyTV(L, L->top, &L->base[idx]);
  } else {
    setnilV(L->top);
  }
  L->top++;
}

/* Helper: fetch self.<field> onto stack top; returns 1 if truthy, 0 if falsy.
** Fast-paths raw plain access when possible.
*/
static int sj_push_self_field_if_truthy(lua_State *L, const GCstr *field,
                                        const char *field_cstr)
{
  GCtab *self_t = tabV(&L->base[0]);
  cTValue *v = lj_tab_getstr(self_t, field);
  if (v && !tvisnil(v)) {
    if (!tvistruecond(v))
      return 0;
    lj_state_checkstack(L, 4);
    copyTV(L, L->top, v);
    L->top++;
    return 1;
  }
  if (sj_mt_allows_raw_nil_read(G(L), self_t, field))
    return 0;
  lj_state_checkstack(L, 4);
  lua_getfield(L, 1, field_cstr);
  if (!tvistruecond(L->top - 1)) {
    L->top--;
    return 0;
  }
  return 1;
}

static int sj_push_event_core(lua_State *L, SJCoreFastCtx *ctx,
                              int nargs, int immediate)
{
  GCtab *self_t;
  cTValue *el_tv;

  if (LJ_UNLIKELY(nargs < 1 || !tvistab(&L->base[0])))
    return sj_fallback_orig_n(L, nargs);

  self_t = tabV(&L->base[0]);

  /* --- Part 1: self.event_listeners --- */
  el_tv = lj_tab_getstr(self_t, ctx->s_event_listeners);
  if (!el_tv || tvisnil(el_tv)) {
    if (LJ_UNLIKELY(!sj_mt_allows_raw_nil_read(G(L), self_t,
                                               ctx->s_event_listeners)))
      return sj_fallback_orig_n(L, nargs);
  } else if (tvistruecond(el_tv)) {
    GCtab *el_t;
    if (LJ_UNLIKELY(!tvistab(el_tv) || tabref(tabV(el_tv)->metatable) != NULL))
      return sj_fallback_orig_n(L, nargs);
    el_t = tabV(el_tv);

    if (nargs >= 2 && !tvisnil(&L->base[1])) {
      cTValue *listeners_tv = lj_tab_get(L, el_t, &L->base[1]);
      if (listeners_tv && tvistruecond(listeners_tv)) {
        GCtab *listeners_t;
        int base_cb, ncb, i;
        uint32_t k;

        if (LJ_UNLIKELY(!tvistab(listeners_tv) ||
                        tabref(tabV(listeners_tv)->metatable) != NULL))
          return sj_fallback_orig_n(L, nargs);
        listeners_t = tabV(listeners_tv);

        /* Snapshot ALL callbacks directly onto Lua stack (100% GC-rooted!). */
        base_cb = (int)(L->top - L->base);
        if (listeners_t->asize > 0) {
          for (k = 0; k < listeners_t->asize; k++) {
            cTValue *fv = arrayslot(listeners_t, k);
            if (!tvisnil(fv)) {
              if (LJ_UNLIKELY(!sj_push_fns_ipairs(L, fv)))
                return sj_fallback_orig_n(L, nargs);
            }
          }
        }
#if LJ_GC64
        if (sj_tab_is_shaped(listeners_t)) {
          SJShape *sh = sj_tab_shape(listeners_t);
          TValue *slots = tvref(listeners_t->array);
          uint32_t nk = sh->nkeys;
          for (k = 0; k < nk; k++) {
            cTValue *fv = &slots[k];
            if (!tvisnil(fv)) {
              if (LJ_UNLIKELY(!sj_push_fns_ipairs(L, fv)))
                return sj_fallback_orig_n(L, nargs);
            }
          }
        } else
#endif
        if (listeners_t->hmask > 0) {
          Node *node = noderef(listeners_t->node);
          uint32_t hmask = listeners_t->hmask;
          for (k = 0; k <= hmask; k++) {
            cTValue *fv = &node[k].val;
            if (!tvisnil(fv)) {
              if (LJ_UNLIKELY(!sj_push_fns_ipairs(L, fv)))
                return sj_fallback_orig_n(L, nargs);
            }
          }
        }

        ncb = (int)(L->top - L->base) - base_cb;
        for (i = 0; i < ncb; i++) {
          lj_state_checkstack(L, 4);
          copyTV(L, L->top, &L->base[base_cb + i]);
          L->top++;
          copyTV(L, L->top, &L->base[0]);  /* self */
          L->top++;
          sj_push_arg_or_nil(L, nargs, 2); /* data */
          lua_call(L, 2, 0);
        }
        L->top = L->base + base_cb;
      }
    }
  }

  /* --- Part 2: self.sg (re-read AFTER callbacks!) --- */
  if (sj_push_self_field_if_truthy(L, ctx->s_sg, "sg")) {
    int sg_slot = (int)(L->top - L->base) - 1;
    if (immediate) {
      /* self.sg:HandleEvent(event, data) */
      lj_state_checkstack(L, 5);
      lua_getfield(L, sg_slot + 1, "HandleEvent");
      copyTV(L, L->top, &L->base[sg_slot]);
      L->top++;
      sj_push_arg_or_nil(L, nargs, 1); /* event */
      sj_push_arg_or_nil(L, nargs, 2); /* data */
      lua_call(L, 3, 0);
      L->top = L->base + sg_slot;
    } else {
      int fast_handled = 0;
      cTValue *sg_tv = &L->base[sg_slot];

      if (ctx->sg_fast_ok && tvistab(sg_tv)) {
        GCtab *sg = tabV(sg_tv);
        cTValue *raw_isl = lj_tab_getstr(sg, ctx->s_IsListeningForEvent);
        cTValue *mt_isl;
        if ((!raw_isl || tvisnil(raw_isl)) &&
            tabref(sg->metatable) == ctx->sg_mt &&
            (mt_isl = lj_tab_getstr(ctx->sg_mt, ctx->s_IsListeningForEvent)) != NULL &&
            tvisfunc(mt_isl) && funcV(mt_isl) == ctx->stock_sg_islistening_fn) {
          cTValue *cs_tv = lj_tab_getstr(sg, ctx->s_currentstate);
          cTValue *sgdef_tv = lj_tab_getstr(sg, ctx->s_sg);
          if (cs_tv && tvistab(cs_tv) && sgdef_tv && tvistab(sgdef_tv)) {
            cTValue *cs_ev_tv = lj_tab_getstr(tabV(cs_tv), ctx->s_events);
            cTValue *sg_ev_tv = lj_tab_getstr(tabV(sgdef_tv), ctx->s_events);
            if (cs_ev_tv && tvistab(cs_ev_tv) &&
                tabref(tabV(cs_ev_tv)->metatable) == NULL &&
                sg_ev_tv && tvistab(sg_ev_tv) &&
                tabref(tabV(sg_ev_tv)->metatable) == NULL) {
              int listening = 0;
              fast_handled = 1;
              if (nargs >= 2 && !tvisnil(&L->base[1])) {
                cTValue *ev = &L->base[1];
                cTValue *v1 = lj_tab_get(L, tabV(cs_ev_tv), ev);
                if (v1 && !tvisnil(v1)) {
                  listening = 1;
                } else {
                  cTValue *v2 = lj_tab_get(L, tabV(sg_ev_tv), ev);
                  if (v2 && !tvisnil(v2))
                    listening = 1;
                }
              }
              if (listening) {
                int onpush = -1;
                /* Fast-path stock SGManager:OnPushEvent(sg) if unmodified. */
                if (ctx->sgm_fast_ok) {
                  cTValue *sgm_tv = sj_global_getstr(L, ctx->s_SGManager);
                  if (sgm_tv && tvistab(sgm_tv)) {
                    GCtab *sgm = tabV(sgm_tv);
                    if (sj_method_is(L, ctx, sgm, ctx->s_OnPushEvent,
                                     ctx->stock_sgm_onpushevent_fn)) {
                      cTValue *insts_tv = lj_tab_getstr(sgm, ctx->s_instances);
                      cTValue *hev_tv = lj_tab_getstr(sgm, ctx->s_haveEvents);
                      if (insts_tv && tvistab(insts_tv) &&
                          tabref(tabV(insts_tv)->metatable) == NULL &&
                          hev_tv && tvistab(hev_tv) &&
                          tabref(tabV(hev_tv)->metatable) == NULL) {
                        cTValue *in_sgm = lj_tab_get(L, tabV(insts_tv), sg_tv);
                        if (in_sgm && tvistruecond(in_sgm)) {
                          TValue *he_slot = lj_tab_set(L, tabV(hev_tv), sg_tv);
                          setboolV(he_slot, 1);
                          onpush = 1;
                        } else {
                          onpush = 0;
                        }
                      }
                    }
                  }
                }
                if (onpush < 0) {
                  /* Slow path for SGManager:OnPushEvent(self.sg). */
                  lj_state_checkstack(L, 5);
                  lua_getfield(L, LUA_GLOBALSINDEX, "SGManager");
                  lua_getfield(L, -1, "OnPushEvent");
                  lua_insert(L, -2);  /* fn, SGManager */
                  copyTV(L, L->top, &L->base[sg_slot]);
                  L->top++;
                  lua_call(L, 2, 1);
                  onpush = tvistruecond(L->top - 1) ? 1 : 0;
                  L->top--;
                }
                if (onpush) {
                  /* Re-read self.sg in case OnPushEvent mutated it. */
                  L->top = L->base + sg_slot;
                  if (sj_push_self_field_if_truthy(L, ctx->s_sg, "sg")) {
                    lj_state_checkstack(L, 5);
                    lua_getfield(L, sg_slot + 1, "PushEvent");
                    copyTV(L, L->top, &L->base[sg_slot]);
                    L->top++;
                    sj_push_arg_or_nil(L, nargs, 1); /* event */
                    sj_push_arg_or_nil(L, nargs, 2); /* data */
                    lua_call(L, 3, 0);
                  }
                }
              }
            }
          }
        }
      }

      if (!fast_handled) {
        int is_list;
        /* Exact Lua: self.sg:IsListeningForEvent(event) and SGManager:OnPushEvent(self.sg) */
        lj_state_checkstack(L, 5);
        lua_getfield(L, sg_slot + 1, "IsListeningForEvent");
        copyTV(L, L->top, &L->base[sg_slot]);
        L->top++;
        sj_push_arg_or_nil(L, nargs, 1);
        lua_call(L, 2, 1);
        is_list = tvistruecond(L->top - 1) ? 1 : 0;
        L->top--;
        if (is_list) {
          int onpush;
          lj_state_checkstack(L, 6);
          lua_getfield(L, LUA_GLOBALSINDEX, "SGManager");
          lua_getfield(L, -1, "OnPushEvent");
          lua_insert(L, -2);
          lua_getfield(L, 1, "sg");
          lua_call(L, 2, 1);
          onpush = tvistruecond(L->top - 1) ? 1 : 0;
          L->top--;
          if (onpush) {
            lj_state_checkstack(L, 6);
            lua_getfield(L, 1, "sg");
            lua_getfield(L, -1, "PushEvent");
            lua_insert(L, -2);
            sj_push_arg_or_nil(L, nargs, 1);
            sj_push_arg_or_nil(L, nargs, 2);
            lua_call(L, 3, 0);
          }
        }
      }
      L->top = L->base + sg_slot;
    }
  }

  /* --- Part 3: self.brain (re-read AFTER sg!) --- */
  if (sj_push_self_field_if_truthy(L, ctx->s_brain, "brain")) {
    int br_slot = (int)(L->top - L->base) - 1;
    cTValue *br_tv = &L->base[br_slot];
    int fast_handled = 0;

    if (ctx->brain_fast_ok && tvistab(br_tv)) {
      GCtab *br = tabV(br_tv);
      if (sj_method_is(L, ctx, br, ctx->s_PushEvent,
                       ctx->stock_brain_pushevent_fn)) {
        cTValue *ev_tv = lj_tab_getstr(br, ctx->s_events);
        if (ev_tv && tvistab(ev_tv) && tabref(tabV(ev_tv)->metatable) == NULL) {
          cTValue *handler = (nargs >= 2 && !tvisnil(&L->base[1]))
            ? lj_tab_get(L, tabV(ev_tv), &L->base[1]) : NULL;
          fast_handled = 1;
          if (handler && tvistruecond(handler)) {
            lj_state_checkstack(L, 3);
            copyTV(L, L->top, handler);
            L->top++;
            sj_push_arg_or_nil(L, nargs, 2); /* data */
            lua_call(L, 1, 0);
          }
        }
      }
    }

    if (!fast_handled) {
      lj_state_checkstack(L, 5);
      lua_getfield(L, br_slot + 1, "PushEvent");
      copyTV(L, L->top, &L->base[br_slot]);
      L->top++;
      sj_push_arg_or_nil(L, nargs, 1);
      sj_push_arg_or_nil(L, nargs, 2);
      lua_call(L, 3, 0);
    }
    L->top = L->base + br_slot;
  }

  return 0;
}

static int sj_es_push_event_internal(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  int immediate = (nargs >= 4 && tvistruecond(&L->base[3])) ? 1 : 0;
  return sj_push_event_core(L, ctx, nargs, immediate);
}

static int sj_es_push_event(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  if (LJ_UNLIKELY(nargs < 1 || !tvistab(&L->base[0]) ||
                  !sj_method_is(L, ctx, tabV(&L->base[0]),
                                ctx->s_PushEvent_Internal,
                                ctx->fn_push_event_internal)))
    return sj_fallback_orig_n(L, nargs);
  return sj_push_event_core(L, ctx, nargs, 0);
}

static int sj_es_push_event_immediate(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  if (LJ_UNLIKELY(nargs < 1 || !tvistab(&L->base[0]) ||
                  !sj_method_is(L, ctx, tabV(&L->base[0]),
                                ctx->s_PushEvent_Internal,
                                ctx->fn_push_event_internal)))
    return sj_fallback_orig_n(L, nargs);
  return sj_push_event_core(L, ctx, nargs, 1);
}

/* ========================================================================
** PRIMITIVE 4: BehaviourNode.Stop(self)
**   scripts/behaviourtree.lua:182-191
** ======================================================================== */

static void sj_bn_stop_rec(lua_State *L, const SJCoreFastCtx *ctx,
                           int node_slot, int depth)
{
  GCtab *node_t;
  TValue onstop_tv;
  TValue ch_tv;
  int resolved;

  if (LJ_UNLIKELY(depth >= SJ_BN_MAX_DEPTH || !tvistab(&L->base[node_slot]))) {
    lj_state_checkstack(L, 3);
    setfuncV(L, L->top, ctx->orig_bn_stop);
    L->top++;
    copyTV(L, L->top, &L->base[node_slot]);
    L->top++;
    lua_call(L, 1, 0);
    return;
  }

  node_t = tabV(&L->base[node_slot]);

  /* 1. if self.OnStop then self:OnStop() end */
  resolved = sj_resolve_field(L, ctx, node_t, ctx->s_OnStop, &onstop_tv);
  if (resolved) {
    if (tvistruecond(&onstop_tv)) {
      lj_state_checkstack(L, 3);
      copyTV(L, L->top, &onstop_tv);
      L->top++;
      copyTV(L, L->top, &L->base[node_slot]);
      L->top++;
      lua_call(L, 1, 0);
    }
  } else {
    lj_state_checkstack(L, 3);
    lua_getfield(L, node_slot + 1, "OnStop");
    if (tvistruecond(L->top - 1)) {
      copyTV(L, L->top, &L->base[node_slot]);
      L->top++;
      lua_call(L, 1, 0);
    } else {
      L->top--;
    }
  }

  /* 2. Re-read node (in case OnStop mutated it) and check self.children. */
  node_t = tabV(&L->base[node_slot]);
  resolved = sj_resolve_field(L, ctx, node_t, ctx->s_children, &ch_tv);
  if (!resolved) {
    lj_state_checkstack(L, 3);
    lua_getfield(L, node_slot + 1, "children");
    copyTV(L, &ch_tv, L->top - 1);
    L->top--;
  }

  if (!tvistruecond(&ch_tv))
    return;

  if (LJ_LIKELY(tvistab(&ch_tv) && tabref(tabV(&ch_tv)->metatable) == NULL)) {
    int ch_slot;
    uint32_t idx;
    lj_state_checkstack(L, 6);
    ch_slot = (int)(L->top - L->base);
    copyTV(L, L->top, &ch_tv);
    L->top++;

    for (idx = 1; ; idx++) {
      GCtab *ch = tabV(&L->base[ch_slot]);
      cTValue *child_tv = (idx < ch->asize)
        ? arrayslot(ch, idx)
        : (ch->hmask ? lj_tab_getinth(ch, (int32_t)idx) : NULL);
      int child_slot;
      TValue stop_fn_tv;
      if (!child_tv || tvisnil(child_tv))
        break;

      lj_state_checkstack(L, 6);
      child_slot = ch_slot + 1;
      copyTV(L, L->top, child_tv);
      L->top++;

      if (tvistab(&L->base[child_slot]) &&
          sj_resolve_field(L, ctx, tabV(&L->base[child_slot]),
                           ctx->s_Stop, &stop_fn_tv) &&
          tvisfunc(&stop_fn_tv) &&
          (funcV(&stop_fn_tv) == ctx->fn_bn_stop ||
           funcV(&stop_fn_tv) == ctx->orig_bn_stop)) {
        sj_bn_stop_rec(L, ctx, child_slot, depth + 1);
      } else {
        lj_state_checkstack(L, 3);
        lua_getfield(L, child_slot + 1, "Stop");
        copyTV(L, L->top, &L->base[child_slot]);
        L->top++;
        lua_call(L, 1, 0);
      }
      L->top = L->base + ch_slot + 1;
    }
    L->top = L->base + ch_slot;
  } else {
    /* Non-plain children table (e.g. custom metatable): ipairs via Lua API. */
    int ch_slot;
    lua_Integer idx;
    lj_state_checkstack(L, 6);
    ch_slot = (int)(L->top - L->base);
    copyTV(L, L->top, &ch_tv);
    L->top++;
    for (idx = 1; ; idx++) {
      int child_slot;
      lj_state_checkstack(L, 5);
      lua_pushinteger(L, idx);
      lua_gettable(L, ch_slot + 1);
      if (tvisnil(L->top - 1)) {
        L->top--;
        break;
      }
      child_slot = ch_slot + 1;
      lua_getfield(L, child_slot + 1, "Stop");
      copyTV(L, L->top, &L->base[child_slot]);
      L->top++;
      lua_call(L, 1, 0);
      L->top = L->base + ch_slot + 1;
    }
    L->top = L->base + ch_slot;
  }
}

static int sj_bn_stop(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  if (LJ_UNLIKELY(nargs < 1 || !tvistab(&L->base[0])))
    return sj_fallback_orig_n(L, nargs);
  sj_bn_stop_rec(L, ctx, 0, 0);
  return 0;
}

/* ========================================================================
** PRIMITIVE 5: Periodic.Cancel + Scheduler.ExecutePeriodic / ExecuteInTime
**   scripts/scheduler.lua:45-75, 276-301
** ======================================================================== */

static int sj_periodic_cancel(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  global_State *g = G(L);
  int nargs = (int)(L->top - L->base);
  GCtab *self_t;
  GCtab *mt;
  cTValue *onfinish_tv, *list_tv;
  TValue *dst;

  if (LJ_UNLIKELY(nargs < 1 || !tvistab(&L->base[0])))
    return sj_fallback_orig_n(L, nargs);

  self_t = tabV(&L->base[0]);
  mt = tabref(self_t->metatable);
  if (mt != NULL) {
    cTValue *idx_mm;
    if (!sj_mt_has_no_newindex(g, mt))
      return sj_fallback_orig_n(L, nargs);
    idx_mm = lj_tab_getstr(mt, mmname_str(g, MM_index));
    if (idx_mm && !tvisnil(idx_mm)) {
      if (!tvistab(idx_mm) || tabV(idx_mm) != mt)
        return sj_fallback_orig_n(L, nargs);
      /* Ensure neither list nor onfinish is shadowed on the metatable. */
      if (lj_tab_getstr(mt, ctx->s_list) != NULL ||
          lj_tab_getstr(mt, ctx->s_onfinish) != NULL)
        return sj_fallback_orig_n(L, nargs);
    }
  }

  /* Check onfinish BEFORE mutating anything: 0.1% case delegates cleanly. */
  onfinish_tv = lj_tab_getstr(self_t, ctx->s_onfinish);
  if (LJ_UNLIKELY(onfinish_tv && tvistruecond(onfinish_tv)))
    return sj_fallback_orig_n(L, nargs);

  /* Validate self.list before mutating. */
  list_tv = lj_tab_getstr(self_t, ctx->s_list);
  if (list_tv && tvistruecond(list_tv)) {
    if (LJ_UNLIKELY(!tvistab(list_tv) ||
                    tabref(tabV(list_tv)->metatable) != NULL))
      return sj_fallback_orig_n(L, nargs);
  }

  /* self.limit = 0 */
  dst = lj_tab_setstr(L, self_t, ctx->s_limit);
  setintV(dst, 0);

  /* if self.list then self.list[self] = nil; self.list = nil end */
  if (list_tv && tvistruecond(list_tv)) {
    GCtab *list_t = tabV(list_tv);
    TValue *lslot = lj_tab_set(L, list_t, &L->base[0]);
    setnilV(lslot);
    setnilV(lj_tab_setstr(L, self_t, ctx->s_list));
  }

  /* self.fn = nil; self.arg = nil; self.nexttick = nil */
  if (lj_tab_getstr(self_t, ctx->s_fn) != NULL)
    setnilV(lj_tab_setstr(L, self_t, ctx->s_fn));
  if (lj_tab_getstr(self_t, ctx->s_arg) != NULL)
    setnilV(lj_tab_setstr(L, self_t, ctx->s_arg));
  if (lj_tab_getstr(self_t, ctx->s_nexttick) != NULL)
    setnilV(lj_tab_setstr(L, self_t, ctx->s_nexttick));

  return 0;
}

/* Shared core for Scheduler:ExecutePeriodic and Scheduler:ExecuteInTime.
** period_slot, fn_slot, limit_val_or_slot, dt_slot, id_slot, varg_base.
*/
static int sj_sched_execute_core(lua_State *L, SJCoreFastCtx *ctx,
                                 int nargs, int is_in_time)
{
  GCtab *self_t, *attime_t, *list_t, *periodic, *arg_tab;
  cTValue *isstatic_tv, *attime_tv, *per_glob, *per_ctor, *per_call;
  cTValue *dt_tv, *fn_tv, *period_tv, *limit_tv, *id_tv;
  TValue limit_one;
  int varg_base;
  double dt, nowtick, nowtime, ticktime, wtick_d;
  int32_t wtick;
  int nv, i;
  TValue pkey;

  if (LJ_UNLIKELY(nargs < 2 || !tvistab(&L->base[0])))
    return sj_fallback_orig_n(L, nargs);

  self_t = tabV(&L->base[0]);

  /* Fallback if isstatic is truthy or GetListForTimeFromNow was overridden. */
  isstatic_tv = lj_tab_getstr(self_t, ctx->s_isstatic);
  if (LJ_UNLIKELY(isstatic_tv && tvistruecond(isstatic_tv)))
    return sj_fallback_orig_n(L, nargs);
  if (LJ_UNLIKELY((!isstatic_tv || tvisnil(isstatic_tv)) &&
                  !sj_mt_allows_raw_nil_read(G(L), self_t, ctx->s_isstatic)))
    return sj_fallback_orig_n(L, nargs);

  if (LJ_UNLIKELY(!sj_method_is(L, ctx, self_t, ctx->s_GetListForTimeFromNow,
                                ctx->orig_sched_getlist)))
    return sj_fallback_orig_n(L, nargs);

  /* Verify Periodic global, Periodic._ctor, mt(Periodic).__call, toarrayornil unchanged. */
  per_glob = sj_global_getstr(L, ctx->s_Periodic);
  if (LJ_UNLIKELY(!per_glob || !tvistab(per_glob) ||
                  tabV(per_glob) != ctx->periodic_mt))
    return sj_fallback_orig_n(L, nargs);
  per_ctor = lj_tab_getstr(ctx->periodic_mt, ctx->s_ctor);
  if (LJ_UNLIKELY(!per_ctor || !tvisfunc(per_ctor) ||
                  funcV(per_ctor) != ctx->orig_periodic_ctor))
    return sj_fallback_orig_n(L, nargs);
  {
    GCtab *pmt = tabref(ctx->periodic_mt->metatable);
    if (LJ_UNLIKELY(!pmt))
      return sj_fallback_orig_n(L, nargs);
    per_call = lj_tab_getstr(pmt, mmname_str(G(L), MM_call));
    if (LJ_UNLIKELY(!per_call || !tvisfunc(per_call) ||
                    funcV(per_call) != ctx->orig_periodic_call))
      return sj_fallback_orig_n(L, nargs);
  }
  if (ctx->has_orig_toarrayornil) {
    cTValue *ta = sj_global_getstr(L, ctx->s_toarrayornil);
    if (LJ_UNLIKELY(!ta || !tvisfunc(ta) || funcV(ta) != ctx->orig_toarrayornil))
      return sj_fallback_orig_n(L, nargs);
  } else {
    return sj_fallback_orig_n(L, nargs);
  }

  /* Extract arguments. */
  if (is_in_time) {
    /* ExecuteInTime(self, timefromnow, fn, id, ...) */
    period_tv = &L->base[1];
    dt_tv = period_tv;
    fn_tv = (nargs >= 3) ? &L->base[2] : niltv(L);
    setintV(&limit_one, 1);
    limit_tv = &limit_one;
    id_tv = (nargs >= 4) ? &L->base[3] : niltv(L);
    varg_base = 4;
  } else {
    /* ExecutePeriodic(self, period, fn, limit, initialdelay, id, ...) */
    period_tv = &L->base[1];
    fn_tv = (nargs >= 3) ? &L->base[2] : niltv(L);
    limit_tv = (nargs >= 4) ? &L->base[3] : niltv(L);
    dt_tv = (nargs >= 5 && tvistruecond(&L->base[4])) ? &L->base[4] : period_tv;
    id_tv = (nargs >= 6) ? &L->base[5] : niltv(L);
    varg_base = 6;
  }

  if (LJ_UNLIKELY(!tvisnumber(dt_tv)))
    return sj_fallback_orig_n(L, nargs);
  dt = numberVnum(dt_tv);

  attime_tv = lj_tab_getstr(self_t, ctx->s_attime);
  if (LJ_UNLIKELY(!attime_tv || !tvistab(attime_tv) ||
                  tabref(tabV(attime_tv)->metatable) != NULL))
    return sj_fallback_orig_n(L, nargs);

  /* Compute nowtick, nowtime, ticktime. */
  if (ctx->sched_sim_fast_ok) {
    cTValue *g_tick = sj_global_getstr(L, ctx->s_GetTick);
    cTValue *g_time = sj_global_getstr(L, ctx->s_GetTime);
    cTValue *g_tt = sj_global_getstr(L, ctx->s_GetTickTime);
    cTValue *sim = sj_global_getstr(L, ctx->s_TheSim);
    if (g_tick && tvisfunc(g_tick) && funcV(g_tick) == ctx->stock_gettick_fn &&
        g_time && tvisfunc(g_time) && funcV(g_time) == ctx->stock_gettime_fn &&
        g_tt && tvisfunc(g_tt) && funcV(g_tt) == ctx->stock_getticktime_fn &&
        sim && tvistruecond(sim)) {
      lj_state_checkstack(L, 4);
      copyTV(L, L->top, sim);
      L->top++;
      lua_getfield(L, -1, "GetTick");
      lua_insert(L, -2);
      lua_call(L, 1, 1);
      if (LJ_UNLIKELY(!tvisnumber(L->top - 1))) {
        L->top--;
        return sj_fallback_orig_n(L, nargs);
      }
      nowtick = numberVnum(L->top - 1);
      L->top--;
      ticktime = ctx->cached_ticktime;
      nowtime = nowtick * ticktime;
      goto have_time;
    }
  }

  /* General path (custom GetTick/GetTime/GetTickTime, e.g. mocks/tests). */
  {
    cTValue *g_tick = sj_global_getstr(L, ctx->s_GetTick);
    cTValue *g_time = sj_global_getstr(L, ctx->s_GetTime);
    cTValue *g_tt = sj_global_getstr(L, ctx->s_GetTickTime);
    if (LJ_UNLIKELY(!g_tick || !tvisfunc(g_tick) ||
                    !g_time || !tvisfunc(g_time) ||
                    !g_tt || !tvisfunc(g_tt)))
      return sj_fallback_orig_n(L, nargs);

    lj_state_checkstack(L, 4);
    copyTV(L, L->top, g_tick); L->top++;
    lua_call(L, 0, 1);
    if (LJ_UNLIKELY(!tvisnumber(L->top - 1))) {
      L->top--;
      return sj_fallback_orig_n(L, nargs);
    }
    nowtick = numberVnum(L->top - 1);
    L->top--;

    /* Re-fetch g_time in case GetTick mutated globals. */
    g_time = sj_global_getstr(L, ctx->s_GetTime);
    if (LJ_UNLIKELY(!g_time || !tvisfunc(g_time)))
      return sj_fallback_orig_n(L, nargs);
    copyTV(L, L->top, g_time); L->top++;
    lua_call(L, 0, 1);
    if (LJ_UNLIKELY(!tvisnumber(L->top - 1))) {
      L->top--;
      return sj_fallback_orig_n(L, nargs);
    }
    nowtime = numberVnum(L->top - 1);
    L->top--;

    g_tt = sj_global_getstr(L, ctx->s_GetTickTime);
    if (LJ_UNLIKELY(!g_tt || !tvisfunc(g_tt)))
      return sj_fallback_orig_n(L, nargs);
    copyTV(L, L->top, g_tt); L->top++;
    lua_call(L, 0, 1);
    if (LJ_UNLIKELY(!tvisnumber(L->top - 1))) {
      L->top--;
      return sj_fallback_orig_n(L, nargs);
    }
    ticktime = numberVnum(L->top - 1);
    L->top--;
  }

have_time:
  wtick_d = ceil((nowtime + dt) / ticktime - 0.0001);
  if (wtick_d <= nowtick)
    wtick_d = nowtick + 1.0;
  if (LJ_UNLIKELY(!(wtick_d >= 1.0 && wtick_d <= 2147483647.0 &&
                    floor(wtick_d) == wtick_d)))
    return sj_fallback_orig_n(L, nargs);
  wtick = (int32_t)wtick_d;

  /* Re-read self.attime and args after any Lua calls above. */
  self_t = tabV(&L->base[0]);
  attime_tv = lj_tab_getstr(self_t, ctx->s_attime);
  if (LJ_UNLIKELY(!attime_tv || !tvistab(attime_tv) ||
                  tabref(tabV(attime_tv)->metatable) != NULL))
    return sj_fallback_orig_n(L, nargs);
  attime_t = tabV(attime_tv);

  /* Validate existing attime[wtick] before mutating. */
  {
    cTValue *ltv = lj_tab_getint(attime_t, wtick);
    if (ltv && tvistruecond(ltv)) {
      if (LJ_UNLIKELY(!tvistab(ltv) || tabref(tabV(ltv)->metatable) != NULL))
        return sj_fallback_orig_n(L, nargs);
      list_t = tabV(ltv);
    } else {
      TValue *slot;
      list_t = lj_tab_new(L, 0, 2);  /* 4 hash slots */
      slot = lj_tab_setint(L, attime_t, wtick);
      settabV(L, slot, list_t);
      lj_gc_objbarriert(L, attime_t, list_t);
    }
  }

  /* Re-bind arg TValues (L->base may have moved during checkstack above). */
  if (is_in_time) {
    period_tv = &L->base[1];
    fn_tv = (nargs >= 3) ? &L->base[2] : niltv(L);
    setintV(&limit_one, 1);
    limit_tv = &limit_one;
    id_tv = (nargs >= 4) ? &L->base[3] : niltv(L);
  } else {
    period_tv = &L->base[1];
    fn_tv = (nargs >= 3) ? &L->base[2] : niltv(L);
    limit_tv = (nargs >= 4) ? &L->base[3] : niltv(L);
    id_tv = (nargs >= 6) ? &L->base[5] : niltv(L);
  }

  /* Exact toarrayornil(...): trim trailing nils; nil if none left. */
  nv = nargs - varg_base;
  while (nv > 0 && tvisnil(&L->base[varg_base + nv - 1]))
    nv--;
  arg_tab = NULL;
  if (nv > 0) {
    TValue *arr;
    arg_tab = lj_tab_new(L, (uint32_t)(nv + 1), 0);
    arr = tvref(arg_tab->array);
    for (i = 0; i < nv; i++) {
      cTValue *v = &L->base[varg_base + i];
      if (!tvisnil(v)) {
        copyTV(L, &arr[i + 1], v);
        lj_gc_barriert(L, arg_tab, v);
      }
    }
  }

  /* Allocate pre-sized Periodic instance (16 hash slots, ZERO rehashes!). */
  periodic = lj_tab_new(L, 0, 4);
  setgcref(periodic->metatable, obj2gco(ctx->periodic_mt));
  lj_gc_mark_fin_dirty(G(L));
  lj_gc_objbarriert(L, periodic, ctx->periodic_mt);

  if (!tvisnil(fn_tv))
    sj_tab_setstr_tv(L, periodic, ctx->s_fn, fn_tv);
  if (!tvisnil(id_tv))
    sj_tab_setstr_tv(L, periodic, ctx->s_id, id_tv);
  if (!tvisnil(period_tv))
    sj_tab_setstr_tv(L, periodic, ctx->s_period, period_tv);
  if (!tvisnil(limit_tv))
    sj_tab_setstr_tv(L, periodic, ctx->s_limit, limit_tv);
  {
    TValue *nt_slot = lj_tab_setstr(L, periodic, ctx->s_nexttick);
    setintV(nt_slot, wtick);
  }
  sj_tab_setstr_tab(L, periodic, ctx->s_list, list_t);
  if (arg_tab != NULL)
    sj_tab_setstr_tab(L, periodic, ctx->s_arg, arg_tab);

  /* list[periodic] = true */
  settabV(L, &pkey, periodic);
  {
    TValue *lslot = lj_tab_set(L, list_t, &pkey);
    setboolV(lslot, 1);
  }

  /* Return periodic on stack, then run GC check while rooted. */
  settabV(L, &L->base[0], periodic);
  L->top = L->base + 1;
  lj_gc_check(L);
  return 1;
}

static int sj_sched_exec_periodic(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  return sj_sched_execute_core(L, ctx, nargs, 0);
}

static int sj_sched_exec_in_time(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  if (LJ_UNLIKELY(nargs < 1 || !tvistab(&L->base[0]) ||
                  !sj_method_is(L, ctx, tabV(&L->base[0]),
                                ctx->s_ExecutePeriodic,
                                ctx->fn_sched_exec_periodic)))
    return sj_fallback_orig_n(L, nargs);
  return sj_sched_execute_core(L, ctx, nargs, 1);
}

/* ========================================================================
** PRIMITIVE 6: ModManager.GetPostInitFns(self, type, id)
**   scripts/mods.lua:818-838
** ======================================================================== */

/* Probe whether ModWrangler `mm` has ANY enabled mod matching (type_tv, id_tv).
** Returns:
**   0 = GUARANTEED zero matching postinit fns (safe to return empty {} or skip!)
**   1 = at least one mod matches OR unusual/non-stock structure (must call Lua!)
*/
static int sj_mod_has_postinit_match(lua_State *L, const SJCoreFastCtx *ctx,
                                     GCtab *mm, cTValue *type_tv,
                                     cTValue *id_tv)
{
  cTValue *em_tv = lj_tab_getstr(mm, ctx->s_enabledmods);
  GCtab *em;
  cTValue *first;
  cTValue *mods_tv;
  GCtab *mods;
  uint32_t i;

  if (!em_tv || !tvistab(em_tv) || tabref(tabV(em_tv)->metatable) != NULL)
    return 1;
  em = tabV(em_tv);

  first = (em->asize > 1)
    ? arrayslot(em, 1)
    : (em->hmask ? lj_tab_getinth(em, 1) : NULL);
  if (!first || tvisnil(first))
    return 0;  /* 0 enabled mods: guaranteed empty! */

  /* Mods ARE enabled: check if GetMod is stock and scan in C. */
  if (!ctx->stock_mod_getmod_fn ||
      !sj_method_is(L, ctx, mm, ctx->s_GetMod, ctx->stock_mod_getmod_fn))
    return 1;

  mods_tv = lj_tab_getstr(mm, ctx->s_mods);
  if (!mods_tv || !tvistab(mods_tv) || tabref(tabV(mods_tv)->metatable) != NULL)
    return 1;
  mods = tabV(mods_tv);

  for (i = 1; ; i++) {
    cTValue *modname_tv = (i < em->asize)
      ? arrayslot(em, i)
      : (em->hmask ? lj_tab_getinth(em, (int32_t)i) : NULL);
    GCtab *mod_t = NULL;
    uint32_t j;
    cTValue *pif_tv, *t_entry;

    if (!modname_tv || tvisnil(modname_tv))
      break;

    /* Exact ModWrangler:GetMod(modname) */
    for (j = 1; ; j++) {
      cTValue *m_tv = (j < mods->asize)
        ? arrayslot(mods, j)
        : (mods->hmask ? lj_tab_getinth(mods, (int32_t)j) : NULL);
      cTValue *mn_tv;
      if (!m_tv || tvisnil(m_tv))
        break;
      if (!tvistab(m_tv) || tabref(tabV(m_tv)->metatable) != NULL)
        return 1;
      mn_tv = lj_tab_getstr(tabV(m_tv), ctx->s_modname);
      if (mn_tv && lj_obj_equal(mn_tv, modname_tv)) {
        mod_t = tabV(m_tv);
        break;
      }
    }
    if (!mod_t)
      return 1;  /* Missing mod would error in Lua: let orig handle! */

    pif_tv = lj_tab_getstr(mod_t, ctx->s_postinitfns);
    if (!pif_tv || !tvistab(pif_tv) || tabref(tabV(pif_tv)->metatable) != NULL)
      return 1;

    t_entry = (type_tv && !tvisnil(type_tv))
      ? lj_tab_get(L, tabV(pif_tv), type_tv) : NULL;
    if (!t_entry || !tvistruecond(t_entry))
      continue;

    if (id_tv && tvistruecond(id_tv)) {
      cTValue *id_entry;
      if (!tvistab(t_entry) || tabref(tabV(t_entry)->metatable) != NULL)
        return 1;
      id_entry = lj_tab_get(L, tabV(t_entry), id_tv);
      if (!id_entry || tvisnil(id_entry))
        continue;
      if (tvistab(id_entry) && tabref(tabV(id_entry)->metatable) == NULL) {
        GCtab *mf = tabV(id_entry);
        cTValue *f1 = (mf->asize > 1)
          ? arrayslot(mf, 1)
          : (mf->hmask ? lj_tab_getinth(mf, 1) : NULL);
        if (!f1 || tvisnil(f1))
          continue;  /* Empty list -> 0 fns. */
      }
      return 1;  /* Mod has matching postinit fns -> fallback to orig! */
    } else {
      if (tvistab(t_entry) && tabref(tabV(t_entry)->metatable) == NULL) {
        GCtab *mf = tabV(t_entry);
        cTValue *f1 = (mf->asize > 1)
          ? arrayslot(mf, 1)
          : (mf->hmask ? lj_tab_getinth(mf, 1) : NULL);
        if (!f1 || tvisnil(f1))
          continue;
      }
      return 1;  /* Mod has matching postinit fns -> fallback to orig! */
    }
  }

  return 0;  /* Verified: ZERO matching fns across all enabled mods! */
}

static int sj_mod_get_post_init_fns(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  cTValue *type_tv, *id_tv;
  GCtab *ret;

  if (LJ_UNLIKELY(nargs < 1 || !tvistab(&L->base[0])))
    return sj_fallback_orig_n(L, nargs);

  type_tv = (nargs >= 2) ? &L->base[1] : niltv(L);
  id_tv = (nargs >= 3) ? &L->base[2] : niltv(L);

  if (sj_mod_has_postinit_match(L, ctx, tabV(&L->base[0]), type_tv, id_tv))
    return sj_fallback_orig_n(L, nargs);

  ret = lj_tab_new(L, 0, 0);
  settabV(L, &L->base[0], ret);
  L->top = L->base + 1;
  lj_gc_check(L);
  return 1;
}

/* ========================================================================
** PRIMITIVE 7: EntityScript.AddComponent + ReplicateComponent +
**              RegisterComponentActions + Fast Class Instantiation
**   scripts/entityscript.lua:52-60, 632-668
**   scripts/entityreplica.lua:5-60
**   scripts/componentactions.lua:3183-3205
**   scripts/class.lua:181-194
** ======================================================================== */

static LJ_AINLINE uint32_t sj_ptr_hash(const void *p)
{
  uintptr_t v = (uintptr_t)p;
  return (uint32_t)((v >> 4) ^ (v >> 12));
}

/* Instantiate `cmp(self)` into L->base[out_slot].
** When `cmp` is a stock class.lua:181 Class table:
**   - Uses per-class learned (asize, hbits) cache (0 rehashes after call #1!).
**   - Clones props into obj._[k] = { nil, v } in one tight C loop.
**   - Sets metatable and invokes c._ctor(obj, self).
**   - Updates per-class learned (asize, hbits) after c._ctor finishes.
** Otherwise invokes `cmp(self)` via normal lua_call(L, 1, 1).
*/
static void sj_instantiate_class_1arg(lua_State *L, SJCoreFastCtx *ctx,
                                      int cmp_slot, int arg_slot, int out_slot)
{
  cTValue *cmp_tv = &L->base[cmp_slot];

  if (LJ_LIKELY(ctx->class_call_ok && tvistab(cmp_tv))) {
    GCtab *cls_tab = tabV(cmp_tv);
    GCtab *cls_mt = tabref(cls_tab->metatable);
    if (LJ_LIKELY(cls_mt != NULL)) {
      cTValue *call_tv = lj_tab_getstr(cls_mt, mmname_str(G(L), MM_call));
      if (LJ_LIKELY(call_tv && tvisfunc(call_tv) &&
                    isluafunc(funcV(call_tv)) &&
                    funcproto(funcV(call_tv)) == ctx->class_call_proto)) {
        GCfunc *call_fn = funcV(call_tv);
        TValue *c_tv = uvval(gco2uv(gcref(call_fn->l.uvptr[ctx->class_call_uv_c])));
        TValue *props_tv = uvval(gco2uv(gcref(call_fn->l.uvptr[ctx->class_call_uv_props])));

        if (LJ_LIKELY(tvistab(c_tv) &&
                      (tvisnil(props_tv) ||
                       (tvistab(props_tv) &&
                        tabref(tabV(props_tv)->metatable) == NULL)))) {
          GCtab *c = tabV(c_tv);
          GCtab *props = tvistab(props_tv) ? tabV(props_tv) : NULL;
          SJClassSizeEnt *ent =
            &ctx->class_size_cache[sj_ptr_hash(c) & SJ_CLASS_SIZE_CACHE_MASK];
          uint32_t init_asize = 0;
          uint32_t init_hbits = props ? 3u : 2u;
          GCtab *obj;
          cTValue *ctor_tv;

          if (ent->cls == (const void *)c) {
            init_asize = ent->asize;
            init_hbits = ent->hbits;
          }

          obj = lj_tab_new(L, init_asize, init_hbits);
          /* Anchor obj on Lua stack immediately! */
          settabV(L, &L->base[out_slot], obj);

          if (props != NULL) {
            uint32_t props_hbits = props->hmask
              ? (uint32_t)(1u + lj_fls(props->hmask)) : 1u;
            GCtab *underscore;
            uint32_t k;
            if (props_hbits > 12u) props_hbits = 12u;
            underscore = lj_tab_new(L, 0, props_hbits);
            sj_tab_setstr_tab(L, obj, ctx->s_underscore, underscore);

            if (props->asize > 0) {
              for (k = 0; k < props->asize; k++) {
                cTValue *pv = arrayslot(props, k);
                if (!tvisnil(pv)) {
                  GCtab *pair = lj_tab_new(L, 3, 0);
                  TValue *parr = tvref(pair->array);
                  TValue *pslot;
                  copyTV(L, &parr[2], pv);
                  lj_gc_barriert(L, pair, pv);
                  pslot = lj_tab_setint(L, underscore, (int32_t)k);
                  settabV(L, pslot, pair);
                  lj_gc_objbarriert(L, underscore, pair);
                }
              }
            }
#if LJ_GC64
            if (sj_tab_is_shaped(props)) {
              SJShape *sh = sj_tab_shape(props);
              TValue *slots = tvref(props->array);
              uint32_t nk = sh->nkeys;
              for (k = 0; k < nk; k++) {
                if (!tvisnil(&slots[k])) {
                  GCtab *pair = lj_tab_new(L, 3, 0);
                  TValue *parr = tvref(pair->array);
                  TValue *pslot;
                  copyTV(L, &parr[2], &slots[k]);
                  lj_gc_barriert(L, pair, &slots[k]);
                  pslot = lj_tab_setstr(L, underscore, sh->keys[k]);
                  settabV(L, pslot, pair);
                  lj_gc_objbarriert(L, underscore, pair);
                }
              }
            } else
#endif
            if (props->hmask > 0) {
              Node *node = noderef(props->node);
              uint32_t hmask = props->hmask;
              for (k = 0; k <= hmask; k++) {
                if (!tvisnil(&node[k].val)) {
                  GCtab *pair = lj_tab_new(L, 3, 0);
                  TValue *parr = tvref(pair->array);
                  TValue *pslot;
                  copyTV(L, &parr[2], &node[k].val);
                  lj_gc_barriert(L, pair, &node[k].val);
                  pslot = lj_tab_set(L, underscore, &node[k].key);
                  settabV(L, pslot, pair);
                  lj_gc_objbarriert(L, underscore, pair);
                }
              }
            }
          }

          /* setmetatable(obj, c) */
          setgcref(obj->metatable, obj2gco(c));
          lj_gc_mark_fin_dirty(G(L));
          lj_gc_objbarriert(L, obj, c);

          /* if c._ctor then c._ctor(obj, self) end */
          ctor_tv = lj_tab_getstr(c, ctx->s_ctor);
          if (ctor_tv && tvistruecond(ctor_tv)) {
            lj_state_checkstack(L, 4);
            copyTV(L, L->top, ctor_tv);
            L->top++;
            copyTV(L, L->top, &L->base[out_slot]);
            L->top++;
            copyTV(L, L->top, &L->base[arg_slot]);
            L->top++;
            lua_call(L, 2, 0);
          } else if ((!ctor_tv || tvisnil(ctor_tv)) &&
                     !sj_mt_allows_raw_nil_read(G(L), c, ctx->s_ctor)) {
            /* Rare: c itself has a metatable with __index providing _ctor. */
            lj_state_checkstack(L, 5);
            settabV(L, L->top, c);
            L->top++;
            lua_getfield(L, -1, "_ctor");
            lua_remove(L, -2);
            if (tvistruecond(L->top - 1)) {
              copyTV(L, L->top, &L->base[out_slot]);
              L->top++;
              copyTV(L, L->top, &L->base[arg_slot]);
              L->top++;
              lua_call(L, 2, 0);
            } else {
              L->top--;
            }
          }

          /* Learn final (asize, hbits) after _ctor completes! */
          {
            GCtab *final_obj = tabV(&L->base[out_slot]);
            uint32_t fhbits = final_obj->hmask
              ? (uint32_t)(1u + lj_fls(final_obj->hmask)) : 0u;
            uint32_t fasize = final_obj->asize;
            if (fhbits > 8u) fhbits = 8u;
            if (fasize > 16u) fasize = 16u;
            ent = &ctx->class_size_cache[sj_ptr_hash(c) & SJ_CLASS_SIZE_CACHE_MASK];
            if (ent->cls != (const void *)c) {
              ent->cls = (const void *)c;
              ent->asize = (uint8_t)fasize;
              ent->hbits = (uint8_t)fhbits;
              ent->samples = 1;
            } else if (ent->samples < 8u) {
              if (fhbits > ent->hbits) ent->hbits = (uint8_t)fhbits;
              if (fasize > ent->asize) ent->asize = (uint8_t)fasize;
              ent->samples++;
            }
          }
          return;
        }
      }
    }
  }

  /* Fallback for custom component factories / non-stock classes. */
  lj_state_checkstack(L, 3);
  copyTV(L, L->top, &L->base[cmp_slot]);
  L->top++;
  copyTV(L, L->top, &L->base[arg_slot]);
  L->top++;
  lua_call(L, 1, 1);
  copyTV(L, &L->base[out_slot], L->top - 1);
  L->top--;
}

/* Lookup or cache interned replica strings ("_"..name, "__"..name, name.."_replica"). */
static const SJReplicaStrEnt *sj_get_replica_strs(lua_State *L,
                                                  SJCoreFastCtx *ctx,
                                                  GCstr *name)
{
  uint32_t i;
  char buf[160];
  size_t len = name->len;
  SJReplicaStrEnt *ent;

  for (i = 0; i < ctx->rep_str_count; i++) {
    if (ctx->rep_strs[i].name == name)
      return &ctx->rep_strs[i];
  }
  if (ctx->rep_str_count >= SJ_REPLICA_STR_MAX || len + 10 >= sizeof(buf))
    return NULL;

  ent = &ctx->rep_strs[ctx->rep_str_count];
  ent->name = name;
  {
    TValue tv;
    setstrV(L, &tv, name);
    sj_root_tv(L, ctx, &tv);
  }
  buf[0] = '_';
  memcpy(buf + 1, strdata(name), len);
  ent->s_u1 = sj_intern_root(L, ctx, buf, len + 1);

  buf[0] = '_';
  buf[1] = '_';
  memcpy(buf + 2, strdata(name), len);
  ent->s_u2 = sj_intern_root(L, ctx, buf, len + 2);

  memcpy(buf, strdata(name), len);
  memcpy(buf + len, "_replica", 8);
  ent->s_rep = sj_intern_root(L, ctx, buf, len + 8);

  ctx->rep_str_count++;
  return ent;
}

/* Core for EntityScript:ReplicateComponent(self, name).
** Returns 1 if completely handled in C, 0 if caller must invoke orig Lua fn.
*/
static int sj_replicate_component_core(lua_State *L, SJCoreFastCtx *ctx,
                                       int self_slot, int name_slot)
{
  cTValue *name_tv = &L->base[name_slot];
  cTValue *rep_flag;
  GCtab *self_t;
  cTValue *replica_tv, *rep_under_tv, *existing, *cmp_tv, *world_tv;
  const SJReplicaStrEnt *rstr;
  int is_master = 0;

  if (tvisnil(name_tv))
    return 1;  /* REPLICATABLE_COMPONENTS[nil] is nil -> no-op. */

  rep_flag = lj_tab_get(L, ctx->replicatable_components, name_tv);
  if (!rep_flag || !tvistruecond(rep_flag))
    return 1;  /* ~70% of calls: non-replicatable -> instant no-op! */

  /* Replicatable component: attempt zero-concat fast path. */
  if (!ctx->replicas_cache || !tvisstr(name_tv) || !tvistab(&L->base[self_slot]))
    return 0;

  rstr = sj_get_replica_strs(L, ctx, strV(name_tv));
  if (!rstr)
    return 0;

  cmp_tv = lj_tab_getstr(ctx->replicas_cache, rstr->s_rep);
  if (!cmp_tv || !tvistruecond(cmp_tv))
    return 0;  /* First load: let orig call require("components/"..filename). */

  self_t = tabV(&L->base[self_slot]);
  replica_tv = lj_tab_getstr(self_t, ctx->s_replica);
  if (!replica_tv || !tvistab(replica_tv))
    return 0;
  rep_under_tv = lj_tab_getstr(tabV(replica_tv), ctx->s_underscore);
  if (!rep_under_tv || !tvistab(rep_under_tv) ||
      tabref(tabV(rep_under_tv)->metatable) != NULL)
    return 0;
  existing = lj_tab_getstr(tabV(rep_under_tv), rstr->name);
  if (existing && !tvisnil(existing))
    return 0;  /* Duplicate replica warning: delegate to orig! */

  world_tv = sj_global_getstr(L, ctx->s_TheWorld);
  if (!world_tv || !tvistab(world_tv))
    return 0;
  {
    cTValue *ms_tv = lj_tab_getstr(tabV(world_tv), ctx->s_ismastersim);
    if (!ms_tv && !sj_mt_allows_raw_nil_read(G(L), tabV(world_tv), ctx->s_ismastersim))
      return 0;
    is_master = (ms_tv && tvistruecond(ms_tv)) ? 1 : 0;
  }

  /* Past point of no return: anchor cmp on Lua stack before any tag calls. */
  {
    int saved_top = (int)(L->top - L->base);
    int cmp_slot = saved_top;
    int out_slot = saved_top + 1;
    lj_state_checkstack(L, 8);
    copyTV(L, &L->base[cmp_slot], cmp_tv);
    setnilV(&L->base[out_slot]);
    L->top = L->base + saved_top + 2;

    if (is_master) {
      int had_u2;
      /* self:AddTag("_"..name) */
      lj_state_checkstack(L, 5);
      lua_getfield(L, self_slot + 1, "AddTag");
      copyTV(L, L->top, &L->base[self_slot]); L->top++;
      setstrV(L, L->top, rstr->s_u1); L->top++;
      lua_call(L, 2, 0);

      /* if self:HasTag("__"..name) then self:RemoveTag("__"..name); return end */
      lj_state_checkstack(L, 5);
      lua_getfield(L, self_slot + 1, "HasTag");
      copyTV(L, L->top, &L->base[self_slot]); L->top++;
      setstrV(L, L->top, rstr->s_u2); L->top++;
      lua_call(L, 2, 1);
      had_u2 = tvistruecond(L->top - 1) ? 1 : 0;
      L->top--;
      if (had_u2) {
        lj_state_checkstack(L, 5);
        lua_getfield(L, self_slot + 1, "RemoveTag");
        copyTV(L, L->top, &L->base[self_slot]); L->top++;
        setstrV(L, L->top, rstr->s_u2); L->top++;
        lua_call(L, 2, 0);
        L->top = L->base + saved_top;
        return 1;
      }
    }

    /* rawset(self.replica._, name, cmp(self)) */
    sj_instantiate_class_1arg(L, ctx, cmp_slot, self_slot, out_slot);

    /* Re-fetch self.replica._ after cmp(self) in case it changed. */
    self_t = tabV(&L->base[self_slot]);
    replica_tv = lj_tab_getstr(self_t, ctx->s_replica);
    rep_under_tv = lj_tab_getstr(tabV(replica_tv), ctx->s_underscore);
    sj_tab_setstr_tv(L, tabV(rep_under_tv), rstr->name, &L->base[out_slot]);

    L->top = L->base + saved_top;
  }
  return 1;
}

static int sj_es_replicate_component(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  if (nargs < 2) {
    /* name is nil -> REPLICATABLE_COMPONENTS[nil] is nil -> instant return. */
    return 0;
  }
  if (sj_replicate_component_core(L, ctx, 0, 1)) {
    lj_gc_check(L);
    return 0;
  }
  return sj_fallback_orig_n(L, nargs);
}

/* Check whether any mod in MOD_ACTION_COMPONENT_IDS matches `name_tv`.
** Returns 0 if GUARANTEED no mod matches, 1 if any mod matches or non-plain.
*/
static int sj_mod_action_matches(lua_State *L, const SJCoreFastCtx *ctx,
                                 cTValue *name_tv)
{
  GCtab *mac = ctx->mod_action_component_ids;
  uint32_t k;
  if (sj_tab_is_empty(mac))
    return 0;
  if (!name_tv || tvisnil(name_tv))
    return 0;
  if (mac->asize > 0) {
    for (k = 0; k < mac->asize; k++) {
      cTValue *idmap = arrayslot(mac, k);
      if (!tvisnil(idmap)) {
        cTValue *id;
        if (!tvistab(idmap) || tabref(tabV(idmap)->metatable) != NULL)
          return 1;
        id = lj_tab_get(L, tabV(idmap), name_tv);
        if (id && !tvisnil(id))
          return 1;
      }
    }
  }
#if LJ_GC64
  if (sj_tab_is_shaped(mac)) {
    SJShape *sh = sj_tab_shape(mac);
    TValue *slots = tvref(mac->array);
    uint32_t nk = sh->nkeys;
    for (k = 0; k < nk; k++) {
      cTValue *idmap = &slots[k];
      if (!tvisnil(idmap)) {
        cTValue *id;
        if (!tvistab(idmap) || tabref(tabV(idmap)->metatable) != NULL)
          return 1;
        id = lj_tab_get(L, tabV(idmap), name_tv);
        if (id && !tvisnil(id))
          return 1;
      }
    }
  } else
#endif
  if (mac->hmask > 0) {
    Node *node = noderef(mac->node);
    uint32_t hmask = mac->hmask;
    for (k = 0; k <= hmask; k++) {
      cTValue *idmap = &node[k].val;
      if (!tvisnil(idmap)) {
        cTValue *id;
        if (!tvistab(idmap) || tabref(tabV(idmap)->metatable) != NULL)
          return 1;
        id = lj_tab_get(L, tabV(idmap), name_tv);
        if (id && !tvisnil(id))
          return 1;
      }
    }
  }
  return 0;
}

/* Core for EntityScript:RegisterComponentActions(self, name).
** Returns 1 if handled in C, 0 if caller must invoke orig Lua fn.
*/
static int sj_register_component_actions_core(lua_State *L,
                                              const SJCoreFastCtx *ctx,
                                              int self_slot, int name_slot)
{
  cTValue *name_tv;
  cTValue *id_tv;
  GCtab *self_t, *ac_t;
  cTValue *ac_tv, *ar_tv;
  MSize len;
  TValue *slot;

  if (LJ_UNLIKELY(!tvistab(&L->base[self_slot])))
    return 0;
  name_tv = &L->base[name_slot];

  if (LJ_UNLIKELY(sj_mod_action_matches(L, ctx, name_tv)))
    return 0;

  id_tv = (!tvisnil(name_tv))
    ? lj_tab_get(L, ctx->action_component_ids, name_tv) : NULL;
  if (!id_tv || tvisnil(id_tv))
    return 1;  /* No action ID for this component, no mod actions -> done! */

  self_t = tabV(&L->base[self_slot]);
  ac_tv = lj_tab_getstr(self_t, ctx->s_actioncomponents);
  if (LJ_UNLIKELY(!ac_tv || !tvistab(ac_tv) ||
                  tabref(tabV(ac_tv)->metatable) != NULL))
    return 0;
  ac_t = tabV(ac_tv);

  /* table.insert(self.actioncomponents, id) */
  len = lj_tab_len(ac_t);
  slot = lj_tab_setint(L, ac_t, (int32_t)(len + 1));
  copyTV(L, slot, id_tv);
  lj_gc_barriert(L, ac_t, id_tv);

  /* if self.actionreplica ~= nil then self.actionreplica.actioncomponents:set(self.actioncomponents) end */
  ar_tv = lj_tab_getstr(self_t, ctx->s_actionreplica);
  if (!ar_tv || tvisnil(ar_tv)) {
    if (LJ_LIKELY(sj_mt_allows_raw_nil_read(G(L), self_t, ctx->s_actionreplica)))
      return 1;
    lj_state_checkstack(L, 6);
    lua_getfield(L, self_slot + 1, "actionreplica");
    if (tvisnil(L->top - 1)) {
      L->top--;
      return 1;
    }
  } else {
    lj_state_checkstack(L, 6);
    copyTV(L, L->top, ar_tv);
    L->top++;
  }

  /* Stack top has non-nil self.actionreplica. */
  lua_getfield(L, -1, "actioncomponents");
  lua_remove(L, -2);  /* pop actionreplica */
  lua_getfield(L, -1, "set");
  lua_insert(L, -2);  /* set, actionreplica.actioncomponents */
  /* Push self.actioncomponents */
  {
    GCtab *st = tabV(&L->base[self_slot]);
    cTValue *ac2 = lj_tab_getstr(st, ctx->s_actioncomponents);
    if (ac2 && !tvisnil(ac2)) {
      copyTV(L, L->top, ac2);
      L->top++;
    } else {
      lua_getfield(L, self_slot + 1, "actioncomponents");
    }
  }
  lua_call(L, 2, 0);
  return 1;
}

static int sj_es_register_component_actions(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  if (nargs < 2) {
    /* name is nil -> ACTION_COMPONENT_IDS[nil] == nil, no mod match -> done. */
    if (nargs >= 1 && tvistab(&L->base[0]) &&
        sj_tab_is_empty(ctx->mod_action_component_ids))
      return 0;
    return sj_fallback_orig_n(L, nargs);
  }
  if (sj_register_component_actions_core(L, ctx, 0, 1))
    return 0;
  return sj_fallback_orig_n(L, nargs);
}

static int sj_es_add_component(lua_State *L)
{
  SJCoreFastCtx *ctx = sj_get_ctx(L);
  int nargs = (int)(L->top - L->base);
  GCtab *self_t, *shadow_t, *comps_t;
  GCstr *name_str, *lower_str;
  cTValue *shadow_tv, *comps_tv, *existing_tv, *cmp_tv;
  int lower_slot, cmp_slot, out_slot;

  if (LJ_UNLIKELY(nargs < 2 || !tvistab(&L->base[0]) || !tvisstr(&L->base[1])))
    return sj_fallback_orig_n(L, nargs);

  self_t = tabV(&L->base[0]);
  name_str = strV(&L->base[1]);

  /* 1. Fast ASCII lowercase (zero allocation if already lowercase!). */
  {
    const char *s = strdata(name_str);
    MSize len = name_str->len;
    MSize i;
    int has_upper = 0;
    for (i = 0; i < len; i++) {
      unsigned char c = (unsigned char)s[i];
      if (LJ_UNLIKELY(c >= 'A' && c <= 'Z')) {
        has_upper = 1;
        break;
      }
    }
    if (!has_upper) {
      lower_str = name_str;
    } else if (len <= 128) {
      char buf[128];
      for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        buf[i] = (char)lj_char_tolower(c);
      }
      lower_str = lj_str_new(L, buf, len);
    } else {
      return sj_fallback_orig_n(L, nargs);
    }
  }

  /* 2. Check self.lower_components_shadow[lower_name] ~= nil. */
  shadow_tv = lj_tab_getstr(self_t, ctx->s_lower_components_shadow);
  comps_tv = lj_tab_getstr(self_t, ctx->s_components);
  if (LJ_UNLIKELY(!shadow_tv || !tvistab(shadow_tv) ||
                  tabref(tabV(shadow_tv)->metatable) != NULL ||
                  !comps_tv || !tvistab(comps_tv) ||
                  tabref(tabV(comps_tv)->metatable) != NULL))
    return sj_fallback_orig_n(L, nargs);

  shadow_t = tabV(shadow_tv);
  existing_tv = lj_tab_getstr(shadow_t, lower_str);
  if (LJ_UNLIKELY(existing_tv && !tvisnil(existing_tv)))
    return sj_fallback_orig_n(L, nargs);  /* Duplicate component: exact Lua warning. */

  /* Anchor lower_str, cmp, and loadedcmp on Lua stack. */
  lj_state_checkstack(L, 12);
  lower_slot = nargs;
  cmp_slot = nargs + 1;
  out_slot = nargs + 2;
  setstrV(L, &L->base[lower_slot], lower_str);
  setnilV(&L->base[cmp_slot]);
  setnilV(&L->base[out_slot]);
  L->top = L->base + nargs + 3;

  /* 3. LoadComponent(name) via direct cache hit or orig LoadComponent call. */
  cmp_tv = lj_tab_getstr(ctx->components_cache, name_str);
  if (cmp_tv && !tvisnil(cmp_tv)) {
    if (LJ_UNLIKELY(!tvistruecond(cmp_tv)))
      return sj_fallback_orig_n(L, nargs);
    copyTV(L, &L->base[cmp_slot], cmp_tv);
  } else {
    lj_state_checkstack(L, 4);
    setfuncV(L, L->top, ctx->orig_load_component);
    L->top++;
    copyTV(L, L->top, &L->base[1]);  /* name */
    L->top++;
    lua_call(L, 1, 1);
    if (LJ_UNLIKELY(!tvistruecond(L->top - 1)))
      return sj_fallback_orig_n(L, nargs);  /* Exact error("component ... does not exist!"). */
    copyTV(L, &L->base[cmp_slot], L->top - 1);
    L->top--;
  }

  /* 4. self:ReplicateComponent(name) */
  self_t = tabV(&L->base[0]);
  if (LJ_LIKELY(sj_method_is(L, ctx, self_t, ctx->s_ReplicateComponent,
                             ctx->fn_replicate_component))) {
    if (!sj_replicate_component_core(L, ctx, 0, 1)) {
      lj_state_checkstack(L, 4);
      setfuncV(L, L->top, ctx->orig_replicate_component); L->top++;
      copyTV(L, L->top, &L->base[0]); L->top++;
      copyTV(L, L->top, &L->base[1]); L->top++;
      lua_call(L, 2, 0);
    }
  } else {
    lj_state_checkstack(L, 5);
    lua_getfield(L, 1, "ReplicateComponent");
    copyTV(L, L->top, &L->base[0]); L->top++;
    copyTV(L, L->top, &L->base[1]); L->top++;
    lua_call(L, 2, 0);
  }

  /* 5. local loadedcmp = cmp(self) with fast Class instantiator + hbits learning! */
  sj_instantiate_class_1arg(L, ctx, cmp_slot, 0, out_slot);

  /* 6. self.components[name] = loadedcmp; self.lower_components_shadow[lower_name] = true */
  self_t = tabV(&L->base[0]);
  comps_tv = lj_tab_getstr(self_t, ctx->s_components);
  shadow_tv = lj_tab_getstr(self_t, ctx->s_lower_components_shadow);
  if (LJ_LIKELY(comps_tv && tvistab(comps_tv) &&
                tabref(tabV(comps_tv)->metatable) == NULL &&
                shadow_tv && tvistab(shadow_tv) &&
                tabref(tabV(shadow_tv)->metatable) == NULL)) {
    comps_t = tabV(comps_tv);
    shadow_t = tabV(shadow_tv);
    sj_tab_setstr_tv(L, comps_t, strV(&L->base[1]), &L->base[out_slot]);
    {
      TValue *ss = lj_tab_setstr(L, shadow_t, strV(&L->base[lower_slot]));
      setboolV(ss, 1);
    }
  } else {
    lj_state_checkstack(L, 4);
    lua_getfield(L, 1, "components");
    copyTV(L, L->top, &L->base[1]); L->top++;
    copyTV(L, L->top, &L->base[out_slot]); L->top++;
    lua_settable(L, -3);
    L->top--;

    lua_getfield(L, 1, "lower_components_shadow");
    copyTV(L, L->top, &L->base[lower_slot]); L->top++;
    setboolV(L->top, 1); L->top++;
    lua_settable(L, -3);
    L->top--;
  }

  /* 7. ComponentPostInit via ModManager:GetPostInitFns("ComponentPostInit", name) */
  {
    cTValue *mm_tv = sj_global_getstr(L, ctx->s_ModManager);
    int skip_postinit = 0;
    if (LJ_LIKELY(mm_tv && tvistab(mm_tv) &&
                  sj_method_is(L, ctx, tabV(mm_tv), ctx->s_GetPostInitFns,
                               ctx->fn_mod_get_post_init_fns))) {
      TValue type_tv;
      setstrV(L, &type_tv, ctx->s_ComponentPostInit);
      if (!sj_mod_has_postinit_match(L, ctx, tabV(mm_tv),
                                     &type_tv, &L->base[1])) {
        skip_postinit = 1;  /* ZERO bytes allocated, ZERO Lua calls! */
      }
    }
    if (LJ_UNLIKELY(!skip_postinit)) {
      int fns_slot;
      uint32_t idx;
      lj_state_checkstack(L, 6);
      lua_getfield(L, LUA_GLOBALSINDEX, "ModManager");
      lua_getfield(L, -1, "GetPostInitFns");
      lua_insert(L, -2);
      setstrV(L, L->top, ctx->s_ComponentPostInit); L->top++;
      copyTV(L, L->top, &L->base[1]); L->top++;
      lua_call(L, 3, 1);

      fns_slot = (int)(L->top - L->base) - 1;
      if (tvistab(&L->base[fns_slot]) &&
          tabref(tabV(&L->base[fns_slot])->metatable) == NULL) {
        for (idx = 1; ; idx++) {
          GCtab *pft = tabV(&L->base[fns_slot]);
          cTValue *pfn = (idx < pft->asize)
            ? arrayslot(pft, idx)
            : (pft->hmask ? lj_tab_getinth(pft, (int32_t)idx) : NULL);
          if (!pfn || tvisnil(pfn))
            break;
          lj_state_checkstack(L, 4);
          copyTV(L, L->top, pfn); L->top++;
          copyTV(L, L->top, &L->base[out_slot]); L->top++;  /* loadedcmp */
          copyTV(L, L->top, &L->base[0]); L->top++;         /* self */
          lua_call(L, 2, 0);
        }
      } else {
        lua_Integer lidx;
        for (lidx = 1; ; lidx++) {
          lj_state_checkstack(L, 5);
          lua_pushinteger(L, lidx);
          lua_gettable(L, fns_slot + 1);
          if (tvisnil(L->top - 1)) {
            L->top--;
            break;
          }
          copyTV(L, L->top, &L->base[out_slot]); L->top++;
          copyTV(L, L->top, &L->base[0]); L->top++;
          lua_call(L, 2, 0);
        }
      }
      L->top = L->base + fns_slot;
    }
  }

  /* 8. self:RegisterComponentActions(name) */
  self_t = tabV(&L->base[0]);
  if (LJ_LIKELY(sj_method_is(L, ctx, self_t, ctx->s_RegisterComponentActions,
                             ctx->fn_register_component_actions))) {
    if (!sj_register_component_actions_core(L, ctx, 0, 1)) {
      lj_state_checkstack(L, 4);
      setfuncV(L, L->top, ctx->orig_register_component_actions); L->top++;
      copyTV(L, L->top, &L->base[0]); L->top++;
      copyTV(L, L->top, &L->base[1]); L->top++;
      lua_call(L, 2, 0);
    }
  } else {
    lj_state_checkstack(L, 5);
    lua_getfield(L, 1, "RegisterComponentActions");
    copyTV(L, L->top, &L->base[0]); L->top++;
    copyTV(L, L->top, &L->base[1]); L->top++;
    lua_call(L, 2, 0);
  }

  /* 9. Return loadedcmp. */
  copyTV(L, &L->base[0], &L->base[out_slot]);
  L->top = L->base + 1;
  lj_gc_check(L);
  return 1;
}

/* ========================================================================
** Installation Helpers & Public Entry Point
** ======================================================================== */

/* Create a 2-upvalue fast C closure (upvalue 1 = orig_fn, upvalue 2 = ctx_ud),
** store it in target_tab[field_str], root it in ctx->roots, and return it.
*/
static GCfunc *sj_install_method(lua_State *L, SJCoreFastCtx *ctx,
                                 int ctx_ud_stack_idx,
                                 GCtab *target_tab, const GCstr *field_str,
                                 GCfunc *orig_fn, lua_CFunction cfunc)
{
  GCfunc *new_fn;
  lua_pushvalue(L, ctx_ud_stack_idx);  /* save ctx_ud */
  setfuncV(L, L->top, orig_fn);
  incr_top(L);
  lua_insert(L, -2);  /* stack: orig_fn, ctx_ud */
  lua_pushcclosure(L, cfunc, 2);
  new_fn = funcV(L->top - 1);
  {
    TValue *slot = lj_tab_setstr(L, target_tab, field_str);
    setfuncV(L, slot, new_fn);
    lj_gc_objbarriert(L, target_tab, new_fn);
  }
  sj_root_func(L, ctx, new_fn);
  sj_root_func(L, ctx, orig_fn);
  lua_pop(L, 1);
  return new_fn;
}

static void sj_init_ctx_strings(lua_State *L, SJCoreFastCtx *ctx)
{
  ctx->s_event_listeners       = SJ_INTERN(L, ctx, "event_listeners");
  ctx->s_event_listening       = SJ_INTERN(L, ctx, "event_listening");
  ctx->s_sg                    = SJ_INTERN(L, ctx, "sg");
  ctx->s_brain                 = SJ_INTERN(L, ctx, "brain");
  ctx->s_currentstate          = SJ_INTERN(L, ctx, "currentstate");
  ctx->s_events                = SJ_INTERN(L, ctx, "events");
  ctx->s_IsListeningForEvent   = SJ_INTERN(L, ctx, "IsListeningForEvent");
  ctx->s_HandleEvent           = SJ_INTERN(L, ctx, "HandleEvent");
  ctx->s_PushEvent             = SJ_INTERN(L, ctx, "PushEvent");
  ctx->s_PushEvent_Internal    = SJ_INTERN(L, ctx, "PushEvent_Internal");
  ctx->s_OnPushEvent           = SJ_INTERN(L, ctx, "OnPushEvent");
  ctx->s_SGManager             = SJ_INTERN(L, ctx, "SGManager");
  ctx->s_instances             = SJ_INTERN(L, ctx, "instances");
  ctx->s_haveEvents            = SJ_INTERN(L, ctx, "haveEvents");

  ctx->s_OnStop                = SJ_INTERN(L, ctx, "OnStop");
  ctx->s_children              = SJ_INTERN(L, ctx, "children");
  ctx->s_Stop                  = SJ_INTERN(L, ctx, "Stop");
  ctx->s_underscore            = SJ_INTERN(L, ctx, "_");

  ctx->s_limit                 = SJ_INTERN(L, ctx, "limit");
  ctx->s_list                  = SJ_INTERN(L, ctx, "list");
  ctx->s_onfinish              = SJ_INTERN(L, ctx, "onfinish");
  ctx->s_fn                    = SJ_INTERN(L, ctx, "fn");
  ctx->s_arg                   = SJ_INTERN(L, ctx, "arg");
  ctx->s_nexttick              = SJ_INTERN(L, ctx, "nexttick");
  ctx->s_id                    = SJ_INTERN(L, ctx, "id");
  ctx->s_period                = SJ_INTERN(L, ctx, "period");
  ctx->s_isstatic              = SJ_INTERN(L, ctx, "isstatic");
  ctx->s_attime                = SJ_INTERN(L, ctx, "attime");
  ctx->s_GetListForTimeFromNow = SJ_INTERN(L, ctx, "GetListForTimeFromNow");
  ctx->s_ExecutePeriodic       = SJ_INTERN(L, ctx, "ExecutePeriodic");
  ctx->s_Periodic              = SJ_INTERN(L, ctx, "Periodic");
  ctx->s_GetTick               = SJ_INTERN(L, ctx, "GetTick");
  ctx->s_GetTime               = SJ_INTERN(L, ctx, "GetTime");
  ctx->s_GetTickTime           = SJ_INTERN(L, ctx, "GetTickTime");
  ctx->s_TheSim                = SJ_INTERN(L, ctx, "TheSim");
  ctx->s_toarrayornil          = SJ_INTERN(L, ctx, "toarrayornil");

  ctx->s_enabledmods           = SJ_INTERN(L, ctx, "enabledmods");
  ctx->s_mods                  = SJ_INTERN(L, ctx, "mods");
  ctx->s_modname               = SJ_INTERN(L, ctx, "modname");
  ctx->s_postinitfns           = SJ_INTERN(L, ctx, "postinitfns");
  ctx->s_GetMod                = SJ_INTERN(L, ctx, "GetMod");
  ctx->s_GetPostInitFns        = SJ_INTERN(L, ctx, "GetPostInitFns");
  ctx->s_ModManager            = SJ_INTERN(L, ctx, "ModManager");
  ctx->s_ComponentPostInit     = SJ_INTERN(L, ctx, "ComponentPostInit");

  ctx->s_lower_components_shadow  = SJ_INTERN(L, ctx, "lower_components_shadow");
  ctx->s_components               = SJ_INTERN(L, ctx, "components");
  ctx->s_ReplicateComponent       = SJ_INTERN(L, ctx, "ReplicateComponent");
  ctx->s_RegisterComponentActions = SJ_INTERN(L, ctx, "RegisterComponentActions");
  ctx->s_actioncomponents         = SJ_INTERN(L, ctx, "actioncomponents");
  ctx->s_actionreplica            = SJ_INTERN(L, ctx, "actionreplica");
  ctx->s_set                      = SJ_INTERN(L, ctx, "set");
  ctx->s_ctor                     = SJ_INTERN(L, ctx, "_ctor");
  ctx->s_replica                  = SJ_INTERN(L, ctx, "replica");
  ctx->s_TheWorld                 = SJ_INTERN(L, ctx, "TheWorld");
  ctx->s_ismastersim              = SJ_INTERN(L, ctx, "ismastersim");
  ctx->s_AddTag                   = SJ_INTERN(L, ctx, "AddTag");
  ctx->s_HasTag                   = SJ_INTERN(L, ctx, "HasTag");
  ctx->s_RemoveTag                = SJ_INTERN(L, ctx, "RemoveTag");
}

/* Discover stock class.lua:181 __call proto and class.lua:28 props __index fn. */
static void sj_discover_class_helpers(lua_State *L, SJCoreFastCtx *ctx,
                                      GCtab *sample_cls)
{
  global_State *g = G(L);
  if (!ctx->class_call_ok && sample_cls != NULL) {
    GCtab *mt = tabref(sample_cls->metatable);
    if (mt != NULL) {
      cTValue *call_tv = lj_tab_getstr(mt, mmname_str(g, MM_call));
      if (sj_is_stock_lua_fn(call_tv, "class.lua")) {
        GCfunc *call_fn = funcV(call_tv);
        GCproto *pt = funcproto(call_fn);
        TValue *c_uv = NULL, *props_uv = NULL;
        uint32_t c_idx = 0, props_idx = 0;
        /* Non-tracking class.lua:181 __call has exactly 2 upvalues: props & c. */
        if (pt->sizeuv == 2 &&
            sj_find_lua_upvalue(L, call_fn, "c", &c_uv, &c_idx) &&
            sj_find_lua_upvalue(L, call_fn, "props", &props_uv, &props_idx) &&
            tvistab(c_uv) && tabV(c_uv) == sample_cls) {
          ctx->class_call_proto = pt;
          ctx->class_call_uv_c = (uint8_t)c_idx;
          ctx->class_call_uv_props = (uint8_t)props_idx;
          ctx->class_call_ok = 1;
          sj_root_func(L, ctx, call_fn);
        }
      }
    }
  }

  /* Scan ClassRegistry for any class using stock class.lua:28 props __index. */
  if (!ctx->class_prop_index_fn) {
    GCstr *s_cr = lj_str_new(L, "ClassRegistry", 13);
    cTValue *cr_tv = sj_global_getstr(L, s_cr);
    if (cr_tv && tvistab(cr_tv)) {
      GCtab *cr = tabV(cr_tv);
      GCstr *mm_idx = mmname_str(g, MM_index);
      if (cr->hmask > 0) {
        Node *node = noderef(cr->node);
        uint32_t k;
        for (k = 0; k <= cr->hmask; k++) {
          if (!tvisnil(&node[k].val) && tvistab(&node[k].key)) {
            GCtab *cls = tabV(&node[k].key);
            cTValue *idx_tv = lj_tab_getstr(cls, mm_idx);
            if (sj_is_stock_lua_fn(idx_tv, "class.lua")) {
              ctx->class_prop_index_fn = funcV(idx_tv);
              sj_root_func(L, ctx, ctx->class_prop_index_fn);
              break;
            }
          }
        }
      }
    }
  }
}

LUA_API int starvejit_install_dst_core_fast(lua_State *L)
{
  const char *env;
  int top, ctx_ud_idx;
  SJCoreFastCtx *ctx;
  int installed = 0;
  GCtab *es_tab = NULL;

  if (LJ_UNLIKELY(!L))
    return -1;

  /* Env var kill-switch: default ON unless explicitly "0". */
  env = getenv("STARVEJIT_DST_OPT_CORE_FAST");
  if (env && env[0] == '0' && env[1] == '\0')
    return 0;

  top = lua_gettop(L);
  lj_state_checkstack(L, 16);

  /* Retrieve or create per-VM SJCoreFastCtx in LUA_REGISTRYINDEX. */
  lua_pushlightuserdata(L, &sj_core_fast_ctx_key);
  lua_rawget(L, LUA_REGISTRYINDEX);
  if (lua_isuserdata(L, -1)) {
    ctx = (SJCoreFastCtx *)lua_touserdata(L, -1);
    ctx_ud_idx = lua_gettop(L);
  } else {
    lua_pop(L, 1);
    ctx = (SJCoreFastCtx *)lua_newuserdata(L, sizeof(SJCoreFastCtx));
    memset(ctx, 0, sizeof(SJCoreFastCtx));
    ctx->magic = SJ_CORE_FAST_CTX_MAGIC;
    ctx_ud_idx = lua_gettop(L);

    lua_pushlightuserdata(L, &sj_core_fast_ctx_key);
    lua_pushvalue(L, ctx_ud_idx);
    lua_rawset(L, LUA_REGISTRYINDEX);

    lua_newtable(L);
    ctx->roots = tabV(L->top - 1);
    lua_pushlightuserdata(L, &sj_core_fast_roots_key);
    lua_insert(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);

    sj_init_ctx_strings(L, ctx);
  }

  /* Locate EntityScript class table if present. */
  {
    GCstr *s_es = lj_str_new(L, "EntityScript", 12);
    cTValue *es_tv = sj_global_getstr(L, s_es);
    if (es_tv && tvistab(es_tv)) {
      es_tab = tabV(es_tv);
      if (!ctx->entityscript_mt) {
        ctx->entityscript_mt = es_tab;
        sj_root_tab(L, ctx, es_tab);
      }
      sj_discover_class_helpers(L, ctx, es_tab);
    }
  }

  /* Verify stock StateGraphInstance, SGManager, Brain for PushEvent fast paths. */
  {
    GCstr *s_sgi = lj_str_new(L, "StateGraphInstance", 18);
    cTValue *sgi_tv = sj_global_getstr(L, s_sgi);
    if (!ctx->sg_fast_ok && sgi_tv && tvistab(sgi_tv)) {
      GCtab *sgi = tabV(sgi_tv);
      cTValue *isl = lj_tab_getstr(sgi, ctx->s_IsListeningForEvent);
      if (sj_is_stock_lua_fn(isl, "stategraph.lua")) {
        ctx->sg_mt = sgi;
        ctx->stock_sg_islistening_fn = funcV(isl);
        ctx->sg_fast_ok = 1;
        sj_root_tab(L, ctx, sgi);
        sj_root_func(L, ctx, ctx->stock_sg_islistening_fn);
      }
    }
    if (!ctx->sgm_fast_ok) {
      cTValue *sgm_tv = sj_global_getstr(L, ctx->s_SGManager);
      if (sgm_tv && tvistab(sgm_tv)) {
        TValue ope;
        if (sj_resolve_field(L, ctx, tabV(sgm_tv), ctx->s_OnPushEvent, &ope) &&
            sj_is_stock_lua_fn(&ope, "stategraph.lua")) {
          ctx->sg_manager = tabV(sgm_tv);
          ctx->stock_sgm_onpushevent_fn = funcV(&ope);
          ctx->sgm_fast_ok = 1;
          sj_root_tab(L, ctx, ctx->sg_manager);
          sj_root_func(L, ctx, ctx->stock_sgm_onpushevent_fn);
        }
      }
    }
    if (!ctx->brain_fast_ok) {
      GCstr *s_br = lj_str_new(L, "Brain", 5);
      cTValue *br_tv = sj_global_getstr(L, s_br);
      if (br_tv && tvistab(br_tv)) {
        cTValue *bpe = lj_tab_getstr(tabV(br_tv), ctx->s_PushEvent);
        if (sj_is_stock_lua_fn(bpe, "brain.lua")) {
          ctx->stock_brain_pushevent_fn = funcV(bpe);
          ctx->brain_fast_ok = 1;
          sj_root_func(L, ctx, ctx->stock_brain_pushevent_fn);
        }
      }
    }
  }

  /* 1. EntityScript.ListenForEvent */
  if (es_tab) {
    GCstr *s_fn = lj_str_new(L, "ListenForEvent", 14);
    cTValue *tv = lj_tab_getstr(es_tab, s_fn);
    if (tv && tvisfunc(tv) && funcV(tv) == ctx->fn_listen_for_event) {
      installed++;
    } else if (sj_is_stock_lua_fn(tv, "entityscript.lua")) {
      ctx->fn_listen_for_event = sj_install_method(
        L, ctx, ctx_ud_idx, es_tab, s_fn, funcV(tv), sj_es_listen_for_event);
      installed++;
    }
  }

  /* 2. EntityScript.RemoveEventCallback */
  if (es_tab) {
    GCstr *s_fn = lj_str_new(L, "RemoveEventCallback", 19);
    cTValue *tv = lj_tab_getstr(es_tab, s_fn);
    if (tv && tvisfunc(tv) && funcV(tv) == ctx->fn_remove_event_callback) {
      installed++;
    } else if (sj_is_stock_lua_fn(tv, "entityscript.lua")) {
      ctx->fn_remove_event_callback = sj_install_method(
        L, ctx, ctx_ud_idx, es_tab, s_fn, funcV(tv), sj_es_remove_event_callback);
      installed++;
    }
  }

  /* 3. EntityScript.PushEvent_Internal, PushEvent, PushEventImmediate */
  if (es_tab) {
    cTValue *tv_int = lj_tab_getstr(es_tab, ctx->s_PushEvent_Internal);
    if (tv_int && tvisfunc(tv_int) && funcV(tv_int) == ctx->fn_push_event_internal) {
      installed++;
    } else if (sj_is_stock_lua_fn(tv_int, "entityscript.lua")) {
      ctx->fn_push_event_internal = sj_install_method(
        L, ctx, ctx_ud_idx, es_tab, ctx->s_PushEvent_Internal,
        funcV(tv_int), sj_es_push_event_internal);
      installed++;
    }

    if (ctx->fn_push_event_internal) {
      cTValue *tv_pe = lj_tab_getstr(es_tab, ctx->s_PushEvent);
      GCstr *s_pei = lj_str_new(L, "PushEventImmediate", 18);
      cTValue *tv_pei = lj_tab_getstr(es_tab, s_pei);
      if (tv_pe && tvisfunc(tv_pe) && funcV(tv_pe) == ctx->fn_push_event) {
        installed++;
      } else if (sj_is_stock_lua_fn(tv_pe, "entityscript.lua")) {
        ctx->fn_push_event = sj_install_method(
          L, ctx, ctx_ud_idx, es_tab, ctx->s_PushEvent,
          funcV(tv_pe), sj_es_push_event);
        installed++;
      }
      if (tv_pei && tvisfunc(tv_pei) && funcV(tv_pei) == ctx->fn_push_event_immediate) {
        installed++;
      } else if (sj_is_stock_lua_fn(tv_pei, "entityscript.lua")) {
        ctx->fn_push_event_immediate = sj_install_method(
          L, ctx, ctx_ud_idx, es_tab, s_pei,
          funcV(tv_pei), sj_es_push_event_immediate);
        installed++;
      }
    }
  }

  /* 4. BehaviourNode.Stop (+ propagate to ClassRegistry subclasses!) */
  {
    GCstr *s_bn = lj_str_new(L, "BehaviourNode", 13);
    cTValue *bn_tv = sj_global_getstr(L, s_bn);
    if (bn_tv && tvistab(bn_tv)) {
      GCtab *bn = tabV(bn_tv);
      cTValue *tv = lj_tab_getstr(bn, ctx->s_Stop);
      sj_discover_class_helpers(L, ctx, bn);
      if (tv && tvisfunc(tv) && funcV(tv) == ctx->fn_bn_stop) {
        installed++;
      } else if (sj_is_stock_lua_fn(tv, "behaviourtree.lua")) {
        GCfunc *orig_stop = funcV(tv);
        GCstr *s_cr;
        cTValue *cr_tv;
        ctx->orig_bn_stop = orig_stop;
        ctx->fn_bn_stop = sj_install_method(
          L, ctx, ctx_ud_idx, bn, ctx->s_Stop, orig_stop, sj_bn_stop);
        installed++;

        /* Propagate to existing Class(BehaviourNode, ...) shallow-copy subclasses. */
        s_cr = lj_str_new(L, "ClassRegistry", 13);
        cr_tv = sj_global_getstr(L, s_cr);
        if (cr_tv && tvistab(cr_tv) && tabV(cr_tv)->hmask > 0) {
          GCtab *cr = tabV(cr_tv);
          Node *node = noderef(cr->node);
          uint32_t k;
          for (k = 0; k <= cr->hmask; k++) {
            if (!tvisnil(&node[k].val) && tvistab(&node[k].key)) {
              GCtab *sub = tabV(&node[k].key);
              cTValue *st = lj_tab_getstr(sub, ctx->s_Stop);
              if (st && tvisfunc(st) && funcV(st) == orig_stop) {
                TValue *dst = lj_tab_setstr(L, sub, ctx->s_Stop);
                setfuncV(L, dst, ctx->fn_bn_stop);
                lj_gc_objbarriert(L, sub, ctx->fn_bn_stop);
                if (tvistab(&node[k].val)) {
                  GCtab *inh = tabV(&node[k].val);
                  cTValue *ist = lj_tab_getstr(inh, ctx->s_Stop);
                  if (ist && tvisfunc(ist) && funcV(ist) == orig_stop) {
                    TValue *idst = lj_tab_setstr(L, inh, ctx->s_Stop);
                    setfuncV(L, idst, ctx->fn_bn_stop);
                    lj_gc_objbarriert(L, inh, ctx->fn_bn_stop);
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  /* 5. Periodic.Cancel + Scheduler.ExecutePeriodic + Scheduler.ExecuteInTime */
  {
    cTValue *per_tv = sj_global_getstr(L, ctx->s_Periodic);
    GCstr *s_sch = lj_str_new(L, "Scheduler", 9);
    cTValue *sch_tv = sj_global_getstr(L, s_sch);
    GCtab *sch_tab = NULL;

    /* Note: in real DST scripts/scheduler.lua, `Scheduler` is a local class
    ** and global `scheduler = Scheduler()` holds `Scheduler` as its metatable!
    */
    if (sch_tv && tvistab(sch_tv)) {
      sch_tab = tabV(sch_tv);
    } else {
      GCstr *s_sched_inst = lj_str_new(L, "scheduler", 9);
      cTValue *si_tv = sj_global_getstr(L, s_sched_inst);
      if (si_tv && tvistab(si_tv))
        sch_tab = tabref(tabV(si_tv)->metatable);
    }

    if (per_tv && tvistab(per_tv)) {
      GCtab *per = tabV(per_tv);
      GCstr *s_cancel = lj_str_new(L, "Cancel", 6);
      cTValue *tv = lj_tab_getstr(per, s_cancel);
      if (!ctx->periodic_mt) {
        ctx->periodic_mt = per;
        sj_root_tab(L, ctx, per);
      }
      sj_discover_class_helpers(L, ctx, per);
      if (tv && tvisfunc(tv) && funcV(tv) == ctx->fn_periodic_cancel) {
        installed++;
      } else if (sj_is_stock_lua_fn(tv, "scheduler.lua")) {
        ctx->fn_periodic_cancel = sj_install_method(
          L, ctx, ctx_ud_idx, per, s_cancel, funcV(tv), sj_periodic_cancel);
        installed++;
      }
    }

    if (per_tv && tvistab(per_tv) && sch_tab != NULL) {
      GCtab *per = tabV(per_tv);
      GCtab *sch = sch_tab;
      GCtab *per_mt = tabref(per->metatable);
      cTValue *p_ctor = lj_tab_getstr(per, ctx->s_ctor);
      cTValue *p_call = per_mt ? lj_tab_getstr(per_mt, mmname_str(G(L), MM_call)) : NULL;
      cTValue *gl_tv = lj_tab_getstr(sch, ctx->s_GetListForTimeFromNow);
      cTValue *ta_tv = sj_global_getstr(L, ctx->s_toarrayornil);
      int per_ok = 0;

      /* Verify Periodic._ctor (scheduler.lua), non-tracking class.lua __call
      ** (TrackClassInstances == false, props == nil), and stock GetListForTimeFromNow.
      */
      if (sj_is_stock_lua_fn(p_ctor, "scheduler.lua") &&
          sj_is_stock_lua_fn(p_call, "class.lua") &&
          sj_is_stock_lua_fn(gl_tv, "scheduler.lua") &&
          ta_tv && tvisfunc(ta_tv)) {
        GCfunc *pcall_fn = funcV(p_call);
        TValue *c_uv = NULL, *props_uv = NULL;
        if (funcproto(pcall_fn)->sizeuv == 2 &&
            sj_find_lua_upvalue(L, pcall_fn, "c", &c_uv, NULL) &&
            sj_find_lua_upvalue(L, pcall_fn, "props", &props_uv, NULL) &&
            tvistab(c_uv) && tabV(c_uv) == per && tvisnil(props_uv)) {
          per_ok = 1;
          ctx->scheduler_mt = sch;
          ctx->orig_periodic_ctor = funcV(p_ctor);
          ctx->orig_periodic_call = pcall_fn;
          ctx->orig_sched_getlist = funcV(gl_tv);
          ctx->orig_toarrayornil = funcV(ta_tv);
          ctx->has_orig_toarrayornil = 1;
          sj_root_tab(L, ctx, sch);
          sj_root_func(L, ctx, ctx->orig_periodic_ctor);
          sj_root_func(L, ctx, ctx->orig_periodic_call);
          sj_root_func(L, ctx, ctx->orig_sched_getlist);
          sj_root_func(L, ctx, ctx->orig_toarrayornil);
        }
      }

      /* Check if GetTick/GetTime/GetTickTime are stock mainfunctions.lua for
      ** 1-call TheSim:GetTick() fast path.
      */
      if (per_ok && !ctx->sched_sim_fast_ok) {
        cTValue *gt = sj_global_getstr(L, ctx->s_GetTick);
        cTValue *gtm = sj_global_getstr(L, ctx->s_GetTime);
        cTValue *gtt = sj_global_getstr(L, ctx->s_GetTickTime);
        if (sj_is_stock_lua_fn(gt, "mainfunctions.lua") &&
            sj_is_stock_lua_fn(gtm, "mainfunctions.lua") &&
            sj_is_stock_lua_fn(gtt, "mainfunctions.lua")) {
          TValue *tt_uv = NULL;
          if (sj_find_lua_upvalue(L, funcV(gtm), "ticktime", &tt_uv, NULL) &&
              tvisnumber(tt_uv) && numberVnum(tt_uv) > 0.0) {
            ctx->stock_gettick_fn = funcV(gt);
            ctx->stock_gettime_fn = funcV(gtm);
            ctx->stock_getticktime_fn = funcV(gtt);
            ctx->cached_ticktime = numberVnum(tt_uv);
            ctx->sched_sim_fast_ok = 1;
            sj_root_func(L, ctx, ctx->stock_gettick_fn);
            sj_root_func(L, ctx, ctx->stock_gettime_fn);
            sj_root_func(L, ctx, ctx->stock_getticktime_fn);
          }
        }
      }

      if (per_ok) {
        cTValue *ep_tv = lj_tab_getstr(sch, ctx->s_ExecutePeriodic);
        GCstr *s_eit = lj_str_new(L, "ExecuteInTime", 13);
        cTValue *eit_tv = lj_tab_getstr(sch, s_eit);

        if (ep_tv && tvisfunc(ep_tv) && funcV(ep_tv) == ctx->fn_sched_exec_periodic) {
          installed++;
        } else if (sj_is_stock_lua_fn(ep_tv, "scheduler.lua")) {
          ctx->fn_sched_exec_periodic = sj_install_method(
            L, ctx, ctx_ud_idx, sch, ctx->s_ExecutePeriodic,
            funcV(ep_tv), sj_sched_exec_periodic);
          installed++;
        }

        if (ctx->fn_sched_exec_periodic) {
          if (eit_tv && tvisfunc(eit_tv) && funcV(eit_tv) == ctx->fn_sched_exec_in_time) {
            installed++;
          } else if (sj_is_stock_lua_fn(eit_tv, "scheduler.lua")) {
            ctx->fn_sched_exec_in_time = sj_install_method(
              L, ctx, ctx_ud_idx, sch, s_eit,
              funcV(eit_tv), sj_sched_exec_in_time);
            installed++;
          }
        }
      }
    }
  }

  /* 6. ModWrangler.GetPostInitFns (used by ModManager) */
  {
    GCstr *s_mw = lj_str_new(L, "ModWrangler", 11);
    cTValue *mw_tv = sj_global_getstr(L, s_mw);
    cTValue *mm_tv = sj_global_getstr(L, ctx->s_ModManager);
    GCtab *target_mw = NULL;

    if (mw_tv && tvistab(mw_tv)) {
      target_mw = tabV(mw_tv);
      ctx->mod_wrangler_mt = target_mw;
      sj_root_tab(L, ctx, target_mw);
    } else if (mm_tv && tvistab(mm_tv)) {
      /* Fallback if ModWrangler global isn't exposed (e.g. minimal harness). */
      GCtab *mm = tabV(mm_tv);
      target_mw = tabref(mm->metatable) ? tabref(mm->metatable) : mm;
    }

    if (mm_tv && tvistab(mm_tv)) {
      ctx->mod_manager = tabV(mm_tv);
      sj_root_tab(L, ctx, ctx->mod_manager);
    }

    if (target_mw) {
      cTValue *gm_tv = lj_tab_getstr(target_mw, ctx->s_GetMod);
      cTValue *pif_tv = lj_tab_getstr(target_mw, ctx->s_GetPostInitFns);
      if (sj_is_stock_lua_fn(gm_tv, "mods.lua")) {
        ctx->stock_mod_getmod_fn = funcV(gm_tv);
        sj_root_func(L, ctx, ctx->stock_mod_getmod_fn);
      }
      if (pif_tv && tvisfunc(pif_tv) && funcV(pif_tv) == ctx->fn_mod_get_post_init_fns) {
        installed++;
      } else if (sj_is_stock_lua_fn(pif_tv, "mods.lua")) {
        ctx->fn_mod_get_post_init_fns = sj_install_method(
          L, ctx, ctx_ud_idx, target_mw, ctx->s_GetPostInitFns,
          funcV(pif_tv), sj_mod_get_post_init_fns);
        installed++;
      }
    }
  }

  /* 7a. EntityScript.ReplicateComponent */
  if (es_tab) {
    cTValue *tv = lj_tab_getstr(es_tab, ctx->s_ReplicateComponent);
    if (tv && tvisfunc(tv) && funcV(tv) == ctx->fn_replicate_component) {
      installed++;
    } else if (sj_is_stock_lua_fn(tv, "entityreplica.lua")) {
      TValue *rc_uv = NULL, *rep_uv = NULL;
      if (sj_find_lua_upvalue(L, funcV(tv), "REPLICATABLE_COMPONENTS", &rc_uv, NULL) &&
          tvistab(rc_uv) && tabref(tabV(rc_uv)->metatable) == NULL) {
        ctx->replicatable_components = tabV(rc_uv);
        sj_root_tab(L, ctx, ctx->replicatable_components);
        if (sj_find_lua_upvalue(L, funcV(tv), "Replicas", &rep_uv, NULL) &&
            tvistab(rep_uv) && tabref(tabV(rep_uv)->metatable) == NULL) {
          ctx->replicas_cache = tabV(rep_uv);
          sj_root_tab(L, ctx, ctx->replicas_cache);
        }
        ctx->orig_replicate_component = funcV(tv);
        ctx->fn_replicate_component = sj_install_method(
          L, ctx, ctx_ud_idx, es_tab, ctx->s_ReplicateComponent,
          funcV(tv), sj_es_replicate_component);
        installed++;
      }
    }
  }

  /* 7b. EntityScript.RegisterComponentActions */
  if (es_tab) {
    cTValue *tv = lj_tab_getstr(es_tab, ctx->s_RegisterComponentActions);
    if (tv && tvisfunc(tv) && funcV(tv) == ctx->fn_register_component_actions) {
      installed++;
    } else if (sj_is_stock_lua_fn(tv, "componentactions.lua")) {
      TValue *aci_uv = NULL, *maci_uv = NULL;
      if (sj_find_lua_upvalue(L, funcV(tv), "ACTION_COMPONENT_IDS", &aci_uv, NULL) &&
          tvistab(aci_uv) && tabref(tabV(aci_uv)->metatable) == NULL &&
          sj_find_lua_upvalue(L, funcV(tv), "MOD_ACTION_COMPONENT_IDS", &maci_uv, NULL) &&
          tvistab(maci_uv) && tabref(tabV(maci_uv)->metatable) == NULL) {
        ctx->action_component_ids = tabV(aci_uv);
        ctx->mod_action_component_ids = tabV(maci_uv);
        ctx->orig_register_component_actions = funcV(tv);
        sj_root_tab(L, ctx, ctx->action_component_ids);
        sj_root_tab(L, ctx, ctx->mod_action_component_ids);
        ctx->fn_register_component_actions = sj_install_method(
          L, ctx, ctx_ud_idx, es_tab, ctx->s_RegisterComponentActions,
          funcV(tv), sj_es_register_component_actions);
        installed++;
      }
    }
  }

  /* 7c. EntityScript.AddComponent (ONLY if all sub-primitives verified stock!) */
  if (es_tab && ctx->fn_mod_get_post_init_fns &&
      ctx->fn_replicate_component && ctx->fn_register_component_actions) {
    GCstr *s_ac = lj_str_new(L, "AddComponent", 12);
    cTValue *tv = lj_tab_getstr(es_tab, s_ac);
    if (tv && tvisfunc(tv) && funcV(tv) == ctx->fn_add_component) {
      installed++;
    } else if (sj_is_stock_lua_fn(tv, "entityscript.lua")) {
      TValue *lc_uv = NULL, *cmps_uv = NULL;
      if (sj_find_lua_upvalue(L, funcV(tv), "LoadComponent", &lc_uv, NULL) &&
          sj_is_stock_lua_fn(lc_uv, "entityscript.lua") &&
          sj_find_lua_upvalue(L, funcV(lc_uv), "Components", &cmps_uv, NULL) &&
          tvistab(cmps_uv) && tabref(tabV(cmps_uv)->metatable) == NULL) {
        ctx->orig_load_component = funcV(lc_uv);
        ctx->components_cache = tabV(cmps_uv);
        sj_root_func(L, ctx, ctx->orig_load_component);
        sj_root_tab(L, ctx, ctx->components_cache);
        ctx->fn_add_component = sj_install_method(
          L, ctx, ctx_ud_idx, es_tab, s_ac,
          funcV(tv), sj_es_add_component);
        installed++;
      }
    }
  }

  lua_settop(L, top);
  return installed;
}

/* Transparently unwrap our fast C wrapper to its original stock Lua closure
** (upvalue 1) so debug.getupvalue / debug.setupvalue (e.g. Insight mod) see
** the exact original Lua upvalue names and values.
*/
LJ_FUNC cTValue *sj_core_fast_unwrap_orig(cTValue *o)
{
  if (o && tvisfunc(o)) {
    GCfunc *fn = funcV(o);
    if (iscfunc(fn) && fn->c.nupvalues == 2 &&
        tvisfunc(&fn->c.upvalue[0]) && isluafunc(funcV(&fn->c.upvalue[0])) &&
        tvisudata(&fn->c.upvalue[1])) {
      GCudata *ud = udataV(&fn->c.upvalue[1]);
      if (ud->len == sizeof(SJCoreFastCtx)) {
        const SJCoreFastCtx *ctx = (const SJCoreFastCtx *)uddata(ud);
        if (ctx->magic == SJ_CORE_FAST_CTX_MAGIC)
          return &fn->c.upvalue[0];
      }
    }
  }
  return NULL;
}

LUA_API int starvejit_is_dst_core_fast_fn(lua_State *L, int idx)
{
  cTValue *o;
  if (idx > 0) {
    o = L->base + (idx - 1);
    if (o >= L->top) return 0;
  } else if (idx < 0 && idx > LUA_REGISTRYINDEX) {
    o = L->top + idx;
    if (o < L->base) return 0;
  } else {
    return 0;
  }
  return sj_core_fast_unwrap_orig(o) != NULL ? 1 : 0;
}
