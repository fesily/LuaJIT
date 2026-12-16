/*
** String scanning.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_STRSCAN_H
#define _LJ_STRSCAN_H

#include "lj_obj.h"

/* Options for accepted/returned formats. */
#define STRSCAN_OPT_TOINT	0x01  /* Convert to int32_t, if possible. */
#define STRSCAN_OPT_TONUM	0x02  /* Always convert to double. */
#define STRSCAN_OPT_IMAG	0x04
#define STRSCAN_OPT_LL		0x08
#define STRSCAN_OPT_C		0x10

/* Returned format. */
typedef enum {
  STRSCAN_ERROR,
  STRSCAN_NUM, STRSCAN_IMAG,
  STRSCAN_INT, STRSCAN_U32, STRSCAN_I64, STRSCAN_U64,
} StrScanFmt;

LJ_FUNC StrScanFmt lj_strscan_scan(const uint8_t *p, MSize len, TValue *o,
				   uint32_t opt);
LJ_FUNC int LJ_FASTCALL lj_strscan_num(GCstr *str, TValue *o);
#if LJ_DUALNUM
LJ_FUNC int LJ_FASTCALL lj_strscan_number(GCstr *str, TValue *o);
#else
#define lj_strscan_number(s, o)		lj_strscan_num((s), (o))
#endif

/* Check for number or convert string to number/int in-place (!). */
static LJ_AINLINE int lj_strscan_numberobj(TValue *o)
{
  return tvisnumber(o) || (tvisstr(o) && lj_strscan_number(strV(o), o));
}

#ifdef STARVEJIT
LJ_FUNC void sj_strscan_apply_msvcr90(const char *s, MSize len, TValue *o);
LJ_FUNC int LJ_FASTCALL lj_strscan_num_msvcr90(GCstr *str, TValue *o);

static LJ_AINLINE int lj_strscan_numL(lua_State *L, GCstr *str, TValue *o)
{
  if (!lj_strscan_num(str, o))
    return 0;
  if (LJ_UNLIKELY(G(L)->sj_msvcr90_strtod))
    sj_strscan_apply_msvcr90(strdata(str), str->len, o);
  return 1;
}

static LJ_AINLINE int lj_strscan_numberobjL(lua_State *L, TValue *o)
{
  if (tvisnumber(o))
    return 1;
  if (tvisstr(o)) {
    GCstr *s = strV(o);
    if (!lj_strscan_number(s, o))
      return 0;
    if (LJ_UNLIKELY(G(L)->sj_msvcr90_strtod && tvisnum(o)))
      sj_strscan_apply_msvcr90(strdata(s), s->len, o);
    return 1;
  }
  return 0;
}
#else
#define lj_strscan_numL(L, str, o)	lj_strscan_num((str), (o))
#define lj_strscan_numberobjL(L, o)	lj_strscan_numberobj((o))
#endif

#endif
