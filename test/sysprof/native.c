/* Keep two real C frames above the JIT caller while the timer fires. */
static __attribute__((noinline)) int leaf(int n)
{
  volatile int x = n;
  int i;
  for (i = 0; i < 4096; i++) x += i;
  return x;
}

int native_work(int n)
{
  return leaf(n) + 1;
}
