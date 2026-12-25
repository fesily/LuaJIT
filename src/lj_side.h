/* One vertex per 32-bit lane. Register r occupies lanes 2*r and 2*r+1.
** Parent spill locations are expressed relative to the final SP. */
#define SIDE_N (SIDE_MEM+256)
#define SIDE_HALF 0x8000

/* A bounded ready queue represented as a two-level bit set. */
#define SIDE_SAVE 0x4000
#define SIDE_TMP 0x2000
#define SIDE_ZEXT 0x1000
#define SIDE_ID 0x0fff
LJ_STATIC_ASSERT(SIDE_N%32 == 0 && SIDE_N <= 32*32);
LJ_STATIC_ASSERT(SPOFS_TMP == 0 && SPS_FIRST >= 2);
typedef struct {
  uint16_t from[SIDE_N], readers[SIDE_N], order[2*SIDE_N+16];
  IRRef1 owner[SIDE_N];
  uint32_t active[SIDE_N/32], ready[SIDE_N/32], groups, zext;
  unsigned count;
} SidePlan;

static void side_transfer(ASMState *as, IRIns *ir, unsigned s, unsigned d,
                          int partial)
{
  if (partial || (s >= SIDE_MEM && d >= SIDE_MEM))
    emit_side_copy(as, ir, s, d, partial);
  else if (s >= SIDE_MEM) emit_spload(as, ir, d/2, SIDE_OFS(s));
  else if (d >= SIDE_MEM) emit_spstore(as, ir, s/2, SIDE_OFS(d));
  else emit_movrr(as, ir, d/2, s/2);
  checkmclim(as);
}

static void side_emit(ASMState *as, SidePlan *p, unsigned op)
{
  unsigned d = op & SIDE_ID, s = p->from[d] & SIDE_ID;
  IRIns *ir = IR(p->owner[d]);
  unsigned tmp;
  if (op & SIDE_ZEXT) {
    emit_movrr(as, ir, d/2, d/2);
    checkmclim(as);
    return;
  }
  tmp = SIDE_MEM + (irt_is64(ir->t) ? (s&1) : 0);
  if (op & SIDE_SAVE) d = tmp;
  else if (p->from[d] & SIDE_TMP) s = tmp;
  side_transfer(as, ir, s, d, op & SIDE_HALF);
}

#define SIDE_BIT(d) (1u << ((d)&31))
static void side_release(SidePlan *p, unsigned s)
{
  if (s < SIDE_N && --p->readers[s] == 0) {
    if ((s & 1) && s < 2*RID_MIN_FPR && (p->zext & (1u << (s>>1)))) {
      p->zext &= ~(1u << (s>>1));
      p->order[p->count++] = (uint16_t)((s-1) | SIDE_ZEXT);
    }
    if (p->active[s>>5] & SIDE_BIT(s)) {
      p->ready[s>>5] |= SIDE_BIT(s);
      p->groups |= 1u << (s>>5);
    }
  }
}

static void side_plan(ASMState *as, SidePlan *p, unsigned end)
{
  unsigned i, next = 0;
  for (i = 0; i*32 < end; i++) {
    uint32_t mask = p->active[i], ready = 0;
    while (mask) {
      unsigned b = lj_ffs(mask);
      if (!p->readers[i*32+b]) ready |= 1u<<b;
      mask &= mask-1;
    }
    p->ready[i] = ready;
    if (ready) p->groups |= 1u<<i;
  }
  for (;;) {
    while (p->groups) {
      unsigned g = lj_ffs(p->groups);
      unsigned d = 32*g + lj_ffs(p->ready[g]), raw = p->from[d];
      IRRef ref = p->owner[d];
      int wide = irt_is64(IR(ref)->t);
      int both = wide && (p->ready[g] & SIDE_BIT(d^1)) &&
                 p->owner[d^1] == ref && p->from[d^1] == (raw^1);
      int partial = wide ? !both : (d < SIDE_MEM && p->readers[d+1]);
      unsigned s = raw & SIDE_TMP ? SIDE_MEM + (wide ? (raw&1) : 0) : raw;
      uint32_t bits = SIDE_BIT(d)*(both ? 3u : 1u);
      p->order[p->count++] = (uint16_t)(d | (partial ? SIDE_HALF : 0));
      if (!wide && partial && d < 2*RID_MIN_FPR)
        p->zext |= 1u << (d>>1);
      p->ready[g] &= ~bits;
      p->active[g] &= ~bits;
      if (!p->ready[g]) p->groups &= ~(1u<<g);
      side_release(p, s);
      if (both) side_release(p, s+1);
    }
    while (next*32 < end && !p->active[next]) next++;
    if (next*32 >= end) break;
    /* With no ready destination every remaining lane has a reader.
    ** There are as many reads as destinations, hence exactly one each.
    ** Only disjoint cycles remain. Save one source and drain its cycle
    ** before reusing the reserved pair of lanes at SPOFS_TMP. */
    {
      unsigned d = next*32 + lj_ffs(p->active[next]), s = p->from[d], tmp = SIDE_MEM;
      IRRef ref = p->owner[d];
      int wide = irt_is64(IR(ref)->t);
      int both = wide && (p->active[next] & SIDE_BIT(d^1)) &&
                 p->owner[d^1] == ref && p->from[d^1] == (s^1);
      lj_assertA(!p->readers[tmp] && !p->readers[tmp+1], "cycle temp live");
      if (both) { d &= ~1u; s &= ~1u; }
      else if (wide) tmp += (s&1);
      p->order[p->count++] = (uint16_t)(d | SIDE_SAVE | (wide && !both ? SIDE_HALF : 0));
      p->from[d] |= SIDE_TMP;
      p->readers[tmp]++;
      side_release(p, s);
      if (both) {
        p->from[d+1] |= SIDE_TMP;
        p->readers[tmp+1]++;
        side_release(p, s+1);
      }
    }
  }
  lj_assertA(!p->zext, "unreleased partial gpr zext");
  while (p->count) side_emit(as, p, p->order[--p->count]);
}

/* Expand lanes only when the natural emission order is unsafe. The
** list of destinations is consumed before order[] gets reused. */
static LJ_NOINLINE void side_queue(ASMState *as, SidePlan *p, unsigned n,
                                   unsigned end)
{
  unsigned i;
  memset(p->active, 0, sizeof(p->active));
  memset(p->readers, 0, sizeof(p->readers));
  p->groups = p->zext = p->count = 0;
  for (i = 0; i < n; i++) {
    unsigned d = p->order[i], s = p->from[d], j;
    IRRef ref = p->owner[d];
    unsigned width = irt_is64(IR(ref)->t) ? 2 : 1;
    for (j = 0; j < width; j++) {
      if (p->active[(d+j)>>5] & SIDE_BIT(d+j))
        lj_trace_err(as->J, LJ_TRERR_NYICOAL);
      p->active[(d+j)>>5] |= SIDE_BIT(d+j);
      p->owner[d+j] = (IRRef1)ref;
      p->from[d+j] = (uint16_t)(s+j);
      if (s+j < SIDE_N) p->readers[s+j]++;
    }
  }
  side_plan(as, p, end);
}
