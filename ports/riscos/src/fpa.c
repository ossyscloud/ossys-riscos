/* The FPA instructions (ARM's floating-point accelerator, as the FPEmulator module provides it on RISC OS), done
 * natively on doubles. Extended precision is approximated by double; packed decimal is not supported.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "fpa.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static const double constants[8] = { 0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 0.5, 10.0 };

static uint64_t dbits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static double bitsd(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }

/* Double to the FPA's extended format: sign and 15-bit exponent, then a 64-bit mantissa with its integer bit. */
static void to_ext(double d, uint32_t w[3]) {
  uint32_t sign = (uint32_t)(dbits(d) >> 63) << 31;
  if (d == 0) { w[0] = sign; w[1] = w[2] = 0; return; }
  if (isinf(d)) { w[0] = sign | 0x7FFF; w[1] = w[2] = 0; return; }
  if (isnan(d)) { w[0] = sign | 0x7FFF; w[1] = 0x40000000; w[2] = 0; return; }
  int e; double m = frexp(fabs(d), &e);        /* 0.5 <= m < 1 */
  uint64_t mant = (uint64_t)ldexp(m, 64);
  w[0] = sign | (uint32_t)(e - 1 + 16383);
  w[1] = (uint32_t)(mant >> 32); w[2] = (uint32_t)mant;
}
static double from_ext(const uint32_t w[3]) {
  int neg = w[0] >> 31; uint32_t e = w[0] & 0x7FFF;
  uint64_t mant = ((uint64_t)w[1] << 32) | w[2];
  double d;
  if (e == 0x7FFF) d = (mant << 1) ? NAN : INFINITY;
  else d = ldexp((double)mant, (int)e - 16383 - 63);
  return neg ? -d : d;
}

static void raise(Arm *s, uint32_t addr, int cause) {
  s->fpsr |= 1u << cause;
  if (s->fpsr & (1u << (16 + cause))) { s->r[15] = addr + 8; arm_fault(s, 4, addr, (uint32_t)cause); }
}

/* Rounds a result to the instruction's precision: bits 19 and 7 (single, double, extended). */
static double prec(uint32_t ins, double v) {
  uint32_t p = ((ins >> 18) & 2) | ((ins >> 7) & 1);
  if (p == 0) return (double)(float)v;
  return v;
}

/* Checks a result for the exceptions the FPA traps: invalid (NaN from numbers), overflow (infinity from finite). */
static double check(Arm *s, uint32_t addr, double r, double a, double b, int dyadic) {
  if (isnan(r) && !isnan(a) && !(dyadic && isnan(b))) raise(s, addr, 0);
  else if (isinf(r) && isfinite(a) && (!dyadic || isfinite(b))) raise(s, addr, 2);
  return r;
}

/* Packed decimal: word 0 holds the signs of the number (bit 31) and of the exponent (bit 30), four exponent
 * digits (bits 27-12) and the mantissa's first three digits (bits 11-0); words 1 and 2 hold the other sixteen.
 * The value is d18.d17...d0 x 10^exponent. Infinities and NaNs have an exponent of all ones. */
static void to_packed(double v, uint32_t w[3]) {
  w[0] = w[1] = w[2] = 0;
  if (signbit(v)) { w[0] |= 0x80000000u; v = -v; }
  if (isinf(v) || isnan(v)) { w[0] |= 0x0FFFF000u; if (isnan(v)) w[2] = 1; return; }
  if (v == 0) return;
  char b[40]; snprintf(b, sizeof b, "%.18e", v);           /* d.dddddddddddddddddde[+-]x */
  uint32_t digits[19]; int k = 0;
  for (const char *p = b; *p && *p != 'e' && k < 19; p++) if (*p >= '0' && *p <= '9') digits[k++] = (uint32_t)(*p - '0');
  int e = atoi(strchr(b, 'e') + 1);
  if (e < 0) { w[0] |= 0x40000000u; e = -e; }
  w[0] |= (uint32_t)((e / 1000) % 10) << 24 | (uint32_t)((e / 100) % 10) << 20 | (uint32_t)((e / 10) % 10) << 16 | (uint32_t)(e % 10) << 12;
  w[0] |= digits[0] << 8 | digits[1] << 4 | digits[2];
  for (int i = 0; i < 8; i++) { w[1] |= digits[3 + i] << (28 - 4 * i); w[2] |= digits[11 + i] << (28 - 4 * i); }
}
static double from_packed(const uint32_t w[3]) {
  uint32_t ef = (w[0] >> 12) & 0xFFFF;
  int neg = (w[0] >> 31) & 1;
  if (ef == 0xFFFF) return (w[1] | w[2] | (w[0] & 0xFFF)) ? NAN : (neg ? -INFINITY : INFINITY);
  char b[48]; int o = 0;
  if (neg) b[o++] = '-';
  b[o++] = (char)('0' + ((w[0] >> 8) & 15)); b[o++] = '.';
  b[o++] = (char)('0' + ((w[0] >> 4) & 15)); b[o++] = (char)('0' + (w[0] & 15));
  for (int i = 0; i < 8; i++) b[o++] = (char)('0' + ((w[1] >> (28 - 4 * i)) & 15));
  for (int i = 0; i < 8; i++) b[o++] = (char)('0' + ((w[2] >> (28 - 4 * i)) & 15));
  int e = (int)(((ef >> 12) & 15) * 1000 + ((ef >> 8) & 15) * 100 + ((ef >> 4) & 15) * 10 + (ef & 15));
  if (w[0] & 0x40000000u) e = -e;
  snprintf(b + o, sizeof b - (size_t)o, "e%d", e);
  return strtod(b, 0);
}

int fpa_transfer(Arm *s, uint32_t ins, uint32_t addr) {
  uint32_t cp = (ins >> 8) & 15, rn = (ins >> 16) & 15, fd = (ins >> 12) & 7;
  uint32_t off = (ins & 0xFF) * 4;
  uint32_t base = rn == 15 ? addr + 8 : s->r[rn];
  uint32_t a = (ins & (1u << 23)) ? base + off : base - off;
  uint32_t ea = (ins & (1u << 24)) ? a : base;
  int load = (ins >> 20) & 1;
  uint32_t sz = ((ins >> 21) & 2) | ((ins >> 15) & 1);   /* bits 22 and 15 */
  if (cp == 1) {
    if (load) {
      double v;
      if (sz == 0) { uint32_t w = arm_ld32(s, ea); float f; memcpy(&f, &w, 4); v = f; }
      else if (sz == 1) { uint32_t hi = arm_ld32(s, ea), lo = arm_ld32(s, ea + 4); v = bitsd(((uint64_t)hi << 32) | lo); }
      else { uint32_t w[3] = { arm_ld32(s, ea), arm_ld32(s, ea + 4), arm_ld32(s, ea + 8) }; v = sz == 2 ? from_ext(w) : from_packed(w); }
      s->f[fd] = v;
    } else {
      double v = s->f[fd];
      if (sz == 0) { float f = (float)v; uint32_t w; memcpy(&w, &f, 4); arm_st32(s, ea, w); }
      else if (sz == 1) { uint64_t u = dbits(v); arm_st32(s, ea, (uint32_t)(u >> 32)); arm_st32(s, ea + 4, (uint32_t)u); }
      else { uint32_t w[3]; if (sz == 2) to_ext(v, w); else to_packed(v, w); arm_st32(s, ea, w[0]); arm_st32(s, ea + 4, w[1]); arm_st32(s, ea + 8, w[2]); }
    }
  } else {
    /* LFM, SFM: 1 to 4 registers, 12 bytes each, in the extended format. */
    static const int counts[4] = { 4, 1, 2, 3 };
    int n = counts[sz];
    for (int i = 0; i < n; i++) {
      uint32_t r = (fd + (uint32_t)i) & 7, p = ea + 12 * (uint32_t)i;
      if (load) { uint32_t w[3] = { arm_ld32(s, p), arm_ld32(s, p + 4), arm_ld32(s, p + 8) }; s->f[r] = from_ext(w); }
      else { uint32_t w[3]; to_ext(s->f[r], w); arm_st32(s, p, w[0]); arm_st32(s, p + 4, w[1]); arm_st32(s, p + 8, w[2]); }
    }
  }
  if (ins & (1u << 21)) s->r[rn] = a;
  return 1;
}

static double round_mode(double v, uint32_t mode) {
  switch (mode) {
    case 0: return nearbyint(v);    /* to nearest, ties to even (the default rounding of the host) */
    case 1: return ceil(v);
    case 2: return floor(v);
    default: return trunc(v);
  }
}

int fpa_operation(Arm *s, uint32_t ins, uint32_t addr) {
  uint32_t op = (ins >> 20) & 15;
  uint32_t fn = (ins >> 16) & 7, fd = (ins >> 12) & 7;
  double m = (ins & 8) ? constants[ins & 7] : s->f[ins & 7];
  uint32_t rmode = (ins >> 5) & 3;
  if (!(ins & 0x10)) {
    /* Data operations. */
    double r, a = s->f[fn];
    if (!(ins & (1u << 15))) {
      switch (op) {
        case 0: r = a + m; break;            /* ADF */
        case 1: case 9: r = a * m; break;    /* MUF, FML */
        case 2: r = a - m; break;            /* SUF */
        case 3: r = m - a; break;            /* RSF */
        case 4: case 10:                     /* DVF, FDV */
          if (m == 0 && isfinite(a) && a != 0) raise(s, addr, 1);
          r = a / m; break;
        case 5: case 11:                     /* RDF, FRD */
          if (a == 0 && isfinite(m) && m != 0) raise(s, addr, 1);
          r = m / a; break;
        case 6: r = pow(a, m); break;        /* POW */
        case 7: r = pow(m, a); break;        /* RPW */
        case 8: r = remainder(a, m); break;  /* RMF */
        case 12: r = atan2(m, a); break;     /* POL */
        default: return 0;
      }
      r = check(s, addr, r, a, m, 1);
    } else {
      switch (op) {
        case 0: case 15: r = m; break;       /* MVF, NRM */
        case 1: r = -m; break;               /* MNF */
        case 2: r = fabs(m); break;          /* ABS */
        case 3: case 14: r = round_mode(m, rmode); break;   /* RND, URD */
        case 4: r = sqrt(m); break;          /* SQT */
        case 5: if (m == 0) raise(s, addr, 1); r = log10(m); break;
        case 6: if (m == 0) raise(s, addr, 1); r = log(m); break;
        case 7: r = exp(m); break;
        case 8: r = sin(m); break;
        case 9: r = cos(m); break;
        case 10: r = tan(m); break;
        case 11: r = asin(m); break;
        case 12: r = acos(m); break;
        case 13: r = atan(m); break;
        default: return 0;
      }
      r = check(s, addr, r, m, 0, 0);
    }
    s->f[fd] = prec(ins, r);
    return 1;
  }
  /* Register transfers and comparisons. */
  uint32_t rd = (ins >> 12) & 15;
  switch (op) {
    case 0: {                                /* FLT */
      uint32_t v = rd == 15 ? addr + 8 : s->r[rd];
      s->f[fn] = prec(ins, (double)(int32_t)v);
      return 1;
    }
    case 1: {                                /* FIX */
      double v = round_mode(m, rmode);
      int32_t r;
      if (isnan(v) || v >= 2147483648.0 || v < -2147483648.0) {
        raise(s, addr, 0);
        r = isnan(v) ? 0 : v < 0 ? INT32_MIN : INT32_MAX;
      } else r = (int32_t)v;
      if (rd != 15) s->r[rd] = (uint32_t)r;
      return 1;
    }
    case 2: s->fpsr = (s->r[rd] & 0x001F001Fu) | FPSR_SYSID; return 1;   /* WFS */
    case 3: if (rd != 15) s->r[rd] = s->fpsr | FPSR_SYSID; return 1;    /* RFS */
    case 4: s->fpcr = s->r[rd]; return 1;                               /* WFC */
    case 5: if (rd != 15) s->r[rd] = s->fpcr; return 1;                 /* RFC */
    case 9: case 11: case 13: case 15: {     /* CMF, CNF, CMFE, CNFE */
      double a = s->f[fn], b = op == 11 || op == 15 ? -m : m;
      uint32_t f;
      if (isnan(a) || isnan(b)) { f = PSR_C | PSR_V; if (op >= 13) raise(s, addr, 0); }
      else if (a == b) f = PSR_Z | PSR_C;
      else if (a < b) f = PSR_N;
      else f = PSR_C;
      arm_set_flags(s, f);
      return 1;
    }
    default: return 0;
  }
}
