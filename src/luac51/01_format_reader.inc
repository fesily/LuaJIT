/* -- PUC-Rio Lua 5.1 bytecode format constants --------------------------- */

#define L51_SIGNATURE		"\x1bLua"
#define L51_VERSION		0x51
#define L51_FORMAT		0

#define L51_TNIL		0
#define L51_TBOOLEAN		1
#define L51_TNUMBER		3
#define L51_TSTRING		4

#define L51_VARARG_HASARG	1
#define L51_VARARG_ISVARARG	2
#define L51_VARARG_NEEDSARG	4

/* Lua 5.1 instruction bitfields. */
#define L51_GET_OP(i)		((uint32_t)((i) & 0x3fu))
#define L51_GET_A(i)		((uint32_t)(((i) >> 6) & 0xffu))
#define L51_GET_C(i)		((uint32_t)(((i) >> 14) & 0x1ffu))
#define L51_GET_B(i)		((uint32_t)(((i) >> 23) & 0x1ffu))
#define L51_GET_Bx(i)		((uint32_t)(((i) >> 14) & 0x3ffffu))
#define L51_GET_sBx(i)		((int32_t)L51_GET_Bx(i) - 131071)

#define L51_BITRK		256u
#define L51_ISK(x)		(((x) & L51_BITRK) != 0)
#define L51_INDEXK(x)		((x) & ~L51_BITRK)

/* PUC-Rio Lua 5.1 opcodes (38 total). */
enum {
  L51_OP_MOVE = 0,
  L51_OP_LOADK,
  L51_OP_LOADBOOL,
  L51_OP_LOADNIL,
  L51_OP_GETUPVAL,
  L51_OP_GETGLOBAL,
  L51_OP_GETTABLE,
  L51_OP_SETGLOBAL,
  L51_OP_SETUPVAL,
  L51_OP_SETTABLE,
  L51_OP_NEWTABLE,
  L51_OP_SELF,
  L51_OP_ADD,
  L51_OP_SUB,
  L51_OP_MUL,
  L51_OP_DIV,
  L51_OP_MOD,
  L51_OP_POW,
  L51_OP_UNM,
  L51_OP_NOT,
  L51_OP_LEN,
  L51_OP_CONCAT,
  L51_OP_JMP,
  L51_OP_EQ,
  L51_OP_LT,
  L51_OP_LE,
  L51_OP_TEST,
  L51_OP_TESTSET,
  L51_OP_CALL,
  L51_OP_TAILCALL,
  L51_OP_RETURN,
  L51_OP_FORLOOP,
  L51_OP_FORPREP,
  L51_OP_TFORLOOP,
  L51_OP_SETLIST,
  L51_OP_CLOSE,
  L51_OP_CLOSURE,
  L51_OP_VARARG,
  L51_NUM_OPCODES
};

/* -- Parsed Lua 5.1 prototype structures --------------------------------- */

typedef struct L51Const {
  uint8_t type;
  uint8_t bval;
  lua_Number nval;
  GCstr *sval;
} L51Const;

typedef struct L51LocVar {
  GCstr *varname;
  uint32_t startpc;
  uint32_t endpc;
} L51LocVar;

typedef struct L51Proto {
  GCstr *source;
  int32_t linedefined;
  int32_t lastlinedefined;
  uint8_t nups;
  uint8_t numparams;
  uint8_t is_vararg;
  uint8_t maxstacksize;
  uint32_t sizecode;
  uint32_t *code;
  uint32_t sizek;
  L51Const *k;
  uint32_t sizep;
  struct L51Proto **p;
  uint32_t sizelineinfo;
  int32_t *lineinfo;
  uint32_t sizelocvars;
  L51LocVar *locvars;
  uint32_t sizeupvalues;
  GCstr **upvalues;
  /* Raw slice of original Lua 5.1 bytecode for this proto (for string.dump). */
  size_t raw_start;
  size_t raw_end;
  uint8_t raw_src_empty;
} L51Proto;

struct TrCtx;

/* -- Stream buffer reader ------------------------------------------------ */

typedef struct L51Reader {
  lua_State *L;
  LexState *ls;
  const uint8_t *data;
  size_t len;
  size_t pos;
  int swap;
  int native_hdr;
  uint8_t sz_int;
  uint8_t sz_sizet;
  uint8_t sz_ins;
  uint8_t sz_num;
  uint8_t eof;
  uint8_t raw_header[12];
  L51Proto *root;
  SJChunk51 *shared;
  SBuf *full_buf;
  struct TrCtx *active_tr;
  /* Anchor table on Lua stack to prevent GC of parsed strings/protos. */
  GCtab *anchor;
  uint32_t anchor_n;
} L51Reader;

static void tr_free_chain(struct TrCtx *T);

static void l51_free_proto(L51Proto *p)
{
  uint32_t i;
  if (!p) return;
  if (p->p) {
    for (i = 0; i < p->sizep; i++)
      l51_free_proto(p->p[i]);
    free(p->p);
  }
  free(p->code);
  free(p->k);
  free(p->lineinfo);
  free(p->locvars);
  free(p->upvalues);
  free(p);
}

void sj_luac51_cleanup(LexState *ls)
{
  if (ls->sj_l51_tr) {
    tr_free_chain((struct TrCtx *)ls->sj_l51_tr);
    ls->sj_l51_tr = NULL;
  }
  if (ls->sj_l51_root) {
    l51_free_proto((L51Proto *)ls->sj_l51_root);
    ls->sj_l51_root = NULL;
  }
}

static LJ_NOINLINE void l51_error(L51Reader *R, const char *msg)
{
  lua_State *L = R->L;
  if (R->ls) {
    sj_luac51_cleanup(R->ls);
    R->active_tr = NULL;
    R->root = NULL;
  } else {
    if (R->active_tr) {
      tr_free_chain(R->active_tr);
      R->active_tr = NULL;
    }
    if (R->root) {
      l51_free_proto(R->root);
      R->root = NULL;
    }
  }
  /* R->full_buf aliases &ls->sb, which lj_lex_cleanup() frees unconditionally. */
  R->full_buf = NULL;
  lua_pushstring(L, msg);
  lj_err_throw(L, LUA_ERRSYNTAX);
}

static void l51_anchor_obj(L51Reader *R, GCobj *o, uint32_t itype)
{
  TValue *tv = lj_tab_setint(R->L, R->anchor, (int32_t)(++R->anchor_n));
  setgcV(R->L, tv, o, itype);
  lj_gc_anybarriert(R->L, R->anchor);
}

/* Demand-fill full_buf from ls->rfunc only when needed (matches PUC-Rio
** Lua 5.1 luaU_undump exact reader call counts and avoids OOM on infinite
** bytecode readers). */
static void l51_ensure(L51Reader *R, size_t n, const char *errmsg)
{
  while (n > R->len - R->pos) {
    size_t sz = 0;
    const char *chunk;
    if (R->eof)
      l51_error(R, errmsg);
    chunk = R->ls->rfunc(R->L, R->ls->rdata, &sz);
    if (!chunk || sz == 0) {
      R->eof = 1;
      l51_error(R, errmsg);
    }
    if (sz > (size_t)LJ_MAX_BUF || sbuflen(R->full_buf) > (MSize)(LJ_MAX_BUF - sz))
      l51_error(R, errmsg);
    lj_buf_putmem(R->full_buf, chunk, (MSize)sz);
    R->data = (const uint8_t *)R->full_buf->b;
    R->len = sbuflen(R->full_buf);
  }
}

static void l51_read_bytes(L51Reader *R, void *dst, size_t n)
{
  l51_ensure(R, n, "truncated Lua 5.1 bytecode");
  if (n) memcpy(dst, R->data + R->pos, n);
  R->pos += n;
}

static uint8_t l51_read_byte(L51Reader *R)
{
  uint8_t b;
  l51_read_bytes(R, &b, 1);
  return b;
}

static uint32_t l51_swap32(uint32_t v)
{
  return ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) |
         ((v >> 8) & 0xff00u) | ((v >> 24) & 0xffu);
}

static uint64_t l51_swap64(uint64_t v)
{
  return ((uint64_t)l51_swap32((uint32_t)v) << 32) |
         (uint64_t)l51_swap32((uint32_t)(v >> 32));
}

static int32_t l51_read_int(L51Reader *R)
{
  if (R->sz_int == 4) {
    uint32_t v;
    l51_read_bytes(R, &v, 4);
    if (R->swap) v = l51_swap32(v);
    return (int32_t)v;
  } else if (R->sz_int == 8) {
    uint64_t v;
    l51_read_bytes(R, &v, 8);
    if (R->swap) v = l51_swap64(v);
    return (int32_t)v;
  }
  l51_error(R, "unsupported Lua 5.1 int size");
  return 0;
}

static uint64_t l51_read_sizet(L51Reader *R)
{
  if (R->sz_sizet == 8) {
    uint64_t v;
    l51_read_bytes(R, &v, 8);
    if (R->swap) v = l51_swap64(v);
    return v;
  } else if (R->sz_sizet == 4) {
    uint32_t v;
    l51_read_bytes(R, &v, 4);
    if (R->swap) v = l51_swap32(v);
    return (uint64_t)v;
  }
  l51_error(R, "unsupported Lua 5.1 size_t size");
  return 0;
}

static lua_Number l51_read_number(L51Reader *R)
{
  union { uint64_t u; double d; } u;
  l51_read_bytes(R, &u.u, 8);
  if (R->swap) u.u = l51_swap64(u.u);
  return u.d;
}

static GCstr *l51_read_string(L51Reader *R)
{
  uint64_t sz = l51_read_sizet(R);
  GCstr *s;
  if (sz == 0) return NULL;
  if (sz > (uint64_t)LJ_MAX_BUF)
    l51_error(R, "truncated string in Lua 5.1 bytecode");
  l51_ensure(R, (size_t)sz, "truncated string in Lua 5.1 bytecode");
  /* PUC-Rio Lua 5.1 includes trailing NUL in stored length. */
  s = lj_str_new(R->L, (const char *)(R->data + R->pos), (size_t)(sz - 1));
  R->pos += (size_t)sz;
  l51_anchor_obj(R, obj2gco(s), LJ_TSTR);
  return s;
}

static void l51_read_proto(L51Reader *R, GCstr *parent_src, int depth,
                           L51Proto **out_slot)
{
  L51Proto *p;
  int32_t n;
  uint32_t i;

  if (depth > 200)
    l51_error(R, "Lua 5.1 bytecode nesting too deep");

  p = (L51Proto *)calloc(1, sizeof(L51Proto));
  if (!p) l51_error(R, "out of memory reading Lua 5.1 bytecode");
  *out_slot = p;
  if (depth == 0)
    R->ls->sj_l51_root = p;

  p->raw_start = R->pos;
  p->source = l51_read_string(R);
  if (p->source == NULL) {
    p->raw_src_empty = 1;
    p->source = parent_src;
  }
  p->linedefined = l51_read_int(R);
  p->lastlinedefined = l51_read_int(R);
  p->nups = l51_read_byte(R);
  p->numparams = l51_read_byte(R);
  p->is_vararg = l51_read_byte(R);
  p->maxstacksize = l51_read_byte(R);
  if (p->nups > LJ_MAX_UPVAL)
    l51_error(R, "invalid upvalue count in Lua 5.1 bytecode");
  if (p->numparams > 200)
    l51_error(R, "invalid parameter count in Lua 5.1 bytecode");
  if (p->maxstacksize > 250)
    l51_error(R, "invalid maxstacksize in Lua 5.1 bytecode");

  /* Read instructions. */
  n = l51_read_int(R);
  if (n < 0 || (uint64_t)(uint32_t)n > (uint64_t)LJ_MAX_BUF / 4u)
    l51_error(R, "invalid code size in Lua 5.1 bytecode");
  l51_ensure(R, (size_t)(uint32_t)n * 4u, "invalid code size in Lua 5.1 bytecode");
  p->sizecode = (uint32_t)n;
  if (p->sizecode > 0) {
    p->code = (uint32_t *)malloc(p->sizecode * sizeof(uint32_t));
    if (!p->code) l51_error(R, "out of memory");
    l51_read_bytes(R, p->code, p->sizecode * sizeof(uint32_t));
    if (R->swap) {
      for (i = 0; i < p->sizecode; i++)
        p->code[i] = l51_swap32(p->code[i]);
    }
  }

  /* Read constants. */
  n = l51_read_int(R);
  if (n < 0 || n > 262144)
    l51_error(R, "invalid constant count in Lua 5.1 bytecode");
  p->sizek = (uint32_t)n;
  if (p->sizek > 0) {
    p->k = (L51Const *)calloc(p->sizek, sizeof(L51Const));
    if (!p->k) l51_error(R, "out of memory");
    for (i = 0; i < p->sizek; i++) {
      uint8_t t = l51_read_byte(R);
      p->k[i].type = t;
      switch (t) {
      case L51_TNIL:
        break;
      case L51_TBOOLEAN:
        p->k[i].bval = l51_read_byte(R) != 0 ? 1 : 0;
        break;
      case L51_TNUMBER:
        p->k[i].nval = l51_read_number(R);
        break;
      case L51_TSTRING:
        p->k[i].sval = l51_read_string(R);
        if (!p->k[i].sval) p->k[i].sval = lj_str_newlit(R->L, "");
        break;
      default:
        l51_error(R, "bad constant type in Lua 5.1 bytecode");
      }
    }
  }

  /* Read child prototypes. */
  n = l51_read_int(R);
  if (n < 0 || n > 65536)
    l51_error(R, "invalid child proto count in Lua 5.1 bytecode");
  p->sizep = (uint32_t)n;
  if (p->sizep > 0) {
    p->p = (L51Proto **)calloc(p->sizep, sizeof(L51Proto *));
    if (!p->p) l51_error(R, "out of memory");
    for (i = 0; i < p->sizep; i++)
      l51_read_proto(R, p->source, depth + 1, &p->p[i]);
  }

  /* Read debug: lineinfo. */
  n = l51_read_int(R);
  if (n < 0 || (uint64_t)(uint32_t)n > (uint64_t)LJ_MAX_BUF / (uint64_t)R->sz_int)
    l51_error(R, "invalid lineinfo size in Lua 5.1 bytecode");
  l51_ensure(R, (size_t)(uint32_t)n * (size_t)R->sz_int, "invalid lineinfo size in Lua 5.1 bytecode");
  p->sizelineinfo = (uint32_t)n;
  if (p->sizelineinfo > 0) {
    p->lineinfo = (int32_t *)malloc(p->sizelineinfo * sizeof(int32_t));
    if (!p->lineinfo) l51_error(R, "out of memory");
    for (i = 0; i < p->sizelineinfo; i++)
      p->lineinfo[i] = l51_read_int(R);
  }

  /* Read debug: locvars. */
  n = l51_read_int(R);
  if (n < 0 || n > 65536)
    l51_error(R, "invalid locvars size in Lua 5.1 bytecode");
  p->sizelocvars = (uint32_t)n;
  if (p->sizelocvars > 0) {
    p->locvars = (L51LocVar *)calloc(p->sizelocvars, sizeof(L51LocVar));
    if (!p->locvars) l51_error(R, "out of memory");
    for (i = 0; i < p->sizelocvars; i++) {
      p->locvars[i].varname = l51_read_string(R);
      p->locvars[i].startpc = (uint32_t)l51_read_int(R);
      p->locvars[i].endpc = (uint32_t)l51_read_int(R);
    }
  }

  /* Read debug: upvalue names. */
  n = l51_read_int(R);
  if (n < 0 || n > 256)
    l51_error(R, "invalid upvalues size in Lua 5.1 bytecode");
  p->sizeupvalues = (uint32_t)n;
  if (p->sizeupvalues > 0) {
    p->upvalues = (GCstr **)calloc(p->sizeupvalues, sizeof(GCstr *));
    if (!p->upvalues) l51_error(R, "out of memory");
    for (i = 0; i < p->sizeupvalues; i++)
      p->upvalues[i] = l51_read_string(R);
  }

  p->raw_end = R->pos;
}

