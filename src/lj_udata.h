/*
** Userdata handling.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_UDATA_H
#define _LJ_UDATA_H

#include "lj_obj.h"

#if LJ_OPT_UDATA_BITMAP
/* Inbound links allow unlinking without walking past the survivors. */
typedef struct UDBlock {
  struct UDBlock *older;
  uint64_t active;	/* Registered until first separation. */
  uint64_t pending;	/* Cleared by normal marking. */
  uint32_t top;		/* Append only, preserving allocation order. */
  GCRef *link[64];
} UDBlock;

LJ_STATIC_ASSERT(sizeof(GCudata) == 48);

static LJ_AINLINE void lj_udata_relink(GCRef *p)
{
  if (gcref(*p)) {
    GCudata *ud = gco2ud(gcref(*p));
    UDBlock *b = mref(ud->udblock, UDBlock);
    if (b) b->link[ud->udslot] = p;
  }
}
#endif

LJ_FUNC GCudata *lj_udata_new(lua_State *L, MSize sz, GCtab *env);
LJ_FUNC void LJ_FASTCALL lj_udata_free(global_State *g, GCudata *ud);
#if LJ_64
LJ_FUNC void * LJ_FASTCALL lj_lightud_intern(lua_State *L, void *p);
#endif

#endif
