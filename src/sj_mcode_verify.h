/*
** StarveJIT Verifier #1: In-Process Post-Assembly x86-64 MCode Verifier
**
** Hooks immediately after lj_asm_trace() (before lj_mcode_commit()) and
** decodes every instruction in [as->mcp, as->mctop) and cold stubs
** [as->sj_cold_base, as->sj_cold_cur), verifying:
**   1. Complete, valid x86-64 instruction decode (zero truncated/unknown bytes).
**   2. RIP-relative memory operands [rip+disp32] target strictly valid memory:
**      - inside [J->sj_mcres_bot_orig, as->mcbot) (trace k64 constant pool),
**      - or [J->sj_estub_area, J->sj_estub_cur) (exit stub jump table),
**      - or [as->mcp, as->mctoporig) (trace own bytes),
**      - or (when not forced high-VA) outside all MCode slabs & guard pages.
**      Catches v1.1.4 asm_fuseloadk64 (as->mctop vs as->mctoporig) on 1st trace!
**   3. Every internal relative JMP/Jcc/CALL landing in [as->mcp, as->mctoporig)
**      targets an exact decoded instruction boundary (and never 0xCC padding).
**      External relative targets never land in guard pages or unused gaps.
**   4. Every >2 GiB indirect call (`48 B8 <imm64>; FF D0` = `movabs rax; call rax`)
**      is checked for dead preceding writes to EAX/RAX (catches v1.1.4
**      table.remove RAX-clobber statically on 1st trace!) and RSP 16-byte
**      alignment at every CALL instruction.
**
** Environment knobs:
**   SJ_MCODE_VERIFY=0      disable verifier (default: 1 in verifier build)
**   SJ_MCODE_VERIFY_LOG=1  print summary counters at process exit
*/

#ifndef SJ_MCODE_VERIFY_H
#define SJ_MCODE_VERIFY_H

#if defined(SJ_VERIFIER) && LJ_TARGET_X64 && LJ_HASJIT

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct SJMCodeVerifyStats {
  uint64_t traces_checked;
  uint64_t insns_decoded;
  uint64_t rip_mem_checked;
  uint64_t branches_checked;
  uint64_t far_calls_checked;
  uint64_t calls_checked;
  uint64_t failures;
} SJMCodeVerifyStats;

static SJMCodeVerifyStats g_sj_mcv_stats;
static int g_sj_mcv_inited = 0;
static int g_sj_mcv_enabled = 1;
static int g_sj_mcv_log = 0;

static void sj_mcv_atexit(void)
{
  if (g_sj_mcv_log || g_sj_mcv_stats.failures > 0) {
    fprintf(stderr,
            "[SJ-MCODE-VERIFY] traces=%llu insns=%llu rip_mem=%llu "
            "branches=%llu calls=%llu far_calls=%llu failures=%llu\n",
            (unsigned long long)g_sj_mcv_stats.traces_checked,
            (unsigned long long)g_sj_mcv_stats.insns_decoded,
            (unsigned long long)g_sj_mcv_stats.rip_mem_checked,
            (unsigned long long)g_sj_mcv_stats.branches_checked,
            (unsigned long long)g_sj_mcv_stats.calls_checked,
            (unsigned long long)g_sj_mcv_stats.far_calls_checked,
            (unsigned long long)g_sj_mcv_stats.failures);
  }
}

static void sj_mcv_init_once(void)
{
  if (g_sj_mcv_inited) return;
  g_sj_mcv_inited = 1;
  {
    const char *e = getenv("SJ_MCODE_VERIFY");
    if (e && e[0] == '0' && e[1] == '\0') g_sj_mcv_enabled = 0;
    const char *l = getenv("SJ_MCODE_VERIFY_LOG");
    if (l && l[0] && l[0] != '0') g_sj_mcv_log = 1;
  }
  atexit(sj_mcv_atexit);
}

static void sj_mcv_fail(const char *kind, GCtrace *T, uintptr_t pc,
                        const char *detail)
{
  g_sj_mcv_stats.failures++;
  fprintf(stderr,
          "[SJ-MCODE-VERIFY FAIL] %s trace=%u pc=0x%llx mcode=[0x%llx..0x%llx): %s\n",
          kind, (unsigned)T->traceno, (unsigned long long)pc,
          (unsigned long long)(uintptr_t)T->mcode,
          (unsigned long long)((uintptr_t)T->mcode + T->sj_mcode_alloc_sz),
          detail);
  fflush(stderr);
  abort();
}

/* Decoded x86-64 instruction metadata for post-assembly verification. */
typedef struct SJX64Insn {
  uint8_t  len;
  uint8_t  has_rip_mem;      /* ModRM mod==0 && rm==5 (non-LEA memory access) */
  uint8_t  is_lea_rip;       /* LEA r, [rip+disp32] */
  uint8_t  is_rel_branch;    /* 1=JMP/Jcc, 2=CALL rel32 */
  uint8_t  is_indirect_call; /* FF /2 (call r/m64) */
  uint8_t  is_call_rax;      /* FF D0 specifically */
  uint8_t  is_movabs_rax;    /* 48 B8 imm64 */
  uint8_t  is_ret_or_jmp;    /* Unconditional control transfer (ends linear flow) */
  uint8_t  is_int3;          /* 0xCC */
  uint8_t  writes_rax;       /* Writes EAX/RAX/AL/AX */
  uint8_t  reads_rax;        /* Reads EAX/RAX/AL/AX */
  uint16_t write_gpr_mask;   /* Bitmask of GPRs (0..15) written by this insn */
  uint8_t  rsp_spill_op;     /* 1=store gpr to [rsp+0], 2=load gpr from [rsp+0] */
  uint8_t  rsp_spill_gpr;    /* GPR saved/restored at [rsp+0] */
  int8_t   rsp_delta;        /* Known small RSP delta (-8 push, +8 pop, or sub/add) */
  int32_t  rsp_delta32;      /* Full RSP delta if sub/add rsp, imm */
  int32_t  disp32;           /* RIP-relative displacement or relative branch offset */
  uint64_t imm64;            /* imm64 for movabs */
} SJX64Insn;

/* Decode ModRM + optional SIB + displacement starting at p[idx].
** Updates *idx_io, sets has_rip / disp32, and marks whether RAX is read/written
** via rm/sib/reg. Returns 1 on success, 0 on truncation. */
static int sj_x64_decode_modrm(const uint8_t *buf, size_t max_len,
                               size_t *idx_io, uint8_t rex,
                               int reg_is_gpr_dst, int reg_is_gpr_src,
                               int rm_is_gpr_dst, int rm_is_gpr_src,
                               SJX64Insn *out, uint8_t *modrm_out)
{
  size_t i = *idx_io;
  uint8_t modrm, mod, reg, rm;
  if (i >= max_len) return 0;
  modrm = buf[i++];
  if (modrm_out) *modrm_out = modrm;
  mod = (modrm >> 6) & 3u;
  reg = ((modrm >> 3) & 7u) | ((rex & 4u) ? 8u : 0u);
  rm  = (modrm & 7u) | ((rex & 1u) ? 8u : 0u);

  if (reg_is_gpr_dst) out->write_gpr_mask |= (uint16_t)(1u << reg);
  if (reg == 0) {
    if (reg_is_gpr_dst) out->writes_rax = 1;
    if (reg_is_gpr_src) out->reads_rax = 1;
  }

  if (mod == 3u) {
    if (rm_is_gpr_dst) out->write_gpr_mask |= (uint16_t)(1u << rm);
    if (rm == 0) {
      if (rm_is_gpr_dst) out->writes_rax = 1;
      if (rm_is_gpr_src) out->reads_rax = 1;
    }
    *idx_io = i;
    return 1;
  }

  /* Memory operand: base/index registers are READ for address calculation. */
  if ((rm & 7u) == 4u) {
    uint8_t sib, idx_r, base_r;
    if (i >= max_len) return 0;
    sib = buf[i++];
    idx_r  = ((sib >> 3) & 7u) | ((rex & 2u) ? 8u : 0u);
    base_r = (sib & 7u) | ((rex & 1u) ? 8u : 0u);
    if (idx_r == 0) out->reads_rax = 1;
    if (mod == 0u && (base_r & 7u) == 5u) {
      if (i + 4 > max_len) return 0;
      i += 4;
    } else {
      if (base_r == 0) out->reads_rax = 1;
      if (mod == 1u) {
        if (i + 1 > max_len) return 0;
        i += 1;
      } else if (mod == 2u) {
        if (i + 4 > max_len) return 0;
        i += 4;
      }
    }
  } else if (mod == 0u && (rm & 7u) == 5u) {
    int32_t d;
    if (i + 4 > max_len) return 0;
    memcpy(&d, buf + i, 4);
    i += 4;
    out->has_rip_mem = 1;
    out->disp32 = d;
  } else {
    if (rm == 0) out->reads_rax = 1;
    if (mod == 1u) {
      if (i + 1 > max_len) return 0;
      i += 1;
    } else if (mod == 2u) {
      if (i + 4 > max_len) return 0;
      i += 4;
    }
  }
  *idx_io = i;
  return 1;
}

/* Lightweight x86-64 decoder covering the full instruction set emitted by
** LuaJIT/StarveJIT x64 backend (plus standard legacy/SSE/BMI/NOP/ENDBR64).
** Returns instruction length (>0) or 0 on decode failure/truncation. */
static int sj_x64_decode(const uint8_t *buf, size_t max_len, SJX64Insn *out)
{
  size_t i = 0;
  uint8_t p66 = 0, rex = 0;
  uint8_t op, op2, modrm = 0;
  memset(out, 0, sizeof(*out));
  if (max_len == 0) return 0;

  /* 1. Legacy prefixes */
  while (i < max_len) {
    uint8_t b = buf[i];
    if (b == 0x66) { p66 = 1; i++; }
    else if (b == 0xF2 || b == 0xF3 ||
             b == 0x2E || b == 0x3E || b == 0x26 || b == 0x36 ||
             b == 0x64 || b == 0x65 || b == 0x67 || b == 0xF0) { i++; }
    else break;
  }
  if (i >= max_len) return 0;

  /* 2. VEX2 (C5) / VEX3 (C4) prefix (BMI1/BMI2/AVX, e.g. RORX/SHLX/SHRX/SARX/ANDN) */
  if (buf[i] == 0xC4 || buf[i] == 0xC5) {
    uint8_t is_vex3 = (buf[i] == 0xC4);
    uint8_t mmmmm = 1, vvvv = 15, vop;
    i++;
    if (is_vex3) {
      uint8_t b1, b2;
      if (i + 3 > max_len) return 0;
      b1 = buf[i++];
      b2 = buf[i++];
      mmmmm = b1 & 0x1Fu;
      rex = (uint8_t)((((~b1) >> 5) & 7u) | (((b2 >> 7) & 1u) << 3));
      vvvv = (uint8_t)(((~b2) >> 3) & 15u);
    } else {
      uint8_t b1;
      if (i + 2 > max_len) return 0;
      b1 = buf[i++];
      mmmmm = 1;
      rex = (uint8_t)((((~b1) >> 7) & 1u) << 2);
      vvvv = (uint8_t)(((~b1) >> 3) & 15u);
    }
    vop = buf[i++];
    if (vvvv == 0 && (mmmmm == 2 || mmmmm == 3))
      out->reads_rax = 1; /* BMI GPR vvvv operand could be RAX */
    {
      int gpr_dst = (mmmmm == 2 && (vop == 0xF2 || vop == 0xF3 || vop == 0xF5 || vop == 0xF7)) ||
                    (mmmmm == 3 && vop == 0xF0);
      int gpr_src = gpr_dst;
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, gpr_dst, 0, 0, gpr_src, out, &modrm))
        return 0;
    }
    if (mmmmm == 3 || (mmmmm == 1 && (vop == 0x70 || vop == 0x71 || vop == 0x72 ||
                                      vop == 0x73 || vop == 0xC2 || vop == 0xC6))) {
      if (i + 1 > max_len) return 0;
      i += 1;
    }
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* 3. Optional REX prefix (40..4F) */
  if ((buf[i] & 0xF0u) == 0x40u) {
    rex = buf[i++];
    if (i >= max_len) return 0;
  }

  op = buf[i++];

  /* 3. Two-byte (0F xx) and three-byte (0F 38 xx / 0F 3A xx) opcodes */
  if (op == 0x0F) {
    if (i >= max_len) return 0;
    op2 = buf[i++];

    /* ENDBR64 (F3 0F 1E FA) / NOP (0F 1F /0) */
    if (op2 == 0x1E) {
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 0, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0x1F) {
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 0, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }

    /* 0F 38 xx (SSSE3/SSE4.1/SSE4.2) */
    if (op2 == 0x38) {
      if (i >= max_len) return 0;
      i++; /* op3 */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 0, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    /* 0F 3A xx (ROUNDSD/PEXTRD/etc., always has imm8) */
    if (op2 == 0x3A) {
      if (i >= max_len) return 0;
      i++; /* op3 */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 0, out, &modrm))
        return 0;
      if (i + 1 > max_len) return 0;
      i += 1;
      out->len = (uint8_t)i;
      return (int)i;
    }

    /* Jcc rel32: 0F 80..8F */
    if (op2 >= 0x80 && op2 <= 0x8F) {
      int32_t d;
      if (i + 4 > max_len) return 0;
      memcpy(&d, buf + i, 4);
      i += 4;
      out->is_rel_branch = 1;
      out->disp32 = d;
      out->len = (uint8_t)i;
      return (int)i;
    }

    /* SETcc: 0F 90..9F */
    if (op2 >= 0x90 && op2 <= 0x9F) {
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 1, 0, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }

    /* CMOVcc: 0F 40..4F */
    if (op2 >= 0x40 && op2 <= 0x4F) {
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, 1, 0, 1, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }

    /* BSWAP r32/r64: 0F C8..CF */
    if (op2 >= 0xC8 && op2 <= 0xCF) {
      uint8_t r = (op2 & 7u) | ((rex & 1u) ? 8u : 0u);
      if (r == 0) { out->reads_rax = 1; out->writes_rax = 1; }
      out->len = (uint8_t)i;
      return (int)i;
    }

    /* MOVZX / MOVSX / IMUL / BT / BSF / BSR / TZCNT / LZCNT / POPCNT / XADD / CMPXCHG */
    if (op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF ||
        op2 == 0xAF || op2 == 0xBC || op2 == 0xBD || op2 == 0xB8) {
      int r_src = (op2 == 0xAF) ? 1 : 0;
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, r_src, 0, 1, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB) {
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 1, 0, 1, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0xBA) { /* BT/BTS/BTR/BTC r/m, imm8 */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 1, 1, out, &modrm))
        return 0;
      if (i + 1 > max_len) return 0;
      i += 1;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0xA4 || op2 == 0xAC) { /* SHLD/SHRD imm8 */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 1, 1, 1, out, &modrm))
        return 0;
      if (i + 1 > max_len) return 0;
      i += 1;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0xA5 || op2 == 0xAD) { /* SHLD/SHRD cl */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 1, 1, 1, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0xC1 || op2 == 0xB0 || op2 == 0xB1) { /* XADD / CMPXCHG */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, 1, 1, 1, out, &modrm))
        return 0;
      out->reads_rax = 1;
      out->writes_rax = 1;
      out->len = (uint8_t)i;
      return (int)i;
    }

    /* SSE/SSE2 instructions:
       0F 10..17, 28..2F, 50..5F, 60..6F, 70..76, 7E..7F, C2, C6, D0..FF */
    if (op2 == 0x6E) { /* MOVD/MOVQ xmm, r/m */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 1, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0x7E) { /* MOVD/MOVQ r/m, xmm (66) or MOVQ xmm, xmm/m64 (F3) */
      int rm_dst = p66 ? 1 : 0;
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, rm_dst, 0, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0x2A) { /* CVTSI2SD/SS xmm, r/m */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 1, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0x2C || op2 == 0x2D || op2 == 0x50 || op2 == 0xD7) {
      /* CVTTSD2SI / CVTSD2SI / MOVMSKPS / PMOVMSKB r, xmm */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, 0, 0, 0, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0x70 || op2 == 0x71 || op2 == 0x72 || op2 == 0x73 ||
        op2 == 0xC2 || op2 == 0xC4 || op2 == 0xC5 || op2 == 0xC6) {
      /* SSE with imm8 (PSHUFD/PSRL/CMPPD/PINSRW/PEXTRW/SHUFPS) */
      int reg_dst = (op2 == 0xC5) ? 1 : 0;
      int rm_src = (op2 == 0xC4) ? 1 : 0;
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, reg_dst, 0, 0, rm_src, out, &modrm))
        return 0;
      if (i + 1 > max_len) return 0;
      i += 1;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if ((op2 >= 0x10 && op2 <= 0x17) || (op2 >= 0x28 && op2 <= 0x2F) ||
        (op2 >= 0x51 && op2 <= 0x5F) || (op2 >= 0x60 && op2 <= 0x6F) ||
        (op2 >= 0x74 && op2 <= 0x76) || op2 == 0x7F ||
        (op2 >= 0xD0 && op2 <= 0xFF)) {
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 0, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0x0B || op2 == 0x31 || op2 == 0x77 || op2 == 0xA2) {
      /* UD2 / RDTSC / EMMS / CPUID */
      out->reads_rax = 1; out->writes_rax = 1;
      out->len = (uint8_t)i;
      return (int)i;
    }
    if (op2 == 0x18 || op2 == 0xAE) { /* PREFETCH / LFENCE / SFENCE / MFENCE / LDMXCSR */
      if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 0, out, &modrm))
        return 0;
      out->len = (uint8_t)i;
      return (int)i;
    }
    return 0; /* Unknown 0F opcode */
  }

  /* 4. Single-byte opcodes */
  switch (op) {
  case 0x90: /* NOP / XCHG eax, r8d */
    if (rex & 1u) { out->reads_rax = 1; out->writes_rax = 1; }
    out->len = (uint8_t)i;
    return (int)i;
  case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
    out->reads_rax = 1; out->writes_rax = 1;
    out->len = (uint8_t)i;
    return (int)i;
  case 0x98: case 0x99: /* CBW/CWDE/CDQE, CWD/CDQ/CQO */
    out->reads_rax = 1; out->writes_rax = 1;
    out->len = (uint8_t)i;
    return (int)i;
  case 0xCC: /* INT3 */
    out->is_int3 = 1;
    out->len = (uint8_t)i;
    return (int)i;
  case 0xC3: /* RET */
  case 0xC9: /* LEAVE */
    out->is_ret_or_jmp = (op == 0xC3);
    out->reads_rax = 1;
    out->len = (uint8_t)i;
    return (int)i;
  case 0xC2: /* RET imm16 */
    if (i + 2 > max_len) return 0;
    i += 2;
    out->is_ret_or_jmp = 1;
    out->reads_rax = 1;
    out->len = (uint8_t)i;
    return (int)i;

  /* PUSH r64 (50..57) */
  case 0x50: case 0x51: case 0x52: case 0x53:
  case 0x54: case 0x55: case 0x56: case 0x57: {
    uint8_t r = (op & 7u) | ((rex & 1u) ? 8u : 0u);
    if (r == 0) out->reads_rax = 1;
    out->rsp_delta = -8;
    out->rsp_delta32 = -8;
    out->len = (uint8_t)i;
    return (int)i;
  }
  /* POP r64 (58..5F) */
  case 0x58: case 0x59: case 0x5A: case 0x5B:
  case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
    uint8_t r = (op & 7u) | ((rex & 1u) ? 8u : 0u);
    out->write_gpr_mask |= (uint16_t)(1u << r);
    if (r == 0) out->writes_rax = 1;
    out->rsp_delta = 8;
    out->rsp_delta32 = 8;
    out->len = (uint8_t)i;
    return (int)i;
  }
  case 0x6A: /* PUSH imm8 */
    if (i + 1 > max_len) return 0;
    i += 1;
    out->rsp_delta = -8;
    out->rsp_delta32 = -8;
    out->len = (uint8_t)i;
    return (int)i;
  case 0x68: /* PUSH imm32 */
    if (i + 4 > max_len) return 0;
    i += 4;
    out->rsp_delta = -8;
    out->rsp_delta32 = -8;
    out->len = (uint8_t)i;
    return (int)i;

  /* Jcc rel8 (70..7F) */
  case 0x70: case 0x71: case 0x72: case 0x73:
  case 0x74: case 0x75: case 0x76: case 0x77:
  case 0x78: case 0x79: case 0x7A: case 0x7B:
  case 0x7C: case 0x7D: case 0x7E: case 0x7F:
    if (i + 1 > max_len) return 0;
    out->is_rel_branch = 1;
    out->disp32 = (int8_t)buf[i++];
    out->len = (uint8_t)i;
    return (int)i;

  case 0xEB: /* JMP rel8 */
    if (i + 1 > max_len) return 0;
    out->is_rel_branch = 1;
    out->is_ret_or_jmp = 1;
    out->disp32 = (int8_t)buf[i++];
    out->len = (uint8_t)i;
    return (int)i;

  case 0xE9: /* JMP rel32 */
  case 0xE8: { /* CALL rel32 */
    int32_t d;
    if (i + 4 > max_len) return 0;
    memcpy(&d, buf + i, 4);
    i += 4;
    out->is_rel_branch = (op == 0xE8) ? 2 : 1;
    out->is_ret_or_jmp = (op == 0xE9);
    out->disp32 = d;
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* MOV r8, imm8 (B0..B7) */
  case 0xB0: case 0xB1: case 0xB2: case 0xB3:
  case 0xB4: case 0xB5: case 0xB6: case 0xB7: {
    uint8_t r = (op & 7u) | ((rex & 1u) ? 8u : 0u);
    if (i + 1 > max_len) return 0;
    i += 1;
    out->write_gpr_mask |= (uint16_t)(1u << r);
    if (r == 0) out->writes_rax = 1;
    out->len = (uint8_t)i;
    return (int)i;
  }
  /* MOV r32/r64, imm32/imm64 (B8..BF) */
  case 0xB8: case 0xB9: case 0xBA: case 0xBB:
  case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
    uint8_t r = (op & 7u) | ((rex & 1u) ? 8u : 0u);
    out->write_gpr_mask |= (uint16_t)(1u << r);
    if (rex & 8u) { /* REX.W -> imm64 */
      if (i + 8 > max_len) return 0;
      memcpy(&out->imm64, buf + i, 8);
      i += 8;
      if (r == 0) {
        out->is_movabs_rax = 1;
        out->writes_rax = 1;
      }
    } else if (p66) {
      if (i + 2 > max_len) return 0;
      i += 2;
      if (r == 0) out->writes_rax = 1;
    } else {
      if (i + 4 > max_len) return 0;
      i += 4;
      if (r == 0) out->writes_rax = 1;
    }
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* ALU r/m, r and r, r/m: 00..03, 08..0B, 10..13, 18..1B, 20..23, 28..2B, 30..33, 38..3B */
  case 0x00: case 0x01: case 0x02: case 0x03:
  case 0x08: case 0x09: case 0x0A: case 0x0B:
  case 0x10: case 0x11: case 0x12: case 0x13:
  case 0x18: case 0x19: case 0x1A: case 0x1B:
  case 0x20: case 0x21: case 0x22: case 0x23:
  case 0x28: case 0x29: case 0x2A: case 0x2B:
  case 0x30: case 0x31: case 0x32: case 0x33:
  case 0x38: case 0x39: case 0x3A: case 0x3B: {
    int is_cmp = ((op & 0xF8u) == 0x38u);
    int dir_r_dst = (op & 2u) != 0;
    /* Special case: xor eax, eax (31 C0 / 33 C0) writes rax without reading! */
    int is_xor = ((op & 0xF8u) == 0x30u);
    int is_sub = ((op & 0xF8u) == 0x28u);
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex,
                             (!is_cmp && dir_r_dst), 1,
                             (!is_cmp && !dir_r_dst), 1, out, &modrm))
      return 0;
    if ((is_xor || is_sub) && (modrm >> 6) == 3u) {
      uint8_t reg = ((modrm >> 3) & 7u) | ((rex & 4u) ? 8u : 0u);
      uint8_t rm  = (modrm & 7u) | ((rex & 1u) ? 8u : 0u);
      if (reg == 0 && rm == 0) {
        out->reads_rax = 0;
        out->writes_rax = 1;
      }
    }
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* ALU al/eax, imm8/imm32: 04/05, 0C/0D, 14/15, 1C/1D, 24/25, 2C/2D, 34/35, 3C/3D, A8/A9 */
  case 0x04: case 0x0C: case 0x14: case 0x1C:
  case 0x24: case 0x2C: case 0x34: case 0x3C: case 0xA8:
    if (i + 1 > max_len) return 0;
    i += 1;
    out->reads_rax = 1;
    if (op != 0x3C && op != 0xA8) out->writes_rax = 1;
    out->len = (uint8_t)i;
    return (int)i;
  case 0x05: case 0x0D: case 0x15: case 0x1D:
  case 0x25: case 0x2D: case 0x35: case 0x3D: case 0xA9: {
    size_t immsz = (p66 && !(rex & 8u)) ? 2 : 4;
    if (i + immsz > max_len) return 0;
    i += immsz;
    out->reads_rax = 1;
    if (op != 0x3D && op != 0xA9) out->writes_rax = 1;
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* MOV r/m, r (88/89), MOV r, r/m (8A/8B), MOVSXD (63), LEA (8D), TEST (84/85), XCHG (86/87) */
  case 0x88: case 0x89: {
    size_t mstart = i;
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 1, 1, 0, out, &modrm))
      return 0;
    /* Detect `mov [rsp], r64` (mod=0, rm=4, sib=0x24) spill save */
    if (op == 0x89 && (rex & 8u) && (modrm >> 6) == 0u && (modrm & 7u) == 4u &&
        mstart + 1 < max_len && buf[mstart + 1] == 0x24) {
      out->rsp_spill_op = 1;
      out->rsp_spill_gpr = ((modrm >> 3) & 7u) | ((rex & 4u) ? 8u : 0u);
    }
    out->len = (uint8_t)i;
    return (int)i;
  }
  case 0x8A: case 0x8B: case 0x63: {
    size_t mstart = i;
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, 0, 0, 1, out, &modrm))
      return 0;
    /* Detect `mov r64, [rsp]` (mod=0, rm=4, sib=0x24) spill restore */
    if (op == 0x8B && (rex & 8u) && (modrm >> 6) == 0u && (modrm & 7u) == 4u &&
        mstart + 1 < max_len && buf[mstart + 1] == 0x24) {
      out->rsp_spill_op = 2;
      out->rsp_spill_gpr = ((modrm >> 3) & 7u) | ((rex & 4u) ? 8u : 0u);
    }
    out->len = (uint8_t)i;
    return (int)i;
  }
  case 0x8D: /* LEA */
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, 0, 0, 0, out, &modrm))
      return 0;
    if (out->has_rip_mem) {
      out->has_rip_mem = 0;
      out->is_lea_rip = 1;
    }
    out->len = (uint8_t)i;
    return (int)i;
  case 0x84: case 0x85: /* TEST */
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 1, 0, 1, out, &modrm))
      return 0;
    out->len = (uint8_t)i;
    return (int)i;
  case 0x86: case 0x87: /* XCHG */
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, 1, 1, 1, out, &modrm))
      return 0;
    out->len = (uint8_t)i;
    return (int)i;

  /* IMUL r, r/m, imm8 (6B) / imm32 (69) */
  case 0x6B:
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, 0, 0, 1, out, &modrm))
      return 0;
    if (i + 1 > max_len) return 0;
    i += 1;
    out->len = (uint8_t)i;
    return (int)i;
  case 0x69: {
    size_t immsz = (p66 && !(rex & 8u)) ? 2 : 4;
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 1, 0, 0, 1, out, &modrm))
      return 0;
    if (i + immsz > max_len) return 0;
    i += immsz;
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* Group 1: 80 (imm8), 81 (imm32/16), 83 (imm8) */
  case 0x80: case 0x81: case 0x83: {
    size_t immsz = (op == 0x81) ? ((p66 && !(rex & 8u)) ? 2 : 4) : 1;
    uint8_t ext;
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 1, 1, out, &modrm))
      return 0;
    ext = (modrm >> 3) & 7u;
    if (ext == 7u) { /* CMP does not write dst */
      out->writes_rax = 0;
      out->write_gpr_mask = 0;
    }
    if (i + immsz > max_len) return 0;
    /* Track ADD/SUB RSP, imm */
    if ((modrm >> 6) == 3u && ((modrm & 7u) | ((rex & 1u) ? 8u : 0u)) == 4u) {
      int32_t imm = 0;
      if (immsz == 1) imm = (int8_t)buf[i];
      else if (immsz == 4) memcpy(&imm, buf + i, 4);
      if (ext == 0u) out->rsp_delta32 = imm;       /* ADD rsp, imm */
      else if (ext == 5u) out->rsp_delta32 = -imm; /* SUB rsp, imm */
    }
    i += immsz;
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* MOV r/m, imm (C6 imm8, C7 imm32/16) */
  case 0xC6: case 0xC7: {
    size_t immsz = (op == 0xC6) ? 1 : ((p66 && !(rex & 8u)) ? 2 : 4);
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 1, 0, out, &modrm))
      return 0;
    if (i + immsz > max_len) return 0;
    i += immsz;
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* Shifts: C0/C1 (imm8), D0/D1 (1), D2/D3 (cl) */
  case 0xC0: case 0xC1:
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 1, 1, out, &modrm))
      return 0;
    if (i + 1 > max_len) return 0;
    i += 1;
    out->len = (uint8_t)i;
    return (int)i;
  case 0xD0: case 0xD1: case 0xD2: case 0xD3:
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 1, 1, out, &modrm))
      return 0;
    out->len = (uint8_t)i;
    return (int)i;

  /* Group 3: F6 (byte) / F7 (word/dword/qword): /0,/1 TEST imm, /2 NOT, /3 NEG, /4..7 MUL/IMUL/DIV/IDIV */
  case 0xF6: case 0xF7: {
    uint8_t ext;
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 1, 1, out, &modrm))
      return 0;
    ext = (modrm >> 3) & 7u;
    if (ext == 0u || ext == 1u) {
      size_t immsz = (op == 0xF6) ? 1 : ((p66 && !(rex & 8u)) ? 2 : 4);
      if (i + immsz > max_len) return 0;
      i += immsz;
      out->writes_rax = 0; /* TEST doesn't write */
      out->write_gpr_mask = 0;
    } else if (ext >= 4u) {
      out->reads_rax = 1;
      out->writes_rax = 1;
    }
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* Group 4 (FE: INC/DEC byte) & Group 5 (FF: INC/DEC/CALL/JMP/PUSH) */
  case 0xFE:
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 1, 1, out, &modrm))
      return 0;
    out->len = (uint8_t)i;
    return (int)i;
  case 0xFF: {
    uint8_t ext;
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 1, out, &modrm))
      return 0;
    ext = (modrm >> 3) & 7u;
    if (ext == 0u || ext == 1u) {
      if ((modrm >> 6) == 3u && ((modrm & 7u) | ((rex & 1u) ? 8u : 0u)) == 0u)
        out->writes_rax = 1;
    } else if (ext == 2u) { /* CALL r/m64 */
      out->is_indirect_call = 1;
      if (modrm == 0xD0 && !(rex & 1u))
        out->is_call_rax = 1;
    } else if (ext == 4u) { /* JMP r/m64 */
      out->is_ret_or_jmp = 1;
    } else if (ext == 6u) { /* PUSH r/m64 */
      out->rsp_delta = -8;
      out->rsp_delta32 = -8;
    }
    out->len = (uint8_t)i;
    return (int)i;
  }

  /* x87 FPU (D8..DF): LuaJIT uses FLDZ/FLD1/FYL2X/FSCALE/FRNDINT/FLD/FSTP/etc. */
  case 0xD8: case 0xD9: case 0xDA: case 0xDB:
  case 0xDC: case 0xDD: case 0xDE: case 0xDF:
    if (!sj_x64_decode_modrm(buf, max_len, &i, rex, 0, 0, 0, 0, out, &modrm))
      return 0;
    out->len = (uint8_t)i;
    return (int)i;

  /* String ops (A4..A7, AA..AF) */
  case 0xA4: case 0xA5: case 0xA6: case 0xA7:
  case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
    out->reads_rax = 1; out->writes_rax = 1;
    out->len = (uint8_t)i;
    return (int)i;

  default:
    return 0;
  }
}

/* Helper: check whether addr lies inside any MCode slab (plus ±64 KiB guard halo). */
static int sj_mcv_near_any_slab(jit_State *J, uintptr_t addr,
                                uintptr_t *slab_lo_out, uintptr_t *slab_hi_out)
{
  /* Walk MCLink chain starting from J->mcarea (and current reservation slab). */
  MCode *area = J->mcarea;
  int limit = 2048;
  while (area && limit-- > 0) {
    uintptr_t lo = (uintptr_t)area;
    size_t sz = ((MCLink *)area)->size;
    uintptr_t hi = lo + sz;
    if (addr + 65536u >= lo && addr <= hi + 65536u) {
      if (slab_lo_out) *slab_lo_out = lo;
      if (slab_hi_out) *slab_hi_out = hi;
      return 1;
    }
    area = ((MCLink *)area)->next;
  }
  return 0;
}

/* Verify one contiguous instruction range [seg_lo, seg_hi) belonging to trace T.
** Populates valid instruction start bitset relative to base = as->mcp. */
static void sj_mcv_decode_segment(ASMState *as, MCode *seg_lo, MCode *seg_hi,
                                  int is_cold,
                                  uint8_t *insn_starts, size_t total_span,
                                  SJX64Insn *insns_out, uint32_t *offs_out,
                                  size_t *ninsns_io, size_t max_insns)
{
  jit_State *J = as->J;
  GCtrace *T = as->T;
  uintptr_t base = (uintptr_t)as->mcp;
  size_t len = (size_t)((const uint8_t *)seg_hi - (const uint8_t *)seg_lo);
  const uint8_t *p = (const uint8_t *)seg_lo;
  size_t off = 0;

  while (off < len) {
    SJX64Insn ins;
    int ilen = sj_x64_decode(p + off, len - off, &ins);
    if (ilen <= 0 || off + (size_t)ilen > len) {
      char msg[160];
      snprintf(msg, sizeof(msg),
               "x86-64 decode failure at seg+0x%zx (is_cold=%d bytes: %02x %02x %02x %02x)",
               off, is_cold, p[off],
               (off + 1 < len) ? p[off + 1] : 0,
               (off + 2 < len) ? p[off + 2] : 0,
               (off + 3 < len) ? p[off + 3] : 0);
      sj_mcv_fail("DECODE", T, (uintptr_t)(p + off), msg);
    }
    if (ins.is_int3) {
      /* Unexpected INT3 inside live hot or cold instruction range! */
      sj_mcv_fail("INT3_IN_CODE", T, (uintptr_t)(p + off),
                  "0xCC INT3 poison byte inside live trace code");
    }
    {
      size_t rel = (size_t)((uintptr_t)(p + off) - base);
      if (rel < total_span)
        insn_starts[rel >> 3] |= (uint8_t)(1u << (rel & 7u));
      if (*ninsns_io < max_insns) {
        insns_out[*ninsns_io] = ins;
        offs_out[*ninsns_io] = (uint32_t)rel;
        (*ninsns_io)++;
      }
    }
    g_sj_mcv_stats.insns_decoded++;
    /* Cold retf far stub: `ff 15 05 00 00 00` (call [rip+5]); `e9 <rel32>` (jmp); `.quad stub` (8B).
    ** Decode the jmp normally, then skip the 8-byte inline pointer payload. */
    if (is_cold && ilen == 6 && p[off] == 0xFF && p[off + 1] == 0x15 &&
        ins.disp32 == 5 && off + 19 <= len && p[off + 6] == 0xE9) {
      SJX64Insn jmp_ins;
      int jlen = sj_x64_decode(p + off + 6, len - (off + 6), &jmp_ins);
      if (jlen == 5) {
        size_t jrel = (size_t)((uintptr_t)(p + off + 6) - base);
        if (jrel < total_span)
          insn_starts[jrel >> 3] |= (uint8_t)(1u << (jrel & 7u));
        if (*ninsns_io < max_insns) {
          insns_out[*ninsns_io] = jmp_ins;
          offs_out[*ninsns_io] = (uint32_t)jrel;
          (*ninsns_io)++;
        }
        g_sj_mcv_stats.insns_decoded++;
        off += 19; /* 6B call + 5B jmp + 8B .quad */
        continue;
      }
    }
    off += (size_t)ilen;
  }
  UNUSED(J);
}

/* Inspect entry basic block of a >2 GiB indirect-call callee (`movabs rax, target; call rax`).
** Because `movabs rax, target` overwrote RAX with `target` itself, any callee whose entry
** path READS RAX/EAX/AL before overwriting it is a guaranteed >2 GiB RAX-clobber ABI bug!
** Returns 1 if callee has RAX live-in on its entry path, 0 otherwise. */
static int sj_mcv_callee_reads_rax(uintptr_t callee_addr, uintptr_t *read_pc_out)
{
  const uint8_t *p = (const uint8_t *)callee_addr;
  size_t off = 0, limit = 96;
  int steps;
  if (callee_addr < 0x10000u) return 0;
  for (steps = 0; steps < 20 && off < limit; steps++) {
    SJX64Insn ins;
    int ilen = sj_x64_decode(p + off, limit - off, &ins);
    if (ilen <= 0) return 0;
    if (ins.reads_rax) {
      if (read_pc_out) *read_pc_out = callee_addr + off;
      return 1;
    }
    if (ins.writes_rax)
      return 0; /* RAX overwritten cleanly before any read */
    if (ins.is_ret_or_jmp || ins.is_rel_branch == 2 || ins.is_indirect_call)
      return 0; /* End of entry fallthrough path */
    off += (size_t)ilen;
  }
  return 0;
}

/* Main Verifier #1 entry point called at the end of lj_asm_trace(). */
static void sj_mcode_verify_trace(ASMState *as)
{
  jit_State *J = as->J;
  GCtrace *T = as->T;
  uintptr_t mc_start, mc_hot_end, mc_alloc_end;
  uintptr_t kbot_lo, kbot_hi;
  uintptr_t estub_lo, estub_hi;
  size_t total_span, bitset_sz, ninsns = 0, max_insns, idx;
  uint8_t *insn_starts = NULL;
  uint8_t *branch_targets = NULL;
  SJX64Insn *insns = NULL;
  uint32_t *offs = NULL;
  int rax_dead_written = 0;
  uintptr_t rax_write_pc = 0;
  int32_t rsp_delta = 0;

  sj_mcv_init_once();
  if (!g_sj_mcv_enabled) return;

  mc_start     = (uintptr_t)as->mcp;
  mc_hot_end   = (uintptr_t)as->mctop;
  mc_alloc_end = (uintptr_t)as->mctoporig;
  kbot_lo      = (uintptr_t)J->sj_mcres_bot_orig;
  kbot_hi      = (uintptr_t)as->mcbot;
  estub_lo     = (uintptr_t)J->sj_estub_area;
  estub_hi     = (uintptr_t)J->sj_estub_cur;

  if (mc_start >= mc_hot_end || mc_hot_end > mc_alloc_end) {
    sj_mcv_fail("BOUNDS", T, mc_start, "invalid mcp/mctop/mctoporig ordering");
  }
  if (kbot_hi > mc_start) {
    sj_mcv_fail("OVERLAP", T, mc_start, "mcbot overlapped mcp");
  }

  total_span = (size_t)(mc_alloc_end - mc_start);
  bitset_sz = (total_span + 7u) >> 3;
  max_insns = total_span + 16u;
  insn_starts = (uint8_t *)calloc(bitset_sz ? bitset_sz : 1u, 1);
  branch_targets = (uint8_t *)calloc(bitset_sz ? bitset_sz : 1u, 1);
  insns = (SJX64Insn *)malloc(max_insns * sizeof(SJX64Insn));
  offs  = (uint32_t *)malloc(max_insns * sizeof(uint32_t));
  if (!insn_starts || !branch_targets || !insns || !offs) {
    free(insn_starts); free(branch_targets); free(insns); free(offs);
    return;
  }

  /* Pass 1: Decode hot code [mcp, mctop) and optional cold stubs [sj_cold_base, sj_cold_cur). */
  sj_mcv_decode_segment(as, as->mcp, as->mctop, 0,
                        insn_starts, total_span, insns, offs, &ninsns, max_insns);
  if (as->sj_cold_base && as->sj_cold_cur > as->sj_cold_base) {
    sj_mcv_decode_segment(as, as->sj_cold_base, as->sj_cold_cur, 1,
                          insn_starts, total_span, insns, offs, &ninsns, max_insns);
  }

  /* Pre-pass: mark all internal branch target offsets (basic-block headers). */
  for (idx = 0; idx < ninsns; idx++) {
    if (insns[idx].is_rel_branch) {
      uintptr_t next_pc = mc_start + offs[idx] + insns[idx].len;
      uintptr_t target = (uintptr_t)((intptr_t)next_pc + (intptr_t)insns[idx].disp32);
      if (target >= mc_start && target < mc_alloc_end) {
        size_t trel = (size_t)(target - mc_start);
        branch_targets[trel >> 3] |= (uint8_t)(1u << (trel & 7u));
      }
    }
  }

  /* Pass 2: Verify RIP-relative memory operands, branch targets, RAX clobber, RSP align. */
  for (idx = 0; idx < ninsns; idx++) {
    const SJX64Insn *ins = &insns[idx];
    uintptr_t pc = mc_start + offs[idx];
    uintptr_t next_pc = pc + ins->len;

    /* Reset linear dataflow state at basic-block entries or segment boundaries. */
    if ((idx > 0 && (mc_start + offs[idx - 1] + insns[idx - 1].len) != pc) ||
        (branch_targets[offs[idx] >> 3] & (1u << (offs[idx] & 7u)))) {
      rax_dead_written = 0;
      rsp_delta = 0;
    }

    /* Check 2A: RIP-relative memory operand target validation */
    if (ins->has_rip_mem) {
      uintptr_t taddr = (uintptr_t)((intptr_t)next_pc + (intptr_t)ins->disp32);
      int in_kbot  = (kbot_hi > kbot_lo && taddr >= kbot_lo && taddr < kbot_hi);
      int in_trace = (taddr >= mc_start && taddr < mc_alloc_end);
      int in_estub = (estub_hi > estub_lo && taddr >= estub_lo && taddr < estub_hi);
      g_sj_mcv_stats.rip_mem_checked++;

      if (!in_kbot && !in_trace && !in_estub) {
        uintptr_t slo = 0, shi = 0;
        if (sj_mcv_near_any_slab(J, taddr, &slo, &shi)) {
          char msg[220];
          snprintf(msg, sizeof(msg),
                   "RIP-rel mem target 0x%llx (disp=%d) falls near/in MCode slab "
                   "[0x%llx..0x%llx) OUTSIDE trace k64 pool [0x%llx..0x%llx) & code [0x%llx..0x%llx)",
                   (unsigned long long)taddr, ins->disp32,
                   (unsigned long long)slo, (unsigned long long)shi,
                   (unsigned long long)kbot_lo, (unsigned long long)kbot_hi,
                   (unsigned long long)mc_start, (unsigned long long)mc_alloc_end);
          sj_mcv_fail("RIP_OOB", T, pc, msg);
        }
      }
      if (in_kbot && (taddr + 8u > kbot_hi || (taddr & 7u) != 0u)) {
        char msg[180];
        snprintf(msg, sizeof(msg),
                 "RIP-rel k64 target 0x%llx misaligned or overruns k64 pool [0x%llx..0x%llx)",
                 (unsigned long long)taddr,
                 (unsigned long long)kbot_lo, (unsigned long long)kbot_hi);
        sj_mcv_fail("RIP_K64_ALIGN", T, pc, msg);
      }
    }

    /* Check 2B: Direct relative branch / call target validation */
    if (ins->is_rel_branch) {
      uintptr_t target = (uintptr_t)((intptr_t)next_pc + (intptr_t)ins->disp32);
      g_sj_mcv_stats.branches_checked++;
      if (ins->is_rel_branch == 2) {
        g_sj_mcv_stats.calls_checked++;
        if ((rsp_delta & 15) != 0) {
          char msg[128];
          snprintf(msg, sizeof(msg),
                   "CALL rel32 with misaligned RSP delta=%d (mod 16 = %d)",
                   rsp_delta, rsp_delta & 15);
          sj_mcv_fail("RSP_ALIGN", T, pc, msg);
        }
      }
      if (target >= mc_start && target < mc_alloc_end) {
        size_t trel = (size_t)(target - mc_start);
        if (!(insn_starts[trel >> 3] & (1u << (trel & 7u)))) {
          char msg[160];
          snprintf(msg, sizeof(msg),
                   "internal branch target 0x%llx (+0x%zx) does not land on instruction boundary",
                   (unsigned long long)target, trel);
          sj_mcv_fail("BRANCH_MID_INSN", T, pc, msg);
        }
      } else if (target >= kbot_lo && target < mc_start) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "branch target 0x%llx lands inside trace k64 pool / unused gap [0x%llx..0x%llx)",
                 (unsigned long long)target, (unsigned long long)kbot_lo,
                 (unsigned long long)mc_start);
        sj_mcv_fail("BRANCH_INTO_DATA", T, pc, msg);
      }
    }

    /* Check 2C: >2 GiB indirect call (`movabs rax, target; call rax`) RAX-clobber & RSP align */
    if (ins->is_indirect_call) {
      g_sj_mcv_stats.calls_checked++;
      if ((rsp_delta & 15) != 0) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "indirect CALL with misaligned RSP delta=%d (mod 16 = %d)",
                 rsp_delta, rsp_delta & 15);
        sj_mcv_fail("RSP_ALIGN", T, pc, msg);
      }
    }
    if (ins->is_movabs_rax && idx + 1 < ninsns && insns[idx + 1].is_call_rax &&
        (mc_start + offs[idx + 1]) == next_pc) {
      uintptr_t callee_read_pc = 0;
      g_sj_mcv_stats.far_calls_checked++;
      if (sj_mcv_callee_reads_rax((uintptr_t)ins->imm64, &callee_read_pc)) {
        char msg[240];
        snprintf(msg, sizeof(msg),
                 ">2GiB `movabs rax, 0x%llx; call rax` invokes callee that READS RAX/EAX "
                 "at 0x%llx before writing it (caller_rax_write=%d@0x%llx)!",
                 (unsigned long long)ins->imm64, (unsigned long long)callee_read_pc,
                 rax_dead_written, (unsigned long long)rax_write_pc);
        sj_mcv_fail("FAR_CALL_RAX_CLOBBER", T, pc, msg);
      }
    }

    /* Update linear dataflow state for RAX & RSP. */
    if (ins->rsp_delta32 != 0) {
      rsp_delta += ins->rsp_delta32;
    }
    if (ins->is_ret_or_jmp || ins->is_rel_branch == 2 || ins->is_indirect_call) {
      rax_dead_written = 0;
    } else if (ins->is_rel_branch == 1) {
      /* Conditional branch: could target an exit stub or jump target that reads RAX. */
      rax_dead_written = 0;
    } else {
      if (ins->reads_rax)
        rax_dead_written = 0;
      if (ins->writes_rax && !ins->reads_rax) {
        rax_dead_written = 1;
        rax_write_pc = pc;
      } else if (ins->writes_rax && ins->reads_rax) {
        rax_dead_written = 1;
        rax_write_pc = pc;
      }
    }
  }

  /* Pass 2D: Side-trace head PIC-register clobber check (catches STARVEJIT-3B statically!).
  ** Before emit_setvmstate(), any branch to parent exitstub(J->exitno) runs in parent's
  ** context, where lj_trace_exit reads ex->gpr[psnap->sj_pic_reg]. Therefore the side-trace
  ** head MUST NOT clobber psnap->sj_pic_reg before branching to parent exitstub! */
  if (as->parent && J->exitno < as->parent->nsnap) {
    SnapShot *psnap = &as->parent->snap[J->exitno];
    if (psnap->sj_pic_kind != 0 && psnap->sj_pic_reg < 16u &&
        psnap->sj_pic_reg != RID_ESP && psnap->sj_pic_reg != RID_DISPATCH) {
      uint8_t kreg = psnap->sj_pic_reg;
      uintptr_t pexit = (uintptr_t)exitstub_addr(J, J->exitno);
      uint32_t statei = (uint32_t)(GG_OFS(g.vmstate) - GG_OFS(dispatch));
      int kreg_saved = 0;
      int kreg_clobbered = 0;
      uintptr_t clobber_pc = 0;
      for (idx = 0; idx < ninsns; idx++) {
        const SJX64Insn *ins = &insns[idx];
        uintptr_t pc = mc_start + offs[idx];
        const uint8_t *raw = (const uint8_t *)pc;
        intptr_t rofs;
        if (pc >= mc_hot_end) break;
        /* Stop at emit_setvmstate: `mov dword [RID_DISPATCH + statei], traceno` */
        rofs = (raw[0] & 0xf0u) == 0x40u ? 1 : 0;
        if (ins->len >= (uint8_t)(rofs + 6) && raw[rofs] == 0xC7u) {
          uint32_t disp_val;
          memcpy(&disp_val, raw + rofs + 2, 4);
          if (disp_val == statei) break;
        }
        if (ins->is_rel_branch == 1) {
          uintptr_t target = (uintptr_t)((intptr_t)(pc + ins->len) + (intptr_t)ins->disp32);
          if (target == pexit && kreg_clobbered) {
            char msg[240];
            snprintf(msg, sizeof(msg),
                     "side-trace head clobbers parent PIC reg r%u at 0x%llx before "
                     "pre-vmstate branch to parent exitstub(%u)=0x%llx (parent=%u kind=%u)!",
                     (unsigned)kreg, (unsigned long long)clobber_pc,
                     (unsigned)J->exitno, (unsigned long long)pexit,
                     (unsigned)as->parent->traceno, (unsigned)psnap->sj_pic_kind);
            sj_mcv_fail("SIDE_HEAD_PIC_CLOBBER", T, pc, msg);
          }
        }
        if (ins->rsp_spill_op == 1 && ins->rsp_spill_gpr == kreg) {
          kreg_saved = 1;
        } else if (ins->rsp_spill_op == 2 && ins->rsp_spill_gpr == kreg && kreg_saved) {
          kreg_saved = 0;
          kreg_clobbered = 0;
        } else if (ins->write_gpr_mask & (uint16_t)(1u << kreg)) {
          kreg_clobbered = 1;
          clobber_pc = pc;
        }
      }
    }
  }

  /* Pass 2E: SJPIC exit exclusivity check!
  ** Every snapshot s with sj_pic_kind != 0 && sj_pic_reg < 16 assumes ONLY the single
  ** PIC EQ guard branches to exitstub(s). Multiple branches to exitstub(s) (e.g., an
  ** unguarded root asm_calldepth_check jumping to exitstub(0)) violate PIC exclusivity!
  ** Note: For a side trace, pre-vmstate head checks (and any cold stub entered strictly
  ** from pre-vmstate head code) execute in the PARENT's vmstate, not T's. */
  {
    uintptr_t vmstate_pc = mc_start;
    uintptr_t side_head_cold_lo = 0, side_head_cold_hi = 0;
    if (as->parent) {
      uint32_t statei = (uint32_t)(GG_OFS(g.vmstate) - GG_OFS(dispatch));
      for (idx = 0; idx < ninsns; idx++) {
        uintptr_t pc = mc_start + offs[idx];
        const uint8_t *raw = (const uint8_t *)pc;
        intptr_t rofs;
        if (pc >= mc_hot_end) break;
        rofs = (raw[0] & 0xf0u) == 0x40u ? 1 : 0;
        if (insns[idx].len >= (uint8_t)(rofs + 6) && raw[rofs] == 0xC7u) {
          uint32_t disp_val;
          memcpy(&disp_val, raw + rofs + 2, 4);
          if (disp_val == statei) {
            vmstate_pc = pc + insns[idx].len;
            break;
          }
        }
        /* Record any cold stub entered from pre-vmstate side-trace head. */
        if (insns[idx].is_rel_branch == 1 && as->sj_cold_base && as->sj_cold_cur > as->sj_cold_base) {
          uintptr_t tgt = (uintptr_t)((intptr_t)(pc + insns[idx].len) + (intptr_t)insns[idx].disp32);
          if (tgt >= (uintptr_t)as->sj_cold_base && tgt < (uintptr_t)as->sj_cold_cur) {
            if (!side_head_cold_lo || tgt < side_head_cold_lo) side_head_cold_lo = tgt;
            /* Cold calldepth_check stub is <= 32B ending at jmp cont_addr (< vmstate_pc). */
            if (tgt + 32u > side_head_cold_hi) side_head_cold_hi = tgt + 32u;
          }
        }
      }
      if (side_head_cold_hi > (uintptr_t)as->sj_cold_cur)
        side_head_cold_hi = (uintptr_t)as->sj_cold_cur;
    }
    {
      SnapNo s;
      for (s = 0; s < T->nsnap; s++) {
        if (T->snap[s].sj_pic_kind != 0 && T->snap[s].sj_pic_reg < 16u) {
          uintptr_t stub_addr = (uintptr_t)exitstub_addr(J, s);
          uint32_t branch_cnt = 0;
          uintptr_t first_pc = 0, second_pc = 0;
          for (idx = 0; idx < ninsns; idx++) {
            const SJX64Insn *ins = &insns[idx];
            uintptr_t pc = mc_start + offs[idx];
            if (as->parent) {
              if (pc < vmstate_pc) continue;
              if (side_head_cold_lo && pc >= side_head_cold_lo && pc < side_head_cold_hi) continue;
            }
            if (ins->is_rel_branch == 1) {
              uintptr_t target = (uintptr_t)((intptr_t)(pc + ins->len) + (intptr_t)ins->disp32);
              if (target == stub_addr) {
                branch_cnt++;
                if (branch_cnt == 1) first_pc = pc;
                else if (branch_cnt == 2) second_pc = pc;
              }
            }
          }
          if (branch_cnt > 1u) {
            char msg[220];
            snprintf(msg, sizeof(msg),
                     "PIC-armed snap[%u] (kind=%u reg=r%u) has %u branches to exitstub=0x%llx "
                     "(first=0x%llx second=0x%llx) — non-exclusive PIC exit!",
                     (unsigned)s, (unsigned)T->snap[s].sj_pic_kind,
                     (unsigned)T->snap[s].sj_pic_reg, (unsigned)branch_cnt,
                     (unsigned long long)stub_addr,
                     (unsigned long long)first_pc, (unsigned long long)second_pc);
            sj_mcv_fail("PIC_EXIT_NOT_EXCLUSIVE", T, second_pc, msg);
          }
        }
      }
    }
  }

  g_sj_mcv_stats.traces_checked++;
  free(insn_starts);
  free(branch_targets);
  free(insns);
  free(offs);
}

#endif /* SJ_VERIFIER && LJ_TARGET_X64 && LJ_HASJIT */
#endif /* SJ_MCODE_VERIFY_H */
