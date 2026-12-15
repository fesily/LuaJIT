/*
** LuaJIT VM tags, values and objects.
** Copyright (C) 2005-2026 Mike Pall. See Copyright Notice in luajit.h
**
** Portions taken verbatim or adapted from the Lua interpreter.
** Copyright (C) 1994-2008 Lua.org, PUC-Rio. See Copyright Notice in lua.h
*/

#ifndef _LJ_OBJ_H
#define _LJ_OBJ_H

#include "lua.h"
#include "lj_def.h"
#include "lj_arch.h"

/* -- Memory references --------------------------------------------------- */

/* Memory and GC object sizes. */
typedef uint32_t MSize;
#if LJ_GC64
typedef uint64_t GCSize;
#else
typedef uint32_t GCSize;
#endif

/* Memory reference */
typedef struct MRef {
#if LJ_GC64
  uint64_t ptr64;	/* True 64 bit pointer. */
#else
  uint32_t ptr32;	/* Pseudo 32 bit pointer. */
#endif
} MRef;

#if LJ_GC64
#define mref(r, t)	((t *)(void *)(r).ptr64)
#define mrefu(r)	((r).ptr64)

#define setmref(r, p)	((r).ptr64 = (uint64_t)(void *)(p))
#define setmrefu(r, u)	((r).ptr64 = (uint64_t)(u))
#define setmrefr(r, v)	((r).ptr64 = (v).ptr64)
#else
#define mref(r, t)	((t *)(void *)(uintptr_t)(r).ptr32)
#define mrefu(r)	((r).ptr32)

#define setmref(r, p)	((r).ptr32 = (uint32_t)(uintptr_t)(void *)(p))
#define setmrefu(r, u)	((r).ptr32 = (uint32_t)(u))
#define setmrefr(r, v)	((r).ptr32 = (v).ptr32)
#endif

/* -- GC object references ------------------------------------------------ */

/* GCobj reference */
typedef struct GCRef {
#if LJ_GC64
  uint64_t gcptr64;	/* True 64 bit pointer. */
#else
  uint32_t gcptr32;	/* Pseudo 32 bit pointer. */
#endif
} GCRef;

/* Common GC header for all collectable objects. */
#define GCHeader	GCRef nextgc; uint8_t marked; uint8_t gct
/* This occupies 6 bytes, so use the next 2 bytes for non-32 bit fields. */

#if LJ_GC64
#define gcref(r)	((GCobj *)(r).gcptr64)
#define gcrefp(r, t)	((t *)(void *)(r).gcptr64)
#define gcrefu(r)	((r).gcptr64)
#define gcrefeq(r1, r2)	((r1).gcptr64 == (r2).gcptr64)

#define setgcref(r, gc)	((r).gcptr64 = (uint64_t)&(gc)->gch)
#define setgcreft(r, gc, it) \
  (r).gcptr64 = (uint64_t)&(gc)->gch | (((uint64_t)(it)) << 47)
#define setgcrefp(r, p)	((r).gcptr64 = (uint64_t)(p))
#define setgcrefnull(r)	((r).gcptr64 = 0)
#define setgcrefr(r, v)	((r).gcptr64 = (v).gcptr64)
#else
#define gcref(r)	((GCobj *)(uintptr_t)(r).gcptr32)
#define gcrefp(r, t)	((t *)(void *)(uintptr_t)(r).gcptr32)
#define gcrefu(r)	((r).gcptr32)
#define gcrefeq(r1, r2)	((r1).gcptr32 == (r2).gcptr32)

#define setgcref(r, gc)	((r).gcptr32 = (uint32_t)(uintptr_t)&(gc)->gch)
#define setgcrefp(r, p)	((r).gcptr32 = (uint32_t)(uintptr_t)(p))
#define setgcrefnull(r)	((r).gcptr32 = 0)
#define setgcrefr(r, v)	((r).gcptr32 = (v).gcptr32)
#endif

#define gcnext(gc)	(gcref((gc)->gch.nextgc))

/* IMPORTANT NOTE:
**
** All uses of the setgcref* macros MUST be accompanied with a write barrier.
**
** This is to ensure the integrity of the incremental GC. The invariant
** to preserve is that a black object never points to a white object.
** I.e. never store a white object into a field of a black object.
**
** It's ok to LEAVE OUT the write barrier ONLY in the following cases:
** - The source is not a GC object (NULL).
** - The target is a GC root. I.e. everything in global_State.
** - The target is a lua_State field (threads are never black).
** - The target is a stack slot, see setgcV et al.
** - The target is an open upvalue, i.e. pointing to a stack slot.
** - The target is a newly created object (i.e. marked white). But make
**   sure nothing invokes the GC inbetween.
** - The target and the source are the same object (self-reference).
** - The target already contains the object (e.g. moving elements around).
**
** The most common case is a store to a stack slot. All other cases where
** a barrier has been omitted are annotated with a NOBARRIER comment.
**
** The same logic applies for stores to table slots (array part or hash
** part). ALL uses of lj_tab_set* require a barrier for the stored value
** *and* the stored key, based on the above rules. In practice this means
** a barrier is needed if *either* of the key or value are a GC object.
**
** It's ok to LEAVE OUT the write barrier in the following special cases:
** - The stored value is nil. The key doesn't matter because it's either
**   not resurrected or lj_tab_newkey() will take care of the key barrier.
** - The key doesn't matter if the *previously* stored value is guaranteed
**   to be non-nil (because the key is kept alive in the table).
** - The key doesn't matter if it's guaranteed not to be part of the table,
**   since lj_tab_newkey() takes care of the key barrier. This applies
**   trivially to new tables, but watch out for resurrected keys. Storing
**   a nil value leaves the key in the table!
**
** In case of doubt use lj_gc_anybarriert() as it's rather cheap. It's used
** by the interpreter for all table stores.
**
** Note: In contrast to Lua's GC, LuaJIT's GC does *not* specially mark
** dead keys in tables. The reference is left in, but it's guaranteed to
** be never dereferenced as long as the value is nil. It's ok if the key is
** freed or if any object subsequently gets the same address.
**
** Not destroying dead keys helps to keep key hash slots stable. This avoids
** specialization back-off for HREFK when a value flips between nil and
** non-nil and the GC gets in the way. It also allows safely hoisting
** HREF/HREFK across GC steps. Dead keys are only removed if a table is
** resized (i.e. by NEWREF) and xREF must not be CSEd across a resize.
**
** The trade-off is that a write barrier for tables must take the key into
** account, too. Implicitly resurrecting the key by storing a non-nil value
** may invalidate the incremental GC invariant.
*/

/* -- Common type definitions --------------------------------------------- */

/* Types for handling bytecodes. Need this here, details in lj_bc.h. */
typedef uint32_t BCIns;  /* Bytecode instruction. */
typedef uint32_t BCPos;  /* Bytecode position. */
typedef uint32_t BCReg;  /* Bytecode register. */
typedef int32_t BCLine;  /* Bytecode line number. */

/* Internal assembler functions. Never call these directly from C. */
typedef void (*ASMFunction)(void);

/* Resizable string buffer. Need this here, details in lj_buf.h. */
#define SBufHeader	char *w, *e, *b; MRef L
typedef struct SBuf {
  SBufHeader;
} SBuf;

/* -- Tags and values ----------------------------------------------------- */

/* Frame link. */
typedef union {
  int32_t ftsz;		/* Frame type and size of previous frame. */
  MRef pcr;		/* Or PC for Lua frames. */
} FrameLink;

/* Tagged value. */
typedef LJ_ALIGN(8) union TValue {
  uint64_t u64;		/* 64 bit pattern overlaps number. */
  lua_Number n;		/* Number object overlaps split tag/value object. */
#if LJ_GC64
  GCRef gcr;		/* GCobj reference with tag. */
  int64_t it64;
  struct {
    LJ_ENDIAN_LOHI(
      int32_t i;	/* Integer value. */
    , uint32_t it;	/* Internal object tag. Must overlap MSW of number. */
    )
  };
#else
  struct {
    LJ_ENDIAN_LOHI(
      union {
	GCRef gcr;	/* GCobj reference (if any). */
	int32_t i;	/* Integer value. */
      };
    , uint32_t it;	/* Internal object tag. Must overlap MSW of number. */
    )
  };
#endif
#if LJ_FR2
  int64_t ftsz;		/* Frame type and size of previous frame, or PC. */
#else
  struct {
    LJ_ENDIAN_LOHI(
      GCRef func;	/* Function for next frame (or dummy L). */
    , FrameLink tp;	/* Link to previous frame. */
    )
  } fr;
#endif
  struct {
    LJ_ENDIAN_LOHI(
      uint32_t lo;	/* Lower 32 bits of number. */
    , uint32_t hi;	/* Upper 32 bits of number. */
    )
  } u32;
} TValue;

typedef const TValue cTValue;

#define tvref(r)	(mref(r, TValue))

/* More external and GCobj tags for internal objects. */
#define LAST_TT		LUA_TTHREAD
#define LUA_TPROTO	(LAST_TT+1)
#define LUA_TCDATA	(LAST_TT+2)

/* Internal object tags.
**
** Format for 32 bit GC references (!LJ_GC64):
**
** Internal tags overlap the MSW of a number object (must be a double).
** Interpreted as a double these are special NaNs. The FPU only generates
** one type of NaN (0xfff8_0000_0000_0000). So MSWs > 0xfff80000 are available
** for use as internal tags. Small negative numbers are used to shorten the
** encoding of type comparisons (reg/mem against sign-ext. 8 bit immediate).
**
**                  ---MSW---.---LSW---
** primitive types |  itype  |         |
** lightuserdata   |  itype  |  void * |  (32 bit platforms)
** lightuserdata   |ffff|seg|    ofs   |  (64 bit platforms)
** GC objects      |  itype  |  GCRef  |
** int (LJ_DUALNUM)|  itype  |   int   |
** number           -------double------
**
** Format for 64 bit GC references (LJ_GC64):
**
** The upper 13 bits must be 1 (0xfff8...) for a special NaN. The next
** 4 bits hold the internal tag. The lowest 47 bits either hold a pointer,
** a zero-extended 32 bit integer or all bits set to 1 for primitive types.
**
**                     ------MSW------.------LSW------
** primitive types    |1..1|itype|1..................1|
** GC objects         |1..1|itype|-------GCRef--------|
** lightuserdata      |1..1|itype|seg|------ofs-------|
** int (LJ_DUALNUM)   |1..1|itype|0..0|-----int-------|
** number              ------------double-------------
**
** ORDER LJ_T
** Primitive types nil/false/true must be first, lightuserdata next.
** GC objects are at the end, table/userdata must be lowest.
** Also check lj_ir.h for similar ordering constraints.
*/
#define LJ_TNIL			(~0u)
#define LJ_TFALSE		(~1u)
#define LJ_TTRUE		(~2u)
#define LJ_TLIGHTUD		(~3u)
#define LJ_TSTR			(~4u)
#define LJ_TUPVAL		(~5u)
#define LJ_TTHREAD		(~6u)
#define LJ_TPROTO		(~7u)
#define LJ_TFUNC		(~8u)
#define LJ_TTRACE		(~9u)
#define LJ_TCDATA		(~10u)
#define LJ_TTAB			(~11u)
#define LJ_TUDATA		(~12u)
/* This is just the canonical number type used in some places. */
#define LJ_TNUMX		(~13u)

/* Integers have itype == LJ_TISNUM doubles have itype < LJ_TISNUM */
#if LJ_64 && !LJ_GC64
#define LJ_TISNUM		0xfffeffffu
#else
#define LJ_TISNUM		LJ_TNUMX
#endif
#define LJ_TISTRUECOND		LJ_TFALSE
#define LJ_TISPRI		LJ_TTRUE
#define LJ_TISGCV		(LJ_TSTR+1)
#define LJ_TISTABUD		LJ_TTAB

/* Type marker for slot holding a traversal index. Must be lightuserdata. */
#define LJ_KEYINDEX		0xfffe7fffu

#if LJ_GC64
#define LJ_GCVMASK		(((uint64_t)1 << 47) - 1)
#endif

#if LJ_64
/* To stay within 47 bits, lightuserdata is segmented. */
#define LJ_LIGHTUD_BITS_SEG	8
#define LJ_LIGHTUD_BITS_LO	(47 - LJ_LIGHTUD_BITS_SEG)
#endif

/* -- String object ------------------------------------------------------- */

typedef uint32_t StrHash;	/* String hash value. */
typedef uint32_t StrID;		/* String ID. */

/* String object header. String payload follows. */
typedef struct GCstr {
  GCHeader;
  uint8_t reserved;	/* Used by lexer for fast lookup of reserved words. */
  uint8_t hashalg;	/* Hash algorithm (bit 0) + SJ_STR_IN_OOP_INST (bit 6) + SJ_STR_IN_MT (bit 7). */
#ifdef STARVEJIT
/* Bit 7 of GCstr.hashalg marks strings ever present in any SJ_TAB_EVER_MT table
** (metatable or __index target). Bit 6 marks strings ever present as own-keys on
** any table whose metatable has SJ_TAB_EVER_MT | SJ_TAB_OOP_MT.
** Bit 5 marks the 18 core Lua stdlib keys watched by g->sj_g_std_epoch (R31A-P5b).
** Bit 4 marks constant keys assumed !SJ_STR_IN_OOP_INST by JIT traces (watched
** by g->sj_oop_key_gen; any 0->1 flip of SJ_STR_IN_OOP_INST bumps sj_oop_key_gen).
** Bit 0 remains the string hash algorithm selector. */
#define SJ_STR_OOP_GUARDED	0x10u
#define SJ_STR_STD_GKEY		0x20u
#define SJ_STR_IN_OOP_INST	0x40u
#define SJ_STR_IN_MT		0x80u
#endif
  StrID sid;		/* Interned string ID. */
  StrHash hash;		/* Hash of string. */
  MSize len;		/* Size of string. */
} GCstr;

#define strref(r)	(&gcref((r))->str)
#define strdata(s)	((const char *)((s)+1))
#define strdatawr(s)	((char *)((s)+1))
#define strVdata(o)	strdata(strV(o))

/* -- Userdata object ----------------------------------------------------- */

/* Userdata object. Payload follows. */
typedef struct GCudata {
  GCHeader;
  uint8_t udtype;	/* Userdata type. */
  uint8_t unused2;
  GCRef env;		/* Should be at same offset in GCfunc. */
  MSize len;		/* Size of payload. */
  GCRef metatable;	/* Must be at same offset in GCtab. */
  uint32_t align1;	/* To force 8 byte alignment of the payload. */
} GCudata;

/* Userdata types. */
enum {
  UDTYPE_USERDATA,	/* Regular userdata. */
  UDTYPE_IO_FILE,	/* I/O library FILE. */
  UDTYPE_FFI_CLIB,	/* FFI C library namespace. */
  UDTYPE_BUFFER,	/* String buffer. */
  UDTYPE__MAX
};

#define uddata(u)	((void *)((u)+1))
#define sizeudata(u)	(sizeof(struct GCudata)+(u)->len)

/* -- C data object ------------------------------------------------------- */

/* C data object. Payload follows. */
typedef struct GCcdata {
  GCHeader;
  uint16_t ctypeid;	/* C type ID. */
} GCcdata;

/* Prepended to variable-sized or realigned C data objects. */
typedef struct GCcdataVar {
  uint16_t offset;	/* Offset to allocated memory (relative to GCcdata). */
  uint16_t extra;	/* Extra space allocated (incl. GCcdata + GCcdatav). */
  MSize len;		/* Size of payload. */
} GCcdataVar;

#define cdataptr(cd)	((void *)((cd)+1))
#define cdataisv(cd)	((cd)->marked & 0x80)
#define cdatav(cd)	((GCcdataVar *)((char *)(cd) - sizeof(GCcdataVar)))
#define cdatavlen(cd)	check_exp(cdataisv(cd), cdatav(cd)->len)
#define sizecdatav(cd)	(cdatavlen(cd) + cdatav(cd)->extra)
#define memcdatav(cd)	((void *)((char *)(cd) - cdatav(cd)->offset))

/* -- Prototype object ---------------------------------------------------- */

#define SCALE_NUM_GCO	((int32_t)sizeof(lua_Number)/sizeof(GCRef))
#define round_nkgc(n)	(((n) + SCALE_NUM_GCO-1) & ~(SCALE_NUM_GCO-1))

#ifdef STARVEJIT
/* A native Lua 5.1 input chunk owns one immutable byte buffer. It has no
** GC edges and can outlive the root prototype when a child escapes. */
typedef struct SJChunk51 {
  MSize refs, bytes;
  uint8_t data[1];
} SJChunk51;
#endif

typedef struct GCproto {
  GCHeader;
  uint8_t numparams;	/* Number of parameters. */
  uint8_t framesize;	/* Fixed frame size. */
  MSize sizebc;		/* Number of bytecode instructions. */
#if LJ_GC64
  uint32_t sj_flags;	/* StarveJIT per-prototype flags (reuses GC64 pad). */
#elif defined(STARVEJIT)
  uint32_t sj_flags;
#endif
  GCRef gclist;
  MRef k;		/* Split constant array (points to the middle). */
  MRef uv;		/* Upvalue list. local slot|0x8000 or parent uv idx. */
  MSize sizekgc;	/* Number of collectable constants. */
  MSize sizekn;		/* Number of lua_Number constants. */
  MSize sizept;		/* Total size including colocated arrays. */
  uint8_t sizeuv;	/* Number of upvalues. */
  uint8_t flags;	/* Miscellaneous flags (see below). */
  uint16_t trace;	/* Anchor for chain of root traces. */
  /* ------ The following fields are for debugging/tracebacks only ------ */
  GCRef chunkname;	/* Name of the chunk this function was defined in. */
  BCLine firstline;	/* First line of the function definition. */
  BCLine numline;	/* Number of lines for the function definition. */
  MRef lineinfo;	/* Compressed map from bytecode ins. to source line. */
  MRef uvinfo;		/* Upvalue names. */
  MRef varinfo;		/* Names and compressed extents of local variables. */
#ifdef STARVEJIT
  TValue *kext;		/* Extended constant pool (>65,535 constants). */
  MSize sizekext;	/* Number of extended constants. */
  SJChunk51 *sj_luac51;
  MSize sj_luac51_len, sj_luac51_offset;  /* Body range, excluding header. */
  void *sj_mjit_entry;	/* Tier-1 Method JIT entry point (NULL = not compiled). */
  void *sj_mjit_meta;	/* Tier-1 Method JIT per-proto metadata & ICs. */
  uint16_t sj_mjit_calls; /* Hot-call counter for Tier-1 compilation trigger. */
  uint16_t sj_mjit_flags; /* Tier-1 flags (SJ_MJIT_F_*). */
  uint16_t sj_mjit_t2_cnt; /* Tier-1 call countdown to Tier-2 func promotion. */
  uint16_t sj_mjit_t2_tries; /* Remaining Tier-2 promotion attempts. */
#endif
} GCproto;

/* Flags for prototype. */
#define PROTO_CHILD		0x01	/* Has child prototypes. */
#define PROTO_VARARG		0x02	/* Vararg function. */
#ifdef STARVEJIT
#define SJ_PROTO_HASARG		0x01	/* Vararg func has implicit local 'arg'. */
#define SJ_PROTO_NEEDSARG	0x02	/* Populate implicit 'arg' table on entry. */
#define SJ_PROTO_SELF_REC	0x04	/* Proto has recorded self-recursion. */
#endif
#define PROTO_FFI		0x04	/* Uses BC_KCDATA for FFI datatypes. */
#define PROTO_NOJIT		0x08	/* JIT disabled for this function. */
#define PROTO_ILOOP		0x10	/* Patched bytecode with ILOOP etc. */
#define PROTO_BITOP		0x80	/* Uses bit operator bytecodes. */
/* Only used during parsing. */
#define PROTO_HAS_RETURN	0x20	/* Already emitted a return. */
#define PROTO_FIXUP_RETURN	0x40	/* Need to fixup emitted returns. */
/* Top bits used for counting created closures. */
#define PROTO_CLCOUNT		0x20	/* Base of saturating 3 bit counter. */
#define PROTO_CLC_BITS		3
#define PROTO_CLC_POLY		(3*PROTO_CLCOUNT)  /* Polymorphic threshold. */

#define PROTO_UV_LOCAL		0x8000	/* Upvalue for local slot. */
#define PROTO_UV_IMMUTABLE	0x4000	/* Immutable upvalue. */
#ifdef STARVEJIT
#define PROTO_UV_PRECLOSE	0x2000	/* Already-initialized immutable local. */
#endif

#define proto_kgc(pt, idx) \
  check_exp((uintptr_t)(intptr_t)(idx) >= ~(uintptr_t)(pt)->sizekgc+1u, \
	    gcref(mref((pt)->k, GCRef)[(idx)]))
#define proto_knumtv(pt, idx) \
  check_exp((uintptr_t)(idx) < (pt)->sizekn, &mref((pt)->k, TValue)[(idx)])
#define proto_bc(pt)		((BCIns *)((char *)(pt) + sizeof(GCproto)))
#define proto_bcpos(pt, pc)	((BCPos)((pc) - proto_bc(pt)))
#define proto_uv(pt)		(mref((pt)->uv, uint16_t))

#define proto_chunkname(pt)	(strref((pt)->chunkname))
#define proto_chunknamestr(pt)	(strdata(proto_chunkname((pt))))
#define proto_lineinfo(pt)	(mref((pt)->lineinfo, const void))
#define proto_uvinfo(pt)	(mref((pt)->uvinfo, const uint8_t))
#define proto_varinfo(pt)	(mref((pt)->varinfo, const uint8_t))

/* -- Upvalue object ------------------------------------------------------ */

typedef struct GCupval {
  GCHeader;
  uint8_t closed;	/* Set if closed (i.e. uv->v == &uv->u.value). */
  uint8_t immutable;	/* Immutable value. */
  union {
    TValue tv;		/* If closed: the value itself. */
    struct {		/* If open: double linked list, anchored at thread. */
      GCRef prev;
      GCRef next;
    };
  };
  MRef v;		/* Points to stack slot (open) or above (closed). */
  uint32_t dhash;	/* Disambiguation hash: dh1 != dh2 => cannot alias. */
} GCupval;

#define uvprev(uv_)	(&gcref((uv_)->prev)->uv)
#define uvnext(uv_)	(&gcref((uv_)->next)->uv)
#define uvval(uv_)	(mref((uv_)->v, TValue))

/* -- Function object (closures) ------------------------------------------ */

/* Common header for functions. env should be at same offset in GCudata. */
#if defined(STARVEJIT) && LJ_GC64
#define GCfuncHeader \
  GCHeader; uint8_t ffid; uint8_t nupvalues; \
  uint16_t sj_tnew_slot; uint16_t sj_tnew_pcoffs; \
  GCRef env; GCRef gclist; MRef pc
#else
#define GCfuncHeader \
  GCHeader; uint8_t ffid; uint8_t nupvalues; \
  GCRef env; GCRef gclist; MRef pc
#endif

typedef struct GCfuncC {
  GCfuncHeader;
  lua_CFunction f;	/* C function to be called. */
  TValue upvalue[1];	/* Array of upvalues (TValue). */
} GCfuncC;

typedef struct GCfuncL {
  GCfuncHeader;
  GCRef uvptr[1];	/* Array of _pointers_ to upvalue objects (GCupval). */
} GCfuncL;

typedef union GCfunc {
  GCfuncC c;
  GCfuncL l;
} GCfunc;

#define FF_LUA		0
#define FF_C		1
#define isluafunc(fn)	((fn)->c.ffid == FF_LUA)
#define iscfunc(fn)	((fn)->c.ffid == FF_C)
#define isffunc(fn)	((fn)->c.ffid > FF_C)
#define funcproto(fn) \
  check_exp(isluafunc(fn), (GCproto *)(mref((fn)->l.pc, char)-sizeof(GCproto)))
#ifdef STARVEJIT
/* LuaJIT LJLIB_LUA bytecode builtins (string.len, math.deg/rad, table.*).
** In PUC-Rio Lua 5.1 these are C library functions; mask them as C functions
** in Lua 5.1-visible introspection, reflection, dump, and hook APIs. */
#define islibluafunc(fn) \
  (isluafunc(fn) && funcproto(fn)->firstline == ~(BCLine)0)
#endif
#define sizeCfunc(n)	(sizeof(GCfuncC)-sizeof(TValue)+sizeof(TValue)*(n))
#define sizeLfunc(n)	(sizeof(GCfuncL)-sizeof(GCRef)+sizeof(GCRef)*(n))

/* -- Table object -------------------------------------------------------- */

/* Hash node. */
typedef struct Node {
  TValue val;		/* Value object. Must be first field. */
  TValue key;		/* Key object. */
  MRef next;		/* Hash chain. */
#if !LJ_GC64
  MRef freetop;		/* Top of free elements (stored in t->node[0]). */
#endif
} Node;

LJ_STATIC_ASSERT(offsetof(Node, val) == 0);

typedef struct GCtab {
  GCHeader;
  uint8_t nomm;		/* Negative cache for fast metamethods. */
  int8_t colo;		/* Array colocation. */
#if defined(STARVEJIT) && LJ_GC64
  uint16_t sj_fb_slot;	/* TNEW(0,0) feedback slot + 1 (0 = untracked). */
  uint8_t sj_fb_gen;	/* Feedback slot generation tag. */
  uint8_t sj_fb_voted;	/* Stepwise anti-outlier vote levels (hi=arr, lo=hash). */
#endif
  MRef array;		/* Array part. */
  GCRef gclist;
  GCRef metatable;	/* Must be at same offset in GCudata. */
  MRef node;		/* Hash part. */
  uint32_t asize;	/* Size of array part (keys [0, asize-1]). */
  uint32_t hmask;	/* Hash part mask (size of hash part - 1). */
#if defined(STARVEJIT) && LJ_GC64
  uint32_t sj_freetop_ofs; /* Byte offset of freetop from t->node (0 when hmask==0). */
  uint32_t sj_str_bloom;   /* 32-bit bloom filter of string keys (1u << (sid & 31)). */
#elif LJ_GC64
  MRef freetop;		/* Top of free elements. */
#endif
} GCtab;

#if defined(STARVEJIT) && LJ_GC64
LJ_STATIC_ASSERT(sizeof(GCtab) == 64);
#endif

#ifdef STARVEJIT
/* Bit 7 of GCtab.nomm caches whether t.__index == t (self-indexing OOP class).
** Bit 6 of GCtab.nomm caches whether t uses a generic property-proxy metatable.
** Bits 0..MM_FAST (0..5) remain the negative metamethod cache.
** Cleared automatically on t->nomm = 0 (any metamethod-key write) and
** initialized to 0x3f (all fast metamethods absent, bits 6..7 = 0) on new/cleared tables.
*/
#define SJ_TAB_SELFIDX_BIT	0x80u
#define SJ_TAB_PROP_PROXY_BIT	0x40u
#define SJ_TAB_NOMM_INIT	((uint8_t)~(SJ_TAB_SELFIDX_BIT | SJ_TAB_PROP_PROXY_BIT))
#if LJ_GC64
/* Free bits in GCtab.sj_fb_voted (votes use bits 0..2 for hash and 4..5 for arr):
**   bit 7 (0x80): SJ_TAB_NOMETA_INDEX — t->metatable (mt2) has no __index.
**   bit 6 (0x40): SJ_TAB_EVER_MT      — t was ever installed as a metatable / __index
**                                       table; string inserts set SJ_STR_IN_MT on key.
**   bit 3 (0x08): SJ_TAB_IS_MT2       — t is cached as an mt2; any write sets
**                                       g->sj_mt2_index_epoch = 1.
*/
#define SJ_TAB_OOP_MT		0x01u	/* Valid ONLY when SJ_TAB_EVER_MT is set (mt has SELFIDX/PROP_PROXY). */
#define SJ_TAB_NO_WEAK_MT	0x02u	/* Valid ONLY when SJ_TAB_EVER_MT is set (mt has no __mode key). */
#define SJ_TAB_IS_MT2		0x08u
#define SJ_TAB_EVER_MT		0x40u
#define SJ_TAB_NOMETA_INDEX	0x80u
#define SJ_TAB_FB_VOTED_FLAGS	(SJ_TAB_IS_MT2 | SJ_TAB_EVER_MT | SJ_TAB_NOMETA_INDEX)
/* Flag bits in upper 2 bits of GCtab.sj_fb_slot (low 14 bits hold slot 0..8192):
**   bit 15 (0x8000): SJ_TAB_IS_TPL       — immutable BC_TDUP gc_tpl marker.
**   bit 14 (0x4000): SJ_TAB_UNMARKED_OOP — may hold string key lacking SJ_STR_IN_OOP_INST.
*/
#define SJ_TAB_FB_SLOT_MASK	0x3fffu
#define SJ_TAB_UNMARKED_OOP	0x4000u
#define SJ_TAB_IS_TPL		0x8000u
#endif
#else
#define SJ_TAB_NOMM_INIT	((uint8_t)~0u)
#endif

#define sizetabcolo(n)	((n)*sizeof(TValue) + sizeof(GCtab))
#if defined(STARVEJIT) && LJ_GC64
/* Bit 6 of GCtab.colo marks colocated GCtab + Node[1<<hbits] (hbits = 1..6 -> 112/160/256/448/832/1600B).
** Bit 7 (sign bit, colo < 0) marks separated hash part, matching array-colocation convention.
*/
#define SJ_TAB_COLO_HASH	0x40
#define SJ_TAB_COLO_HASH_MAX	6u
#define sizetabcolohash(hbits)	(((size_t)1u << (hbits))*sizeof(Node) + sizeof(GCtab))

/* R33A-SJShape: Pure-generic hidden-class / shape-backed string-keyed tables.
** - GCtab.hmask == 0, GCtab.asize == 0, GCtab.node == &shape->nilnode
** - GCtab.sj_freetop_ofs = SJ_SHAPE_TAG | (colo ? SJ_SHAPE_COLO : 0) | (cap_cls << 16) | shape_id
** - GCtab.array == TValue *slots (colocated at (char*)t + 64 when SJ_SHAPE_COLO)
** - GCtab.colo == SJ_TAB_COLO_SHAPE | cap_cls (sign bit 0x80 set if slots separated or unshaped)
*/
#define SJ_TAB_COLO_SHAPE	0x20
#define SJ_SHAPE_TAG		0x80000000u
#define SJ_SHAPE_COLO		0x40000000u
#define SJ_SHAPE_ID_MASK	0x0000ffffu
#define SJ_SHAPE_CAP_SHIFT	16u
#define SJ_SHAPE_MAX_KEYS	56u
#define SJ_SHAPE_NCAPCLS	11u
#define SJ_SHAPE_MAX_TRANS	32u
#define SJ_SHAPE_MAX_SHAPES	32767u
#define SJ_SHAPE_F_HAS_MM	0x01u
#define SJ_SHAPE_F_OOP_MARKED	0x02u

typedef struct SJShapeTrans {
  GCstr *key;
  uint16_t next_id;
} SJShapeTrans;

typedef struct SJShape {
  Node nilnode;			/* MUST be at offset 0: {val=nil, key=nil, next=NULL}! */
  GCstr *inline_keys[8];	/* Inline keys[0..7] (NULL if slot >= nkeys) for O(1) poly JIT guard! */
  uint32_t str_bloom;		/* 32-bit bloom of keys[0..nkeys-1]. */
  uint16_t id;			/* Shape ID (1 = empty root, 2..SJ_SHAPE_MAX_SHAPES-1). */
  uint16_t parent_id;		/* Parent shape ID (0 for root). */
  uint8_t nkeys;		/* Number of string keys in this shape (0..56). */
  uint8_t hash_mask;		/* Power-of-2 minus 1 for slot_hash (0 when nkeys==0). */
  uint8_t flags;		/* SJ_SHAPE_F_* bitmask. */
  uint8_t dict_only;		/* 1 if ntrans saturated (callers unshape). */
  uint16_t ntrans;		/* Outgoing transition count (open-addressed in trans[]). */
  uint16_t trans_cap;		/* Power-of-2 capacity of trans[] (0, 4, 8, ...). */
  GCstr **keys;			/* nkeys GCstr* (marked as GC roots in gc_mark_gcroot). */
  uint8_t *slot_hash;		/* Open-addressed sid & hash_mask -> slot+1 (0=empty). */
  SJShapeTrans *trans;		/* Outgoing key -> next_id transition table. */
} SJShape;

LJ_STATIC_ASSERT(offsetof(SJShape, nilnode) == 0);

LJ_DATA const uint8_t sj_shape_caps[SJ_SHAPE_NCAPCLS];
#define sizetabcoloshape(cap_cls) \
  ((size_t)sj_shape_caps[(cap_cls)] * sizeof(TValue) + sizeof(GCtab))
#define sj_tab_is_shaped(t)	(((t)->sj_freetop_ofs & SJ_SHAPE_TAG) != 0)
#define sj_tab_shape(t)		((SJShape *)noderef((t)->node))
#define sj_tab_shape_id(t)	((t)->sj_freetop_ofs & SJ_SHAPE_ID_MASK)
#define sj_tab_shape_capcls(t)	(((t)->sj_freetop_ofs >> SJ_SHAPE_CAP_SHIFT) & 0xffu)
#define sj_tab_shape_is_colo(t)	(((t)->sj_freetop_ofs & SJ_SHAPE_COLO) != 0)
#define sj_shape_make_tag(id, cap_cls, colo) \
  (SJ_SHAPE_TAG | ((colo) ? SJ_SHAPE_COLO : 0u) | \
   (((uint32_t)(cap_cls)) << SJ_SHAPE_CAP_SHIFT) | ((uint32_t)(id)))
#endif
#define tabref(r)	((GCtab *)gcref((r)))
#define noderef(r)	(mref((r), Node))
#define nextnode(n)	(mref((n)->next, Node))
#if defined(STARVEJIT) && LJ_GC64
#define getfreetop(t, n)	((Node *)((char *)(n) + (t)->sj_freetop_ofs))
#define setfreetop(t, n, v)	((t)->sj_freetop_ofs = (uint32_t)((char *)(v) - (char *)(n)))
#define sj_tab_bloom_add(t, s)	((t)->sj_str_bloom |= (1u << ((s)->sid & 31u)))
#elif LJ_GC64
#define getfreetop(t, n)	(noderef((t)->freetop))
#define setfreetop(t, n, v)	(setmref((t)->freetop, (v)))
#else
#define getfreetop(t, n)	(noderef((n)->freetop))
#define setfreetop(t, n, v)	(setmref((n)->freetop, (v)))
#endif

/* -- State objects ------------------------------------------------------- */

/* VM states. */
enum {
  LJ_VMST_INTERP,	/* Interpreter. */
  LJ_VMST_C,		/* C function. */
  LJ_VMST_GC,		/* Garbage collector. */
  LJ_VMST_EXIT,		/* Trace exit handler. */
  LJ_VMST_RECORD,	/* Trace recorder. */
  LJ_VMST_OPT,		/* Optimizer. */
  LJ_VMST_ASM,		/* Assembler. */
  LJ_VMST__MAX
};

#define setvmstate(g, st)	((g)->vmstate = ~LJ_VMST_##st)

/* Metamethods. ORDER MM */
#ifdef LJ_HASFFI
#define MMDEF_FFI(_) _(new)
#else
#define MMDEF_FFI(_)
#endif

#if LJ_52 || LJ_HASFFI
#define MMDEF_PAIRS(_) _(pairs) _(ipairs)
#else
#define MMDEF_PAIRS(_)
#define MM_pairs	255
#define MM_ipairs	255
#endif

#define MMDEF(_) \
  _(index) _(newindex) _(gc) _(mode) _(eq) _(len) \
  /* Only the above (fast) metamethods are negative cached (max. 8). */ \
  _(lt) _(le) _(concat) _(call) \
  /* The following must be in ORDER ARITH. */ \
  _(add) _(sub) _(mul) _(div) _(mod) _(pow) _(unm) \
  /* The following are used in the standard libraries. */ \
  _(metatable) _(tostring) MMDEF_FFI(_) MMDEF_PAIRS(_)

typedef enum {
#define MMENUM(name)	MM_##name,
MMDEF(MMENUM)
#undef MMENUM
  MM__MAX,
  MM____ = MM__MAX,
  MM_FAST = MM_len
} MMS;
#ifdef STARVEJIT
LJ_STATIC_ASSERT(MM_FAST < 6);
#endif

/* GC root IDs. */
typedef enum {
  GCROOT_MMNAME,	/* Metamethod names. */
  GCROOT_MMNAME_LAST = GCROOT_MMNAME + MM__MAX-1,
  GCROOT_BASEMT,	/* Metatables for base types. */
  GCROOT_BASEMT_NUM = GCROOT_BASEMT + ~LJ_TNUMX,
  GCROOT_IO_INPUT,	/* Userdata for default I/O input file. */
  GCROOT_IO_OUTPUT,	/* Userdata for default I/O output file. */
#if LJ_HASFFI
  GCROOT_FFI_FIN,	/* FFI finalizer table. */
#endif
  GCROOT_MAX
} GCRootID;

#define basemt_it(g, it)	((g)->gcroot[GCROOT_BASEMT+~(it)])
#define basemt_obj(g, o)	((g)->gcroot[GCROOT_BASEMT+itypemap(o)])
#define mmname_str(g, mm)	(strref((g)->gcroot[GCROOT_MMNAME+(mm)]))

/* Garbage collector state. */
typedef struct GCState {
  GCSize total;		/* Memory currently allocated. */
  GCSize threshold;	/* Memory threshold. */
  uint8_t currentwhite;	/* Current white color. */
  uint8_t state;	/* GC state. */
  uint8_t genflags;	/* Generational GC flags. */
#if LJ_64
  uint8_t lightudnum;	/* Number of lightuserdata segments - 1. */
#else
  uint8_t unused1;
#endif
  MSize sweepstr;	/* Sweep position in string table. */
  GCRef root;		/* List of all collectable objects. */
  MRef sweep;		/* Sweep position in root list. */
  GCRef gray;		/* List of gray objects. */
  GCRef grayagain;	/* List of objects for atomic traversal. */
  GCRef weak;		/* List of weak tables (to be cleared). */
  GCRef mmudata;	/* List of userdata (to be finalized). */
  GCSize debt;		/* Debt (how much GC is behind schedule). */
  GCSize estimate;	/* Estimate of memory actually in use. */
  MSize stepmul;	/* Incremental GC step granularity. */
  MSize pause;		/* Pause between successive GC cycles. */
#if LJ_64
  MRef lightudseg;	/* Upper bits of lightuserdata segments. */
#endif
} GCState;

/* Cold generational GC state (placed at end of global_State to preserve hot offsets). */
typedef struct GCGenState {
  GCRef oldroot;	/* First old object in root list. */
  GCRef oldudata;	/* First old userdata after mainthread->nextgc. */
  GCRef oldweak;	/* Live old weak tables (gray, linked via gclist). */
  GCRef oldthreads;	/* Live old threads (gray, linked via gclist). */
  GCSize old_bytes;	/* Live heap size baseline after last major GC. */
  uint32_t *strdirty;	/* Bitset of string hash buckets with young strings. */
  MSize strdirty_words;	/* Allocated word count of strdirty bitset. */
  /* Incremental GCSseparate state. */
  MRef sep_p;		/* Current GCRef * cursor walking mainthread->nextgc. */
  GCRef sep_head;	/* Original mainthread->nextgc head at atomic1 (S_new boundary). */
  size_t sep_udsize;	/* Separated userdata bytes accumulated in GCSseparate. */
  /* Adaptive nursery, LUA_GCSTEP, immediate-free finalizer & DST budget state. */
  GCSize last_minor_after;	/* g->gc.total after last minor/major GC. */
  GCSize step_accum;		/* Accumulated LUA_GCSTEP credit when auto_gc_disabled. */
  uint32_t budget_skip_frames;	/* Consecutive budgeted UpdateGC calls skipping minor GC. */
  uint32_t young_objs;		/* Objects linked ahead of oldroot/oldudata since last cut. */
  uint8_t minor_backoff;	/* Adaptive nursery shift (0..2) after >75% survival. */
  uint8_t in_finalizer;		/* Non-zero while running a candidate C __gc finalizer. */
  uint8_t fin_dirty;		/* Set on any mutating/reentrant API call in C finalizer. */
  uint8_t auto_gc_disabled;	/* Persistent Klei L+0xc0 == 0 auto-GC disable gate. */
#ifdef STARVEJIT
  uint8_t burst_defer_cnt;	/* Consecutive burst frames throttled (0..3). */
  uint64_t last_budget_cpu_ns;	/* Thread CPU ns at end of previous step_budget. */
  GCSize last_budget_total;	/* g->gc.total at end of previous step_budget. */
#if LJ_HASJIT
  MSize trmark_idx;		/* Next TraceNo cursor in GCStrmark (1..sizetrace). */
  uint16_t *trmark_suspect;	/* Suspect/new TraceNos deferred to atomic1. */
  MSize trmark_nsuspect;	/* Entry count in trmark_suspect[]. */
  MSize trmark_capsuspect;	/* Capacity of trmark_suspect[]. */
  uint8_t trmark_overflow;	/* 1 if suspect list OOM'd during GCStrmark. */
  uint8_t trmark_had_flush;	/* 1 if trace_flushroot ran since last dead-trace evict. */
#endif
#endif
} GCGenState;

/* String interning state. */
typedef struct StrInternState {
  GCRef *tab;		/* String hash table anchors. */
  MSize mask;		/* String hash mask (size of hash table - 1). */
  MSize num;		/* Number of strings in hash table. */
  StrID id;		/* Next string ID. */
  uint8_t idreseed;	/* String ID reseed counter. */
  uint8_t second;	/* String interning table uses secondary hashing. */
  uint8_t unused1;
  uint8_t unused2;
  LJ_ALIGN(8) uint64_t seed;	/* Random string seed. */
} StrInternState;

#ifdef STARVEJIT
#define SJ_CCALL_MAXARGS	8
#define SJ_CCALL_MAXRES		7

/* Direct-slot registry metatable cache for luaL_testudata/checkudata/setmetatable. */
#define SJ_UDMT_CACHE_SIZE	64u
#define SJ_UDMT_CACHE_MASK	(SJ_UDMT_CACHE_SIZE - 1u)

typedef struct SJUdMtCache {
  const char *tname;
  Node *slot;
} SJUdMtCache;

#if LJ_GC64
/* Adaptive TNEW(0,0) allocation-site pre-sizing feedback table (24B/slot, 48KB lazy). */
#define SJ_TNEW_FB_SLOTS		8192u
#define SJ_TNEW_FB_MASK			(SJ_TNEW_FB_SLOTS - 1u)
#define SJ_SLAB_MAX_HBITS		6u	/* 64 nodes = 1536B (+64B GCtab = 1600B = SJ_SLAB_MAX_SIZE) */
#define SJ_TNEW_FB_MAX_HBITS		6u	/* Cap presize at 64 nodes (1600B colo); avoids 12KB bloat on sparse tick buckets */
#define SJ_TNEW_FB_MAX_AIDX		4u	/* array levels {0, 2, 4, 8, 16} */

#define SJ_PROTO_TPL_MAX		2048u
#define SJ_PROTO_TPL_INIT_CAP		64u
#define SJ_PROTO_TPL_MAX_KEYS		64u
#define SJ_PROTO_TPL_MAX_CHAINS		32u
#define SJ_PROTO_TPL_MAX_PROBES		32u
#define SJ_PROTO_TPL_PROBE_TIMEOUT	2048u

typedef struct SJTplProbe {
  GCtab   *tab;                         /* GC-rooted probed table (NULL = free). */
  uint32_t start_tick;                  /* g->sj_tpl_clock when probe armed. */
  uint16_t slot;                        /* SJTNewFB slot index. */
  uint8_t  gen;                         /* SJTNewFB generation. */
  uint8_t  k1_cnt;                      /* Captured key count from probe #1. */
  GCstr   *k1[SJ_PROTO_TPL_MAX_KEYS];   /* GC-rooted candidate keys from probe #1. */
} SJTplProbe;

typedef struct SJProtoTpl {
  GCtab   *gc_tpl;       /* Standard GCtab with settabV(&n->val, gc_tpl) sentinels (GC-rooted!) */
  Node    *raw_nodes;    /* Pre-baked Node[hsize] with val = LJ_TNIL and next = NULL */
  uint16_t hsize;        /* 1 << hbits (2..64) */
  uint16_t freetop_i;    /* Index of freetop in raw_nodes[] */
  uint32_t str_bloom;    /* Precomputed 32-bit string-key bloom filter */
  uint8_t  hbits;        /* 1..6 */
  uint8_t  slab_cls;     /* Exact slab bin class (colo total for hbits<=MAX, node for hbits>MAX). */
  uint8_t  nchains;      /* Non-NULL collision chain count (0..32) */
  uint8_t  nomm_safe;    /* 1 if zero fast-metamethod keys -> cloned t->nomm = 0xff */
  uint8_t  fb_gen;       /* SJTNewFB generation tag (for post-template growth voting). */
  uint8_t  retired;      /* 1 if invalidated by subsequent hbits/asize growth upgrade. */
  uint16_t fb_slot;      /* SJTNewFB slot + 1 (0 = untracked, for hbits < MAX growth). */
  uint16_t upgrade_id;   /* R31A-P2: 1-based upgraded SJProtoTpl index (0 = none). */
  uint8_t  upgrade_hbits;/* R31A-P2: Upgraded hbits when retired (0 = none). */
  uint8_t  pad_;         /* Alignment padding. */
  uint8_t  chain_src[SJ_PROTO_TPL_MAX_CHAINS];
  uint8_t  chain_dst[SJ_PROTO_TPL_MAX_CHAINS];
} SJProtoTpl;

typedef struct SJTNewFB {
  uint64_t tag;		/* Non-zero site identity hash key (fn ^ pc). */
  uint16_t tpl_id;	/* 0=none, 1..2048=pool_idx, 0xffff=disabled. */
  uint8_t hbits;	/* Learned hash bits (0..SJ_TNEW_FB_MAX_HBITS). */
  uint8_t asize_idx;	/* Learned array level index (0..SJ_TNEW_FB_MAX_AIDX). */
  uint8_t probe_idx;	/* 0=none, 1..SJ_PROTO_TPL_MAX_PROBES=active probe + 1. */
  uint8_t a_votes;	/* Distinct-table votes for asize_idx + 1. */
  uint8_t gen;		/* Generation counter (bumped on slot eviction). */
  uint8_t decay_cnt;	/* Allocation counter (decays votes every 64 allocs). */
  uint8_t tpl_state;	/* 0=idle, 1=probing1, 2=probing2, 3=ready, 4=disabled. */
  uint8_t alloc_cnt;	/* Saturating allocation counter for template learning. */
  uint8_t h_lvl_votes[SJ_TNEW_FB_MAX_HBITS]; /* Distinct-table votes per hbits level (1..6). */
#define SJ_FB_SHAPE_FROZEN	0x01u	/* R34A: shape_id frozen at LCP (longest common prefix). */
  uint16_t shape_id;	/* R33A: learned LCP/terminal SJShape ID (0=none, 0xffff=disabled). */
  uint8_t shape_cap_cls;/* R33A: learned colocated shape cap_cls (0..10). */
  uint8_t shape_votes;	/* R33A: stability counter for shape_cap_cls / shape_id. */
  uint8_t shape_diverge;/* R33A: distinct tables that unshaped/non-string (disable >= 2). */
  uint8_t shape_cap_votes;/* R33A: quorum counter for post-convergence cap growth. */
  uint8_t shape_flags;	/* R34A: SJ_FB_SHAPE_* flags (bit 0 = FROZEN at LCP). */
  uint8_t shape_max_nkeys;/* R34A: max observed shaped nkeys for cap tracking. */
} SJTNewFB;
LJ_STATIC_ASSERT(sizeof(SJTNewFB) == 32);
#endif

#if !defined(LUAJIT_USE_VALGRIND)
#define SJ_USE_SLAB		1
#define SJ_SLAB_NCLASSES	25u
#define SJ_SLAB_MAX_SIZE	1600u

typedef struct SJSlabChunk {
  struct SJSlabChunk *next;
  uint32_t chunk_size;
  uint32_t total_slots;
} SJSlabChunk;

typedef struct SJSlabBin {
  void *freelist;
  char *bump;
  char *bump_end;
  uint32_t free_cnt;
  uint32_t nchunks;
} SJSlabBin;

typedef struct SJSlabState {
  SJSlabBin bins[SJ_SLAB_NCLASSES];
} SJSlabState;

#if LJ_64
LJ_STATIC_ASSERT(sizeof(SJSlabChunk) == 16);
LJ_STATIC_ASSERT(sizeof(SJSlabBin) == 32);
#endif
#endif
#endif

/* Global state, shared by all threads of a Lua universe. */
typedef struct global_State {
  lua_Alloc allocf;	/* Memory allocator. */
  void *allocd;		/* Memory allocator data. */
  GCState gc;		/* Garbage collector. */
  GCstr strempty;	/* Empty string. */
  uint8_t stremptyz;	/* Zero terminator of empty string. */
  uint8_t hookmask;	/* Hook mask. */
  uint8_t dispatchmode;	/* Dispatch mode. */
  uint8_t vmevmask;	/* VM event mask. */
  StrInternState str;	/* String interning. */
  volatile int32_t vmstate;  /* VM state or current JIT code trace number. */
  GCRef mainthref;	/* Link to main thread. */
  SBuf tmpbuf;		/* Temporary string buffer. */
  TValue tmptv, tmptv2;	/* Temporary TValues. */
  Node nilnode;		/* Fallback 1-element hash part (nil key and value). */
  TValue registrytv;	/* Anchor for registry. */
  GCRef vmthref;	/* Link to VM thread. */
  GCupval uvhead;	/* Head of double-linked list of all open upvalues. */
  int32_t hookcount;	/* Instruction hook countdown. */
  int32_t hookcstart;	/* Start count for instruction hook counter. */
  lua_Hook hookf;	/* Hook function. */
  lua_CFunction wrapf;	/* Wrapper for C function calls. */
  lua_CFunction panic;	/* Called as a last resort for errors. */
  BCIns bc_cfunc_int;	/* Bytecode for internal C function calls. */
  BCIns bc_cfunc_ext;	/* Bytecode for external C function calls. */
  GCRef cur_L;		/* Currently executing lua_State. */
  MRef jit_base;	/* Current JIT code L->base or NULL. */
  MRef ctype_state;	/* Pointer to C type state. */
  PRNGState prng;	/* Global PRNG state. */
  GCRef gcroot[GCROOT_MAX];  /* GC roots. */
  GCGenState gcgen;	/* Generational GC state. */
#ifdef STARVEJIT
  uint32_t sj_deep_active;        /* Exact count of threads with L->stacksize >= 32768. */
  uint8_t sj_recording_ccall;     /* Currently recording C call via LJ_POST_CCALL. */
  uint8_t sj_ccall_reentered;     /* C call re-entered Lua/GC/hook during recording. */
  uint8_t sj_in_jit_ccall;        /* Currently inside C fn->c.f(L) in sj_jit_ccall(). */
  uint8_t sj_ccall_depth;         /* Active re-entrant sj_jit_ccall frames (0..SJ_CCALL_MAX_DEPTH). */
  uint8_t sj_ccall_force_exit;    /* Runtime C/bridge call re-entered/grew stack; force exit. */
  uint8_t sj_ccall_need_flush;    /* Deferred lj_trace_flushall requested during sj_jit_ccall. */
  uint8_t sj_ccall_poly_flag;     /* Pending post-call result copy in lj_trace_exit. */
  uint8_t sj_ccall_poly_cbase;    /* Destination caller slot for poly exit copy. */
  uint8_t sj_ccall_poly_multres;  /* Whether to set L->top = L->base + cbase + nwant. */
  uint32_t sj_ccall_poly_nwant;   /* Number of results to copy in lj_trace_exit. */
  uint32_t sj_ccall_grow_need;    /* Stack headroom needed after -1 exit in lj_trace_exit. */
  struct SJCCallFrame *sj_ccall_prev; /* C-stack saved outer sj_jit_ccall frame (depth >= 2). */
  GCfunc *sj_active_ccall_fn;     /* Active C function being recorded or executed. */
  GCRef sj_active_ccall_L;        /* Active lua_State executing sj_jit_ccall. */
  GCSize sj_saved_gc_threshold;   /* Saved g->gc.threshold during sj_jit_ccall. */
  TValue *sj_saved_stack;         /* Saved tvref(L->stack) before fn->c.f(L). */
  TValue *sj_saved_base;          /* Saved L->base before fn->c.f(L). */
  TValue *sj_saved_jit_base;      /* Saved tvref(g->jit_base) before fn->c.f(L). */
  uint64_t sj_ccall_raw[SJ_CCALL_MAXARGS]; /* Unboxed 64-bit arg/res bridge for sj_jit_ccall. */
  TValue sj_ccall_poly[SJ_CCALL_MAXRES];   /* GC-rooted poly-exit results (active iff poly_flag). */
  TValue *sj_ccall_poly_ext;      /* Overflow poly-exit buffer for MULTRES > SJ_CCALL_MAXRES. */
  uint32_t sj_ccall_poly_ext_cap; /* Capacity of sj_ccall_poly_ext. */
  uint8_t sj_prof_alloc_on;       /* Mirrored sj_prof_alloc_flag for inline JIT TNEW check. */
  uint8_t sj_gc_defer_streak;     /* Consecutive heavy frames with deferred GC (0..12). */
  int64_t sj_prof_alloc_countdown;/* Per-state byte countdown for inline JIT/C alloc sampling. */
#if LJ_GC64
  uint8_t sj_tnew_presize;        /* Adaptive TNEW(0,0) pre-sizing enabled flag. */
  uint8_t sj_tnew_presize_locked; /* Set if STARVEJIT_TNEW_PRESIZE=0 overrides API. */
  uint8_t sj_tnew_tpl_disabled;   /* Set if STARVEJIT_TNEW_TEMPLATE=0 disables cloning. */
  uint8_t sj_tpl_active_probes;   /* Active entries in sj_tpl_probes (0..32). */
  uint16_t sj_tpl_count;          /* Allocated SJProtoTpl entries (0..SJ_PROTO_TPL_MAX). */
  uint16_t sj_tpl_cap;            /* Current capacity of sj_tpl_pool (0..SJ_PROTO_TPL_MAX). */
  uint32_t sj_tpl_clock;          /* Monotonic lj_tab_new_fb tick counter for probe aging. */
  SJTNewFB *sj_tnew_fb;           /* Lazily allocated 8192-slot TNEW feedback table. */
  SJProtoTpl *sj_tpl_pool;        /* Lazily grown proto-table template pool (up to 2048). */
  SJTplProbe *sj_tpl_probes;      /* Lazily allocated 32-slot concurrent probe table. */
#endif
  uintptr_t sj_ro_start;          /* Host .rodata/.rdata base for ptr-identity MT cache. */
  size_t sj_ro_size;              /* Host .rodata/.rdata size (0 = disabled). */
  SJUdMtCache sj_udmt_cache[SJ_UDMT_CACHE_SIZE]; /* Direct-slot registry MT cache. */
  void *sj_direct_tab;            /* Lazily allocated direct C-call intrinsic table. */
  uint32_t sj_direct_count;       /* Number of registered direct C-call intrinsics. */
  uint32_t sj_gc_defer_frame_us;  /* Heavy-frame GC deferral threshold us (0 = off). */
  uint32_t sj_oop_key_gen;        /* Bumped when any SJ_STR_OOP_GUARDED key enters an OOP inst. */
  uint8_t sj_mjit_enabled;        /* Tier-1 Method JIT enabled (STARVEJIT_MJIT). */
  uint8_t sj_mjit_active;         /* 1 iff enabled && JIT_F_ON && no hooks/rec/prof. */
  uint16_t sj_mjit_hotfunc;       /* Call count threshold for Tier-1 compilation. */
  uint16_t sj_mjit_t2_hotfunc;    /* Tier-1 calls before Tier-2 func promotion (0=off). */
  uint8_t sj_rec_prop_bypass;     /* Lockstep counter: Tier-2 bypassed prop-proxy metamethod. */
  uint8_t sj_prop_builtins_ok;    /* 1 iff sj_prop_env has unmodified rawget/rawset/getmetatable. */
  uint8_t sj_mt2_index_epoch;     /* 0 while no SJ_TAB_IS_MT2 table has been mutated; 1 = invalidated. */
  uint8_t sj_g_std_epoch;         /* R31A-P5b: 0 while core stdlib keys in sj_g_std_env unmodified. */
#if LJ_GC64
  uint8_t sj_no_shape;            /* R33A: STARVEJIT_NO_SHAPE=1 kill-switch (fills pad). */
#endif
  uint8_t sj_ffi_lex_allow;       /* Non-zero only during plugin chunk lexing for 1LL/1i literals. */
  GCtab *sj_g_std_env;            /* R31A-P5b: mainthread(g)->env once armed (NULL until armed). */
  uint64_t sj_mjit_gc_epoch;      /* Bumped on lj_tab_free for UAF-proof IC mt cache. */
  void *sj_mjit_state;            /* Opaque SJMjitState * (arenas, stats). */
  /* Verified env cache for Tier-1.5 / Tier-2 SJ_TAB_PROP_PROXY_BIT fast-paths. */
  GCstr *sj_prop_pkey;            /* Backing key string (e.g. "_"), cleared in lj_str_free. */
  GCstr *sj_prop_s_rg;            /* Cached "rawget" GCstr*, cleared in lj_str_free. */
  GCstr *sj_prop_s_rs;            /* Cached "rawset" GCstr*, cleared in lj_str_free. */
  GCstr *sj_prop_s_gm;            /* Cached "getmetatable" GCstr*, cleared in lj_str_free. */
  GCtab *sj_prop_env;             /* Verified mainthread env table (_G). */
  Node *sj_prop_env_node;         /* Verified env->node pointer (catches rehash). */
  uint32_t sj_prop_env_hmask;     /* Verified env->hmask. */
  uint32_t sj_prop_rawget_ofs;    /* Byte offset into env->node for "rawget". */
  uint32_t sj_prop_rawset_ofs;    /* Byte offset into env->node for "rawset". */
  uint32_t sj_prop_getmt_ofs;     /* Byte offset into env->node for "getmetatable". */
  uint64_t sj_prop_rawget_tv;     /* Expected tagged TValue for rawget (FF_rawget). */
  uint64_t sj_prop_rawset_tv;     /* Expected tagged TValue for rawset (FF_rawset). */
  uint64_t sj_prop_getmt_tv;      /* Expected tagged TValue for getmetatable. */
#ifdef SJ_USE_SLAB
  SJSlabState sj_slab;            /* 22-class segregated slab allocator (MUST be last). */
#endif
#endif
} global_State;

#define mainthread(g)	(&gcref(g->mainthref)->th)
#define vmthread(g)	(&gcref(g->vmthref)->th)
#define niltv(L) \
  check_exp(tvisnil(&G(L)->nilnode.val), &G(L)->nilnode.val)
#define niltvg(g) \
  check_exp(tvisnil(&(g)->nilnode.val), &(g)->nilnode.val)

/* Hook management. Hook event masks are defined in lua.h. */
#define HOOK_EVENTMASK		0x0f
#define HOOK_ACTIVE		0x10
#define HOOK_ACTIVE_SHIFT	4
#define HOOK_VMEVENT		0x20
#define HOOK_GC			0x40
#define HOOK_PROFILE		0x80
#define hook_active(g)		((g)->hookmask & HOOK_ACTIVE)
#define hook_enter(g)		((g)->hookmask |= HOOK_ACTIVE)
#define hook_entergc(g) \
  ((g)->hookmask = ((g)->hookmask | (HOOK_ACTIVE|HOOK_GC)) & ~HOOK_PROFILE)
#define hook_vmevent(g)		((g)->hookmask |= (HOOK_ACTIVE|HOOK_VMEVENT))
#define hook_leave(g)		((g)->hookmask &= ~HOOK_ACTIVE)
#define hook_save(g)		((g)->hookmask & ~HOOK_EVENTMASK)
#define hook_restore(g, h) \
  ((g)->hookmask = ((g)->hookmask & HOOK_EVENTMASK) | (h))

#ifdef STARVEJIT
typedef struct SJTailCall {
  int32_t frame_slot;	/* (frame - stack) slot index of the surviving frame. */
  int32_t count;	/* Number of tailcalls collapsed into this frame. */
} SJTailCall;
#endif

/* Per-thread state object. */
struct lua_State {
  GCHeader;
  uint8_t dummy_ffid;	/* Fake FF_C for curr_funcisL() on dummy frames. */
  uint8_t status;	/* Thread status. */
  MRef glref;		/* Link to global state. */
  GCRef gclist;		/* GC chain. */
  TValue *base;		/* Base of currently executing function. */
  TValue *top;		/* First free slot in the stack. */
  MRef maxstack;	/* Last free slot in the stack. */
  MRef stack;		/* Stack base. */
  GCRef openupval;	/* List of open upvalues in the stack. */
  GCRef env;		/* Thread environment (table of globals). */
  void *cframe;		/* End of C stack frame chain. */
  MSize stacksize;	/* True stack size (incl. LJ_STACK_EXTRA). */
#ifdef STARVEJIT
  SJTailCall *sj_tc;	/* Active tail-call counters per stack frame. */
  uint32_t sj_tc_len;	/* Number of active tail-call entries. */
  uint32_t sj_tc_cap;	/* Capacity of sj_tc array. */
  int32_t sj_call_budget;	/* Remaining conservative call-frame budget. */
  uint32_t sj_call_limit;	/* Active call-frame cap (LUAI_MAXCALLS / +200 err). */
  TValue *sj_tc_top;	/* &stack[sj_tc[sj_tc_len-1].frame_slot], or NULL if empty. */
#endif
};

#ifdef STARVEJIT
static LJ_AINLINE void sj_tc_sync_top(lua_State *L)
{
  L->sj_tc_top = (L->sj_tc_len > 0)
    ? (tvref(L->stack) + L->sj_tc[L->sj_tc_len - 1].frame_slot)
    : NULL;
}
#endif

#define G(L)			(mref(L->glref, global_State))
#define registry(L)		(&G(L)->registrytv)

/* Macros to access the currently executing (Lua) function. */
#if LJ_GC64
#define curr_func(L)		(&gcval(L->base-2)->fn)
#elif LJ_FR2
#define curr_func(L)		(&gcref((L->base-2)->gcr)->fn)
#else
#define curr_func(L)		(&gcref((L->base-1)->fr.func)->fn)
#endif
#define curr_funcisL(L)		(isluafunc(curr_func(L)))
#define curr_proto(L)		(funcproto(curr_func(L)))
#define curr_topL(L)		(L->base + curr_proto(L)->framesize)
#define curr_top(L)		(curr_funcisL(L) ? curr_topL(L) : L->top)

#if defined(LUA_USE_ASSERT) || defined(LUA_USE_APICHECK)
LJ_FUNC_NORET void lj_assert_fail(global_State *g, const char *file, int line,
				  const char *func, const char *fmt, ...);
#endif

/* -- GC object definition and conversions -------------------------------- */

/* GC header for generic access to common fields of GC objects. */
typedef struct GChead {
  GCHeader;
  uint8_t unused1;
  uint8_t unused2;
  GCRef env;
  GCRef gclist;
  GCRef metatable;
} GChead;

/* The env field SHOULD be at the same offset for all GC objects. */
LJ_STATIC_ASSERT(offsetof(GChead, env) == offsetof(GCfuncL, env));
#if defined(STARVEJIT) && LJ_GC64
LJ_STATIC_ASSERT(sizeof(GCfuncL) == 48);
#endif
LJ_STATIC_ASSERT(offsetof(GChead, env) == offsetof(GCudata, env));

/* The metatable field MUST be at the same offset for all GC objects. */
LJ_STATIC_ASSERT(offsetof(GChead, metatable) == offsetof(GCtab, metatable));
LJ_STATIC_ASSERT(offsetof(GChead, metatable) == offsetof(GCudata, metatable));

/* The gclist field MUST be at the same offset for all GC objects. */
LJ_STATIC_ASSERT(offsetof(GChead, gclist) == offsetof(lua_State, gclist));
LJ_STATIC_ASSERT(offsetof(GChead, gclist) == offsetof(GCproto, gclist));
LJ_STATIC_ASSERT(offsetof(GChead, gclist) == offsetof(GCfuncL, gclist));
LJ_STATIC_ASSERT(offsetof(GChead, gclist) == offsetof(GCtab, gclist));

typedef union GCobj {
  GChead gch;
  GCstr str;
  GCupval uv;
  lua_State th;
  GCproto pt;
  GCfunc fn;
  GCcdata cd;
  GCtab tab;
  GCudata ud;
} GCobj;

/* Macros to convert a GCobj pointer into a specific value. */
#define gco2str(o)	check_exp((o)->gch.gct == ~LJ_TSTR, &(o)->str)
#define gco2uv(o)	check_exp((o)->gch.gct == ~LJ_TUPVAL, &(o)->uv)
#define gco2th(o)	check_exp((o)->gch.gct == ~LJ_TTHREAD, &(o)->th)
#define gco2pt(o)	check_exp((o)->gch.gct == ~LJ_TPROTO, &(o)->pt)
#define gco2func(o)	check_exp((o)->gch.gct == ~LJ_TFUNC, &(o)->fn)
#define gco2cd(o)	check_exp((o)->gch.gct == ~LJ_TCDATA, &(o)->cd)
#define gco2tab(o)	check_exp((o)->gch.gct == ~LJ_TTAB, &(o)->tab)
#define gco2ud(o)	check_exp((o)->gch.gct == ~LJ_TUDATA, &(o)->ud)

/* Macro to convert any collectable object into a GCobj pointer. */
#define obj2gco(v)	((GCobj *)(v))

/* -- TValue getters/setters ---------------------------------------------- */

/* Macros to test types. */
#if LJ_GC64
#define itype(o)	((uint32_t)((o)->it64 >> 47))
#define tvisnil(o)	((o)->it64 == -1)
#else
#define itype(o)	((o)->it)
#define tvisnil(o)	(itype(o) == LJ_TNIL)
#endif
#define tvisfalse(o)	(itype(o) == LJ_TFALSE)
#define tvistrue(o)	(itype(o) == LJ_TTRUE)
#define tvisbool(o)	(tvisfalse(o) || tvistrue(o))
#if LJ_64 && !LJ_GC64
#define tvislightud(o)	(((int32_t)itype(o) >> 15) == -2)
#else
#define tvislightud(o)	(itype(o) == LJ_TLIGHTUD)
#endif
#define tvisstr(o)	(itype(o) == LJ_TSTR)
#define tvisfunc(o)	(itype(o) == LJ_TFUNC)
#define tvisthread(o)	(itype(o) == LJ_TTHREAD)
#define tvisproto(o)	(itype(o) == LJ_TPROTO)
#define tviscdata(o)	(itype(o) == LJ_TCDATA)
#define tvistab(o)	(itype(o) == LJ_TTAB)
#define tvisudata(o)	(itype(o) == LJ_TUDATA)
#define tvisnumber(o)	(itype(o) <= LJ_TISNUM)
#define tvisint(o)	(LJ_DUALNUM && itype(o) == LJ_TISNUM)
#define tvisnum(o)	(itype(o) < LJ_TISNUM)

#define tvistruecond(o)	(itype(o) < LJ_TISTRUECOND)
#define tvispri(o)	(itype(o) >= LJ_TISPRI)
#define tvistabud(o)	(itype(o) <= LJ_TISTABUD)  /* && !tvisnum() */
#define tvisgcv(o)	((itype(o) - LJ_TISGCV) > (LJ_TNUMX - LJ_TISGCV))

/* Special macros to test numbers for NaN, +0, -0, +1 and raw equality. */
#define tvisnan(o)	((o)->n != (o)->n)
#if LJ_64
#define tviszero(o)	(((o)->u64 << 1) == 0)
#else
#define tviszero(o)	(((o)->u32.lo | ((o)->u32.hi << 1)) == 0)
#endif
#define tvispzero(o)	((o)->u64 == 0)
#define tvismzero(o)	((o)->u64 == U64x(80000000,00000000))
#define tvispone(o)	((o)->u64 == U64x(3ff00000,00000000))
#define rawnumequal(o1, o2)	((o1)->u64 == (o2)->u64)

/* Macros to convert type ids. */
#if LJ_64 && !LJ_GC64
#define itypemap(o) \
  (tvisnumber(o) ? ~LJ_TNUMX : tvislightud(o) ? ~LJ_TLIGHTUD : ~itype(o))
#else
#define itypemap(o)	(tvisnumber(o) ? ~LJ_TNUMX : ~itype(o))
#endif

/* Macros to get tagged values. */
#if LJ_GC64
#define gcval(o)	((GCobj *)(gcrefu((o)->gcr) & LJ_GCVMASK))
#else
#define gcval(o)	(gcref((o)->gcr))
#endif
#define boolV(o)	check_exp(tvisbool(o), (LJ_TFALSE - itype(o)))
#if LJ_64
#define lightudseg(u) \
  (((u) >> LJ_LIGHTUD_BITS_LO) & ((1 << LJ_LIGHTUD_BITS_SEG)-1))
#define lightudlo(u) \
  ((u) & (((uint64_t)1 << LJ_LIGHTUD_BITS_LO) - 1))
#define lightudup(p) \
  ((uint32_t)(((p) >> LJ_LIGHTUD_BITS_LO) << (LJ_LIGHTUD_BITS_LO-32)))
static LJ_AINLINE void *lightudV(global_State *g, cTValue *o)
{
  uint64_t u = o->u64;
  uint64_t seg = lightudseg(u);
  uint32_t *segmap = mref(g->gc.lightudseg, uint32_t);
  lj_assertG(tvislightud(o), "lightuserdata expected");
  if (seg == (1 << LJ_LIGHTUD_BITS_SEG)-1) return NULL;
  lj_assertG(seg <= g->gc.lightudnum, "bad lightuserdata segment %d", seg);
  return (void *)(((uint64_t)segmap[seg] << 32) | lightudlo(u));
}
#else
#define lightudV(g, o)	check_exp(tvislightud(o), gcrefp((o)->gcr, void))
#endif
#define gcV(o)		check_exp(tvisgcv(o), gcval(o))
#define strV(o)		check_exp(tvisstr(o), &gcval(o)->str)
#define funcV(o)	check_exp(tvisfunc(o), &gcval(o)->fn)
#define threadV(o)	check_exp(tvisthread(o), &gcval(o)->th)
#define protoV(o)	check_exp(tvisproto(o), &gcval(o)->pt)
#define cdataV(o)	check_exp(tviscdata(o), &gcval(o)->cd)
#define tabV(o)		check_exp(tvistab(o), &gcval(o)->tab)
#define udataV(o)	check_exp(tvisudata(o), &gcval(o)->ud)
#define numV(o)		check_exp(tvisnum(o), (o)->n)
#define intV(o)		check_exp(tvisint(o), (int32_t)(o)->i)

/* Macros to set tagged values. */
#if LJ_GC64
#define setitype(o, i)		((o)->it = ((i) << 15))
#define setnilV(o)		((o)->it64 = -1)
#define setpriV(o, x)		((o)->it64 = (int64_t)~((uint64_t)~(x)<<47))
#define setboolV(o, x)		((o)->it64 = (int64_t)~((uint64_t)((x)+1)<<47))
#else
#define setitype(o, i)		((o)->it = (i))
#define setnilV(o)		((o)->it = LJ_TNIL)
#define setboolV(o, x)		((o)->it = LJ_TFALSE-(uint32_t)(x))
#define setpriV(o, i)		(setitype((o), (i)))
#endif

static LJ_AINLINE void setrawlightudV(TValue *o, void *p)
{
#if LJ_GC64
  o->u64 = (uint64_t)p | (((uint64_t)LJ_TLIGHTUD) << 47);
#elif LJ_64
  o->u64 = (uint64_t)p | (((uint64_t)0xffff) << 48);
#else
  setgcrefp(o->gcr, p); setitype(o, LJ_TLIGHTUD);
#endif
}

#if LJ_FR2 || LJ_32
#define contptr(f)		((void *)(f))
#define setcont(o, f)		((o)->u64 = (uint64_t)(uintptr_t)contptr(f))
#else
#define contptr(f) \
  ((void *)(uintptr_t)(uint32_t)((intptr_t)(f) - (intptr_t)lj_vm_asm_begin))
#define setcont(o, f) \
  ((o)->u64 = (uint64_t)(void *)(f) - (uint64_t)lj_vm_asm_begin)
#endif

static LJ_AINLINE void checklivetv(lua_State *L, TValue *o, const char *msg)
{
  UNUSED(L); UNUSED(o); UNUSED(msg);
#if LUA_USE_ASSERT
  if (tvisgcv(o)) {
    lj_assertL(~itype(o) == gcval(o)->gch.gct,
	       "mismatch of TValue type %d vs GC type %d",
	       ~itype(o), gcval(o)->gch.gct);
    /* Copy of isdead check from lj_gc.h to avoid circular include. */
    lj_assertL(!(gcval(o)->gch.marked & (G(L)->gc.currentwhite ^ 3) & 3), msg);
  }
#endif
}

static LJ_AINLINE void setgcVraw(TValue *o, GCobj *v, uint32_t itype)
{
#if LJ_GC64
  setgcreft(o->gcr, v, itype);
#else
  setgcref(o->gcr, v); setitype(o, itype);
#endif
}

static LJ_AINLINE void setgcV(lua_State *L, TValue *o, GCobj *v, uint32_t it)
{
  setgcVraw(o, v, it);
  checklivetv(L, o, "store to dead GC object");
}

#define define_setV(name, type, tag) \
static LJ_AINLINE void name(lua_State *L, TValue *o, const type *v) \
{ \
  setgcV(L, o, obj2gco(v), tag); \
}
define_setV(setstrV, GCstr, LJ_TSTR)
define_setV(setthreadV, lua_State, LJ_TTHREAD)
define_setV(setprotoV, GCproto, LJ_TPROTO)
define_setV(setfuncV, GCfunc, LJ_TFUNC)
define_setV(setcdataV, GCcdata, LJ_TCDATA)
define_setV(settabV, GCtab, LJ_TTAB)
define_setV(setudataV, GCudata, LJ_TUDATA)

#define setnumV(o, x)		((o)->n = (x))
#define setnanV(o)		((o)->u64 = U64x(fff80000,00000000))
#define setpinfV(o)		((o)->u64 = U64x(7ff00000,00000000))
#define setminfV(o)		((o)->u64 = U64x(fff00000,00000000))

static LJ_AINLINE void setintV(TValue *o, int32_t i)
{
#if LJ_DUALNUM
  o->i = (uint32_t)i; setitype(o, LJ_TISNUM);
#else
  o->n = (lua_Number)i;
#endif
}

static LJ_AINLINE void setint64V(TValue *o, int64_t i)
{
  if (LJ_DUALNUM && LJ_LIKELY(i == (int64_t)(int32_t)i))
    setintV(o, (int32_t)i);
  else
    setnumV(o, (lua_Number)i);
}

#if LJ_64
#define setintptrV(o, i)	setint64V((o), (i))
#else
#define setintptrV(o, i)	setintV((o), (i))
#endif

/* Copy tagged values. */
static LJ_AINLINE void copyTV(lua_State *L, TValue *o1, const TValue *o2)
{
  *o1 = *o2;
  checklivetv(L, o1, "copy of dead GC object");
}

/* -- Number to integer conversion ---------------------------------------- */

/*
** The C standard leaves many aspects of FP to integer conversions as
** undefined behavior. Portability is a mess, hardware support varies,
** and modern C compilers are like a box of chocolates -- you never know
** what you're gonna get.
**
** However, we need 100% matching behavior between the interpreter (asm + C),
** optimizations (C) and the code generated by the JIT compiler (asm).
** Mixing Lua numbers with FFI numbers creates some extra requirements.
**
** These conversions have been moved to assembler code, even if they seem
** trivial, to foil unanticipated C compiler 'optimizations' with the
** surrounding code. Only the unchecked double to int32_t conversion
** is still in C, because it ought to be pretty safe -- we'll see.
**
** These macros also serve to document all places where FP to integer
** conversions happen.
*/

/* Unchecked double to int32_t conversion. */
#define lj_num2int(n)		((int32_t)(n))

/* Unchecked double to arch/os-dependent signed integer type conversion.
** This assumes the 32/64-bit signed conversions are NOT range-extended.
*/
#define lj_num2int_type(n, tp)	((tp)(n))

/* Convert a double to int32_t and check for exact conversion.
** Returns the zero-extended int32_t on success. -0 is OK, too.
** Returns 0x8000000080000000LL on failure (simplifies range checks).
*/
LJ_ASMF LJ_CONSTF int64_t lj_vm_num2int_check(double x);

/* Check for exact conversion only, without storing the result. */
#define lj_num2int_ok(x)	(lj_vm_num2int_check((x)) >= 0)

/* Check for exact conversion and conditionally store result.
** Note: conditions that fail for 0x80000000 may check only the lower
** 32 bits. This generates good code for both 32 and 64 bit archs.
*/
#define lj_num2int_cond(x, i64, i, cond) \
  (i64 = lj_vm_num2int_check((x)), cond ? (i = (int32_t)i64, 1) : 0)

/* This is the generic check for a full-range int32_t result. */
#define lj_num2int_check(x, i64, i) \
  lj_num2int_cond((x), i64, i, i64 >= 0)

/* Predictable conversion from double to int64_t or uint64_t.
** Truncates towards zero. Out-of-range values, NaN and +-Inf return
** an arch-dependent result, but do not cause C undefined behavior.
** The uint64_t conversion accepts the union of the unsigned + signed range.
*/
LJ_ASMF LJ_CONSTF int64_t lj_vm_num2i64(double x);
LJ_ASMF LJ_CONSTF uint64_t lj_vm_num2u64(double x);

#if LJ_TARGET_X86

LJ_ASMF LJ_CONSTF int64_t lj_vm_num2i64_sse3(double x);
LJ_ASMF LJ_CONSTF uint64_t lj_vm_num2u64_sse3(double x);
LJ_ASMF int64_t (*lj_vm_num2i64_ptr)(double x);
LJ_ASMF uint64_t (*lj_vm_num2u64_ptr)(double x);
static LJ_AINLINE int64_t lj_num2i64(double x)
{
  return (*lj_vm_num2i64_ptr)(x);
}
static LJ_AINLINE uint64_t lj_num2u64(double x)
{
  return (*lj_vm_num2u64_ptr)(x);
}

#else

#define lj_num2i64(x)		(lj_vm_num2i64((x)))
#define lj_num2u64(x)		(lj_vm_num2u64((x)))

#endif

/* Lua BitOp conversion semantics use the 2^52 + 2^51 trick. */
LJ_ASMF LJ_CONSTF int32_t lj_vm_tobit(double x);

#define lj_num2bit(x)	lj_vm_tobit((x))

static LJ_AINLINE int32_t numberVint(cTValue *o)
{
  if (LJ_LIKELY(tvisint(o)))
    return intV(o);
  else
    return lj_num2int(numV(o));
}

static LJ_AINLINE lua_Number numberVnum(cTValue *o)
{
  if (LJ_UNLIKELY(tvisint(o)))
    return (lua_Number)intV(o);
  else
    return numV(o);
}

/* -- Miscellaneous object handling --------------------------------------- */

/* Names and maps for internal and external object tags. */
LJ_DATA const char *const lj_obj_typename[1+LUA_TCDATA+1];
LJ_DATA const char *const lj_obj_itypename[~LJ_TNUMX+1];

#define lj_typename(o)	(lj_obj_itypename[itypemap(o)])

/* Compare two objects without calling metamethods. */
LJ_FUNC int LJ_FASTCALL lj_obj_equal(cTValue *o1, cTValue *o2);
LJ_FUNC const void * LJ_FASTCALL lj_obj_ptr(global_State *g, cTValue *o);

#if defined(STARVEJIT) && LJ_GC64
static LJ_AINLINE void sj_tab_check_mt2_write(global_State *g, GCtab *t)
{
  if (LJ_UNLIKELY(t->sj_fb_voted & SJ_TAB_IS_MT2)) {
    t->sj_fb_voted &= (uint8_t)~SJ_TAB_IS_MT2;
    g->sj_mt2_index_epoch = 1;
  }
}
static LJ_AINLINE void sj_tab_clear_nometa_index(GCtab *t)
{
  t->sj_fb_voted &= (uint8_t)~SJ_TAB_NOMETA_INDEX;
}
static LJ_AINLINE void sj_str_mark_oop_inst(global_State *g, GCstr *s)
{
  if (LJ_UNLIKELY(!(s->hashalg & SJ_STR_IN_OOP_INST))) {
    if (LJ_UNLIKELY(s->hashalg & SJ_STR_OOP_GUARDED))
      g->sj_oop_key_gen++;
    s->hashalg |= (uint8_t)SJ_STR_IN_OOP_INST;
  }
}
static LJ_AINLINE void sj_tab_on_str_insert(global_State *g, GCtab *t, GCstr *s)
{
  if (LJ_UNLIKELY(!(s->hashalg & SJ_STR_IN_OOP_INST))) {
    GCtab *tmt = tabref(t->metatable);
    if (tmt && (tmt->sj_fb_voted & (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT)) ==
               (SJ_TAB_EVER_MT | SJ_TAB_OOP_MT)) {
      if (LJ_UNLIKELY(s->hashalg & SJ_STR_OOP_GUARDED))
        g->sj_oop_key_gen++;
      s->hashalg |= (uint8_t)SJ_STR_IN_OOP_INST;
    } else {
      t->sj_fb_slot |= (uint16_t)SJ_TAB_UNMARKED_OOP;
    }
  }
}
#else
#define sj_tab_check_mt2_write(g, t)	do { UNUSED(g); UNUSED(t); } while (0)
#define sj_tab_clear_nometa_index(t)	do { UNUSED(t); } while (0)
#define sj_str_mark_oop_inst(g, s)	do { UNUSED(g); UNUSED(s); } while (0)
#define sj_tab_on_str_insert(g, t, s)	do { UNUSED(g); UNUSED(t); UNUSED(s); } while (0)
#endif

#if LJ_ABI_PAUTH
#if LJ_TARGET_ARM64
#include <ptrauth.h>
#define lj_ptr_sign(ptr, ctx) \
  ptrauth_sign_unauthenticated((ptr), ptrauth_key_function_pointer, (ctx))
#define lj_ptr_strip(ptr) ptrauth_strip((ptr), ptrauth_key_function_pointer)
#else
#error "No support for pointer authentication for this architecture"
#endif
#else
#define lj_ptr_sign(ptr, ctx) (ptr)
#define lj_ptr_strip(ptr) (ptr)
/* R31A-P5b: Pure-generic matcher for the 18 core Lua 5.1 stdlib global keys. */
static LJ_AINLINE int sj_is_std_gkey_str(const GCstr *s)
{
  MSize len = s->len;
  const char *p;
  if (len < 4u || len > 12u) return 0;
  p = strdata(s);
  switch (len) {
  case 4u:
    return (memcmp(p, "next", 4) == 0 || memcmp(p, "type", 4) == 0 ||
            memcmp(p, "math", 4) == 0);
  case 5u:
    return (memcmp(p, "pairs", 5) == 0 || memcmp(p, "pcall", 5) == 0 ||
            memcmp(p, "table", 5) == 0);
  case 6u:
    return (memcmp(p, "ipairs", 6) == 0 || memcmp(p, "assert", 6) == 0 ||
            memcmp(p, "select", 6) == 0 || memcmp(p, "rawget", 6) == 0 ||
            memcmp(p, "rawset", 6) == 0 || memcmp(p, "unpack", 6) == 0 ||
            memcmp(p, "xpcall", 6) == 0 || memcmp(p, "string", 6) == 0);
  case 8u:
    return (memcmp(p, "tostring", 8) == 0 || memcmp(p, "tonumber", 8) == 0);
  case 12u:
    return (memcmp(p, "setmetatable", 12) == 0 || memcmp(p, "getmetatable", 12) == 0);
  default:
    return 0;
  }
}

#endif

#endif
