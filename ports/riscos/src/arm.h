/* The ARM interpreter: ARMv4 in ARM state (with the ARMv5 to v7 additions real RISC OS programs use), the 26-bit
 * modes (R15 holding the PC and the PSR together), and the FPA floating-point instructions done natively.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_ARM_H
#define RISCOS_ARM_H

#include <stdint.h>
#include <setjmp.h>

/* Guest memory: a table of 1 MiB pages over the 4 GiB address space. A null entry is unmapped. */
#define PAGE_SHIFT 20
#define PAGE_SIZE (1u << PAGE_SHIFT)
extern uint8_t *mem_page[1u << (32 - PAGE_SHIFT)];
/* How many 4 KiB granules of each page hold translated code (jit.c's; 0 everywhere while it translates nothing). */
extern uint16_t mem_code[1u << (32 - PAGE_SHIFT)];
void mem_sync(uint32_t page);                       /* mem_page[page] changed: jit.c's tables follow */
/* The granules holding translated code, a bit each (jit.c's, there once mem_code is not 0), and the ring where the
 * interpreter's stores note those they write: the store goes ahead, and jit_enter looks at the granules again before
 * translated code next runs (more than JIT_RINGN noted: all of them). */
#define JIT_RINGN 256u
extern uint32_t *jit_gbits, jit_ring[JIT_RINGN], jit_nring;
#define JIT_NOTE(a) do { \
    if (__builtin_expect(mem_code[(a) >> PAGE_SHIFT] != 0, 0)) { \
      uint32_t g_ = (a) >> 12; \
      if (jit_gbits[g_ >> 5] >> (g_ & 31) & 1) jit_ring[jit_nring++ & (JIT_RINGN - 1)] = g_; \
    } \
  } while (0)
/* The kernel's own reads and writes of guest memory (mem_ptr, mem_write) where code is translated: the granules they
 * may change are looked at again before translated code next runs (jit.c). */
void mem_touch(uint32_t a, uint32_t n);
void mem_touch_write(uint32_t a, uint32_t n);   /* the kernel's writes, the ROM modules' range included */

/* Processor modes, as the PSR's low five bits. Below 0x10 are the 26-bit modes. */
enum { MODE_USR26 = 0x00, MODE_FIQ26 = 0x01, MODE_IRQ26 = 0x02, MODE_SVC26 = 0x03,
       MODE_USR = 0x10, MODE_FIQ = 0x11, MODE_IRQ = 0x12, MODE_SVC = 0x13, MODE_ABT = 0x17, MODE_UND = 0x1B, MODE_SYS = 0x1F };

#define PSR_N 0x80000000u
#define PSR_Z 0x40000000u
#define PSR_C 0x20000000u
#define PSR_V 0x10000000u
#define PSR_I 0x80u
#define PSR_F 0x40u
#define PC26_MASK 0x03FFFFFCu

/* The FPA's register file is kept as doubles: extended precision is approximated (the study's choice). */
typedef struct Arm {
  uint32_t r[16];        /* the current mode's view; r[15] is the next instruction's address + 4 while one runs */
  uint32_t cpsr;         /* flags, I, F and mode, in the 32-bit layout (also in a 26-bit mode) */
  uint32_t spsr;         /* the current mode's saved PSR */
  uint32_t bank_r13[6], bank_r14[6], bank_spsr[6]; /* usr/sys, svc, irq, fiq, abt, und */
  uint32_t fiq_r8[5], usr_r8[5];
  double f[8];
  uint32_t fpsr, fpcr;
  /* Run control. */
  volatile int stop;     /* set by a stop trap: the innermost arm_run returns */
  uint64_t count;        /* instructions retired */
  jmp_buf *abort_jmp;    /* where an abort unwinds to: the innermost arm_run */
  uint32_t abort_addr;   /* the address that faulted */
  int abort_kind;        /* 0 data, 1 prefetch, 2 undefined instruction, 3 address exception */
  uint32_t abort_pc;     /* the instruction that faulted */
  /* While enter26_hi is set: code in [enter26_lo, enter26_hi) reached in the 32-bit user mode is a 26-bit program's,
   * entered from the 32-bit library, and kernel_enter26 puts it back in the 26-bit user mode. */
  uint32_t enter26_lo, enter26_hi;
  /* While svc26_hi is set: code in [svc26_lo, svc26_hi) is 26-bit modules', and reached in the 32-bit SVC mode (the
   * library calling back into one) kernel_enter26 puts it in the 26-bit SVC mode. */
  uint32_t svc26_lo, svc26_hi;
  uint32_t cp15[16];     /* the system control coprocessor's registers that hold a value (arm_cp15) */
  uint32_t ubank_from;   /* the mode an LDM or STM of the user bank's registers left (an abort in it goes back to it) */
} Arm;

/* The processor's ID (CP15 c0): an SA-110, the StrongARM of a Risc PC. */
#ifndef ARM_MIDR
#define ARM_MIDR 0x4401A102u
#endif
/* CP15's control register as RISC OS 5's IOMD build leaves it on an SA-110: MMU, data cache, write buffer, the 32-bit
 * program and data spaces, late aborts, ROM protection, instruction cache; low processor vectors. */
#define ARM_CP15_CONTROL 0x0000127Du
/* An MRC or MCR to CP15: 1 if done, 0 if it is an undefined instruction. */
int arm_cp15(Arm *s, uint32_t ins);

/* What the kernel supplies to the interpreter. */
void kernel_swi(Arm *s, uint32_t number);           /* r[15] is the return address; may change it */
void kernel_exception(Arm *s, int kind, uint32_t pc, uint32_t addr); /* an abort or undefined instruction */
void kernel_poll(Arm *s);                           /* called every few hundred thousand instructions */
void kernel_enter26(Arm *s);                        /* r[15] is the address entered (see enter26_lo, svc26_lo); may change it */
void kernel_leave26(Arm *s);                        /* r[15] is where 26-bit module code went outside its range; may change it */

void arm_reset(Arm *s);
void arm_set_mode(Arm *s, uint32_t mode);           /* switches the banked registers */
uint32_t arm_get_psr(Arm *s);                       /* the full CPSR */
void arm_set_flags(Arm *s, uint32_t nzcv);          /* bits 31-28 */
static inline int arm_is26(Arm *s) { return !(s->cpsr & 0x10); }
/* R15 as a 26-bit program sees it: PC with the flags, I, F and mode. */
uint32_t arm_r15_26(Arm *s, uint32_t pc);
/* The PSR written from a 26-bit R15 value, as MOVS pc, LDM ^ with the PC and TEQP do (the flags; in a privileged mode
 * I, F and the mode too). */
void arm_psr26(Arm *s, uint32_t v);
/* Raises an abort (kind as in Arm.abort_kind, 4 a floating-point exception) from inside an instruction. */
__attribute__((noreturn)) void arm_fault(Arm *s, int kind, uint32_t pc, uint32_t addr);
/* Runs from s->r[15] (the address of the next instruction) until a stop trap. */
void arm_run(Arm *s);
#ifdef ARM_TRACE
#ifndef ARM_TRACE_N
#define ARM_TRACE_N 65536
#endif
extern uint32_t arm_trace_ring[ARM_TRACE_N]; extern unsigned arm_trace_pos;
#endif

/* Where memory is given when first touched (the kernel's: application space, the RMA, the screen...): the page that
 * holds a, mapped now if it lies in such a place, else null. Reached only where a page is missing: by mem_ptr, and by
 * the kernel for an abort, which then does the instruction again; so the interpreter's own path is as it was. */
uint8_t *mem_lazy(uint32_t a);
int mem_lazy_has(uint32_t a);                       /* whether mem_lazy would give a's page */
/* Counted up when a page's memory moves (the screen's, which is one block, grown): a fetch then looks its page up again. */
extern uint32_t mem_moved;

/* Memory, for the kernel. Return null when unmapped. */
static inline uint8_t *mem_ptr(uint32_t a) {
  if (__builtin_expect(mem_code[a >> PAGE_SHIFT] != 0, 0) && a < 0xFC000000u) mem_touch(a, 1);   /* (not the ROM modules' range: jit.c's mem_touch) */
  uint8_t *p = mem_page[a >> PAGE_SHIFT];
  if (__builtin_expect(!p, 0) && !(p = mem_lazy(a))) return 0;
  return p + (a & (PAGE_SIZE - 1));
}
void mem_map(uint32_t base, uint32_t size);         /* maps (zeroed) whole pages covering the range */
void mem_unmap(uint32_t base, uint32_t size);
int mem_mapped(uint32_t base, uint32_t size);
uint32_t mem_rd32(uint32_t a);                      /* 0 if unmapped */
void mem_wr32(uint32_t a, uint32_t v);
uint8_t mem_rd8(uint32_t a);
void mem_wr8(uint32_t a, uint8_t v);
/* Copies between host and guest; 0 when any byte is unmapped. */
int mem_read(void *dst, uint32_t a, uint32_t n);
int mem_write(uint32_t a, const void *src, uint32_t n);
/* A guest string up to a terminator (any control character, or only 0 when zero_only), copied into buf. */
int mem_str(char *buf, int size, uint32_t a, int zero_only);

#endif
