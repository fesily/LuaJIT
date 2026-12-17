/*
** Fast function call recorder.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#define lj_ffrecord_c
#define LUA_CORE

#include "lj_obj.h"

#if LJ_HASJIT

#include "lj_err.h"
#include "lj_gc.h"
#include "lj_buf.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_frame.h"
#include "lj_bc.h"
#include "lj_ff.h"
#include "lj_ir.h"
#include "lj_jit.h"
#include "lj_ircall.h"
#include "lj_iropt.h"
#include "lj_trace.h"
#include "lj_snap.h"
#include "lj_record.h"
#include "lj_ffrecord.h"
#include "lj_crecord.h"
#include "lj_dispatch.h"
#include "lj_vm.h"
#include "lj_strscan.h"
#include "lj_strfmt.h"
#include "lj_serialize.h"
#ifdef STARVEJIT
#include "luajit.h"
#include "lj_mjit.h"
#endif

/* Some local macros to save typing. Undef'd at the end. */
#define IR(ref)			(&J->cur.ir[(ref)])

/* Pass IR on to next optimization in chain (FOLD). */
#define emitir(ot, a, b)	(lj_ir_set(J, (ot), (a), (b)), lj_opt_fold(J))

/* -- Fast function recording handlers ------------------------------------ */

/* Conventions for fast function call handlers:
**
** The argument slots start at J->base[0]. All of them are guaranteed to be
** valid and type-specialized references. J->base[J->maxslot] is set to 0
** as a sentinel. The runtime argument values start at rd->argv[0].
**
** In general fast functions should check for presence of all of their
** arguments and for the correct argument types. Some simplifications
** are allowed if the interpreter throws instead. But even if recording
** is aborted, the generated IR must be consistent (no zero-refs).
**
** The number of results in rd->nres is set to 1. Handlers that return
** a different number of results need to override it. A negative value
** prevents return processing (e.g. for pending calls).
**
** Results need to be stored starting at J->base[0]. Return processing
** moves them to the right slots later.
**
** The per-ffid auxiliary data is the value of the 2nd part of the
** LJLIB_REC() annotation. This allows handling similar functionality
** in a common handler.
*/

/* Type of handler to record a fast function. */
typedef void (LJ_FASTCALL *RecordFunc)(jit_State *J, RecordFFData *rd);

/* Get runtime value of int argument. */
static int32_t argv2int(jit_State *J, TValue *o)
{
  if (!lj_strscan_numberobj(o))
    lj_trace_err(J, LJ_TRERR_BADTYPE);
  return numberVint(o);
}

/* Get runtime value of string argument. */
static GCstr *argv2str(jit_State *J, TValue *o)
{
  if (LJ_LIKELY(tvisstr(o))) {
    return strV(o);
  } else {
    GCstr *s;
    if (!tvisnumber(o))
      lj_trace_err(J, LJ_TRERR_BADTYPE);
    s = lj_strfmt_number(J->L, o);
    setstrV(J->L, o, s);
    return s;
  }
}

/* Return number of results wanted by caller. */
static ptrdiff_t results_wanted(jit_State *J)
{
  TValue *frame = J->L->base-1;
  if (frame_islua(frame))
    return (ptrdiff_t)bc_b(frame_pc(frame)[-1]) - 1;
  else
    return -1;
}

static TValue *rec_stop_stitch_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  jit_State *J = (jit_State *)ud;
  lj_record_stop(J, LJ_TRLINK_STITCH, 0);
  UNUSED(L); UNUSED(dummy);
  return NULL;
}

/* Trace stitching: add continuation below frame to start a new trace. */
static void recff_stitch(jit_State *J)
{
  ASMFunction cont = lj_cont_stitch;
  lua_State *L = J->L;
  TValue *base = L->base;
  BCReg nslot = J->maxslot + 1 + LJ_FR2;
  TValue *nframe = base + 1 + LJ_FR2;
  const BCIns *pc = frame_pc(base-1);
  TValue *pframe = frame_prevl(base-1);
  int errcode;

  /* Move func + args up in IR slots and insert continuation. */
  lj_assertJ(J->baseslot >= 1+LJ_FR2, "bad baseslot in recff_stitch");
  lj_assertJ(J->base[-1-LJ_FR2] == 0 || tref_isfunc(J->base[-1-LJ_FR2]),
	     "non-func frame slot in recff_stitch");
  memmove(&J->base[1], &J->base[-1-LJ_FR2], sizeof(TRef)*nslot);
#if LJ_FR2
  J->base[2] = TREF_FRAME;
  J->base[-1] = lj_ir_k64(J, IR_KNUM, u64ptr(contptr(cont)));
  J->base[0] = lj_ir_k64(J, IR_KNUM, u64ptr(pc)) | TREF_CONT;
#else
  J->base[0] = lj_ir_kptr(J, contptr(cont)) | TREF_CONT;
#endif
  J->ktrace = tref_ref((J->base[-1-LJ_FR2] = lj_ir_ktrace(J)));
  J->base += 2 + LJ_FR2;
  J->baseslot += 2 + LJ_FR2;
  J->framedepth++;
#ifdef STARVEJIT
  if (J->framedepth > (int32_t)J->cur.sj_max_fdepth)
    J->cur.sj_max_fdepth = (J->framedepth > 255) ? 255 : (uint8_t)J->framedepth;
  if (J->sj_tc_rec_len > 0 &&
      J->sj_tc_rec_slot[J->sj_tc_rec_len - 1] == (uint8_t)(J->baseslot - (2 + LJ_FR2)) &&
      J->baseslot <= 255)
    J->sj_tc_rec_slot[J->sj_tc_rec_len - 1] = (uint8_t)J->baseslot;
#endif

  /* Ditto for the Lua stack. */
  memmove(&base[1], &base[-1-LJ_FR2], sizeof(TValue)*nslot);
  setframe_ftsz(nframe, ((char *)nframe - (char *)pframe) + FRAME_CONT);
  setcont(base-LJ_FR2, cont);
  setframe_pc(base, pc);
  setnilV(base-1-LJ_FR2);  /* Incorrect, but rec_check_slots() won't run anymore. */
  L->base += 2 + LJ_FR2;
  L->top += 2 + LJ_FR2;

  errcode = lj_vm_cpcall(L, NULL, J, rec_stop_stitch_cp);

  /* Undo Lua stack changes. */
  memmove(&base[-1-LJ_FR2], &base[1], sizeof(TValue)*nslot);
  setframe_pc(base-1, pc);
  L->base -= 2 + LJ_FR2;
  L->top -= 2 + LJ_FR2;

  if (errcode) {
    if (errcode == LUA_ERRRUN)
      copyTV(L, L->top-1, L->top + (1 + LJ_FR2));
    else
      setintV(L->top-1, (int32_t)LJ_TRERR_RECERR);
    lj_err_throw(L, errcode);  /* Propagate errors. */
  }
}

/* Fallback handler for fast functions that are not recorded (yet). */
static void LJ_FASTCALL recff_nyi(jit_State *J, RecordFFData *rd)
{
  if (J->cur.nins < (IRRef)J->param[JIT_P_minstitch] + REF_BASE) {
    lj_trace_err_info(J, LJ_TRERR_TRACEUV);
  } else {
    /* Can only stitch from Lua call. */
    if (J->framedepth && frame_islua(J->L->base-1)) {
      BCOp op = bc_op(*frame_pc(J->L->base-1));
      /* Stitched trace cannot start with *M op with variable # of args. */
      if (!(op == BC_CALLM || op == BC_CALLMT ||
	    op == BC_RETM || op == BC_TSETM)) {
	switch (J->fn->c.ffid) {
	case FF_error:
	case FF_debug_sethook:
	case FF_jit_flush:
	  break;  /* Don't stitch across special builtins. */
	default:
	  recff_stitch(J);  /* Use trace stitching. */
	  rd->nres = -1;
	  return;
	}
      }
    }
    /* Otherwise stop trace and return to interpreter. */
    lj_record_stop(J, LJ_TRLINK_RETURN, 0);
    rd->nres = -1;
  }
}

/* Fallback handler for unsupported variants of fast functions. */
#define recff_nyiu	recff_nyi

#ifdef STARVEJIT
/* -- Direct in-trace recording of proven leaf lua_CFunction calls -------- */

static uint64_t sj_ccall_uv0_key(GCfunc *fn)
{
  if (fn->c.nupvalues == 0) return 0;
  if (tvislightud(&fn->c.upvalue[0]) || tvisnum(&fn->c.upvalue[0]))
    return fn->c.upvalue[0].u64;
  if (tvisstr(&fn->c.upvalue[0]))
    return (uint64_t)strV(&fn->c.upvalue[0])->sid | (1ULL << 63);
  return 1ULL;
}

static SJCCallEntry *sj_ccall_lookup(jit_State *J, GCfunc *fn, int create)
{
  uint64_t fkey = (uint64_t)(uintptr_t)fn->c.f;
  uint64_t uv0 = sj_ccall_uv0_key(fn);
  uint32_t h, mask = SJ_CCALL_HTSIZE - 1, step;
  if (LJ_UNLIKELY(!J->sj_ccall_ht)) {
    if (!create) return NULL;
    J->sj_ccall_ht = lj_mem_newvec(J->L, SJ_CCALL_HTSIZE, SJCCallEntry);
    memset(J->sj_ccall_ht, 0, SJ_CCALL_HTSIZE * sizeof(SJCCallEntry));
  }
  h = (uint32_t)((fkey >> 4) ^ (fkey >> 16) ^ uv0 ^ (uv0 >> 32)) & mask;
  for (step = 0; step < 64; step++) {
    SJCCallEntry *e = &J->sj_ccall_ht[(h + step) & mask];
    if (e->f == fn->c.f && e->uv0 == uv0)
      return e;
    if (e->f == NULL) {
      if (!create) return NULL;
      e->f = fn->c.f;
      e->uv0 = uv0;
      e->poly_exits = 0;
      e->flags = 0;
      return e;
    }
  }
  return NULL;
}

void sj_ccall_blacklist(lua_State *L, GCfunc *fn)
{
  global_State *g = G(L);
  if (fn && iscfunc(fn)) {
    jit_State *J = G2J(g);
    SJCCallEntry *e = sj_ccall_lookup(J, fn, 1);
    if (e) e->flags |= SJ_CCALL_BLACKLIST;
    if (g->sj_ccall_depth > 0 || !g->sj_recording_ccall)
      g->sj_ccall_need_flush = 1;
  } else if (fn && isluafunc(fn)) {
    funcproto(fn)->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_NO_BRIDGE;
    if (g->sj_ccall_depth > 0 || !g->sj_recording_ccall)
      g->sj_ccall_need_flush = 1;
  }
}

#define SJ_CCALL_MAX_DEPTH	8u

typedef struct SJCCallFrame {
  struct SJCCallFrame *prev;
  GCfunc *active_fn;
  GCRef active_L;
  TValue *saved_stack;
  TValue *saved_base;
  TValue *saved_jit_base;
  uint32_t traceno;
  uint8_t in_jit_ccall;
  uint8_t force_exit;
} SJCCallFrame;

static LJ_AINLINE void sj_ccall_frame_push(global_State *g, lua_State *L,
  SJCCallFrame *save, GCfunc *fn, TValue *saved_stack, TValue *saved_base,
  TValue *jit_base, int32_t saved_vmstate, uint8_t is_c)
{
  if (LJ_LIKELY(g->sj_ccall_depth == 0)) {
    g->sj_saved_gc_threshold = g->gc.threshold;
    g->gc.threshold = LJ_MAX_MEM;
  } else {
    save->prev = g->sj_ccall_prev;
    save->active_fn = g->sj_active_ccall_fn;
    save->active_L = g->sj_active_ccall_L;
    save->saved_stack = g->sj_saved_stack;
    save->saved_base = g->sj_saved_base;
    save->saved_jit_base = g->sj_saved_jit_base;
    save->traceno = (g->sj_in_jit_ccall && saved_vmstate > 0 &&
                     g->sj_ccall_traceno == 0)
                      ? (uint32_t)saved_vmstate : g->sj_ccall_traceno;
    save->in_jit_ccall = g->sj_in_jit_ccall;
    save->force_exit = g->sj_ccall_force_exit;
    g->sj_ccall_prev = save;
  }
  g->sj_ccall_traceno = (saved_vmstate > 0) ? (uint32_t)saved_vmstate : 0u;
  g->sj_saved_stack = saved_stack;
  g->sj_saved_base = saved_base;
  g->sj_saved_jit_base = jit_base;
  g->sj_active_ccall_fn = fn;
  setgcref(g->sj_active_ccall_L, obj2gco(L));
  g->sj_ccall_force_exit = 0;
  g->sj_in_jit_ccall = is_c;
  g->sj_ccall_depth++;
}

static LJ_AINLINE uint8_t sj_ccall_frame_pop(global_State *g, uint8_t extra_force)
{
  uint8_t my_force = (uint8_t)(g->sj_ccall_force_exit | g->sj_ccall_need_flush | extra_force);
  g->sj_ccall_depth--;
  if (LJ_LIKELY(g->sj_ccall_depth == 0)) {
    g->sj_ccall_prev = NULL;
    g->sj_in_jit_ccall = 0;
    g->sj_ccall_force_exit = 0;
    g->sj_ccall_traceno = 0;
    setgcrefnull(g->sj_active_ccall_L);
    g->gc.threshold = g->sj_saved_gc_threshold;
  } else {
    SJCCallFrame *p = g->sj_ccall_prev;
    g->sj_ccall_prev = p->prev;
    g->sj_active_ccall_fn = p->active_fn;
    g->sj_active_ccall_L = p->active_L;
    g->sj_saved_stack = p->saved_stack;
    g->sj_saved_base = p->saved_base;
    g->sj_saved_jit_base = p->saved_jit_base;
    g->sj_ccall_traceno = p->traceno;
    g->sj_in_jit_ccall = p->in_jit_ccall;
    /* Propagate global invalidations (flush/hook/GC/stack-grow) outward to outer T2 frames. */
    g->sj_ccall_force_exit = (uint8_t)(p->force_exit | my_force);
    /* Keep g->gc.threshold == LJ_MAX_MEM while outer T2 frames remain on C stack. */
  }
  return my_force;
}

void sj_ccall_mark_no_bridge_chain(global_State *g)
{
  SJCCallFrame *p;
  g->sj_ccall_need_flush = 1;
  g->sj_ccall_force_exit = 1;
  if (g->sj_active_ccall_fn && isluafunc(g->sj_active_ccall_fn))
    funcproto(g->sj_active_ccall_fn)->sj_mjit_flags |=
        (uint16_t)SJ_MJIT_F_NO_BRIDGE;
  for (p = g->sj_ccall_prev; p != NULL; p = p->prev) {
    if (p->active_fn && isluafunc(p->active_fn))
      funcproto(p->active_fn)->sj_mjit_flags |=
          (uint16_t)SJ_MJIT_F_NO_BRIDGE;
  }
}

void sj_ccall_abort_cleanup(global_State *g)
{
  g->sj_ccall_poly_flag = 0;
  g->sj_ccall_poly_nwant = 0;
  g->sj_ccall_poly_multres = 0;
  if (g->sj_in_jit_ccall || g->sj_ccall_depth) {
    lua_State *L = gcref(g->sj_active_ccall_L)
                     ? gco2th(gcref(g->sj_active_ccall_L))
                     : gco2th(gcref(g->cur_L));
    TValue *cur_stack = tvref(L->stack);
    uint8_t grew = 0;
    setgcref(g->cur_L, obj2gco(L));
    sj_ccall_blacklist(L, g->sj_active_ccall_fn);
    if (LJ_UNLIKELY(cur_stack != g->sj_saved_stack)) {
      ptrdiff_t delta = (char *)cur_stack - (char *)g->sj_saved_stack;
      setmref(g->jit_base, (TValue *)((char *)g->sj_saved_jit_base + delta));
      L->base = (TValue *)((char *)g->sj_saved_base + delta);
      grew = 1;
    } else {
      setmref(g->jit_base, g->sj_saved_jit_base);
      L->base = g->sj_saved_base;
    }
    g->sj_ccall_grow_need = 0;
    /* Pop ONLY the active (innermost throwing) frame; outer T2->T1 frames remain live on C stack! */
    if (g->sj_ccall_depth > 0) {
      (void)sj_ccall_frame_pop(g, grew);
    } else {
      g->sj_in_jit_ccall = 0;
      g->sj_ccall_force_exit = 0;
      g->sj_ccall_traceno = 0;
      setgcrefnull(g->sj_active_ccall_L);
      g->gc.threshold = g->sj_saved_gc_threshold;
    }
    /* Leave L->top intact so lj_trace_exit can copy L->top[-1] (error obj). */
  }
}

static int sj_ccall_match_entry(lua_State *L, cTValue *frame, GCRef active_L,
                                TValue *saved_stack, TValue *saved_jb,
                                cTValue **out_jb)
{
  uintptr_t jb_ofs;
  cTValue *jb;
  if (gcref(active_L) != obj2gco(L) || !saved_jb || !saved_stack)
    return 0;
  jb_ofs = (uintptr_t)saved_jb - (uintptr_t)saved_stack;
  jb = (cTValue *)((const char *)tvref(L->stack) + jb_ofs);
  if (frame > jb - 1 && frame_prevd(frame) == jb - 1) {
    if (out_jb) *out_jb = jb;
    return 1;
  }
  return 0;
}

int sj_ccall_is_synthetic_cframe(lua_State *L, cTValue *frame)
{
  global_State *g = G(L);
  SJCCallFrame *p;
  if (g->sj_ccall_depth == 0 || !frame || !frame_isc(frame))
    return 0;
  if (sj_ccall_match_entry(L, frame, g->sj_active_ccall_L,
                           g->sj_saved_stack, g->sj_saved_jit_base, NULL))
    return 1;
  for (p = g->sj_ccall_prev; p != NULL; p = p->prev) {
    if (sj_ccall_match_entry(L, frame, p->active_L,
                             p->saved_stack, p->saved_jit_base, NULL))
      return 1;
  }
  return 0;
}

int sj_ccall_find_synthetic_index(lua_State *L, cTValue *frame)
{
  cTValue *f = L->base - 1, *bot = tvref(L->stack) + LJ_FR2;
  int idx = 0;
  while (f > bot) {
    if (sj_ccall_is_synthetic_cframe(L, f)) {
      if (f == frame)
        return idx;
      idx++;
    }
    f = frame_prev(f);
  }
  return -1;
}

int sj_ccall_nth_synthetic_cframe(lua_State *L, int idx, cTValue **out_frame)
{
  cTValue *f = L->base - 1, *bot = tvref(L->stack) + LJ_FR2;
  int cur = 0;
  while (f > bot) {
    if (sj_ccall_is_synthetic_cframe(L, f)) {
      if (cur == idx) {
        *out_frame = f;
        return 1;
      }
      cur++;
    }
    f = frame_prev(f);
  }
  return 0;
}

#if LJ_FR2
static int sj_snap_find_slot(SnapEntry *map, MSize nent, uint32_t slot,
                             SnapEntry *out_sn)
{
  MSize i;
  for (i = 0; i < nent; i++) {
    if ((uint32_t)snap_slot(map[i]) == slot) {
      *out_sn = map[i];
      return 1;
    }
  }
  return 0;
}
#endif

int sj_ccall_recover_frames(lua_State *L, cTValue *syn_frame,
                            SJCCallInlineFrame *out, int max_out)
{
#if LJ_FR2
  global_State *g = G(L);
  jit_State *J = G2J(g);
  cTValue *jb = NULL;
  TraceNo tr = 0;
  GCtrace *T;
  uint32_t live_safe_ofs;
  IRRef ref, match_ref = 0;
  SnapNo sno;
  SnapShot *snap = NULL;
  SnapEntry *map;
  MSize nent;
  const BCIns *cur_retpc;
  uint32_t cur_bs;
  cTValue *root_slot0;
  int n = 0, guard = 0;

  if (g->sj_ccall_depth == 0 || !syn_frame || !frame_isc(syn_frame) ||
      !out || max_out <= 0)
    return 0;

  if (sj_ccall_match_entry(L, syn_frame, g->sj_active_ccall_L,
                           g->sj_saved_stack, g->sj_saved_jit_base, &jb)) {
    tr = (g->sj_in_jit_ccall && g->vmstate > 0)
           ? (TraceNo)g->vmstate : (TraceNo)g->sj_ccall_traceno;
  } else {
    SJCCallFrame *p;
    for (p = g->sj_ccall_prev; p != NULL; p = p->prev) {
      if (sj_ccall_match_entry(L, syn_frame, p->active_L,
                               p->saved_stack, p->saved_jit_base, &jb)) {
        tr = (TraceNo)p->traceno;
        break;
      }
    }
  }
  if (!jb || tr == 0 || tr >= J->sizetrace)
    return 0;
  T = traceref(J, tr);
  if (!T || !T->ir || !T->snap || !T->snapmap)
    return 0;

  live_safe_ofs = (uint32_t)((size_t)frame_sized(syn_frame) / sizeof(TValue)) -
                  (1u + LJ_FR2);
  for (ref = REF_BIAS; ref < T->nins; ref++) {
    IRIns *ir = &T->ir[ref];
    if (ir->o == IR_CALLS && ir->op2 == IRCALL_sj_jit_ccall) {
      IRIns *c3 = &T->ir[ir->op1];
      if (c3->o == IR_CARG) {
        IRIns *c2 = &T->ir[c3->op1];
        if (c2->o == IR_CARG) {
          IRIns *c1 = &T->ir[c2->op1];
          if (c1->o == IR_CARG && T->ir[c1->op2].o == IR_KINT) {
            uint32_t meta = (uint32_t)T->ir[c1->op2].i;
            if (((meta >> 18) & 0xfffu) == live_safe_ofs) {
              match_ref = ref;
              break;
            }
          }
        }
      }
    }
  }
  if (!match_ref)
    return 0;

  for (sno = 0; sno < T->nsnap; sno++) {
    if (T->snap[sno].ref > match_ref) {
      snap = &T->snap[sno];
      break;
    }
  }
  if (!snap)
    return 0;

  map = &T->snapmap[snap->mapofs];
  nent = snap->nent;
  cur_retpc = snap_pc(&map[nent]);
  cur_bs = 2u + (uint32_t)(map[nent + LJ_BE] & 0xffu);
  root_slot0 = jb - 2;

  while (cur_bs >= 2u && n < max_out && ++guard <= 64) {
    GCfunc *fn = NULL;
    GCproto *pt = NULL;
    SnapEntry sn;
    uint32_t s_fn;
    uint8_t tc_cnt = 0;
    int k;

    if (cur_bs > 2u && sj_snap_find_slot(map, nent, cur_bs - 1u, &sn)) {
      IRRef rpc = snap_ref(sn);
      if (rpc != REF_NIL && T->ir[rpc].o == IR_KNUM) {
        TValue ftv;
        ftv.u64 = ir_k64(&T->ir[rpc])->u64;
        if (frame_isvarg(&ftv)) {
          uint32_t vd = (uint32_t)((size_t)frame_sized(&ftv) / sizeof(TValue));
          if (vd == 0 || vd > cur_bs - 2u)
            break;
          cur_bs -= vd;
        }
      }
    }

    s_fn = cur_bs - 2u;
    if (sj_snap_find_slot(map, nent, s_fn, &sn) && snap_ref(sn) != REF_NIL) {
      IRIns *ir_fn = &T->ir[snap_ref(sn)];
      if (ir_fn->o == IR_KGC && irt_type(ir_fn->t) == IRT_FUNC) {
        fn = ir_kfunc(ir_fn);
        if (isluafunc(fn)) pt = funcproto(fn);
      } else if (ir_fn->o == IR_SLOAD) {
        cTValue *tv = &root_slot0[ir_fn->op1];
        if (tv < syn_frame && tvisfunc(tv) && isluafunc(funcV(tv))) {
          fn = funcV(tv);
          pt = funcproto(fn);
        }
      } else if (ir_fn->o == IR_CALLA &&
                 ir_fn->op2 == IRCALL_sj_func_newL_imm) {
        IRIns *ca = &T->ir[ir_fn->op1];
        if (ca->o == IR_CARG && T->ir[ca->op1].o == IR_KGC)
          pt = gco2pt(ir_kgc(&T->ir[ca->op1]));
      }
    }
    if (!pt && s_fn == 0 &&
        tvisfunc(&root_slot0[0]) && isluafunc(funcV(&root_slot0[0]))) {
      fn = funcV(&root_slot0[0]);
      pt = funcproto(fn);
    }
    if (!pt || !cur_retpc ||
        cur_retpc <= proto_bc(pt) || cur_retpc > proto_bc(pt) + pt->sizebc)
      break;

    for (k = 0; k < 2 && snap->sj_tc_cnt[k] != 0; k++) {
      if (snap->sj_tc_slot[k] == cur_bs)
        tc_cnt = snap->sj_tc_cnt[k];
    }
    if (snap->sj_tc_ovf_idx != 0 && T->sj_tc_ovf != NULL) {
      const SJSnapTcOvf *ovf = &T->sj_tc_ovf[snap->sj_tc_ovf_idx - 1];
      for (k = 0; k < (int)ovf->len; k++) {
        if (ovf->slot[k] == cur_bs)
          tc_cnt = ovf->cnt[k];
      }
    }

    out[n].fn = fn;
    out[n].pt = pt;
    out[n].retpc = cur_retpc;
    out[n].baseslot = (uint8_t)(cur_bs <= 255u ? cur_bs : 255u);
    out[n].tc_cnt = tc_cnt;
    n++;

    if (cur_bs == 2u)
      break;
    if (!sj_snap_find_slot(map, nent, cur_bs - 1u, &sn))
      break;
    {
      IRRef rpc = snap_ref(sn);
      TValue ftv;
      if (rpc == REF_NIL || T->ir[rpc].o != IR_KNUM)
        break;
      ftv.u64 = ir_k64(&T->ir[rpc])->u64;
      if (frame_islua(&ftv)) {
        const BCIns *next_retpc = frame_pc(&ftv);
        uint32_t ld = 1u + LJ_FR2 + bc_a(next_retpc[-1]);
        if (ld > cur_bs - 2u)
          break;
        cur_bs -= ld;
        cur_retpc = next_retpc;
      } else if (frame_iscont(&ftv) && cur_bs >= 4u &&
                 sj_snap_find_slot(map, nent, cur_bs - 3u, &sn) &&
                 snap_ref(sn) != REF_NIL && T->ir[snap_ref(sn)].o == IR_KNUM) {
        const BCIns *next_retpc =
          (const BCIns *)(uintptr_t)ir_k64(&T->ir[snap_ref(sn)])->u64;
        uint32_t cd = (uint32_t)((size_t)frame_sized(&ftv) / sizeof(TValue));
        if (cd == 0 || cd > cur_bs - 2u)
          break;
        cur_bs -= cd;
        cur_retpc = next_retpc;
      } else {
        break;
      }
    }
  }
  return n;
#else
  UNUSED(L); UNUSED(syn_frame); UNUSED(out); UNUSED(max_out);
  return 0;
#endif
}

#if LJ_GC64
/* Branchless 16-entry LJ_GC64 tag table indexed by IRType (0..15). */
static const uint64_t sj_irt_tag64[16] = {
  (uint64_t)~((uint64_t)0 << 47),  /* IRT_NIL */
  (uint64_t)~((uint64_t)1 << 47),  /* IRT_FALSE */
  (uint64_t)~((uint64_t)2 << 47),  /* IRT_TRUE */
  (uint64_t)LJ_TLIGHTUD << 47,     /* IRT_LIGHTUD */
  (uint64_t)LJ_TSTR << 47,         /* IRT_STR */
  0,                               /* IRT_P32 */
  (uint64_t)LJ_TTHREAD << 47,      /* IRT_THREAD */
  (uint64_t)LJ_TPROTO << 47,       /* IRT_PROTO */
  (uint64_t)LJ_TFUNC << 47,        /* IRT_FUNC */
  0,                               /* IRT_P64 */
  (uint64_t)LJ_TCDATA << 47,       /* IRT_CDATA */
  (uint64_t)LJ_TTAB << 47,         /* IRT_TAB */
  (uint64_t)LJ_TUDATA << 47,       /* IRT_UDATA */
  0,                               /* IRT_FLOAT */
  0,                               /* IRT_NUM */
  0                                /* IRT_I8 */
};
#endif

static int sj_irt_is_ccall_supported(IRType t)
{
  return t == IRT_NIL || t == IRT_FALSE || t == IRT_TRUE ||
#if LJ_GC64 || !LJ_64
         t == IRT_LIGHTUD ||
#endif
         t == IRT_STR || t == IRT_THREAD ||
         t == IRT_FUNC || t == IRT_TAB || t == IRT_UDATA || t == IRT_NUM;
}

/* Runtime helper called via IR_CALLS from compiled traces.
** Return values:
**  -1: Stack headroom too tight BEFORE calling fn->c.f(L). Safe to side-exit
**      to pre-call snapshot and execute in interpreter (zero double-execution).
**   0: fn->c.f(L) executed and all nwant results match type_sig.
**      Non-primitive results are written unboxed to g->sj_ccall_raw[].
**   1: Unexpected result type/count or runtime re-entry/stack-grow.
**      Results are stored in GC-rooted g->sj_ccall_poly[]; trace exits to
**      post-call snapshot at retpc and lj_trace_exit copies results into caller
**      slots (zero double-execution, no side-trace compilation).
**   2: Single-result call returned alt_irt (true<->false or obj->nil).
**      Trace exits to hot post-call snapshot with TREF_PRI(alt_irt) so a
**      side trace can compile the alternate branch cleanly.
*/
int32_t sj_jit_ccall(lua_State *L, GCfunc *fn, uint32_t meta,
                     uint32_t type_sig, SJCcallArgSig arg_sig)
{
  global_State *g = G(L);
  uint32_t nargs = meta & 0xfu;
  uint32_t nwant = (meta >> 4) & 0xfu;
  uint32_t is_multres = (meta >> 16) & 1u;
  uint32_t safe_ofs = (meta >> 18) & 0xfffu;
  TValue *jit_base = tvref(g->jit_base);
  TValue *cframe = jit_base + safe_ofs;
  TValue *saved_stack, *saved_base, *saved_top, *cur_stack, *res_top, *c_base;
  TValue *dst, *src;
  ptrdiff_t avail;
  SJCCallFrame prev_frame;
  uint8_t my_force_exit;
  uint32_t i, copy_n;
  int nres;

#if SJ_HAS_MJIT
  /* Tier-2 -> Tier-1 Native Call Bridge for PROTO_NOJIT / BC_FNEW / blacklisted Lua callees!
  ** Re-entrant up to SJ_CCALL_MAX_DEPTH so non-recursive inner hot loops called from a
  ** bridged Tier-1 function can still execute natively in Tier-2!
  */
  if (LJ_UNLIKELY(isluafunc(fn))) {
    GCproto *pt = funcproto(fn);
    uint32_t fsz = nargs > pt->framesize ? nargs : pt->framesize;
    uint32_t need = (1u + LJ_FR2) + fsz + LUA_MINSTACK + 16u;
#if LJ_64
    uint32_t ret_ofs = (uint32_t)(arg_sig >> 32);
#else
    uint32_t ret_ofs = 0;
#endif
    void *outer_cf = NULL;
    const BCIns *saved_cf_pc = NULL;
    int32_t saved_vmstate;
    uint8_t grew = 0;
    int err;
    if (LJ_UNLIKELY(g->sj_ccall_depth >= SJ_CCALL_MAX_DEPTH || !g->sj_mjit_active ||
                    !pt->sj_mjit_entry || (pt->sj_mjit_flags & SJ_MJIT_F_NO_BRIDGE) ||
                    cframe_canyield(L->cframe) ||
                    cframe + need >= tvref(L->maxstack))) {
      if (pt->sj_mjit_flags & SJ_MJIT_F_NO_BRIDGE)
        g->sj_ccall_need_flush = 1;
      if (g->sj_ccall_depth < SJ_CCALL_MAX_DEPTH && cframe + need >= tvref(L->maxstack))
        g->sj_ccall_grow_need = safe_ofs + need + 8u;
      return -1;
    }
    saved_stack = tvref(L->stack);
    saved_base = L->base;
    saved_top = L->top;
    saved_vmstate = g->vmstate;

    setfuncV(L, cframe, fn);
    c_base = cframe + 1 + LJ_FR2;
    for (i = 0; i < nargs; i++) {
      uint32_t at = ((uint32_t)arg_sig >> (i * 4)) & 0xfu;
      uint64_t mask = (uint64_t)-(int64_t)(at > IRT_TRUE);
      c_base[i].u64 = (g->sj_ccall_raw[i] & mask) | sj_irt_tag64[at];
#ifdef LUA_USE_ASSERT
      checklivetv(L, &c_base[i], "sj_jit_mjit_call arg dead GC object");
#endif
    }
    L->base = jit_base;
    L->top = c_base + nargs;

    if (ret_ofs != 0 && L->cframe != NULL &&
        jit_base > tvref(L->stack) + LJ_FR2 &&
        isluafunc(frame_func(jit_base - 1))) {
      GCproto *caller_pt = funcproto(frame_func(jit_base - 1));
      if (LJ_LIKELY(ret_ofs <= caller_pt->sizebc)) {
        outer_cf = cframe_raw(L->cframe);
        saved_cf_pc = cframe_pc(outer_cf);
        setcframe_pc(outer_cf, proto_bc(caller_pt) + ret_ofs);
      }
    }

    sj_ccall_frame_push(g, L, &prev_frame, fn, saved_stack, saved_base, jit_base, saved_vmstate, 0);
    setvmstate(g, INTERP);
    setmref(g->jit_base, NULL);

    /* Fixed-arg and non-NEEDSARG vararg Tier-1 callees use the direct native trampoline
    ** (bypasses vm_pcall + BC_FUNCV); NEEDSARG vararg callees fall back to lj_vm_pcall. */
    if (!(pt->flags & PROTO_VARARG)) {
      err = lj_vm_mjit_direct_call(L, c_base, is_multres ? 0 : (int)(nwant + 1u),
                                   pt->sj_mjit_entry);
    } else if (!(pt->sj_flags & SJ_PROTO_NEEDSARG) &&
               c_base + nargs + (1u + LJ_FR2) + pt->framesize + LUA_MINSTACK + 16u < tvref(L->maxstack)) {
      TValue *varg_base = c_base + nargs + 1u + LJ_FR2;
      uint32_t np = pt->numparams;
      uint32_t j;
      c_base[-1].ftsz = ((char *)c_base - (char *)jit_base) + FRAME_CP;
      for (j = 0; j < np; j++) {
        if (j < nargs) {
          varg_base[j] = c_base[j];
          setnilV(&c_base[j]);
        } else {
          setnilV(&varg_base[j]);
        }
      }
      if ((pt->sj_flags & SJ_PROTO_HASARG))
        setnilV(&varg_base[np]);
      setfuncV(L, varg_base - (1u + LJ_FR2), fn);
      varg_base[-1].ftsz = ((char *)varg_base - (char *)c_base) + FRAME_VARG;
      L->top = varg_base + np + ((pt->sj_flags & SJ_PROTO_HASARG) ? 1u : 0u);
      err = lj_vm_mjit_direct_call_varg(L, varg_base, is_multres ? 0 : (int)(nwant + 1u),
                                        pt->sj_mjit_entry);
    } else {
      err = lj_vm_pcall(L, c_base, is_multres ? 0 : (int)(nwant + 1u), -1);
    }

    if (outer_cf != NULL)
      setcframe_pc(outer_cf, saved_cf_pc);

    cur_stack = tvref(L->stack);
    res_top = L->top;

    if (LJ_UNLIKELY(cur_stack != saved_stack)) {
      ptrdiff_t delta = (char *)cur_stack - (char *)saved_stack;
      cframe = (TValue *)((char *)cframe + delta);
      c_base = (TValue *)((char *)c_base + delta);
      saved_base = (TValue *)((char *)saved_base + delta);
      saved_top = (TValue *)((char *)saved_top + delta);
      jit_base = (TValue *)((char *)jit_base + delta);
      grew = 1;
    }
    my_force_exit = sj_ccall_frame_pop(g, grew);
    g->vmstate = saved_vmstate;
    setmref(g->jit_base, jit_base);

    if (LJ_UNLIKELY(err != 0)) {
      L->base = saved_base;
      if (err == LUA_ERRRUN)
        G2GG(g)->sj_err_handled = 1;
      lj_err_throw(L, err);
    }

    L->base = saved_base;
    L->top = saved_top;
    src = cframe;
    nres = (int)(res_top - cframe);
    if (LJ_UNLIKELY(nres < 0)) nres = 0;
    if (LJ_LIKELY(!my_force_exit)) {
      if (nwant == 0 && !is_multres)
        return 0;
      if (LJ_LIKELY(!is_multres || (uint32_t)nres == nwant)) {
        uint32_t sig = type_sig;
        int ok = 1;
        for (i = 0; i < nwant; i++, sig >>= 4) {
          uint32_t exp = sig & 0xfu;
          uint32_t got = ((int)i < nres) ? (uint32_t)itype2irt(&src[i]) : (uint32_t)IRT_NIL;
          if (LJ_UNLIKELY(got != exp)) {
            if (nwant == 1 && ((meta >> 17) & 1u) && got == ((type_sig >> 28) & 0xfu))
              return 2;
            ok = 0;
            break;
          }
          if (exp == IRT_NUM) {
            g->sj_ccall_raw[i] = src[i].u64;
          } else if (!irtype_ispri((IRType)exp)) {
            g->sj_ccall_raw[i] = src[i].u64 & LJ_GCVMASK;
          }
        }
        if (LJ_LIKELY(ok))
          return 0;
      }
    }
    goto poly_exit;
  }
#endif

  /* Re-entrant up to SJ_CCALL_MAX_DEPTH; check stack headroom BEFORE calling fn->c.f(L). */
  if (LJ_UNLIKELY(g->sj_ccall_depth >= SJ_CCALL_MAX_DEPTH ||
                  cframe + (1 + LJ_FR2) + nargs + LUA_MINSTACK >= tvref(L->maxstack))) {
    if (g->sj_ccall_depth < SJ_CCALL_MAX_DEPTH)
      g->sj_ccall_grow_need = (uint32_t)(safe_ofs + (1 + LJ_FR2) + nargs + LUA_MINSTACK + 8);
    return -1;
  }

  saved_stack = tvref(L->stack);
  saved_base = L->base;
  saved_top = L->top;

  /* Build valid FRAME_C frame above all trace-live slots. */
#if LJ_FR2
  setframe_gc(cframe, obj2gco(fn), LJ_TFUNC);
  setframe_ftsz(cframe + 1, ((char *)(cframe + 1) - (char *)(jit_base - 1)) + FRAME_C);
  c_base = cframe + 2;
#else
  setframe_gc(cframe, obj2gco(fn), LJ_TFUNC);
  setframe_ftsz(cframe, ((char *)cframe - (char *)(jit_base - 1)) + FRAME_C);
  c_base = cframe + 1;
#endif
  L->base = c_base;

  /* Box unboxed arguments from g->sj_ccall_raw[0..nargs-1] + arg_sig onto Lua stack. */
#if LJ_GC64
  for (i = 0; i < nargs; i++) {
    uint32_t at = ((uint32_t)arg_sig >> (i * 4)) & 0xfu;
    uint64_t mask = (uint64_t)-(int64_t)(at > IRT_TRUE);
    c_base[i].u64 = (g->sj_ccall_raw[i] & mask) | sj_irt_tag64[at];
#ifdef LUA_USE_ASSERT
    checklivetv(L, &c_base[i], "sj_jit_ccall arg dead GC object");
#endif
  }
#else
  for (i = 0; i < nargs; i++) {
    uint32_t at = ((uint32_t)arg_sig >> (i * 4)) & 0xfu;
    TValue *argd = c_base + i;
    if (at == IRT_NUM) {
      argd->u64 = g->sj_ccall_raw[i];
    } else if (at == IRT_NIL) {
      setnilV(argd);
    } else if (at == IRT_FALSE) {
      setboolV(argd, 0);
    } else if (at == IRT_TRUE) {
      setboolV(argd, 1);
    } else if (at == IRT_LIGHTUD) {
      argd->u64 = g->sj_ccall_raw[i];
    } else {
      setgcV(L, argd, (GCobj *)(uintptr_t)g->sj_ccall_raw[i], irt_toitype_((IRType)at));
    }
  }
#endif
  L->top = c_base + nargs;

  /* Push active C-call frame & suppress incremental GC while outer/current trace regs hold unanchored objects. */
  {
    int32_t saved_vmstate = g->vmstate;
    sj_ccall_frame_push(g, L, &prev_frame, fn, saved_stack, saved_base, jit_base, saved_vmstate, 1);

    nres = fn->c.f(L);

    cur_stack = tvref(L->stack);
    res_top = L->top;

    {
      uint8_t grew = 0;
      if (LJ_UNLIKELY(cur_stack != saved_stack)) {
        /* Lua stack reallocated during C call: relocate pointers and force exit. */
        ptrdiff_t delta = (char *)cur_stack - (char *)saved_stack;
        c_base = (TValue *)((char *)c_base + delta);
        saved_base = (TValue *)((char *)saved_base + delta);
        saved_top = (TValue *)((char *)saved_top + delta);
        jit_base = (TValue *)((char *)jit_base + delta);
        sj_ccall_blacklist(L, fn);
        grew = 1;
      }
      if (LJ_UNLIKELY(tvref(g->jit_base) != jit_base || g->vmstate != saved_vmstate)) {
        g->vmstate = saved_vmstate;
        setmref(g->jit_base, jit_base);
        sj_ccall_blacklist(L, fn);
        grew = 1;
      }
      my_force_exit = sj_ccall_frame_pop(g, grew);
    }
  }

  /* Restore L->base / L->top before checking results. */
  L->base = saved_base;
  L->top = saved_top;

  /* Fast-path: zero expected results and non-multres (void C calls). */
  if (LJ_LIKELY(!my_force_exit)) {
    if (nwant == 0 && !is_multres)
      return 0;
    avail = res_top - c_base;
    if (LJ_UNLIKELY(nres < 0)) nres = 0;
    if (LJ_UNLIKELY((ptrdiff_t)nres > avail)) nres = (int)avail;
    src = res_top - nres;
    if (LJ_LIKELY(!is_multres || (uint32_t)nres == nwant)) {
      /* Single merged result type-check & unbox pass. */
      uint32_t sig = type_sig;
      int ok = 1;
      for (i = 0; i < nwant; i++, sig >>= 4) {
        uint32_t exp = sig & 0xfu;
        uint32_t got = ((int)i < nres) ? (uint32_t)itype2irt(&src[i]) : (uint32_t)IRT_NIL;
        if (LJ_UNLIKELY(got != exp)) {
          if (nwant == 1 && ((meta >> 17) & 1u) && got == ((type_sig >> 28) & 0xfu))
            return 2;
          ok = 0;
          break;
        }
        if (exp == IRT_NUM) {
          g->sj_ccall_raw[i] = src[i].u64;
        } else if (!irtype_ispri((IRType)exp)) {
#if LJ_GC64
          g->sj_ccall_raw[i] = src[i].u64 & LJ_GCVMASK;
#else
          g->sj_ccall_raw[i] = (exp == IRT_LIGHTUD) ? src[i].u64
                                                    : (uint64_t)(uintptr_t)gcV(&src[i]);
#endif
        }
      }
      if (LJ_LIKELY(ok))
        return 0;
    }
  } else {
    avail = res_top - c_base;
    if (LJ_UNLIKELY(nres < 0)) nres = 0;
    if (LJ_UNLIKELY((ptrdiff_t)nres > avail)) nres = (int)avail;
    src = res_top - nres;
  }

  /* Slow / polymorphic / force-exit path: copy tagged TValues into GC-rooted
  ** g->sj_ccall_poly[] (or overflow g->sj_ccall_poly_ext[] for MULTRES > 7).
  */
#if SJ_HAS_MJIT
poly_exit:
#endif
  copy_n = is_multres ? (uint32_t)nres : nwant;
  if (LJ_LIKELY(copy_n <= SJ_CCALL_MAXRES)) {
    dst = g->sj_ccall_poly;
  } else {
    if (copy_n > g->sj_ccall_poly_ext_cap) {
      uint32_t ncap = g->sj_ccall_poly_ext_cap ? g->sj_ccall_poly_ext_cap : 16u;
      while (ncap < copy_n) ncap <<= 1;
      g->sj_ccall_poly_ext = (TValue *)lj_mem_realloc(
        L, g->sj_ccall_poly_ext,
        (GCSize)g->sj_ccall_poly_ext_cap * sizeof(TValue),
        (GCSize)ncap * sizeof(TValue));
      g->sj_ccall_poly_ext_cap = ncap;
    }
    dst = g->sj_ccall_poly_ext;
  }
  for (i = 0; i < copy_n; i++) {
    if ((int)i < nres)
      copyTV(L, &dst[i], &src[i]);
    else
      setnilV(&dst[i]);
  }

  if (!my_force_exit && iscfunc(fn)) {
    SJCCallEntry *e = sj_ccall_lookup(L2J(L), fn, 1);
    if (e && ++e->poly_exits >= 16)
      e->flags |= SJ_CCALL_BLACKLIST;
  }
  g->sj_ccall_poly_nwant = copy_n;
  g->sj_ccall_poly_cbase = (uint8_t)((meta >> 8) & 0xffu);
  g->sj_ccall_poly_multres = (uint8_t)is_multres;
  g->sj_ccall_poly_flag = 1;
  return 1;
}

#if LJ_GC64 && LJ_TARGET_X64
/* Cold post-call handler for lj_vm_jit_ccall_c (stack growth, unexpected
** re-entry/vmstate/jit_base mutation, forced exit, or polymorphic result). */
int32_t sj_jit_ccall_post_slow(lua_State *L, uint32_t meta, uint32_t type_sig,
                               int32_t nres, TValue *c_base, TValue *saved_top)
{
  global_State *g = G(L);
  GCfunc *fn = g->sj_active_ccall_fn;
  TValue *res_top = L->top;
  TValue *src, *dst;
  uint32_t nwant = (meta >> 4) & 0xfu;
  uint32_t is_multres = (meta >> 16) & 1u;
  uint32_t i, copy_n;
  ptrdiff_t avail;
  uint8_t my_force_exit = 0;

  UNUSED(type_sig);
  if (g->sj_ccall_depth > 0) {
    TValue *saved_stack = g->sj_saved_stack;
    TValue *saved_base = g->sj_saved_base;
    TValue *jit_base = g->sj_saved_jit_base;
    TValue *cur_stack = tvref(L->stack);
    uint8_t grew = 0;
    if (cur_stack != saved_stack) {
      ptrdiff_t delta = (char *)cur_stack - (char *)saved_stack;
      c_base = (TValue *)((char *)c_base + delta);
      saved_base = (TValue *)((char *)saved_base + delta);
      saved_top = (TValue *)((char *)saved_top + delta);
      jit_base = (TValue *)((char *)jit_base + delta);
      sj_ccall_blacklist(L, fn);
      grew = 1;
    }
    if (tvref(g->jit_base) != jit_base) {
      setmref(g->jit_base, jit_base);
      sj_ccall_blacklist(L, fn);
      grew = 1;
    }
    my_force_exit = sj_ccall_frame_pop(g, grew);
    L->base = saved_base;
  }
  L->top = saved_top;

  avail = res_top - c_base;
  if (nres < 0) nres = 0;
  if ((ptrdiff_t)nres > avail) nres = (int32_t)avail;
  src = res_top - nres;

  copy_n = is_multres ? (uint32_t)nres : nwant;
  if (LJ_LIKELY(copy_n <= SJ_CCALL_MAXRES)) {
    dst = g->sj_ccall_poly;
  } else {
    if (copy_n > g->sj_ccall_poly_ext_cap) {
      uint32_t ncap = g->sj_ccall_poly_ext_cap ? g->sj_ccall_poly_ext_cap : 16u;
      while (ncap < copy_n) ncap <<= 1;
      g->sj_ccall_poly_ext = (TValue *)lj_mem_realloc(
        L, g->sj_ccall_poly_ext,
        (GCSize)g->sj_ccall_poly_ext_cap * sizeof(TValue),
        (GCSize)ncap * sizeof(TValue));
      g->sj_ccall_poly_ext_cap = ncap;
    }
    dst = g->sj_ccall_poly_ext;
  }
  for (i = 0; i < copy_n; i++) {
    if ((int32_t)i < nres)
      copyTV(L, &dst[i], &src[i]);
    else
      setnilV(&dst[i]);
  }
  if (!my_force_exit && fn && iscfunc(fn)) {
    SJCCallEntry *e = sj_ccall_lookup(L2J(L), fn, 1);
    if (e && ++e->poly_exits >= 16)
      e->flags |= SJ_CCALL_BLACKLIST;
  }
  g->sj_ccall_poly_nwant = copy_n;
  g->sj_ccall_poly_cbase = (uint8_t)((meta >> 8) & 0xffu);
  g->sj_ccall_poly_multres = (uint8_t)is_multres;
  g->sj_ccall_poly_flag = 1;
  return 1;
}
#endif

/* -- Host-registered direct-to-native C++ intrinsic recorder ------------- */

/* Zero-allocation registry lookup for userdata metatable by C string key. */
static GCtab *sj_registry_find_mt(GCtab *reg, const char *name, uint8_t len)
{
  Node *node = noderef(reg->node);
  uint32_t i, hmask = reg->hmask;
  for (i = 0; i <= hmask; i++) {
    Node *n = &node[i];
    if (tvisstr(&n->key) && tvistab(&n->val)) {
      GCstr *s = strV(&n->key);
      if (s->len == (MSize)len && memcmp(strdata(s), name, len) == 0)
        return tabV(&n->val);
    }
  }
  return NULL;
}

/* Verify all compile-time and runtime pre-call preconditions on rd->argv. */
static int sj_direct_check_pre(jit_State *J, RecordFFData *rd,
                               const SJDirectEntry *de,
                               uint32_t nargs, int nwant)
{
  global_State *g = J2G(J);
  GCtab *exp_mt = NULL;
  uint32_t i;

  if (nwant < 0 || nwant > 3)
    return 0;
  if (nargs < de->min_lua_args || nargs > de->nlua_args)
    return 0;

  if (de->ud_mt_len > 0) {
    exp_mt = sj_registry_find_mt(tabV(&g->registrytv),
                                 de->ud_mt_name, de->ud_mt_len);
    if (!exp_mt)
      return 0;
  }

  for (i = 0; i < de->nnative_args; i++) {
    uint8_t kind = de->arg_kinds[i];
    uint8_t lidx = de->arg_lua_idx[i];
    TRef arg;
    TValue *av;
    if (kind == SJ_DARG_OUT3_PTR || kind == SJ_DARG_LUA_STATE)
      continue;
    if (lidx >= nargs) {
      if (kind == SJ_DARG_OPT_STR_PTR || kind == SJ_DARG_OPT_UDATA_THIS ||
          kind == SJ_DARG_OPT_TAB_PTR || kind == SJ_DARG_BOOL)
        continue;
      return 0;
    }
    arg = J->base[lidx];
    av = &rd->argv[lidx];
    if (!arg)
      return 0;
    switch (kind) {
    case SJ_DARG_SELF_THIS:
    case SJ_DARG_OPT_UDATA_THIS: {
      GCudata *ud;
      const char *pay;
      if (kind == SJ_DARG_OPT_UDATA_THIS && tref_isnil(arg) && tvisnil(av))
        break;
      if (!tref_isudata(arg) || !tvisudata(av))
        return 0;
      ud = udataV(av);
      if (tabref(ud->metatable) != exp_mt)
        return 0;
      if (ud->len < de->min_ud_len)
        return 0;
      pay = (const char *)uddata(ud);
      if (de->expected_tag &&
          *(void *const *)(pay + de->tag_ofs) != de->expected_tag)
        return 0;
      if (*(void *const *)(pay + de->this_ofs) == NULL)
        return 0;
      break;
    }
    case SJ_DARG_NUM:
    case SJ_DARG_INT32:
      if (!tref_isnumber(arg))
        return 0;
      break;
    case SJ_DARG_BOOL:
      break;
    case SJ_DARG_STRICT_BOOL:
      if (!tref_isbool(arg))
        return 0;
      break;
    case SJ_DARG_STR_PTR:
    case SJ_DARG_STR_LEN:
      if (!tref_isstr(arg))
        return 0;
      break;
    case SJ_DARG_OPT_STR_PTR:
      if (!tref_isnil(arg) && !tref_isstr(arg))
        return 0;
      break;
    case SJ_DARG_TAB_PTR:
      if (!tref_istab(arg) || !tvistab(av))
        return 0;
      break;
    case SJ_DARG_OPT_TAB_PTR:
      if (tref_isnil(arg) || tref_isfalse(arg))
        break;
      if (!tref_istab(arg) || !tvistab(av))
        return 0;
      break;
    case SJ_DARG_STR_HASH:
      if (!tref_isstr(arg) || !tref_isk(arg) || !de->str_hash_fn)
        return 0;
      break;
    case SJ_DARG_NUM_OR_STRHASH:
      if (tref_isstr(arg)) {
        if (!tref_isk(arg) || !de->str_hash_fn)
          return 0;
      } else if (!tref_isnumber(arg)) {
        return 0;
      }
      break;
    default:
      return 0;
    }
  }
  return 1;
}

static LJ_AINLINE TRef sj_record_num_i32(jit_State *J, TRef tr)
{
  if (tref_isinteger(tr))
    return tr;
#if LJ_64
  tr = emitir(IRT(IR_CONV, IRT_I64), tr,
              (IRT_I64 << IRCONV_DSH) | IRT_NUM | IRCONV_ANY);
  return emitir(IRTI(IR_CONV), tr,
                (IRT_INT << IRCONV_DSH) | IRT_I64 | IRCONV_NONE);
#else
  return emitir(IRTI(IR_CONV), tr, IRCONV_INT_NUM | IRCONV_ANY);
#endif
}

/* Emit direct IR_CALLXS inside LJ_POST_CCALL. Returns 1 if emitted, 0 to fall back. */
static int sj_record_direct_ccall(jit_State *J, const SJDirectEntry *de)
{
  global_State *g = J2G(J);
  BCReg cbase = J->sj_ccall_cbase;
  uint32_t nwant = (uint32_t)J->sj_ccall_nwant;
  GCtab *exp_mt = NULL;
  TRef nargs_tr[SJ_DIRECT_MAX_NATIVE_ARGS];
  TRef args_tr, fn_tr, res;
  IRType ret_irt;
  int got_code = 0;
  uint32_t i;

  /* 1. Validate return values & registry MT BEFORE emitting any IR. */
  if (J->sj_ccall_nwant < 0) {
    /* A unary predicate tail call uses the VM's multiple-result protocol.
    ** Only specialize an observed single result returning to the exact
    ** paired RETM. Other continuations keep the dynamic result count. */
    if (J->L->top != J->L->base + cbase + 1 ||
        bc_op(J->pc[-1]) != BC_CALLT || bc_op(*J->pc) != BC_RETM ||
        bc_a(*J->pc) != cbase || bc_d(*J->pc) != 0 ||
        de->ret_kind != SJ_DRET_BOOL || !(de->flags & SJ_DCALL_PURE_READ))
      return 0;
    nwant = 1;
  }
  if (nwant > 3)
    return 0;
  if (de->ud_mt_len > 0) {
    exp_mt = sj_registry_find_mt(tabV(&g->registrytv),
                                 de->ud_mt_name, de->ud_mt_len);
    if (!exp_mt)
      return 0;
  }

  switch (de->ret_kind) {
  case SJ_DRET_VOID:
    for (i = 0; i < nwant; i++) {
      if (!tvisnil(&J->L->base[cbase + i]))
        return 0;
    }
    break;
  case SJ_DRET_NUM:
    if (nwant >= 1) {
      if (!tvisnumber(&J->L->base[cbase]))
        return 0;
      for (i = 1; i < nwant; i++) {
        if (!tvisnil(&J->L->base[cbase + i]))
          return 0;
      }
    }
    break;
  case SJ_DRET_OPT_NUM:
    if (nwant >= 1) {
      TValue *r0 = &J->L->base[cbase];
      if (tvisnumber(r0)) got_code = 1;
      else if (tvisnil(r0)) got_code = 0;
      else return 0;
      for (i = 1; i < nwant; i++) {
        if (!tvisnil(&J->L->base[cbase + i]))
          return 0;
      }
    }
    break;
  case SJ_DRET_BOOL:
    if (nwant >= 1) {
      TValue *r0 = &J->L->base[cbase];
      if (!tvisbool(r0))
        return 0;
      got_code = tvistrue(r0) ? 1 : 0;
      for (i = 1; i < nwant; i++) {
        if (!tvisnil(&J->L->base[cbase + i]))
          return 0;
      }
    }
    break;
  case SJ_DRET_OPT_BOOL:
    if (nwant >= 1) {
      TValue *r0 = &J->L->base[cbase];
      if (tvistrue(r0)) got_code = 1;
      else if (tvisfalse(r0)) got_code = 0;
      else if (tvisnil(r0)) got_code = 2;
      else return 0;
      for (i = 1; i < nwant; i++) {
        if (!tvisnil(&J->L->base[cbase + i]))
          return 0;
      }
    }
    break;
  case SJ_DRET_NUM3:
    for (i = 0; i < nwant; i++) {
      if (!tvisnumber(&J->L->base[cbase + i]))
        return 0;
    }
    break;
  case SJ_DRET_NUM2:
    for (i = 0; i < nwant; i++) {
      if (i < 2) {
        if (!tvisnumber(&J->L->base[cbase + i]))
          return 0;
      } else if (!tvisnil(&J->L->base[cbase + i])) {
        return 0;
      }
    }
    break;
  case SJ_DRET_UDATA:
    if (nwant >= 1) {
      if (!tvisudata(&J->L->base[cbase]))
        return 0;
      for (i = 1; i < nwant; i++) {
        if (!tvisnil(&J->L->base[cbase + i]))
          return 0;
      }
    }
    break;
  case SJ_DRET_TAB:
    if (nwant >= 1) {
      if (!tvistab(&J->L->base[cbase]))
        return 0;
      for (i = 1; i < nwant; i++) {
        if (!tvisnil(&J->L->base[cbase + i]))
          return 0;
      }
    }
    break;
  default:
    return 0;
  }

  /* A userdata can retain its old metatable after a registry write.
  ** Guard the current binding as well as the userdata before calling native
  ** code. HREF handles relocation and the GC constants keep both keys live. */
  {
    TRef generation = emitir(IRT(IR_XLOAD, IRT_INT),
        lj_ir_kptr(J, (void *)&de->generation), IRXLOAD_VOLATILE);
    emitir(IRTGI(IR_EQ), generation, lj_ir_kint(J, (int32_t)de->generation));
  }
  if (exp_mt) {
    GCstr *key = lj_str_new(J->L, de->ud_mt_name, de->ud_mt_len);
    TRef reg = lj_ir_ktab(J, tabV(&g->registrytv));
    TRef actual = emitir(IRT(IR_XLOAD, IRT_I64),
        lj_ir_kptr(J, &g->registrytv), IRXLOAD_VOLATILE);
    TRef href, mt;
    emitir(IRTG(IR_EQ, IRT_I64), actual, lj_ir_kint64(J, g->registrytv.u64));
    href = emitir(IRT(IR_HREF, IRT_PGC), reg, lj_ir_kstr(J, key));
    mt = emitir(IRTG(IR_HLOAD, IRT_TAB), href, 0);
    emitir(IRTG(IR_EQ, IRT_TAB), mt, lj_ir_ktab(J, exp_mt));
  }

  /* 2. Emit pre-call argument guards & unbox native arguments (pre-call snap active). */
  for (i = 0; i < de->nnative_args; i++) {
    uint8_t kind = de->arg_kinds[i];
    uint8_t lidx = de->arg_lua_idx[i];
    TRef tr = (kind == SJ_DARG_OUT3_PTR || kind == SJ_DARG_LUA_STATE)
                ? 0
                : (lidx < J->sj_ccall_nargs ? J->sj_ccall_args[lidx] : TREF_NIL);
    if (kind != SJ_DARG_OUT3_PTR && kind != SJ_DARG_LUA_STATE) {
      lj_assertJ(tr != 0, "unloaded slot in sj_record_direct_ccall");
      if (LJ_UNLIKELY(!tr))
        return 0;
    }

    switch (kind) {
    case SJ_DARG_SELF_THIS:
    case SJ_DARG_OPT_UDATA_THIS: {
      TRef mt_tr, this_addr, this_tr;
      if (kind == SJ_DARG_OPT_UDATA_THIS && tref_isnil(tr)) {
        nargs_tr[i] = lj_ir_knull(J, IRT_PTR);
        break;
      }
      mt_tr = emitir(IRT(IR_FLOAD, IRT_TAB), tr, IRFL_UDATA_META);
      emitir(IRTG(IR_EQ, IRT_TAB), mt_tr,
             lj_ir_kgc(J, obj2gco(exp_mt), IRT_TAB));
      if (de->min_ud_len > 0) {
        TRef len_tr = emitir(IRT(IR_FLOAD, IRT_U32), tr, IRFL_UDATA_LEN);
        emitir(IRTG(IR_UGE, IRT_U32), len_tr,
               lj_ir_kint(J, (int32_t)de->min_ud_len));
      }
      if (de->expected_tag != NULL) {
        TRef tag_addr = emitir(IRT(IR_ADD, IRT_PTR), tr,
                               lj_ir_kintp(J, (intptr_t)(sizeof(GCudata) + de->tag_ofs)));
        TRef tag_tr = emitir(IRT(IR_XLOAD, IRT_PTR), tag_addr, IRXLOAD_READONLY);
        emitir(IRTG(IR_EQ, IRT_PTR), tag_tr,
               lj_ir_kintp(J, (intptr_t)de->expected_tag));
      }
      this_addr = emitir(IRT(IR_ADD, IRT_PTR), tr,
                         lj_ir_kintp(J, (intptr_t)(sizeof(GCudata) + de->this_ofs)));
      this_tr = emitir(IRT(IR_XLOAD, IRT_PTR), this_addr, 0);
      emitir(IRTG(IR_NE, IRT_PTR), this_tr, lj_ir_kintp(J, 0));
      nargs_tr[i] = this_tr;
      break;
    }
    case SJ_DARG_NUM:
      if (tref_isinteger(tr))
        tr = emitir(IRTN(IR_CONV), tr, IRCONV_NUM_INT);
      nargs_tr[i] = tr;
      break;
    case SJ_DARG_INT32:
      nargs_tr[i] = sj_record_num_i32(J, tr);
      break;
    case SJ_DARG_BOOL:
      nargs_tr[i] = lj_ir_kint(J, (tref_isnil(tr) || tref_isfalse(tr)) ? 0 : 1);
      break;
    case SJ_DARG_STRICT_BOOL:
      nargs_tr[i] = lj_ir_kint(J, tref_istrue(tr) ? 1 : 0);
      break;
    case SJ_DARG_STR_PTR:
      /* Use IR_ADD instead of IR_STRREF so SNEW substrings preserve NUL-termination. */
      nargs_tr[i] = emitir(IRT(IR_ADD, IRT_PTR), tr,
                           lj_ir_kintp(J, (intptr_t)sizeof(GCstr)));
      break;
    case SJ_DARG_STR_LEN:
      nargs_tr[i] = emitir(IRTI(IR_FLOAD), tr, IRFL_STR_LEN);
      break;
    case SJ_DARG_STR_HASH: {
      GCstr *s = ir_kstr(IR(tref_ref(tr)));
      uint32_t h = de->str_hash_fn(strdata(s), s->len);
      nargs_tr[i] = lj_ir_kint(J, (int32_t)h);
      break;
    }
    case SJ_DARG_NUM_OR_STRHASH:
      if (tref_isstr(tr)) {
        GCstr *s = ir_kstr(IR(tref_ref(tr)));
        uint32_t h = de->str_hash_fn(strdata(s), s->len);
        nargs_tr[i] = lj_ir_kint(J, (int32_t)h);
      } else if (tref_isinteger(tr)) {
        nargs_tr[i] = tr;
      } else {
#if LJ_64
        nargs_tr[i] = emitir(IRT(IR_CONV, IRT_I64), tr,
                             (IRT_I64 << IRCONV_DSH) | IRT_NUM | IRCONV_ANY);
#else
        nargs_tr[i] = emitir(IRTI(IR_CONV), tr, IRCONV_INT_NUM|IRCONV_ANY);
#endif
      }
      break;
    case SJ_DARG_OUT3_PTR:
      nargs_tr[i] = lj_ir_kptr(J, &g->sj_ccall_raw[0]);
      break;
    case SJ_DARG_LUA_STATE:
      nargs_tr[i] = lj_ir_ggfload(J, IRT_PGC, GG_OFS(g.cur_L));
      break;
    case SJ_DARG_OPT_STR_PTR:
      if (tref_isnil(tr))
        nargs_tr[i] = lj_ir_knull(J, IRT_PTR);
      else
        nargs_tr[i] = emitir(IRT(IR_ADD, IRT_PTR), tr,
                             lj_ir_kintp(J, (intptr_t)sizeof(GCstr)));
      break;
    case SJ_DARG_TAB_PTR:
      nargs_tr[i] = tr;
      break;
    case SJ_DARG_OPT_TAB_PTR:
      if (tref_isnil(tr) || tref_isfalse(tr))
        nargs_tr[i] = lj_ir_knull(J, IRT_PTR);
      else
        nargs_tr[i] = tr;
      break;
    default:
      return 0;
    }
  }

  /* 3. Build IR_CARG arg tree and emit IR_CALLXS. */
  args_tr = TREF_NIL;
  if (de->nnative_args > 0) {
    args_tr = nargs_tr[0];
    for (i = 1; i < de->nnative_args; i++)
      args_tr = emitir(IRT(IR_CARG, IRT_NIL), args_tr, nargs_tr[i]);
  }

#if LJ_64
  fn_tr = lj_ir_kint64(J, u64ptr(de->native_fn));
#else
  fn_tr = lj_ir_kptr(J, de->native_fn);
#endif
  ret_irt = (de->ret_kind == SJ_DRET_NUM) ? IRT_NUM :
            (de->ret_kind == SJ_DRET_UDATA ? IRT_UDATA :
            (de->ret_kind == SJ_DRET_TAB ? IRT_TAB : IRT_INT));

  {
    uint32_t xs_meta = SJ_CALLXS_SENTINEL;
    int mutates_lua = ((de->ret_kind == SJ_DRET_UDATA ||
                        de->ret_kind == SJ_DRET_TAB) &&
                       !(de->flags & SJ_DCALL_NO_TAB_MUT));
    int mutates_out3 = 0;
    int gpr_only = (ret_irt != IRT_NUM && ret_irt != IRT_FLOAT);
    for (i = 0; i < de->nnative_args; i++) {
      uint8_t ak = de->arg_kinds[i];
      IRType at = tref_type(nargs_tr[i]);
      if (at == IRT_NUM || at == IRT_FLOAT)
        gpr_only = 0;
      if (ak == SJ_DARG_OUT3_PTR)
        mutates_out3 = 1;
      if (ak == SJ_DARG_TAB_PTR ||
          ((ak == SJ_DARG_OPT_TAB_PTR || ak == SJ_DARG_LUA_STATE) &&
           !(de->flags & SJ_DCALL_NO_TAB_MUT)))
        mutates_lua = 1;
    }
    if ((de->flags & SJ_DCALL_NOFPRCLOBBER) && gpr_only)
      xs_meta |= CCI_NOFPRCLOBBER;
    if (mutates_lua)
      xs_meta |= SJ_CALLXS_MUT_LUA | SJ_CALLXS_MUT_XMEM;
    else if (!(de->flags & SJ_DCALL_PURE_READ))
      xs_meta |= SJ_CALLXS_MUT_XMEM;
    if (mutates_out3)
      xs_meta |= SJ_CALLXS_MUT_OUT3;
    fn_tr = emitir(IRT(IR_CARG, IRT_NIL), fn_tr,
                   lj_ir_kint(J, (int32_t)xs_meta));
  }

  res = emitir(IRT(IR_CALLXS, ret_irt), args_tr, fn_tr);

  /* 4. Pre-pop fallibility guard (< 0 or NULL deopts cleanly to BC_FUNCC, zero double-exec). */
  if (de->ret_kind == SJ_DRET_UDATA)
    emitir(IRTG(IR_NE, IRT_UDATA), res, lj_ir_knull(J, IRT_UDATA));
  else if (de->ret_kind == SJ_DRET_TAB)
    emitir(IRTG(IR_NE, IRT_TAB), res, lj_ir_knull(J, IRT_TAB));
  else if (de->ret_kind != SJ_DRET_NUM)
    emitir(IRTGI(IR_GE), res, lj_ir_kint(J, 0));

  /* 5. Pop C frame back to Lua caller at retpc. */
  J->framedepth--;
  while (J->sj_tc_rec_len > 0 && J->sj_tc_rec_slot[J->sj_tc_rec_len - 1] >= J->baseslot)
    J->sj_tc_rec_len--;
  J->baseslot -= cbase + 1 + LJ_FR2;
  J->base -= cbase + 1 + LJ_FR2;
  for (i = 0; i < nwant; i++)
    J->base[cbase + i] = TREF_NIL;
  if (nwant == 0)
    J->base[cbase] = 0;
#if LJ_FR2
  if (nwant <= 1)
    J->base[cbase + 1] = 0;
#endif
  J->maxslot = cbase + (BCReg)nwant;

  /* 6. Post-pop hot side-traceable result guards & result TRefs. */
  switch (de->ret_kind) {
  case SJ_DRET_VOID:
    break;
  case SJ_DRET_NUM:
    if (nwant >= 1)
      J->base[cbase] = res;
    break;
  case SJ_DRET_OPT_NUM:
    if (nwant >= 1) {
      if (got_code == 1) {
        /* Expected number: alternate runtime res==0 exits hot with nil. */
        J->base[cbase] = TREF_NIL;
        J->mergesnap = 0;
        lj_snap_add(J);
        emitir(IRTGI(IR_NE), res, lj_ir_kint(J, 0));
        J->base[cbase] = emitir(IRT(IR_XLOAD, IRT_NUM),
                                lj_ir_kptr(J, &g->sj_ccall_raw[0]), 0);
      } else {
        /* Expected nil: alternate runtime res!=0 exits hot with loaded double. */
        TRef num_tr = emitir(IRT(IR_XLOAD, IRT_NUM),
                             lj_ir_kptr(J, &g->sj_ccall_raw[0]), 0);
        J->base[cbase] = num_tr;
        J->mergesnap = 0;
        lj_snap_add(J);
        emitir(IRTGI(IR_EQ), res, lj_ir_kint(J, 0));
        J->base[cbase] = TREF_NIL;
      }
    }
    break;
  case SJ_DRET_BOOL:
    if (nwant >= 1) {
      J->base[cbase] = got_code ? TREF_FALSE : TREF_TRUE;
      J->mergesnap = 0;
      lj_snap_add(J);
      emitir(IRTGI(got_code ? IR_NE : IR_EQ), res, lj_ir_kint(J, 0));
      J->base[cbase] = got_code ? TREF_TRUE : TREF_FALSE;
    }
    break;
  case SJ_DRET_OPT_BOOL:
    if (nwant >= 1) {
      int alt1, alt2;
      TRef alt1_tr, alt2_tr, got_tr;
      if (got_code == 1) {
        got_tr = TREF_TRUE;  alt1 = 0; alt1_tr = TREF_FALSE; alt2 = 2; alt2_tr = TREF_NIL;
      } else if (got_code == 0) {
        got_tr = TREF_FALSE; alt1 = 1; alt1_tr = TREF_TRUE;  alt2 = 2; alt2_tr = TREF_NIL;
      } else {
        got_tr = TREF_NIL;   alt1 = 0; alt1_tr = TREF_FALSE; alt2 = 1; alt2_tr = TREF_TRUE;
      }
      J->base[cbase] = alt1_tr;
      J->mergesnap = 0;
      lj_snap_add(J);
      emitir(IRTGI(IR_NE), res, lj_ir_kint(J, alt1));
      J->base[cbase] = alt2_tr;
      J->mergesnap = 0;
      lj_snap_add(J);
      emitir(IRTGI(IR_EQ), res, lj_ir_kint(J, got_code));
      J->base[cbase] = got_tr;
      UNUSED(alt2);
    }
    break;
  case SJ_DRET_NUM3:
    for (i = 0; i < nwant; i++) {
      TRef ptr = lj_ir_kptr(J, &g->sj_ccall_raw[i]);
      J->base[cbase + i] = emitir(IRT(IR_XLOAD, IRT_NUM), ptr, 0);
    }
    break;
  case SJ_DRET_NUM2:
    for (i = 0; i < nwant; i++) {
      if (i < 2) {
        TRef ptr = lj_ir_kptr(J, &g->sj_ccall_raw[i]);
        J->base[cbase + i] = emitir(IRT(IR_XLOAD, IRT_NUM), ptr, 0);
      } else {
        J->base[cbase + i] = TREF_NIL;
      }
    }
    break;
  case SJ_DRET_UDATA:
  case SJ_DRET_TAB:
    if (nwant >= 1)
      J->base[cbase] = res;
    break;
  }

  /* Trigger Snapshot C with final result TRefs before recording retpc. */
  J->needsnap = 1;
  return 1;
}

static void LJ_FASTCALL recff_c(jit_State *J, RecordFFData *rd)
{
  global_State *g = J2G(J);
  TValue *frame = J->L->base - 1;
  const BCIns *retpc;
  BCIns callins;
  BCOp op;
  BCReg cbase;
  int nwant;
  SJCCallEntry *e;
  const SJDirectEntry *de;
  uint32_t i, nargs = J->maxslot;

  J->sj_direct_match = NULL;

  if (J->framedepth <= 0 || !frame_islua(frame))
    goto fallback;
  if (nargs > SJ_CCALL_MAXARGS)
    goto fallback;
  retpc = frame_pc(frame);
  callins = retpc[-1];
  op = bc_op(callins);
  if (op != BC_CALL && op != BC_CALLM && op != BC_CALLT && op != BC_CALLMT)
    goto fallback;
  cbase = bc_a(callins);
  if (J->baseslot < cbase + 2*(1 + LJ_FR2))
    goto fallback;
  if (op == BC_CALLT || op == BC_CALLMT || bc_b(callins) == 0) {
    nwant = -1;
  } else {
    nwant = (int)bc_b(callins) - 1;
    if (nwant > SJ_CCALL_MAXRES)
      goto fallback;
  }
  e = sj_ccall_lookup(J, J->fn, 1);
  if (!e || (e->flags & SJ_CCALL_BLACKLIST))
    goto fallback;

  /* Check for host-registered direct-to-native C++ intrinsic match.
  ** Skip Direct-Bridge on the entry BC_FUNCC of a side trace (J->parent != 0
  ** && J->cur.nsnap == 1): the parent already tried Direct-Bridge and deopted
  ** here, so emit in-trace sj_jit_ccall instead and continue in Tier-2! */
  de = sj_direct_lookup(g, J->fn);
  if (de && !(J->parent != 0 && J->cur.nsnap == 1)) {
    int expected = nwant;
    if (op == BC_CALLT && nargs == 1 && de->nlua_args == 1 &&
        de->nnative_args == 1 && de->arg_kinds[0] == SJ_DARG_SELF_THIS &&
        de->ret_kind == SJ_DRET_BOOL && (de->flags & SJ_DCALL_PURE_READ))
      expected = 1;
    if (sj_direct_check_pre(J, rd, de, nargs, expected))
      J->sj_direct_match = de;
  }

  /* Take pre-call snapshot at BC_FUNCC (re-executes cleanly if stack tight or throw). */
  J->mergesnap = 0;
  lj_snap_add(J);

  /* Save call metadata and let interpreter execute fn->c.f(L) once. */
  J->sj_ccall_fn = J->fn;
  J->sj_ccall_fn_tr = lj_ir_kfunc(J, J->fn);
  J->sj_ccall_caller_pt = funcproto(frame_func(frame - (cbase + 1 + LJ_FR2)));
  J->sj_ccall_retpc = retpc;
  J->sj_ccall_caller_lbase = frame_prevl(frame) + 1;
  J->sj_ccall_nargs = (uint8_t)nargs;
  J->sj_ccall_nwant = (int8_t)nwant;
  J->sj_ccall_cbase = (uint8_t)cbase;
  for (i = 0; i < nargs; i++)
    J->sj_ccall_args[i] = J->base[i];

  g->sj_active_ccall_fn = J->fn;
  g->sj_ccall_reentered = 0;
  g->sj_recording_ccall = 1;
  J->postproc = LJ_POST_CCALL;
  rd->nres = -1;
  return;

fallback:
  recff_nyi(J, rd);
}

#if SJ_HAS_MJIT
/* Record-time structural leaf proof for Tier-2 -> Tier-1 bridging at
** J->framedepth >= 2 (when intermediate inlined frames are not materialized
** on L->stack). Only pure call-free, metamethod-free, runtime-error-free
** protos may bridge at depth >= 2; J->framedepth == 1 stays unrestricted. */
static int sj_proto_is_deep_safe(GCproto *pt)
{
  if (LJ_UNLIKELY(!(pt->sj_mjit_flags & SJ_MJIT_F_DEEP_CHK))) {
    const BCIns *bc = proto_bc(pt);
    MSize i, sz = pt->sizebc;
    int safe = 1;
    pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_DEEP_CHK;
    for (i = 0; i < sz; i++) {
      switch (bc_op(bc[i])) {
      case BC_ISEQS: case BC_ISNES:
      case BC_ISEQN: case BC_ISNEN:
      case BC_ISEQP: case BC_ISNEP:
      case BC_ISTC: case BC_ISFC: case BC_IST: case BC_ISF:
      case BC_MOV: case BC_NOT:
      case BC_KSTR: case BC_KSHORT: case BC_KNUM: case BC_KPRI: case BC_KNIL:
      case BC_KEXT0: case BC_KEXT1: case BC_KEXT2: case BC_KEXT3:
      case BC_KEXT4: case BC_KEXT5: case BC_KEXT6: case BC_KEXT7:
      case BC_KEXT8: case BC_KEXT9: case BC_KEXT10: case BC_KEXT11:
      case BC_KEXT12: case BC_KEXT13: case BC_KEXT14: case BC_KEXT15:
      case BC_KEXT16: case BC_KEXT17: case BC_KEXT18: case BC_KEXT19:
      case BC_KEXT20: case BC_KEXT21: case BC_KEXT22: case BC_KEXT23:
      case BC_KEXT24: case BC_KEXT25: case BC_KEXT26: case BC_KEXT27:
      case BC_KEXT28: case BC_KEXT29: case BC_KEXT30: case BC_KEXT31:
      case BC_UGET: case BC_USETV: case BC_USETS: case BC_USETN: case BC_USETP:
      case BC_UCLO: case BC_FNEW:
      case BC_TNEW: case BC_TDUP:
      case BC_JMP: case BC_LOOP: case BC_ILOOP: case BC_JLOOP:
      case BC_RET: case BC_RET0: case BC_RET1: case BC_RETM:
      case BC_FUNCF: case BC_IFUNCF: case BC_JFUNCF:
        break;
      default:
        safe = 0;
        break;
      }
      if (!safe) break;
    }
    if (safe)
      pt->sj_mjit_flags |= (uint16_t)SJ_MJIT_F_DEEP_SAFE;
  }
  return (pt->sj_mjit_flags & SJ_MJIT_F_DEEP_SAFE) != 0;
}
#endif

/* Tier-2 -> Tier-1 Native Call Bridge recorder for PROTO_NOJIT / BC_IFUNCF /
** BC_FNEW-NYI fixed-arg Lua callees. Returns 1 if bridged (sets LJ_POST_MJITCALL),
** or 0 to fall back cleanly to normal abort. */
int lj_ffrecord_mjitcall(jit_State *J)
{
#if SJ_HAS_MJIT
  global_State *g = J2G(J);
  TValue *frame = J->L->base - 1;
  GCproto *pt = J->pt;
  const BCIns *retpc;
  BCIns callins;
  BCOp op;
  BCReg cbase;
  int nwant;
  uint32_t i, nargs = J->maxslot;
  TRef fn_tr;
  GCobj *ou;

  if (!J->pc || (bc_op(*J->pc) != BC_IFUNCF && bc_op(*J->pc) != BC_FUNCF))
    return 0;
  if (!g->sj_mjit_enabled || !pt || !isluafunc(J->fn)) return 0;
  if ((g->hookmask & (LUA_MASKCALL|LUA_MASKRET|LUA_MASKLINE|LUA_MASKCOUNT))) return 0;
  if ((pt->flags & PROTO_VARARG) ||
      (pt->sj_mjit_flags & (SJ_MJIT_F_NO_BRIDGE | SJ_MJIT_F_DISABLED | SJ_MJIT_F_FAILED)))
    return 0;
  if (J->framedepth <= 0 || !frame_islua(frame)) return 0;
  if (J->framedepth >= 2) {
    cTValue *f = frame;
    TValue *root_frame = J->L->base - J->baseslot + LJ_FR2;
    if (!sj_proto_is_deep_safe(pt)) return 0;
    while (f > root_frame) {
      if (frame_ispcall(f)) return 0;
      f = frame_prev(f);
    }
  }
  if (nargs > SJ_CCALL_MAXARGS) return 0;
  retpc = frame_pc(frame);
  callins = retpc[-1];
  op = bc_op(callins);
  if (op != BC_CALL && op != BC_CALLM) return 0;
  cbase = bc_a(callins);
  if (J->baseslot < cbase + 2*(1 + LJ_FR2)) return 0;
  if (bc_b(callins) == 0) {
    nwant = -1;
  } else {
    nwant = (int)bc_b(callins) - 1;
    if (nwant > SJ_CCALL_MAXRES) return 0;
  }

  /* Capture live callee closure TRef (never bake a stale kfunc for PROTO_CLC_POLY). */
  fn_tr = J->base[-1 - LJ_FR2] & ~(TRef)TREF_FRAME;
  if (!fn_tr || !tref_isfunc(fn_tr)) return 0;

  /* Reject bridging if any real (non-preclosed) open upvalue aliases a live
  ** trace slot (>= REF_BASE). Do NOT blacklist SJ_MJIT_F_NO_BRIDGE because
  ** open-upvalue aliasing is caller-context-specific. */
  {
    TValue *root_base = J->L->base - J->baseslot;
    TValue *trace_base = root_base + 1 + LJ_FR2;
    ou = gcref(J->L->openupval);
    while (ou != NULL) {
      TValue *uvp = uvval(gco2uv(ou));
      if (uvp < trace_base) break;
      if (uvp >= root_base && uvp < root_base + 256) {
        uint32_t aslot = (uint32_t)(uvp - root_base);
        if (J->sj_preclosed_uv[aslot >> 5] & (1u << (aslot & 31))) {
          ou = gcref(gco2uv(ou)->nextgc);
          continue;
        }
      }
      return 0;
    }
  }

  /* Ensure callee is compiled in Tier-1 (takes ~3 us on first bridge). */
  if (!pt->sj_mjit_entry) {
    if (!lj_mjit_compile(J->L, pt))
      return 0;
  }

  J->sj_direct_match = NULL;

  /* Ensure all argument slots are loaded on BC_FUNCF/BC_IFUNCF side traces
  ** (snapshot_slots() omits unmodified non-inherited SLOADs). */
  for (i = 0; i < nargs; i++)
    if (!J->base[i]) (void)lj_record_sload(J, (int32_t)i);

  /* Take pre-call snapshot at BC_FUNCF/BC_IFUNCF (re-executes cleanly if stack tight/yield). */
  J->mergesnap = 0;
  lj_snap_add(J);

  /* Runtime open-upvalue guard: ensure no open upvalue aliases >= REF_BASE
  ** before crossing into Tier-1. Guard failure exits cleanly to the pre-call snapshot. */
  {
    TRef trl = emitir(IRT(IR_LREF, IRT_THREAD), 0, 0);
    TRef trou = emitir(IRT(IR_FLOAD, IRT_PGC), trl, IRFL_THREAD_OPENUPVAL);
    if (ou == NULL) {
      emitir(IRTG(IR_EQ, IRT_PGC), trou, lj_ir_knull(J, IRT_PGC));
    } else {
      TRef uv_v;
      emitir(IRTG(IR_NE, IRT_PGC), trou, lj_ir_knull(J, IRT_PGC));
      uv_v = emitir(IRT(IR_FLOAD, IRT_PGC), trou, IRFL_UV_V);
      emitir(IRTG(IR_ULT, IRT_PGC), uv_v, REF_BASE);
    }
  }

  /* Save call metadata and pause recording until callee returns to retpc. */
  J->sj_ccall_fn = J->fn;
  J->sj_ccall_fn_tr = fn_tr;
  J->sj_ccall_caller_pt = funcproto(frame_func(frame - (cbase + 1 + LJ_FR2)));
  J->sj_ccall_retpc = retpc;
  J->sj_ccall_caller_lbase = frame_prevl(frame) + 1;
  J->sj_mjit_caller_ofs = (char *)(frame_prevl(frame) + 1) - (char *)tvref(J->L->stack);
  J->sj_mjit_bridge_steps = 0;
  J->sj_ccall_nargs = (uint8_t)nargs;
  J->sj_ccall_nwant = (int8_t)nwant;
  J->sj_ccall_cbase = (uint8_t)cbase;
  for (i = 0; i < nargs; i++)
    J->sj_ccall_args[i] = J->base[i];

  g->sj_active_ccall_fn = J->fn;
  g->sj_ccall_reentered = 0;
  g->sj_recording_ccall = 1;
  J->postproc = LJ_POST_MJITCALL;
  return 1;
#else
  UNUSED(J);
  return 0;
#endif
}

void lj_ffrecord_post_ccall(jit_State *J)
{
  global_State *g = J2G(J);
  GCfunc *fn = J->sj_ccall_fn;
  const SJDirectEntry *de = (const SJDirectEntry *)J->sj_direct_match;
  uint32_t nargs = J->sj_ccall_nargs;
  BCReg cbase = J->sj_ccall_cbase;
  uint32_t is_multres = (J->sj_ccall_nwant < 0) ? 1u : 0u;
  uint32_t nwant, i, safe_ofs, meta, type_sig, arg_sig, has_alt = 0, alt_irt = 0;
  IRType rtypes[SJ_CCALL_MAXRES];
  TRef saved_fn_tr = J->sj_ccall_fn_tr;
  TRef fn_tr, status;

  J->sj_ccall_fn_tr = 0;
  J->sj_direct_match = NULL;
  g->sj_recording_ccall = 0;

  /* Verify fn->c.f(L) returned directly to retpc without re-entering Lua,
  ** growing the stack, yielding, or triggering GC/hooks.
  */
  if (g->sj_ccall_reentered ||
      J->pc != J->sj_ccall_retpc ||
      J->L->base != J->sj_ccall_caller_lbase ||
      J->pt != J->sj_ccall_caller_pt) {
    sj_ccall_blacklist(J->L, fn);
    lj_trace_err(J, LJ_TRERR_NYIFFU);
  }

  /* Emit direct native IR_CALLXS if matched and return values conform. */
  if (de && sj_record_direct_ccall(J, de))
    return;

  if (is_multres) {
    ptrdiff_t got = J->L->top - (J->L->base + cbase);
    if (got < 0 || got > SJ_CCALL_MAXRES)
      lj_trace_err(J, LJ_TRERR_NYIFFU);
    nwant = (uint32_t)got;
  } else {
    nwant = (uint32_t)J->sj_ccall_nwant;
  }

  /* Inspect actual returned types from the interpreter execution. */
  type_sig = 0;
  for (i = 0; i < nwant; i++) {
    IRType t = itype2irt(&J->L->base[cbase + i]);
    if (!sj_irt_is_ccall_supported(t))
      lj_trace_err(J, LJ_TRERR_NYIFFU);
    rtypes[i] = t;
    type_sig |= ((uint32_t)t & 0xfu) << (i * 4);
  }

  /* Single-result alternate fast side-exit (true<->false or obj->nil). */
  if (nwant == 1) {
    if (rtypes[0] == IRT_TRUE) {
      has_alt = 1; alt_irt = IRT_FALSE;
    } else if (rtypes[0] == IRT_FALSE) {
      has_alt = 1; alt_irt = IRT_TRUE;
    } else if (rtypes[0] != IRT_NIL) {
      has_alt = 1; alt_irt = IRT_NIL;
    }
    if (has_alt)
      type_sig |= (alt_irt & 0xfu) << 28;
  }

  /* Safe Lua stack offset above all trace-live slots, caller framesize,
  ** returned-to frame (when retdepth > 0), and root framesize.
  */
  safe_ofs = (uint32_t)(J->baseslot + J->maxslot);
  if (J->sj_ccall_caller_pt) {
    uint32_t caller_bs = (uint32_t)(J->baseslot - (cbase + 1 + LJ_FR2));
    uint32_t cfsz = caller_bs + (uint32_t)J->sj_ccall_caller_pt->framesize + 4u;
    if (safe_ofs < cfsz) safe_ofs = cfsz;
  }
  if (J->sj_ret_pt) {
    uint32_t rfsz = (uint32_t)J->sj_ret_pt->framesize + 4u;
    if (safe_ofs < rfsz) safe_ofs = rfsz;
  }
  if (gcref(J->cur.startpt)) {
    uint32_t fsz = (uint32_t)gco2pt(gcref(J->cur.startpt))->framesize + 4u;
    if (safe_ofs < fsz) safe_ofs = fsz;
  }
  safe_ofs += 4u;
  if (safe_ofs <= (uint32_t)J->sj_ccall_last_safe_ofs)
    safe_ofs = (uint32_t)J->sj_ccall_last_safe_ofs + 1u;
  if (safe_ofs >= 4096u)
    lj_trace_err(J, LJ_TRERR_STACKOV);
  J->sj_ccall_last_safe_ofs = (uint16_t)safe_ofs;

  meta = (nargs & 0xfu) |
         ((nwant & 0xfu) << 4) |
         (((uint32_t)cbase & 0xffu) << 8) |
         (is_multres << 16) |
         (has_alt << 17) |
         ((safe_ofs & 0xfffu) << 18);

  /* Store non-primitive arguments unboxed into g->sj_ccall_raw[] (zero TBAR/AREF!). */
  arg_sig = 0;
  for (i = 0; i < nargs; i++) {
    TRef arg = J->sj_ccall_args[i];
    IRType at;
    lj_assertJ(arg != 0, "unloaded slot (TRef==0) in sj_ccall_args[%u]", i);
    if (LJ_UNLIKELY(!arg))
      lj_trace_err(J, LJ_TRERR_NYIFFU);
    if (!LJ_DUALNUM && tref_isinteger(arg))
      arg = emitir(IRTN(IR_CONV), arg, IRCONV_NUM_INT);
    at = tref_type(arg);
    if (!sj_irt_is_ccall_supported(at))
      lj_trace_err(J, LJ_TRERR_NYIFFU);
    arg_sig |= ((uint32_t)at & 0xfu) << (i * 4);
    if (!irtype_ispri(at)) {
      TRef ptr = lj_ir_kptr(J, &g->sj_ccall_raw[i]);
      emitir(IRT(IR_XSTORE, at), ptr, arg);
    }
  }

  fn_tr = saved_fn_tr ? saved_fn_tr : lj_ir_kfunc(J, fn);
  {
    SJCcallArgSig arg_sig_full = (SJCcallArgSig)arg_sig;
#if LJ_64 && SJ_HAS_MJIT
    if (isluafunc(fn) && J->framedepth == 1 &&
        J->sj_ccall_caller_pt != NULL &&
        J->sj_ccall_retpc >= proto_bc(J->sj_ccall_caller_pt) &&
        (uintptr_t)(J->sj_ccall_retpc - proto_bc(J->sj_ccall_caller_pt)) <=
            (uintptr_t)J->sj_ccall_caller_pt->sizebc) {
      uint32_t ret_ofs = (uint32_t)(J->sj_ccall_retpc -
                                    proto_bc(J->sj_ccall_caller_pt));
      arg_sig_full |= ((uint64_t)ret_ofs << 32);
    }
#endif
    status = lj_ir_call(J, IRCALL_sj_jit_ccall, fn_tr,
                        lj_ir_kint(J, (int32_t)meta),
                        lj_ir_kint(J, (int32_t)type_sig),
                        lj_ir_kintp(J, (intptr_t)arg_sig_full));
  }

  /* Guard stack headroom BEFORE popping frame: -1 cleanly retries BC_FUNCC. */
  emitir(IRTGI(IR_NE), status, lj_ir_kint(J, -1));

  /* Pop C frame back to Lua caller at retpc. */
  J->framedepth--;
  while (J->sj_tc_rec_len > 0 && J->sj_tc_rec_slot[J->sj_tc_rec_len - 1] >= J->baseslot)
    J->sj_tc_rec_len--;
  J->baseslot -= cbase + 1 + LJ_FR2;
  J->base -= cbase + 1 + LJ_FR2;
  for (i = 0; i < nwant; i++)
    J->base[cbase + i] = TREF_NIL;
  if (nwant == 0)
    J->base[cbase] = 0;
#if LJ_FR2
  if (nwant <= 1)
    J->base[cbase + 1] = 0;
#endif
  J->maxslot = cbase + (BCReg)nwant;

  /* Snapshot A: post-call at retpc (SNAPCOUNT_DONE — never side-traced). */
  J->mergesnap = 0;
  lj_snap_add(J);
  J->cur.snap[J->cur.nsnap - 1].count = SNAPCOUNT_DONE;

  if (has_alt) {
    /* Status 1 = unexpected type/count/reentry -> exit via Snapshot A. */
    emitir(IRTGI(IR_NE), status, lj_ir_kint(J, 1));
    /* Snapshot B: hot side-exit with TREF_PRI(alt_irt) so side traces compile! */
    J->base[cbase] = TREF_PRI(alt_irt);
    J->mergesnap = 0;
    lj_snap_add(J);
    emitir(IRTGI(IR_EQ), status, lj_ir_kint(J, 0));
  } else {
    emitir(IRTGI(IR_EQ), status, lj_ir_kint(J, 0));
  }

  /* Load verified unboxed results directly via IR_XLOAD (zero loads for pri,
  ** zero redundant runtime tag checks — sj_jit_ccall already verified type_sig).
  */
  for (i = 0; i < nwant; i++) {
    if (irtype_ispri(rtypes[i])) {
      J->base[cbase + i] = TREF_PRI(rtypes[i]);
    } else {
      TRef ptr = lj_ir_kptr(J, &g->sj_ccall_raw[i]);
      J->base[cbase + i] = emitir(IRT(IR_XLOAD, rtypes[i]), ptr, 0);
    }
  }

  /* Trigger Snapshot C with real result TRefs before recording retpc (mandatory!). */
  J->needsnap = 1;
}
#else
/* Must stop the trace for classic C functions with arbitrary side-effects. */
#define recff_c		recff_nyi
#endif

/* Emit BUFHDR for the global temporary buffer. */
static TRef recff_bufhdr(jit_State *J)
{
  return emitir(IRT(IR_BUFHDR, IRT_PGC),
		lj_ir_kptr(J, &J2G(J)->tmpbuf), IRBUFHDR_RESET);
}

/* Emit TMPREF. */
static TRef recff_tmpref(jit_State *J, TRef tr, int mode)
{
  if (!LJ_DUALNUM && tref_isinteger(tr))
    tr = emitir(IRTN(IR_CONV), tr, IRCONV_NUM_INT);
  return emitir(IRT(IR_TMPREF, IRT_PGC), tr, mode);
}

/* -- Base library fast functions ----------------------------------------- */

static void LJ_FASTCALL recff_assert(jit_State *J, RecordFFData *rd)
{
  /* Arguments already specialized. The interpreter throws for nil/false. */
  rd->nres = J->maxslot;  /* Pass through all arguments. */
}

static void LJ_FASTCALL recff_type(jit_State *J, RecordFFData *rd)
{
  /* Arguments already specialized. Result is a constant string. Neat, huh? */
  uint32_t t;
  if (tvisnumber(&rd->argv[0]))
    t = ~LJ_TNUMX;
  else if (LJ_64 && !LJ_GC64 && tvislightud(&rd->argv[0]))
    t = ~LJ_TLIGHTUD;
  else
    t = ~itype(&rd->argv[0]);
  J->base[0] = lj_ir_kstr(J, strV(&J->fn->c.upvalue[t]));
  UNUSED(rd);
}

static void LJ_FASTCALL recff_getmetatable(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  if (tr) {
    RecordIndex ix;
    ix.tab = tr;
    copyTV(J->L, &ix.tabv, &rd->argv[0]);
    if (lj_record_mm_lookup(J, &ix, MM_metatable))
      J->base[0] = ix.mobj;
    else
      J->base[0] = ix.mt;
  }  /* else: Interpreter will throw. */
}

static void LJ_FASTCALL recff_setmetatable(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  TRef mt = J->base[1];
  if (tref_istab(tr) && (tref_istab(mt) || (mt && tref_isnil(mt)))) {
    TRef fref, mtref;
    RecordIndex ix;
#if defined(STARVEJIT) && LJ_GC64
    int sj_need_mark_oop = 0;
#endif
    ix.tab = tr;
    copyTV(J->L, &ix.tabv, &rd->argv[0]);
    lj_record_mm_lookup(J, &ix, MM_metatable); /* Guard for no __metatable. */
#if defined(STARVEJIT) && LJ_GC64
    if (tref_istab(mt)) {
      GCtab *tab = tabV(&rd->argv[0]);
      GCtab *mtab = tabV(&rd->argv[1]);
      int fresh_empty = 0;
      uint32_t need_mt_flags = SJ_TAB_EVER_MT;
      if (!(mtab->sj_fb_voted & SJ_TAB_EVER_MT))
        sj_tab_mark_ever_mt(J2G(J), mtab);
      if (!J2G(J)->sj_no_shape) {
        if ((mtab->sj_fb_voted & (SJ_TAB_EVER_MT | SJ_TAB_NO_WEAK_MT)) ==
            (SJ_TAB_EVER_MT | SJ_TAB_NO_WEAK_MT)) {
          /* R34A: Fold sticky SJ_TAB_NO_WEAK_MT into existing IRFL_TAB_SJFLAGS check
          ** (0 extra IR, immune to function Comp:Method() zeroing mtab->nomm!). */
          if (sj_tab_is_shaped(tab) ||
              (IR(tref_ref(tr))->o != IR_TNEW && IR(tref_ref(tr))->o != IR_TDUP))
            need_mt_flags |= SJ_TAB_NO_WEAK_MT;
        } else {
          cTValue *mmode = lj_tab_getstr(mtab, mmname_str(J2G(J), MM_mode));
          if (mmode && !tvisnil(mmode)) {
            if (sj_tab_is_shaped(tab))
              lj_trace_err(J, LJ_TRERR_NYIFFU);
            if (tab->hmask == 0) {
              TRef nd = emitir(IRT(IR_FLOAD, IRT_PGC), tr, IRFL_TAB_NODE);
              emitir(IRTG(IR_EQ, IRT_PGC), nd, lj_ir_kkptr(J, niltvg(J2G(J))));
            } else {
              TRef hm = emitir(IRTI(IR_FLOAD), tr, IRFL_TAB_HMASK);
              emitir(IRTGI(IR_NE), hm, lj_ir_kint(J, 0));
            }
          } else if (sj_tab_is_shaped(tab) ||
                     (IR(tref_ref(tr))->o != IR_TNEW && IR(tref_ref(tr))->o != IR_TDUP)) {
            mtab->nomm |= (uint8_t)(1u << MM_mode);
            TRef mnm = emitir(IRT(IR_FLOAD, IRT_U8), mt, IRFL_TAB_NOMM);
            TRef mbit2 = emitir(IRTI(IR_BAND), mnm,
                                lj_ir_kint(J, (int32_t)(1u << MM_mode)));
            emitir(IRTGI(IR_NE), mbit2, lj_ir_kint(J, 0));
          }
        }
      }
      if ((mtab->sj_fb_voted & need_mt_flags) == need_mt_flags) {
        if (!tref_isk(mt) || (need_mt_flags & SJ_TAB_NO_WEAK_MT)) {
          TRef mfl = emitir(IRT(IR_FLOAD, IRT_U8), mt, IRFL_TAB_SJFLAGS);
          TRef mbit = emitir(IRTI(IR_BAND), mfl, lj_ir_kint(J, (int32_t)need_mt_flags));
          emitir(IRTGI(IR_EQ), mbit, lj_ir_kint(J, (int32_t)need_mt_flags));
        }
      } else if (!tref_isk(mt)) {
        /* Recorded metatable failed sj_tab_mark_ever_mt (e.g. had string tombstone);
        ** never let a polymorphic dynamic mt bypass sj_tab_mark_ever_mt. */
        lj_trace_err(J, LJ_TRERR_NYIFFU);
      }
      if (!tref_isk(tr)) {
        IRRef tref = tref_ref(tr);
        IRIns *tir = IR(tref);
        if (tir->o == IR_TNEW &&
            J->chain[IR_HSTORE] <= tref && J->chain[IR_ASTORE] <= tref &&
            J->chain[IR_NEWREF] <= tref && J->chain[IR_CALLS] <= tref &&
            J->sj_last_callxs_mut_ref <= tref) {
          fresh_empty = 1;  /* Pure IR_TNEW table has 0 pre-populated keys. */
        }
      }
      if (!fresh_empty) {
        if (!(tab->sj_fb_slot & SJ_TAB_UNMARKED_OOP)) {
          TRef fbs = emitir(IRT(IR_FLOAD, IRT_U8), tr, IRFL_TAB_FBSLOT);
          TRef ubit = emitir(IRTI(IR_BAND), fbs,
                             lj_ir_kint(J, (int32_t)(SJ_TAB_UNMARKED_OOP >> 8)));
          emitir(IRTGI(IR_EQ), ubit, lj_ir_kint(J, 0));
        } else {
          sj_tab_mark_oop_inst(J2G(J), tab, mtab);
          sj_need_mark_oop = 1;
        }
      }
    }
#endif
    fref = emitir(IRT(IR_FREF, IRT_PGC), tr, IRFL_TAB_META);
    mtref = tref_isnil(mt) ? lj_ir_knull(J, IRT_TAB) : mt;
    emitir(IRT(IR_FSTORE, IRT_TAB), fref, mtref);
#if defined(STARVEJIT) && LJ_GC64
    if (sj_need_mark_oop)
      lj_ir_call(J, IRCALL_sj_tab_mark_oop_inst_jit, tr);
#endif
#if defined(STARVEJIT) && LJ_GC64
    {
      IRIns *tir = IR(tref_ref(tr));
      if (tir->o != IR_TNEW && tir->o != IR_TDUP &&
          !(tir->o == IR_CALLA && tir->op2 == IRCALL_lj_tab_new_fb_jit)) {
        TRef sfref = emitir(IRT(IR_FREF, IRT_PGC), tr, IRFL_TAB_SJFLAGS);
        TRef oldf = emitir(IRT(IR_FLOAD, IRT_U8), tr, IRFL_TAB_SJFLAGS);
        TRef newf = emitir(IRTI(IR_BAND), oldf,
                           lj_ir_kint(J, (int32_t)(uint8_t)~SJ_TAB_NOMETA_INDEX));
        emitir(IRT(IR_FSTORE, IRT_U8), sfref, newf);
      }
    }
#endif
    if (!tref_isnil(mt))
      emitir(IRT(IR_TBAR, IRT_NIL), tr, mt);
    J->base[0] = tr;
    J->needsnap = 1;
  }  /* else: Interpreter will throw. */
}

static void LJ_FASTCALL recff_rawget(jit_State *J, RecordFFData *rd)
{
  RecordIndex ix;
  ix.tab = J->base[0]; ix.key = J->base[1];
  if (tref_istab(ix.tab) && ix.key) {
    ix.val = 0; ix.idxchain = 0;
    settabV(J->L, &ix.tabv, tabV(&rd->argv[0]));
    copyTV(J->L, &ix.keyv, &rd->argv[1]);
    J->base[0] = lj_record_idx(J, &ix);
  }  /* else: Interpreter will throw. */
}

static void LJ_FASTCALL recff_rawset(jit_State *J, RecordFFData *rd)
{
  RecordIndex ix;
  ix.tab = J->base[0]; ix.key = J->base[1]; ix.val = J->base[2];
  if (tref_istab(ix.tab) && ix.key && ix.val) {
    ix.idxchain = 0;
    settabV(J->L, &ix.tabv, tabV(&rd->argv[0]));
    copyTV(J->L, &ix.keyv, &rd->argv[1]);
    copyTV(J->L, &ix.valv, &rd->argv[2]);
    lj_record_idx(J, &ix);
    /* Pass through table at J->base[0] as result. */
  }  /* else: Interpreter will throw. */
}

static void LJ_FASTCALL recff_rawequal(jit_State *J, RecordFFData *rd)
{
  TRef tra = J->base[0];
  TRef trb = J->base[1];
  if (tra && trb) {
    int diff = lj_record_objcmp(J, tra, trb, &rd->argv[0], &rd->argv[1]);
    J->base[0] = diff ? TREF_FALSE : TREF_TRUE;
  }  /* else: Interpreter will throw. */
}

#if LJ_52
static void LJ_FASTCALL recff_rawlen(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  if (tref_isstr(tr))
    J->base[0] = emitir(IRTI(IR_FLOAD), tr, IRFL_STR_LEN);
  else if (tref_istab(tr))
    J->base[0] = emitir(IRTI(IR_ALEN), tr, TREF_NIL);
  /* else: Interpreter will throw. */
  UNUSED(rd);
}
#endif

static void LJ_FASTCALL recff_unpack(jit_State *J, RecordFFData *rd)
{
  TRef trtab, trstart, trend;
  int32_t start, end;
  GCtab *t;
  /* Check for table. */
  trtab = J->base[0];
  if (!tref_istab(trtab)) return;  /* Interpreter will throw. */
  t = tabV(&rd->argv[0]);
  /* Starting index. */
  trstart = J->base[1];
  if (tref_isnil(trstart)) {  /* Default start = 1. */
    start = 1;
    trstart = lj_ir_kint(J, 1);
  } else {
    start = argv2int(J, &rd->argv[1]);
    trstart = lj_opt_narrow_toint(J, trstart);
    if (!tref_isk(trstart))
      emitir(IRTGI(IR_EQ), trstart, lj_ir_kint(J, start));
  }
  /* Ending index. */
  trend = J->base[2];
  if (J->maxslot < 3 || tref_isnil(trend)) {  /* Default end = #t. */
    end = (int32_t)lj_tab_len(t);
    trend = emitir(IRTI(IR_ALEN), trtab, TREF_NIL);
  } else {
    end = argv2int(J, &rd->argv[2]);
    trend = lj_opt_narrow_toint(J, trend);
  }
  if (!tref_isk(trend))
    emitir(IRTGI(IR_EQ), trend, lj_ir_kint(J, end));
  if (start <= end) {
    RecordIndex ix;
    int32_t i;
    uint32_t len = (uint32_t)end - (uint32_t)start;
    if (len > LJ_MAX_JSLOTS || (uint32_t)J->baseslot + len > LJ_MAX_JSLOTS)
      lj_trace_err_info(J, LJ_TRERR_STACKOV);
    rd->nres = (ptrdiff_t)(len + 1);
    ix.tab = trtab; ix.val = 0; ix.idxchain = 0;
    settabV(J->L, &ix.tabv, t);
    for (i = start; ; i++) {
      ix.key = lj_ir_kint(J, i);
      setintV(&ix.keyv, i);
      J->base[i - start] = lj_record_idx(J, &ix);
      if (i == end) break;
    }
  } else {  /* Empty result. */
    emitir(IRTGI(IR_LT), trend, trstart);
    rd->nres = 0;
  }
}

/* Determine mode of select() call. */
int32_t lj_ffrecord_select_mode(jit_State *J, TRef tr, TValue *tv)
{
  if (tref_isstr(tr) && *strVdata(tv) == '#') {  /* select('#', ...) */
    if (strV(tv)->len == 1) {
      emitir(IRTG(IR_EQ, IRT_STR), tr, lj_ir_kstr(J, strV(tv)));
    } else {
      TRef trptr = emitir(IRT(IR_STRREF, IRT_PGC), tr, lj_ir_kint(J, 0));
      TRef trchar = emitir(IRT(IR_XLOAD, IRT_U8), trptr, IRXLOAD_READONLY);
      emitir(IRTGI(IR_EQ), trchar, lj_ir_kint(J, '#'));
    }
    return 0;
  } else {  /* select(n, ...) */
    int32_t start = argv2int(J, tv);
    if (start == 0) lj_trace_err(J, LJ_TRERR_BADTYPE);  /* A bit misleading. */
    return start;
  }
}

static void LJ_FASTCALL recff_select(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  if (tr) {
    ptrdiff_t start = lj_ffrecord_select_mode(J, tr, &rd->argv[0]);
    if (start == 0) {  /* select('#', ...) */
      J->base[0] = lj_ir_kint(J, J->maxslot - 1);
    } else if (tref_isk(tr)) {  /* select(k, ...) */
      ptrdiff_t n = (ptrdiff_t)J->maxslot;
      if (start < 0) start += n;
      else if (start > n) start = n;
      if (start >= 1) {
	ptrdiff_t i;
	rd->nres = n - start;
	for (i = 0; i < n - start; i++)
	  J->base[i] = J->base[start+i];
      }  /* else: Interpreter will throw. */
    } else {
      recff_nyiu(J, rd);
      return;
    }
  }  /* else: Interpreter will throw. */
}

static void LJ_FASTCALL recff_tonumber(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  TRef base = J->base[1];
  if (tr && !tref_isnil(base)) {
    base = lj_opt_narrow_toint(J, base);
    if (!tref_isk(base) || IR(tref_ref(base))->i != 10) {
      recff_nyiu(J, rd);
      return;
    }
  }
  if (tref_isnumber_str(tr)) {
    if (tref_isstr(tr)) {
      TValue tmp;
      if (!lj_strscan_numL(J->L, strV(&rd->argv[0]), &tmp)) {
	recff_nyiu(J, rd);  /* Would need an inverted STRTO for this case. */
	return;
      }
      tr = emitir(IRTG(IR_STRTO, IRT_NUM), tr, 0);
    }
#if LJ_HASFFI
  } else if (tref_iscdata(tr)) {
    lj_crecord_tonumber(J, rd);
    return;
#endif
  } else {
    tr = TREF_NIL;
  }
  J->base[0] = tr;
  UNUSED(rd);
}

static TValue *recff_metacall_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  jit_State *J = (jit_State *)ud;
#ifdef STARVEJIT
  lj_record_ff_tailcall(J, 0, 1);
#else
  lj_record_tailcall(J, 0, 1);
#endif
  UNUSED(L); UNUSED(dummy);
  return NULL;
}

static int recff_metacall(jit_State *J, RecordFFData *rd, MMS mm)
{
  RecordIndex ix;
  ix.tab = J->base[0];
  copyTV(J->L, &ix.tabv, &rd->argv[0]);
  if (lj_record_mm_lookup(J, &ix, mm)) {  /* Has metamethod? */
    int errcode;
    TValue argv0;
    /* Temporarily insert metamethod below object. */
    J->base[1+LJ_FR2] = J->base[0];
    J->base[0] = ix.mobj;
    copyTV(J->L, &argv0, &rd->argv[0]);
    copyTV(J->L, &rd->argv[1+LJ_FR2], &rd->argv[0]);
    copyTV(J->L, &rd->argv[0], &ix.mobjv);
    /* Need to protect lj_record_tailcall because it may throw. */
    errcode = lj_vm_cpcall(J->L, NULL, J, recff_metacall_cp);
    /* Always undo Lua stack changes to avoid confusing the interpreter. */
    copyTV(J->L, &rd->argv[0], &argv0);
    if (errcode)
      lj_err_throw(J->L, errcode);  /* Propagate errors. */
    rd->nres = -1;  /* Pending call. */
    return 1;  /* Tailcalled to metamethod. */
  }
  return 0;
}

static void LJ_FASTCALL recff_tostring(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  if (tref_isstr(tr)) {
    /* Ignore __tostring in the string base metatable. */
    /* Pass on result in J->base[0]. */
  } else if (tr && !recff_metacall(J, rd, MM_tostring)) {
    if (tref_isnumber(tr)) {
      J->base[0] = emitir(IRT(IR_TOSTR, IRT_STR), tr,
			  tref_isnum(tr) ? IRTOSTR_NUM : IRTOSTR_INT);
    } else if (tref_ispri(tr)) {
      J->base[0] = lj_ir_kstr(J, lj_strfmt_obj(J->L, &rd->argv[0]));
    } else {
      recff_nyiu(J, rd);
      return;
    }
  }
}

static void LJ_FASTCALL recff_ipairs_aux(jit_State *J, RecordFFData *rd)
{
  RecordIndex ix;
  ix.tab = J->base[0];
  if (tref_istab(ix.tab)) {
    if (!tvisnumber(&rd->argv[1]))  /* No support for string coercion. */
      lj_trace_err(J, LJ_TRERR_BADTYPE);
    setintV(&ix.keyv, numberVint(&rd->argv[1])+1);
    settabV(J->L, &ix.tabv, tabV(&rd->argv[0]));
    ix.val = 0; ix.idxchain = 0;
    ix.key = lj_opt_narrow_toint(J, J->base[1]);
    J->base[0] = ix.key = emitir(IRTI(IR_ADD), ix.key, lj_ir_kint(J, 1));
#ifdef STARVEJIT
    /* Fast termination for pure-array ipairs (hmask == 0, idx >= asize):
    ** avoids converting idx to double + 40-cycle hardware DIV in IR_HREF.
    */
    {
      GCtab *t = tabV(&ix.tabv);
      int32_t k = numberVint(&rd->argv[1]) + 1;
      if (t->hmask == 0 && k > 0 && (MSize)k >= t->asize) {
        TRef asizeref = emitir(IRTI(IR_FLOAD), ix.tab, IRFL_TAB_ASIZE);
        TRef hmaskref;
        emitir(IRTGI(IR_ULE), asizeref, ix.key);
        hmaskref = emitir(IRTI(IR_FLOAD), ix.tab, IRFL_TAB_HMASK);
        emitir(IRTGI(IR_EQ), hmaskref, lj_ir_kint(J, 0));
        J->base[1] = TREF_NIL;
        rd->nres = 0;
        return;
      }
    }
#endif
    J->base[1] = lj_record_idx(J, &ix);
    rd->nres = tref_isnil(J->base[1]) ? 0 : 2;
  }  /* else: Interpreter will throw. */
}

static void LJ_FASTCALL recff_xpairs(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  if (!((LJ_52 || (LJ_HASFFI && tref_iscdata(tr))) &&
	recff_metacall(J, rd, MM_pairs + rd->data))) {
    if (tref_istab(tr)) {
      J->base[0] = lj_ir_kfunc(J, funcV(&J->fn->c.upvalue[0]));
      J->base[1] = tr;
      J->base[2] = rd->data ? lj_ir_kint(J, 0) : TREF_NIL;
      rd->nres = 3;
    }  /* else: Interpreter will throw. */
  }
}

static void LJ_FASTCALL recff_pcall(jit_State *J, RecordFFData *rd)
{
  if (J->maxslot >= 1) {
#if LJ_FR2
    /* Shift function arguments up. */
    memmove(J->base + 1, J->base, sizeof(TRef) * J->maxslot);
#endif
    lj_record_call(J, 0, J->maxslot - 1);
    rd->nres = -1;  /* Pending call. */
    J->needsnap = 1;  /* Start catching on-trace errors. */
  }  /* else: Interpreter will throw. */
}

static TValue *recff_xpcall_cp(lua_State *L, lua_CFunction dummy, void *ud)
{
  jit_State *J = (jit_State *)ud;
  lj_record_call(J, 1, J->maxslot - 2);
  UNUSED(L); UNUSED(dummy);
  return NULL;
}

static void LJ_FASTCALL recff_xpcall(jit_State *J, RecordFFData *rd)
{
  if (J->maxslot >= 2) {
    TValue argv0, argv1;
    TRef tmp;
    int errcode;
    /* Swap function and traceback. */
    tmp = J->base[0]; J->base[0] = J->base[1]; J->base[1] = tmp;
    copyTV(J->L, &argv0, &rd->argv[0]);
    copyTV(J->L, &argv1, &rd->argv[1]);
    copyTV(J->L, &rd->argv[0], &argv1);
    copyTV(J->L, &rd->argv[1], &argv0);
#if LJ_FR2
    /* Shift function arguments up. */
    memmove(J->base + 2, J->base + 1, sizeof(TRef) * (J->maxslot-1));
#endif
    /* Need to protect lj_record_call because it may throw. */
    errcode = lj_vm_cpcall(J->L, NULL, J, recff_xpcall_cp);
    /* Always undo Lua stack swap to avoid confusing the interpreter. */
    copyTV(J->L, &rd->argv[0], &argv0);
    copyTV(J->L, &rd->argv[1], &argv1);
    if (errcode)
      lj_err_throw(J->L, errcode);  /* Propagate errors. */
    rd->nres = -1;  /* Pending call. */
    J->needsnap = 1;  /* Start catching on-trace errors. */
  }  /* else: Interpreter will throw. */
}

static void LJ_FASTCALL recff_getfenv(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  /* Only support getfenv(0) for now. */
  if (tref_isint(tr) && tref_isk(tr) && IR(tref_ref(tr))->i == 0) {
    TRef trl = emitir(IRT(IR_LREF, IRT_THREAD), 0, 0);
    J->base[0] = emitir(IRT(IR_FLOAD, IRT_TAB), trl, IRFL_THREAD_ENV);
    return;
  }
  recff_nyiu(J, rd);
}

#ifdef STARVEJIT
/* Compile-time proof that table `tabref` has at least one non-nil entry
** (so `lj_tab_isempty(tab) == 0`), avoiding an IRCALL_lj_tab_isempty stub call.
** Walks backward over the current linear trace, stopping at any instruction
** that could delete an entry (nil ASTORE/HSTORE) or trigger GC/arbitrary calls.
*/
static int sj_tab_proven_nonempty(jit_State *J, IRRef tabref)
{
  IRRef ref;
  int limit = 128;
  if (tabref == 0) return 0;
  for (ref = J->cur.nins - 1; ref >= REF_FIRST && --limit >= 0; ref--) {
    IRIns *ir = IR(ref);
    IROp o = (IROp)ir->o;
    if (o == IR_ALOAD || o == IR_HLOAD) {
      if (irt_isguard(ir->t) && irt_type(ir->t) != IRT_NIL) {
        IRIns *href = IR(ir->op1);
        IRRef tref = 0;
        if (o == IR_ALOAD && href->o == IR_AREF) {
          IRIns *arr = IR(href->op1);
          if (arr->o == IR_FLOAD && arr->op2 == IRFL_TAB_ARRAY)
            tref = arr->op1;
        } else if (o == IR_HLOAD) {
          if (href->o == IR_HREF || href->o == IR_NEWREF) {
            tref = href->op1;
          } else if (href->o == IR_HREFK) {
            IRIns *node = IR(href->op1);
            if (node->o == IR_FLOAD &&
                (node->op2 == IRFL_TAB_NODE || node->op2 == IRFL_TAB_ARRAY))
              tref = node->op1;
          }
        }
        if (tref == tabref) return 1;
      }
    } else if (o == IR_ASTORE || o == IR_HSTORE) {
      IRIns *val = IR(ir->op2);
      if (irt_isnil(val->t)) {
        return 0;
      } else {
        IRIns *href = IR(ir->op1);
        IRRef tref = 0;
        if (o == IR_ASTORE && href->o == IR_AREF) {
          IRIns *arr = IR(href->op1);
          if (arr->o == IR_FLOAD && arr->op2 == IRFL_TAB_ARRAY)
            tref = arr->op1;
        } else if (o == IR_HSTORE) {
          if (href->o == IR_HREF || href->o == IR_NEWREF) {
            tref = href->op1;
          } else if (href->o == IR_HREFK) {
            IRIns *node = IR(href->op1);
            if (node->o == IR_FLOAD &&
                (node->op2 == IRFL_TAB_NODE || node->op2 == IRFL_TAB_ARRAY))
              tref = node->op1;
          }
        }
        if (tref == tabref) return 1;
      }
    } else if (o == IR_CALLL && ir->op2 == IRCALL_lj_tab_isempty) {
      /* Pure read-only emptiness check: cannot mutate tables or trigger GC. */
      continue;
    } else if (o == IR_CALLS || o == IR_CALLXS || o == IR_CALLA ||
               o == IR_CALLL || o == IR_CALLN ||
               o == IR_TNEW || o == IR_TDUP || o == IR_SNEW ||
               o == IR_CNEW || o == IR_NEWREF ||
               o == IR_GCSTEP || o == IR_RETF) {
      return 0;
    }
  }
  return 0;
}
#endif

static void LJ_FASTCALL recff_next(jit_State *J, RecordFFData *rd)
{
#if LJ_BE
  /* YAGNI: Disabled on big-endian due to issues with lj_vm_next,
  ** IR_HIOP, RID_RETLO/RID_RETHI and ra_destpair.
  */
  recff_nyi(J, rd);
#else
  TRef tab = J->base[0];
  if (tref_istab(tab)) {
    RecordIndex ix;
    cTValue *keyv;
#ifdef STARVEJIT
    /* Fuse `if next(t) == nil` / `next(t) ~= nil` when the returned key slot
    ** is a provably dead expression temporary (`bc_a(BC_JMP) <= dst`): avoids
    ** key-type guard exits across heterogeneous key types (INT/STR/TAB/FUNC).
    */
    if (tref_isnil(J->base[1]) && J->framedepth && frame_islua(J->L->base - 1)) {
      const BCIns *retpc = frame_pc(J->L->base - 1);
      BCIns callins = retpc[-1];
      if (bc_op(callins) == BC_CALL && bc_b(callins) == 2) {
        BCReg dst = bc_a(callins);
        BCIns cmpins = retpc[0];
        BCOp cmpop = bc_op(cmpins);
        int is_nil_cmp = ((cmpop == BC_ISEQP || cmpop == BC_ISNEP) &&
                          bc_a(cmpins) == dst && bc_d(cmpins) == 0);
        int is_bool_cmp = ((cmpop == BC_IST || cmpop == BC_ISF) &&
                           bc_d(cmpins) == dst);
        if ((is_nil_cmp || is_bool_cmp) &&
            bc_op(retpc[1]) == BC_JMP && bc_a(retpc[1]) <= dst) {
          GCtab *t = tabV(&rd->argv[0]);
          int ok = 1;
          if (is_bool_cmp) {
            TValue fkey;
            setboolV(&fkey, 0);
            if (!tvisnil(lj_tab_get(J->L, t, &fkey))) {
              ok = 0;
            } else {
              RecordIndex fix;
              fix.tab = tab;
              settabV(J->L, &fix.tabv, t);
              fix.key = TREF_FALSE;
              setboolV(&fix.keyv, 0);
              fix.val = 0;
              fix.idxchain = 0;
              (void)lj_record_idx(J, &fix);
            }
          }
          if (ok) {
            int32_t empty = lj_tab_isempty(t);
            if (!empty && sj_tab_proven_nonempty(J, tref_ref(tab))) {
              J->base[0] = TREF_TRUE | TREF_NONNIL_TMP;
            } else if (t->hmask == 0 && t->asize <= 2u
#if LJ_GC64
                       && !sj_tab_is_shaped(t)
#endif
                      ) {
              /* R31A-P4a: Inline tiny array-only emptiness check (enables S2L
              ** forwarding from table.remove, zero stub call!). */
              TRef tr_asize = emitir(IRTI(IR_FLOAD), tab, IRFL_TAB_ASIZE);
              TRef tr_hmask = emitir(IRTI(IR_FLOAD), tab, IRFL_TAB_HMASK);
              emitir(IRTGI(IR_EQ), tr_asize, lj_ir_kint(J, (int32_t)t->asize));
              emitir(IRTGI(IR_EQ), tr_hmask, lj_ir_kint(J, 0));
#if LJ_GC64
              if (!J2G(J)->sj_no_shape) {
                TRef tr_bloom = emitir(IRTI(IR_FLOAD), tab, IRFL_TAB_BLOOM);
                emitir(IRTGI(IR_EQ), tr_bloom, lj_ir_kint(J, 0));
              }
#endif
              if (t->asize > 0) {
                TRef array = emitir(IRT(IR_FLOAD, IRT_PGC), tab, IRFL_TAB_ARRAY);
                if (empty) {
                  uint32_t ai;
                  for (ai = 0; ai < t->asize; ai++) {
                    TRef aref = emitir(IRT(IR_AREF, IRT_PGC), array,
                                       lj_ir_kint(J, (int32_t)ai));
                    emitir(IRTG(IR_ALOAD, IRT_NIL), aref, 0);
                  }
                } else {
                  uint32_t ai = (t->asize > 1u && !tvisnil(&tvref(t->array)[1]))
                                ? 1u : 0u;
                  TRef aref = emitir(IRT(IR_AREF, IRT_PGC), array,
                                     lj_ir_kint(J, (int32_t)ai));
                  IRType vt = itype2irt(&tvref(t->array)[ai]);
                  (void)emitir(IRTG(IR_ALOAD, vt), aref, 0);
                }
              }
              J->base[0] = empty ? TREF_NIL : (TREF_TRUE | TREF_NONNIL_TMP);
#if LJ_GC64 && LJ_LE
            } else if (t->asize == 0 && t->hmask == 1u) {
              /* R31A-P4a: Inline 2-node hash-only emptiness check (2 x64 cmps,
              ** zero stub call; uses IRXLOAD_VOLATILE so HSTORE cannot reorder). */
              TRef tr_asize = emitir(IRTI(IR_FLOAD), tab, IRFL_TAB_ASIZE);
              TRef tr_hmask = emitir(IRTI(IR_FLOAD), tab, IRFL_TAB_HMASK);
              TRef tr_node;
              emitir(IRTGI(IR_EQ), tr_asize, lj_ir_kint(J, 0));
              emitir(IRTGI(IR_EQ), tr_hmask, lj_ir_kint(J, 1));
              tr_node = emitir(IRT(IR_FLOAD, IRT_PGC), tab, IRFL_TAB_NODE);
              if (empty) {
                TRef p0 = emitir(IRT(IR_ADD, IRT_PGC), tr_node, lj_ir_kintpgc(J, 4));
                TRef v0 = emitir(IRT(IR_XLOAD, IRT_INT), p0, IRXLOAD_VOLATILE);
                TRef p1 = emitir(IRT(IR_ADD, IRT_PGC), tr_node,
                                 lj_ir_kintpgc(J, (int32_t)sizeof(Node) + 4));
                TRef v1 = emitir(IRT(IR_XLOAD, IRT_INT), p1, IRXLOAD_VOLATILE);
                emitir(IRTGI(IR_EQ), v0, lj_ir_kint(J, -1));
                emitir(IRTGI(IR_EQ), v1, lj_ir_kint(J, -1));
                J->base[0] = TREF_NIL;
              } else {
                Node *n = noderef(t->node);
                int32_t ofs = !tvisnil(&n[0].val) ? 4 : ((int32_t)sizeof(Node) + 4);
                TRef p = emitir(IRT(IR_ADD, IRT_PGC), tr_node, lj_ir_kintpgc(J, ofs));
                TRef v = emitir(IRT(IR_XLOAD, IRT_INT), p, IRXLOAD_VOLATILE);
                emitir(IRTGI(IR_NE), v, lj_ir_kint(J, -1));
                J->base[0] = TREF_TRUE | TREF_NONNIL_TMP;
              }
#endif
            } else {
              TRef tr = lj_ir_call(J, IRCALL_lj_tab_isempty, tab);
              if (empty) {
                emitir(IRTGI(IR_NE), tr, lj_ir_kint(J, 0));
                J->base[0] = TREF_NIL;
              } else {
                emitir(IRTGI(IR_EQ), tr, lj_ir_kint(J, 0));
                J->base[0] = TREF_TRUE | TREF_NONNIL_TMP;
              }
            }
            rd->nres = 1;
            return;
          }
        }
      }
    }
#endif
    ix.tab = tab;
    if (tref_isnil(J->base[1])) {  /* Shortcut for start of traversal. */
      ix.key = lj_ir_kint(J, 0);
      keyv = niltvg(J2G(J));
    } else if ((J->base[1] & TREF_KEYINDEX)) {
      ix.key = J->base[1] & ~TREF_KEYINDEX;
      keyv = &rd->argv[1];
    } else {
      TRef tmp = recff_tmpref(J, J->base[1], IRTMPREF_IN1);
      ix.key = lj_ir_call(J, IRCALL_lj_tab_keyindex, tab, tmp);
      keyv = &rd->argv[1];
    }
    copyTV(J->L, &ix.tabv, &rd->argv[0]);
    ix.keyv.u32.lo = lj_tab_keyindex(tabV(&ix.tabv), keyv);
    /* Omit the value, if not used by the caller. */
    ix.idxchain = (J->framedepth && frame_islua(J->L->base-1) &&
		   bc_b(frame_pc(J->L->base-1)[-1])-1 < 2);
    ix.mobj = 0;  /* We don't need the next index. */
    rd->nres = lj_record_next(J, &ix);
    J->base[0] = ix.key;
    J->base[1] = ix.val;
  }  /* else: Interpreter will throw. */
#endif
}

/* -- Math library fast functions ----------------------------------------- */

static void LJ_FASTCALL recff_math_abs(jit_State *J, RecordFFData *rd)
{
  TRef tr = lj_ir_tonum(J, J->base[0]);
  J->base[0] = emitir(IRTN(IR_ABS), tr, lj_ir_ksimd(J, LJ_KSIMD_ABS));
  UNUSED(rd);
}

/* Record rounding functions math.floor and math.ceil. */
static void LJ_FASTCALL recff_math_round(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  if (!tref_isinteger(tr)) {  /* Pass through integers unmodified. */
    tr = emitir(IRTN(IR_FPMATH), lj_ir_tonum(J, tr), rd->data);
    /* Result is integral (or NaN/Inf), but may not fit an int32_t. */
    if (LJ_DUALNUM) {  /* Try to narrow using a guarded conversion to int. */
      lua_Number n = lj_vm_foldfpm(numberVnum(&rd->argv[0]), rd->data);
      if (lj_num2int_ok(n))
	tr = emitir(IRTGI(IR_CONV), tr, IRCONV_INT_NUM|IRCONV_CHECK);
    }
    J->base[0] = tr;
  }
}

/* Record unary math.* functions, mapped to IR_FPMATH opcode. */
static void LJ_FASTCALL recff_math_unary(jit_State *J, RecordFFData *rd)
{
  J->base[0] = emitir(IRTN(IR_FPMATH), lj_ir_tonum(J, J->base[0]), rd->data);
}

/* Record math.log. */
static void LJ_FASTCALL recff_math_log(jit_State *J, RecordFFData *rd)
{
  TRef tr = lj_ir_tonum(J, J->base[0]);
  if (J->base[1]) {
#ifdef LUAJIT_NO_LOG2
    uint32_t fpm = IRFPM_LOG;
#else
    uint32_t fpm = IRFPM_LOG2;
#endif
    TRef trb = lj_ir_tonum(J, J->base[1]);
    tr = emitir(IRTN(IR_FPMATH), tr, fpm);
    trb = emitir(IRTN(IR_FPMATH), trb, fpm);
    trb = emitir(IRTN(IR_DIV), lj_ir_knum_one(J), trb);
    tr = emitir(IRTN(IR_MUL), tr, trb);
  } else {
    tr = emitir(IRTN(IR_FPMATH), tr, IRFPM_LOG);
  }
  J->base[0] = tr;
  UNUSED(rd);
}

/* Record math.atan2. */
static void LJ_FASTCALL recff_math_atan2(jit_State *J, RecordFFData *rd)
{
  TRef tr = lj_ir_tonum(J, J->base[0]);
  TRef tr2 = lj_ir_tonum(J, J->base[1]);
  J->base[0] = lj_ir_call(J, IRCALL_atan2, tr, tr2);
  UNUSED(rd);
}

/* Record math.ldexp. */
static void LJ_FASTCALL recff_math_ldexp(jit_State *J, RecordFFData *rd)
{
  TRef tr = lj_ir_tonum(J, J->base[0]);
#if LJ_TARGET_X86ORX64
  TRef tr2 = lj_ir_tonum(J, J->base[1]);
#else
  TRef tr2 = lj_opt_narrow_toint(J, J->base[1]);
#endif
  J->base[0] = emitir(IRTN(IR_LDEXP), tr, tr2);
  UNUSED(rd);
}

static void LJ_FASTCALL recff_math_call(jit_State *J, RecordFFData *rd)
{
  TRef tr = lj_ir_tonum(J, J->base[0]);
  J->base[0] = emitir(IRTN(IR_CALLN), tr, rd->data);
}

static void LJ_FASTCALL recff_math_pow(jit_State *J, RecordFFData *rd)
{
  J->base[0] = lj_opt_narrow_arith(J, J->base[0], J->base[1],
				   &rd->argv[0], &rd->argv[1], IR_POW);
  UNUSED(rd);
}

static void LJ_FASTCALL recff_math_minmax(jit_State *J, RecordFFData *rd)
{
  TRef tr = lj_ir_tonumber(J, J->base[0]);
  uint32_t op = rd->data;
  BCReg i;
  for (i = 1; J->base[i] != 0; i++) {
    TRef tr2 = lj_ir_tonumber(J, J->base[i]);
    IRType t = IRT_INT;
    if (!(tref_isinteger(tr) && tref_isinteger(tr2))) {
      if (tref_isinteger(tr)) tr = emitir(IRTN(IR_CONV), tr, IRCONV_NUM_INT);
      if (tref_isinteger(tr2)) tr2 = emitir(IRTN(IR_CONV), tr2, IRCONV_NUM_INT);
      t = IRT_NUM;
    }
    tr = emitir(IRT(op, t), tr, tr2);
  }
  J->base[0] = tr;
}

static void LJ_FASTCALL recff_math_random(jit_State *J, RecordFFData *rd)
{
  GCudata *ud = udataV(&J->fn->c.upvalue[0]);
  TRef tr, one;
  lj_ir_kgc(J, obj2gco(ud), IRT_UDATA);  /* Prevent collection. */
#ifdef STARVEJIT
  one = lj_ir_knum_one(J);
  if (J->base[0]) {
    TRef tr1 = lj_ir_tonum(J, J->base[0]);
    if (J->base[1]) {
      TRef tr2 = lj_ir_tonum(J, J->base[1]);
      TRef trspan;
      if (J->base[2]) lj_trace_err(J, LJ_TRERR_NYIFFU);
      if (!tvisnumber(&rd->argv[0]) || !tvisnumber(&rd->argv[1]))
        lj_trace_err(J, LJ_TRERR_NYIFFU);
      {
        lua_Number nl = numberVnum(&rd->argv[0]);
        lua_Number nu = numberVnum(&rd->argv[1]);
        int64_t il, iu;
        if (!(nl > -2147483649.0 && nl < 2147483648.0 &&
              nu > -2147483649.0 && nu < 2147483648.0))
          lj_trace_err(J, LJ_TRERR_NYIFFU);
        il = (int64_t)nl;
        iu = (int64_t)nu;
        if (il < -2147483648LL || il > 2147483647LL ||
            iu < -2147483648LL || iu > 2147483647LL ||
            il > iu || (iu - il + 1LL) > 2147483647LL)
          lj_trace_err(J, LJ_TRERR_NYIFFU);
      }
      tr1 = sj_record_num_i32(J, tr1);
      tr2 = sj_record_num_i32(J, tr2);
      emitir(IRTGI(IR_LE), tr1, tr2);
      trspan = emitir(IRTGI(IR_SUBOV), tr2, tr1);
      trspan = emitir(IRTGI(IR_ADDOV), trspan, lj_ir_kint(J, 1));
      tr1 = emitir(IRTN(IR_CONV), tr1, IRCONV_NUM_INT);
      trspan = emitir(IRTN(IR_CONV), trspan, IRCONV_NUM_INT);
      tr = lj_ir_call(J, IRCALL_lj_prng_u64d, lj_ir_kptr(J, uddata(ud)));
      tr = emitir(IRTN(IR_MUL), tr, trspan);
      tr = emitir(IRTN(IR_FPMATH), tr, IRFPM_FLOOR);
      tr = emitir(IRTN(IR_ADD), tr, tr1);
    } else {
      if (!tvisnumber(&rd->argv[0]))
        lj_trace_err(J, LJ_TRERR_NYIFFU);
      {
        lua_Number nu = numberVnum(&rd->argv[0]);
        int64_t iu;
        if (!(nu > -2147483649.0 && nu < 2147483648.0))
          lj_trace_err(J, LJ_TRERR_NYIFFU);
        iu = (int64_t)nu;
        if (iu < 1 || iu > 2147483647LL)
          lj_trace_err(J, LJ_TRERR_NYIFFU);
      }
      tr1 = sj_record_num_i32(J, tr1);
      emitir(IRTGI(IR_GE), tr1, lj_ir_kint(J, 1));
      tr1 = emitir(IRTN(IR_CONV), tr1, IRCONV_NUM_INT);
      tr = lj_ir_call(J, IRCALL_lj_prng_u64d, lj_ir_kptr(J, uddata(ud)));
      tr = emitir(IRTN(IR_MUL), tr, tr1);
      tr = emitir(IRTN(IR_FPMATH), tr, IRFPM_FLOOR);
      tr = emitir(IRTN(IR_ADD), tr, one);
    }
  } else {
    tr = lj_ir_call(J, IRCALL_lj_prng_u64d, lj_ir_kptr(J, uddata(ud)));
  }
  J->base[0] = tr;
  UNUSED(rd);
#else
  tr = lj_ir_call(J, IRCALL_lj_prng_u64d, lj_ir_kptr(J, uddata(ud)));
  one = lj_ir_knum_one(J);
  tr = emitir(IRTN(IR_SUB), tr, one);
  if (J->base[0]) {
    TRef tr1 = lj_ir_tonum(J, J->base[0]);
    if (J->base[1]) {  /* d = floor(d*(r2-r1+1.0)) + r1 */
      TRef tr2 = lj_ir_tonum(J, J->base[1]);
      tr2 = emitir(IRTN(IR_SUB), tr2, tr1);
      tr2 = emitir(IRTN(IR_ADD), tr2, one);
      tr = emitir(IRTN(IR_MUL), tr, tr2);
      tr = emitir(IRTN(IR_FPMATH), tr, IRFPM_FLOOR);
      tr = emitir(IRTN(IR_ADD), tr, tr1);
    } else {  /* d = floor(d*r1) + 1.0 */
      tr = emitir(IRTN(IR_MUL), tr, tr1);
      tr = emitir(IRTN(IR_FPMATH), tr, IRFPM_FLOOR);
      tr = emitir(IRTN(IR_ADD), tr, one);
    }
  }
  J->base[0] = tr;
  UNUSED(rd);
#endif
}

/* -- Bit library fast functions ------------------------------------------ */

/* Record bit.tobit. */
static void LJ_FASTCALL recff_bit_tobit(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
#if LJ_HASFFI
  if (tref_iscdata(tr)) { recff_bit64_tobit(J, rd); return; }
#endif
  J->base[0] = lj_opt_narrow_tobit(J, tr);
  UNUSED(rd);
}

/* Record unary bit.bnot, bit.bswap. */
static void LJ_FASTCALL recff_bit_unary(jit_State *J, RecordFFData *rd)
{
#if LJ_HASFFI
  if (recff_bit64_unary(J, rd))
    return;
#endif
  J->base[0] = emitir(IRTI(rd->data), lj_opt_narrow_tobit(J, J->base[0]), 0);
}

/* Record N-ary bit.band, bit.bor, bit.bxor. */
static void LJ_FASTCALL recff_bit_nary(jit_State *J, RecordFFData *rd)
{
#if LJ_HASFFI
  if (recff_bit64_nary(J, rd))
    return;
#endif
  {
    TRef tr = lj_opt_narrow_tobit(J, J->base[0]);
    uint32_t ot = IRTI(rd->data);
    BCReg i;
    for (i = 1; J->base[i] != 0; i++)
      tr = emitir(ot, tr, lj_opt_narrow_tobit(J, J->base[i]));
    J->base[0] = tr;
  }
}

/* Record bit shifts. */
static void LJ_FASTCALL recff_bit_shift(jit_State *J, RecordFFData *rd)
{
#if LJ_HASFFI
  if (recff_bit64_shift(J, &J->base[0], &J->base[1], &rd->argv[0], &rd->argv[1], rd->data))
    return;
#endif
  {
    TRef tr = lj_opt_narrow_tobit(J, J->base[0]);
    TRef tsh = lj_opt_narrow_tobit(J, J->base[1]);
    IROp op = (IROp)rd->data;
    if (!(op < IR_BROL ? LJ_TARGET_MASKSHIFT : LJ_TARGET_MASKROT) &&
	!tref_isk(tsh))
      tsh = emitir(IRTI(IR_BAND), tsh, lj_ir_kint(J, 31));
#ifdef LJ_TARGET_UNIFYROT
    if (op == (LJ_TARGET_UNIFYROT == 1 ? IR_BROR : IR_BROL)) {
      op = LJ_TARGET_UNIFYROT == 1 ? IR_BROL : IR_BROR;
      tsh = emitir(IRTI(IR_NEG), tsh, tsh);
    }
#endif
    J->base[0] = emitir(IRTI(op), tr, tsh);
  }
}

static void LJ_FASTCALL recff_bit_tohex(jit_State *J, RecordFFData *rd)
{
#if LJ_HASFFI
  TRef hdr = recff_bufhdr(J);
  TRef tr = recff_bit64_tohex(J, rd, hdr);
  J->base[0] = emitir(IRTG(IR_BUFSTR, IRT_STR), tr, hdr);
#else
  recff_nyiu(J, rd);  /* Don't bother working around this NYI. */
#endif
}

/* -- String library fast functions --------------------------------------- */

/* Specialize to relative starting position for string. */
static TRef recff_string_start(jit_State *J, GCstr *s, int32_t *st, TRef tr,
			       TRef trlen, TRef tr0)
{
  int32_t start = *st;
  if (start < 0) {
    emitir(IRTGI(IR_LT), tr, tr0);
    tr = emitir(IRTI(IR_ADD), trlen, tr);
    start = start + (int32_t)s->len;
    emitir(start < 0 ? IRTGI(IR_LT) : IRTGI(IR_GE), tr, tr0);
    if (start < 0) {
      tr = tr0;
      start = 0;
    }
  } else if (start == 0) {
    emitir(IRTGI(IR_EQ), tr, tr0);
    tr = tr0;
  } else {
    tr = emitir(IRTGI(IR_ADDOV), tr, lj_ir_kint(J, -1));
    emitir(IRTGI(IR_GE), tr, tr0);
    start--;
  }
  *st = start;
  return tr;
}

/* Handle string.byte (rd->data = 0) and string.sub (rd->data = 1). */
static void LJ_FASTCALL recff_string_range(jit_State *J, RecordFFData *rd)
{
  TRef trstr = lj_ir_tostr(J, J->base[0]);
  TRef trlen = emitir(IRTI(IR_FLOAD), trstr, IRFL_STR_LEN);
  TRef tr0 = lj_ir_kint(J, 0);
  TRef trstart, trend;
  GCstr *str = argv2str(J, &rd->argv[0]);
  int32_t start, end;
  if (rd->data) {  /* string.sub(str, start [,end]) */
    start = argv2int(J, &rd->argv[1]);
    trstart = lj_opt_narrow_toint(J, J->base[1]);
    trend = J->base[2];
    if (tref_isnil(trend)) {
      trend = lj_ir_kint(J, -1);
      end = -1;
    } else {
      trend = lj_opt_narrow_toint(J, trend);
      end = argv2int(J, &rd->argv[2]);
    }
  } else {  /* string.byte(str, [,start [,end]]) */
    if (tref_isnil(J->base[1])) {
      start = 1;
      trstart = lj_ir_kint(J, 1);
    } else {
      start = argv2int(J, &rd->argv[1]);
      trstart = lj_opt_narrow_toint(J, J->base[1]);
    }
    if (J->base[1] && !tref_isnil(J->base[2])) {
      trend = lj_opt_narrow_toint(J, J->base[2]);
      end = argv2int(J, &rd->argv[2]);
    } else {
      trend = trstart;
      end = start;
    }
  }
  if (end < 0) {
    emitir(IRTGI(IR_LT), trend, tr0);
    trend = emitir(IRTI(IR_ADD), emitir(IRTI(IR_ADD), trlen, trend),
		   lj_ir_kint(J, 1));
    end = end+(int32_t)str->len+1;
  } else if ((MSize)end <= str->len) {
    if (trstart == trend && start != 0) {  /* Common 1-char case. */
      TRef trptr, tr = emitir(IRTI(IR_ADD), trstart, lj_ir_kint(J, -1));
      emitir(IRTGI(IR_ULT), tr, trlen);
      trptr = emitir(IRT(IR_STRREF, IRT_PGC), trstr, tr);
      if (rd->data) {  /* Return string.sub result. */
	J->base[0] = emitir(IRT(IR_SNEW, IRT_STR), trptr, lj_ir_kint(J, 1));
      } else {  /* Return string.byte result. */
	J->base[0] = emitir(IRT(IR_XLOAD, IRT_U8), trptr, IRXLOAD_READONLY);
      }
      return;
    }
    emitir(IRTGI(IR_ULE), trend, trlen);
  } else {
    emitir(IRTGI(IR_GT), trend, trlen);
    end = (int32_t)str->len;
    trend = trlen;
  }
  trstart = recff_string_start(J, str, &start, trstart, trlen, tr0);
  if (rd->data) {  /* Return string.sub result. */
    if (start <= end) {
      /* Also handle empty range here, to avoid extra traces. */
      TRef trptr, trslen = emitir(IRTGI(IR_SUBOV), trend, trstart);
      emitir(IRTGI(IR_GE), trslen, tr0);
      trptr = emitir(IRT(IR_STRREF, IRT_PGC), trstr, trstart);
      J->base[0] = emitir(IRT(IR_SNEW, IRT_STR), trptr, trslen);
    } else {  /* Range underflow: return empty string. */
      emitir(IRTGI(IR_LT), trend, trstart);
      J->base[0] = lj_ir_kstr(J, &J2G(J)->strempty);
    }
  } else {  /* Return string.byte result(s). */
    if (start < end) {
      ptrdiff_t i, len = end - start;
      TRef trslen = emitir(IRTGI(IR_SUBOV), trend, trstart);
      emitir(IRTGI(IR_EQ), trslen, lj_ir_kint(J, (int32_t)len));
      if (J->baseslot + len > LJ_MAX_JSLOTS)
	lj_trace_err_info(J, LJ_TRERR_STACKOV);
      rd->nres = len;
      for (i = 0; i < len; i++) {
	TRef tmp = emitir(IRTI(IR_ADD), trstart, lj_ir_kint(J, (int32_t)i));
	tmp = emitir(IRT(IR_STRREF, IRT_PGC), trstr, tmp);
	J->base[i] = emitir(IRT(IR_XLOAD, IRT_U8), tmp, IRXLOAD_READONLY);
      }
    } else {  /* Empty range or range underflow: return no results. */
      emitir(IRTGI(IR_LE), trend, trstart);
      rd->nres = 0;
    }
  }
}

static void LJ_FASTCALL recff_string_char(jit_State *J, RecordFFData *rd)
{
  TRef k255 = lj_ir_kint(J, 255);
  BCReg i;
  for (i = 0; J->base[i] != 0; i++) {  /* Convert char values to strings. */
    TRef tr = lj_opt_narrow_toint(J, J->base[i]);
    emitir(IRTGI(IR_ULE), tr, k255);
    J->base[i] = emitir(IRT(IR_TOSTR, IRT_STR), tr, IRTOSTR_CHAR);
  }
  if (i > 1) {  /* Concatenate the strings, if there's more than one. */
    TRef hdr = recff_bufhdr(J), tr = hdr;
    for (i = 0; J->base[i] != 0; i++)
      tr = emitir(IRTG(IR_BUFPUT, IRT_PGC), tr, J->base[i]);
    J->base[0] = emitir(IRTG(IR_BUFSTR, IRT_STR), tr, hdr);
  } else if (i == 0) {
    J->base[0] = lj_ir_kstr(J, &J2G(J)->strempty);
  }
  UNUSED(rd);
}

static void LJ_FASTCALL recff_string_rep(jit_State *J, RecordFFData *rd)
{
  TRef str = lj_ir_tostr(J, J->base[0]);
  TRef rep = lj_opt_narrow_toint(J, J->base[1]);
  TRef hdr, tr, str2 = 0;
  if (!tref_isnil(J->base[2])) {
    TRef sep = lj_ir_tostr(J, J->base[2]);
    int32_t vrep = argv2int(J, &rd->argv[1]);
    emitir(IRTGI(vrep > 1 ? IR_GT : IR_LE), rep, lj_ir_kint(J, 1));
    if (vrep > 1) {
      TRef hdr2 = recff_bufhdr(J);
      TRef tr2 = emitir(IRTG(IR_BUFPUT, IRT_PGC), hdr2, sep);
      tr2 = emitir(IRTG(IR_BUFPUT, IRT_PGC), tr2, str);
      str2 = emitir(IRTG(IR_BUFSTR, IRT_STR), tr2, hdr2);
    }
  }
  tr = hdr = recff_bufhdr(J);
  if (str2) {
    tr = emitir(IRTG(IR_BUFPUT, IRT_PGC), tr, str);
    str = str2;
    rep = emitir(IRTI(IR_ADD), rep, lj_ir_kint(J, -1));
  }
  tr = lj_ir_call(J, IRCALL_lj_buf_putstr_rep, tr, str, rep);
  J->base[0] = emitir(IRTG(IR_BUFSTR, IRT_STR), tr, hdr);
}

static void LJ_FASTCALL recff_string_op(jit_State *J, RecordFFData *rd)
{
  TRef str = lj_ir_tostr(J, J->base[0]);
#ifdef STARVEJIT
  if (rd->data == IRCALL_lj_buf_putstr_lower ||
      rd->data == IRCALL_lj_buf_putstr_upper) {
    if (tref_isk(str)) {
      GCstr *ks = ir_kstr(IR(tref_ref(str)));
      GCstr *res = (rd->data == IRCALL_lj_buf_putstr_lower)
                     ? lj_str_lower_fast(J->L, ks)
                     : lj_str_upper_fast(J->L, ks);
      J->base[0] = lj_ir_kstr(J, res);
      return;
    }
    J->base[0] = lj_ir_call(J,
      (rd->data == IRCALL_lj_buf_putstr_lower)
        ? IRCALL_lj_str_lower_fast : IRCALL_lj_str_upper_fast,
      str);
    return;
  }
#endif
  {
    TRef hdr = recff_bufhdr(J);
    TRef tr = lj_ir_call(J, rd->data, hdr, str);
    J->base[0] = emitir(IRTG(IR_BUFSTR, IRT_STR), tr, hdr);
  }
}

static void LJ_FASTCALL recff_string_find(jit_State *J, RecordFFData *rd)
{
  TRef trstr = lj_ir_tostr(J, J->base[0]);
  TRef trpat = lj_ir_tostr(J, J->base[1]);
  TRef trlen = emitir(IRTI(IR_FLOAD), trstr, IRFL_STR_LEN);
  TRef tr0 = lj_ir_kint(J, 0);
  TRef trstart;
  GCstr *str = argv2str(J, &rd->argv[0]);
  GCstr *pat = argv2str(J, &rd->argv[1]);
  int32_t start;
  J->needsnap = 1;
  if (tref_isnil(J->base[2])) {
    trstart = lj_ir_kint(J, 1);
    start = 1;
  } else {
    trstart = lj_opt_narrow_toint(J, J->base[2]);
    start = argv2int(J, &rd->argv[2]);
  }
  trstart = recff_string_start(J, str, &start, trstart, trlen, tr0);
  if ((MSize)start <= str->len) {
    emitir(IRTGI(IR_ULE), trstart, trlen);
  } else {
    emitir(IRTGI(IR_UGT), trstart, trlen);
#if LJ_52
    J->base[0] = TREF_NIL;
    return;
#else
    trstart = trlen;
    start = str->len;
#endif
  }
  /* Fixed arg or no pattern matching chars? (Specialized to pattern string.) */
  if ((J->base[2] && tref_istruecond(J->base[3])) ||
      (emitir(IRTG(IR_EQ, IRT_STR), trpat, lj_ir_kstr(J, pat)),
       !lj_str_haspattern(pat))) {  /* Search for fixed string. */
    TRef trsptr = emitir(IRT(IR_STRREF, IRT_PGC), trstr, trstart);
    TRef trpptr = emitir(IRT(IR_STRREF, IRT_PGC), trpat, tr0);
    TRef trslen = emitir(IRTI(IR_SUB), trlen, trstart);
    TRef trplen = emitir(IRTI(IR_FLOAD), trpat, IRFL_STR_LEN);
    TRef tr = lj_ir_call(J, IRCALL_lj_str_find, trsptr, trpptr, trslen, trplen);
    TRef trp0 = lj_ir_kkptr(J, NULL);
    if (lj_str_find(strdata(str)+(MSize)start, strdata(pat),
		    str->len-(MSize)start, pat->len)) {
      TRef pos;
      emitir(IRTG(IR_NE, IRT_PGC), tr, trp0);
      /* Recompute offset. trsptr may not point into trstr after folding. */
      pos = emitir(IRTI(IR_ADD), emitir(IRTI(IR_SUB), tr, trsptr), trstart);
      J->base[0] = emitir(IRTI(IR_ADD), pos, lj_ir_kint(J, 1));
      J->base[1] = emitir(IRTI(IR_ADD), pos, trplen);
      rd->nres = 2;
    } else {
      emitir(IRTG(IR_EQ, IRT_PGC), tr, trp0);
      J->base[0] = TREF_NIL;
    }
  } else {  /* Search for pattern. */
#ifdef STARVEJIT
    /* Fast-path zero-capture end-anchored negated single-char patterns:
    **   "[^X]*$"  and  "[^X]+$"  (e.g. "[^/]*$" in SpawnPrefab)
    ** where X is any literal non-NUL, non-'%', non-']' byte.
    */
    if (pat->len == 6) {
      const char *pd = strdata(pat);
      if (pd[0] == '[' && pd[1] == '^' && pd[3] == ']' &&
          (pd[4] == '*' || pd[4] == '+') && pd[5] == '$' &&
          pd[2] != '\0' && pd[2] != '%' && pd[2] != ']') {
        int32_t ch = (int32_t)(uint8_t)pd[2];
        TRef trsptr = emitir(IRT(IR_STRREF, IRT_PGC), trstr, trstart);
        TRef trslen = emitir(IRTI(IR_SUB), trlen, trstart);
        TRef trofs = lj_ir_call(J, IRCALL_lj_str_find_notchar_end,
                                trsptr, trslen, lj_ir_kint(J, ch));
        if (pd[4] == '*') {
          TRef pos = emitir(IRTI(IR_ADD), trstart, trofs);
          J->base[0] = emitir(IRTI(IR_ADD), pos, lj_ir_kint(J, 1));
          J->base[1] = trlen;
          rd->nres = 2;
        } else {
          int32_t ofs = lj_str_find_notchar_end(strdata(str)+(MSize)start,
                                                str->len-(MSize)start, ch);
          if ((MSize)ofs < str->len - (MSize)start) {
            TRef pos = emitir(IRTI(IR_ADD), trstart, trofs);
            emitir(IRTGI(IR_ULT), trofs, trslen);
            J->base[0] = emitir(IRTI(IR_ADD), pos, lj_ir_kint(J, 1));
            J->base[1] = trlen;
            rd->nres = 2;
          } else {
            emitir(IRTGI(IR_UGE), trofs, trslen);
            J->base[0] = TREF_NIL;
          }
        }
        return;
      }
    }
#endif
    recff_nyiu(J, rd);
    return;
  }
}

static void recff_format(jit_State *J, RecordFFData *rd, TRef hdr, int sbufx)
{
  ptrdiff_t arg = sbufx;
  TRef tr = hdr, trfmt = lj_ir_tostr(J, J->base[arg]);
  GCstr *fmt = argv2str(J, &rd->argv[arg]);
  FormatState fs;
  SFormat sf;
  int nfmt = 0;
  /* Specialize to the format string. */
  emitir(IRTG(IR_EQ, IRT_STR), trfmt, lj_ir_kstr(J, fmt));
  lj_strfmt_init(&fs, strdata(fmt), fmt->len);
  while ((sf = lj_strfmt_parse(&fs)) != STRFMT_EOF) {  /* Parse format. */
    TRef tra = sf == STRFMT_LIT ? 0 : J->base[++arg];
    TRef trsf = lj_ir_kint(J, (int32_t)sf);
    IRCallID id;
    switch (STRFMT_TYPE(sf)) {
    case STRFMT_LIT:
      tr = emitir(IRTG(IR_BUFPUT, IRT_PGC), tr,
		  lj_ir_kstr(J, lj_str_new(J->L, fs.str, fs.len)));
      break;
    case STRFMT_INT:
      id = IRCALL_lj_strfmt_putfnum_int;
    handle_int:
      if (!tref_isinteger(tra)) {
#if LJ_HASFFI
	if (tref_iscdata(tra)) {
	  tra = lj_crecord_loadiu64(J, tra, &rd->argv[arg]);
	  tr = lj_ir_call(J, IRCALL_lj_strfmt_putfxint, tr, trsf, tra);
	  break;
	}
#endif
	goto handle_num;
      }
      if (sf == STRFMT_INT) { /* Shortcut for plain %d. */
	tr = emitir(IRTG(IR_BUFPUT, IRT_PGC), tr,
		    emitir(IRT(IR_TOSTR, IRT_STR), tra, IRTOSTR_INT));
      } else {
#if LJ_HASFFI
	tra = emitir(IRT(IR_CONV, IRT_U64), tra,
		     (IRT_INT|(IRT_U64<<5)|IRCONV_SEXT));
	tr = lj_ir_call(J, IRCALL_lj_strfmt_putfxint, tr, trsf, tra);
	lj_needsplit(J);
#else
	recff_nyiu(J, rd);  /* Don't bother working around this NYI. */
	return;
#endif
      }
      break;
    case STRFMT_UINT:
      id = IRCALL_lj_strfmt_putfnum_uint;
      goto handle_int;
    case STRFMT_NUM:
      id = IRCALL_lj_strfmt_putfnum;
    handle_num:
      tra = lj_ir_tonum(J, tra);
      tr = lj_ir_call(J, id, tr, trsf, tra);
      if (LJ_SOFTFP32) lj_needsplit(J);
      break;
    case STRFMT_STR:
      if (!tref_isstr(tra)) {
	recff_nyiu(J, rd);  /* NYI: __tostring and non-string types for %s. */
	/* NYI: also buffers. */
	return;
      }
      if (sf == STRFMT_STR)  /* Shortcut for plain %s. */
	tr = emitir(IRTG(IR_BUFPUT, IRT_PGC), tr, tra);
      else if ((sf & STRFMT_T_QUOTED))
	tr = lj_ir_call(J, IRCALL_lj_strfmt_putquoted, tr, tra);
      else
	tr = lj_ir_call(J, IRCALL_lj_strfmt_putfstr, tr, trsf, tra);
      break;
    case STRFMT_CHAR:
      tra = lj_opt_narrow_toint(J, tra);
      if (sf == STRFMT_CHAR)  /* Shortcut for plain %c. */
	tr = emitir(IRTG(IR_BUFPUT, IRT_PGC), tr,
		    emitir(IRT(IR_TOSTR, IRT_STR), tra, IRTOSTR_CHAR));
      else
	tr = lj_ir_call(J, IRCALL_lj_strfmt_putfchar, tr, trsf, tra);
      break;
    case STRFMT_PTR:  /* NYI */
    case STRFMT_ERR:
    default:
      recff_nyiu(J, rd);
      return;
    }
    if (++nfmt > 100) lj_trace_err(J, LJ_TRERR_TRACEOV);
  }
  if (sbufx) {
    emitir(IRT(IR_USE, IRT_NIL), tr, 0);
  } else {
    J->base[0] = emitir(IRTG(IR_BUFSTR, IRT_STR), tr, hdr);
  }
}

static void LJ_FASTCALL recff_string_format(jit_State *J, RecordFFData *rd)
{
  recff_format(J, rd, recff_bufhdr(J), 0);
}

/* -- Buffer library fast functions --------------------------------------- */

#if LJ_HASBUFFER

static LJ_AINLINE TRef recff_sbufx_get_L(jit_State *J, TRef ud)
{
  return emitir(IRT(IR_FLOAD, IRT_PGC), ud, IRFL_SBUF_L);
}

static LJ_AINLINE void recff_sbufx_set_L(jit_State *J, TRef ud, TRef val)
{
  TRef fref = emitir(IRT(IR_FREF, IRT_PGC), ud, IRFL_SBUF_L);
  emitir(IRT(IR_FSTORE, IRT_PGC), fref, val);
}

static LJ_AINLINE TRef recff_sbufx_get_ptr(jit_State *J, TRef ud, IRFieldID fl)
{
  return emitir(IRT(IR_FLOAD, IRT_PTR), ud, fl);
}

static LJ_AINLINE void recff_sbufx_set_ptr(jit_State *J, TRef ud, IRFieldID fl, TRef val)
{
  TRef fref = emitir(IRT(IR_FREF, IRT_PTR), ud, fl);
  emitir(IRT(IR_FSTORE, IRT_PTR), fref, val);
}

static LJ_AINLINE TRef recff_sbufx_len(jit_State *J, TRef trr, TRef trw)
{
  TRef len = emitir(IRT(IR_SUB, IRT_INTP), trw, trr);
  if (LJ_64)
    len = emitir(IRTI(IR_CONV), len, (IRT_INT<<5)|IRT_INTP|IRCONV_NONE);
  return len;
}

/* Emit typecheck for string buffer. */
static TRef recff_sbufx_check(jit_State *J, RecordFFData *rd, ptrdiff_t arg)
{
  TRef trtype, ud = J->base[arg];
  if (!tvisbuf(&rd->argv[arg])) lj_trace_err(J, LJ_TRERR_BADTYPE);
  trtype = emitir(IRT(IR_FLOAD, IRT_U8), ud, IRFL_UDATA_UDTYPE);
  emitir(IRTGI(IR_EQ), trtype, lj_ir_kint(J, UDTYPE_BUFFER));
  J->needsnap = 1;
  return ud;
}

/* Emit BUFHDR for write to extended string buffer. */
static TRef recff_sbufx_write(jit_State *J, TRef ud)
{
  TRef trbuf = emitir(IRT(IR_ADD, IRT_PGC), ud, lj_ir_kintpgc(J, sizeof(GCudata)));
  return emitir(IRT(IR_BUFHDR, IRT_PGC), trbuf, IRBUFHDR_WRITE);
}

/* Check for integer in range for the buffer API. */
static TRef recff_sbufx_checkint(jit_State *J, RecordFFData *rd, ptrdiff_t arg)
{
  TRef tr = J->base[arg];
  TRef trlim = lj_ir_kint(J, LJ_MAX_BUF);
  if (tref_isinteger(tr)) {
    emitir(IRTGI(IR_ULE), tr, trlim);
  } else if (tref_isnum(tr)) {
    tr = emitir(IRTI(IR_CONV), tr, IRCONV_INT_NUM|IRCONV_ANY);
    emitir(IRTGI(IR_ULE), tr, trlim);
#if LJ_HASFFI
  } else if (tref_iscdata(tr)) {
    tr = lj_crecord_loadiu64(J, tr, &rd->argv[arg]);
    emitir(IRTG(IR_ULE, IRT_U64), tr, lj_ir_kint64(J, LJ_MAX_BUF));
    tr = emitir(IRTI(IR_CONV), tr, (IRT_INT<<5)|IRT_I64|IRCONV_NONE);
#else
    UNUSED(rd);
#endif
  } else {
    lj_trace_err(J, LJ_TRERR_BADTYPE);
  }
  return tr;
}

static void LJ_FASTCALL recff_buffer_method_reset(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  SBufExt *sbx = bufV(&rd->argv[0]);
  int iscow = (int)sbufiscow(sbx);
  TRef trl = recff_sbufx_get_L(J, ud);
  TRef trcow = emitir(IRT(IR_BAND, IRT_IGC), trl, lj_ir_kintpgc(J, SBUF_FLAG_COW));
  TRef zeropgc = lj_ir_kintpgc(J, 0);
  emitir(IRTG(iscow ? IR_NE : IR_EQ, IRT_IGC), trcow, zeropgc);
  if (iscow) {
    TRef zerop = lj_ir_kintp(J, 0);
    trl = emitir(IRT(IR_BXOR, IRT_IGC), trl, lj_ir_kintpgc(J, SBUF_FLAG_COW));
    recff_sbufx_set_ptr(J, ud, IRFL_SBUF_W, zerop);
    recff_sbufx_set_ptr(J, ud, IRFL_SBUF_E, zerop);
    recff_sbufx_set_ptr(J, ud, IRFL_SBUF_B, zerop);
    recff_sbufx_set_L(J, ud, trl);
    emitir(IRT(IR_FSTORE, IRT_PGC),
	   emitir(IRT(IR_FREF, IRT_PGC), ud, IRFL_SBUF_REF), zeropgc);
    recff_sbufx_set_ptr(J, ud, IRFL_SBUF_R, zerop);
  } else {
    TRef trb = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_B);
    recff_sbufx_set_ptr(J, ud, IRFL_SBUF_W, trb);
    recff_sbufx_set_ptr(J, ud, IRFL_SBUF_R, trb);
  }
}

static void LJ_FASTCALL recff_buffer_method_skip(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trr = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_R);
  TRef trw = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_W);
  TRef len = recff_sbufx_len(J, trr, trw);
  TRef trn = recff_sbufx_checkint(J, rd, 1);
  len = emitir(IRTI(IR_MIN), len, trn);
  trr = emitir(IRT(IR_ADD, IRT_PTR), trr, len);
  recff_sbufx_set_ptr(J, ud, IRFL_SBUF_R, trr);
}

static void LJ_FASTCALL recff_buffer_method_set(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trbuf = recff_sbufx_write(J, ud);
  TRef tr = J->base[1];
  if (tref_isstr(tr)) {
    TRef trp = emitir(IRT(IR_STRREF, IRT_PGC), tr, lj_ir_kint(J, 0));
    TRef len = emitir(IRTI(IR_FLOAD), tr, IRFL_STR_LEN);
    IRIns *irp = IR(tref_ref(trp));
    /* trp must point into the anchored obj, even after folding. */
    if (irp->o == IR_STRREF)
      tr = irp->op1;
    else if (!tref_isk(tr))
      trp = emitir(IRT(IR_ADD, IRT_PGC), tr, lj_ir_kintpgc(J, sizeof(GCstr)));
    lj_ir_call(J, IRCALL_lj_bufx_set, trbuf, trp, len, tr);
#if LJ_HASFFI
  } else if (tref_iscdata(tr)) {
    TRef trp = lj_crecord_topcvoid(J, tr, &rd->argv[1]);
    TRef len = recff_sbufx_checkint(J, rd, 2);
    lj_ir_call(J, IRCALL_lj_bufx_set, trbuf, trp, len, tr);
#endif
  }  /* else: Interpreter will throw. */
}

static void LJ_FASTCALL recff_buffer_method_put(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trbuf = recff_sbufx_write(J, ud);
  TRef tr;
  ptrdiff_t arg;
  if (!J->base[1]) return;
  for (arg = 1; (tr = J->base[arg]); arg++) {
    if (tref_isudata(tr)) {
      TRef ud2 = recff_sbufx_check(J, rd, arg);
      emitir(IRTG(IR_NE, IRT_PGC), ud, ud2);
    }
  }
  for (arg = 1; (tr = J->base[arg]); arg++) {
    if (tref_isstr(tr)) {
      trbuf = emitir(IRTG(IR_BUFPUT, IRT_PGC), trbuf, tr);
    } else if (tref_isnumber(tr)) {
      trbuf = emitir(IRTG(IR_BUFPUT, IRT_PGC), trbuf,
		     emitir(IRT(IR_TOSTR, IRT_STR), tr,
			    tref_isnum(tr) ? IRTOSTR_NUM : IRTOSTR_INT));
    } else if (tref_isudata(tr)) {
      TRef trr = recff_sbufx_get_ptr(J, tr, IRFL_SBUF_R);
      TRef trw = recff_sbufx_get_ptr(J, tr, IRFL_SBUF_W);
      TRef len = recff_sbufx_len(J, trr, trw);
      trbuf = lj_ir_call(J, IRCALL_lj_buf_putmem, trbuf, trr, len);
    } else {
      recff_nyiu(J, rd);
      return;
    }
  }
  emitir(IRT(IR_USE, IRT_NIL), trbuf, 0);
}

static void LJ_FASTCALL recff_buffer_method_putf(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trbuf = recff_sbufx_write(J, ud);
  recff_format(J, rd, trbuf, 1);
}

static void LJ_FASTCALL recff_buffer_method_get(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trr = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_R);
  TRef trw = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_W);
  TRef tr;
  ptrdiff_t arg;
  if (!J->base[1]) { J->base[1] = TREF_NIL; J->base[2] = 0; }
  for (arg = 0; (tr = J->base[arg+1]); arg++) {
    if (!tref_isnil(tr)) {
      J->base[arg+1] = recff_sbufx_checkint(J, rd, arg+1);
    }
  }
  for (arg = 0; (tr = J->base[arg+1]); arg++) {
    TRef len = recff_sbufx_len(J, trr, trw);
    if (tref_isnil(tr)) {
      J->base[arg] = emitir(IRT(IR_XSNEW, IRT_STR), trr, len);
      trr = trw;
    } else {
      TRef tru;
      len = emitir(IRTI(IR_MIN), len, tr);
      tru = emitir(IRT(IR_ADD, IRT_PTR), trr, len);
      J->base[arg] = emitir(IRT(IR_XSNEW, IRT_STR), trr, len);
      trr = tru;  /* Doing the ADD before the SNEW generates better code. */
    }
    recff_sbufx_set_ptr(J, ud, IRFL_SBUF_R, trr);
  }
  rd->nres = arg;
}

static void LJ_FASTCALL recff_buffer_method___tostring(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trr = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_R);
  TRef trw = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_W);
  J->base[0] = emitir(IRT(IR_XSNEW, IRT_STR), trr, recff_sbufx_len(J, trr, trw));
}

static void LJ_FASTCALL recff_buffer_method___len(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trr = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_R);
  TRef trw = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_W);
  J->base[0] = recff_sbufx_len(J, trr, trw);
}

#if LJ_HASFFI
static void LJ_FASTCALL recff_buffer_method_putcdata(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trbuf = recff_sbufx_write(J, ud);
  TRef tr = lj_crecord_topcvoid(J, J->base[1], &rd->argv[1]);
  TRef len = recff_sbufx_checkint(J, rd, 2);
  trbuf = lj_ir_call(J, IRCALL_lj_buf_putmem, trbuf, tr, len);
  emitir(IRT(IR_USE, IRT_NIL), trbuf, 0);
}

static void LJ_FASTCALL recff_buffer_method_reserve(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trbuf = recff_sbufx_write(J, ud);
  TRef trsz = recff_sbufx_checkint(J, rd, 1);
  J->base[1] = lj_ir_call(J, IRCALL_lj_bufx_more, trbuf, trsz);
  J->base[0] = lj_crecord_topuint8(J, recff_sbufx_get_ptr(J, ud, IRFL_SBUF_W));
  rd->nres = 2;
}

static void LJ_FASTCALL recff_buffer_method_commit(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef len = recff_sbufx_checkint(J, rd, 1);
  TRef trw = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_W);
  TRef tre = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_E);
  TRef left = emitir(IRT(IR_SUB, IRT_INTP), tre, trw);
  if (LJ_64)
    left = emitir(IRTI(IR_CONV), left, (IRT_INT<<5)|IRT_INTP|IRCONV_NONE);
  emitir(IRTGI(IR_ULE), len, left);
  trw = emitir(IRT(IR_ADD, IRT_PTR), trw, len);
  recff_sbufx_set_ptr(J, ud, IRFL_SBUF_W, trw);
}

static void LJ_FASTCALL recff_buffer_method_ref(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trr = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_R);
  TRef trw = recff_sbufx_get_ptr(J, ud, IRFL_SBUF_W);
  J->base[0] = lj_crecord_topuint8(J, trr);
  J->base[1] = recff_sbufx_len(J, trr, trw);
  rd->nres = 2;
}
#endif

static void LJ_FASTCALL recff_buffer_method_encode(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trbuf = recff_sbufx_write(J, ud);
  TRef tmp = recff_tmpref(J, J->base[1], IRTMPREF_IN1);
  lj_ir_call(J, IRCALL_lj_serialize_put, trbuf, tmp);
  /* No IR_USE needed, since the call is a store. */
}

static void LJ_FASTCALL recff_buffer_method_decode(jit_State *J, RecordFFData *rd)
{
  TRef ud = recff_sbufx_check(J, rd, 0);
  TRef trbuf = recff_sbufx_write(J, ud);
  TRef tmp = recff_tmpref(J, TREF_NIL, IRTMPREF_OUT1);
  TRef trr = lj_ir_call(J, IRCALL_lj_serialize_get, trbuf, tmp);
  IRType t = (IRType)lj_serialize_peektype(bufV(&rd->argv[0]));
  /* No IR_USE needed, since the call is a store. */
  J->base[0] = lj_record_vload(J, tmp, 0, t);
  /* The sbx->r store must be after the VLOAD type check, in case it fails. */
  recff_sbufx_set_ptr(J, ud, IRFL_SBUF_R, trr);
}

static void LJ_FASTCALL recff_buffer_encode(jit_State *J, RecordFFData *rd)
{
  TRef tmp = recff_tmpref(J, J->base[0], IRTMPREF_IN1);
  J->base[0] = lj_ir_call(J, IRCALL_lj_serialize_encode, tmp);
  /* IR_USE needed for IR_CALLA, because the encoder may throw non-OOM. */
  emitir(IRT(IR_USE, IRT_NIL), J->base[0], 0);
  UNUSED(rd);
}

static void LJ_FASTCALL recff_buffer_decode(jit_State *J, RecordFFData *rd)
{
  if (tvisstr(&rd->argv[0])) {
    GCstr *str = strV(&rd->argv[0]);
    SBufExt sbx;
    IRType t;
    TRef tmp = recff_tmpref(J, TREF_NIL, IRTMPREF_OUT1);
    TRef tr = lj_ir_call(J, IRCALL_lj_serialize_decode, tmp, J->base[0]);
    /* IR_USE needed for IR_CALLA, because the decoder may throw non-OOM.
    ** That's why IRCALL_lj_serialize_decode needs a fake INT result.
    */
    emitir(IRT(IR_USE, IRT_NIL), tr, 0);
    memset(&sbx, 0, sizeof(SBufExt));
    lj_bufx_set_cow(J->L, &sbx, strdata(str), str->len);
    t = (IRType)lj_serialize_peektype(&sbx);
    J->base[0] = lj_record_vload(J, tmp, 0, t);
  }  /* else: Interpreter will throw. */
}

#endif

/* -- Table library fast functions ---------------------------------------- */

static void LJ_FASTCALL recff_table_insert(jit_State *J, RecordFFData *rd)
{
  RecordIndex ix;
  ix.tab = J->base[0];
  ix.val = J->base[1];
  rd->nres = 0;
  if (tref_istab(ix.tab) && ix.val) {
    if (!J->base[2]) {  /* Simple push: t[#t+1] = v */
      TRef trlen = emitir(IRTI(IR_ALEN), ix.tab, TREF_NIL);
      GCtab *t = tabV(&rd->argv[0]);
      ix.key = emitir(IRTI(IR_ADD), trlen, lj_ir_kint(J, 1));
      settabV(J->L, &ix.tabv, t);
      setintV(&ix.keyv, lj_tab_len(t) + 1);
      ix.idxchain = 0;
      lj_record_idx(J, &ix);  /* Set new value. */
    } else {  /* Complex case: insert in the middle. */
      recff_nyiu(J, rd);
      return;
    }
  }  /* else: Interpreter will throw. */
}

#ifdef STARVEJIT
static void LJ_FASTCALL recff_table_remove(jit_State *J, RecordFFData *rd)
{
  TRef trtab = J->base[0];
  GCtab *t;
  int32_t len, pos;
  TRef trlen, trpos;
  int has_pos;
  if (!tref_istab(trtab))
    return;  /* Interpreter will throw bad arg #1. */
  t = tabV(&rd->argv[0]);
  len = (int32_t)lj_tab_len(t);
  has_pos = (J->base[1] && !tref_isnil(J->base[1]));
  trlen = emitir(IRTI(IR_ALEN), trtab, TREF_NIL);
  if (has_pos) {
    pos = argv2int(J, &rd->argv[1]);
    trpos = lj_opt_narrow_toint(J, J->base[1]);
  } else {
    pos = len;
    trpos = trlen;
  }
  if (pos < 1 || pos > len) {
    if (!has_pos)
      emitir(IRTGI(IR_EQ), trlen, lj_ir_kint(J, 0));
    else if (pos < 1)
      emitir(IRTGI(IR_LT), trpos, lj_ir_kint(J, 1));
    else
      emitir(IRTGI(IR_GT), trpos, trlen);
    rd->nres = 0;
    return;
  }
  if ((uint32_t)len >= t->asize) {
    /* Rare hash-part element removal: fall back to native C implementation. */
    recff_nyiu(J, rd);
    return;
  }
  {
    TRef asize, array;
    int need_res = (results_wanted(J) != 0);
    if (!has_pos) {
      emitir(IRTGI(IR_GT), trlen, lj_ir_kint(J, 0));
    } else {
      emitir(IRTGI(IR_GE), trpos, lj_ir_kint(J, 1));
      if (pos == len)
        emitir(IRTGI(IR_EQ), trpos, trlen);
      else if (pos + 1 == len)
        emitir(IRTGI(IR_EQ), emitir(IRTI(IR_ADD), trpos, lj_ir_kint(J, 1)), trlen);
      else
        emitir(IRTGI(IR_LT), trpos, trlen);
    }
    asize = emitir(IRTI(IR_FLOAD), trtab, IRFL_TAB_ASIZE);
    emitir(IRTGI(IR_ABC), asize, trlen);
    if (pos == len) {
      /* O(1) pure-IR pop from end: zero loops, zero C calls! */
      TRef aref;
      array = emitir(IRT(IR_FLOAD, IRT_PGC), trtab, IRFL_TAB_ARRAY);
      aref = emitir(IRT(IR_AREF, IRT_PGC), array, trlen);
      if (need_res) {
        IRType vt = itype2irt(arrayslot(t, len));
        TRef val = emitir(IRTG(IR_ALOAD, vt), aref, 0);
        J->base[0] = irtype_ispri(vt) ? TREF_PRI(vt) : val;
        rd->nres = 1;
      } else {
        rd->nres = 0;
      }
      emitir(IRT(IR_ASTORE, IRT_NIL), aref, TREF_NIL);
      J->needsnap = 1;
    } else if (pos + 1 == len) {
      /* R31A-P4c: Inline 1-element shift (pos + 1 == len): 3 pure IR ops,
      ** zero IRCALL_lj_tab_remove_shift, zero IR_CALLS alias barrier! */
      TRef aref_pos, aref_len, v_end;
      IRType vt_end;
      array = emitir(IRT(IR_FLOAD, IRT_PGC), trtab, IRFL_TAB_ARRAY);
      aref_pos = emitir(IRT(IR_AREF, IRT_PGC), array, trpos);
      aref_len = emitir(IRT(IR_AREF, IRT_PGC), array, trlen);
      if (need_res) {
        IRType vt = itype2irt(arrayslot(t, pos));
        TRef val = emitir(IRTG(IR_ALOAD, vt), aref_pos, 0);
        J->base[0] = irtype_ispri(vt) ? TREF_PRI(vt) : val;
        rd->nres = 1;
      } else {
        rd->nres = 0;
      }
      vt_end = itype2irt(arrayslot(t, len));
      v_end = emitir(IRTG(IR_ALOAD, vt_end), aref_len, 0);
      if (irtype_ispri(vt_end)) v_end = TREF_PRI(vt_end);
      emitir(IRT(IR_ASTORE, vt_end), aref_pos, v_end);
      emitir(IRT(IR_ASTORE, IRT_NIL), aref_len, TREF_NIL);
      J->needsnap = 1;
    } else {
      /* Middle array removal: optional ALOAD before shift, then memmove C helper. */
      if (need_res) {
        TRef aref;
        IRType vt = itype2irt(arrayslot(t, pos));
        array = emitir(IRT(IR_FLOAD, IRT_PGC), trtab, IRFL_TAB_ARRAY);
        aref = emitir(IRT(IR_AREF, IRT_PGC), array, trpos);
        {
          TRef val = emitir(IRTG(IR_ALOAD, vt), aref, 0);
          J->base[0] = irtype_ispri(vt) ? TREF_PRI(vt) : val;
        }
        rd->nres = 1;
      } else {
        rd->nres = 0;
      }
      lj_ir_call(J, IRCALL_lj_tab_remove_shift, trtab, trpos, trlen);
      J->needsnap = 1;
    }
  }
}
#endif

static void LJ_FASTCALL recff_table_concat(jit_State *J, RecordFFData *rd)
{
  TRef tab = J->base[0];
  if (tref_istab(tab)) {
    TRef sep = !tref_isnil(J->base[1]) ?
	       lj_ir_tostr(J, J->base[1]) : lj_ir_knull(J, IRT_STR);
    TRef tri = (J->base[1] && !tref_isnil(J->base[2])) ?
	       lj_opt_narrow_toint(J, J->base[2]) : lj_ir_kint(J, 1);
    TRef tre = (J->base[1] && J->base[2] && !tref_isnil(J->base[3])) ?
	       lj_opt_narrow_toint(J, J->base[3]) :
	       emitir(IRTI(IR_ALEN), tab, TREF_NIL);
    TRef hdr = recff_bufhdr(J);
    TRef tr = lj_ir_call(J, IRCALL_lj_buf_puttab, hdr, tab, sep, tri, tre);
    emitir(IRTG(IR_NE, IRT_PTR), tr, lj_ir_kptr(J, NULL));
    J->base[0] = emitir(IRTG(IR_BUFSTR, IRT_STR), tr, hdr);
  }  /* else: Interpreter will throw. */
  UNUSED(rd);
}

static void LJ_FASTCALL recff_table_new(jit_State *J, RecordFFData *rd)
{
  TRef tra = lj_opt_narrow_toint(J, J->base[0]);
  TRef trh = lj_opt_narrow_toint(J, J->base[1]);
  if (tref_isk(tra) && tref_isk(trh)) {
    int32_t a = IR(tref_ref(tra))->i;
    if (a < 0x7fff) {
      uint32_t hbits = hsize2hbits(IR(tref_ref(trh))->i);
      a = a > 0 ? a+1 : 0;
      J->base[0] = emitir(IRTG(IR_TNEW, IRT_TAB), (uint32_t)a, hbits);
      return;
    }
  }
  J->base[0] = lj_ir_call(J, IRCALL_lj_tab_new_ah, tra, trh);
  UNUSED(rd);
}

static void LJ_FASTCALL recff_table_clear(jit_State *J, RecordFFData *rd)
{
  TRef tr = J->base[0];
  if (tref_istab(tr)) {
    rd->nres = 0;
#ifdef STARVEJIT
    if (J2G(J)->sj_prop_env != NULL) {
      if (tabV(&rd->argv[0]) == J2G(J)->sj_prop_env)
        emitir(IRT(IR_XSTORE, IRT_U8),
               lj_ir_kptr(J, &J2G(J)->sj_prop_builtins_ok), lj_ir_kint(J, 0));
      else
        emitir(IRTG(IR_NE, IRT_TAB), tr, lj_ir_ktab(J, J2G(J)->sj_prop_env));
    }
    if (J2G(J)->sj_g_std_env != NULL && J2G(J)->sj_g_std_epoch == 0) {
      if (tabV(&rd->argv[0]) == J2G(J)->sj_g_std_env)
        emitir(IRT(IR_XSTORE, IRT_U8),
               lj_ir_kptr(J, &J2G(J)->sj_g_std_epoch), lj_ir_kint(J, 1));
      else
        emitir(IRTG(IR_NE, IRT_TAB), tr, lj_ir_ktab(J, J2G(J)->sj_g_std_env));
    }
#endif
    lj_ir_call(J, IRCALL_lj_tab_clear, tr);
    J->needsnap = 1;
  }  /* else: Interpreter will throw. */
}

/* -- I/O library fast functions ------------------------------------------ */

/* Get FILE* for I/O function. Any I/O error aborts recording, so there's
** no need to encode the alternate cases for any of the guards.
*/
static TRef recff_io_fp(jit_State *J, TRef *udp, int32_t id)
{
  TRef tr, ud, fp;
  if (id) {  /* io.func() */
    ud = lj_ir_ggfload(J, IRT_UDATA, GG_OFS(g.gcroot[id]));
  } else {  /* fp:method() */
    ud = J->base[0];
    if (!tref_isudata(ud))
      lj_trace_err(J, LJ_TRERR_BADTYPE);
    tr = emitir(IRT(IR_FLOAD, IRT_U8), ud, IRFL_UDATA_UDTYPE);
    emitir(IRTGI(IR_EQ), tr, lj_ir_kint(J, UDTYPE_IO_FILE));
  }
  *udp = ud;
  fp = emitir(IRT(IR_FLOAD, IRT_PTR), ud, IRFL_UDATA_FILE);
  emitir(IRTG(IR_NE, IRT_PTR), fp, lj_ir_knull(J, IRT_PTR));
  return fp;
}

static void LJ_FASTCALL recff_io_write(jit_State *J, RecordFFData *rd)
{
  TRef ud, fp = recff_io_fp(J, &ud, rd->data);
  TRef zero = lj_ir_kint(J, 0);
  TRef one = lj_ir_kint(J, 1);
  ptrdiff_t i = rd->data == 0 ? 1 : 0;
  for (; J->base[i]; i++) {
    TRef str = lj_ir_tostr(J, J->base[i]);
    TRef buf = emitir(IRT(IR_STRREF, IRT_PGC), str, zero);
    TRef len = emitir(IRTI(IR_FLOAD), str, IRFL_STR_LEN);
    if (tref_isk(len) && IR(tref_ref(len))->i == 1) {
      IRIns *irs = IR(tref_ref(str));
      TRef tr = (irs->o == IR_TOSTR && irs->op2 == IRTOSTR_CHAR) ?
		irs->op1 :
		emitir(IRT(IR_XLOAD, IRT_U8), buf, IRXLOAD_READONLY);
      tr = lj_ir_call(J, IRCALL_fputc, tr, fp);
      if (results_wanted(J) != 0)  /* Check result only if not ignored. */
	emitir(IRTGI(IR_NE), tr, lj_ir_kint(J, -1));
    } else {
      TRef tr = lj_ir_call(J, IRCALL_fwrite, buf, one, len, fp);
      if (results_wanted(J) != 0)  /* Check result only if not ignored. */
	emitir(IRTGI(IR_EQ), tr, len);
    }
  }
  J->base[0] = LJ_52 ? ud : TREF_TRUE;
}

static void LJ_FASTCALL recff_io_flush(jit_State *J, RecordFFData *rd)
{
  TRef ud, fp = recff_io_fp(J, &ud, rd->data);
  TRef tr = lj_ir_call(J, IRCALL_fflush, fp);
  if (results_wanted(J) != 0)  /* Check result only if not ignored. */
    emitir(IRTGI(IR_EQ), tr, lj_ir_kint(J, 0));
  J->base[0] = TREF_TRUE;
}

/* -- Debug library fast functions ---------------------------------------- */

static void LJ_FASTCALL recff_debug_getmetatable(jit_State *J, RecordFFData *rd)
{
  GCtab *mt;
  TRef mtref;
  TRef tr = J->base[0];
  if (tref_istab(tr)) {
    mt = tabref(tabV(&rd->argv[0])->metatable);
    mtref = emitir(IRT(IR_FLOAD, IRT_TAB), tr, IRFL_TAB_META);
  } else if (tref_isudata(tr)) {
    mt = tabref(udataV(&rd->argv[0])->metatable);
    mtref = emitir(IRT(IR_FLOAD, IRT_TAB), tr, IRFL_UDATA_META);
  } else {
    mt = tabref(basemt_obj(J2G(J), &rd->argv[0]));
    J->base[0] = mt ? lj_ir_ktab(J, mt) : TREF_NIL;
    return;
  }
  emitir(IRTG(mt ? IR_NE : IR_EQ, IRT_TAB), mtref, lj_ir_knull(J, IRT_TAB));
  J->base[0] = mt ? mtref : TREF_NIL;
}

/* -- Record calls to fast functions -------------------------------------- */

#include "lj_recdef.h"

static uint32_t recdef_lookup(GCfunc *fn)
{
  if (fn->c.ffid < sizeof(recff_idmap)/sizeof(recff_idmap[0]))
    return recff_idmap[fn->c.ffid];
  else
    return 0;
}

/* Record entry to a fast function or C function. */
void lj_ffrecord_func(jit_State *J)
{
  RecordFFData rd;
  uint32_t m = recdef_lookup(J->fn);
  rd.data = m & 0xff;
  rd.nres = 1;  /* Default is one result. */
  rd.argv = J->L->base;
#ifdef STARVEJIT
  /* Restore argument invariant (lines 50-51) on side traces starting at a
  ** function header (BC_FUNCC/BC_FUNCCW/fastfunc): snapshot_slots() omits
  ** unmodified non-inherited SLOADs, leaving J->base[i] == 0 after replay.
  ** Zero-cost no-op when rec_call_setup() already loaded all arguments. */
  {
    BCReg s;
    for (s = 0; s < J->maxslot; s++)
      if (!J->base[s]) (void)lj_record_sload(J, (int32_t)s);
  }
#endif
  J->base[J->maxslot] = 0;  /* Mark end of arguments. */
  (recff_func[m >> 8])(J, &rd);  /* Call recff_* handler. */
  if (rd.nres >= 0) {
    if (J->postproc == LJ_POST_NONE) J->postproc = LJ_POST_FFRETRY;
    lj_record_ret(J, 0, rd.nres);
  }
}

#undef IR
#undef emitir

#endif
