/* -- Lua 5.1 -> LuaJIT 2 Transpiler -------------------------------------- */

#define TR_KEXT_FLAG		0x40000000u
#define TR_KEXT_MASK		0x1fffffu
#define TR_KBASE_STR_LIM	61440u
#define TR_KBASE_NUM_LIM	65000u
#define TR_KEXT_MAX		2097152u

typedef struct TrJmpFixup {
  uint32_t lj_pc;      /* Index in T->bc of the jump/for/iter instruction. */
  int32_t target51;    /* Target Lua 5.1 pc (0..sizecode). */
} TrJmpFixup;

typedef struct TrCtx {
  struct TrCtx *prev;
  L51Reader *R;
  lua_State *L;
  L51Proto *p;
  /* Emitted LuaJIT bytecode (bc[0] is FUNCF/FUNCV placeholder). */
  BCIns *bc;
  int32_t *bcline;
  uint32_t nbc;
  uint32_t capbc;
  /* Constant pools. */
  GCobj **kgc;
  uint32_t nkgc;
  uint32_t capkgc;
  uint32_t *global_slots;  /* Lua 5.1 Bx -> pinned slot + 1, per translation. */
  TValue *kn;
  uint32_t nkn;
  uint32_t capkn;
  TValue *kext;
  uint32_t nkext;
  uint32_t capkext;
  /* Jump fixups. */
  TrJmpFixup *fixups;
  uint32_t nfixups;
  uint32_t capfixups;
  /* Map from Lua 5.1 PC -> emitted LuaJIT PC. */
  uint32_t *pcmap;
  /* Pass-1 analysis buffers (owned by TrCtx for leak-free error unwind). */
  uint8_t *is_jtarget;
  int32_t *back_loop_end;
  int32_t *for_pair;
  uint8_t *mr_shift;
  int32_t *mr_prod_reg;
  uint8_t *mr_chain_head;
  uint8_t *mr_chain_member;
  int32_t *mr_chain_next;
  /* Scratch registers & frame size. */
  uint32_t tmp0, tmp1, tmp2;
  uint32_t framesize;
  /* Proto flags. */
  uint8_t lj_flags;
  /* Upvalue descriptors for this proto (from enclosing CLOSURE). */
  const uint16_t *uv_desc;
  uint8_t uv_count;
  /* Debug uvinfo/varinfo assembly buffer (freed in tr_free on unwind). */
  SBuf dbg_sb;
} TrCtx;

static void tr_free(TrCtx *T)
{
  if (T->dbg_sb.b) {
    lj_buf_free(G(T->L), &T->dbg_sb);
    T->dbg_sb.w = T->dbg_sb.e = T->dbg_sb.b = NULL;
  }
  free(T->bc);
  free(T->bcline);
  free(T->kgc);
  free(T->global_slots);
  free(T->kn);
  free(T->kext);
  free(T->fixups);
  free(T->pcmap);
  free(T->is_jtarget);
  free(T->back_loop_end);
  free(T->for_pair);
  free(T->mr_shift);
  free(T->mr_prod_reg);
  free(T->mr_chain_head);
  free(T->mr_chain_member);
  free(T->mr_chain_next);
  free(T);
}

static void tr_free_chain(TrCtx *T)
{
  while (T) {
    TrCtx *prev = T->prev;
    tr_free(T);
    T = prev;
  }
}

static LJ_NOINLINE void tr_error(TrCtx *T, const char *msg)
{
  l51_error(T->R, msg);
}

static uint32_t tr_emit(TrCtx *T, BCIns ins, int32_t line)
{
  if (T->nbc > 0) {
    BCOp op = bc_op(ins);
    if (op != BC_LOOP && bcmode_a(op) == BCMdst) {
      uint32_t ra = bc_a(ins);
      if (ra + 1u > T->framesize) T->framesize = ra + 1u;
    }
  }
  if (T->nbc >= T->capbc) {
    uint32_t ncap = T->capbc ? T->capbc * 2 : 64;
    T->bc = (BCIns *)realloc(T->bc, ncap * sizeof(BCIns));
    T->bcline = (int32_t *)realloc(T->bcline, ncap * sizeof(int32_t));
    if (!T->bc || !T->bcline) tr_error(T, "out of memory transpiling Lua 5.1");
    T->capbc = ncap;
  }
  T->bc[T->nbc] = ins;
  T->bcline[T->nbc] = line;
  return T->nbc++;
}

static void tr_add_fixup(TrCtx *T, uint32_t lj_pc, int32_t target51)
{
  if (T->nfixups >= T->capfixups) {
    uint32_t ncap = T->capfixups ? T->capfixups * 2 : 32;
    T->fixups = (TrJmpFixup *)realloc(T->fixups, ncap * sizeof(TrJmpFixup));
    if (!T->fixups) tr_error(T, "out of memory");
    T->capfixups = ncap;
  }
  T->fixups[T->nfixups].lj_pc = lj_pc;
  T->fixups[T->nfixups].target51 = target51;
  T->nfixups++;
}

static uint32_t tr_add_kext(TrCtx *T, const TValue *tv)
{
  if (T->nkext >= TR_KEXT_MAX)
    tr_error(T, "too many constants in Lua 5.1 function");
  if (T->nkext >= T->capkext) {
    uint32_t ncap = T->capkext ? T->capkext * 2 : 64;
    T->kext = (TValue *)realloc(T->kext, ncap * sizeof(TValue));
    if (!T->kext) tr_error(T, "out of memory");
    T->capkext = ncap;
  }
  T->kext[T->nkext] = *tv;
  return TR_KEXT_FLAG | (T->nkext++);
}

static uint32_t tr_add_kgc_pinned(TrCtx *T, GCobj *o)
{
  /* Deduplicate small pools for fast BC_TGETS/BC_TSETS/BC_GGET. */
  uint32_t i;
  uint32_t limit = T->nkgc < 256 ? T->nkgc : 256;
  for (i = 0; i < limit; i++) {
    if (T->kgc[i] == o) return i;
  }
  if (T->nkgc >= 65536)
    tr_error(T, "too many GC constants in Lua 5.1 function");
  if (T->nkgc >= T->capkgc) {
    uint32_t ncap = T->capkgc ? T->capkgc * 2 : 32;
    T->kgc = (GCobj **)realloc(T->kgc, ncap * sizeof(GCobj *));
    if (!T->kgc) tr_error(T, "out of memory");
    T->capkgc = ncap;
  }
  T->kgc[T->nkgc] = o;
  return T->nkgc++;
}

/* Reuse previously emitted global name slots beyond the small-pool scan.
** The caller has already validated the index and constant type. */
static uint32_t tr_global_slot(TrCtx *T, uint32_t bx)
{
  uint32_t slot;
  if (T->nkgc < 256)
    return tr_add_kgc_pinned(T, obj2gco(T->p->k[bx].sval));
  if (!T->global_slots) {
    T->global_slots = (uint32_t *)calloc(T->p->sizek, sizeof(uint32_t));
    if (!T->global_slots) tr_error(T, "out of memory");
  }
  if (T->global_slots[bx])
    return T->global_slots[bx] - 1u;
  slot = tr_add_kgc_pinned(T, obj2gco(T->p->k[bx].sval));
  T->global_slots[bx] = slot + 1u;
  return slot;
}

static uint32_t tr_add_str(TrCtx *T, GCstr *s)
{
  uint32_t i, limit = T->nkgc < 256 ? T->nkgc : 256;
  for (i = 0; i < limit; i++) {
    if (T->kgc[i] == obj2gco(s)) return i;
  }
  if (T->nkgc < TR_KBASE_STR_LIM)
    return tr_add_kgc_pinned(T, obj2gco(s));
  {
    TValue tv;
    setstrV(T->L, &tv, s);
    return tr_add_kext(T, &tv);
  }
}

static uint32_t tr_add_num_pinned(TrCtx *T, TValue tv)
{
  uint32_t i, limit = T->nkn < 256 ? T->nkn : 256;
  for (i = 0; i < limit; i++) {
    if (T->kn[i].u64 == tv.u64) return i;
  }
  if (T->nkn >= 65536)
    tr_error(T, "too many number constants in Lua 5.1 function");
  if (T->nkn >= T->capkn) {
    uint32_t ncap = T->capkn ? T->capkn * 2 : 32;
    T->kn = (TValue *)realloc(T->kn, ncap * sizeof(TValue));
    if (!T->kn) tr_error(T, "out of memory");
    T->capkn = ncap;
  }
  T->kn[T->nkn] = tv;
  return T->nkn++;
}

static uint32_t tr_add_num(TrCtx *T, lua_Number n)
{
  TValue tv;
  uint32_t i, limit = T->nkn < 256 ? T->nkn : 256;
  setnumV(&tv, n);
  for (i = 0; i < limit; i++) {
    if (T->kn[i].u64 == tv.u64) return i;
  }
  if (T->nkn < TR_KBASE_NUM_LIM)
    return tr_add_num_pinned(T, tv);
  return tr_add_kext(T, &tv);
}

static void tr_emit_kext(TrCtx *T, uint32_t reg, uint32_t idx, int32_t line)
{
  uint32_t k = idx & TR_KEXT_MASK;
  tr_emit(T, BCINS_AD((BCOp)(BC_KEXT0 + (k >> 16)), reg, k & 0xffffu), line);
}

static void tr_emit_loadk(TrCtx *T, uint32_t dst, uint32_t kidx, int32_t line)
{
  const L51Const *kc;
  if (kidx >= T->p->sizek)
    tr_error(T, "constant index out of bounds in Lua 5.1 bytecode");
  kc = &T->p->k[kidx];
  switch (kc->type) {
  case L51_TNIL:
    tr_emit(T, BCINS_AD(BC_KPRI, dst, 0), line);
    break;
  case L51_TBOOLEAN:
    tr_emit(T, BCINS_AD(BC_KPRI, dst, kc->bval ? 2 : 1), line);
    break;
  case L51_TNUMBER: {
    lua_Number n = kc->nval;
    int32_t i32 = (int32_t)n;
    /* Preserve -0.0 via KNUM (not KSHORT 0). */
    union { double d; uint64_t u; } u;
    u.d = n;
    if ((lua_Number)i32 == n && i32 >= -32768 && i32 <= 32767 &&
        u.u != U64x(80000000,00000000)) {
      tr_emit(T, BCINS_AD(BC_KSHORT, dst, (uint16_t)(int16_t)i32), line);
    } else {
      uint32_t idx = tr_add_num(T, n);
      if (idx & TR_KEXT_FLAG) tr_emit_kext(T, dst, idx, line);
      else tr_emit(T, BCINS_AD(BC_KNUM, dst, idx), line);
    }
    break;
  }
  case L51_TSTRING: {
    uint32_t idx = tr_add_str(T, kc->sval);
    if (idx & TR_KEXT_FLAG) tr_emit_kext(T, dst, idx, line);
    else tr_emit(T, BCINS_AD(BC_KSTR, dst, idx), line);
    break;
  }
  default:
    tr_error(T, "bad constant type");
  }
}

static uint32_t tr_mat_rk(TrCtx *T, uint32_t rk, uint32_t tmp, int32_t line)
{
  if (!L51_ISK(rk)) return rk;
  tr_emit_loadk(T, tmp, L51_INDEXK(rk), line);
  return tmp;
}

static uint32_t l51_fb2int(uint32_t x)
{
  uint32_t e = (x >> 3) & 31u;
  if (e == 0) return x;
  return ((x & 7u) + 8u) << (e - 1u);
}

static int32_t tr_line(const L51Proto *p, uint32_t pc51)
{
  if (p->lineinfo && pc51 < p->sizelineinfo)
    return p->lineinfo[pc51];
  return p->linedefined > 0 ? p->linedefined : 0;
}

/* Forward declaration for recursive child proto transpilation. */
static GCproto *tr_proto(L51Reader *R, L51Proto *p,
                         const uint16_t *uv_desc, uint8_t uv_count);

static GCproto *tr_proto(L51Reader *R, L51Proto *p,
                         const uint16_t *uv_desc, uint8_t uv_count)
{
  TrCtx *T;
  uint32_t pc51;
  uint8_t *is_jtarget = NULL;
  int32_t *back_loop_end = NULL;
  int32_t *for_pair = NULL;
  uint8_t *mr_shift = NULL;
  int32_t *mr_prod_reg = NULL;
  uint8_t *mr_chain_head = NULL;
  uint8_t *mr_chain_member = NULL;
  int32_t *mr_chain_next = NULL;
  uint32_t max_shift = 0;
  uint32_t max_reg = p->maxstacksize;
  uint32_t extra_fr2_reg = 0;
  GCproto *pt;

  T = (TrCtx *)calloc(1, sizeof(TrCtx));
  if (!T) l51_error(R, "out of memory");
  T->prev = R->active_tr;
  R->active_tr = T;
  R->ls->sj_l51_tr = T;
  T->R = R;
  T->L = R->L;
  T->p = p;
  T->uv_desc = uv_desc;
  T->uv_count = uv_count;
  lj_buf_init(T->L, &T->dbg_sb);

  T->pcmap = (uint32_t *)calloc(p->sizecode + 1, sizeof(uint32_t));
  T->is_jtarget = is_jtarget = (uint8_t *)calloc(p->sizecode + 1, 1);
  T->back_loop_end = back_loop_end = (int32_t *)calloc(p->sizecode + 1, sizeof(int32_t));
  T->for_pair = for_pair = (int32_t *)malloc((p->sizecode + 1) * sizeof(int32_t));
  T->mr_shift = mr_shift = (uint8_t *)calloc(p->sizecode + 1, 1);
  T->mr_prod_reg = mr_prod_reg = (int32_t *)malloc((p->sizecode + 1) * sizeof(int32_t));
  T->mr_chain_head = mr_chain_head = (uint8_t *)calloc(p->sizecode + 1, 1);
  T->mr_chain_member = mr_chain_member = (uint8_t *)calloc(p->sizecode + 1, 1);
  T->mr_chain_next = mr_chain_next = (int32_t *)malloc((p->sizecode + 1) * sizeof(int32_t));
  if (!T->pcmap || !is_jtarget || !back_loop_end || !for_pair || !mr_shift || !mr_prod_reg ||
      !mr_chain_head || !mr_chain_member || !mr_chain_next) {
    tr_error(T, "out of memory");
  }
  for (pc51 = 0; pc51 <= p->sizecode; pc51++) {
    for_pair[pc51] = -1;
    mr_prod_reg[pc51] = -1;
    mr_chain_next[pc51] = -1;
  }

  /* -- Pass 1: CFG jump targets, validation, canonical FOR pairs, MULTRES - */
  for (pc51 = 0; pc51 < p->sizecode; pc51++) {
    uint32_t ins = p->code[pc51];
    uint32_t op = L51_GET_OP(ins);
    uint32_t a = L51_GET_A(ins);
    uint32_t b = L51_GET_B(ins);
    uint32_t c = L51_GET_C(ins);
    if (op >= L51_NUM_OPCODES)
      tr_error(T, "unknown opcode in Lua 5.1 bytecode");
    switch (op) {
    case L51_OP_MOVE:
    case L51_OP_UNM: case L51_OP_NOT: case L51_OP_LEN:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b + 1 > max_reg) max_reg = b + 1;
      break;
    case L51_OP_LOADK: case L51_OP_LOADBOOL:
    case L51_OP_GETGLOBAL: case L51_OP_SETGLOBAL:
    case L51_OP_NEWTABLE: case L51_OP_CLOSE:
      if (a + 1 > max_reg) max_reg = a + 1;
      break;
    case L51_OP_LOADNIL:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b + 1 > max_reg) max_reg = b + 1;
      break;
    case L51_OP_GETUPVAL:
    case L51_OP_SETUPVAL:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b >= p->nups)
        tr_error(T, "upvalue index out of bounds in Lua 5.1 bytecode");
      break;
    case L51_OP_GETTABLE:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_SETTABLE:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (!L51_ISK(b) && b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_SELF:
      if (a + 2 > max_reg) max_reg = a + 2;
      if (b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_ADD: case L51_OP_SUB: case L51_OP_MUL:
    case L51_OP_DIV: case L51_OP_MOD: case L51_OP_POW:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (!L51_ISK(b) && b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_CONCAT:
      if (b > c)
        tr_error(T, "invalid CONCAT range in Lua 5.1 bytecode");
      if (a + 1 > max_reg) max_reg = a + 1;
      if (c + 1 > max_reg) max_reg = c + 1;
      break;
    case L51_OP_JMP:
    case L51_OP_FORLOOP:
    case L51_OP_FORPREP: {
      int32_t tgt = (int32_t)pc51 + 1 + L51_GET_sBx(ins);
      if (op != L51_OP_JMP && a + 4 > max_reg) max_reg = a + 4;
      if (tgt < 0 || (uint32_t)tgt > p->sizecode)
        tr_error(T, "jump target out of bounds in Lua 5.1 bytecode");
      is_jtarget[tgt] = 1;
      if (op == L51_OP_JMP && tgt <= (int32_t)pc51) {
        /* Backward JMP target -> emit BC_LOOP so while/repeat loops JIT! */
        if ((int32_t)pc51 + 1 > back_loop_end[tgt])
          back_loop_end[tgt] = (int32_t)pc51 + 1;
      }
      break;
    }
    case L51_OP_EQ: case L51_OP_LT: case L51_OP_LE:
      if (!L51_ISK(b) && b + 1 > max_reg) max_reg = b + 1;
      if (!L51_ISK(c) && c + 1 > max_reg) max_reg = c + 1;
      if (pc51 + 2 <= p->sizecode) is_jtarget[pc51 + 2] = 1;
      break;
    case L51_OP_TEST:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (pc51 + 2 <= p->sizecode) is_jtarget[pc51 + 2] = 1;
      break;
    case L51_OP_TESTSET:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b + 1 > max_reg) max_reg = b + 1;
      if (pc51 + 2 <= p->sizecode) is_jtarget[pc51 + 2] = 1;
      break;
    case L51_OP_TFORLOOP:
      if (a + 3 + c > max_reg) max_reg = a + 3 + c;
      if (a + 7 > extra_fr2_reg) extra_fr2_reg = a + 7;
      if (pc51 + 2 <= p->sizecode) is_jtarget[pc51 + 2] = 1;
      break;
    case L51_OP_CALL:
    case L51_OP_TAILCALL:
      if (a + 1 > max_reg) max_reg = a + 1;
      if (b > 0 && a + b > max_reg) max_reg = a + b;
      if (op == L51_OP_CALL && c > 1 && a + c - 1 > max_reg) max_reg = a + c - 1;
      if (a + 2 > extra_fr2_reg) extra_fr2_reg = a + 2;
      if (b > 0 && a + b + 1 > extra_fr2_reg) extra_fr2_reg = a + b + 1;
      break;
    case L51_OP_RETURN:
      if (b > 1 && a + b - 1 > max_reg) max_reg = a + b - 1;
      break;
    case L51_OP_VARARG:
      if (b > 1 && a + b - 1 > max_reg) max_reg = a + b - 1;
      else if (a + 1 > max_reg) max_reg = a + 1;
      break;
    case L51_OP_SETLIST:
      if (a + 1 + b > max_reg) max_reg = a + 1 + b;
      if (c == 0) {
        if (pc51 + 1 >= p->sizecode)
          tr_error(T, "truncated SETLIST in Lua 5.1 bytecode");
        pc51++;
      }
      break;
    case L51_OP_CLOSURE: {
      uint32_t bx = L51_GET_Bx(ins);
      if (a + 1 > max_reg) max_reg = a + 1;
      if (bx >= p->sizep || pc51 + p->p[bx]->nups >= p->sizecode)
        tr_error(T, "invalid CLOSURE in Lua 5.1 bytecode");
      pc51 += p->p[bx]->nups;
      break;
    }
    default: break;
    }
    if (op == L51_OP_LOADBOOL && c != 0 && pc51 + 2 <= p->sizecode)
      is_jtarget[pc51 + 2] = 1;
  }

  /* Detect canonical FORPREP <-> FORLOOP pairs for native BC_FORI/BC_FORL. */
  for (pc51 = 0; pc51 < p->sizecode; pc51++) {
    uint32_t ins = p->code[pc51];
    uint32_t op = L51_GET_OP(ins);
    if (op == L51_OP_SETLIST && L51_GET_C(ins) == 0 && pc51 + 1 < p->sizecode) {
      pc51++; continue;
    }
    if (op == L51_OP_CLOSURE) {
      uint32_t bx = L51_GET_Bx(ins);
      if (bx < p->sizep) pc51 += p->p[bx]->nups;
      continue;
    }
    if (op == L51_OP_FORPREP) {
      int32_t tgt = (int32_t)pc51 + 1 + L51_GET_sBx(ins);
      if (tgt > (int32_t)pc51 && (uint32_t)tgt < p->sizecode) {
        uint32_t loop_ins = p->code[tgt];
        if (L51_GET_OP(loop_ins) == L51_OP_FORLOOP &&
            L51_GET_A(loop_ins) == L51_GET_A(ins) &&
            tgt + 1 + L51_GET_sBx(loop_ins) == (int32_t)pc51 + 1 &&
            for_pair[tgt] == -1) {
          for_pair[pc51] = tgt;
          for_pair[tgt] = (int32_t)pc51;
        }
      }
    }
  }

  /* Track MULTRES producer register for each consumer (CALL B=0, TAILCALL B=0,
  ** RETURN B=0, SETLIST B=0), and compute LJ_FR2 register shift chain.
  */
  {
    int32_t cur_mr_reg = -1;
    int32_t cur_mr_pc = -1;
    for (pc51 = 0; pc51 < p->sizecode; pc51++) {
      uint32_t ins = p->code[pc51];
      uint32_t op = L51_GET_OP(ins);
      uint32_t a = L51_GET_A(ins);
      uint32_t b = L51_GET_B(ins);
      uint32_t c = L51_GET_C(ins);
      if (is_jtarget[pc51]) { cur_mr_reg = -1; cur_mr_pc = -1; }
      if ((op == L51_OP_CALL || op == L51_OP_TAILCALL ||
           op == L51_OP_RETURN || op == L51_OP_SETLIST) && b == 0) {
        mr_prod_reg[pc51] = cur_mr_reg;
      }
      if ((op == L51_OP_CALL && c == 0) || (op == L51_OP_VARARG && b == 0)) {
        cur_mr_reg = (int32_t)a;
        cur_mr_pc = (int32_t)pc51;
      } else {
        cur_mr_reg = -1;
        cur_mr_pc = -1;
      }
      if (op == L51_OP_SETLIST && c == 0 && pc51 + 1 < p->sizecode) pc51++;
      else if (op == L51_OP_CLOSURE) {
        uint32_t bx = L51_GET_Bx(ins);
        if (bx < p->sizep) pc51 += p->p[bx]->nups;
      }
    }
    (void)cur_mr_pc;

    /* Backward pass: propagate +1 shift through CALL/TAILCALL B==0 chains,
    ** and mark MULTRES chains so all fixed-arg MOVEs are emitted BEFORE the
    ** chain head (preserving LuaJIT's invariant that a MULTRES producer is
    ** immediately followed by its consumer with zero intervening instructions).
    */
    for (pc51 = p->sizecode; pc51-- > 1; ) {
      uint32_t ins = p->code[pc51];
      uint32_t op = L51_GET_OP(ins);
      uint32_t b = L51_GET_B(ins);
      if ((op == L51_OP_CALL || op == L51_OP_TAILCALL || op == L51_OP_SETLIST) &&
          b == 0 && !is_jtarget[pc51] && mr_prod_reg[pc51] >= 0) {
        uint32_t prev_op = L51_GET_OP(p->code[pc51 - 1]);
        if ((prev_op == L51_OP_CALL && L51_GET_C(p->code[pc51 - 1]) == 0) ||
            (prev_op == L51_OP_VARARG && L51_GET_B(p->code[pc51 - 1]) == 0)) {
          if (op != L51_OP_SETLIST) {
            uint8_t s = (uint8_t)(mr_shift[pc51] + 1);
            mr_shift[pc51 - 1] = s;
            if (s > max_shift) max_shift = s;
          }
          mr_chain_next[pc51 - 1] = (int32_t)pc51;
          mr_chain_member[pc51] = 1;
        }
      }
    }
    for (pc51 = 0; pc51 < p->sizecode; pc51++) {
      if (mr_chain_next[pc51] >= 0 && !mr_chain_member[pc51])
        mr_chain_head[pc51] = 1;
    }
  }

  /* Compute frame size and lazy scratch registers (stay within Lua 5.1 MAXSTACK=250 & LJ_MAX_SLOTS). */
  if (max_reg < p->numparams + ((p->is_vararg & L51_VARARG_HASARG) ? 1u : 0u))
    max_reg = p->numparams + ((p->is_vararg & L51_VARARG_HASARG) ? 1u : 0u);
  if (max_reg > 250)
    tr_error(T, "register overflow in Lua 5.1 bytecode");
  if (extra_fr2_reg > max_reg)
    max_reg = extra_fr2_reg;
  if (max_reg < 2) max_reg = 2;
  if (max_shift > 0)
    max_reg += max_shift + 1;
  if (max_reg > LJ_MAX_SLOTS)
    tr_error(T, "register overflow in Lua 5.1 bytecode");
  T->tmp0 = max_reg;
  T->tmp1 = max_reg + 1;
  T->tmp2 = max_reg + 2;
  T->framesize = max_reg;

  /* Emit function header placeholder at bc[0]. */
  if (p->is_vararg) T->lj_flags |= PROTO_VARARG;
  tr_emit(T, BCINS_AD((T->lj_flags & PROTO_VARARG) ? BC_FUNCV : BC_FUNCF,
                       T->framesize, 0),
          p->linedefined > 0 ? p->linedefined : 0);

  /* PUC-Rio Lua 5.1 guarantees fresh stack slots [first_nonparam..maxstack-1]
  ** start as nil, and luac5.1 elides OP_LOADNIL at pc==0. Clear them once on
  ** entry (before pcmap[0]) so transpiled .luac never reads stale stack slots.
  */
  {
    uint32_t first_nonparam = p->numparams + ((p->is_vararg & L51_VARARG_HASARG) ? 1u : 0u);
    uint32_t clear_lim = p->maxstacksize > max_reg ? max_reg : p->maxstacksize;
    int32_t pline = p->linedefined > 0 ? p->linedefined : 0;
    if (clear_lim > first_nonparam) {
      if (clear_lim == first_nonparam + 1)
        tr_emit(T, BCINS_AD(BC_KPRI, first_nonparam, 0), pline);
      else
        tr_emit(T, BCINS_AD(BC_KNIL, first_nonparam, clear_lim - 1), pline);
    }
  }

  /* -- Pass 2: Emit LuaJIT 2 bytecode for all 38 Lua 5.1 opcodes ---------- */
  for (pc51 = 0; pc51 < p->sizecode; pc51++) {
    uint32_t ins = p->code[pc51];
    uint32_t op = L51_GET_OP(ins);
    uint32_t a = L51_GET_A(ins);
    uint32_t b = L51_GET_B(ins);
    uint32_t c = L51_GET_C(ins);
    uint32_t bx = L51_GET_Bx(ins);
    int32_t sbx = L51_GET_sBx(ins);
    int32_t line = tr_line(p, pc51);

    T->pcmap[pc51] = T->nbc;

    /* Emit BC_LOOP header for while/repeat loops (backward JMP targets)
    ** that aren't already canonical FORLOOP/TFORLOOP headers.
    */
    if (back_loop_end[pc51] > 0 &&
        !(pc51 > 0 && for_pair[pc51 - 1] >= 0)) {
      uint32_t lpc = tr_emit(T, BCINS_AJ(BC_LOOP, T->framesize, 0), line);
      tr_add_fixup(T, lpc, back_loop_end[pc51]);
    }

    switch (op) {
    case L51_OP_MOVE:
      tr_emit(T, BCINS_AD(BC_MOV, a, b), line);
      break;

    case L51_OP_LOADK:
      tr_emit_loadk(T, a, bx, line);
      break;

    case L51_OP_LOADBOOL:
      tr_emit(T, BCINS_AD(BC_KPRI, a, b ? 2 : 1), line);
      if (c != 0) {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
      }
      break;

    case L51_OP_LOADNIL:
      if (a == b)
        tr_emit(T, BCINS_AD(BC_KPRI, a, 0), line);
      else if (a < b)
        tr_emit(T, BCINS_AD(BC_KNIL, a, b), line);
      break;

    case L51_OP_GETUPVAL:
      tr_emit(T, BCINS_AD(BC_UGET, a, b), line);
      break;

    case L51_OP_GETGLOBAL: {
      if (bx >= p->sizek || p->k[bx].type != L51_TSTRING)
        tr_error(T, "bad GETGLOBAL constant in Lua 5.1 bytecode");
      tr_emit(T, BCINS_AD(BC_GGET, a, tr_global_slot(T, bx)), line);
      break;
    }

    case L51_OP_GETTABLE: {
      if (L51_ISK(c)) {
        uint32_t kidx = L51_INDEXK(c);
        if (kidx >= p->sizek) tr_error(T, "bad GETTABLE constant");
        if (p->k[kidx].type == L51_TSTRING) {
          uint32_t sidx = tr_add_str(T, p->k[kidx].sval);
          if (sidx <= 255) {
            tr_emit(T, BCINS_ABC(BC_TGETS, a, b, sidx), line);
            break;
          }
        } else if (p->k[kidx].type == L51_TNUMBER) {
          lua_Number n = p->k[kidx].nval;
          int32_t iv = (int32_t)n;
          /* Key 0 lives in hash part (PR-6), so only use TGETB for 1..255. */
          if ((lua_Number)iv == n && iv >= 1 && iv <= 255) {
            tr_emit(T, BCINS_ABC(BC_TGETB, a, b, (uint32_t)iv), line);
            break;
          }
        }
        tr_emit_loadk(T, T->tmp0, kidx, line);
        tr_emit(T, BCINS_ABC(BC_TGETV, a, b, T->tmp0), line);
      } else {
        tr_emit(T, BCINS_ABC(BC_TGETV, a, b, c), line);
      }
      break;
    }

    case L51_OP_SETGLOBAL: {
      if (bx >= p->sizek || p->k[bx].type != L51_TSTRING)
        tr_error(T, "bad SETGLOBAL constant in Lua 5.1 bytecode");
      tr_emit(T, BCINS_AD(BC_GSET, a, tr_global_slot(T, bx)), line);
      break;
    }

    case L51_OP_SETUPVAL:
      tr_emit(T, BCINS_AD(BC_USETV, b, a), line);
      break;

    case L51_OP_SETTABLE: {
      uint32_t rv = tr_mat_rk(T, c, T->tmp1, line);
      if (L51_ISK(b)) {
        uint32_t kidx = L51_INDEXK(b);
        if (kidx >= p->sizek) tr_error(T, "bad SETTABLE constant");
        if (p->k[kidx].type == L51_TSTRING) {
          uint32_t sidx = tr_add_str(T, p->k[kidx].sval);
          if (sidx <= 255) {
            tr_emit(T, BCINS_ABC(BC_TSETS, rv, a, sidx), line);
            break;
          }
        } else if (p->k[kidx].type == L51_TNUMBER) {
          lua_Number n = p->k[kidx].nval;
          int32_t iv = (int32_t)n;
          if ((lua_Number)iv == n && iv >= 1 && iv <= 255) {
            tr_emit(T, BCINS_ABC(BC_TSETB, rv, a, (uint32_t)iv), line);
            break;
          }
        }
        tr_emit_loadk(T, T->tmp0, kidx, line);
        tr_emit(T, BCINS_ABC(BC_TSETV, rv, a, T->tmp0), line);
      } else {
        tr_emit(T, BCINS_ABC(BC_TSETV, rv, a, b), line);
      }
      break;
    }

    case L51_OP_NEWTABLE: {
      uint32_t na = l51_fb2int(b);
      uint32_t nh = l51_fb2int(c);
      uint32_t asize = na ? (na + 1u) : 0u;
      uint32_t hbits = hsize2hbits(nh);
      if (asize > 0x7ffu) asize = 0x7ffu;
      if (hbits > 31u) hbits = 31u;
      tr_emit(T, BCINS_AD(BC_TNEW, a, asize | (hbits << 11)), line);
      break;
    }

    case L51_OP_SELF: {
      /* R(A+1) := R(B); R(A) := R(B)[RK(C)] */
      uint32_t rc = c;
      if (!L51_ISK(c) && c == a + 1) {
        tr_emit(T, BCINS_AD(BC_MOV, T->tmp2, c), line);
        rc = T->tmp2;
      }
      tr_emit(T, BCINS_AD(BC_MOV, a + 1, b), line);
      if (L51_ISK(rc)) {
        uint32_t kidx = L51_INDEXK(rc);
        if (kidx >= p->sizek) tr_error(T, "bad SELF constant");
        if (p->k[kidx].type == L51_TSTRING) {
          uint32_t sidx = tr_add_str(T, p->k[kidx].sval);
          if (sidx <= 255) {
            tr_emit(T, BCINS_ABC(BC_TGETS, a, a + 1, sidx), line);
            break;
          }
        }
        tr_emit_loadk(T, T->tmp0, kidx, line);
        tr_emit(T, BCINS_ABC(BC_TGETV, a, a + 1, T->tmp0), line);
      } else {
        tr_emit(T, BCINS_ABC(BC_TGETV, a, a + 1, rc), line);
      }
      break;
    }

    case L51_OP_ADD: case L51_OP_SUB: case L51_OP_MUL:
    case L51_OP_DIV: case L51_OP_MOD: {
      uint32_t delta = op - L51_OP_ADD;
      if (!L51_ISK(b) && L51_ISK(c)) {
        uint32_t kidx = L51_INDEXK(c);
        if (kidx < p->sizek && p->k[kidx].type == L51_TNUMBER) {
          uint32_t nidx = tr_add_num(T, p->k[kidx].nval);
          if (nidx <= 255) {
            tr_emit(T, BCINS_ABC((BCOp)(BC_ADDVN + delta), a, b, nidx), line);
            break;
          }
        }
      } else if (L51_ISK(b) && !L51_ISK(c)) {
        uint32_t kidx = L51_INDEXK(b);
        if (kidx < p->sizek && p->k[kidx].type == L51_TNUMBER) {
          uint32_t nidx = tr_add_num(T, p->k[kidx].nval);
          if (nidx <= 255) {
            tr_emit(T, BCINS_ABC((BCOp)(BC_ADDNV + delta), a, c, nidx), line);
            break;
          }
        }
      }
      {
        uint32_t rb = tr_mat_rk(T, b, T->tmp0, line);
        uint32_t rc = tr_mat_rk(T, c, T->tmp1, line);
        tr_emit(T, BCINS_ABC((BCOp)(BC_ADDVV + delta), a, rb, rc), line);
      }
      break;
    }

    case L51_OP_POW: {
      uint32_t rb = tr_mat_rk(T, b, T->tmp0, line);
      uint32_t rc = tr_mat_rk(T, c, T->tmp1, line);
      tr_emit(T, BCINS_ABC(BC_POW, a, rb, rc), line);
      break;
    }

    case L51_OP_UNM:
      tr_emit(T, BCINS_AD(BC_UNM, a, b), line);
      break;

    case L51_OP_NOT:
      tr_emit(T, BCINS_AD(BC_NOT, a, b), line);
      break;

    case L51_OP_LEN:
      tr_emit(T, BCINS_AD(BC_LEN, a, b), line);
      break;

    case L51_OP_CONCAT:
      tr_emit(T, BCINS_ABC(BC_CAT, a, b, c), line);
      break;

    case L51_OP_JMP: {
      uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
      tr_add_fixup(T, jpc, (int32_t)pc51 + 1 + sbx);
      break;
    }

    case L51_OP_EQ: case L51_OP_LT: case L51_OP_LE: {
      uint32_t rb = tr_mat_rk(T, b, T->tmp0, line);
      uint32_t rc = tr_mat_rk(T, c, T->tmp1, line);
      int next_is_jmp = (pc51 + 1 < p->sizecode &&
                         L51_GET_OP(p->code[pc51 + 1]) == L51_OP_JMP &&
                         !is_jtarget[pc51 + 1]);
      BCOp cmp_op;
      int want_true = (a != 0);
      int cond_jump = next_is_jmp ? want_true : !want_true;
      if (op == L51_OP_EQ)
        cmp_op = cond_jump ? BC_ISEQV : BC_ISNEV;
      else if (op == L51_OP_LT)
        cmp_op = cond_jump ? BC_ISLT : BC_ISGE;
      else
        cmp_op = cond_jump ? BC_ISLE : BC_ISGT;

      tr_emit(T, BCINS_AD(cmp_op, rb, rc), line);
      {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        if (next_is_jmp) {
          int32_t tgt = (int32_t)pc51 + 2 + L51_GET_sBx(p->code[pc51 + 1]);
          tr_add_fixup(T, jpc, tgt);
          pc51++;
          T->pcmap[pc51] = T->nbc;
        } else {
          tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
        }
      }
      break;
    }

    case L51_OP_TEST: {
      int next_is_jmp = (pc51 + 1 < p->sizecode &&
                         L51_GET_OP(p->code[pc51 + 1]) == L51_OP_JMP &&
                         !is_jtarget[pc51 + 1]);
      int want_true = (c != 0);
      int cond_jump = next_is_jmp ? want_true : !want_true;
      tr_emit(T, BCINS_AD(cond_jump ? BC_IST : BC_ISF, 0, a), line);
      {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        if (next_is_jmp) {
          int32_t tgt = (int32_t)pc51 + 2 + L51_GET_sBx(p->code[pc51 + 1]);
          tr_add_fixup(T, jpc, tgt);
          pc51++;
          T->pcmap[pc51] = T->nbc;
        } else {
          tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
        }
      }
      break;
    }

    case L51_OP_TESTSET: {
      int next_is_jmp = (pc51 + 1 < p->sizecode &&
                         L51_GET_OP(p->code[pc51 + 1]) == L51_OP_JMP &&
                         !is_jtarget[pc51 + 1]);
      int want_true = (c != 0);
      if (next_is_jmp) {
        tr_emit(T, BCINS_AD(want_true ? BC_ISTC : BC_ISFC, a, b), line);
        {
          uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          int32_t tgt = (int32_t)pc51 + 2 + L51_GET_sBx(p->code[pc51 + 1]);
          tr_add_fixup(T, jpc, tgt);
          pc51++;
          T->pcmap[pc51] = T->nbc;
        }
      } else {
        tr_emit(T, BCINS_AD(want_true ? BC_ISF : BC_IST, 0, b), line);
        {
          uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
        }
        tr_emit(T, BCINS_AD(BC_MOV, a, b), line);
      }
      break;
    }

    case L51_OP_CALL:
    case L51_OP_TAILCALL: {
      uint32_t sh = mr_shift[pc51];
      uint32_t dst = a + sh;
      int is_tail = (op == L51_OP_TAILCALL);
      if (b > 0) {
        uint32_t nargs = b - 1;
        uint32_t k;
        /* Shift args up by (sh + LJ_FR2) in reverse order. */
        for (k = nargs; k >= 1; k--)
          tr_emit(T, BCINS_AD(BC_MOV, dst + LJ_FR2 + k, a + k), line);
        if (sh > 0)
          tr_emit(T, BCINS_AD(BC_MOV, dst, a), line);
        /* If this CALL is the head of a MULTRES chain, pre-align all outer
        ** CALLM/CALLMT fixed args NOW (before BC_CALL) so BC_CALL is
        ** immediately followed by BC_CALLM with zero intervening MOVEs!
        */
        if (mr_chain_head[pc51]) {
          int32_t cur = mr_chain_next[pc51];
          while (cur >= 0) {
            uint32_t cins = p->code[cur];
            uint32_t cop = L51_GET_OP(cins);
            if ((cop == L51_OP_CALL || cop == L51_OP_TAILCALL) && L51_GET_B(cins) == 0) {
              uint32_t ca = L51_GET_A(cins);
              uint32_t csh = mr_shift[cur];
              uint32_t cdst = ca + csh;
              int32_t cm = mr_prod_reg[cur];
              uint32_t cnfixed = (cm > (int32_t)ca) ? (uint32_t)(cm - (int32_t)ca - 1) : 0u;
              uint32_t ck;
              for (ck = cnfixed; ck >= 1; ck--)
                tr_emit(T, BCINS_AD(BC_MOV, cdst + LJ_FR2 + ck, ca + ck), line);
              if (csh > 0)
                tr_emit(T, BCINS_AD(BC_MOV, cdst, ca), line);
            } else if (cop == L51_OP_SETLIST && L51_GET_B(cins) == 0) {
              uint32_t sa = L51_GET_A(cins);
              uint32_t sc = L51_GET_C(cins);
              uint32_t sidx0, smreg, snfixed, si;
              int32_t sm = mr_prod_reg[cur];
              if (sc == 0 && (uint32_t)cur + 1 < p->sizecode)
                sc = p->code[cur + 1];
              sidx0 = (sc - 1u) * 50u + 1u;
              smreg = (sm > (int32_t)sa) ? (uint32_t)sm : (sa + 1u);
              snfixed = smreg - sa - 1u;
              for (si = 1; si <= snfixed; si++) {
                uint32_t sk = sidx0 + si - 1u;
                if (sk <= 255u) {
                  tr_emit(T, BCINS_ABC(BC_TSETB, sa + si, sa, sk), line);
                } else {
                  uint32_t nidx = tr_add_num(T, (lua_Number)sk);
                  if (nidx & TR_KEXT_FLAG) tr_emit_kext(T, T->tmp0, nidx, line);
                  else tr_emit(T, BCINS_AD(BC_KNUM, T->tmp0, nidx), line);
                  tr_emit(T, BCINS_ABC(BC_TSETV, sa + si, sa, T->tmp0), line);
                }
              }
              if (smreg - 1u != sa)
                tr_emit(T, BCINS_AD(BC_MOV, smreg - 1u, sa), line);
            }
            cur = mr_chain_next[cur];
          }
        }
        if (is_tail) {
          tr_emit(T, BCINS_AD(BC_CALLT, dst, b), line);
          tr_emit(T, BCINS_AD(BC_RETM, dst, 0), line);
        } else {
          tr_emit(T, BCINS_ABC(BC_CALL, dst, c, b), line);
        }
      } else {
        /* B == 0: MULTRES arguments starting at M = mr_prod_reg[pc51]. */
        int32_t m = mr_prod_reg[pc51];
        uint32_t nfixed = (m > (int32_t)a) ? (uint32_t)(m - (int32_t)a - 1) : 0u;
        if (!mr_chain_member[pc51]) {
          uint32_t k;
          for (k = nfixed; k >= 1; k--)
            tr_emit(T, BCINS_AD(BC_MOV, dst + LJ_FR2 + k, a + k), line);
          if (sh > 0)
            tr_emit(T, BCINS_AD(BC_MOV, dst, a), line);
        }
        if (is_tail) {
          tr_emit(T, BCINS_AD(BC_CALLMT, dst, nfixed), line);
          tr_emit(T, BCINS_AD(BC_RETM, dst, 0), line);
        } else {
          tr_emit(T, BCINS_ABC(BC_CALLM, dst, c, nfixed), line);
        }
      }
      break;
    }

    case L51_OP_RETURN: {
      if (b > 0 && p->sizep > 0) tr_emit(T, BCINS_AJ(BC_UCLO, 0, 0), line);
      if (b == 1) {
        tr_emit(T, BCINS_AD(BC_RET0, a, 1), line);
      } else if (b == 2) {
        tr_emit(T, BCINS_AD(BC_RET1, a, 2), line);
      } else if (b > 2) {
        tr_emit(T, BCINS_AD(BC_RET, a, b), line);
      } else {
        int32_t m = mr_prod_reg[pc51];
        uint32_t nfixed = (m >= (int32_t)a) ? (uint32_t)(m - (int32_t)a) : 0u;
        tr_emit(T, BCINS_AD(BC_RETM, a, nfixed), line);
      }
      break;
    }

    case L51_OP_FORPREP: {
      if (for_pair[pc51] >= 0) {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_FORI, a, 0), line);
        tr_add_fixup(T, jpc, for_pair[pc51] + 1);
      } else {
        /* Non-canonical/obfuscated FORPREP fallback. */
        tr_emit(T, BCINS_ABC(BC_SUBVV, a, a, a + 2), line);
        {
          uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          tr_add_fixup(T, jpc, (int32_t)pc51 + 1 + sbx);
        }
      }
      break;
    }

    case L51_OP_FORLOOP: {
      if (for_pair[pc51] >= 0) {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_FORL, a, 0), line);
        tr_add_fixup(T, jpc, (int32_t)pc51 + 1 + sbx);
      } else {
        /* Non-canonical/obfuscated FORLOOP fallback:
        ** R(A) += R(A+2)
        ** if (step > 0 ? idx <= stop : stop <= idx) { R(A+3)=R(A); goto tgt; }
        */
        uint32_t j_neg, j_exit1, j_exit2, j_ok, pc_neg, pc_ok, pc_exit;
        tr_emit(T, BCINS_ABC(BC_ADDVV, a, a, a + 2), line);
        tr_emit(T, BCINS_AD(BC_KSHORT, T->tmp0, 0), line);
        tr_emit(T, BCINS_AD(BC_ISLT, a + 2, T->tmp0), line);
        j_neg = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        /* step >= 0: if not (idx <= stop) goto exit */
        tr_emit(T, BCINS_AD(BC_ISGT, a, a + 1), line);
        j_exit1 = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        j_ok = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        /* step < 0: if not (stop <= idx) goto exit */
        pc_neg = T->nbc;
        tr_emit(T, BCINS_AD(BC_ISGT, a + 1, a), line);
        j_exit2 = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
        pc_ok = T->nbc;
        tr_emit(T, BCINS_AD(BC_MOV, a + 3, a), line);
        {
          uint32_t j_back = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          tr_add_fixup(T, j_back, (int32_t)pc51 + 1 + sbx);
        }
        pc_exit = T->nbc;
        setbc_j(&T->bc[j_neg], (int32_t)pc_neg - (int32_t)(j_neg + 1));
        setbc_j(&T->bc[j_ok], (int32_t)pc_ok - (int32_t)(j_ok + 1));
        setbc_j(&T->bc[j_exit1], (int32_t)pc_exit - (int32_t)(j_exit1 + 1));
        setbc_j(&T->bc[j_exit2], (int32_t)pc_exit - (int32_t)(j_exit2 + 1));
      }
      break;
    }

    case L51_OP_TFORLOOP: {
      int next_is_jmp = (pc51 + 1 < p->sizecode &&
                         L51_GET_OP(p->code[pc51 + 1]) == L51_OP_JMP &&
                         L51_GET_sBx(p->code[pc51 + 1]) < 0 &&
                         !is_jtarget[pc51 + 1]);
      tr_emit(T, BCINS_ABC(BC_ITERC, a + 3, c + 1, 3), line);
      if (next_is_jmp) {
        uint32_t jpc = tr_emit(T, BCINS_AJ(BC_ITERL, a + 3, 0), line);
        int32_t tgt = (int32_t)pc51 + 2 + L51_GET_sBx(p->code[pc51 + 1]);
        tr_add_fixup(T, jpc, tgt);
        pc51++;
        T->pcmap[pc51] = T->nbc;
      } else {
        /* Non-canonical TFORLOOP: if R(A+3) ~= nil then R(A+2)=R(A+3) else skip next. */
        tr_emit(T, BCINS_AD(BC_ISEQP, a + 3, 0), line);
        {
          uint32_t jpc = tr_emit(T, BCINS_AJ(BC_JMP, T->framesize, 0), line);
          tr_add_fixup(T, jpc, (int32_t)pc51 + 2);
        }
        tr_emit(T, BCINS_AD(BC_MOV, a + 2, a + 3), line);
      }
      break;
    }

    case L51_OP_SETLIST: {
      uint32_t setlist_pc = pc51;
      uint32_t cval = c;
      uint32_t idx0;
      if (cval == 0) {
        if (pc51 + 1 >= p->sizecode)
          tr_error(T, "truncated SETLIST in Lua 5.1 bytecode");
        pc51++;
        cval = p->code[pc51];
        T->pcmap[pc51] = T->nbc;
      }
      idx0 = (cval - 1u) * 50u + 1u;
      if (b > 0) {
        uint32_t i;
        if (idx0 + b - 1u > 32767u && idx0 < 32767u * 32767u) {
          /* Synthesize indices >= 32768 via T->tmp0 (running index) and T->tmp1 (1)
          ** with zero constant-pool entries so giant precompiled .luac tables work too.
          */
          uint32_t q = idx0 / 32767u;
          uint32_t r = idx0 % 32767u;
          tr_emit(T, BCINS_AD(BC_KSHORT, T->tmp0, q), line);
          tr_emit(T, BCINS_AD(BC_KSHORT, T->tmp1, 32767), line);
          tr_emit(T, BCINS_ABC(BC_MULVV, T->tmp0, T->tmp0, T->tmp1), line);
          if (r > 0) {
            tr_emit(T, BCINS_AD(BC_KSHORT, T->tmp1, r), line);
            tr_emit(T, BCINS_ABC(BC_ADDVV, T->tmp0, T->tmp0, T->tmp1), line);
          }
          if (b > 1)
            tr_emit(T, BCINS_AD(BC_KSHORT, T->tmp1, 1), line);
          for (i = 1; i <= b; i++) {
            tr_emit(T, BCINS_ABC(BC_TSETV, a + i, a, T->tmp0), line);
            if (i < b)
              tr_emit(T, BCINS_ABC(BC_ADDVV, T->tmp0, T->tmp0, T->tmp1), line);
          }
        } else {
          for (i = 1; i <= b; i++) {
            uint32_t k = idx0 + i - 1u;
            if (k <= 255u) {
              tr_emit(T, BCINS_ABC(BC_TSETB, a + i, a, k), line);
            } else if (k <= 32767u) {
              tr_emit(T, BCINS_AD(BC_KSHORT, T->tmp0, k), line);
              tr_emit(T, BCINS_ABC(BC_TSETV, a + i, a, T->tmp0), line);
            } else {
              uint32_t nidx = tr_add_num(T, (lua_Number)k);
              if (nidx & TR_KEXT_FLAG) tr_emit_kext(T, T->tmp0, nidx, line);
              else tr_emit(T, BCINS_AD(BC_KNUM, T->tmp0, nidx), line);
              tr_emit(T, BCINS_ABC(BC_TSETV, a + i, a, T->tmp0), line);
            }
          }
        }
      } else {
        /* B == 0: store fixed items a+1..m-1 (if not already pre-emitted before
        ** the MULTRES chain head), then BC_TSETM for MULTRES at m.
        */
        int32_t m = mr_prod_reg[setlist_pc];
        uint32_t mreg = (m > (int32_t)a) ? (uint32_t)m : (a + 1u);
        uint32_t nfixed = mreg - a - 1u;
        uint32_t i;
        TValue biased;
        if (!mr_chain_member[setlist_pc]) {
          for (i = 1; i <= nfixed; i++) {
            uint32_t k = idx0 + i - 1u;
            if (k <= 255u) {
              tr_emit(T, BCINS_ABC(BC_TSETB, a + i, a, k), line);
            } else {
              uint32_t nidx = tr_add_num(T, (lua_Number)k);
              if (nidx & TR_KEXT_FLAG) tr_emit_kext(T, T->tmp0, nidx, line);
              else tr_emit(T, BCINS_AD(BC_KNUM, T->tmp0, nidx), line);
              tr_emit(T, BCINS_ABC(BC_TSETV, a + i, a, T->tmp0), line);
            }
          }
          if (mreg - 1u != a)
            tr_emit(T, BCINS_AD(BC_MOV, mreg - 1u, a), line);
        }
        biased.u32.lo = idx0 + nfixed;
        biased.u32.hi = 0x43300000u;
        tr_emit(T, BCINS_AD(BC_TSETM, mreg, tr_add_num_pinned(T, biased)), line);
      }
      break;
    }

    case L51_OP_CLOSE:
      tr_emit(T, BCINS_AJ(BC_UCLO, a, 0), line);
      break;

    case L51_OP_CLOSURE: {
      L51Proto *child;
      uint16_t child_uv[256];
      uint32_t u;
      GCproto *cpt;
      uint32_t cidx;
      if (bx >= p->sizep)
        tr_error(T, "bad CLOSURE proto index in Lua 5.1 bytecode");
      child = p->p[bx];
      if (pc51 + child->nups >= p->sizecode)
        tr_error(T, "truncated CLOSURE pseudo-ops in Lua 5.1 bytecode");
      for (u = 0; u < child->nups; u++) {
        uint32_t pins = p->code[++pc51];
        uint32_t pop = L51_GET_OP(pins);
        uint32_t pb = L51_GET_B(pins);
        T->pcmap[pc51] = T->nbc;
        if (pop == L51_OP_MOVE)
          child_uv[u] = (uint16_t)(pb | PROTO_UV_LOCAL);
        else if (pop == L51_OP_GETUPVAL)
          child_uv[u] = (uint16_t)pb;
        else
          tr_error(T, "invalid CLOSURE upvalue pseudo-op in Lua 5.1 bytecode");
      }
      cpt = tr_proto(R, child, child_uv, child->nups);
      l51_anchor_obj(R, obj2gco(cpt), LJ_TPROTO);
      cidx = tr_add_kgc_pinned(T, obj2gco(cpt));
      T->lj_flags |= PROTO_CHILD;
      tr_emit(T, BCINS_AD(BC_FNEW, a, cidx), line);
      break;
    }

    case L51_OP_VARARG: {
      uint32_t sh = mr_shift[pc51];
      if (mr_chain_head[pc51]) {
        int32_t cur = mr_chain_next[pc51];
        while (cur >= 0) {
          uint32_t cins = p->code[cur];
          uint32_t cop = L51_GET_OP(cins);
          if ((cop == L51_OP_CALL || cop == L51_OP_TAILCALL) && L51_GET_B(cins) == 0) {
            uint32_t ca = L51_GET_A(cins);
            uint32_t csh = mr_shift[cur];
            uint32_t cdst = ca + csh;
            int32_t cm = mr_prod_reg[cur];
            uint32_t cnfixed = (cm > (int32_t)ca) ? (uint32_t)(cm - (int32_t)ca - 1) : 0u;
            uint32_t ck;
            for (ck = cnfixed; ck >= 1; ck--)
              tr_emit(T, BCINS_AD(BC_MOV, cdst + LJ_FR2 + ck, ca + ck), line);
            if (csh > 0)
              tr_emit(T, BCINS_AD(BC_MOV, cdst, ca), line);
          } else if (cop == L51_OP_SETLIST && L51_GET_B(cins) == 0) {
            uint32_t sa = L51_GET_A(cins);
            uint32_t sc = L51_GET_C(cins);
            uint32_t sidx0, smreg, snfixed, si;
            int32_t sm = mr_prod_reg[cur];
            if (sc == 0 && (uint32_t)cur + 1 < p->sizecode)
              sc = p->code[cur + 1];
            sidx0 = (sc - 1u) * 50u + 1u;
            smreg = (sm > (int32_t)sa) ? (uint32_t)sm : (sa + 1u);
            snfixed = smreg - sa - 1u;
            for (si = 1; si <= snfixed; si++) {
              uint32_t sk = sidx0 + si - 1u;
              if (sk <= 255u) {
                tr_emit(T, BCINS_ABC(BC_TSETB, sa + si, sa, sk), line);
              } else {
                uint32_t nidx = tr_add_num(T, (lua_Number)sk);
                if (nidx & TR_KEXT_FLAG) tr_emit_kext(T, T->tmp0, nidx, line);
                else tr_emit(T, BCINS_AD(BC_KNUM, T->tmp0, nidx), line);
                tr_emit(T, BCINS_ABC(BC_TSETV, sa + si, sa, T->tmp0), line);
              }
            }
            if (smreg - 1u != sa)
              tr_emit(T, BCINS_AD(BC_MOV, smreg - 1u, sa), line);
          }
          cur = mr_chain_next[cur];
        }
      }
      tr_emit(T, BCINS_ABC(BC_VARG, a + sh, b, p->numparams), line);
      break;
    }

    default:
      tr_error(T, "unknown opcode in Lua 5.1 bytecode");
    }
  }

  T->pcmap[p->sizecode] = T->nbc;

  /* Ensure function ends with a return instruction. */
  if (T->nbc <= 1 || !bc_isret_or_tail(bc_op(T->bc[T->nbc - 1]))) {
    int32_t lline = tr_line(p, p->sizecode ? p->sizecode - 1 : 0);
    if (p->sizep > 0) tr_emit(T, BCINS_AJ(BC_UCLO, 0, 0), lline);
    tr_emit(T, BCINS_AD(BC_RET0, 0, 1), lline);
  }

  /* Finalize lazy scratch-register frame size on header & BC_LOOP hints. */
  if (T->framesize > LJ_MAX_SLOTS)
    tr_error(T, "register overflow in Lua 5.1 bytecode");
  setbc_a(&T->bc[0], T->framesize);
  for (pc51 = 1; pc51 < T->nbc; pc51++) {
    if (bc_op(T->bc[pc51]) == BC_LOOP)
      setbc_a(&T->bc[pc51], T->framesize);
  }

  /* -- Pass 3: Resolve all jump targets ----------------------------------- */
  {
    uint32_t i;
    int need_relax = 0;
    LJ_STATIC_ASSERT(sizeof(BCLine) == sizeof(int32_t));
    for (i = 0; i < T->nfixups; i++) {
      uint32_t lj_pc = T->fixups[i].lj_pc;
      int32_t tgt51 = T->fixups[i].target51;
      uint32_t tgt_lj;
      int32_t delta;
      if (tgt51 < 0 || (uint32_t)tgt51 > p->sizecode)
        tr_error(T, "jump target out of bounds in Lua 5.1 bytecode");
      tgt_lj = T->pcmap[tgt51];
      delta = (int32_t)tgt_lj - (int32_t)(lj_pc + 1);
      if (LJ_UNLIKELY(delta < -32768 || delta > 32767)) {
        if (bc_op(T->bc[lj_pc]) == BC_LOOP)
          setbc_j(&T->bc[lj_pc], 0);
        else
          need_relax = 1;
      } else {
        setbc_j(&T->bc[lj_pc], delta);
      }
    }
    if (LJ_UNLIKELY(need_relax)) {
      int32_t *tgt_in = (int32_t *)malloc(T->nbc * sizeof(int32_t));
      BCIns *bc_out = NULL;
      BCLine *lines_out = NULL;
      uint32_t *orig_to_new = NULL;
      uint32_t new_nbc = 0, pc;
      int rc;
      if (!tgt_in) tr_error(T, "out of memory");
      for (pc = 0; pc < T->nbc; pc++) {
        BCOp op = (pc > 0) ? bc_op(T->bc[pc]) : BC_FUNCF;
        if (pc > 0 && bcmode_d(op) == BCMjump) {
          int32_t j = (int32_t)bc_j(T->bc[pc]);
          if (op == BC_LOOP && (j == -1 || j == 0)) tgt_in[pc] = -1;
          else tgt_in[pc] = (int32_t)(pc + 1u) + j;
        } else {
          tgt_in[pc] = -1;
        }
      }
      for (i = 0; i < T->nfixups; i++) {
        uint32_t lj_pc = T->fixups[i].lj_pc;
        uint32_t tgt_lj = T->pcmap[T->fixups[i].target51];
        int32_t delta = (int32_t)tgt_lj - (int32_t)(lj_pc + 1);
        if (bc_op(T->bc[lj_pc]) == BC_LOOP && (delta < -32768 || delta > 32767))
          tgt_in[lj_pc] = -1;
        else
          tgt_in[lj_pc] = (int32_t)tgt_lj;
      }
      rc = sj_relax_wide_jmps(T->bc, (const BCLine *)T->bcline, tgt_in, T->nbc,
                              (uint8_t)T->framesize,
                              &bc_out, &lines_out, &new_nbc, &orig_to_new);
      free(tgt_in);
      if (rc == -1) tr_error(T, "out of memory");
      if (rc != 0) tr_error(T, "control structure too long in Lua 5.1 bytecode");
      free(T->bc);
      free(T->bcline);
      T->bc = bc_out;
      T->bcline = (int32_t *)lines_out;
      T->nbc = new_nbc;
      T->capbc = new_nbc;
      for (pc = 0; pc <= p->sizecode; pc++)
        T->pcmap[pc] = orig_to_new[T->pcmap[pc]];
      free(orig_to_new);
    }
  }

  /* If this function has child protos, ensure returns close open upvalues via UCLO
  ** (or LuaJIT's BC_RET* handles closing if needed? In LuaJIT, lj_parse emits
  ** BC_UCLO before RET when PROTO_CHILD is set; Lua 5.1 emits OP_CLOSE for blocks
  ** and relies on luaF_close on return! In LuaJIT vm_x64.dasc, BC_RET* does NOT
  ** auto-close upvalues unless BC_UCLO was emitted! So prepend BC_UCLO 0, 0 before
  ** every RET* when PROTO_CHILD is set — wait: inserting changes PCs, so even
  ** cleaner: emit BC_UCLO right in L51_OP_RETURN? Better: check if we know
  ** has_child before Pass 2 — WE DO! p->sizep > 0 tells us BEFORE Pass 2!!).
  */
  /* Note: handle PROTO_CHILD upvalue closing cleanly by checking p->sizep in
  ** a dedicated post-check or patching: actually if we didn't emit UCLO before
  ** RET when p->sizep > 0, upvalues captured from function-level locals wouldn't
  ** close on return! Let's check: we can do a clean tiny check below? No, even
  ** better — check right in L51_OP_RETURN using (p->sizep > 0)! Let's patch
  ** L51_OP_RETURN/L51_OP_TAILCALL below if needed! */

  /* -- Build native LuaJIT GCproto ---------------------------------------- */
  {
    MSize sizebc = T->nbc;
    MSize sizekgc = T->nkgc;
    MSize sizekn = T->nkn;
    MSize sizeuv = T->uv_count;
    BCLine firstline = p->linedefined > 0 ? p->linedefined : 0;
    BCLine maxline = firstline;
    BCLine numline;
    MSize i;
    size_t sizept, ofsk, ofsuv, ofsli, ofsdbg, ofsvar;
    SBuf *sb = &T->dbg_sb;
    int has_dbg = (p->sizelineinfo > 0 || p->sizelocvars > 0 || p->sizeupvalues > 0);

    for (i = 1; i < sizebc; i++) {
      if (firstline > 0 && T->bcline[i] > 0 && T->bcline[i] < firstline)
        firstline = T->bcline[i];
      if (T->bcline[i] > maxline)
        maxline = T->bcline[i];
    }
    if (p->lastlinedefined > maxline) maxline = p->lastlinedefined;
    numline = (maxline >= firstline) ? (maxline - firstline) : 0;
    /* In LuaJIT, main chunks are identified by (firstline == 0 && numline > 0). */
    if (firstline == 0 && numline == 0) numline = 1;

    /* Build uvinfo + varinfo buffer (owned by T->dbg_sb for unwind safety). */
    for (i = 0; i < sizeuv; i++) {
      GCstr *uvs = (i < p->sizeupvalues && p->upvalues[i]) ? p->upvalues[i] : NULL;
      if (uvs) {
        lj_buf_putmem(sb, strdata(uvs), uvs->len + 1);
      } else {
        lj_buf_putb(sb, '\0');
      }
    }
    ofsvar = sbuflen(sb);
    if (p->sizelocvars > 0) {
      BCPos lastpc = 0;
      for (i = 0; i < p->sizelocvars; i++) {
        GCstr *vn = p->locvars[i].varname;
        uint32_t spc51 = p->locvars[i].startpc;
        uint32_t epc51 = p->locvars[i].endpc;
        BCPos spc, epc;
        char *wp;
        if (spc51 > p->sizecode) spc51 = p->sizecode;
        if (epc51 > p->sizecode) epc51 = p->sizecode;
        spc = (spc51 == 0) ? 0 : T->pcmap[spc51];
        epc = T->pcmap[epc51];
        if (spc < lastpc) spc = lastpc;
        if (epc < spc) epc = spc;
        if (vn && vn->len > 0) {
          lj_buf_putmem(sb, strdata(vn), vn->len + 1);
        } else {
          lj_buf_putmem(sb, "(*local)", 9);
        }
        wp = lj_buf_more(sb, 10);
        wp = lj_strfmt_wuleb128(wp, spc - lastpc);
        wp = lj_strfmt_wuleb128(wp, epc - spc);
        sb->w = wp;
        lastpc = spc;
      }
    }
    lj_buf_putb(sb, '\0');

    {
      MSize sizeli = has_dbg
        ? ((sizebc - 1) << (numline < 256 ? 0 : numline < 65536 ? 1 : 2))
        : 0;
      size_t sizevar = has_dbg ? sbuflen(sb) : 0;

      sizept = sizeof(GCproto) + sizebc * sizeof(BCIns) + sizekgc * sizeof(GCRef);
      sizept = (sizept + sizeof(TValue) - 1) & ~(sizeof(TValue) - 1);
      ofsk = sizept; sizept += sizekn * sizeof(TValue);
      ofsuv = sizept; sizept += ((sizeuv + 1) & ~1u) * 2;
      ofsli = sizept; sizept += sizeli;
      ofsdbg = sizept; sizept += sizevar;

      pt = (GCproto *)lj_mem_newgco_t(T->L, (MSize)sizept, SJ_PROF_ALLOC_PROTO);
      pt->gct = ~LJ_TPROTO;
      pt->sizept = (MSize)sizept;
      pt->numparams = p->numparams;
      pt->framesize = (uint8_t)T->framesize;
      pt->sizebc = sizebc;
      pt->sizekgc = sizekgc;
      pt->sizekn = sizekn;
      pt->sizeuv = (uint8_t)sizeuv;
      pt->flags = T->lj_flags;
      pt->sj_flags = 0;
      if (p->is_vararg & L51_VARARG_HASARG) pt->sj_flags |= SJ_PROTO_HASARG;
      if (p->is_vararg & L51_VARARG_NEEDSARG) pt->sj_flags |= SJ_PROTO_NEEDSARG;
      pt->trace = 0;
      pt->kext = NULL;
      pt->sizekext = 0;
      pt->sj_luac51 = NULL;
      pt->sj_luac51_len = 0;
      pt->sj_mjit_entry = NULL;
      pt->sj_mjit_meta = NULL;
      pt->sj_mjit_calls = 0;
      pt->sj_mjit_flags = 0;
      pt->sj_mjit_t2_cnt = 0;
      pt->sj_mjit_t2_tries = 0;
      setgcref(pt->chunkname, obj2gco(p->source ? p->source : lj_str_newlit(T->L, "=?")));

      /* Copy bytecode. */
      *(uint32_t *)((char *)pt + ofsk - sizeof(GCRef) * (sizekgc + 1)) = 0;
      memcpy((char *)pt + sizeof(GCproto), T->bc, sizebc * sizeof(BCIns));

      /* Copy constants. */
      setmref(pt->k, (char *)pt + ofsk);
      for (i = 0; i < sizekgc; i++) {
        setgcref(((GCRef *)((char *)pt + ofsk))[~(ptrdiff_t)i], T->kgc[i]);
        lj_gc_objbarrier(T->L, pt, T->kgc[i]);
      }
      for (i = 0; i < sizekn; i++)
        ((TValue *)((char *)pt + ofsk))[i] = T->kn[i];

      /* Copy extended constants if any. */
      if (T->nkext > 0) {
        pt->kext = lj_mem_newvec_t(T->L, T->nkext, TValue, SJ_PROF_ALLOC_PROTO);
        pt->sizekext = T->nkext;
        for (i = 0; i < T->nkext; i++) {
          pt->kext[i] = T->kext[i];
          if (tvisgcv(&pt->kext[i]))
            lj_gc_objbarrier(T->L, pt, gcV(&pt->kext[i]));
        }
      }

      /* Copy upvalue descriptors. */
      setmref(pt->uv, (char *)pt + ofsuv);
      if (sizeuv > 0)
        memcpy((char *)pt + ofsuv, T->uv_desc, sizeuv * sizeof(uint16_t));

      /* Copy debug metadata. */
      pt->firstline = firstline;
      pt->numline = numline;
      if (has_dbg) {
        void *liptr = (char *)pt + ofsli;
        setmref(pt->lineinfo, liptr);
        for (i = 0; i < sizebc - 1; i++) {
          BCLine ln = T->bcline[i + 1];
          BCLine d = (ln >= firstline) ? (ln - firstline) : 0;
          if (numline < 256) ((uint8_t *)liptr)[i] = (uint8_t)d;
          else if (numline < 65536) ((uint16_t *)liptr)[i] = (uint16_t)d;
          else ((uint32_t *)liptr)[i] = (uint32_t)d;
        }
        setmref(pt->uvinfo, (char *)pt + ofsdbg);
        setmref(pt->varinfo, (char *)pt + ofsdbg + ofsvar);
        memcpy((char *)pt + ofsdbg, sb->b, sizevar);
      } else {
        setmref(pt->lineinfo, NULL);
        setmref(pt->uvinfo, NULL);
        setmref(pt->varinfo, NULL);
      }

      if (sb->b) {
        lj_buf_free(G(T->L), sb);
        sb->w = sb->e = sb->b = NULL;
      }

      /* Children are translated first and anchored for the remainder of
      ** translation. Attach storage directly to the first completed proto,
      ** so a later error cannot strand a separate reader-owned reference. */
      if (R->native_hdr && p->raw_end > p->raw_start) {
        size_t body = p->raw_end - p->raw_start;
        size_t chunk = R->root->raw_end;
        /* Avoid retaining a whole large chunk for a tiny escaping closure. */
        int separate = body < 4096 && body < chunk / 16;
        SJChunk51 *buf = separate ? NULL : R->shared;
        if (!buf) {
          size_t size = offsetof(SJChunk51, data) + (separate ? 12 + body : chunk);
          if (size > LJ_MAX_MEM) tr_error(T, "bytecode chunk too large");
          buf = (SJChunk51 *)lj_mem_new_t(T->L, (MSize)size, SJ_PROF_ALLOC_PROTO);
          buf->refs = 0;
          buf->bytes = (MSize)size;
          if (separate) {
            memcpy(buf->data, R->raw_header, 12);
            memcpy(buf->data + 12, R->data + p->raw_start, body);
          } else {
            memcpy(buf->data, R->data, chunk);
            R->shared = buf;
          }
        }
        buf->refs++;
        pt->sj_luac51 = buf;
        pt->sj_luac51_len = (MSize)body;
        pt->sj_luac51_offset = separate ? 12 : (MSize)p->raw_start;
      }
    }
  }

  R->active_tr = T->prev;
  R->ls->sj_l51_tr = R->active_tr;
  tr_free(T);
#ifdef SJ_VERIFIER
  sj_bc_verify_proto(pt, "sj_luac51");
#endif
  return pt;
}

/* -- Entry point called from lj_bcread() --------------------------------- */

GCproto *sj_luac51_read(LexState *ls)
{
  lua_State *L = ls->L;
  L51Reader R;
  uint8_t hdr[12];
  GCproto *pt;
  GCstr *chunkname;

  /* Reuse ls->sb as the contiguous stream buffer so lj_lex_cleanup() frees it
  ** unconditionally even if a streaming lua_Reader callback or allocator throws.
  ** Note: bcread_want(ls, 3) may have already copied ls->p..ls->pe into ls->sb
  ** when chunk #1 had <4 bytes (e.g. "\x1bL" + "uaQ..."); handle that overlap
  ** in-place before prepending the leading '\x1b'. */
  {
    MSize tail_len = (ls->p < ls->pe) ? (MSize)(ls->pe - ls->p) : 0;
    if (sbuflen(&ls->sb) > 0) {
      size_t p_ofs = (size_t)(ls->p - ls->sb.b);
      lj_assertLS(ls->pe == ls->sb.w, "bad luac51 input buffer");
      lj_buf_more(&ls->sb, 1);
      memmove(ls->sb.b + 1, ls->sb.b + p_ofs, tail_len);
      ls->sb.b[0] = (char)(uint8_t)L51_SIGNATURE[0];
      ls->sb.w = ls->sb.b + 1 + tail_len;
    } else {
      lj_buf_reset(&ls->sb);
      lj_buf_putb(&ls->sb, (uint8_t)L51_SIGNATURE[0]);
      if (tail_len > 0)
        lj_buf_putmem(&ls->sb, ls->p, tail_len);
    }
    ls->p = ls->pe;
  }

  memset(&R, 0, sizeof(R));
  R.L = L;
  R.ls = ls;
  R.full_buf = &ls->sb;
  R.data = (const uint8_t *)ls->sb.b;
  R.len = sbuflen(&ls->sb);
  R.pos = 0;

  /* Anchor table on stack to protect parsed strings & child protos from GC. */
  R.anchor = lj_tab_new(L, 0, 0);
  settabV(L, L->top++, R.anchor);

  /* Validate 12-byte PUC-Rio Lua 5.1 header. */
  l51_ensure(&R, 12, "truncated Lua 5.1 bytecode header");
  l51_read_bytes(&R, hdr, 12);
  memcpy(R.raw_header, hdr, 12);
  if (memcmp(hdr, L51_SIGNATURE, 4) != 0 ||
      hdr[4] != L51_VERSION ||
      hdr[5] != L51_FORMAT ||
      hdr[9] != 4 || hdr[10] != 8 || hdr[11] != 0)
    l51_error(&R, "incompatible Lua 5.1 bytecode header");
  {
    int host_le = LJ_LE ? 1 : 0;
    R.swap = (hdr[6] != host_le);
  }
  R.sz_int = hdr[7];
  R.sz_sizet = hdr[8];
  R.sz_ins = hdr[9];
  R.sz_num = hdr[10];
  R.native_hdr = (!R.swap && R.sz_int == 4 && R.sz_sizet == (uint8_t)sizeof(size_t) &&
                  R.sz_ins == 4 && R.sz_num == (uint8_t)sizeof(lua_Number));

  chunkname = lj_str_newz(L, (ls->chunkarg && ls->chunkarg[0] != 0x1b) ? ls->chunkarg : "=?");
  l51_anchor_obj(&R, obj2gco(chunkname), LJ_TSTR);

  l51_read_proto(&R, chunkname, 0, &R.root);
  {
    uint16_t top_uv[256];
    memset(top_uv, 0, sizeof(top_uv));
    pt = tr_proto(&R, R.root, top_uv, R.root->nups);
  }

  l51_free_proto(R.root);
  R.root = NULL;
  ls->sj_l51_root = NULL;
  ls->sj_l51_tr = NULL;
  R.full_buf = NULL;
  lj_buf_reset(&ls->sb);
  L->top--; /* Pop anchor table. */
  return pt;
}

