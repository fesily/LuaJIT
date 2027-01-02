/*
** Typed, straight-line intermediate representation for BBV.
** See Copyright Notice in luajit.h
*/

#ifndef _LJ_BBV_IR_H
#define _LJ_BBV_IR_H

/* Slots name Lua frame locations. One IR node per operation, including a
** test's implicit jump. The builder folds known conditions, specializes
** operand types and attaches any checks for unknown values to the user.
** Only compilation and opt-in diagnostics need these nodes. */
#define BBV_IRDEF(_) \
  _(STOP) _(MOV) _(K) _(NIL) _(NOT) _(NEG) _(LEN) \
  _(ADD) _(SUB) _(MUL) _(DIV) _(MOD) _(MODPOW2) _(BIT) \
  _(UGET) _(USET) _(TGET) _(TSET) \
  _(CALL) _(CALLT) _(ITERC) _(VARG) _(RET) \
  _(JMP) _(TEST) _(ORDER) _(NUMEQ) _(RAWEQ) \
  _(FOR) _(ITERN) _(ITER) _(LOOP)

typedef enum {
#define BBV_IRENUM(name) BIR_##name,
  BBV_IRDEF(BBV_IRENUM)
#undef BBV_IRENUM
  BIR__MAX
} BBVIROp;

enum { BIR_VN, BIR_NV, BIR_VV };
enum {
  BIR_GLOBAL = 1, BIR_FIELD = 2, BIR_LITERAL = 4, BIR_RAW = 8,
  BIR_BARRIER = 16, BIR_CDATA = 32, BIR_COPY = 64, BIR_REUSE = 128
};

struct BBVIRIns {
  uint16_t d;			/* Second slot, literal or constant index. */
  uint8_t op, bc;		/* Specialized operation and source opcode. */
  uint8_t a, b;			/* Destination and/or source slots. */
  uint8_t t, x, y;		/* Result and operand types. */
  uint8_t flags;
  uint8_t ncheck;
  uint8_t check[3][2];		/* Slot and required type before this op. */
  uint8_t firstdef;		/* Overwrites the slot before any typed read. */
};

#endif
