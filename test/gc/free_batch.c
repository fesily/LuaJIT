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

int main(void)
{
  check_run(0);
  check_run(1);
  return 0;
}
