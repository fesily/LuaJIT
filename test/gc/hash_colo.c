/* Build from the repository root against a matching static library:
** cc -Isrc -DLJ_OPT_HASH_COLO=1 test/gc/hash_colo.c src/libluajit.a -lm -ldl
** Pass the same -DLJ_OPT_HASH_COLO_MAX=4/8/16 as the library, if overridden.
*/
#include <assert.h>
#include "lj_obj.h"
#include "lj_tab.h"
#include "lauxlib.h"

int main(void)
{
  lua_State *L = luaL_newstate();
  unsigned a, h;
  assert(L);
  lua_gc(L, LUA_GCSTOP, 0);
  for (a = 0; a <= LJ_MAX_COLOSIZE+1; a++) {
    for (h = 0; h <= 6; h++) {
      GCSize before = G(L)->gc.total;
      GCtab *t = lj_tab_new(L, a, h);
      unsigned nodes = h ? 1u << h : 0;
      unsigned hc = nodes >= 2 && nodes <= LJ_OPT_HASH_COLO_MAX ? nodes : 0;
      assert(G(L)->gc.total - before ==
             sizetabcolo(a) + nodes*sizeof(Node));
      assert(t->hcolo == hc);
      if (hc) {
        Node *p = noderef(t->node);
        assert((char *)p == (char *)t +
               sizetabcolo(a <= LJ_MAX_COLOSIZE ? a : 0));
        assert(getfreetop(t, p) == p+hc);
        lj_tab_resize(L, t, 64, 5);
        assert(t->hcolo == hc && noderef(t->node) != p);
        lj_tab_resize(L, t, 0, h);
        assert(noderef(t->node) != p);
      }
    }
  }
  lua_gc(L, LUA_GCCOLLECT, 0);
  lua_close(L);
  return 0;
}
