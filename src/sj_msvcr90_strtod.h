/*
** Pure-C, zero-dependency implementation of Microsoft VS2008 MSVCR90.dll
** (9.0.30729.6161, x64) C-locale strtod() for StarveJIT STARVEJIT-62 parity.
**
** Reproduces the exact MSVCR90.dll pipeline:
**   _strtod_l -> _fltin2 -> __strgtold12_l (__mtold12 + __multtenpow12 /
**   __ld12mul) -> _ld12tod (__RoundMan).
**
** Preserves every VS2008 CRT quirk needed for 100% bit-exact parity:
**   1. 25-digit mantissa buffer with MSVCR90's exact 24th-digit rounding quirk
**      (manlen > 24 checks manbuf[23] >= 5, increments manbuf[23], truncates
**      to 24 digits).
**   2. Base-8 80-bit power-of-10 scaling table (10^+/-1..7, 8..56, 64..448,
**      512..3584, 4096) with MSVCR90's exact pre-scaling truncation of the
**      low 16 mantissa bits (mult12 == 0, when net decimal exponent != 0).
**   3. Partial-product 80x80->96-bit multiplication (a + b >= 4) with
**      round-to-nearest-even back to 80-bit _LDBL12.
**   4. _ld12tod 80->53-bit rounding (__RoundMan: round up strictly when
**      round_bit && sticky != 0, rounding exact halfway ties toward zero --
**      the root cause of STARVEJIT-62 on 1.3663645140947707e16).
**   5. _ld12tod subnormal shift-then-round-53-then-shift-12 behavior.
**   6. MSVCR90 exponent clamping (> 5200 -> 5201), 'e'/'E'/'d'/'D' exponent
**      markers, endptr backtracking, and +0.0 sign on underflow-to-zero.
*/

#ifndef SJ_MSVCR90_STRTOD_H
#define SJ_MSVCR90_STRTOD_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
  /* w[0..4]: 80-bit unsigned significand (little-endian 16-bit limbs,
  **          bit 79 = 0x8000 in w[4] is explicit integer bit).
  ** w[5]:    bit 15 = sign, bits 0..14 = biased exponent (bias 0x3fff). */
  uint16_t w[6];
} sj_ldbl12_t;

/* Exact 80-bit binary approximations of 10^(+e) and 10^(-e) for the
** base-8 decomposition: {1..7}, {8..56}, {64..448}, {512..3584}, {4096}.
** Matches MSVCR90.dll's _pow10pos/_pow10neg after its runtime unrounding
** adjustment (when w[0] >= 0x8000, subtract 1 from *(uint32_t *)&w[1]). */
static const sj_ldbl12_t sj_msvcr90_pow10_pos[29] = {
  {{ 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0xa000u, 0x4002u }}, /* 10^+1 */
  {{ 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0xc800u, 0x4005u }}, /* 10^+2 */
  {{ 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0xfa00u, 0x4008u }}, /* 10^+3 */
  {{ 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0x9c40u, 0x400cu }}, /* 10^+4 */
  {{ 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0xc350u, 0x400fu }}, /* 10^+5 */
  {{ 0x0000u, 0x0000u, 0x0000u, 0x0000u, 0xf424u, 0x4012u }}, /* 10^+6 */
  {{ 0x0000u, 0x0000u, 0x0000u, 0x8000u, 0x9896u, 0x4016u }}, /* 10^+7 */
  {{ 0x0000u, 0x0000u, 0x0000u, 0x2000u, 0xbebcu, 0x4019u }}, /* 10^+8 */
  {{ 0x0000u, 0x0000u, 0x0400u, 0xc9bfu, 0x8e1bu, 0x4034u }}, /* 10^+16 */
  {{ 0x0000u, 0xa100u, 0xccedu, 0x1bceu, 0xd3c2u, 0x404eu }}, /* 10^+24 */
  {{ 0xf020u, 0xb59du, 0x2b70u, 0xada8u, 0x9dc5u, 0x4069u }}, /* 10^+32 */
  {{ 0x5dd0u, 0x25fdu, 0x1ae5u, 0x4f8eu, 0xeb19u, 0x4083u }}, /* 10^+40 */
  {{ 0x9671u, 0x95d6u, 0x0e43u, 0x8d05u, 0xaf29u, 0x409eu }}, /* 10^+48 */
  {{ 0xbff9u, 0x449fu, 0x81edu, 0x8f12u, 0x8281u, 0x40b9u }}, /* 10^+56 */
  {{ 0x3cbfu, 0xa6d5u, 0xffcfu, 0x1f49u, 0xc278u, 0x40d3u }}, /* 10^+64 */
  {{ 0xc66fu, 0x8cdfu, 0x80e9u, 0x47c9u, 0x93bau, 0x41a8u }}, /* 10^+128 */
  {{ 0x85bcu, 0x556au, 0x3927u, 0xf78du, 0xe070u, 0x427cu }}, /* 10^+192 */
  {{ 0xddbcu, 0xde8du, 0x9df9u, 0xebfbu, 0xaa7eu, 0x4351u }}, /* 10^+256 */
  {{ 0xe6a1u, 0xe375u, 0xf2ccu, 0x2f29u, 0x8184u, 0x4426u }}, /* 10^+320 */
  {{ 0x1028u, 0xaa17u, 0xaef8u, 0xe310u, 0xc4c5u, 0x44fau }}, /* 10^+384 */
  {{ 0xa7ebu, 0xf3d3u, 0xebf7u, 0x4ae1u, 0x957au, 0x45cfu }}, /* 10^+448 */
  {{ 0xcc65u, 0x91c6u, 0xa60eu, 0xa0aeu, 0xe319u, 0x46a3u }}, /* 10^+512 */
  {{ 0x650du, 0x0c17u, 0x8175u, 0x7586u, 0xc976u, 0x4d48u }}, /* 10^+1024 */
  {{ 0x4258u, 0xa7e4u, 0x3993u, 0x353bu, 0xb2b8u, 0x53edu }}, /* 10^+1536 */
  {{ 0xa74du, 0x5de4u, 0xc53du, 0x3b5du, 0x9e8bu, 0x5a92u }}, /* 10^+2048 */
  {{ 0x5dffu, 0xf0a6u, 0x20a1u, 0x54c0u, 0x8ca5u, 0x6137u }}, /* 10^+2560 */
  {{ 0xfdd1u, 0x5a8au, 0xd88bu, 0x5d25u, 0xf989u, 0x67dbu }}, /* 10^+3072 */
  {{ 0x95aau, 0xf3f7u, 0xbf27u, 0xc8a2u, 0xdd5du, 0x6e80u }}, /* 10^+3584 */
  {{ 0xc94cu, 0x979au, 0x8a20u, 0x5202u, 0xc460u, 0x7525u }}  /* 10^+4096 */
};

static const sj_ldbl12_t sj_msvcr90_pow10_neg[29] = {
  {{ 0xcccdu, 0xccccu, 0xccccu, 0xccccu, 0xccccu, 0x3ffbu }}, /* 10^-1 */
  {{ 0x3d71u, 0xd70au, 0x70a3u, 0x0a3du, 0xa3d7u, 0x3ff8u }}, /* 10^-2 */
  {{ 0x645au, 0xdf3bu, 0x8d4fu, 0x6e97u, 0x8312u, 0x3ff5u }}, /* 10^-3 */
  {{ 0xd3c3u, 0x652bu, 0xe219u, 0x1758u, 0xd1b7u, 0x3ff1u }}, /* 10^-4 */
  {{ 0x0fd0u, 0x8423u, 0x1b47u, 0xac47u, 0xa7c5u, 0x3feeu }}, /* 10^-5 */
  {{ 0xa640u, 0x69b5u, 0xaf6cu, 0xbd05u, 0x8637u, 0x3febu }}, /* 10^-6 */
  {{ 0x3d33u, 0x42bcu, 0xe57au, 0x94d5u, 0xd6bfu, 0x3fe7u }}, /* 10^-7 */
  {{ 0xfdc2u, 0xcefcu, 0x8461u, 0x7711u, 0xabccu, 0x3fe4u }}, /* 10^-8 */
  {{ 0x4c2fu, 0xe15bu, 0xc44du, 0x94beu, 0xe695u, 0x3fc9u }}, /* 10^-16 */
  {{ 0xc492u, 0x3b52u, 0x4475u, 0x14cdu, 0x9abeu, 0x3fafu }}, /* 10^-24 */
  {{ 0x67deu, 0x94bau, 0x4539u, 0x1eadu, 0xcfb1u, 0x3f94u }}, /* 10^-32 */
  {{ 0x2324u, 0xe2c6u, 0xbabcu, 0x313bu, 0x8b61u, 0x3f7au }}, /* 10^-40 */
  {{ 0x5561u, 0xc159u, 0xb17eu, 0x7c53u, 0xbb12u, 0x3f5fu }}, /* 10^-48 */
  {{ 0xeed7u, 0x8d2eu, 0xbe06u, 0x8592u, 0xfb15u, 0x3f44u }}, /* 10^-56 */
  {{ 0x3f24u, 0xe9a5u, 0xa539u, 0xea27u, 0xa87fu, 0x3f2au }}, /* 10^-64 */
  {{ 0xac7du, 0xe4a0u, 0x64bcu, 0x467cu, 0xddd0u, 0x3e55u }}, /* 10^-128 */
  {{ 0x7b63u, 0xcc06u, 0x5423u, 0x8377u, 0x91ffu, 0x3d81u }}, /* 10^-192 */
  {{ 0xfa91u, 0x1939u, 0x637au, 0x4325u, 0xc031u, 0x3cacu }}, /* 10^-256 */
  {{ 0x8921u, 0x38d0u, 0x4782u, 0xb897u, 0xfd00u, 0x3bd7u }}, /* 10^-320 */
  {{ 0x88dcu, 0x0857u, 0xb11bu, 0xe3e8u, 0xa686u, 0x3b03u }}, /* 10^-384 */
  {{ 0x84c6u, 0x4244u, 0xb607u, 0x7599u, 0xdb37u, 0x3a2eu }}, /* 10^-448 */
  {{ 0x7133u, 0xd21cu, 0xdb23u, 0xee32u, 0x9049u, 0x395au }}, /* 10^-512 */
  {{ 0x87a6u, 0xc0bdu, 0xda57u, 0x82a5u, 0xa2a6u, 0x32b5u }}, /* 10^-1024 */
  {{ 0x68e2u, 0x11b2u, 0x52a7u, 0x449fu, 0xb759u, 0x2c10u }}, /* 10^-1536 */
  {{ 0x4925u, 0x2de4u, 0x3436u, 0x534fu, 0xceaeu, 0x256bu }}, /* 10^-2048 */
  {{ 0x598fu, 0xa404u, 0xdec0u, 0x7dc2u, 0xe8fbu, 0x1ec6u }}, /* 10^-2560 */
  {{ 0xe79eu, 0x5a87u, 0x9157u, 0xbf3cu, 0x8350u, 0x1822u }}, /* 10^-3072 */
  {{ 0x4b4eu, 0x6265u, 0x83fdu, 0xaf8fu, 0x9406u, 0x117du }}, /* 10^-3584 */
  {{ 0x2de4u, 0x9fdeu, 0xd2ceu, 0x04c8u, 0xa6ddu, 0x0ad8u }}  /* 10^-4096 */
};

static double sj_msvcr90_bits_to_double(uint64_t bits)
{
  union { uint64_t u; double d; } u;
  u.u = bits;
  return u.d;
}

/* Equivalent of MSVCR90 __mtold12: convert binary digit buffer (0..10,
** non-empty with manbuf[0] != 0) into a normalized 80-bit _LDBL12. */
static void sj_msvcr90_mtold12(const uint8_t *manbuf, unsigned int manlen,
                               sj_ldbl12_t *ld)
{
  uint32_t ul[3] = { 0u, 0u, 0u };
  uint16_t exp = 0x404eu; /* 0x3fff + 79 */
  unsigned int i;

  for (i = 0u; i < manlen; i++) {
    uint64_t acc = (uint64_t)manbuf[i];
    acc += (uint64_t)ul[0] * 10u;
    ul[0] = (uint32_t)acc;
    acc >>= 32;
    acc += (uint64_t)ul[1] * 10u;
    ul[1] = (uint32_t)acc;
    acc >>= 32;
    ul[2] = (uint32_t)((uint64_t)ul[2] * 10u + acc);
  }

  while (ul[2] == 0u) {
    ul[2] = ul[1] >> 16;
    ul[1] = (ul[1] << 16) | (ul[0] >> 16);
    ul[0] <<= 16;
    exp = (uint16_t)(exp - 16u);
  }
  while ((ul[2] & 0x8000u) == 0u) {
    ul[2] = (ul[2] << 1) | (ul[1] >> 31);
    ul[1] = (ul[1] << 1) | (ul[0] >> 31);
    ul[0] <<= 1;
    exp = (uint16_t)(exp - 1u);
  }

  ld->w[0] = (uint16_t)(ul[0] & 0xffffu);
  ld->w[1] = (uint16_t)(ul[0] >> 16);
  ld->w[2] = (uint16_t)(ul[1] & 0xffffu);
  ld->w[3] = (uint16_t)(ul[1] >> 16);
  ld->w[4] = (uint16_t)(ul[2] & 0xffffu);
  ld->w[5] = exp;
}

/* Equivalent of MSVCR90 __ld12mul (inlined in __strgtold12_l). */
static void sj_msvcr90_ld12mul(sj_ldbl12_t *px, const sj_ldbl12_t *py)
{
  uint16_t expx = (uint16_t)(px->w[5] & 0x7fffu);
  uint16_t expy = (uint16_t)(py->w[5] & 0x7fffu);
  uint16_t sign = (uint16_t)((px->w[5] ^ py->w[5]) & 0x8000u);
  uint16_t exp_sum = (uint16_t)(expx + expy);
  uint16_t r[7] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u };
  uint32_t w0, w1, w2;
  uint32_t m_lo, m_mid;
  uint16_t m_hi;
  int32_t exp;
  int i, k;

  if (expx >= 0x7fffu || expy >= 0x7fffu || exp_sum > 0xbffdu) {
    px->w[0] = 0u; px->w[1] = 0u; px->w[2] = 0u; px->w[3] = 0u;
    px->w[4] = 0x8000u;
    px->w[5] = (uint16_t)(0x7fffu | sign);
    return;
  }
  if (exp_sum <= 0x3fbfu) {
    px->w[0] = 0u; px->w[1] = 0u; px->w[2] = 0u; px->w[3] = 0u;
    px->w[4] = 0u; px->w[5] = 0u;
    return;
  }
  if (expx == 0u) {
    exp_sum = (uint16_t)(exp_sum + 1u);
    if ((px->w[0] | px->w[1] | px->w[2] | px->w[3] | px->w[4]) == 0u) {
      px->w[5] = 0u;
      return;
    }
  }
  if (expy == 0u) {
    exp_sum = (uint16_t)(exp_sum + 1u);
    if ((py->w[0] | py->w[1] | py->w[2] | py->w[3] | py->w[4]) == 0u) {
      px->w[0] = 0u; px->w[1] = 0u; px->w[2] = 0u; px->w[3] = 0u;
      px->w[4] = 0u; px->w[5] = 0u;
      return;
    }
  }

  /* Partial-product 80x80->96-bit multiply: omits pairs with a + b <= 3. */
  for (i = 0; i < 5; i++) {
    for (k = 0; k < 5 - i; k++) {
      uint32_t prod = (uint32_t)px->w[i + k] * (uint32_t)py->w[4 - k];
      uint32_t cur = (uint32_t)r[i] | ((uint32_t)r[i + 1] << 16);
      uint32_t sum = cur + prod;
      r[i]     = (uint16_t)(sum & 0xffffu);
      r[i + 1] = (uint16_t)(sum >> 16);
      if (sum < cur) {
        r[i + 2] = (uint16_t)(r[i + 2] + 1u);
      }
    }
  }

  w0 = (uint32_t)r[0] | ((uint32_t)r[1] << 16);
  w1 = (uint32_t)r[2] | ((uint32_t)r[3] << 16);
  w2 = (uint32_t)r[4] | ((uint32_t)r[5] << 16);
  exp = (int32_t)exp_sum - 0x3ffe;

  while (exp > 0 && (w2 & 0x80000000u) == 0u) {
    w2 = (w2 << 1) | (w1 >> 31);
    w1 = (w1 << 1) | (w0 >> 31);
    w0 <<= 1;
    exp--;
  }
  if (exp <= 0) {
    int32_t shift = 1 - exp;
    uint32_t sticky = 0u;
    exp = 0;
    while (shift > 0) {
      sticky |= (w0 & 1u);
      w0 = (w0 >> 1) | (w1 << 31);
      w1 = (w1 >> 1) | (w2 << 31);
      w2 >>= 1;
      shift--;
    }
    if (sticky != 0u) {
      w0 |= 1u;
    }
  }

  /* Round 96-bit result to 80 bits using round-to-nearest-even. */
  m_lo  = (w0 >> 16) | (w1 << 16);
  m_mid = (w1 >> 16) | (w2 << 16);
  m_hi  = (uint16_t)(w2 >> 16);

  if ((w0 & 0xffffu) > 0x8000u || (w0 & 0x1ffffu) == 0x18000u) {
    if (++m_lo == 0u) {
      if (++m_mid == 0u) {
        if (++m_hi == 0u) {
          m_hi = 0x8000u;
          exp++;
        }
      }
    }
  }

  if (exp >= 0x7fff) {
    px->w[0] = 0u; px->w[1] = 0u; px->w[2] = 0u; px->w[3] = 0u;
    px->w[4] = 0x8000u;
    px->w[5] = (uint16_t)(0x7fffu | sign);
    return;
  }

  px->w[0] = (uint16_t)(m_lo & 0xffffu);
  px->w[1] = (uint16_t)(m_lo >> 16);
  px->w[2] = (uint16_t)(m_mid & 0xffffu);
  px->w[3] = (uint16_t)(m_mid >> 16);
  px->w[4] = m_hi;
  px->w[5] = (uint16_t)((uint16_t)exp | sign);
}

/* Equivalent of MSVCR90 __strgtold12_l with mult12=0, scale=0, decpt=0,
** implicit_E=0, C locale (decimal point '.').
** Returns bitmask: 0 = OK, 1 = SLD_UNDERFLOW, 2 = SLD_OVERFLOW, 4 = SLD_NODIGITS. */
static unsigned int sj_msvcr90_strgtold12(sj_ldbl12_t *pld12,
                                          const char **p_end_ptr,
                                          const char *str)
{
  const char *p = str;
  const char *savedp;
  uint8_t manbuf[25];
  unsigned int manlen = 0u;
  int32_t exp = 0;
  int32_t expadj = 0;
  int expsign = 1;
  uint16_t sign = 0u;
  int found_digit = 0;
  int state = 0;
  unsigned int ret = 0u;
  sj_ldbl12_t templd;

  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
    p++;
  }
  savedp = p;

  for (;;) {
    unsigned char c = (unsigned char)*p++;
    switch (state) {
      case 0: /* initial */
        if (c >= '1' && c <= '9') {
          state = 3;
          p--;
        } else if (c == '.') {
          state = 5;
        } else if (c == '+') {
          sign = 0u;
          state = 2;
        } else if (c == '-') {
          sign = 0x8000u;
          state = 2;
        } else if (c == '0') {
          state = 1;
        } else {
          p--;
          goto scan_done;
        }
        break;

      case 1: /* leading zero(s) before decimal point */
        found_digit = 1;
        if (c >= '1' && c <= '9') {
          state = 3;
          p--;
        } else if (c == '.') {
          state = 4;
        } else if (c == '0') {
          /* stay in state 1 */
        } else if (c == 'e' || c == 'E' || c == 'd' || c == 'D') {
          state = 6;
        } else {
          p--;
          goto scan_done;
        }
        break;

      case 2: /* after leading '+' or '-' */
        if (c >= '1' && c <= '9') {
          state = 3;
          p--;
        } else if (c == '.') {
          state = 5;
        } else if (c == '0') {
          state = 1;
        } else {
          p = savedp;
          goto scan_done;
        }
        break;

      case 3: /* integer digits */
        found_digit = 1;
        while (c >= '0' && c <= '9') {
          if (manlen < 25u) {
            manbuf[manlen++] = (uint8_t)(c - '0');
          } else {
            expadj++;
          }
          c = (unsigned char)*p++;
        }
        if (c == '.') {
          state = 4;
        } else if (c == 'e' || c == 'E' || c == 'd' || c == 'D') {
          state = 6;
        } else {
          p--;
          goto scan_done;
        }
        break;

      case 4: /* fractional digits */
        found_digit = 1;
        if (manlen == 0u) {
          while (c == '0') {
            expadj--;
            c = (unsigned char)*p++;
          }
        }
        while (c >= '0' && c <= '9') {
          if (manlen < 25u) {
            manbuf[manlen++] = (uint8_t)(c - '0');
            expadj--;
          }
          c = (unsigned char)*p++;
        }
        if (c == 'e' || c == 'E' || c == 'd' || c == 'D') {
          state = 6;
        } else {
          p--;
          goto scan_done;
        }
        break;

      case 5: /* leading '.' without integer digits */
        if (c >= '0' && c <= '9') {
          state = 4;
          p--;
        } else {
          p = savedp;
          goto scan_done;
        }
        break;

      case 6: /* after 'e'/'E'/'d'/'D' */
        savedp = p - 2;
        if (c >= '1' && c <= '9') {
          state = 9;
          p--;
        } else if (c == '+') {
          state = 7;
        } else if (c == '-') {
          expsign = -1;
          state = 7;
        } else if (c == '0') {
          state = 8;
        } else {
          p = savedp;
          goto scan_done;
        }
        break;

      case 7: /* after exponent sign */
        if (c >= '1' && c <= '9') {
          state = 9;
          p--;
        } else if (c == '0') {
          state = 8;
        } else {
          p = savedp;
          goto scan_done;
        }
        break;

      case 8: /* leading zero(s) in exponent */
        while (c == '0') {
          c = (unsigned char)*p++;
        }
        if (c >= '1' && c <= '9') {
          state = 9;
          p--;
        } else {
          p--;
          goto scan_done;
        }
        break;

      case 9: /* exponent digits */
        while (c >= '0' && c <= '9') {
          exp = exp * 10 + (int32_t)(c - '0');
          if (exp > 5200) {
            exp = 5201;
            break;
          }
          c = (unsigned char)*p++;
        }
        while (c >= '0' && c <= '9') {
          c = (unsigned char)*p++;
        }
        p--;
        goto scan_done;

      default:
        goto scan_done;
    }
  }

scan_done:
  *p_end_ptr = p;

  if (!found_digit) {
    pld12->w[0] = 0u; pld12->w[1] = 0u; pld12->w[2] = 0u;
    pld12->w[3] = 0u; pld12->w[4] = 0u; pld12->w[5] = sign;
    return 4u; /* SLD_NODIGITS */
  }

  /* MSVCR90 25-digit quirk: checks and increments manbuf[23] (24th digit),
  ** discarding manbuf[24]. */
  if (manlen > 24u) {
    if (manbuf[23] >= 5u) {
      manbuf[23] = (uint8_t)(manbuf[23] + 1u);
    }
    manlen = 24u;
    expadj++;
  }

  if (manlen == 0u) {
    pld12->w[0] = 0u; pld12->w[1] = 0u; pld12->w[2] = 0u;
    pld12->w[3] = 0u; pld12->w[4] = 0u; pld12->w[5] = sign;
    return 0u;
  }

  while (manbuf[manlen - 1u] == 0u) {
    manlen--;
    expadj++;
  }

  sj_msvcr90_mtold12(manbuf, manlen, &templd);

  if (expsign < 0) {
    exp = -exp;
  }
  exp += expadj;

  if (exp > 5200) {
    pld12->w[0] = 0u; pld12->w[1] = 0u; pld12->w[2] = 0u;
    pld12->w[3] = 0u; pld12->w[4] = 0x8000u;
    pld12->w[5] = (uint16_t)(0x7fffu | sign);
    return 2u; /* SLD_OVERFLOW */
  }
  if (exp < -5200) {
    pld12->w[0] = 0u; pld12->w[1] = 0u; pld12->w[2] = 0u;
    pld12->w[3] = 0u; pld12->w[4] = 0u; pld12->w[5] = sign;
    return 1u; /* SLD_UNDERFLOW */
  }

  if (exp != 0) {
    const sj_ldbl12_t *table = sj_msvcr90_pow10_pos;
    int group = 0;
    if (exp < 0) {
      table = sj_msvcr90_pow10_neg;
      exp = -exp;
    }
    /* mult12 == 0: zero lowest 16 mantissa bits before scaling by 10^exp. */
    templd.w[0] = 0u;
    while (exp != 0) {
      int digit = exp & 7;
      exp >>= 3;
      if (digit != 0) {
        sj_msvcr90_ld12mul(&templd, &table[group * 7 + (digit - 1)]);
      }
      group++;
    }
  }

  templd.w[5] = (uint16_t)(templd.w[5] | sign);
  *pld12 = templd;
  return ret;
}

/* Equivalent of MSVCR90 __ShiftRight for 3x32-bit big-endian mantissa words. */
static void sj_msvcr90_man_shr(uint32_t man[3], int shift)
{
  int word_shift = shift >> 5;
  int bit_shift = shift & 31;

  if (bit_shift != 0) {
    man[2] = (man[2] >> bit_shift) | (man[1] << (32 - bit_shift));
    man[1] = (man[1] >> bit_shift) | (man[0] << (32 - bit_shift));
    man[0] >>= bit_shift;
  }
  if (word_shift == 1) {
    man[2] = man[1];
    man[1] = man[0];
    man[0] = 0u;
  } else if (word_shift == 2) {
    man[2] = man[0];
    man[1] = 0u;
    man[0] = 0u;
  } else if (word_shift >= 3) {
    man[0] = 0u;
    man[1] = 0u;
    man[2] = 0u;
  }
}

/* Equivalent of MSVCR90 __RoundMan(man, precision=53).
** Rounds up strictly when round_bit (bit 10 of man[1]) == 1 AND at least one
** sticky bit below it is nonzero (exact halfway ties round toward zero!).
** Returns 1 if carry propagated out of man[0], else 0. */
static int sj_msvcr90_round_man53(uint32_t man[3])
{
  int carry = 0;
  if (((man[1] >> 10) & 1u) != 0u) {
    if ((man[1] & 0x3ffu) != 0u || man[2] != 0u) {
      uint32_t prev = man[1];
      man[1] = prev + 0x800u;
      if (man[1] < prev) {
        if (++man[0] == 0u) {
          carry = 1;
        }
      }
    }
  }
  man[1] &= 0xfffffc00u;
  man[2] = 0u;
  return carry;
}

/* Equivalent of MSVCR90 _ld12tod.
** Returns: 0 = OK, 1 = INTRNCVT_OVERFLOW, 2 = INTRNCVT_UNDERFLOW. */
static int sj_msvcr90_ld12tod(const sj_ldbl12_t *pld, double *out_d)
{
  uint32_t sign = (uint32_t)(pld->w[5] & 0x8000u);
  int32_t exp = (int32_t)(pld->w[5] & 0x7fffu) - 0x3fff;
  uint32_t man[3];
  uint32_t saved_man[3];
  int32_t saved_exp;
  uint32_t out_exp;
  int ret = 0;
  uint32_t hi, lo;

  man[0] = ((uint32_t)pld->w[4] << 16) | (uint32_t)pld->w[3];
  man[1] = ((uint32_t)pld->w[2] << 16) | (uint32_t)pld->w[1];
  man[2] = (uint32_t)pld->w[0] << 16;

  if (exp == -16383) {
    out_exp = 0u;
    if ((man[0] | man[1] | man[2]) != 0u) {
      man[0] = 0u; man[1] = 0u; man[2] = 0u;
      ret = 2; /* INTRNCVT_UNDERFLOW */
    }
  } else {
    saved_man[0] = man[0];
    saved_man[1] = man[1];
    saved_man[2] = man[2];
    saved_exp = exp;

    if (sj_msvcr90_round_man53(man)) {
      exp++;
    }

    if (exp < -1023 - 53) {
      man[0] = 0u; man[1] = 0u; man[2] = 0u;
      out_exp = 0u;
      ret = 2; /* INTRNCVT_UNDERFLOW */
    } else if (exp <= -1023) {
      /* Subnormal path: restore unrounded mantissa, shift right by
      ** (-1023 - saved_exp), round to 53 bits, then shift right by 12. */
      man[0] = saved_man[0];
      man[1] = saved_man[1];
      man[2] = saved_man[2];
      sj_msvcr90_man_shr(man, -1023 - saved_exp);
      (void)sj_msvcr90_round_man53(man);
      sj_msvcr90_man_shr(man, 12);
      out_exp = 0u;
      ret = 2; /* INTRNCVT_UNDERFLOW */
    } else if (exp >= 1024) {
      man[0] = 0x80000000u;
      man[1] = 0u;
      man[2] = 0u;
      sj_msvcr90_man_shr(man, 11);
      out_exp = 0x7ffu;
      ret = 1; /* INTRNCVT_OVERFLOW */
    } else {
      out_exp = (uint32_t)(exp + 1023);
      man[0] &= 0x7fffffffu;
      sj_msvcr90_man_shr(man, 11);
      ret = 0;
    }
  }

  hi = (out_exp << 20) | (sign ? 0x80000000u : 0u) | man[0];
  lo = man[1];
  *out_d = sj_msvcr90_bits_to_double(((uint64_t)hi << 32) | (uint64_t)lo);
  return ret;
}

/* Full C-locale MSVCR90.dll strtod() equivalent with optional ERANGE output. */
static double sj_msvcr90_strtod(const char *nptr, char **endptr,
                                int *out_erange)
{
  const char *p = nptr;
  const char *scan_end = nptr;
  sj_ldbl12_t ld12;
  unsigned int sld_ret;
  unsigned int flags = 0u;
  double dval = 0.0;

  if (out_erange) {
    *out_erange = 0;
  }
  if (endptr) {
    *endptr = (char *)nptr;
  }
  if (!nptr) {
    return 0.0;
  }

  while (*p == ' ' || (*p >= '\t' && *p <= '\r')) {
    p++;
  }

  sld_ret = sj_msvcr90_strgtold12(&ld12, &scan_end, p);
  if (endptr) {
    *endptr = (char *)scan_end;
  }

  if ((sld_ret & 4u) != 0u) {
    if (endptr) {
      *endptr = (char *)nptr;
    }
    return 0.0;
  }

  {
    int cvt = sj_msvcr90_ld12tod(&ld12, &dval);
    if ((sld_ret & 2u) != 0u || cvt == 1) {
      flags = 0x80u;
    }
    if ((sld_ret & 1u) != 0u || cvt == 2) {
      flags |= 0x100u;
    }
  }

  if ((flags & 0x81u) != 0u) {
    if (out_erange) {
      *out_erange = 1;
    }
    return sj_msvcr90_bits_to_double(*p == '-' ? UINT64_C(0xfff0000000000000)
                                               : UINT64_C(0x7ff0000000000000));
  }

  if ((flags & 0x100u) != 0u && dval == 0.0) {
    if (out_erange) {
      *out_erange = 1;
    }
    return 0.0; /* Matches MSVCR90 _strtod_l: +0.0 even for negative underflow. */
  }

  return dval;
}

#endif /* SJ_MSVCR90_STRTOD_H */
