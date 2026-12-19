/* Page policy for StarveJIT's anonymous Linux pools. */
#ifndef SJ_PAGE_POLICY_H
#define SJ_PAGE_POLICY_H
#if defined(STARVEJIT) && LJ_TARGET_LINUX
#include <stdlib.h>
#include <sys/mman.h>

/* First use can be in the middle of a frame. An aligned THP fault can
** synchronously compact fragmented memory even when free RAM is plentiful.
** Retain the eager pools only for explicit comparison on managed hosts. */
static LJ_AINLINE int sj_eager_thp(void)
{
  const char *v = getenv("STARVEJIT_EAGER_THP");
  return v && v[0] == '1' && v[1] == '\0';
}

static LJ_AINLINE void sj_base_pages(void *addr, size_t bytes)
{
#ifdef MADV_NOHUGEPAGE
  (void)madvise(addr, bytes, MADV_NOHUGEPAGE);
#else
  (void)addr;
  (void)bytes;
#endif
}
#endif
#endif
