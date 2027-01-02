/*
** Record one typed BBV block. This pass does not emit machine code.
** See Copyright Notice in luajit.h
*/

#ifndef _LJ_BBV_RECORD_H
#define _LJ_BBV_RECORD_H

static int bbv_result(BBVCompiler *c, BBVIROp op, uint8_t t)
{
  BBVIRIns *ir = &c->ir[c->v->nins];
  ir->op = (uint8_t)op;
  ir->t = t;
  ir->firstdef = c->v->out[ir->a] == BBV_UNSEEN;
  c->v->out[ir->a] = t;
  return BBV_NEXT;
}

static int bbv_irjump(BBVCompiler *c, const BCIns *pc)
{
  BBVIRIns *ir = &c->ir[c->v->nins];
  ir->op = BIR_JMP;
  c->target[0] = pc;
  return BBV_END;
}

/* A test and its jump form one terminator. Fold the branch when the
** observed (guarded) type determines its outcome. */
static int bbv_irtest(BBVCompiler *c, BBVIRIns *ir)
{
  BCOp op = (BCOp)ir->bc;
  BCReg a = ir->a, d = ir->d;
  const BCIns *fall, *taken;
  uint8_t x, y;
  int invert = (int)op & 1;
  if (c->pc+1 >= proto_bc(c->pt) + c->pt->sizebc ||
      bc_op(c->pc[1]) != BC_JMP)
    return BBV_STOP;
  fall = c->pc + 2;
  taken = fall + bc_j(c->pc[1]);
  if (op >= BC_ISTC) {
    int copy = op == BC_ISTC || op == BC_ISFC;
    ir->x = x = bbv_type(c, d);
    if (x != BBV_ANY) {
      int yes = (x > ~LJ_TFALSE) != invert;
      if (yes && copy) {
	ir->flags = BIR_COPY;
	c->v->out[a] = ir->t = x;
      }
      return bbv_irjump(c, yes ? taken : fall);
    }
    ir->op = BIR_TEST;
    if (copy) {
      ir->flags = BIR_COPY;
      c->v->out[a] = BBV_ANY;  /* The untaken path retains the old value. */
    }
  } else if (op <= BC_ISGT) {
    ir->x = x = bbv_number(c, a);
    ir->y = y = bbv_number(c, d);
    if (!bbv_isnumber(x) || !bbv_isnumber(y)) return BBV_STOP;
    ir->op = BIR_ORDER;
  } else {
    ir->x = x = bbv_type(c, a);
    if (x == ~LJ_TCDATA) return BBV_STOP;
    if (op == BC_ISEQV || op == BC_ISNEV) {
      ir->y = y = bbv_type(c, d);
      if (bbv_isnumber(x) && bbv_isnumber(y)) {
	ir->op = BIR_NUMEQ;
      } else if (x == BBV_ANY || y == BBV_ANY) {
	bbv_defer(c);
	return BBV_STOP;
      } else if (y == ~LJ_TCDATA ||
		 (x == y && (x == ~LJ_TTAB || x == ~LJ_TUDATA))) {
	return BBV_STOP;  /* May need __eq. */
      } else {
	ir->op = BIR_RAWEQ;
      }
    } else if (op == BC_ISEQN || op == BC_ISNEN) {
      ir->x = x = bbv_number(c, a);
      ir->y = bbv_tag(proto_knumtv(c->pt, d));
      if (!bbv_isnumber(x)) return BBV_STOP;
      ir->op = BIR_NUMEQ;
      ir->flags = BIR_LITERAL;
    } else {
      if (op != BC_ISEQS && op != BC_ISNES && x != BBV_ANY)
	return bbv_irjump(c, ((x == d) != invert) ? taken : fall);
      ir->op = BIR_RAWEQ;
      ir->flags = BIR_LITERAL;
      if (LJ_HASFFI && x == BBV_ANY) ir->flags |= BIR_CDATA;
    }
  }
  c->target[0] = taken;
  c->target[1] = fall;
  return BBV_END;
}

/* Compare the frame addresses or operands that name a table and key.
** A caller spanning other operations must also rule out redefinitions. */
static int bbv_samekey(const BBVIRIns *get, const BBVIRIns *set)
{
  return get->b == set->b && get->d == set->d &&
    !((get->flags ^ set->flags) & (BIR_GLOBAL|BIR_FIELD|BIR_LITERAL|BIR_RAW));
}

static int bbv_irtable(BBVCompiler *c, BBVIRIns *ir)
{
  BCOp op = (BCOp)ir->bc;
  int global = op == BC_GGET || op == BC_GSET;
  int store = op == BC_GSET || op >= BC_TSETV;
  int raw = op == BC_TGETR || op == BC_TSETR;
  int literal = op == BC_TGETB || op == BC_TSETB;
  int field = global || op == BC_TGETS || op == BC_TSETS;
  uint8_t key = BBV_ANY;
  if (!global && !bbv_require(c, ir->b, ~LJ_TTAB)) return BBV_STOP;
  if (!field && !literal) {
    key = bbv_type(c, ir->d);
    if (key == BBV_ANY) {
      if (!raw && bbv_defer(c)) return BBV_STOP;
      key = bbv_number(c, ir->d);
    }
    if (!bbv_isnumber(key) && (raw || key != ~LJ_TSTR)) return BBV_STOP;
  }
  ir->flags = (uint8_t)((global ? BIR_GLOBAL : 0) | (raw ? BIR_RAW : 0) |
			(literal ? BIR_LITERAL : 0) | (field ? BIR_FIELD : 0));
  ir->y = key;
  if (store) {
    uint8_t val = c->v->out[ir->a];
    ir->x = val;
    /* A vacant hash slot can revive a dead key. */
    if (field || key == ~LJ_TSTR || (!bbv_isnumber(val) && val > ~LJ_TLIGHTUD))
      ir->flags |= BIR_BARRIER;
    ir->op = BIR_TSET;
    return BBV_NEXT;
  }
  /* Only a successful native store reaches this instruction. Numeric
  ** values cannot be nil, so reading one back cannot invoke __index. */
  if (c->v->nins) {
    BBVIRIns *prev = ir-1;
    if (prev->op == BIR_TSET && bbv_isnumber(prev->x) &&
	bbv_samekey(ir, prev)) {
      ir->flags = BIR_REUSE;
      ir->d = prev->a;
      ir->x = prev->x;
      ir->y = BBV_ANY;
      c->v->nreuse++;
      return bbv_result(c, BIR_MOV, prev->x);
    }
  }
  return bbv_result(c, BIR_TGET, BBV_ANY);
}

/* A raw numeric hit on a table read has no side effects. Guard the loaded
** value directly, with the original read as the recovery PC. A miss,
** coercion or metamethod still goes through the VM before any store.
** If the next two nodes form a floating-point update of that same
** element, the backend can reuse its address across the arithmetic. */
static void bbv_optloads(BBVCompiler *c)
{
  unsigned i;
  for (i = 0; i+1 < c->v->nins; i++) {
    BBVIRIns *get = &c->ir[i], *op = get+1;
    unsigned j;
    if (get->op != BIR_TGET || op->op < BIR_ADD || op->op > BIR_MOD ||
	op->t != BBV_NUM) continue;
    for (j = 0; j < op->ncheck; j++)
      if (op->check[j][0] == get->a && op->check[j][1] == BBV_NUM) break;
    if (j == op->ncheck) continue;
    get->t = BBV_NUM;
    op->ncheck--;
    if (j < op->ncheck) memcpy(op->check[j], op->check[op->ncheck], 2);
    c->v->nloadcheck++;
    if (i+2 < c->v->nins) {
      BBVIRIns *set = op+1;
      if (set->op != BIR_TSET || set->a != op->a || set->ncheck ||
	  !bbv_samekey(get, set)) continue;
      if (!(get->flags & BIR_GLOBAL) &&
	  (get->b == get->a || get->b == op->a)) continue;
      if (!(get->flags & (BIR_FIELD|BIR_LITERAL)) &&
	  (get->d == get->a || get->d == op->a)) continue;
      /* The existing key was live and the replacement is numeric. */
      set->flags = (uint8_t)((set->flags & ~BIR_BARRIER) | BIR_REUSE);
      c->v->nreuse++;
    }
  }
}

static int bbv_irarith(BBVCompiler *c, BBVIRIns *ir)
{
  unsigned n = (unsigned)ir->bc - BC_ADDVN;
  unsigned kind = n / (BC_ADDNV - BC_ADDVN);
  BBVIROp op = (BBVIROp)(BIR_ADD + n % (BC_ADDNV - BC_ADDVN));
  uint8_t x = bbv_number(c, ir->b);
  uint8_t y = kind == BIR_VV ? bbv_number(c, ir->d) :
	      bbv_tag(proto_knumtv(c->pt, ir->d));
  uint8_t t = BBV_NUM;
  if (!bbv_isnumber(x) || !bbv_isnumber(y)) return BBV_STOP;
  if (LJ_DUALNUM && x == BBV_INT && y == BBV_INT &&
      (op <= BIR_MUL || (LUAJIT_TARGET == LUAJIT_ARCH_ARM64 && op == BIR_MOD)))
    t = BBV_INT;
  /* A positive power of two gives an exact low-bit mask, including for
  ** negative int32 dividends. Preserve the VM's result representation. */
  if (LJ_DUALNUM && op == BIR_MOD && kind == BIR_VN &&
      x == BBV_INT && y == BBV_INT) {
    int32_t k = intV(proto_knumtv(c->pt, ir->d));
    if (k > 0 && (k & (k-1)) == 0) op = BIR_MODPOW2;
  }
#if LJ_TARGET_X64
  if (op == BIR_MOD && !(G2J(c->B->g)->flags & JIT_F_SSE4_1))
    return BBV_STOP;
#endif
  ir->x = x;
  ir->y = y;
  ir->flags = (uint8_t)kind;
  return bbv_result(c, op, t);
}

static int bbv_record(BBVCompiler *c)
{
  BBVIRIns *ir = &c->ir[c->v->nins];
  BCIns ins = *c->pc;
  BCOp op = bc_op(ins);
  BCReg a = bc_a(ins), b = bc_b(ins), d = bc_d(ins);
  uint8_t t;
  ir->bc = (uint8_t)op;
  ir->a = (uint8_t)a;
  ir->b = (uint8_t)(bcmode_hasd(op) ? 0 : b);
  ir->d = (uint16_t)(bcmode_hasd(op) ? d : bc_c(ins));
  ir->x = ir->y = ir->t = BBV_ANY;
  /* Hand ordinary backedges back to Trace in trace-first mode. */
  if ((G2J(c->B->g)->flags & JIT_F_HYBRID) &&
      (op == BC_FORI || op == BC_FORL || op == BC_ITERL ||
       op == BC_ITERN || op == BC_LOOP))
    return BBV_STOP;
  if (op <= BC_ISF) return bbv_irtest(c, ir);
  if (op >= BC_ADDVN && op <= BC_MODVV) return bbv_irarith(c, ir);
  if (op >= BC_BNOT && op <= BC_BSAR) {
    t = LJ_DUALNUM ? BBV_INT : BBV_NUM;
    if (op == BC_BNOT) ir->b = (uint8_t)d;
    if (!bbv_require(c, ir->b, t) ||
	(op != BC_BNOT && !bbv_require(c, ir->d, t))) return BBV_STOP;
    return bbv_result(c, BIR_BIT, t);
  }
  switch (op) {
  case BC_MOV:
    ir->x = bbv_type(c, d);
    return bbv_result(c, BIR_MOV, ir->x);
  case BC_NOT:
    ir->x = t = bbv_type(c, d);
    if (t == BBV_ANY) return bbv_result(c, BIR_NOT, BBV_ANY);
    ir->d = (uint16_t)(t <= ~LJ_TFALSE ? ~LJ_TTRUE : ~LJ_TFALSE);
    return bbv_result(c, BIR_K, (uint8_t)ir->d);
  case BC_UNM:
    ir->x = t = bbv_number(c, d);
    if (!bbv_isnumber(t)) return BBV_STOP;
    return bbv_result(c, BIR_NEG, t);
  case BC_LEN:
    t = bbv_type(c, d);
    if (t == BBV_ANY && bbv_defer(c)) return BBV_STOP;
    if (t != ~LJ_TTAB && !bbv_require(c, d, ~LJ_TSTR)) return BBV_STOP;
    ir->x = c->v->out[d];
    return bbv_result(c, BIR_LEN, LJ_DUALNUM ? BBV_INT : BBV_NUM);
  case BC_KSTR: case BC_KCDATA:
    return bbv_result(c, BIR_K, op == BC_KSTR ? ~LJ_TSTR : ~LJ_TCDATA);
  case BC_KSHORT:
    return bbv_result(c, BIR_K, LJ_DUALNUM ? BBV_INT : BBV_NUM);
  case BC_KNUM:
    return bbv_result(c, BIR_K, bbv_tag(proto_knumtv(c->pt, d)));
  case BC_KPRI:
    return bbv_result(c, BIR_K, (uint8_t)d);
  case BC_KNIL:
    ir->op = BIR_NIL;
    ir->t = ~LJ_TNIL;
    for (; a <= d; a++) c->v->out[a] = ~LJ_TNIL;
    break;
  case BC_UGET:
    return bbv_result(c, BIR_UGET, BBV_ANY);
  case BC_USETV:
    ir->x = t = c->v->out[d];
    if (!bbv_isnumber(t) && t > ~LJ_TLIGHTUD) ir->flags = BIR_BARRIER;
    ir->op = BIR_USET;
    break;
  case BC_USETS: case BC_USETN: case BC_USETP:
    if (op == BC_USETS) ir->flags = BIR_BARRIER;
    ir->op = BIR_USET;
    break;
  case BC_GGET: case BC_GSET:
  case BC_TGETB: case BC_TGETS: case BC_TGETV: case BC_TGETR:
  case BC_TSETB: case BC_TSETS: case BC_TSETV: case BC_TSETR:
    return bbv_irtable(c, ir);
  case BC_CALL: case BC_CALLM:
    if (!bbv_require(c, a, ~LJ_TFUNC)) return BBV_STOP;
    ir->op = BIR_CALL;
    return BBV_END;
  case BC_CALLT: case BC_CALLMT:
    if ((c->pt->flags & PROTO_VARARG) || !bbv_require(c, a, ~LJ_TFUNC))
      return BBV_STOP;
    ir->op = BIR_CALLT;
    return BBV_END;
  case BC_ITERC:
    if (!bbv_require(c, a-3, ~LJ_TFUNC)) return BBV_STOP;
    ir->op = BIR_ITERC;
    return BBV_END;
  case BC_VARG:
    if (b == 0) return BBV_STOP;
    ir->op = BIR_VARG;
    while (--b) c->v->out[a++] = BBV_ANY;
    break;
  case BC_RET: case BC_RET0: case BC_RET1:
    if (d > 5) return BBV_STOP;
    ir->op = BIR_RET;
    return BBV_END;
  case BC_FORI: case BC_FORL: case BC_IFORL: {
    const BCIns *next = c->pc+1, *target = next + bc_j(ins);
    int loop = op != BC_FORI;
    ir->t = t = bbv_number(c, a+FORL_IDX);
    if (!bbv_isnumber(t) || !bbv_require(c, a+FORL_STOP, t) ||
	!bbv_require(c, a+FORL_STEP, t)) return BBV_STOP;
    ir->op = BIR_FOR;
    c->v->out[a+FORL_EXT] = t;
    c->target[0] = loop ? target : next;
    c->target[1] = loop ? next : target;
    return BBV_END;
    }
  case BC_ITERN:
    if (G2J(c->B->g)->flags & JIT_F_TIERED) return BBV_STOP;
    if (c->pc+1 >= proto_bc(c->pt) + c->pt->sizebc ||
	(bc_op(c->pc[1]) != BC_ITERL && bc_op(c->pc[1]) != BC_IITERL) ||
	!bbv_require(c, a-2, ~LJ_TTAB)) return BBV_STOP;
    ir->op = BIR_ITERN;
    c->v->out[a-1] = c->v->out[a] = c->v->out[a+1] = BBV_ANY;
    c->target[0] = c->pc + 2 + bc_j(c->pc[1]);
    c->target[1] = c->pc + 2;
    return BBV_END;
  case BC_ITERL: case BC_IITERL:
    ir->op = BIR_ITER;
    c->v->out[a-1] = BBV_ANY;
    c->target[0] = c->pc + 1 + bc_j(ins);
    c->target[1] = c->pc + 1;
    return BBV_END;
  case BC_LOOP: case BC_ILOOP:
    ir->op = BIR_LOOP;
    break;
  case BC_JMP:
    return bbv_irjump(c, c->pc+1 + bc_j(ins));
  default:
    return BBV_STOP;
  }
  return BBV_NEXT;
}

#endif
