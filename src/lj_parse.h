/*
** Lua parser (source code -> bytecode).
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
*/

#ifndef _LJ_PARSE_H
#define _LJ_PARSE_H

#include "lj_obj.h"
#include "lj_lex.h"

LJ_FUNC GCproto *lj_parse(LexState *ls);
LJ_FUNC GCstr *lj_parse_keepstr(LexState *ls, const char *str, size_t l);
#if LJ_HASFFI
LJ_FUNC void lj_parse_keepcdata(LexState *ls, TValue *tv, GCcdata *cd);
#endif
#ifdef STARVEJIT
LJ_FUNC void sj_parse_cleanup_wide_jmps(LexState *ls);
LJ_FUNC int sj_relax_wide_jmps(const BCIns *bc_in, const BCLine *lines_in,
			       const int32_t *tgt_in, uint32_t nbc,
			       uint8_t framesize,
			       BCIns **bc_out, BCLine **lines_out,
			       uint32_t *nbc_out, uint32_t **orig_to_new_out);
#endif
#ifdef SJ_VERIFIER
LJ_FUNC void sj_bc_verify_proto(const GCproto *pt, const char *origin);
LJ_FUNC int sj_bc_verify_proto_check(const GCproto *pt, int nonfatal);
#endif

#endif
