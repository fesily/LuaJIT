/* ========================================================================
** PR-4: Standard PUC-Rio Lua 5.1 (\x1bLuaQ) bytecode emitter (string.dump)
** ======================================================================== */

#define L51_PACK_ABC(op, a, b, c) \
  (((uint32_t)(op) & 0x3fu) | (((uint32_t)(a) & 0xffu) << 6) | \
   (((uint32_t)(c) & 0x1ffu) << 14) | (((uint32_t)(b) & 0x1ffu) << 23))
#define L51_PACK_ABx(op, a, bx) \
  (((uint32_t)(op) & 0x3fu) | (((uint32_t)(a) & 0xffu) << 6) | \
   (((uint32_t)(bx) & 0x3ffffu) << 14))
#define L51_PACK_AsBx(op, a, sbx) \
  L51_PACK_ABx((op), (a), (uint32_t)((int32_t)(sbx) + 131071))

typedef struct DumpBuf {
  uint8_t *buf;
  size_t len;
  size_t cap;
  int oom;
} DumpBuf;

static void db_write(DumpBuf *D, const void *src, size_t n)
{
  if (D->oom || n == 0) return;
  if (D->len + n > D->cap) {
    size_t ncap = D->cap ? D->cap * 2 : 256;
    while (ncap < D->len + n) ncap *= 2;
    {
      uint8_t *nb = (uint8_t *)realloc(D->buf, ncap);
      if (!nb) { D->oom = 1; return; }
      D->buf = nb;
      D->cap = ncap;
    }
  }
  memcpy(D->buf + D->len, src, n);
  D->len += n;
}

static void db_byte(DumpBuf *D, uint8_t v) { db_write(D, &v, 1); }
static void db_int(DumpBuf *D, int32_t v) { db_write(D, &v, 4); }
static void db_u32(DumpBuf *D, uint32_t v) { db_write(D, &v, 4); }
static void db_sizet(DumpBuf *D, size_t v) { db_write(D, &v, sizeof(size_t)); }
static void db_num(DumpBuf *D, lua_Number v) { db_write(D, &v, sizeof(lua_Number)); }

static void db_str(DumpBuf *D, const char *s, size_t len)
{
  if (!s) {
    db_sizet(D, 0);
  } else {
    db_sizet(D, len + 1);
    if (len) db_write(D, s, len);
    db_byte(D, 0);
  }
}

static uint32_t l51_int2fb(uint32_t x)
{
  uint32_t e = 0;
  while (x >= 16) {
    x = (x + 1) >> 1;
    e++;
  }
  if (x < 8) return x;
  return ((e + 1) << 3) | (x - 8);
}

typedef struct RevFixup {
  uint32_t pc51;
  uint32_t tgt_lj;  /* Target LuaJIT pc (1..sizebc-1, or sizebc for end). */
  int is_forprep;   /* If 1, jump to target's FORLOOP (tgt_lj - 1). */
} RevFixup;

typedef struct RevCtx {
  lua_State *L;
  GCproto *pt;
  int strip;
  int err;
  uint32_t *code;
  int32_t *lines;
  uint32_t ncode, capcode;
  L51Const *k;
  uint32_t nk, capk;
  uint32_t *khash;
  uint32_t khash_mask;
  GCproto **children;
  uint32_t nchildren, capchildren;
  RevFixup *fixups;
  uint32_t nfixups, capfixups;
  uint32_t *pcmap; /* lj_pc (0..sizebc) -> pc51 */
  uint32_t tmp0, tmp1, tmp2, tmp3;
  uint32_t maxstack;
} RevCtx;

static void rev_free(RevCtx *C)
{
  free(C->code);
  free(C->lines);
  free(C->k);
  free(C->khash);
  free(C->children);
  free(C->fixups);
  free(C->pcmap);
}

static uint32_t rev_emit(RevCtx *C, uint32_t ins, int32_t line)
{
  uint32_t ra;
  if (C->err) return 0;
  ra = L51_GET_A(ins);
  if (ra >= C->tmp0 && ra + 1u > C->maxstack)
    C->maxstack = ra + 1u;
  if (C->ncode >= C->capcode) {
    uint32_t ncap = C->capcode ? C->capcode * 2 : 64;
    uint32_t *nc = (uint32_t *)realloc(C->code, ncap * sizeof(uint32_t));
    int32_t *nl = (int32_t *)realloc(C->lines, ncap * sizeof(int32_t));
    if (!nc || !nl) { C->err = 1; free(nc); free(nl); return 0; }
    C->code = nc; C->lines = nl; C->capcode = ncap;
  }
  C->code[C->ncode] = ins;
  C->lines[C->ncode] = line;
  return C->ncode++;
}

static void rev_fixup(RevCtx *C, uint32_t pc51, uint32_t tgt_lj, int is_forprep)
{
  if (C->err) return;
  if (C->nfixups >= C->capfixups) {
    uint32_t ncap = C->capfixups ? C->capfixups * 2 : 32;
    RevFixup *nf = (RevFixup *)realloc(C->fixups, ncap * sizeof(RevFixup));
    if (!nf) { C->err = 1; return; }
    C->fixups = nf; C->capfixups = ncap;
  }
  C->fixups[C->nfixups].pc51 = pc51;
  C->fixups[C->nfixups].tgt_lj = tgt_lj;
  C->fixups[C->nfixups].is_forprep = is_forprep;
  C->nfixups++;
}

static uint32_t rev_khash_val(L51Const kc)
{
  uint64_t h = (uint64_t)kc.type + 1u;
  if (kc.type == L51_TBOOLEAN) {
    h ^= (uint64_t)kc.bval << 8;
  } else if (kc.type == L51_TNUMBER) {
    uint64_t bits = 0;
    memcpy(&bits, &kc.nval, sizeof(lua_Number));
    h ^= bits;
  } else if (kc.type == L51_TSTRING) {
    h ^= (uintptr_t)kc.sval;
  }
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  return (uint32_t)h;
}

static int rev_k_eq(const L51Const *a, const L51Const *b)
{
  if (a->type != b->type) return 0;
  if (a->type == L51_TNIL) return 1;
  if (a->type == L51_TBOOLEAN) return a->bval == b->bval;
  if (a->type == L51_TNUMBER)
    return memcmp(&a->nval, &b->nval, sizeof(lua_Number)) == 0;
  if (a->type == L51_TSTRING) return a->sval == b->sval;
  return 0;
}

static int rev_khash_grow(RevCtx *C, uint32_t nsize)
{
  uint32_t *nh = (uint32_t *)calloc(nsize, sizeof(uint32_t));
  uint32_t mask = nsize - 1u;
  uint32_t i;
  if (!nh) { C->err = 1; return 0; }
  for (i = 0; i < C->nk; i++) {
    uint32_t pos = rev_khash_val(C->k[i]) & mask;
    while (nh[pos]) pos = (pos + 1u) & mask;
    nh[pos] = i + 1u;
  }
  free(C->khash);
  C->khash = nh;
  C->khash_mask = mask;
  return 1;
}

static uint32_t rev_add_k(RevCtx *C, L51Const kc)
{
  uint32_t h, pos;
  if (C->err) return 0;
  if (!C->khash) {
    if (!rev_khash_grow(C, 64)) return 0;
  }
  h = rev_khash_val(kc);
  pos = h & C->khash_mask;
  while (C->khash[pos]) {
    uint32_t idx = C->khash[pos] - 1u;
    if (rev_k_eq(&C->k[idx], &kc)) return idx;
    pos = (pos + 1u) & C->khash_mask;
  }
  if (C->nk >= 262144) { C->err = 1; return 0; }
  if (C->nk >= C->capk) {
    uint32_t ncap = C->capk ? C->capk * 2 : 32;
    L51Const *nk = (L51Const *)realloc(C->k, ncap * sizeof(L51Const));
    if (!nk) { C->err = 1; return 0; }
    C->k = nk; C->capk = ncap;
  }
  if ((C->nk + 1u) * 2u > C->khash_mask + 1u) {
    if (!rev_khash_grow(C, (C->khash_mask + 1u) * 2u)) return 0;
    pos = h & C->khash_mask;
    while (C->khash[pos]) pos = (pos + 1u) & C->khash_mask;
  }
  C->k[C->nk] = kc;
  C->khash[pos] = C->nk + 1u;
  return C->nk++;
}

static uint32_t rev_kstr(RevCtx *C, GCstr *s)
{
  L51Const kc;
  kc.type = L51_TSTRING; kc.bval = 0; kc.nval = 0; kc.sval = s;
  return rev_add_k(C, kc);
}

static uint32_t rev_knum(RevCtx *C, lua_Number n)
{
  L51Const kc;
  kc.type = L51_TNUMBER; kc.bval = 0; kc.nval = n; kc.sval = NULL;
  return rev_add_k(C, kc);
}

static uint32_t rev_ktv(RevCtx *C, cTValue *tv)
{
  L51Const kc;
  memset(&kc, 0, sizeof(kc));
  if (tvisnil(tv)) kc.type = L51_TNIL;
  else if (tvisbool(tv)) { kc.type = L51_TBOOLEAN; kc.bval = boolV(tv); }
  else if (tvisnum(tv)) { kc.type = L51_TNUMBER; kc.nval = numV(tv); }
  else if (tvisint(tv)) { kc.type = L51_TNUMBER; kc.nval = (lua_Number)intV(tv); }
  else if (tvisstr(tv)) { kc.type = L51_TSTRING; kc.sval = strV(tv); }
  else { C->err = 1; return 0; }
  return rev_add_k(C, kc);
}

static uint32_t rev_rk_or_load(RevCtx *C, uint32_t kidx, uint32_t tmp, int32_t line)
{
  if (kidx < 256) return kidx | L51_BITRK;
  rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, tmp, kidx), line);
  return tmp;
}

static void rev_load_tv(RevCtx *C, uint32_t reg, cTValue *v, int32_t line)
{
  if (tvisnil(v)) {
    rev_emit(C, L51_PACK_ABC(L51_OP_LOADNIL, reg, reg, 0), line);
  } else if (tvisbool(v)) {
    rev_emit(C, L51_PACK_ABC(L51_OP_LOADBOOL, reg, boolV(v) ? 1 : 0, 0), line);
  } else {
    rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, reg, rev_ktv(C, v)), line);
  }
}

static void rev_load_num_tracked(RevCtx *C, uint32_t a, lua_Number n, int32_t line,
                                 uint8_t *reg_int_valid, lua_Number *reg_int,
                                 const uint8_t *reg_captured)
{
  int is_exact_int = (n != 0.0 && n > -4503599627370496.0 &&
                      n < 4503599627370496.0 && (lua_Number)(int64_t)n == n);
  int track_ok = (is_exact_int && !reg_captured[a]);
  int high_k = (C->nk >= 32768u || C->pt->sizekn + C->pt->sizekext >= 65536u);
  if (track_ok && high_k && reg_int_valid[a] && reg_int[a] + 1.0 == n) {
    uint32_t rk1 = rev_rk_or_load(C, rev_knum(C, 1.0), C->tmp0, line);
    rev_emit(C, L51_PACK_ABC(L51_OP_ADD, a, a, rk1), line);
    reg_int[a] = n;
    reg_int_valid[a] = 1;
    return;
  }
  if (is_exact_int && C->nk >= 240000u) {
    /* Constant-pool pressure fallback: synthesize exact integer via base-4096
    ** (2-limb up to 4096^2, 3-limb up to 4096^3) using reusable constants.
    */
    int neg = (n < 0.0);
    double an = neg ? -n : n;
    if (an < 16777216.0) {
      uint32_t u = (uint32_t)an;
      uint32_t hi = (u / 4096u) * 4096u;
      uint32_t lo = u % 4096u;
      rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, a, rev_knum(C, (lua_Number)hi)), line);
      if (lo != 0u) {
        uint32_t rlo = rev_rk_or_load(C, rev_knum(C, (lua_Number)lo), C->tmp0, line);
        rev_emit(C, L51_PACK_ABC(L51_OP_ADD, a, a, rlo), line);
      }
      if (neg) rev_emit(C, L51_PACK_ABC(L51_OP_UNM, a, a, 0), line);
      if (track_ok) { reg_int[a] = n; reg_int_valid[a] = 1; }
      else reg_int_valid[a] = 0;
      return;
    } else if (an < 68719476736.0) {
      uint64_t u = (uint64_t)an;
      uint32_t q2 = (uint32_t)(u / 16777216ULL);
      uint32_t rem = (uint32_t)(u % 16777216ULL);
      uint32_t hi = (rem / 4096u) * 4096u;
      uint32_t lo = rem % 4096u;
      uint32_t rk_base = rev_rk_or_load(C, rev_knum(C, 16777216.0), C->tmp0, line);
      rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, a, rev_knum(C, (lua_Number)q2)), line);
      rev_emit(C, L51_PACK_ABC(L51_OP_MUL, a, a, rk_base), line);
      if (hi != 0u) {
        uint32_t rhi = rev_rk_or_load(C, rev_knum(C, (lua_Number)hi), C->tmp0, line);
        rev_emit(C, L51_PACK_ABC(L51_OP_ADD, a, a, rhi), line);
      }
      if (lo != 0u) {
        uint32_t rlo = rev_rk_or_load(C, rev_knum(C, (lua_Number)lo), C->tmp0, line);
        rev_emit(C, L51_PACK_ABC(L51_OP_ADD, a, a, rlo), line);
      }
      if (neg) rev_emit(C, L51_PACK_ABC(L51_OP_UNM, a, a, 0), line);
      if (track_ok) { reg_int[a] = n; reg_int_valid[a] = 1; }
      else reg_int_valid[a] = 0;
      return;
    }
  }
  rev_emit(C, L51_PACK_ABx(L51_OP_LOADK, a, rev_knum(C, n)), line);
  if (track_ok) {
    reg_int[a] = n;
    reg_int_valid[a] = 1;
  } else {
    reg_int_valid[a] = 0;
  }
}

static uint32_t rev_add_child(RevCtx *C, GCproto *child)
{
  uint32_t i;
  for (i = 0; i < C->nchildren; i++)
    if (C->children[i] == child) return i;
  if (C->nchildren >= C->capchildren) {
    uint32_t ncap = C->capchildren ? C->capchildren * 2 : 8;
    GCproto **np = (GCproto **)realloc(C->children, ncap * sizeof(GCproto *));
    if (!np) { C->err = 1; return 0; }
    C->children = np; C->capchildren = ncap;
  }
  C->children[C->nchildren] = child;
  return C->nchildren++;
}

static int rev_dump_proto(lua_State *L, GCproto *pt, DumpBuf *D, int strip);

static int rev_dump_proto(lua_State *L, GCproto *pt, DumpBuf *D, int strip)
{
  if (pt->sj_luac51 && !strip) {
    const uint8_t *body = pt->sj_luac51->data + pt->sj_luac51_offset;
    size_t len = pt->sj_luac51_len, slen;
    memcpy(&slen, body, sizeof(slen));
    if (!slen) {
      /* The original parent supplied the source. Standalone dumps must
      ** carry it explicitly even after that parent has been collected. */
      GCstr *source = proto_chunkname(pt);
      slen = source->len + 1;
      db_write(D, &slen, sizeof(slen));
      db_write(D, strdata(source), slen);
      body += sizeof(slen);
      len -= sizeof(slen);
    }
    db_write(D, body, len);
    return D->oom ? 1 : 0;
  }

  {
    RevCtx C;
    MSize nbc = pt->sizebc;
    BCIns *insbuf;
    uint8_t *rev_shift;
    MSize pc;

    memset(&C, 0, sizeof(C));
    C.L = L;
    C.pt = pt;
    C.strip = strip;

    insbuf = (BCIns *)malloc(nbc * sizeof(BCIns));
    rev_shift = (uint8_t *)calloc(nbc + 1, 1);
    C.pcmap = (uint32_t *)calloc(nbc + 1, sizeof(uint32_t));
    if (!insbuf || !rev_shift || !C.pcmap) {
      free(insbuf); free(rev_shift); rev_free(&C);
      return 1;
    }

    /* Copy and unpatch any JIT-modified loop instructions. */
    memcpy(insbuf, proto_bc(pt), nbc * sizeof(BCIns));
#if LJ_HASJIT
    if ((pt->flags & PROTO_ILOOP) || pt->trace) {
      jit_State *J = L2J(L);
      for (pc = 1; pc < nbc; pc++) {
        BCOp op = bc_op(insbuf[pc]);
        if (op == BC_IFORL || op == BC_IITERL || op == BC_ILOOP || op == BC_JFORI) {
          setbc_op(&insbuf[pc], (BCOp)(op - BC_IFORL + BC_FORL));
          if (op == BC_JFORI) setbc_op(&insbuf[pc], BC_FORI);
        } else if (op == BC_JFORL || op == BC_JITERL || op == BC_JLOOP) {
          insbuf[pc] = traceref(J, bc_d(insbuf[pc]))->startins;
        }
      }
    }
#endif

    /* Identify MULTRES chains (skipping UCLO 0,0 before RET or CALLT).
    ** In PUC-Rio Lua 5.1 (ldebug.c:luaG_checkopenop), every MULTRES producer
    ** (CALL C=0 or VARARG B=0) MUST be immediately followed by its consumer
    ** (CALL B=0, TAILCALL B=0, RETURN B=0, SETLIST B=0) with ZERO instructions
    ** in between. We therefore emit all register-alignment MOVEs *before* the
    ** head of each MULTRES chain!
    */
    uint8_t *skip_uclo = (uint8_t *)calloc(nbc + 1, 1);
    uint8_t *mr_chain_head = (uint8_t *)calloc(nbc + 1, 1);
    uint8_t *mr_is_consumer = (uint8_t *)calloc(nbc + 1, 1);
    int32_t *mr_chain_next = (int32_t *)malloc((nbc + 1) * sizeof(int32_t));
    uint8_t *is_jtarget = (uint8_t *)calloc(nbc + 1, 1);
    uint8_t reg_int_valid[256];
    uint8_t reg_captured[256];
    lua_Number reg_int[256];
    if (!skip_uclo || !mr_chain_head || !mr_is_consumer || !mr_chain_next || !is_jtarget) {
      free(skip_uclo); free(mr_chain_head); free(mr_is_consumer);
      free(mr_chain_next); free(is_jtarget);
      free(insbuf); free(rev_shift); rev_free(&C);
      return 1;
    }
    for (pc = 0; pc <= nbc; pc++) mr_chain_next[pc] = -1;
    memset(reg_int_valid, 0, sizeof(reg_int_valid));
    memset(reg_captured, 0, sizeof(reg_captured));
    memset(reg_int, 0, sizeof(reg_int));
    if (pt->flags & PROTO_CHILD) {
      MSize kgc_i;
      for (kgc_i = 0; kgc_i < pt->sizekgc; kgc_i++) {
        GCobj *o = proto_kgc(pt, ~(ptrdiff_t)kgc_i);
        if (o->gch.gct == ~LJ_TPROTO) {
          GCproto *cpt = gco2pt(o);
          uint32_t u;
          for (u = 0; u < cpt->sizeuv; u++) {
            uint16_t uv = proto_uv(cpt)[u];
            if (uv & PROTO_UV_LOCAL)
              reg_captured[uv & 0xffu] = 1;
          }
        }
      }
    }

    for (pc = 1; pc < nbc; pc++) {
      BCIns ins = insbuf[pc];
      BCOp op = bc_op(ins);
      if (op <= BC_ISF) {
        if (pc + 2 <= nbc) is_jtarget[pc + 2] = 1;
      } else if (op == BC_JMP || op == BC_UCLO || op == BC_FORI ||
                 op == BC_FORL || op == BC_ITERL || op == BC_ISNEXT ||
                 op == BC_LOOP) {
        int32_t tgt = (int32_t)pc + 1 + bc_j(ins);
        if (tgt >= 0 && (MSize)tgt <= nbc) {
          if (is_jtarget[tgt] < 255) is_jtarget[tgt]++;
        }
      }
    }

    /* Inline PROTO_FIXUP_RETURN trampolines (BC_UCLO 0, +j -> RET/RETM/CALLT/CALLMT).
    ** In Lua 5.1, OP_RETURN and OP_TAILCALL implicitly close open upvalues, and
    ** luaG_checkopenop forbids OP_CLOSE/OP_JMP between a MULTRES producer and its
    ** consumer (BC_CALLMT / BC_RETM).
    */
    for (pc = 1; pc < nbc; pc++) {
      if (bc_op(insbuf[pc]) == BC_UCLO && bc_a(insbuf[pc]) == 0 && bc_j(insbuf[pc]) > 0) {
        MSize tgt = (MSize)((int32_t)pc + 1 + bc_j(insbuf[pc]));
        if (tgt < nbc && bc_isret_or_tail(bc_op(insbuf[tgt]))) {
          BCOp top = bc_op(insbuf[tgt]);
          insbuf[pc] = insbuf[tgt];
          if (is_jtarget[tgt] == 1 && tgt > 1 && bc_isret_or_tail(bc_op(insbuf[tgt - 1]))) {
            skip_uclo[tgt] = 1;
            if ((top == BC_CALLT || top == BC_CALLMT) && tgt + 1 < nbc &&
                bc_op(insbuf[tgt + 1]) == BC_RETM &&
                bc_a(insbuf[tgt + 1]) == bc_a(insbuf[tgt]) &&
                bc_d(insbuf[tgt + 1]) == 0 && is_jtarget[tgt + 1] == 0) {
              skip_uclo[tgt + 1] = 1;
            }
          }
        }
      }
    }

    for (pc = 1; pc + 1 < nbc; pc++) {
      if (bc_op(insbuf[pc]) == BC_UCLO && bc_a(insbuf[pc]) == 0 && bc_j(insbuf[pc]) == 0 &&
          bc_isret_or_tail(bc_op(insbuf[pc + 1]))) {
        skip_uclo[pc] = 1;
      }
    }

    /* Forward pass: link MULTRES producer -> consumer (skipping skip_uclo)
    ** and compute upward shift rev_shift[pc] for each consumer.
    */
    for (pc = 1; pc < nbc; pc++) {
      BCOp op = bc_op(insbuf[pc]);
      int is_mr_prod = ((op == BC_CALL && bc_b(insbuf[pc]) == 0) ||
                        (op == BC_CALLM && bc_b(insbuf[pc]) == 0) ||
                        (op == BC_VARG && bc_b(insbuf[pc]) == 0));
      if (is_mr_prod) {
        MSize next = pc + 1;
        while (next < nbc && skip_uclo[next]) next++;
        if (next < nbc) {
          BCOp nop = bc_op(insbuf[next]);
          if (nop == BC_CALLM || nop == BC_CALLMT) {
            mr_chain_next[pc] = (int32_t)next;
            mr_is_consumer[next] = 1;
            rev_shift[next] = (uint8_t)(rev_shift[pc] + LJ_FR2);
          } else if (nop == BC_RETM || nop == BC_TSETM) {
            mr_chain_next[pc] = (int32_t)next;
            mr_is_consumer[next] = 1;
            rev_shift[next] = rev_shift[pc];
          }
        }
      }
    }
    for (pc = 1; pc < nbc; pc++) {
      if (mr_chain_next[pc] >= 0 && !mr_is_consumer[pc])
        mr_chain_head[pc] = 1;
    }

    /* Propagate non-50-aligned BC_TSETM remainder shift backward onto all
    ** producers in that MULTRES chain so existing elements [blk_start..idx0-1]
    ** sit in tbl+1..tbl+rem and MULTRES lands at tbl+rem+1 for a single exact
    ** OP_SETLIST (preserving nil holes and never using a temp table or OP_LEN).
    */
    for (pc = 1; pc < nbc; pc++) {
      if (mr_chain_head[pc]) {
        MSize tail = pc;
        while (mr_chain_next[tail] >= 0) tail = (MSize)mr_chain_next[tail];
        if (bc_op(insbuf[tail]) == BC_TSETM) {
          uint32_t idx0 = proto_knumtv(pt, bc_d(insbuf[tail]))->u32.lo;
          uint32_t rem = (idx0 >= 1) ? ((idx0 - 1u) % 50u) : 0u;
          if (rem > 0) {
            MSize cur = pc;
            while (cur != tail) {
              rev_shift[cur] = (uint8_t)(rev_shift[cur] + rem);
              cur = (MSize)mr_chain_next[cur];
            }
          }
        }
      }
    }

    /* Scratch registers above pt->framesize + max upward shift (allocated lazily). */
    {
      uint32_t max_up = 0;
      for (pc = 1; pc < nbc; pc++)
        if (rev_shift[pc] > max_up) max_up = rev_shift[pc];
      C.tmp0 = pt->framesize + max_up;
      C.tmp1 = C.tmp0 + 1;
      C.tmp2 = C.tmp0 + 2;
      C.tmp3 = C.tmp0 + 3;
      C.maxstack = C.tmp0 < 2u ? 2u : C.tmp0;
      if (C.maxstack > 250u) { C.err = 1; }
    }

    for (pc = 1; pc < nbc && !C.err; pc++) {
      BCIns ins = insbuf[pc];
      BCOp op = bc_op(ins);
      uint32_t a = bc_a(ins);
      uint32_t b = bc_b(ins);
      uint32_t c = bc_c(ins);
      uint32_t d = bc_d(ins);
      int32_t j = bc_j(ins);
      int32_t line = strip ? 0 : (int32_t)lj_debug_line(pt, (BCPos)pc);

      C.pcmap[pc] = C.ncode;

      if (is_jtarget[pc]) memset(reg_int_valid, 0, sizeof(reg_int_valid));

      if (skip_uclo[pc]) continue;

      /* Before the head of a MULTRES chain, pre-align the head (highest regs)
      ** and all outer consumers (innermost outward) so every MULTRES producer
      ** is IMMEDIATELY followed by its consumer (required by luaG_checkopenop).
      */
      if (mr_chain_head[pc]) {
        if (op == BC_CALL) {
          uint32_t sh0 = rev_shift[pc];
          uint32_t dst0 = a + sh0;
          uint32_t nargs = c - 1;
          uint32_t k;
          if (dst0 > a + LJ_FR2) {
            for (k = nargs; k >= 1; k--)
              rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst0 + k, a + LJ_FR2 + k, 0), line);
          } else if (dst0 < a + LJ_FR2) {
            for (k = 1; k <= nargs; k++)
              rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst0 + k, a + LJ_FR2 + k, 0), line);
          }
          if (sh0 > 0)
            rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst0, a, 0), line);
        }
        {
          int32_t nxt = mr_chain_next[pc];
          while (nxt >= 0) {
            {
              BCIns nins = insbuf[nxt];
              BCOp nop = bc_op(nins);
              uint32_t na = bc_a(nins);
              uint32_t sh = rev_shift[nxt];
              if (nop == BC_CALLM || nop == BC_CALLMT) {
                uint32_t dst = na + sh;
                uint32_t nfixed = (nop == BC_CALLM) ? bc_c(nins) : bc_d(nins);
                uint32_t k;
                for (k = nfixed; k >= 1; k--) {
                  if (dst + k != na + LJ_FR2 + k)
                    rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst + k, na + LJ_FR2 + k, 0), line);
                }
                if (sh > 0)
                  rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, dst, na, 0), line);
              } else if (nop == BC_RETM) {
                uint32_t nfixed = bc_d(nins);
                if (sh > 0 && nfixed > 0) {
                  uint32_t k;
                  for (k = nfixed; k-- > 0; )
                    rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, na + sh + k, na + k, 0), line);
                }
              } else if (nop == BC_TSETM) {
                uint32_t idx0 = proto_knumtv(pt, bc_d(nins))->u32.lo;
                uint32_t orig_tbl = na - 1;
                uint32_t tbl = orig_tbl + sh;
                uint32_t rem = (idx0 >= 1) ? ((idx0 - 1u) % 50u) : 0u;
                if (sh > 0)
                  rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, tbl, orig_tbl, 0), line);
                if (rem > 0) {
                  uint32_t base_idx = idx0 - rem;
                  uint32_t i;
                  for (i = 1; i <= rem; i++) {
                    uint32_t rk = rev_rk_or_load(&C, rev_knum(&C, (lua_Number)(base_idx + i - 1u)),
                                                 C.tmp0, line);
                    rev_emit(&C, L51_PACK_ABC(L51_OP_GETTABLE, tbl + i, tbl, rk), line);
                  }
                }
              }
            }
            nxt = mr_chain_next[nxt];
          }
        }
      }

      switch (op) {
      case BC_MOV:
        rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a, d, 0), line);
        reg_int_valid[a] = 0;
        break;
      case BC_KSTR:
        rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, a, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d)))), line);
        reg_int_valid[a] = 0;
        break;
      case BC_KSHORT:
        rev_load_num_tracked(&C, a, (lua_Number)(int16_t)d, line,
                             reg_int_valid, reg_int, reg_captured);
        break;
      case BC_KNUM: {
        cTValue *tv = proto_knumtv(pt, d);
        lua_Number n = tvisint(tv) ? (lua_Number)intV(tv) : numV(tv);
        rev_load_num_tracked(&C, a, n, line, reg_int_valid, reg_int, reg_captured);
        break;
      }
      case BC_KPRI:
        if (d == 0) rev_emit(&C, L51_PACK_ABC(L51_OP_LOADNIL, a, a, 0), line);
        else rev_emit(&C, L51_PACK_ABC(L51_OP_LOADBOOL, a, d == 2 ? 1 : 0, 0), line);
        reg_int_valid[a] = 0;
        break;
      case BC_KNIL:
        rev_emit(&C, L51_PACK_ABC(L51_OP_LOADNIL, a, d, 0), line);
        memset(reg_int_valid, 0, sizeof(reg_int_valid));
        break;
      case BC_KEXT0: case BC_KEXT1: case BC_KEXT2: case BC_KEXT3:
      case BC_KEXT4: case BC_KEXT5: case BC_KEXT6: case BC_KEXT7:
      case BC_KEXT8: case BC_KEXT9: case BC_KEXT10: case BC_KEXT11:
      case BC_KEXT12: case BC_KEXT13: case BC_KEXT14: case BC_KEXT15:
      case BC_KEXT16: case BC_KEXT17: case BC_KEXT18: case BC_KEXT19:
      case BC_KEXT20: case BC_KEXT21: case BC_KEXT22: case BC_KEXT23:
      case BC_KEXT24: case BC_KEXT25: case BC_KEXT26: case BC_KEXT27:
      case BC_KEXT28: case BC_KEXT29: case BC_KEXT30: case BC_KEXT31: {
        uint32_t kidx = ((uint32_t)(op - BC_KEXT0) << 16) + d;
        cTValue *tv = &pt->kext[kidx];
        if (tvisnum(tv) || tvisint(tv)) {
          lua_Number n = tvisint(tv) ? (lua_Number)intV(tv) : numV(tv);
          rev_load_num_tracked(&C, a, n, line, reg_int_valid, reg_int, reg_captured);
        } else {
          rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, a, rev_ktv(&C, tv)), line);
          reg_int_valid[a] = 0;
        }
        break;
      }
      case BC_UGET:
        rev_emit(&C, L51_PACK_ABC(L51_OP_GETUPVAL, a, d, 0), line);
        break;
      case BC_USETV:
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETUPVAL, d, a, 0), line);
        break;
      case BC_USETS:
        rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, C.tmp0, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d)))), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETUPVAL, C.tmp0, a, 0), line);
        break;
      case BC_USETN:
        rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, C.tmp0, rev_ktv(&C, proto_knumtv(pt, d))), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETUPVAL, C.tmp0, a, 0), line);
        break;
      case BC_USETP:
        if (d == 0) rev_emit(&C, L51_PACK_ABC(L51_OP_LOADNIL, C.tmp0, C.tmp0, 0), line);
        else rev_emit(&C, L51_PACK_ABC(L51_OP_LOADBOOL, C.tmp0, d == 2 ? 1 : 0, 0), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETUPVAL, C.tmp0, a, 0), line);
        break;
      case BC_UCLO:
        rev_emit(&C, L51_PACK_ABC(L51_OP_CLOSE, a, 0, 0), line);
        if (j != 0) {
          uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
          rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        }
        break;
      case BC_FNEW: {
        GCproto *cpt = gco2pt(proto_kgc(pt, ~(ptrdiff_t)d));
        uint32_t cidx = rev_add_child(&C, cpt);
        const uint16_t *cuv = proto_uv(cpt);
        uint32_t u;
        rev_emit(&C, L51_PACK_ABx(L51_OP_CLOSURE, a, cidx), line);
        for (u = 0; u < cpt->sizeuv; u++) {
          if (cuv[u] & PROTO_UV_LOCAL)
            rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, 0, cuv[u] & 0xffu, 0), line);
          else
            rev_emit(&C, L51_PACK_ABC(L51_OP_GETUPVAL, 0, cuv[u] & 0xffu, 0), line);
        }
        break;
      }
      case BC_TNEW: {
        uint32_t asize = d & 0x7ffu;
        uint32_t hbits = d >> 11;
        uint32_t na = asize ? (asize - 1u) : 0u;
        uint32_t nh = hbits ? (1u << hbits) : 0u;
        rev_emit(&C, L51_PACK_ABC(L51_OP_NEWTABLE, a, l51_int2fb(na), l51_int2fb(nh)), line);
        break;
      }
      case BC_TDUP: {
        GCtab *kt = gco2tab(proto_kgc(pt, ~(ptrdiff_t)d));
        uint32_t na = kt->asize ? kt->asize - 1 : 0;
        uint32_t nh = kt->hmask ? kt->hmask + 1 : 0;
        uint32_t i, last_arr = 0;
        for (i = 1; i < kt->asize; i++) {
          if (!tvisnil(arrayslot(kt, i))) last_arr = i;
        }
        if (last_arr > 0 && C.tmp0 + 51u <= 250u) {
          /* Populate array part via compact OP_SETLIST batches of 50 in C.tmp0
          ** so large static tables (e.g. 360k-entry DST layouts) consume zero
          ** index constants instead of blowing Lua 5.1's 2^18 constant limit.
          */
          uint32_t block, base;
          rev_emit(&C, L51_PACK_ABC(L51_OP_NEWTABLE, C.tmp0, l51_int2fb(na), l51_int2fb(nh)), line);
          for (block = 1, base = 1; base <= last_arr && !C.err; block++, base += 50u) {
            uint32_t lim = last_arr - base + 1u;
            uint32_t n = 0, j;
            if (lim > 50u) lim = 50u;
            for (j = 1; j <= lim; j++) {
              if (!tvisnil(arrayslot(kt, base + j - 1u))) n = j;
            }
            if (n == 0) continue;
            if (C.tmp0 + 1u + n > C.maxstack) C.maxstack = C.tmp0 + 1u + n;
            for (j = 1; j <= n && !C.err; ) {
              cTValue *v = arrayslot(kt, base + j - 1u);
              if (tvisnil(v)) {
                uint32_t j2 = j;
                while (j2 + 1u <= n && tvisnil(arrayslot(kt, base + j2))) j2++;
                rev_emit(&C, L51_PACK_ABC(L51_OP_LOADNIL, C.tmp0 + j, C.tmp0 + j2, 0), line);
                j = j2 + 1u;
              } else {
                rev_load_tv(&C, C.tmp0 + j, v, line);
                j++;
              }
            }
            if (block <= 511u) {
              rev_emit(&C, L51_PACK_ABC(L51_OP_SETLIST, C.tmp0, n, block), line);
            } else {
              rev_emit(&C, L51_PACK_ABC(L51_OP_SETLIST, C.tmp0, n, 0), line);
              rev_emit(&C, block, line);
            }
          }
          rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a, C.tmp0, 0), line);
        } else {
          rev_emit(&C, L51_PACK_ABC(L51_OP_NEWTABLE, a, l51_int2fb(na), l51_int2fb(nh)), line);
          if (last_arr > 0) {
            /* High register-pressure fallback: use running counter in C.tmp0
            ** to avoid allocating a constant for every array index.
            */
            uint32_t k1 = rev_knum(&C, 1.0);
            uint32_t rk1 = rev_rk_or_load(&C, k1, C.tmp2, line);
            uint32_t cur_idx = 0;
            for (i = 1; i <= last_arr && !C.err; i++) {
              cTValue *v = arrayslot(kt, i);
              if (!tvisnil(v)) {
                if (cur_idx == 0) {
                  rev_emit(&C, L51_PACK_ABx(L51_OP_LOADK, C.tmp0, rev_knum(&C, (lua_Number)i)), line);
                } else if (i == cur_idx + 1u) {
                  rev_emit(&C, L51_PACK_ABC(L51_OP_ADD, C.tmp0, C.tmp0, rk1), line);
                } else {
                  uint32_t rstep = rev_rk_or_load(&C, rev_knum(&C, (lua_Number)(i - cur_idx)), C.tmp1, line);
                  rev_emit(&C, L51_PACK_ABC(L51_OP_ADD, C.tmp0, C.tmp0, rstep), line);
                }
                cur_idx = i;
                {
                  uint32_t rv = rev_rk_or_load(&C, rev_ktv(&C, v), C.tmp1, line);
                  rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, a, C.tmp0, rv), line);
                }
              }
            }
          }
        }
        if (kt->asize > 0 && !tvisnil(arrayslot(kt, 0))) {
          uint32_t rk0 = rev_rk_or_load(&C, rev_knum(&C, 0.0), C.tmp0, line);
          uint32_t rv0 = rev_rk_or_load(&C, rev_ktv(&C, arrayslot(kt, 0)), C.tmp1, line);
          rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, a, rk0, rv0), line);
        }
        if (kt->hmask > 0) {
          Node *node = noderef(kt->node);
          for (i = 0; i <= kt->hmask && !C.err; i++) {
            if (!tvisnil(&node[i].val) && !tvistab(&node[i].val)) {
              uint32_t rk = rev_rk_or_load(&C, rev_ktv(&C, &node[i].key), C.tmp0, line);
              uint32_t rv = rev_rk_or_load(&C, rev_ktv(&C, &node[i].val), C.tmp1, line);
              rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, a, rk, rv), line);
            }
          }
        }
        break;
      }
      case BC_GGET:
        rev_emit(&C, L51_PACK_ABx(L51_OP_GETGLOBAL, a, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d)))), line);
        break;
      case BC_GSET:
        rev_emit(&C, L51_PACK_ABx(L51_OP_SETGLOBAL, a, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d)))), line);
        break;
      case BC_TGETV: case BC_TGETR:
        rev_emit(&C, L51_PACK_ABC(L51_OP_GETTABLE, a, b, c), line);
        break;
      case BC_TGETS: {
        uint32_t rk = rev_rk_or_load(&C, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)c))), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_GETTABLE, a, b, rk), line);
        break;
      }
      case BC_TGETB: {
        uint32_t rk = rev_rk_or_load(&C, rev_knum(&C, (lua_Number)c), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_GETTABLE, a, b, rk), line);
        break;
      }
      case BC_TSETV: case BC_TSETR:
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, b, c, a), line);
        break;
      case BC_TSETS: {
        uint32_t rk = rev_rk_or_load(&C, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)c))), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, b, rk, a), line);
        break;
      }
      case BC_TSETB: {
        uint32_t rk = rev_rk_or_load(&C, rev_knum(&C, (lua_Number)c), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_SETTABLE, b, rk, a), line);
        break;
      }
      case BC_TSETM: {
        uint32_t sh = rev_shift[pc];
        uint32_t idx0 = proto_knumtv(pt, d)->u32.lo;
        uint32_t orig_tbl = a - 1;
        uint32_t tbl = orig_tbl + sh;
        uint32_t blk = (idx0 >= 1) ? (((idx0 - 1u) / 50u) + 1u) : 1u;
        if (blk <= 511) {
          rev_emit(&C, L51_PACK_ABC(L51_OP_SETLIST, tbl, 0, blk), line);
        } else {
          rev_emit(&C, L51_PACK_ABC(L51_OP_SETLIST, tbl, 0, 0), line);
          rev_emit(&C, blk, line);
        }
        if (sh > 0) rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, orig_tbl, tbl, 0), line);
        break;
      }
      case BC_ADDVV: case BC_SUBVV: case BC_MULVV: case BC_DIVVV: case BC_MODVV:
        rev_emit(&C, L51_PACK_ABC(L51_OP_ADD + (op - BC_ADDVV), a, b, c), line);
        break;
      case BC_ADDVN: case BC_SUBVN: case BC_MULVN: case BC_DIVVN: case BC_MODVN: {
        uint32_t rk = rev_rk_or_load(&C, rev_ktv(&C, proto_knumtv(pt, c)), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_ADD + (op - BC_ADDVN), a, b, rk), line);
        break;
      }
      case BC_ADDNV: case BC_SUBNV: case BC_MULNV: case BC_DIVNV: case BC_MODNV: {
        uint32_t rk = rev_rk_or_load(&C, rev_ktv(&C, proto_knumtv(pt, c)), C.tmp0, line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_ADD + (op - BC_ADDNV), a, rk, b), line);
        break;
      }
      case BC_POW:
        rev_emit(&C, L51_PACK_ABC(L51_OP_POW, a, b, c), line);
        break;
      case BC_UNM:
        rev_emit(&C, L51_PACK_ABC(L51_OP_UNM, a, d, 0), line);
        break;
      case BC_NOT:
        rev_emit(&C, L51_PACK_ABC(L51_OP_NOT, a, d, 0), line);
        break;
      case BC_LEN:
        rev_emit(&C, L51_PACK_ABC(L51_OP_LEN, a, d, 0), line);
        break;
      case BC_CAT:
        rev_emit(&C, L51_PACK_ABC(L51_OP_CONCAT, a, b, c), line);
        break;

      /* Comparisons + following BC_JMP. */
      case BC_ISLT: case BC_ISGE: case BC_ISLE: case BC_ISGT:
      case BC_ISEQV: case BC_ISNEV: case BC_ISEQS: case BC_ISNES:
      case BC_ISEQN: case BC_ISNEN: case BC_ISEQP: case BC_ISNEP: {
        uint32_t op51, cond_a, rb = a, rc = d;
        if (op == BC_ISLT || op == BC_ISGE) {
          op51 = L51_OP_LT; cond_a = (op == BC_ISLT) ? 1 : 0;
        } else if (op == BC_ISLE || op == BC_ISGT) {
          op51 = L51_OP_LE; cond_a = (op == BC_ISLE) ? 1 : 0;
        } else {
          op51 = L51_OP_EQ;
          cond_a = ((op == BC_ISEQV || op == BC_ISEQS || op == BC_ISEQN || op == BC_ISEQP) ? 1 : 0);
          if (op == BC_ISEQS || op == BC_ISNES) {
            rc = rev_rk_or_load(&C, rev_kstr(&C, gco2str(proto_kgc(pt, ~(ptrdiff_t)d))), C.tmp0, line);
          } else if (op == BC_ISEQN || op == BC_ISNEN) {
            rc = rev_rk_or_load(&C, rev_ktv(&C, proto_knumtv(pt, d)), C.tmp0, line);
          } else if (op == BC_ISEQP || op == BC_ISNEP) {
            L51Const kc;
            memset(&kc, 0, sizeof(kc));
            if (d == 0) kc.type = L51_TNIL;
            else { kc.type = L51_TBOOLEAN; kc.bval = (d == 2) ? 1 : 0; }
            rc = rev_rk_or_load(&C, rev_add_k(&C, kc), C.tmp0, line);
          }
        }
        rev_emit(&C, L51_PACK_ABC(op51, cond_a, rb, rc), line);
        if (pc + 1 < nbc && bc_op(insbuf[pc + 1]) == BC_JMP) {
          int32_t j2 = bc_j(insbuf[pc + 1]);
          uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
          rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 2 + j2), 0);
          pc++;
          C.pcmap[pc] = C.ncode;
        }
        break;
      }

      case BC_IST: case BC_ISF: case BC_ISTC: case BC_ISFC: {
        uint32_t want = (op == BC_IST || op == BC_ISTC) ? 1 : 0;
        if (op == BC_IST || op == BC_ISF)
          rev_emit(&C, L51_PACK_ABC(L51_OP_TEST, d, 0, want), line);
        else
          rev_emit(&C, L51_PACK_ABC(L51_OP_TESTSET, a, d, want), line);
        if (pc + 1 < nbc && bc_op(insbuf[pc + 1]) == BC_JMP) {
          int32_t j2 = bc_j(insbuf[pc + 1]);
          uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
          rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 2 + j2), 0);
          pc++;
          C.pcmap[pc] = C.ncode;
        }
        break;
      }

      case BC_JMP: {
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        break;
      }

      case BC_LOOP: case BC_ILOOP: case BC_JLOOP:
        /* No-op in Lua 5.1. */
        break;

      case BC_FORI: case BC_JFORI: {
        /* LuaJIT FORI target is (forl_pc + 1); Lua 5.1 FORPREP targets forl_pc. */
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_FORPREP, a, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 1);
        break;
      }

      case BC_FORL: case BC_IFORL: case BC_JFORL: {
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_FORLOOP, a, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        break;
      }

      case BC_ISNEXT: {
        /* Jump directly to the ITERC/ITERN instruction. */
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        break;
      }

      case BC_ITERC: case BC_ITERN: {
        /* LuaJIT ITERC/ITERN has RA = A_51 + 3, RB = C_51 + 1. */
        rev_emit(&C, L51_PACK_ABC(L51_OP_TFORLOOP, a - 3, 0, b - 1), line);
        if (pc + 1 < nbc) {
          BCOp nop = bc_op(insbuf[pc + 1]);
          if (nop == BC_ITERL || nop == BC_IITERL || nop == BC_JITERL) {
            int32_t j2 = bc_j(insbuf[pc + 1]);
            uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
            rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 2 + j2), 0);
            pc++;
            C.pcmap[pc] = C.ncode;
          }
        }
        break;
      }

      case BC_ITERL: case BC_IITERL: case BC_JITERL: {
        uint32_t jpc = rev_emit(&C, L51_PACK_AsBx(L51_OP_JMP, 0, 0), line);
        rev_fixup(&C, jpc, (uint32_t)((int32_t)pc + 1 + j), 0);
        break;
      }

      case BC_CALL: {
        if (mr_chain_head[pc]) {
          /* Args & func were already aligned before the MULTRES chain head! */
          rev_emit(&C, L51_PACK_ABC(L51_OP_CALL, a + rev_shift[pc], c, b), line);
        } else {
          uint32_t nargs = c - 1;
          uint32_t k;
          for (k = 1; k <= nargs; k++)
            rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a + k, a + LJ_FR2 + k, 0), line);
          rev_emit(&C, L51_PACK_ABC(L51_OP_CALL, a, c, b), line);
        }
        break;
      }

      case BC_CALLM: {
        uint32_t sh = rev_shift[pc];
        uint32_t dst = a + sh;
        uint32_t k;
        /* Fixed args & func were already aligned before the MULTRES chain head! */
        rev_emit(&C, L51_PACK_ABC(L51_OP_CALL, dst, 0, b), line);
        /* If fixed result count (b > 0), move results back down to a..a+b-2. */
        if (sh > 0 && b > 1) {
          for (k = 0; k < b - 1; k++)
            rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a + k, dst + k, 0), line);
        }
        break;
      }

      case BC_CALLT: {
        uint32_t nargs = d - 1;
        uint32_t k;
        for (k = 1; k <= nargs; k++)
          rev_emit(&C, L51_PACK_ABC(L51_OP_MOVE, a + k, a + LJ_FR2 + k, 0), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_TAILCALL, a, d, 0), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a, 0, 0), line);
        if (pc + 1 < nbc && bc_op(insbuf[pc + 1]) == BC_RETM &&
            bc_a(insbuf[pc + 1]) == a && bc_d(insbuf[pc + 1]) == 0) {
          pc++;
          C.pcmap[pc] = C.ncode - 1u;
        }
        break;
      }

      case BC_CALLMT: {
        uint32_t sh = rev_shift[pc];
        uint32_t dst = a + sh;
        /* Fixed args & func were already aligned before the MULTRES chain head! */
        rev_emit(&C, L51_PACK_ABC(L51_OP_TAILCALL, dst, 0, 0), line);
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, dst, 0, 0), line);
        if (pc + 1 < nbc && bc_op(insbuf[pc + 1]) == BC_RETM &&
            bc_a(insbuf[pc + 1]) == a && bc_d(insbuf[pc + 1]) == 0) {
          pc++;
          C.pcmap[pc] = C.ncode - 1u;
        }
        break;
      }

      case BC_VARG:
        rev_emit(&C, L51_PACK_ABC(L51_OP_VARARG, a + rev_shift[pc], b, 0), line);
        break;

      case BC_RET0:
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a, 1, 0), line);
        break;
      case BC_RET1:
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a, 2, 0), line);
        break;
      case BC_RET:
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a, d, 0), line);
        break;
      case BC_RETM: {
        uint32_t sh = rev_shift[pc];
        rev_emit(&C, L51_PACK_ABC(L51_OP_RETURN, a + sh, 0, 0), line);
        break;
      }

      default:
        C.err = 1;
        break;
      }
      /* Conservatively invalidate tracked integer registers for any opcode
      ** outside the pure single-destination / store-only subset.
      */
      switch (op) {
      case BC_MOV: case BC_KSTR: case BC_KSHORT: case BC_KNUM: case BC_KPRI:
      case BC_KEXT0: case BC_KEXT1: case BC_KEXT2: case BC_KEXT3:
      case BC_KEXT4: case BC_KEXT5: case BC_KEXT6: case BC_KEXT7:
      case BC_KEXT8: case BC_KEXT9: case BC_KEXT10: case BC_KEXT11:
      case BC_KEXT12: case BC_KEXT13: case BC_KEXT14: case BC_KEXT15:
      case BC_KEXT16: case BC_KEXT17: case BC_KEXT18: case BC_KEXT19:
      case BC_KEXT20: case BC_KEXT21: case BC_KEXT22: case BC_KEXT23:
      case BC_KEXT24: case BC_KEXT25: case BC_KEXT26: case BC_KEXT27:
      case BC_KEXT28: case BC_KEXT29: case BC_KEXT30: case BC_KEXT31:
      case BC_TSETV: case BC_TSETS: case BC_TSETB: case BC_TSETR:
      case BC_GSET: case BC_USETV: case BC_USETS: case BC_USETN: case BC_USETP:
        break;
      case BC_UGET: case BC_TNEW: case BC_TDUP: case BC_GGET:
      case BC_TGETV: case BC_TGETS: case BC_TGETB: case BC_TGETR:
        reg_int_valid[a] = 0;
        break;
      default:
        memset(reg_int_valid, 0, sizeof(reg_int_valid));
        break;
      }
    }

    C.pcmap[nbc] = C.ncode;
    if (C.maxstack > 250u) C.err = 1;

    /* Resolve jump targets. */
    if (!C.err) {
      uint32_t i;
      for (i = 0; i < C.nfixups; i++) {
        uint32_t pc51 = C.fixups[i].pc51;
        uint32_t tgt_lj = C.fixups[i].tgt_lj;
        uint32_t tgt51;
        if (C.fixups[i].is_forprep && tgt_lj > 1) tgt_lj--;
        if (tgt_lj > nbc) tgt_lj = nbc;
        tgt51 = C.pcmap[tgt_lj];
        {
          uint32_t orig = C.code[pc51];
          C.code[pc51] = L51_PACK_AsBx(L51_GET_OP(orig), L51_GET_A(orig),
                                       (int32_t)tgt51 - (int32_t)(pc51 + 1));
        }
      }
    }

    if (!C.err) {
      GCstr *src = proto_chunkname(pt);
      uint8_t is_vararg = 0;
      uint32_t i;
      if (pt->flags & PROTO_VARARG) is_vararg |= L51_VARARG_ISVARARG;
      if (pt->sj_flags & SJ_PROTO_HASARG) is_vararg |= L51_VARARG_HASARG;
      if (pt->sj_flags & SJ_PROTO_NEEDSARG) is_vararg |= L51_VARARG_NEEDSARG;

      if (strip || !src) db_str(D, NULL, 0);
      else db_str(D, strdata(src), src->len);
      db_int(D, strip ? 0 : (int32_t)pt->firstline);
      db_int(D, (strip || pt->firstline == 0) ? 0 : (int32_t)(pt->firstline + pt->numline));
      db_byte(D, pt->sizeuv);
      db_byte(D, pt->numparams);
      db_byte(D, is_vararg);
      db_byte(D, (uint8_t)C.maxstack);

      /* Code. */
      db_int(D, (int32_t)C.ncode);
      for (i = 0; i < C.ncode; i++) db_u32(D, C.code[i]);

      /* Constants. */
      db_int(D, (int32_t)C.nk);
      for (i = 0; i < C.nk; i++) {
        db_byte(D, C.k[i].type);
        switch (C.k[i].type) {
        case L51_TNIL: break;
        case L51_TBOOLEAN: db_byte(D, C.k[i].bval); break;
        case L51_TNUMBER: db_num(D, C.k[i].nval); break;
        case L51_TSTRING: db_str(D, strdata(C.k[i].sval), C.k[i].sval->len); break;
        }
      }

      /* Child protos. */
      db_int(D, (int32_t)C.nchildren);
      for (i = 0; i < C.nchildren; i++) {
        if (rev_dump_proto(L, C.children[i], D, strip)) {
          C.err = 1;
          break;
        }
      }

      /* Debug: lineinfo. */
      if (strip) {
        db_int(D, 0);
        db_int(D, 0);
        db_int(D, 0);
      } else {
        db_int(D, (int32_t)C.ncode);
        for (i = 0; i < C.ncode; i++) db_int(D, C.lines[i]);
        /* locvars: export from proto_varinfo(pt) mapped via C.pcmap. */
        if (proto_varinfo(pt)) {
          const char *vp = (const char *)proto_varinfo(pt);
          uint32_t nloc = 0;
          {
            const char *p = vp;
            for (;;) {
              uint32_t vn = *(const uint8_t *)p;
              if (vn < VARNAME__MAX) {
                if (vn == VARNAME_END) break;
              } else {
                do { p++; } while (*(const uint8_t *)p);
              }
              p++;
              (void)lj_buf_ruleb128(&p);
              (void)lj_buf_ruleb128(&p);
              nloc++;
            }
          }
          db_int(D, (int32_t)nloc);
          {
            const char *p = vp;
            uint32_t lastpc = 0;
            for (;;) {
              const char *vname = p;
              uint32_t vn = *(const uint8_t *)p;
              uint32_t startpc, endpc, sp51, ep51;
              if (vn < VARNAME__MAX) {
                if (vn == VARNAME_END) break;
#define SJ_VARNAMESTR(name, str) str "\0"
                vname = VARNAMEDEF(SJ_VARNAMESTR);
#undef SJ_VARNAMESTR
                if (--vn) while (*vname++ || --vn) ;
              } else {
                do { p++; } while (*(const uint8_t *)p);
              }
              p++;
              lastpc = startpc = lastpc + lj_buf_ruleb128(&p);
              endpc = startpc + lj_buf_ruleb128(&p);
              sp51 = (startpc == 0) ? 0u : (startpc <= nbc ? C.pcmap[startpc] : C.ncode);
              ep51 = (endpc <= nbc) ? C.pcmap[endpc] : C.ncode;
              db_str(D, vname, strlen(vname));
              db_int(D, (int32_t)sp51);
              db_int(D, (int32_t)ep51);
            }
          }
        } else {
          db_int(D, 0);
        }
        /* upvalue names. */
        if (proto_uvinfo(pt) && pt->sizeuv > 0) {
          const char *uvp = (const char *)proto_uvinfo(pt);
          db_int(D, (int32_t)pt->sizeuv);
          for (i = 0; i < pt->sizeuv; i++) {
            size_t ulen = strlen(uvp);
            db_str(D, uvp, ulen);
            uvp += ulen + 1;
          }
        } else {
          db_int(D, 0);
        }
      }
    }

    free(skip_uclo);
    free(mr_chain_head);
    free(mr_is_consumer);
    free(mr_chain_next);
    free(is_jtarget);
    free(insbuf);
    free(rev_shift);
    {
      int failed = C.err || D->oom;
      rev_free(&C);
      return failed;
    }
  }
}

int sj_luac51_dump(lua_State *L, GCproto *pt,
                   lua_Writer writer, void *data, int strip)
{
  static const uint8_t l51_hdr[12] = {
    0x1b, 'L', 'u', 'a', L51_VERSION, L51_FORMAT,
    LJ_LE ? 1 : 0, 4, (uint8_t)sizeof(size_t), 4, (uint8_t)sizeof(lua_Number), 0
  };
  DumpBuf D;
  int status;

  if (!pt) return 1;

  if (pt->sj_luac51 && pt->sj_luac51_offset == 12 && !strip) {
    size_t slen;
    memcpy(&slen, pt->sj_luac51->data + 12, sizeof(slen));
    if (slen) return writer(L, pt->sj_luac51->data, 12 + pt->sj_luac51_len, data);
  }

  memset(&D, 0, sizeof(D));
  db_write(&D, l51_hdr, 12);
  if (rev_dump_proto(L, pt, &D, strip) || D.oom) {
    free(D.buf);
    return 1;
  }
  status = writer(L, D.buf, D.len, data);
  free(D.buf);
  return status;
}
