/* The ARM interpreter. Written for OSSys from the ARM Architecture Reference Manual's descriptions; no other
 * interpreter's code is used. A switch on the instruction's class with a precomputed condition table; guest
 * memory through a table of 1 MiB pages, with the fetch taking a fast path within the current page.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "arm.h"
#include "fpa.h"
#include "jit.h"
#include <stdlib.h>
#include <string.h>

uint8_t *mem_page[1u << (32 - PAGE_SHIFT)];
uint32_t mem_moved;
void mem_sync(uint32_t p) { jit_sync_page(p); }
#ifdef ARM_TRACE
uint32_t arm_trace_ring[ARM_TRACE_N]; unsigned arm_trace_pos;   /* a debugging build's last instructions (-DARM_TRACE) */
#endif

void mem_map(uint32_t base, uint32_t size) {
  if (!size) return;
  for (uint32_t p = base >> PAGE_SHIFT; p <= (base + size - 1) >> PAGE_SHIFT; p++)
    if (!mem_page[p]) { mem_page[p] = calloc(1, PAGE_SIZE); mem_sync(p); }
}
void mem_unmap(uint32_t base, uint32_t size) {
  if (!size) return;
  if (base + size - 1 >= jit_lo) jit_invalidate(base, base + size - 1);
  for (uint32_t p = base >> PAGE_SHIFT; p <= (base + size - 1) >> PAGE_SHIFT; p++) { free(mem_page[p]); mem_page[p] = 0; mem_sync(p); }
}
int mem_mapped(uint32_t base, uint32_t size) {
  if (!size) return 1;
  /* (A page given memory when first touched counts as mapped: it is there for the program.) */
  for (uint32_t p = base >> PAGE_SHIFT; p <= (base + size - 1) >> PAGE_SHIFT; p++) if (!mem_page[p] && !mem_lazy_has(p << PAGE_SHIFT)) return 0;
  return 1;
}
uint32_t mem_rd32(uint32_t a) { uint8_t *p = mem_ptr(a & ~3u); uint32_t v = 0; if (p) memcpy(&v, p, 4); return v; }
void mem_wr32(uint32_t a, uint32_t v) { if (a >= 0xFC000000u) mem_touch_write(a & ~3u, 4); uint8_t *p = mem_ptr(a & ~3u); if (p) memcpy(p, &v, 4); }
uint8_t mem_rd8(uint32_t a) { uint8_t *p = mem_ptr(a); return p ? *p : 0; }
void mem_wr8(uint32_t a, uint8_t v) { if (a >= 0xFC000000u) mem_touch_write(a, 1); uint8_t *p = mem_ptr(a); if (p) *p = v; }
int mem_read(void *dst, uint32_t a, uint32_t n) {
  uint8_t *d = dst;
  while (n) {
    uint8_t *p = mem_ptr(a); if (!p) return 0;
    uint32_t k = PAGE_SIZE - (a & (PAGE_SIZE - 1)); if (k > n) k = n;
    memcpy(d, p, k); d += k; a += k; n -= k;
  }
  return 1;
}
int mem_write(uint32_t a, const void *src, uint32_t n) {
  const uint8_t *d = src;
  if (n > 1 || a >= 0xFC000000u) mem_touch_write(a, n);   /* (the whole range, the ROM modules' too: mem_ptr marks where it starts) */
  while (n) {
    uint8_t *p = mem_ptr(a); if (!p) return 0;
    uint32_t k = PAGE_SIZE - (a & (PAGE_SIZE - 1)); if (k > n) k = n;
    memcpy(p, d, k); d += k; a += k; n -= k;
  }
  return 1;
}
int mem_str(char *buf, int size, uint32_t a, int zero_only) {
  int i = 0;
  for (; i < size - 1; i++) {
    uint8_t *p = mem_ptr(a + i); if (!p) break;
    if (zero_only ? *p == 0 : *p < 32) break;
    buf[i] = (char)*p;
  }
  buf[i] = 0;
  return i;
}

/* Which bank a mode's R13, R14 and SPSR live in. */
static int bank_of(uint32_t mode) {
  switch (mode & 0x1F) {
    case MODE_SVC: case MODE_SVC26: return 1;
    case MODE_IRQ: case MODE_IRQ26: return 2;
    case MODE_FIQ: case MODE_FIQ26: return 3;
    case MODE_ABT: return 4;
    case MODE_UND: return 5;
    default: return 0;
  }
}
static int is_fiq(uint32_t mode) { return (mode & 0x1F) == MODE_FIQ || (mode & 0x1F) == MODE_FIQ26; }

void arm_set_mode(Arm *s, uint32_t mode) {
  uint32_t old = s->cpsr & 0x1F;
  mode &= 0x1F;
  if (old == mode) return;
  int ob = bank_of(old), nb = bank_of(mode);
  if (ob != nb) {
    s->bank_r13[ob] = s->r[13]; s->bank_r14[ob] = s->r[14]; s->bank_spsr[ob] = s->spsr;
    s->r[13] = s->bank_r13[nb]; s->r[14] = s->bank_r14[nb]; s->spsr = s->bank_spsr[nb];
  }
  if (is_fiq(old) != is_fiq(mode)) {
    if (is_fiq(mode)) { memcpy(s->usr_r8, &s->r[8], 20); memcpy(&s->r[8], s->fiq_r8, 20); }
    else { memcpy(s->fiq_r8, &s->r[8], 20); memcpy(&s->r[8], s->usr_r8, 20); }
  }
  s->cpsr = (s->cpsr & ~0x1Fu) | mode;
}

void arm_reset(Arm *s) {
  memset(s, 0, sizeof *s);
  s->cpsr = MODE_SVC | PSR_I | PSR_F;
  s->cp15[1] = ARM_CP15_CONTROL;
}
uint32_t arm_get_psr(Arm *s) { return s->cpsr; }
void arm_set_flags(Arm *s, uint32_t nzcv) { s->cpsr = (s->cpsr & 0x0FFFFFFFu) | (nzcv & 0xF0000000u); }
uint32_t arm_r15_26(Arm *s, uint32_t pc) {
  return (pc & PC26_MASK) | (s->cpsr & 0xF0000000u) | ((s->cpsr & (PSR_I | PSR_F)) << 20) | (s->cpsr & 3);
}

/* Sets the PSR from a 32-bit value, as MSR or a return from an exception: a user mode may change only the flags. */
static void set_cpsr(Arm *s, uint32_t v, uint32_t mask) {
  if ((s->cpsr & 0x0F) == 0 && !(s->cpsr & 0x10)) mask &= 0xFF000000u;           /* USR26 */
  else if ((s->cpsr & 0x1F) == MODE_USR) mask &= 0xFF000000u;
  uint32_t n = (s->cpsr & ~mask) | (v & mask);
  if (mask & 0x1F) arm_set_mode(s, n & 0x1F);
  s->cpsr = (n & ~0x1Fu) | (s->cpsr & 0x1F);
}
/* Writes R15 with its PSR bits in a 26-bit mode (MOVS pc, LDM ^ with pc, TEQP and the like). */
static void set_psr26(Arm *s, uint32_t v) {
  uint32_t mask = 0xF0000000u;
  if (s->cpsr & 3) mask |= 0x0C000003u;               /* privileged: I, F and mode too */
  uint32_t psr = (s->cpsr & 0x0FFFFFFFu) | (v & 0xF0000000u);
  if (mask & 3) {
    psr = (psr & ~(PSR_I | PSR_F)) | ((v >> 20) & (PSR_I | PSR_F));
    uint32_t mode = v & 3;
    s->cpsr = psr;
    arm_set_mode(s, mode);
    return;
  }
  s->cpsr = psr;
}

void arm_psr26(Arm *s, uint32_t v) { set_psr26(s, v); }

/* A PC written in a 26-bit mode. Under the 26-bit shim (enter26_hi set) a value with I and F both set, in the 26-bit
 * user mode, is no 26-bit return (a user mode's have them clear) but an address in the 32-bit library that the library
 * put in the program's frame (the stack extension's exit): it is entered in the 32-bit user mode. */
static uint32_t pc26(Arm *s, uint32_t v, int S) {
  if (s->enter26_hi && (v & 0x0C000000u) == 0x0C000000u && (s->cpsr & 0x1F) == MODE_USR26) { arm_set_mode(s, MODE_USR); return v & ~3u; }
  if (S) set_psr26(s, v);
  return v & PC26_MASK;
}

static uint16_t cond_ok[16];
static void init_cond(void) {
  for (int f = 0; f < 16; f++) {
    int n = f >> 3 & 1, z = f >> 2 & 1, c = f >> 1 & 1, v = f & 1;
    int r[16] = { z, !z, c, !c, n, !n, v, !v, c && !z, !c || z, n == v, n != v, !z && n == v, z || n != v, 1, 0 };
    for (int k = 0; k < 16; k++) if (r[k]) cond_ok[k] |= (uint16_t)(1u << f);
  }
}

static inline uint32_t ror32(uint32_t v, unsigned n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }

/* Faults unwind to the innermost arm_run. */
void arm_fault(Arm *s, int kind, uint32_t pc, uint32_t addr) {
  s->abort_kind = kind; s->abort_pc = pc; s->abort_addr = addr;
#ifdef JIT_CHECK
  if (jit_ref_jmp) longjmp(*jit_ref_jmp, 1);       /* (the check's interpreted run) */
#endif
  longjmp(*s->abort_jmp, 1);
}
#define fault arm_fault

#define PAGE(a) mem_page[(a) >> PAGE_SHIFT]
#define OFF(a) ((a) & (PAGE_SIZE - 1))

static inline uint32_t ld32_(Arm *s, uint32_t a, uint32_t pc, uint32_t n) {
  uint8_t *p = PAGE(a);
  if (__builtin_expect(!p, 0)) { s->count += n; fault(s, 0, pc, a); }
  uint32_t v; memcpy(&v, p + OFF(a & ~3u), 4);
  return (a & 3) ? ror32(v, (a & 3) * 8) : v;
}
static inline uint32_t ld32a_(Arm *s, uint32_t a, uint32_t pc, uint32_t n) {  /* aligned (LDM) */
  uint8_t *p = PAGE(a);
  if (__builtin_expect(!p, 0)) { s->count += n; fault(s, 0, pc, a); }
  uint32_t v; memcpy(&v, p + OFF(a & ~3u), 4);
  return v;
}
/* The interpreter's stores note a granule holding translated code (JIT_NOTE, arm.h: no call, which costs arm_run more
 * than the test does); jit_enter looks at it again before translated code next runs. */
static inline void st32_(Arm *s, uint32_t a, uint32_t v, uint32_t pc, uint32_t n) {
  uint8_t *p = PAGE(a);
  if (__builtin_expect(!p, 0)) { s->count += n; fault(s, 0, pc, a); }
  JIT_NOTE(a);
  memcpy(p + OFF(a & ~3u), &v, 4);
}
static inline uint32_t ld8_(Arm *s, uint32_t a, uint32_t pc, uint32_t n) {
  uint8_t *p = PAGE(a);
  if (__builtin_expect(!p, 0)) { s->count += n; fault(s, 0, pc, a); }
  return p[OFF(a)];
}
static inline void st8_(Arm *s, uint32_t a, uint32_t v, uint32_t pc, uint32_t n) {
  uint8_t *p = PAGE(a);
  if (__builtin_expect(!p, 0)) { s->count += n; fault(s, 0, pc, a); }
  JIT_NOTE(a);
  p[OFF(a)] = (uint8_t)v;
}
static inline uint32_t ld16_(Arm *s, uint32_t a, uint32_t pc, uint32_t n) {
  uint8_t *p = PAGE(a);
  if (__builtin_expect(!p, 0)) { s->count += n; fault(s, 0, pc, a); }
  uint16_t v; memcpy(&v, p + OFF(a & ~1u), 2);
  return v;
}
static inline void st16_(Arm *s, uint32_t a, uint32_t v, uint32_t pc, uint32_t n) {
  uint8_t *p = PAGE(a);
  if (__builtin_expect(!p, 0)) { s->count += n; fault(s, 0, pc, a); }
  JIT_NOTE(a);
  uint16_t h = (uint16_t)v; memcpy(p + OFF(a & ~1u), &h, 2);
}

/* FPA memory access for fpa.c. */
uint32_t arm_ld32(Arm *s, uint32_t a) { return ld32a_(s, a, s->r[15] - 8, 0); }
void arm_st32(Arm *s, uint32_t a, uint32_t v) { st32_(s, a, v, s->r[15] - 8, 0); }

/* In arm_run, the instructions run since the count was last brought up to date go with a fault, which leaves the run
 * by longjmp; worked out only on that path. */
#define ld32(s, a, pc) ld32_(s, a, pc, last - budget)
#define ld32a(s, a, pc) ld32a_(s, a, pc, last - budget)
#define st32(s, a, v, pc) st32_(s, a, v, pc, last - budget)
#define ld8(s, a, pc) ld8_(s, a, pc, last - budget)
#define st8(s, a, v, pc) st8_(s, a, v, pc, last - budget)
#define ld16(s, a, pc) ld16_(s, a, pc, last - budget)
#define st16(s, a, v, pc) st16_(s, a, v, pc, last - budget)

/* The barrel shifter for a register operand shifted by an immediate. *carry is the shifter's carry out. */
static inline uint32_t shift_imm(uint32_t v, uint32_t type, uint32_t amt, uint32_t cin, uint32_t *carry) {
  switch (type) {
    case 0: if (!amt) { *carry = cin; return v; } *carry = (v >> (32 - amt)) & 1; return v << amt;
    case 1: if (!amt) { *carry = v >> 31; return 0; } *carry = (v >> (amt - 1)) & 1; return v >> amt;
    case 2: if (!amt) { *carry = v >> 31; return (uint32_t)((int32_t)v >> 31); } *carry = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt);
    default: if (!amt) { *carry = v & 1; return (cin << 31) | (v >> 1); } *carry = (v >> (amt - 1)) & 1; return ror32(v, amt);
  }
}
static inline uint32_t shift_reg(uint32_t v, uint32_t type, uint32_t amt, uint32_t cin, uint32_t *carry) {
  amt &= 0xFF;
  if (!amt) { *carry = cin; return v; }
  switch (type) {
    case 0:
      if (amt < 32) { *carry = (v >> (32 - amt)) & 1; return v << amt; }
      *carry = amt == 32 ? v & 1 : 0; return 0;
    case 1:
      if (amt < 32) { *carry = (v >> (amt - 1)) & 1; return v >> amt; }
      *carry = amt == 32 ? v >> 31 : 0; return 0;
    case 2:
      if (amt < 32) { *carry = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); }
      *carry = v >> 31; return (uint32_t)((int32_t)v >> 31);
    default:
      amt &= 31;
      if (!amt) { *carry = v >> 31; return v; }
      *carry = (v >> (amt - 1)) & 1; return ror32(v, amt);
  }
}

#define NZ(res) (((res) & PSR_N) | ((res) ? 0 : PSR_Z))

/* CP15, the system control coprocessor, as a StrongARM SA-110 has it, reached only by MRC and MCR in a privileged
 * mode (in a user mode they are undefined instructions, as on the processor). c0 is the ID; c1 (control), c2
 * (translation table base), c3 (domain access), c5 and c6 (the last data abort's status and address) are kept as
 * written; c7 and c8 (cache and TLB operations) do nothing, there being no cache or TLB; c15 (the SA-110's test and
 * clock register) is accepted. There is no MMU behind them: the memory map is the kernel's, whatever c1 and c2 say. */
int arm_cp15(Arm *s, uint32_t ins) {
  if ((s->cpsr & 0x1F) == MODE_USR || (s->cpsr & 0x1F) == MODE_USR26) return 0;
  if ((ins >> 21) & 7) return 0;                        /* opcode_1 is 0 for every SA-110 register */
  uint32_t crn = (ins >> 16) & 15, rd = (ins >> 12) & 15, load = (ins >> 20) & 1;
  if (load) {
    uint32_t v;
    switch (crn) {
      case 0: v = ARM_MIDR; break;
      case 1: case 2: case 3: case 5: case 6: v = s->cp15[crn]; break;
      case 15: v = 0; break;
      default: return 0;
    }
    if (rd == 15) s->cpsr = (s->cpsr & 0x0FFFFFFFu) | (v & 0xF0000000u);
    else s->r[rd] = v;
    return 1;
  }
  uint32_t v = rd == 15 ? 0 : s->r[rd];
  switch (crn) {
    case 1: case 2: case 3: case 5: case 6: s->cp15[crn] = v; return 1;
    case 7: case 8: case 9: case 15: return 1;
    default: return 0;
  }
}

static int inited;

void arm_run(Arm *s) {
  if (!inited) { init_cond(); inited = 1; }
  jmp_buf jb, *outer = s->abort_jmp;
  uint32_t * const R = s->r;
  uint32_t pc;
  s->stop = 0;
  s->abort_jmp = &jb;
  if (setjmp(jb)) {
    /* An abort: the kernel turns it into an exception entry or an error, and we go on from wherever it says. */
    s->abort_jmp = &jb;
    kernel_exception(s, s->abort_kind, s->abort_pc, s->abort_addr);
    if (s->stop) { s->stop = 0; s->abort_jmp = outer; return; }
  }
  pc = R[15];
  /* budget counts down to the next poll; last is where it stood when s->count was last brought up to date (at a poll,
   * and before a SWI, a floating-point instruction or a fault, which may leave by longjmp), so the count is exact. */
  uint32_t budget = 1u << 18, last = budget;
  uint8_t *fpage = 0; uint32_t fbase = 1;   /* the page the PC is in */
  uint32_t moved = mem_moved;
  /* The translator (jit.c) is offered each taken branch's target at or above jlo. After a block that stopped at an
     instruction it does not translate, jdelta is the budget set aside so that the poll's test comes after that one
     instruction, where the target is offered again (nothing on the path when it is not used). */
  uint32_t jlo = jit_lo, jdelta = 0;
#ifdef JIT_CHECK
  if (jit_ref) { budget = last = jit_ref; jlo = ~0u; }
#endif
  /* (The start is offered by way of the poll's test, as after an instruction not translated: a jump into the loop
     from here would make it irreducible, which WebAssembly compiles to a far slower loop.) */
  if (__builtin_expect(pc >= jlo, 0)) { jdelta = budget - 1; budget = 1; last -= jdelta; }
  for (;;) {
    if (__builtin_expect(!--budget, 0)) {
      if (jdelta) { budget = jdelta + 1; last += jdelta; jdelta = 0; goto jit_probe; }
#ifdef JIT_CHECK
      if (jit_ref) { s->count += last - 1; R[15] = pc; s->stop = 0; s->abort_jmp = outer; return; }
#endif
      s->count += last; budget = last = 1u << 18;
      R[15] = pc;
      kernel_poll(s);
      if (s->stop) goto out;
      pc = R[15];
    }
    if (__builtin_expect(!fpage || ((pc ^ fbase) >> PAGE_SHIFT), 0)) {
      /* (Only where the page changes: the 32-bit library calling into 26-bit code always crosses pages.) */
      if (__builtin_expect((s->enter26_hi | s->svc26_hi) != 0, 0)) {
        uint32_t m = s->cpsr & 0x1F;
        if (m == MODE_USR && s->enter26_hi && pc - s->enter26_lo < s->enter26_hi - s->enter26_lo) {
          R[15] = pc; kernel_enter26(s); pc = R[15];
        } else if (m == MODE_USR && s->enter26_hi && pc >> 28 && !(pc & 0x0C000003u)
                   && (pc & PC26_MASK) - s->enter26_lo < s->enter26_hi - s->enter26_lo) {
          /* The library returning to the program through a 26-bit return address, flags and all (the stack
             extension's exit, through the program's frame): the flags are put back, as the program's own return
             would have. */
          arm_set_mode(s, MODE_USR26); arm_set_flags(s, pc); pc &= PC26_MASK;
        } else if ((m == MODE_SVC || m == MODE_IRQ) && (pc & PC26_MASK) - s->svc26_lo < s->svc26_hi - s->svc26_lo) {
          /* (a call, or the library returning through a 26-bit return address the module stacked, flags and all; or
             in the IRQ mode, the sound system calling a voice) */
          R[15] = pc; kernel_enter26(s); pc = R[15];
        } else if ((m == MODE_SVC26 || m == MODE_IRQ26) && s->svc26_hi && pc - s->svc26_lo >= s->svc26_hi - s->svc26_lo) {
          /* (perhaps a return to the 32-bit code that called the module, through the PC that code stacked) */
          R[15] = pc; kernel_leave26(s); pc = R[15];
        }
      }
      fbase = pc & ~(PAGE_SIZE - 1); fpage = mem_page[pc >> PAGE_SHIFT];
      if (!fpage) { fbase = 1; R[15] = pc + 8; s->count += last - budget; fault(s, 1, pc, pc); }
    }
    uint32_t ins; memcpy(&ins, fpage + OFF(pc), 4);
    uint32_t addr = pc;
#ifdef ARM_TRACE
    arm_trace_ring[arm_trace_pos++ & (ARM_TRACE_N - 1)] = pc;
#endif
    pc += 4;
    R[15] = pc + 4;
    if (__builtin_expect(!((cond_ok[ins >> 28] >> (s->cpsr >> 28)) & 1), 0)) {
      /* NV: never, as on the ARMs before v5 (an AIF header's BLNV is a no-op); no Thumb here. */
      continue;
    }
    uint32_t op = (ins >> 20) & 0xFF;
    switch (op >> 5) {
    case 0: case 1: {
      /* Data processing, multiplies, SWP, halfword transfers, MRS/MSR/BX/CLZ. */
      int imm = (op & 0x20) != 0;
      if (!imm && (ins & 0x90) == 0x90) {
        uint32_t sh = (ins >> 5) & 3;
        if (sh == 0) {
          if ((op & 0xFC) == 0x00) {           /* MUL, MLA */
            uint32_t rd = (ins >> 16) & 15, rn = (ins >> 12) & 15, rs = (ins >> 8) & 15, rm = ins & 15;
            uint32_t res = R[rm] * R[rs];
            if (op & 2) res += R[rn];
            R[rd] = res;
            if (op & 1) s->cpsr = (s->cpsr & ~(PSR_N | PSR_Z)) | NZ(res);
            if (rd == 15) { pc = arm_is26(s) ? res & PC26_MASK : res & ~3u; }
            continue;
          }
          if ((op & 0xF8) == 0x08) {           /* UMULL, UMLAL, SMULL, SMLAL */
            uint32_t hi = (ins >> 16) & 15, lo = (ins >> 12) & 15, rs = (ins >> 8) & 15, rm = ins & 15;
            uint64_t res;
            if (op & 4) res = (uint64_t)((int64_t)(int32_t)R[rm] * (int64_t)(int32_t)R[rs]);
            else res = (uint64_t)R[rm] * R[rs];
            if (op & 2) res += ((uint64_t)R[hi] << 32) | R[lo];
            R[lo] = (uint32_t)res; R[hi] = (uint32_t)(res >> 32);
            if (op & 1) s->cpsr = (s->cpsr & ~(PSR_N | PSR_Z)) | ((uint32_t)(res >> 32) & PSR_N) | (res ? 0 : PSR_Z);
            continue;
          }
          if ((op & 0xFB) == 0x10) {           /* SWP, SWPB */
            uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15, rm = ins & 15, a = R[rn];
            if (op & 4) { uint32_t t = ld8(s, a, addr); st8(s, a, R[rm], addr); R[rd] = t; }
            else { uint32_t t = ld32(s, a, addr); st32(s, a, R[rm], addr); R[rd] = t; }
            continue;
          }
          if ((op & 0xF8) == 0x18) {           /* LDREX, STREX (ARMv6): no other processor, so always succeed */
            uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15, rm = ins & 15;
            if (op & 1) R[rd] = ld32a(s, R[rn], addr);
            else { st32(s, R[rn], R[rm], addr); R[rd] = 0; }
            continue;
          }
          goto undef;
        }
        /* Halfword and signed transfers (and LDRD/STRD). */
        {
          uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
          uint32_t off = (op & 4) ? (((ins >> 4) & 0xF0) | (ins & 15)) : R[ins & 15];
          uint32_t base = R[rn];
          uint32_t a = (op & 8) ? base + off : base - off;
          uint32_t ea = (op & 0x10) ? a : base;
          if (op & 1) {
            uint32_t v;
            if (sh == 1) v = ld16(s, ea, addr);
            else if (sh == 2) v = (uint32_t)(int32_t)(int8_t)ld8(s, ea, addr);
            else v = (uint32_t)(int32_t)(int16_t)ld16(s, ea, addr);
            if (!(op & 0x10) || (op & 2)) R[rn] = a;
            R[rd] = v;
            if (rd == 15) pc = v & ~3u;
          } else {
            if (sh == 1) st16(s, ea, rd == 15 ? addr + 12 : R[rd], addr);
            else if (sh == 2) {                  /* LDRD */
              uint32_t v0 = ld32a(s, ea, addr), v1 = ld32a(s, ea + 4, addr);
              if (!(op & 0x10) || (op & 2)) R[rn] = a;
              R[rd & 14] = v0; R[(rd & 14) + 1] = v1;
              continue;
            } else {                              /* STRD */
              st32(s, ea, R[rd & 14], addr); st32(s, ea + 4, R[(rd & 14) + 1], addr);
            }
            if (!(op & 0x10) || (op & 2)) R[rn] = a;
          }
          continue;
        }
      }
      if ((op & 0x19) == 0x10) {
        /* TST, TEQ, CMP, CMN without S: the miscellaneous instructions. */
        if (imm) {
          if (op == 0x30 || op == 0x34) {        /* MOVW, MOVT (ARMv6T2) */
            uint32_t rd = (ins >> 12) & 15, v = ((ins >> 4) & 0xF000) | (ins & 0xFFF);
            R[rd] = op == 0x30 ? v : (R[rd] & 0xFFFF) | (v << 16);
            continue;
          }
          /* MSR immediate */
          uint32_t v = ror32(ins & 0xFF, ((ins >> 8) & 15) * 2), mask = 0;
          if (ins & (1 << 16)) { mask |= 0xFF; } if (ins & (1 << 17)) { mask |= 0xFF00; }
          if (ins & (1 << 18)) { mask |= 0xFF0000; } if (ins & (1 << 19)) { mask |= 0xFF000000u; }
          if (op & 4) { if (bank_of(s->cpsr)) s->spsr = (s->spsr & ~mask) | (v & mask); }
          else set_cpsr(s, v, mask);
          continue;
        }
        uint32_t low = (ins >> 4) & 15;
        if (low == 0) {
          if (op & 2) {                          /* MSR register */
            uint32_t v = R[ins & 15], mask = 0;
            if (ins & (1 << 16)) { mask |= 0xFF; } if (ins & (1 << 17)) { mask |= 0xFF00; }
            if (ins & (1 << 18)) { mask |= 0xFF0000; } if (ins & (1 << 19)) { mask |= 0xFF000000u; }
            if (op & 4) { if (bank_of(s->cpsr)) s->spsr = (s->spsr & ~mask) | (v & mask); }
            else set_cpsr(s, v, mask);
          } else {                               /* MRS */
            R[(ins >> 12) & 15] = (op & 4) ? s->spsr : s->cpsr;
          }
          continue;
        }
        if (op == 0x12 && (low == 1 || low == 3)) {  /* BX, BLX register */
          uint32_t t = R[ins & 15];
          if (t & 1) goto undef;                 /* Thumb is not supported */
          if (low == 3) R[14] = pc;
          pc = t & ~3u;
          if (__builtin_expect(pc >= jlo, 0)) goto jit_probe;
          continue;
        }
        if (op == 0x16 && low == 1) {            /* CLZ */
          uint32_t v = R[ins & 15];
          R[(ins >> 12) & 15] = v ? (uint32_t)__builtin_clz(v) : 32;
          continue;
        }
        if (op == 0x12 && low == 7) goto undef; /* BKPT */
        goto undef;
      }
      /* Data processing proper. */
      uint32_t opc = (op >> 1) & 15, S = op & 1;
      uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
      uint32_t c = (s->cpsr >> 29) & 1, sc = c, b;
      if (imm) {
        uint32_t rot = ((ins >> 8) & 15) * 2;
        b = ror32(ins & 0xFF, rot);
        if (rot) sc = b >> 31;
      } else if (!(ins & 0x10)) {
        uint32_t rm = ins & 15;
        uint32_t v = R[rm];
        if (rm == 15 && arm_is26(s)) v = arm_r15_26(s, v);
        b = shift_imm(v, (ins >> 5) & 3, (ins >> 7) & 31, c, &sc);
      } else {
        uint32_t rm = ins & 15;
        uint32_t v = rm == 15 ? addr + 12 : R[rm];
        if (rm == 15 && arm_is26(s)) v = arm_r15_26(s, v);
        b = shift_reg(v, (ins >> 5) & 3, R[(ins >> 8) & 15], c, &sc);
      }
      uint32_t a = rn == 15 && !imm && (ins & 0x10) ? addr + 12 : R[rn];
      if (rn == 15 && arm_is26(s)) a &= PC26_MASK;
      uint32_t res, nc = sc, nv = (s->cpsr >> 28) & 1;
      switch (opc) {
        case 0: case 8: res = a & b; break;
        case 1: case 9: res = a ^ b; break;
        case 2: case 10: res = a - b; nc = a >= b; nv = ((a ^ b) & (a ^ res)) >> 31; break;
        case 3: res = b - a; nc = b >= a; nv = ((b ^ a) & (b ^ res)) >> 31; break;
        case 4: case 11: { uint64_t r = (uint64_t)a + b; res = (uint32_t)r; nc = (uint32_t)(r >> 32); nv = (~(a ^ b) & (a ^ res)) >> 31; break; }
        case 5: { uint64_t r = (uint64_t)a + b + c; res = (uint32_t)r; nc = (uint32_t)(r >> 32); nv = (~(a ^ b) & (a ^ res)) >> 31; break; }
        case 6: { uint64_t r = (uint64_t)a + (uint32_t)~b + c; res = (uint32_t)r; nc = (uint32_t)(r >> 32); nv = ((a ^ b) & (a ^ res)) >> 31; break; }
        case 7: { uint64_t r = (uint64_t)b + (uint32_t)~a + c; res = (uint32_t)r; nc = (uint32_t)(r >> 32); nv = ((b ^ a) & (b ^ res)) >> 31; break; }
        case 12: res = a | b; break;
        case 13: res = b; break;
        case 14: res = a & ~b; break;
        default: res = ~b; break;
      }
      if (opc >= 8 && opc <= 11) {
        /* Comparisons: flags only; with Rd = 15 in a 26-bit mode, the PSR from the result (TEQP and friends). */
        if (rd == 15 && arm_is26(s)) { set_psr26(s, res); continue; }
        s->cpsr = (s->cpsr & 0x0FFFFFFFu) | NZ(res) | (nc << 29) | (nv << 28);
        continue;
      }
      if (rd == 15) {
        if (arm_is26(s)) pc = pc26(s, res, S);
        else {
          if (S && bank_of(s->cpsr)) { uint32_t sp = s->spsr; set_cpsr(s, sp, 0xFFFFFFFFu); }
          pc = res & ~3u;
          if (arm_is26(s)) pc &= PC26_MASK;
        }
        R[15] = pc;
        if (__builtin_expect(pc >= jlo, 0)) goto jit_probe;
        continue;
      }
      R[rd] = res;
      if (S) s->cpsr = (s->cpsr & 0x0FFFFFFFu) | NZ(res) | (nc << 29) | (nv << 28);
      continue;
    }
    case 2: case 3: {
      /* LDR, STR, LDRB, STRB. */
      if ((op & 0x20) && (ins & 0x10)) {
        /* The media instructions (ARMv6): the extends, REV, bit fields. */
        uint32_t rd = (ins >> 12) & 15, rm = ins & 15, rn = (ins >> 16) & 15;
        if ((op & 0xF8) == 0x68 && ((ins >> 4) & 0xF) == 7) {   /* SXTB/UXTB/SXTH/UXTH and the add forms */
          uint32_t v = ror32(R[rm], ((ins >> 10) & 3) * 8), r;
          switch (op & 7) {
            case 2: r = (uint32_t)(int32_t)(int8_t)v; break;
            case 3: r = (uint32_t)(int32_t)(int16_t)v; break;
            case 6: r = v & 0xFF; break;
            case 7: r = v & 0xFFFF; break;
            case 0: r = (uint32_t)(int32_t)(int8_t)v; r = ((r & 0xFFFF) | ((uint32_t)(int32_t)(int8_t)(v >> 16) << 16)); break;
            case 4: r = v & 0x00FF00FF; break;
            default: goto undef;
          }
          if (rn != 15) {
            if ((op & 7) == 0 || (op & 7) == 4) r = (((R[rn] & 0xFFFF) + (r & 0xFFFF)) & 0xFFFF) | (((R[rn] >> 16) + (r >> 16)) << 16);
            else r += R[rn];
          }
          R[rd] = r; continue;
        }
        if (op == 0x6B && ((ins >> 4) & 0xF) == 3) { R[rd] = __builtin_bswap32(R[rm]); continue; }   /* REV */
        if (op == 0x6B && ((ins >> 4) & 0xF) == 0xB) { uint32_t v = R[rm]; R[rd] = ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF); continue; } /* REV16 */
        if (op == 0x6F && ((ins >> 4) & 0xF) == 0xB) { R[rd] = (uint32_t)(int32_t)(int16_t)__builtin_bswap16((uint16_t)R[rm]); continue; } /* REVSH */
        if ((op & 0xFE) == 0x7A || (op & 0xFE) == 0x7E) {   /* SBFX, UBFX */
          if (((ins >> 4) & 7) != 5) goto undef;
          uint32_t lsb = (ins >> 7) & 31, w = ((ins >> 16) & 31) + 1;
          uint32_t v = R[rm] >> lsb;
          if (w < 32) { v &= (1u << w) - 1; if ((op & 0xFE) == 0x7A && (v >> (w - 1))) v |= ~0u << w; }
          R[rd] = v; continue;
        }
        if ((op & 0xFE) == 0x7C && ((ins >> 4) & 7) == 1) {  /* BFI, BFC */
          uint32_t lsb = (ins >> 7) & 31, msb = (ins >> 16) & 31;
          if (msb < lsb) goto undef;
          uint32_t mask = (msb - lsb == 31 ? ~0u : ((1u << (msb - lsb + 1)) - 1)) << lsb;
          uint32_t src = rm == 15 ? 0 : R[rm] << lsb;
          R[rd] = (R[rd] & ~mask) | (src & mask); continue;
        }
        goto undef;
      }
      uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
      uint32_t off;
      if (op & 0x20) {
        uint32_t rm = ins & 15, cy;
        off = shift_imm(R[rm], (ins >> 5) & 3, (ins >> 7) & 31, (s->cpsr >> 29) & 1, &cy);
      } else off = ins & 0xFFF;
      uint32_t base = R[rn];
      if (rn == 15 && arm_is26(s)) base &= PC26_MASK;
      uint32_t a = (op & 8) ? base + off : base - off;
      uint32_t ea = (op & 0x10) ? a : base;
      int wb = !(op & 0x10) || (op & 2);
      if (op & 1) {
        uint32_t v = (op & 4) ? ld8(s, ea, addr) : ld32(s, ea, addr);
        if (wb) R[rn] = a;
        if (rd == 15) { pc = arm_is26(s) ? pc26(s, v, 0) : v & ~3u; R[15] = pc; if (__builtin_expect(pc >= jlo, 0)) goto jit_probe; }
        else R[rd] = v;
      } else {
        uint32_t v = rd == 15 ? (arm_is26(s) ? arm_r15_26(s, addr + 12) : addr + 12) : R[rd];
        if (op & 4) st8(s, ea, v, addr); else st32(s, ea, v, addr);
        if (wb) R[rn] = a;
      }
      continue;
    }
    case 4: {
      /* LDM, STM. */
      uint32_t rn = (ins >> 16) & 15, list = ins & 0xFFFF;
      int n = __builtin_popcount(list);
      uint32_t base = R[rn], start, end;
      if (op & 8) { start = (op & 0x10) ? base + 4 : base; end = base + 4 * n; }
      else { start = (op & 0x10) ? base - 4 * n : base - 4 * n + 4; end = base - 4 * n; }
      int S = (op & 4) != 0, user = S && !((op & 1) && (list & 0x8000));
      uint32_t a = start;
      if (op & 1) {
        uint32_t oldmode = s->cpsr & 0x1F;
        if (user && bank_of(oldmode) | is_fiq(oldmode)) { s->ubank_from = oldmode; arm_set_mode(s, arm_is26(s) ? MODE_USR26 : MODE_USR); }
        /* The base is written back after the loads, so that an abort leaves it as it was (the base-restored model
           OS_PlatformFeatures gives); one that is in the list is loaded last, and the loaded value stands. */
        uint32_t vpc = 0;
        if (__builtin_expect(!(list & 0x7FFF & (1u << rn)), 1)) {
          for (int i = 0; i < 15; i++) if (list & (1u << i)) { R[i] = ld32a(s, a, addr); a += 4; }
          if (list & 0x8000) vpc = ld32a(s, a, addr);
          if (op & 2) R[rn] = end;
        } else {
          uint32_t vrn = 0;
          for (int i = 0; i < 15; i++) if (list & (1u << i)) { uint32_t v = ld32a(s, a, addr); if (i == (int)rn) vrn = v; else R[i] = v; a += 4; }
          if (list & 0x8000) vpc = ld32a(s, a, addr);
          R[rn] = vrn;
        }
        if (user) { arm_set_mode(s, oldmode); s->ubank_from = 0; }
        if (list & 0x8000) {
          uint32_t v = vpc;
          if (arm_is26(s)) pc = pc26(s, v, S);
          else { if (S && bank_of(s->cpsr)) { uint32_t sp = s->spsr; set_cpsr(s, sp, 0xFFFFFFFFu); } pc = v & ~3u; if (arm_is26(s)) pc &= PC26_MASK; }
          R[15] = pc;
          if (__builtin_expect(pc >= jlo, 0)) goto jit_probe;
        }
      } else {
        uint32_t oldmode = s->cpsr & 0x1F;
        if (S && (bank_of(oldmode) || is_fiq(oldmode))) { s->ubank_from = oldmode; arm_set_mode(s, arm_is26(s) ? MODE_USR26 : MODE_USR); }
        int first = 1;
        for (int i = 0; i < 16; i++) if (list & (1u << i)) {
          uint32_t v;
          /* A 26-bit program on the 32-bit library (enter26_hi set), or a 26-bit module (svc26_hi), stores its PC
             alone: what reads a stored PC then is the library, unwinding or extending the stack from the frames
             APCS-R code makes, and it takes the word for an address. */
          if (i == 15) v = arm_is26(s) && !((s->cpsr & 3) ? s->svc26_hi : s->enter26_hi) ? arm_r15_26(s, addr + 12) : addr + 12;
          else if (i == (int)rn && !first && (op & 2)) v = end;
          else v = R[i];
          st32(s, a, v, addr); a += 4; first = 0;
        }
        if (S) { arm_set_mode(s, oldmode); s->ubank_from = 0; }
        if (op & 2) R[rn] = end;
      }
      continue;
    }
    case 5: {
      /* B, BL. */
      int32_t off = (int32_t)(ins << 8) >> 6;
      if (op & 0x10) R[14] = arm_is26(s) ? arm_r15_26(s, pc) : pc;
      pc = addr + 8 + (uint32_t)off;
      if (arm_is26(s)) pc &= PC26_MASK;
      if (__builtin_expect(pc >= jlo, 0)) goto jit_probe;
      continue;
    }
    case 6: {
      /* Coprocessor data transfer: the FPA's LDF/STF (CP1) and LFM/SFM (CP2). */
      uint32_t cp = (ins >> 8) & 15;
      if (cp == 1 || cp == 2) {
        s->count += last - budget; last = budget;
        if (fpa_transfer(s, ins, addr)) continue;
      }
      goto undef;
    }
    default: {
      if (op & 0x10) {
        /* SWI */
        R[15] = pc;
        s->count += last - budget; last = budget;
        kernel_swi(s, ins & 0x00FFFFFF);
        pc = R[15];
        if (__builtin_expect(s->stop, 0)) goto out;
        if (__builtin_expect(mem_moved != moved, 0)) { moved = mem_moved; fpage = 0; }   /* (the screen's memory grown) */
        if (__builtin_expect(pc >= jlo, 0)) goto jit_probe;
        continue;
      }
      uint32_t cp = (ins >> 8) & 15;
      if (cp == 1) { s->count += last - budget; last = budget; if (fpa_operation(s, ins, addr)) continue; }
      if (cp == 15 && (ins & 0x10) && arm_cp15(s, ins)) continue;
      goto undef;
    }
    }
  undef:
    R[15] = addr + 8;
    s->count += last - budget;
    fault(s, 2, addr, addr);
  jit_probe:
    /* pc is a target the translator may have, or count towards translating: run what it has, from there. */
    if (jit_wanted(pc)) {
      s->count += last - budget; last = budget;
      R[15] = pc;
      uint32_t left = jit_enter(s, pc, budget);
      jlo = jit_lo;
      if (left != budget) {
        budget = left; pc = R[15]; fpage = 0;
        if (jit_exit == 2 && budget > 16) { jdelta = budget - 2; budget = 2; last -= jdelta; }
      }
    }
  }
out:
  s->count += last - budget;
  s->stop = 0;                 /* the stop is this run's: an outer one goes on */
  s->abort_jmp = outer;
}
