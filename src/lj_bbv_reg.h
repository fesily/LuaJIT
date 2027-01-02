/*
** Small, block-local numeric register allocator for BBV.
** See Copyright Notice in luajit.h
*/

#ifndef _LJ_BBV_REG_H
#define _LJ_BBV_REG_H

LJ_STATIC_ASSERT(BBV_NGP <= BBV_NFP && BBV_NREG < 32);
LJ_STATIC_ASSERT(sizeof(BBVIRIns) == 18);

/* A slot can be used as both an integer and a double in the same block.
** Rank the two uses separately and assign at most one register per slot. */
static void bbv_weight(BBVCompiler *c, BCReg slot, uint8_t t, unsigned weight)
{
  if (t == BBV_NUM) c->weight[slot] += (uint8_t)weight;
#if BBV_NGP
  if (t == BBV_INT) c->iweight[slot] += (uint8_t)weight;
#endif
}

/* One stable register per selected slot for the lifetime of a block.
** This makes every guard snapshot a bitmask. Weight repeated reads,
** read-modify-write sequences and loop variables above one-shot stores.
** Unselected slots use the backend's scratch registers and memory. */
static void bbv_weights(BBVCompiler *c, const BBVIRIns *ir)
{
  BCReg a = ir->a, b = ir->b, d = ir->d;
  switch (ir->op) {
  case BIR_MODPOW2:
  case BIR_ADD: case BIR_SUB: case BIR_MUL: case BIR_DIV: case BIR_MOD:
    bbv_weight(c, b, ir->x, 2);
    if (ir->flags == BIR_VV) bbv_weight(c, d, ir->y, 2);
    bbv_weight(c, a, ir->t, 1);
    break;
  case BIR_JMP:
    if (!(ir->flags & BIR_COPY)) break;
    /* fallthrough */
  case BIR_MOV: case BIR_NEG:
    bbv_weight(c, d, ir->t, 2);
    /* fallthrough */
  case BIR_K:
    bbv_weight(c, a, ir->t, 1);
    break;
  case BIR_ORDER: case BIR_NUMEQ:
    bbv_weight(c, a, ir->x, 2);
    if (!(ir->flags & BIR_LITERAL)) bbv_weight(c, d, ir->y, 2);
    break;
  case BIR_FOR:
    if (ir->t == BBV_INT) {
      bbv_weight(c, a+FORL_IDX, BBV_INT, 8);
      bbv_weight(c, a+FORL_STOP, BBV_INT, 2);
      bbv_weight(c, a+FORL_EXT, BBV_INT, 5);
    } else {
      bbv_weight(c, a+FORL_IDX, BBV_NUM, 4);
      bbv_weight(c, a+FORL_STOP, BBV_NUM, 3);
      if (ir->bc != BC_FORI) bbv_weight(c, a+FORL_STEP, BBV_NUM, 3);
      bbv_weight(c, a+FORL_EXT, BBV_NUM, 2);
    }
    break;
  case BIR_TSET: case BIR_TGET:
    bbv_weight(c, a, ir->op == BIR_TGET ? ir->t : ir->x, 1);
    if (!(ir->flags & (BIR_FIELD|BIR_LITERAL))) bbv_weight(c, d, ir->y, 2);
    break;
  default:
    break;
  }
}

static unsigned bbv_mask(const BBVCompiler *c, BCReg slot)
{
  return (1u << c->reg[slot]) >> 1;
}

static void bbv_assign(BBVCompiler *c, unsigned r, BCReg slot)
{
  c->v->slots[r] = (uint8_t)slot;
  c->reg[slot] = (uint8_t)(r+1);
}

/* A constant operand can stay in a spare FP register for the whole loop.
** Do not displace a slot to make room, and never hoist a table read. */
static void bbv_invariants(BBVCompiler *c)
{
  BBVVersion *v = c->v;
  unsigned i, j, r = 0;
  if (v->nreg == BBV_NFP ||
      (c->target[0] != c->start && c->target[1] != c->start) ||
      !bbv_implies(v, v, c->pt->framesize)) return;
  for (i = 0; i < v->nins; i++) {
    BBVIRIns *ir = &c->ir[i];
    if (ir->op < BIR_ADD || ir->op > BIR_MOD ||
	ir->t != BBV_NUM || ir->flags == BIR_VV) continue;
    for (j = 0; j < v->nkreg; j++)
      if (c->pool[j].k == ir->d) break;
    if (j == v->nkreg) {
      while (r < BBV_NFP && v->slots[r] != NO_REG) r++;
      if (r == BBV_NFP) continue;
      c->pool[j].reg = (uint8_t)r++;
      c->pool[j].k = (uint8_t)ir->d;
      c->pool[j].t = ir->y;
      v->nkreg++;
    }
    c->kreg[i] = (uint8_t)(c->pool[j].reg+1);
  }
}

/* Prefer the predecessor's assignments, then canonical low registers.
** The fast entry requires an exact match, including slots above 15. */
static unsigned bbv_rank(BBVCompiler *c, const BBVVersion *from,
			 const uint8_t *w, unsigned base, unsigned nr)
{
  BBVVersion *v = c->v;
  unsigned i, j, r, n = 0;
  uint8_t top[BBV_NFP];
  for (i = 0; i < c->pt->framesize; i++) {
    /* Keep one class per slot. Prefer FP if both might be needed. */
    if (!w[i] || (base && c->weight[i])) continue;
    j = n;
    if (n == nr && w[i] <= w[top[n-1]]) continue;
    while (j > 0 && w[top[j-1]] < w[i]) {
      if (j < nr) top[j] = top[j-1];
      j--;
    }
    top[j] = (uint8_t)i;
    if (n < nr) n++;
  }
  if (from) {
    for (r = base; r < base+nr; r++) {
      if (from->regout & (1u << r)) {
	for (i = 0; i < n; i++)
	  if (top[i] == from->slots[r]) bbv_assign(c, r, top[i]);
      }
    }
  }
  for (i = 0; i < n; i++) {
    r = top[i];
    if (r < nr && v->slots[base+r] == NO_REG && !c->reg[r])
      bbv_assign(c, base+r, r);
  }
  for (i = 0, r = base; i < n; i++) {
    if (!c->reg[top[i]]) {
      while (v->slots[r] != NO_REG) r++;
      bbv_assign(c, r, top[i]);
    }
  }
  return n;
}

static void bbv_allocate(BBVCompiler *c, const BBVVersion *from)
{
  BBVVersion *v = c->v;
  unsigned i;
  memset(v->slots, NO_REG, sizeof(v->slots));
  for (i = 0; i < v->nins; i++) bbv_weights(c, &c->ir[i]);
  v->nreg = (uint8_t)bbv_rank(c, from, c->weight, 0, BBV_NFP);
  bbv_invariants(c);
#if BBV_NGP
  if (from) {
    for (i = BBV_NFP; i < BBV_NREG; i++) {
      if (from->regout & (1u << i)) {
	BCReg slot = from->slots[i];
	if (v->in[slot] == BBV_INT)
	  c->iweight[slot] += (from->pending & (1u << i)) ? 5 : 2;
      }
    }
  }
  v->ngp = (uint8_t)bbv_rank(c, from, c->iweight, BBV_NFP, BBV_NGP);
  v->nreg += v->ngp;
#endif
  /* Carried but untouched values need preloads too. A written slot can
  ** never be mistaken for a carried one, even when both types match. */
  for (i = 0; i < v->ncarry; i++)
    v->regin |= (BBVRegSet)bbv_mask(c, c->carry[i]);
  v->regout = v->regin;
  for (i = 0; i < BBV_NREG; i++) {
    BCReg slot = v->slots[i];
    if (slot >= c->level) continue;
    c->live |= (BBVRegSet)(1u << i);
    if (slot == c->accum || (from && (from->pending & (1u << i)) &&
			     slot == from->slots[i]))
      c->forward |= (BBVRegSet)(1u << i);
  }
}

static int bbv_regs_match(const BBVVersion *from, const BBVVersion *v)
{
  unsigned r;
  if (v->nkreg || (v->regin & ~from->regout)) return 0;
  for (r = 0; r < BBV_NREG; r++)
    if ((v->regin & (1u << r)) && from->slots[r] != v->slots[r])
      return 0;
  return 1;
}

/* Discard a superseded value. A previous dirty definition needs no
** writeback on the main path. Its guard exits retain their own maps. */
static void bbv_kill(BBVCompiler *c, BCReg slot)
{
  unsigned mask = bbv_mask(c, slot);
  if (c->dirty & mask) c->v->nelide++;
  c->dirty &= ~mask;
  c->written |= mask;
  c->v->regout &= ~mask;
}

#define bbv_isgp(c, slot) (BBV_NGP && (c)->reg[slot] > BBV_NFP)

/* A typed input can be preloaded once. Reload a slot defined by an
** earlier operation in this block only if its register is invalid. */
static int bbv_reload(BBVCompiler *c, BCReg slot, uint8_t t)
{
  BBVVersion *v = c->v;
  unsigned mask = bbv_mask(c, slot);
  if (v->regout & mask) return 0;
  v->regout |= mask;
  if (!(c->written & mask) && v->in[slot] == t) {
    v->regin |= mask;
    return 0;
  }
  return 1;
}

static void bbv_writeback(BBVCompiler *c, unsigned mask);

static unsigned bbv_bitcount(unsigned m)
{
  unsigned n = 0;
  for (; m; m &= m-1) n++;
  return n;
}

static void bbv_sync(BBVCompiler *c, unsigned mask)
{
  c->stackreq |= mask & ~c->written;
  if (mask & c->dirty) {
    bbv_writeback(c, mask & c->dirty);
    c->dirty &= ~mask;
  }
}

/* A self-edge can retain valid live-ins that no instruction has needed
** from memory before redefining them. On the very first iteration those
** same registers contain the preloaded entry values. */
static int bbv_edge(BBVCompiler *c, const BCIns *pc)
{
  BBVVersion *v = c->v;
  if (pc == c->start && bbv_implies(v, v, c->pt->framesize) &&
      !(v->regin & ~v->regout)) {
    v->self++;
    v->loopregs = c->dirty & (v->regin | c->firstdef) & ~c->stackreq;
    /* A write-first temporary needs its unmodified entry bits only for a
    ** poll or guard before the first definition. Preload once and carry
    ** its previous value over the backedge for precise recovery. */
    v->regin |= v->loopregs;
    bbv_writeback(c, c->dirty & ~v->loopregs);
    return 1;
  }
  /* A fully linked successor may consume dirty registers if no use
  ** requires a frame load before the first write. Untouched pass-through
  ** values remain pending on both successor edges. The slow link writes
  ** them back before guard chains, the resolver or the interpreter. */
  v->accept = v->regin & (c->written | c->forward) & ~c->stackreq;
  v->pending = (c->dirty | (v->accept & ~c->written)) & c->live;
  bbv_writeback(c, c->dirty & ~v->pending);
  return 0;
}

static unsigned bbv_restore(const BBVCompiler *c, unsigned i)
{
  return c->exits[i].dirty |
	 ((c->v->loopregs | c->v->accept) & ~c->exits[i].written);
}

#endif
