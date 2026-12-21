/* cc -std=c99 -O2 test/test_side_moves.c -o moves && ./moves
** Exercise the actual scheduler with a scalar model of backward emission.
** This forces cycles independently of register allocation heuristics. */
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#define SIDE_MEM 64
#define SIDE_OFS(s) (s)
#define SPS_FIRST 2
#define SPOFS_TMP 0
#define LJ_STATIC_ASSERT(x)
#define LJ_NOINLINE
#define lj_ffs __builtin_ctz
#define lj_assertA(c,m) assert(c)
#define lj_trace_err(j,e) abort()
#define checkmclim(as) ((void)0)
typedef uint16_t IRRef1;
typedef unsigned IRRef;
typedef struct { unsigned t; } IRIns;
typedef struct {
  IRIns ir[16];
  unsigned moves[64][3], n;
} ASMState;
#define IR(i) (&as->ir[i])
#define irt_is64(t) (t)

static void emit_side_copy(ASMState *as, IRIns *ir, unsigned s, unsigned d,
                           int partial)
{
  unsigned *op;
  assert(as->n < 64);
  op = as->moves[as->n++];
  op[0] = s;
  op[1] = d;
  op[2] = !partial && irt_is64(ir->t);
}
#define emit_spload(a,i,r,s) emit_side_copy(a,i,s,2*(r),0)
#define emit_spstore(a,i,r,d) emit_side_copy(a,i,2*(r),d,0)
#define emit_movrr(a,i,d,s) emit_side_copy(a,i,2*(s),2*(d),0)
#include "../src/lj_side.h"

int main(void)
{
  /* Swap a double with two 32-bit spills in reverse order, then rotate
  ** three registers and swap a register with a spill. Include fan-out. */
  static const unsigned moves[][3] = {
    {66, 68, 1}, {69, 66, 0}, {68, 67, 0},
    {2, 4, 1}, {4, 6, 1}, {6, 2, 1}, {2, 72, 1},
    {8, 70, 1}, {70, 8, 1}, {74, 0, 1}, {0, 74, 0}, {75, 76, 0}
  };
  ASMState vm = {0};
  SidePlan plan = {0};
  unsigned i, n = sizeof(moves)/sizeof(moves[0]), state[SIDE_N];
  for (i = 0; i < SIDE_N; i++) state[i] = i;
  for (i = 0; i < n; i++) {
    unsigned d = moves[i][1];
    plan.order[i] = d;
    plan.from[d] = moves[i][0];
    plan.owner[d] = i;
    vm.ir[i].t = moves[i][2];
  }
  side_queue(&vm, &plan, n, SIDE_N);
  while (vm.n) {
    unsigned *op = vm.moves[--vm.n], s = op[0], d = op[1];
    state[d] = state[s];
    if (op[2]) state[d+1] = state[s+1];
  }
  for (i = 0; i < n; i++) {
    assert(state[moves[i][1]] == moves[i][0]);
    if (moves[i][2]) assert(state[moves[i][1]+1] == moves[i][0]+1);
  }
  return 0;
}
