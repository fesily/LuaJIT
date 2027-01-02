/*
** Lazy basic block versioning.
** See Copyright Notice in luajit.h
**
** An ordinary interpreter frame is the calling convention between blocks.
** Dirty numeric values may stay in registers across compatible links.
** Each observable exit restores the frame before leaving.
** Only the VM can call resolve, grow the Lua stack or run the collector.
*/

#define lj_bbv_c
#define LUA_CORE

#include "lj_bbv.h"
#if LJ_HASBBV

#include "lj_bc.h"
#include "lj_bbv_ir.h"
#include "lj_dispatch.h"
#include "lj_frame.h"
#include "lj_gc.h"
#include "lj_mcode.h"
#include "lj_vm.h"

#define BBV_BLOCKS	32
/* A completed straight-line prefix can amortize a VM handoff by itself.
** Only count shorter explicit fallbacks toward the short-exit cooldown.
** Failed guards may have executed just one instruction in a long block. */
#define BBV_LONG_PREFIX	12
#define BBV_PCHASH(pc)	((u32ptr(pc)>>2) & (BBV_ROOTS-1))
#define BBV_PTHASH(pt)	((u32ptr(pt)>>4) & (BBV_PROTOS-1))

LJ_STATIC_ASSERT(sizeof(BBVRoot) == 16 && offsetof(BBVState, root) == 0);

typedef struct BBVPage {
  struct BBVPage *next;
  MCode *code;
  size_t size, used;
} BBVPage;

typedef struct BBVBlock {
  struct BBVBlock *next;
  BBVVersion *first, *last;
  BCPos pos;
  uint8_t count;
} BBVBlock;

/* Weak keys. A native link never crosses a prototype boundary. */
struct BBVProto {
  BBVProto *next;
  BBVProto *older, *newer;	/* Circular clock list, if mapped. */
  uint64_t hits;		/* Sum of version hits on the last sweep. */
  size_t mapped;
  GCproto *pt;
  BBVBlock *block[BBV_BLOCKS];
  BBVPage *pages;
  uint8_t targets[1];	/* Bitmap of jump destinations. */
};

#define BBV_PROTOSIZE(pt) (sizeof(BBVProto) + ((pt)->sizebc >> 3))
/* Both slot vectors follow the header in the same allocation. */
#define BBV_VERSIZE(pt) (sizeof(BBVVersion) + 2*(size_t)(pt)->framesize)

/* The resolver runs without a protected Lua frame. Use the state's allocator
** and GC accounting, but decline compilation on allocation failure. */
static void *bbv_resize(global_State *g, void *p, size_t osz, size_t nsz)
{
  void *q = g->allocf(g->allocd, p, osz, nsz);
  if (q) g->gc.total = g->gc.total - osz + nsz;
  return q;
}

static void *bbv_new(BBVState *B, size_t size)
{
  void *p;
  /* Bound metadata, too. Especially important for large sparse prototypes. */
  if (B->stats.metadata + size >
      ((size_t)G2J(B->g)->param[JIT_P_maxmcode] << 13))
    return NULL;
  p = bbv_resize(B->g, NULL, 0, size);
  if (p) {
    memset(p, 0, size);
    B->stats.metadata += size;
  }
  return p;
}

static void bbv_delete(BBVState *B, void *p, size_t size)
{
  B->stats.metadata -= size;
  lj_mem_free(B->g, p, size);
}

/* -- Reusable DynASM workspace ------------------------------------------- */

#define Dst_DECL	BBVState *Dst
#define Dst_REF		(Dst->D)
#define DASM_FDEF	static
#define DASM_CHECKS	1
#define DASM_ALIGNED_WRITES 1
#define DASM_M_GROW(ctx, t, p, sz, need) \
  do { \
    size_t n_ = (sz), need_ = (need); \
    if (n_ < need_) { \
      void *q_; \
      if (n_ < 64) n_ = 64; \
      while (n_ < need_) n_ *= 2; \
      q_ = bbv_resize((ctx)->g, (p), (sz), n_); \
      if (!q_) { (ctx)->oom = 1; return; } \
      (p) = (t *)q_; (sz) = n_; \
    } \
  } while (0)
#define DASM_M_FREE(ctx, p, sz)	lj_mem_free((ctx)->g, (p), (sz))
#include "../dynasm/dasm_proto.h"
#if LJ_TARGET_X64
#include "../dynasm/dasm_x86.h"
#elif LJ_TARGET_ARM64
#include "../dynasm/dasm_arm64.h"
#endif

/* -- Cache lifetime ------------------------------------------------------ */

static BBVProto **bbv_proto(BBVState *B, GCproto *pt)
{
  BBVProto **p = &B->proto[BBV_PTHASH(pt)];
  while (*p && (*p)->pt != pt) p = &(*p)->next;
  return p;
}

static BBVBlock **bbv_block(BBVProto *P, BCPos pos)
{
  BBVBlock **b = &P->block[pos & (BBV_BLOCKS-1)];
  while (*b && (*b)->pos != pos) b = &(*b)->next;
  return b;
}

const BBVVersion *lj_bbv_versions(jit_State *J, GCproto *pt, BCPos pos)
{
  BBVProto *P = J->bbv ? *bbv_proto(J->bbv, pt) : NULL;
  BBVBlock *b = P ? *bbv_block(P, pos) : NULL;
  return b ? b->first : NULL;
}

static void bbv_freeproto(BBVState *B, BBVProto *P)
{
  uint32_t i;
  BBVPage *page = P->pages;
  B->ret = NULL;  /* Never keep a return link into a freed version. */
  B->origin = NULL;
  if (page) {
    if (B->hand == P) B->hand = P->newer == P ? NULL : P->newer;
    P->older->newer = P->newer;
    P->newer->older = P->older;
    B->stats.mapped -= P->mapped;
  }
  while (page) {
    BBVPage *next = page->next;
    lj_mcode_bbv_free(page->code, page->size);
    bbv_delete(B, page, sizeof(*page));
    page = next;
  }
  for (i = 0; i < BBV_BLOCKS; i++) {
    BBVBlock *b = P->block[i];
    while (b) {
      BBVBlock *next = b->next;
      BBVVersion *v = b->first;
      while (v) {
	BBVVersion *vn = v->next;
	B->stats.bytes -= v->size;
	B->stats.versions--;
	if (v->ir) bbv_delete(B, v->ir, v->nins*sizeof(BBVIRIns));
	bbv_delete(B, v, BBV_VERSIZE(P->pt));
	v = vn;
      }
      B->stats.blocks--;
      bbv_delete(B, b, sizeof(*b));
      b = next;
    }
  }
  B->stats.protos--;
  bbv_delete(B, P, BBV_PROTOSIZE(P->pt));
}

static void bbv_removeproto(BBVState *B, GCproto *pt, int cool)
{
  BBVProto **p = bbv_proto(B, pt);
  BBVProto *P = *p;
  uint32_t i;
  if (!P) return;
  *p = P->next;
  for (i = 0; i < BBV_ROOTS; i++) {
    const BCIns *pc = B->root[i].pc;
    if ((uintptr_t)pc - (uintptr_t)proto_bc(pt) < pt->sizebc * sizeof(BCIns)) {
      if (cool) B->warm[i] = BBV_COOLDOWN;
      B->root[i].pc = NULL;
      B->root[i].target = NULL;
      B->shortexit[i] = 0;
    }
  }
  bbv_freeproto(B, P);
}

void lj_bbv_flushproto(global_State *g, GCproto *pt)
{
  BBVState *B = G2J(g)->bbv;
  if (B && B->stats.protos) bbv_removeproto(B, pt, 0);
}

/* A terminal side trace already restores the VM frame. Only add a BBV
** probe if the exit has some work to amortize it: a table access or at
** least four straight-line operations before the next control transfer.
** A synthetic return PC, a call or a MULTRES consumer is not eligible. */
int lj_bbv_canside(const jit_State *J, const BCIns *pc)
{
  GCproto *pt = J->pt;
  unsigned i;
  if (!pt || (pt->flags & PROTO_NOJIT) ||
      (uintptr_t)pc - (uintptr_t)proto_bc(pt) >= pt->sizebc * sizeof(BCIns))
    return 0;
  for (i = 0; i < 4; i++, pc++) {
    BCOp op;
    if (pc >= proto_bc(pt) + pt->sizebc) return 0;
    op = bc_op(*pc);
    if ((op >= BC_MOV && op <= BC_MODVV) ||
	(op >= BC_KSTR && op <= BC_USETP)) continue;
    return (op >= BC_GGET && op <= BC_TSETB) || op == BC_TSETR;
  }
  return 1;
}

/* A newly patched J* instruction can be in the middle of a BBV block.
** Count a promotion only if a published version covered this root (or
** the first real instruction after a function header). */
void lj_bbv_traceroot(jit_State *J, GCproto *pt, const BCIns *pc)
{
  BBVState *B = J->bbv;
  BBVProto *P = *bbv_proto(B, pt);
  if (!P) return;
  if (J->flags & JIT_F_TIERED) {
    BCPos pos = proto_bcpos(pt, pc);
    BCPos i;
    if (!pos) pos = 1;
    for (i = 0; i < BBV_MAXINS && i < pos; i++) {
      BBVBlock *b = *bbv_block(P, pos-i);
      if (b) {
	BBVVersion *v;
	for (v = b->first; v; v = v->next) {
	  if (v->nins > i && v->hits) {
	    B->stats.promotions++;
	    goto done;
	  }
	}
      }
    }
  }
done:
  bbv_removeproto(B, pt, 0);
}

void lj_bbv_initwarm(jit_State *J)
{
  BBVState *B = J->bbv;
  int32_t n = (J->flags & JIT_F_TIERED) ? B->tierwarm :
	      (J->flags & JIT_F_BBV) ? B->hotloop : 0;
  uint32_t i;
  if (n < 0) n = J->param[JIT_P_hotloop];
  for (i = 0; i < BBV_ROOTS; i++)
    B->warm[i] = (uint16_t)(n > 65535 ? 65535 : n > 0 ? n-1 : 0);
}

void lj_bbv_flushall(jit_State *J)
{
  BBVState *B = J->bbv;
  if (B) {
    uint32_t i;
    for (i = 0; i < BBV_PROTOS; i++) {
      while (B->proto[i]) {
	BBVProto *P = B->proto[i];
	B->proto[i] = P->next;
	bbv_freeproto(B, P);
      }
    }
    memset(B->root, 0, sizeof(B->root));
    memset(B->shortexit, 0, sizeof(B->shortexit));
    B->origin = NULL;
    memset(&B->stats, 0, sizeof(B->stats));
    lj_bbv_initwarm(J);  /* Do not reset Trace's penalties on a BBV flush. */
  }
}

void lj_bbv_free(jit_State *J)
{
  BBVState *B = J->bbv;
  if (B) {
    lj_bbv_flushall(J);
    dasm_free(B);
    lj_mem_freet(J2G(J), B);
    J->bbv = NULL;
  }
}

/* -- Block formation and abstract slot types ----------------------------- */

static BBVProto *bbv_newproto(BBVState *B, GCproto *pt)
{
  BBVProto *P = (BBVProto *)bbv_new(B, BBV_PROTOSIZE(pt));
  BCPos i;
  if (!P) return NULL;
  P->pt = pt;
  B->stats.protos++;
  /* Mark joins once, including forward jumps into straight-line code.
  ** Unlike FORL, a LOOP's D operand is just a scope hint. */
  for (i = 1; i < pt->sizebc; i++) {
    BCIns ins = proto_bc(pt)[i];
    BCOp op = bc_op(ins);
    if (op < BC__MAX && bcmode_d(op) == BCMjump &&
	op != BC_LOOP && op != BC_ILOOP) {
      BCPos dest = (BCPos)(i + 1 + bc_j(ins));
      if (dest < pt->sizebc)
	P->targets[dest >> 3] |= (uint8_t)(1u << (dest & 7));
    }
  }
  return P;
}

typedef struct BBVCompiler {
  BBVState *B;
  const TValue *base;
  GCproto *pt;
  BBVVersion *v;
  const BCIns *start, *pc;
  const BCIns *target[2];
  BBVIRIns ir[BBV_MAXINS];
  uint8_t reg[LJ_MAX_SLOTS];	/* Register index plus one, or zero. */
  uint8_t weight[LJ_MAX_SLOTS];
#if BBV_NGP
  uint8_t iweight[LJ_MAX_SLOTS];
#endif
  uint8_t carry[16];		/* Bound optional extra guards per version. */
  uint8_t kreg[BBV_MAXINS];	/* Register plus one for an invariant constant. */
  struct { uint8_t k, t, reg; } pool[BBV_NFP];
  BBVRegSet dirty, written, stackreq, firstdef;
  BBVRegSet live, forward;	/* Live slots and incoming values to preserve. */
  uint8_t level, accum;		/* Stack level and a loop accumulator hint. */
  struct {
    BBVRegSet dirty, written;
    uint8_t used, hot;
  } exits[BBV_MAXINS];
} BBVCompiler;

enum { BBV_BODY, BBV_FAST, BBV_MISS, BBV_POLL, BBV_TAKEN, BBV_FALL, BBV_SYNC,
       BBV_EXIT,
       BBV_HOT = BBV_EXIT + BBV_MAXINS };
enum { BBV_STOP, BBV_NEXT, BBV_END };

static uint8_t bbv_tag(cTValue *tv)
{
  return tvisnum(tv) ? BBV_NUM : tvisint(tv) ? BBV_INT : (uint8_t)~itype(tv);
}

/* UNSEEN is an untouched slot, ANY is a value with unknown type. Never
** specialize a value produced inside the block from an old frame slot. */
static uint8_t bbv_type(BBVCompiler *c, BCReg slot)
{
  BBVVersion *v = c->v;
  uint8_t t;
  lj_assertG_(c->B->g, slot < c->pt->framesize, "bad BBV input slot %d", slot);
  t = v->out[slot];
  if (t == BBV_UNSEEN) {
    if (v->generic) {
      t = BBV_ANY;
    } else {
      t = bbv_tag(c->base + slot);
      v->in[slot] = t;
      v->nguard++;
    }
    v->out[slot] = t;
  }
  return t;
}

static int bbv_snapshot(BBVCompiler *c, int hot)
{
  int i = (int)(c->pc - c->start);
  if (!c->exits[i].used && !c->exits[i].hot) {
    c->exits[i].dirty = c->dirty;
    c->exits[i].written = c->written;
    c->v->nsnap++;
  }
  if (hot) c->exits[i].hot = 1;
  else c->exits[i].used = 1;
  return (hot ? BBV_HOT : BBV_EXIT) + i;
}

#define bbv_exitlabel(c)	bbv_snapshot((c), 0)

/* Match the VM's biased PC and 16-bit hotcounter layout. */
static int bbv_hotoffset(const BCIns *pc)
{
  return (int)((u32ptr(pc+1) >> 1) & HOTCOUNT_PCMASK);
}

static void bbv_linkinit(BBVLink *link, const BCIns *pc, BBVVersion *from)
{
  link->dest.pc = pc;
  link->dest.target = (MCode *)lj_vm_bbvedge;
  link->from = from;
}

/* Normal targets need the full Lua frame. Keep the native store sequence
** in the link until the resolver has proved a register-only edge safe. */
static void bbv_linktarget(BBVLink *link, MCode *target)
{
  if (link->fallback) link->fallback = target;
  else link->dest.target = target;
}

/* A predecessor may bypass the entire guard chain if its outgoing facts
** imply the destination context. Otherwise keep the polymorphic entry. */
static int bbv_implies(BBVVersion *from, BBVVersion *v, BCReg n)
{
  BCReg i;
  for (i = 0; i < n; i++)
    if (v->in[i] != BBV_ANY && v->in[i] != from->out[i]) return 0;
  return 1;
}

#define BBV_STAT(field) BBV_OFS(BBVState, stats.field)

/* For unknown values (e.g. a freshly loaded table field), check the tag
** at the consuming instruction. A successful check refines the context. */
static int bbv_require(BBVCompiler *c, BCReg slot, uint8_t want)
{
  uint8_t t = bbv_type(c, slot);
  if (t == BBV_ANY) {
    BBVIRIns *ir = &c->ir[c->v->nins];
    lj_assertG_(c->B->g, ir->ncheck < 3, "too many operand guards");
    ir->check[ir->ncheck][0] = (uint8_t)slot;
    ir->check[ir->ncheck++][1] = want;
    c->v->out[slot] = want;
    return 1;
  }
  return t == want;
}

/* Finish the current block and observe the value at a new block entry.
** Only split after making progress. A generic context must handle any
** input locally, or fall back to the VM, to bound the number of versions. */
static int bbv_defer(BBVCompiler *c)
{
  if (!c->v->nins || c->v->generic) return 0;
  c->v->deferred = 1;
  return 1;
}

static uint8_t bbv_number(BBVCompiler *c, BCReg slot)
{
  uint8_t t = bbv_type(c, slot);
  if (t == BBV_ANY) {
    if (LJ_DUALNUM && bbv_defer(c)) return BBV_ANY;
    bbv_require(c, slot, BBV_NUM);
    return BBV_NUM;
  }
  return t;
}

static int bbv_isnumber(uint8_t t)
{
  return t == BBV_NUM || t == BBV_INT;
}

/* A patched bytecode returns control to the trace without cooling a
** successful block. Let the VM perform the actual entry and its checks. */
static int bbv_tracetarget(const BCIns *pc)
{
  BCOp op = bc_op(*pc);
  return op == BC_JFORI || op == BC_JFORL ||
	 op == BC_JITERL || op == BC_JLOOP;
}

#include "lj_bbv_record.h"
#include "lj_bbv_reg.h"

/* Backend entry points are deliberately private to this translation unit. */
#if LJ_TARGET_X64
#include "lj_bbv_x64.h"
#elif LJ_TARGET_ARM64
#include "lj_bbv_arm64.h"
#endif

#include "lj_bbv_emit.h"

int lj_bbv_init(lua_State *L)
{
  jit_State *J = L2J(L);
  BBVState *B;
  if (J->bbv) return 1;
  B = (BBVState *)bbv_resize(G(L), NULL, 0, sizeof(*B));
  if (!B) return 0;
  memset(B, 0, sizeof(*B));
  B->g = G(L);
  B->maxversions = BBV_DEFAULTVERSIONS;
  B->tierwarm = BBV_TIERWARM;
  B->hotloop = -1;
  dasm_init(B, DASM_MAXSECTION);
  if (!B->oom) dasm_setupglobal(B, NULL, 0);
  if (!B->oom) dasm_growpc(B, BBV_HOT + BBV_MAXINS);
  if (B->oom) {
    if (B->D) dasm_free(B);
    lj_mem_freet(G(L), B);
    return 0;
  }
  J->bbv = B;
  return 1;
}

/* -- Publishing and linking code ----------------------------------------- */

/* Second chance, using existing hit counters to avoid any extra stores
** in generated code. Only the current prototype may own the resolving
** edge. Caller frames hold Lua PCs, never native return addresses. */
static void bbv_evict(BBVState *B, BBVProto *keep)
{
  for (;;) {
    BBVProto *P = B->hand;
    uint64_t hits = 0;
    unsigned i;
    B->hand = P->newer;
    if (P == keep) continue;
    for (i = 0; i < BBV_BLOCKS; i++) {
      BBVBlock *b;
      for (b = P->block[i]; b; b = b->next) {
	BBVVersion *v;
	for (v = b->first; v; v = v->next) hits += v->hits;
      }
    }
    if (P->hits == hits) {
      bbv_removeproto(B, P->pt, 1);
      B->stats.evictions++;
      return;
    }
    P->hits = hits;
  }
}

/* Trace gets first claim on maxmcode. Its allocator may need space before
** publishing a new trace. Both allocators run outside native BBV blocks. */
static size_t bbv_budget(jit_State *J)
{
  size_t limit = (size_t)J->param[JIT_P_maxmcode] << 10;
  size_t used = (J->flags & JIT_F_COMBINED) ? J->szallmcarea : 0;
  return limit > used ? limit - used : 0;
}

void lj_bbv_reclaim(jit_State *J, size_t need)
{
  size_t left = bbv_budget(J);
  left = left > need ? left - need : 0;
  while (J->bbv->stats.mapped > left)
    bbv_evict(J->bbv, NULL);
}

/* Nothing executes on this state's code pages inside the resolver. Toggle
** only the current page. All subsequent relinking writes data, not code. */
static BBVPage *bbv_reserve(BBVState *B, BBVProto *P, size_t size)
{
  jit_State *J = G2J(B->g);
  BBVPage *page = P->pages;
  if (page && size <= page->size - page->used) {
    if (!lj_mcode_bbv_protect(page->code, page->size, 1)) return NULL;
  } else {
    size_t sz = (size + LJ_PAGESIZE-1) & ~(size_t)(LJ_PAGESIZE-1);
    size_t limit = bbv_budget(J);
    if (P->mapped + sz > limit) return NULL;
    while (B->stats.mapped + sz > limit) bbv_evict(B, P);
    page = (BBVPage *)bbv_new(B, sizeof(*page));
    if (!page) return NULL;
    page->code = lj_mcode_bbv_alloc(J, sz);
    if (!page->code) {
      bbv_delete(B, page, sizeof(*page));
      return NULL;
    }
    page->size = sz;
    if (!P->pages) {
      if (!B->hand) {
	B->hand = P->older = P->newer = P;
      } else {
	P->newer = B->hand;
	P->older = B->hand->older;
	P->older->newer = B->hand->older = P;
      }
    }
    page->next = P->pages;
    P->pages = page;
    P->mapped += sz;
    B->stats.mapped += sz;
  }
  return page;
}

enum { BBV_OK, BBV_INTERP, BBV_FAILED, BBV_INVALID };

/* Only add facts about untouched slots. Optional facts become ordinary
** entry guards and must be checked on every other incoming path. */
static void bbv_keep(BBVCompiler *c, BCReg i, uint8_t t)
{
  BBVVersion *v = c->v;
  if (v->out[i] != BBV_UNSEEN || t >= BBV_ANY ||
      v->ncarry == sizeof(c->carry)) return;
  lj_assertG_(c->B->g, bbv_tag(c->base+i) == t, "bad carried type");
  v->in[i] = v->out[i] = t;
  v->nguard++;
  if (i < 16) v->carried |= (uint16_t)(1u << i);
  c->carry[v->ncarry++] = (uint8_t)i;
  if (t == BBV_NUM) c->weight[i] = 1;
#if BBV_NGP
  if (t == BBV_INT) c->iweight[i] = 1;
#endif
}

/* The first compiled backedge may have no native predecessor yet. Look
** ahead to a numeric loop test or one accumulator update. This is only
** a hint for guard selection, never a proof or an extra emitted block. */
static void bbv_loophint(BBVCompiler *c, BCOp op)
{
  const BCIns *pc = c->target[0];
  BCReg n = c->level;
  if (!pc || pc >= c->start || pc < proto_bc(c->pt)+1) return;
  if (op == BC_JMP && bc_op(*pc) <= BC_ISGT) {
    BCReg a = bc_a(*pc), d = bc_d(*pc);
    if (a < n && c->v->out[a] == BBV_UNSEEN && tvisnumber(c->base+a))
      bbv_keep(c, a, bbv_tag(c->base+a));
    if (d < n && c->v->out[d] == BBV_UNSEEN && tvisnumber(c->base+d))
      bbv_keep(c, d, bbv_tag(c->base+d));
  } else if (op == BC_FORL || op == BC_IFORL) {
    unsigned i;
    n = bc_a(*c->pc);
    for (i = 0; i < BBV_MAXINS && pc < c->start; i++, pc++) {
      BCIns ins = *pc;
      BCOp arith = bc_op(ins);
      BCReg a = bc_a(ins);
      if (arith >= BC_ADDVN && arith <= BC_MODVV && a < n &&
	  (a == bc_b(ins) || (arith >= BC_ADDVV && a == bc_c(ins))) &&
	  c->v->out[a] == BBV_UNSEEN && tvisnumber(c->base+a)) {
	bbv_keep(c, a, bbv_tag(c->base+a));
	c->accum = (uint8_t)a;
	break;
      }
    }
  }
}

static void bbv_carry(BBVCompiler *c, const BBVVersion *from)
{
  BCIns ins = *c->pc;
  BCOp op = bc_op(ins);
  BCReg i, n;
  if (op <= BC_ISF && c->pc+1 < proto_bc(c->pt) + c->pt->sizebc &&
      bc_op(c->pc[1]) == BC_JMP)
    n = bc_a(c->pc[1]);
  else if (op == BC_JMP)
    n = bc_a(ins);
  else if (op == BC_FORI || op == BC_FORL || op == BC_IFORL)
    n = bc_a(ins) + FORL_EXT;
  else if (op == BC_ITERL || op == BC_IITERL || op == BC_ITERN)
    n = bc_a(ins) - 1;
  else
    return;
  if (n > c->pt->framesize) n = c->pt->framesize;
  c->level = (uint8_t)n;
  bbv_loophint(c, op);
  if (from)
    for (i = 0; i < n; i++) bbv_keep(c, i, from->out[i]);
}

static int bbv_compile(BBVState *B, BBVProto *P, BBVVersion *v,
		       const TValue *base, const BCIns *pc, BBVVersion *from,
		       int first)
{
  BBVCompiler c;
  BBVPage *page;
  int body, fast, sync = 0, status = BBV_NEXT;
  size_t size;
  memset(&c, 0, sizeof(c));
  c.B = B;
  c.accum = NO_REG;
  c.base = base;
  c.pt = P->pt;
  c.v = v;
  c.start = c.pc = pc;
  v->in = (uint8_t *)(v+1);
  v->out = v->in + c.pt->framesize;
  memset(v->in, BBV_ANY, c.pt->framesize);
  memset(v->out, BBV_UNSEEN, c.pt->framesize);
  bbv_linkinit(&v->miss, pc, v);
  for (; v->nins < BBV_MAXINS; c.pc++) {
    BCPos pos = proto_bcpos(c.pt, c.pc);
    if (pos >= c.pt->sizebc) return BBV_FAILED;
    if (c.pc != pc && (P->targets[pos >> 3] & (1u << (pos & 7)))) break;
    status = bbv_record(&c);
    if (status == BBV_STOP) {
      if (!v->nins && !v->nguard) return BBV_INTERP;
      break;
    }
    v->nins++;
    if (status == BBV_END) break;
  }
  if (first && !v->generic && status != BBV_STOP &&
      c.pc < proto_bc(c.pt) + c.pt->sizebc &&
      c.target[0] != pc && c.target[1] != pc)
    bbv_carry(&c, from);
  bbv_optloads(&c);
  bbv_allocate(&c, from);
  B->oom = 0;
  dasm_setup(B, bbv_actions);
  bbv_emit(&c, status);
  if (B->oom || dasm_checkstep(B, -1) || dasm_link(B, &size) || !size)
    return BBV_FAILED;
  body = dasm_getpclabel(B, BBV_BODY);
  fast = dasm_getpclabel(B, BBV_FAST);
  if (body < 0 || fast < body || (size_t)fast >= size) return BBV_FAILED;
  if (v->pending) {
    sync = dasm_getpclabel(B, BBV_SYNC);
    if (sync < 0 || (size_t)sync >= size) return BBV_FAILED;
  }
  page = bbv_reserve(B, P, size);
  if (!page) return BBV_FAILED;
  v->entry = page->code + page->used / sizeof(MCode);
  v->body = v->entry + body / sizeof(MCode);
  v->fast = v->entry + fast / sizeof(MCode);
  v->size = (uint32_t)size;
  if (v->pending) {
    unsigned i;
    for (i = 0; i < 2; i++) {
      BBVLink *link = &v->edge[i];
      if (link->from == v) {
	link->fallback = link->dest.target;
	link->dest.target = v->entry + sync / sizeof(MCode);
      }
    }
  }
  status = dasm_encode(B, v->entry);
  lj_mcode_sync(v->entry, v->entry+size/sizeof(MCode));
  if (!lj_mcode_bbv_protect(page->code, page->size, 0)) return BBV_INVALID;
  if (status) return BBV_FAILED;
  page->used += (size + 15) & ~(size_t)15;
  if (B->keepir && v->nins) {
    size_t n = v->nins * sizeof(BBVIRIns);
    v->ir = (BBVIRIns *)bbv_new(B, n);
    if (v->ir) memcpy(v->ir, c.ir, n);
  }
  return BBV_OK;
}

static int bbv_matches(BBVVersion *v, const TValue *base, BCReg n)
{
  BCReg i;
  for (i = 0; i < n; i++)
    if (v->in[i] != BBV_ANY && v->in[i] != bbv_tag(base+i)) return 0;
  return 1;
}

static MCode *bbv_resolve(lua_State *L, const BCIns *pc, BBVLink *link)
{
  BBVState *B = L2J(L)->bbv;
  GCproto *pt = curr_proto(L);
  BCPos pos = proto_bcpos(pt, pc);
  BBVProto **pp, *P;
  BBVBlock **bp, *b;
  BBVVersion *v;
  BBVRoot *root;
  if (B->g->hookmask || (pt->flags & PROTO_NOJIT) ||
      pos == 0 || pos >= pt->sizebc || pt->framesize > LJ_MAX_SLOTS)
    return (MCode *)lj_vm_bbvinterp;
  pp = bbv_proto(B, pt);
  P = *pp;
  if (!P && !(*pp = P = bbv_newproto(B, pt))) {
    /* Without a weak prototype entry we cannot cache a negative result. */
    B->stats.failures++;
    B->warm[BBV_PCHASH(pc)] = BBV_COOLDOWN;
    return (MCode *)lj_vm_bbvinterp;
  }
  root = &B->root[BBV_PCHASH(pc)];
  if (!link && root->pc != pc) B->shortexit[BBV_PCHASH(pc)] = 0;
  bp = bbv_block(P, pos);
  b = *bp;
  if (!b) {
    b = (BBVBlock *)bbv_new(B, sizeof(*b));
    if (!b) goto fail;
    *bp = b;
    b->pos = pos;
    B->stats.blocks++;
  }
  for (v = b->first; v; v = v->next)
    if (bbv_matches(v, L->base, pt->framesize)) break;
  if (!v) {
    int status;
    if (b->count >= B->maxversions) goto interp;
    v = (BBVVersion *)bbv_new(B, BBV_VERSIZE(pt));
    if (!v) goto fail;
    /* Reserve the final context for unspecialized input. */
    v->generic = b->count + 1 == B->maxversions;
    status = bbv_compile(B, P, v, L->base, pc,
			 !b->first && link ? link->from : NULL, !b->first);
    if (status != BBV_OK) {
      bbv_delete(B, v, BBV_VERSIZE(pt));
      if (status == BBV_INVALID) {
	/* RX transition failed. No link into this page can survive. */
	B->stats.failures++;
	lj_bbv_flushproto(B->g, pt);
	return (MCode *)lj_vm_bbvinterp;
      }
      if (status == BBV_FAILED) goto fail;
      goto interp;
    }
    if (b->last) {
      b->last->next = v;
      b->last->miss.dest.target = v->entry;
    } else {
      b->first = v;
    }
    b->last = v;
    b->count++;
    B->stats.versions++;
    B->stats.compiled++;
    B->stats.irins += v->nins;
    B->stats.elided += v->nelide;
    B->stats.snapshots += v->nsnap;
    B->stats.loopregs += bbv_bitcount(v->loopregs);
    B->stats.hoisted += v->nkreg;
    B->stats.loadchecks += v->nloadcheck;
    B->stats.reused += v->nreuse;
    B->stats.carried += v->ncarry;
    B->stats.bytes += v->size;
    B->stats.generic += v->generic;
    B->stats.deferred += v->deferred;
    B->stats.links += v->self;
    B->stats.direct += v->self;
    if (v->regin) B->stats.reglinks += v->self;
  }
  if (!link) {
    root->pc = pc;
    root->target = b->first->entry;
  } else if (!link->from) {
    /* The callee may have modified open upvalues. Recheck all live-ins. */
    B->stats.links++;
    bbv_linktarget(link, b->first->entry);
  } else if (link != &link->from->miss) {
    B->stats.links++;
    if (bbv_implies(link->from, v, pt->framesize)) {
      if (v->regin && bbv_regs_match(link->from, v)) {
	if (link->fallback && !(link->from->pending & ~v->accept)) {
	  link->dest.target = v->fast;  /* Bypass the writeback sequence. */
	  B->stats.forwarded++;
	} else {
	  bbv_linktarget(link, v->fast);
	}
	B->stats.reglinks++;
      } else {
	bbv_linktarget(link, v->body);
      }
      B->stats.direct++;
    } else {
      bbv_linktarget(link, b->first->entry);
    }
  }
  return v->body;
fail:
  B->stats.failures++;
interp:
  /* A failed specialization must not shadow earlier working versions. */
  if (b && b->first) {
    b->last->miss.dest.target = (MCode *)lj_vm_bbvexit;
    if (link && (!link->from || link != &link->from->miss))
      bbv_linktarget(link, b->first->entry);
  } else if (link) {
    bbv_linktarget(link, (MCode *)lj_vm_bbvexit);
  }
  if (!link) {
    root->pc = pc;
    root->target = b && b->first ? b->first->entry : (MCode *)lj_vm_bbvinterp;
  }
  return (MCode *)lj_vm_bbvinterp;
}

MCode *lj_bbv_resolve(lua_State *L, const BCIns *pc, BBVLink *link)
{
  ERRNO_SAVE
  MCode *target = bbv_resolve(L, pc, link);
  ERRNO_RESTORE
  return target;
}

#endif
