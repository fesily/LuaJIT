/*
** Lower a typed BBV block using the target-specific DynASM primitives.
** See Copyright Notice in luajit.h
*/

#ifndef _LJ_BBV_EMIT_H
#define _LJ_BBV_EMIT_H

static void bbv_checks(BBVCompiler *c, const BBVIRIns *ir)
{
  unsigned i;
  for (i = 0; i < ir->ncheck; i++)
    bbv_guard(c, ir->check[i][0], ir->check[i][1], bbv_exitlabel(c));
}

/* Constants are rooted by the prototype. Materialize them only when
** lowering, not when recording an instruction into the IR. */
static cTValue *bbv_literal(BBVCompiler *c, const BBVIRIns *ir, TValue *tv)
{
  BCReg d = ir->d;
  switch (ir->bc) {
  case BC_KSTR: case BC_KCDATA: case BC_USETS: case BC_ISEQS: case BC_ISNES:
    setgcVraw(tv, proto_kgc(c->pt, ~(ptrdiff_t)d),
	      ir->bc == BC_KCDATA ? LJ_TCDATA : LJ_TSTR);
    break;
  case BC_KSHORT:
    setintV(tv, (int16_t)d);
    break;
  case BC_KNUM: case BC_USETN:
    return proto_knumtv(c->pt, d);
  default:
    setpriV(tv, ~d);
    break;
  }
  return tv;
}

static void bbv_emittable(BBVCompiler *c, const BBVIRIns *ir)
{
  int store = ir->op == BIR_TSET;
  int field = ir->flags & BIR_FIELD;
  int hash = field || ir->y == ~LJ_TSTR;
  int label;
  if (store && (ir->flags & BIR_REUSE)) {
    bbv_update(c, ir, hash);
    return;
  }
  label = bbv_exitlabel(c);
  bbv_tabbase(c, ir->b, ir->flags & BIR_GLOBAL);
  if (hash)
    bbv_hash(c, ir->d, field, store, label);
  else
    bbv_array(c, ir->d, ir->y, ir->flags & BIR_LITERAL, store, label);
  if (!store && ir->t == BBV_NUM) {
    bbv_loadnum(c, ir->a, label);  /* Rejects nil, including nilnode. */
    return;
  }
  if (!(ir->flags & BIR_RAW))
    bbv_metacheck(c, store ? MM_newindex : MM_index, label);
  if (store) {
    /* The stored value can be read without first observing its type. */
    if (ir->x == BBV_UNSEEN) bbv_sync(c, bbv_mask(c, ir->a));
    if (ir->flags & BIR_BARRIER) bbv_barriercheck(c, label);
    bbv_store(c, ir->a, hash);
  } else {
    bbv_load(c, ir->a);
    bbv_kill(c, ir->a);
  }
}

static void bbv_lower(BBVCompiler *c, const BBVIRIns *ir)
{
  BCReg a = ir->a, b = ir->b, d = ir->d;
  BCOp op = (BCOp)ir->bc;
  TValue tv;
  if (ir->firstdef) c->firstdef |= (BBVRegSet)bbv_mask(c, a);
  if ((G2J(c->B->g)->flags & JIT_F_TIERED) &&
      (op == BC_FORL || op == BC_LOOP || op == BC_ITERL))
    bbv_hotloop(c, bbv_snapshot(c, 1));
  bbv_checks(c, ir);
  switch (ir->op) {
  case BIR_ADD: case BIR_SUB: case BIR_MUL: case BIR_DIV: case BIR_MOD:
    bbv_arith(c, ir);
    break;
  case BIR_MODPOW2:
    bbv_modpow2(c, a, b, intV(proto_knumtv(c->pt, d))-1);
    break;
  case BIR_BIT:
    bbv_sync(c, bbv_mask(c, b) | (op == BC_BNOT ? 0 : bbv_mask(c, d)));
    bbv_bitop(c, op, a, b, d);
    break;
  case BIR_K:
    bbv_constant(c, a, bbv_literal(c, ir, &tv));
    break;
  case BIR_NIL:
    for (; a <= d; a++) {
      bbv_nil(c, a);
      bbv_kill(c, a);
    }
    break;
  case BIR_MOV:
    bbv_move(c, a, d, ir->t);
    break;
  case BIR_NOT:
    bbv_not(c, a, d);
    bbv_kill(c, a);
    break;
  case BIR_NEG:
    bbv_neg(c, a, d, ir->t);
    break;
  case BIR_LEN:
    if (ir->x == ~LJ_TTAB) bbv_tablen(c, a, d);
    else bbv_strlen(c, a, d);
    bbv_kill(c, a);
    break;
  case BIR_UGET:
    /* debug.upvaluejoin can alias any open local in this frame. */
    bbv_sync(c, BBV_ALLREG);
    bbv_uget(c, a, d);
    bbv_kill(c, a);
    break;
  case BIR_USET:
    if (op == BC_USETV) bbv_sync(c, bbv_mask(c, d));
    bbv_uset(c, a, d, op == BC_USETV ? NULL : bbv_literal(c, ir, &tv),
	     ir->flags & BIR_BARRIER);
    break;
  case BIR_TGET: case BIR_TSET:
    bbv_emittable(c, ir);
    break;
  case BIR_CALLT: case BIR_CALL: case BIR_ITERC:
    /* A callee may grow the stack, collect or change any open upvalue. */
    bbv_sync(c, BBV_ALLREG);
    if (ir->op != BIR_CALLT)
      bbv_linkinit(&c->v->edge[0], c->pc+1, NULL);
    if (ir->op == BIR_ITERC) {
      bbv_itercall(c, a);
      bbv_call(c, BC_CALL, a, 3);
    } else {
      bbv_call(c, op, a, d);
    }
    break;
  case BIR_VARG:
    if (b > 1) {
      bbv_vararg(c, a, b-1, d);
      while (--b) bbv_kill(c, a++);
    }
    break;
  case BIR_RET:
    /* Return directly from registers. A C/vararg/continuation return
    ** takes the guard exit, which restores all dirty slots first. */
    c->v->nelide += (uint8_t)bbv_bitcount(c->dirty);
    bbv_return(c, a, d);
    break;
  case BIR_JMP:
    if (ir->flags & BIR_COPY) bbv_move(c, a, d, ir->t);
    break;
  case BIR_TEST:
    if (ir->flags & BIR_COPY) bbv_sync(c, bbv_mask(c, a));
    bbv_truth(c, d, op & 1);
    if (ir->flags & BIR_COPY) bbv_move(c, a, d, BBV_ANY);
    break;
  case BIR_ORDER:
    bbv_order(c, a, d, ir->x, ir->y, op);
    break;
  case BIR_NUMEQ:
    bbv_numeq(c, a, d, ir->x, ir->y, ir->flags & BIR_LITERAL, op & 1);
    break;
  case BIR_RAWEQ:
    bbv_sync(c, bbv_mask(c, a) |
	     (ir->flags & BIR_LITERAL ? 0 : bbv_mask(c, d)));
    if (ir->flags & BIR_CDATA) bbv_checkcdata(c, a);
    bbv_raweq(c, a, d, ir->flags & BIR_LITERAL ?
	      bbv_literal(c, ir, &tv) : NULL, op & 1);
    break;
  case BIR_FOR:
    /* The sign test for a floating-point step reads the frame. */
    bbv_sync(c, bbv_mask(c, a+FORL_STEP));
    bbv_for(c, a, ir->t, op != BC_FORI);
    break;
  case BIR_ITERN:
    bbv_sync(c, BBV_ALLREG);
    bbv_itern(c, a);
    bbv_kill(c, a-1);
    bbv_kill(c, a);
    bbv_kill(c, a+1);
    break;
  case BIR_ITER:
    bbv_sync(c, bbv_mask(c, a) | bbv_mask(c, a-1));
    bbv_iter(c, a);
    bbv_kill(c, a-1);
    break;
  case BIR_LOOP:
    break;
  default:
    lj_assertG_(c->B->g, 0, "unexpected BBV IR opcode");
    break;
  }
}

static void bbv_emit(BBVCompiler *c, int status)
{
  unsigned i;
  bbv_begin(c);
  for (i = 0; i < c->v->nins; i++) {
    c->pc = c->start + i;
    bbv_lower(c, &c->ir[i]);
  }
  if (status == BBV_STOP) {
    c->pc = c->start + i;
    if (c->v->deferred) {
      /* An operand checked before a second operand forced a split may
      ** have refined the successor context. Honor that guard. */
      bbv_checks(c, &c->ir[i]);
      bbv_jump(c, 0, c->pc);
    } else {
      bbv_sync(c, BBV_ALLREG);
      if (bbv_tracetarget(c->pc)) bbv_trace(c, c->pc);
      else bbv_fallback(c, c->pc);
    }
  } else if (status == BBV_NEXT) {
    bbv_jump(c, 0, c->start + i);
  } else if (c->target[1]) {
    bbv_branchlabel(c, BBV_TAKEN);
    bbv_jump(c, 0, c->target[0]);
    bbv_branchlabel(c, BBV_FALL);
    bbv_jump(c, 1, c->target[1]);
  } else if (c->target[0]) {
    bbv_jump(c, 0, c->target[0]);
  }
  /* Self-edges and trace returns need no lazy writeback trampoline. */
  if (!c->v->edge[0].from && !c->v->edge[1].from) c->v->pending = 0;
  bbv_finish(c);
}

#endif
