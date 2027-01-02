/*
** Bytecode lowering shared by the basic block versioning backends.
** See Copyright Notice in luajit.h
*/

#ifndef _LJ_BBV_EMIT_H
#define _LJ_BBV_EMIT_H

/* All branches terminate a version. Both edges start unresolved. */
static int bbv_branch(BBVCompiler *c, const BCIns *taken, const BCIns *fall)
{
  bbv_branchlabel(c, BBV_TAKEN);
  bbv_jump(c, 0, taken);
  bbv_branchlabel(c, BBV_FALL);
  bbv_jump(c, 1, fall);
  return BBV_END;
}

/* LuaJIT test opcodes consume the following jump. A known input type can
** completely determine a truth test or a comparison with a primitive. */
static int bbv_test(BBVCompiler *c, BCOp op, BCReg a, BCReg d)
{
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
    x = bbv_type(c, d);
    if (x != BBV_ANY) {
      int yes = (x > ~LJ_TFALSE) != invert;
      if (yes && copy) bbv_move(c, a, d);
      bbv_jump(c, 0, yes ? taken : fall);
      return BBV_END;
    }
    bbv_truth(c, d, invert);
    if (copy) bbv_move(c, a, d);
  } else if (op <= BC_ISGT) {
    x = bbv_number(c, a);
    y = bbv_number(c, d);
    if (!bbv_isnumber(x) || !bbv_isnumber(y)) return BBV_STOP;
    bbv_order(c, a, d, x, y, op);
  } else {
    x = bbv_type(c, a);
    if (x == ~LJ_TCDATA) return BBV_STOP;
    if (op == BC_ISEQV || op == BC_ISNEV) {
      y = bbv_type(c, d);
      if (bbv_isnumber(x) && bbv_isnumber(y)) {
	bbv_numeq(c, a, d, x, y, 0, invert);
      } else if (x == BBV_ANY || y == BBV_ANY) {
	bbv_defer(c);
	return BBV_STOP;
      } else if (y == ~LJ_TCDATA ||
		 (x == y && (x == ~LJ_TTAB || x == ~LJ_TUDATA))) {
	return BBV_STOP;  /* May need __eq. */
      } else {
	bbv_raweq(c, a, d, NULL, invert);
      }
    } else if (op == BC_ISEQN || op == BC_ISNEN) {
      x = bbv_number(c, a);
      y = bbv_tag(proto_knumtv(c->pt, d));
      if (!bbv_isnumber(x)) return BBV_STOP;
      bbv_numeq(c, a, d, x, y, 1, invert);
    } else {
      TValue tv;
      if (LJ_HASFFI && x == BBV_ANY) bbv_checkcdata(c, a);
      if (op == BC_ISEQS || op == BC_ISNES) {
	setgcVraw(&tv, proto_kgc(c->pt, ~(ptrdiff_t)d), LJ_TSTR);
      } else if (x != BBV_ANY) {
	bbv_jump(c, 0, ((x == d) != invert) ? taken : fall);
	return BBV_END;
      } else {
	setpriV(&tv, ~d);
      }
      bbv_raweq(c, a, d, &tv, invert);
    }
  }
  return bbv_branch(c, taken, fall);
}

static int bbv_fortest(BBVCompiler *c, BCOp op, BCReg a)
{
  const BCIns *next = c->pc+1;
  const BCIns *target = next + bc_j(*c->pc);
  int loop = op != BC_FORI;
  uint8_t t = bbv_number(c, a+FORL_IDX);
  if (!bbv_isnumber(t) || !bbv_require(c, a+FORL_STOP, t) ||
      !bbv_require(c, a+FORL_STEP, t))
    return BBV_STOP;  /* Interpreter normalizes mixed FORI operands. */
  bbv_for(c, a, t, loop);
  return bbv_branch(c, loop ? target : next, loop ? next : target);
}

/* Reload array/node addresses and sizes on every access. A call or side
** exit may change them. Only constant strings are rooted by the prototype. */
static int bbv_table(BBVCompiler *c, BCOp op, BCReg a, BCReg b, BCReg k)
{
  int global = op == BC_GGET || op == BC_GSET;
  int store = op == BC_GSET || op >= BC_TSETV;
  int raw = op == BC_TGETR || op == BC_TSETR;
  int literal = op == BC_TGETB || op == BC_TSETB;
  int field = global || op == BC_TGETS || op == BC_TSETS;
  int label = bbv_exitlabel(c);
  uint8_t key = BBV_ANY;
  if (!global && !bbv_require(c, b, ~LJ_TTAB)) return BBV_STOP;
  if (!field && !literal) {
    key = bbv_type(c, k);
    if (key == BBV_ANY) {
      if (!raw && bbv_defer(c)) return BBV_STOP;
      key = bbv_number(c, k);
    }
    if (!bbv_isnumber(key) && (raw || key != ~LJ_TSTR)) return BBV_STOP;
  }
  bbv_tabbase(c, b, global);
  if (field || key == ~LJ_TSTR)
    bbv_hash(c, k, field, store, label);
  else
    bbv_array(c, k, key, literal, store, label);
  if (!raw) bbv_metacheck(c, store ? MM_newindex : MM_index, label);
  if (store) {
    uint8_t val = c->v->out[a];
    /* A vacant hash slot can revive a dead string key, even if the
    ** new value itself cannot require a GC barrier. */
    if (field || key == ~LJ_TSTR || (!bbv_isnumber(val) && val > ~LJ_TLIGHTUD))
      bbv_barriercheck(c, label);
    bbv_store(c, a, field || key == ~LJ_TSTR);
  } else {
    bbv_load(c, a);
    bbv_def(c, a, BBV_ANY);
  }
  return BBV_NEXT;
}

static int bbv_emit(BBVCompiler *c)
{
  BCIns ins = *c->pc;
  BCOp op = bc_op(ins);
  BCReg a = bc_a(ins), b = bc_b(ins), k = bc_c(ins), d = bc_d(ins);
  TValue tv;
  /* A block entered at a blacklisted site must not run through an
  ** ordinary backedge. Static VM dispatch charges Trace's hotcounter.
  ** Patched J* sites already take the default exit below. */
  if ((G2J(c->B->g)->flags & JIT_F_HYBRID) &&
      (op == BC_FORI || op == BC_FORL || op == BC_ITERL ||
       op == BC_ITERN || op == BC_LOOP))
    return BBV_STOP;
  if (op <= BC_ISF) return bbv_test(c, op, a, d);
  if (op >= BC_ADDVN && op <= BC_MODVV) return bbv_arith(c, op, a, b, k);
  if (op >= BC_BNOT && op <= BC_BSAR)
    return bbv_bitop(c, op, a, op == BC_BNOT ? d : b, k);
  switch (op) {
  case BC_MOV:
    bbv_move(c, a, d);
    break;
  case BC_NOT: {
    uint8_t t = bbv_type(c, d);
    if (t == BBV_ANY) {
      bbv_not(c, a, d);
      bbv_def(c, a, BBV_ANY);
    } else {
      setboolV(&tv, t <= ~LJ_TFALSE);
      bbv_constant(c, a, &tv);
    }
    break;
    }
  case BC_UNM: {
    uint8_t t = bbv_number(c, d);
    if (!bbv_isnumber(t)) return BBV_STOP;
    bbv_neg(c, a, d, t);
    bbv_def(c, a, t);
    break;
    }
  case BC_LEN: {
    uint8_t t = bbv_type(c, d);
    if (t == BBV_ANY && bbv_defer(c)) return BBV_STOP;
    if (t == ~LJ_TTAB) {
      bbv_tablen(c, a, d);
    } else {
      if (!bbv_require(c, d, ~LJ_TSTR)) return BBV_STOP;
      bbv_strlen(c, a, d);
    }
    bbv_def(c, a, LJ_DUALNUM ? BBV_INT : BBV_NUM);
    break;
    }
  case BC_KSTR: case BC_KCDATA:
    setgcVraw(&tv, proto_kgc(c->pt, ~(ptrdiff_t)d),
	      op == BC_KSTR ? LJ_TSTR : LJ_TCDATA);
    bbv_constant(c, a, &tv);
    break;
  case BC_KSHORT:
    setintV(&tv, (int16_t)d);
    bbv_constant(c, a, &tv);
    break;
  case BC_KNUM:
    bbv_constant(c, a, proto_knumtv(c->pt, d));
    break;
  case BC_KPRI:
    setpriV(&tv, ~d);
    bbv_constant(c, a, &tv);
    break;
  case BC_KNIL:
    for (; a <= d; a++) {
      bbv_nil(c, a);
      bbv_def(c, a, ~LJ_TNIL);
    }
    break;
  case BC_UGET:
    bbv_uget(c, a, d);
    bbv_def(c, a, BBV_ANY);
    break;
  case BC_USETV: {
    uint8_t val = c->v->out[d];
    bbv_uset(c, a, d, NULL, !bbv_isnumber(val) && val > ~LJ_TLIGHTUD);
    break;
    }
  case BC_USETN:
    bbv_uset(c, a, d, proto_knumtv(c->pt, d), 0);
    break;
  case BC_USETS:
    setgcVraw(&tv, proto_kgc(c->pt, ~(ptrdiff_t)d), LJ_TSTR);
    bbv_uset(c, a, d, &tv, 1);
    break;
  case BC_USETP:
    setpriV(&tv, ~d);
    bbv_uset(c, a, d, &tv, 0);
    break;
  case BC_GGET: case BC_GSET:
    return bbv_table(c, op, a, 0, d);
  case BC_TGETB: case BC_TGETS: case BC_TGETV: case BC_TGETR:
  case BC_TSETB: case BC_TSETS: case BC_TSETV: case BC_TSETR:
    return bbv_table(c, op, a, b, k);
  case BC_CALL: case BC_CALLM:
    if (!bbv_require(c, a, ~LJ_TFUNC)) return BBV_STOP;
    bbv_linkinit(&c->v->edge[0], c->pc+1, NULL);
    bbv_call(c, op, a, k);
    return BBV_END;
  case BC_CALLT: case BC_CALLMT:
    /* The VM relocates vararg frames before reusing them. A regular Lua
    ** frame already has the right return PC and can inherit the link. */
    if ((c->pt->flags & PROTO_VARARG) || !bbv_require(c, a, ~LJ_TFUNC))
      return BBV_STOP;
    bbv_call(c, op, a, d);
    return BBV_END;
  case BC_ITERC:
    if (!bbv_require(c, a-3, ~LJ_TFUNC)) return BBV_STOP;
    bbv_linkinit(&c->v->edge[0], c->pc+1, NULL);
    bbv_itercall(c, a);
    bbv_call(c, BC_CALL, a, 3);
    return BBV_END;
  case BC_VARG:
    if (b == 0) return BBV_STOP;  /* Open-ended result can grow the stack. */
    if (b > 1) {
      BCReg i;
      bbv_vararg(c, a, b-1, k);
      for (i = 0; i < b-1; i++) bbv_def(c, a+i, BBV_ANY);
    }
    break;
  case BC_RET: case BC_RET0: case BC_RET1:
    if (d > 5) return BBV_STOP;
    bbv_return(c, a, d);
    return BBV_END;
  case BC_FORI: case BC_FORL: case BC_IFORL:
    return bbv_fortest(c, op, a);
  case BC_ITERN:
    /* ISNEXT may change this opcode to ITERC between two calls. Recheck
    ** the specialization in the generated code before touching the index. */
    if (c->pc+1 >= proto_bc(c->pt) + c->pt->sizebc ||
	(bc_op(c->pc[1]) != BC_ITERL && bc_op(c->pc[1]) != BC_IITERL) ||
	!bbv_require(c, a-2, ~LJ_TTAB)) return BBV_STOP;
    bbv_itern(c, a);
    bbv_def(c, a-1, BBV_ANY);
    bbv_def(c, a, BBV_ANY);
    bbv_def(c, a+1, BBV_ANY);
    return bbv_branch(c, c->pc+2 + bc_j(c->pc[1]), c->pc+2);
  case BC_ITERL: case BC_IITERL:
    bbv_iter(c, a);
    bbv_def(c, a-1, BBV_ANY);
    return bbv_branch(c, c->pc+1 + bc_j(ins), c->pc+1);
  case BC_LOOP: case BC_ILOOP:
    break;  /* Hotcount hint, no jump. */
  case BC_JMP:
    bbv_jump(c, 0, c->pc + 1 + bc_j(ins));
    return BBV_END;
  default:
    return BBV_STOP;
  }
  return BBV_NEXT;
}

#endif
