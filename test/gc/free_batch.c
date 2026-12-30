/* Test dlmalloc boundaries directly against a matching static build:
** cc -Isrc -DLJ_OPT_FREE_BATCH=1 test/gc/free_batch.c src/libluajit.a -lm -ldl
*/
#include "lj_alloc.c"
#include <assert.h>

static void check_run(int reverse)
{
  PRNGState rs;
  mstate m;
  void *buf[120], *left, *right;
  mchunkptr first;
  unsigned i;
  lj_prng_seed_fixed(&rs);
  m = (mstate)lj_alloc_create(&rs);
  assert(m);
  lj_alloc_setprng(m, &rs);
  left = lj_alloc_f(m, NULL, 0, 64);
  for (i = 0; i < 120; i++)
    buf[reverse ? 119-i : i] = lj_alloc_f(m, NULL, 0, 384);
  right = lj_alloc_f(m, NULL, 0, 64);
  memset(left, 42, 64);
  memset(right, 73, 64);
  first = next_chunk(mem2chunk(left));
  assert(first == mem2chunk(buf[reverse ? 119 : 0]));
  lj_alloc_free_batch(m, buf, 120);
  /* A single large-bin insertion, bounded by two live chunks. */
  assert(m->release_checks == MAX_RELEASE_CHECK_RATE-1);
  assert(!cinuse(first) && next_chunk(first) == mem2chunk(right));
  assert(!pinuse(mem2chunk(right)));
  assert(mem2chunk(right)->prev_foot == chunksize(first));
  for (i = 0; i < 64; i++) {
    assert(((unsigned char *)left)[i] == 42);
    assert(((unsigned char *)right)[i] == 73);
  }
  buf[0] = right;
  buf[1] = lj_alloc_f(m, NULL, 0, 512*1024);
  buf[2] = left;
  assert(buf[1] && is_direct(mem2chunk(buf[1])));
  lj_alloc_free_batch(m, buf, 3);
  lj_alloc_destroy(m);
}

/* A coalesced run followed by a non-adjacent block (kept alive between the
** runs), then another run, then a single non-adjacent block. Checks that the
** outer loop restarts at the next entry after a run ends, and that each run
** is freed as one chunk bounded by the live neighbours. */
static void check_runs_then_gap(int reverse)
{
  PRNGState rs;
  mstate m;
  void *blk[9], *sep1, *sep2, *batch[8];
  mchunkptr c[9], s1, s2;
  unsigned i;
  lj_prng_seed_fixed(&rs);
  m = (mstate)lj_alloc_create(&rs);
  assert(m);
  lj_alloc_setprng(m, &rs);
  /* Address order: blk0 blk1 blk2 sep1 blk3 blk4 blk5 sep2 blk6 blk7 blk8 */
  for (i = 0; i < 3; i++) blk[i] = lj_alloc_f(m, NULL, 0, 384);
  sep1 = lj_alloc_f(m, NULL, 0, 64);
  for (i = 3; i < 6; i++) blk[i] = lj_alloc_f(m, NULL, 0, 384);
  sep2 = lj_alloc_f(m, NULL, 0, 64);
  for (i = 6; i < 9; i++) blk[i] = lj_alloc_f(m, NULL, 0, 384);
  memset(sep1, 42, 64);
  memset(sep2, 73, 64);
  for (i = 0; i < 9; i++) c[i] = mem2chunk(blk[i]);
  s1 = mem2chunk(sep1);
  s2 = mem2chunk(sep2);
  for (i = 1; i < 3; i++) assert(next_chunk(c[i-1]) == c[i]);
  assert(next_chunk(c[2]) == s1 && next_chunk(s1) == c[3]);
  for (i = 4; i < 6; i++) assert(next_chunk(c[i-1]) == c[i]);
  assert(next_chunk(c[5]) == s2 && next_chunk(s2) == c[6]);
  for (i = 7; i < 9; i++) assert(next_chunk(c[i-1]) == c[i]);

  /* Runs in address order, or each run reversed (runs still in order). */
  if (!reverse) {
    for (i = 0; i < 8; i++) batch[i] = blk[i];
  } else {
    batch[0] = blk[2]; batch[1] = blk[1]; batch[2] = blk[0];
    batch[3] = blk[5]; batch[4] = blk[4]; batch[5] = blk[3];
    batch[6] = blk[7]; batch[7] = blk[6];
  }
  lj_alloc_free_batch(m, batch, 8);
  /* Three frees: [blk0..blk2], [blk3..blk5], [blk6..blk7]. */
  assert(m->release_checks == MAX_RELEASE_CHECK_RATE-3);
  assert(!cinuse(c[0]) && next_chunk(c[0]) == s1);
  assert(chunksize(c[0]) == (size_t)((char *)s1 - (char *)c[0]));
  assert(cinuse(s1) && !pinuse(s1) && s1->prev_foot == chunksize(c[0]));
  assert(!cinuse(c[3]) && next_chunk(c[3]) == s2);
  assert(chunksize(c[3]) == (size_t)((char *)s2 - (char *)c[3]));
  assert(cinuse(s2) && !pinuse(s2) && s2->prev_foot == chunksize(c[3]));
  assert(!cinuse(c[6]) && next_chunk(c[6]) == c[8]);
  assert(cinuse(c[8]) && !pinuse(c[8]));
  assert(chunksize(c[6]) == (size_t)((char *)c[8] - (char *)c[6]));
  for (i = 0; i < 64; i++) {
    assert(((unsigned char *)sep1)[i] == 42);
    assert(((unsigned char *)sep2)[i] == 73);
  }
  lj_alloc_destroy(m);
}

int main(void)
{
  check_run(0);
  check_run(1);
  check_runs_then_gap(0);
  check_runs_then_gap(1);
  return 0;
}
