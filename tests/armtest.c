/* The ARM interpreter's instruction tests: short programs, encoded by hand, run from &8000 to a SWI OS_Exit, and the
 * registers, flags and memory they leave. Built natively with arm.c and fpa.c alone (test/riscos.test.ts runs it).
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "../ports/riscos/src/arm.h"
#include <stdio.h>
#include <string.h>

static Arm cpu;
static int exc_kind = -1;
static uint32_t exc_pc;

void kernel_swi(Arm *s, uint32_t n) { if ((n & ~0x20000u) == 0x11) s->stop = 1; }
void kernel_exception(Arm *s, int kind, uint32_t pc, uint32_t addr) { (void)addr; exc_kind = kind; exc_pc = pc; s->stop = 1; }
void kernel_poll(Arm *s) { (void)s; }
void kernel_enter26(Arm *s) { (void)s; }
void kernel_leave26(Arm *s) { (void)s; }
uint8_t *mem_lazy(uint32_t a) { (void)a; return 0; }      /* (no memory given when first touched here) */
int mem_lazy_has(uint32_t a) { (void)a; return 0; }

static int failures, checks;
static void check(const char *what, uint32_t got, uint32_t want) {
  checks++;
  if (got != want) { failures++; printf("FAIL %s: &%08X, wanted &%08X\n", what, got, want); }
}

static void run(const uint32_t *code, int n, uint32_t mode) {
  static int mapped;
  if (!mapped) { mem_map(0, 1u << 20); mapped = 1; }
  memset(mem_page[0], 0, 1u << 20);
  for (int i = 0; i < n; i++) mem_wr32(0x8000 + 4u * (uint32_t)i, code[i]);
  arm_reset(&cpu);
  arm_set_mode(&cpu, mode);
  exc_kind = -1;
  cpu.r[15] = 0x8000;
  arm_run(&cpu);
}
#define RUN(mode, ...) do { static const uint32_t c_[] = { __VA_ARGS__ }; run(c_, (int)(sizeof c_ / 4), mode); } while (0)
#define EXIT 0xEF000011u
#define FLAGS (arm_get_psr(&cpu) >> 28)

int main(void) {
  /* Data processing: flags from ADDS and SUBS, RRX, a shift by a register, multiplies, CLZ. */
  RUN(MODE_USR,
      0xE3E00000,  /* MVN r0, #0              r0 = &FFFFFFFF */
      0xE2901001,  /* ADDS r1, r0, #1         0, Z and C */
      0xE10F2000,  /* MRS r2, CPSR */
      0xE3A03102,  /* MOV r3, #&80000000 */
      0xE2534001,  /* SUBS r4, r3, #1         &7FFFFFFF, C and V */
      0xE10F5000,  /* MRS r5, CPSR */
      0xE1B06063,  /* MOVS r6, r3, RRX        C in: &C0000000, C out 0 */
      0xE3A07004,  /* MOV r7, #4 */
      0xE1A08717,  /* MOV r8, r7, LSL r7      64 */
      0xE0090797,  /* MUL r9, r7, r7          16 */
      0xE08BA090,  /* UMULL r10, r11, r0, r0  &FFFFFFFE00000001 */
      0xE16FCF17,  /* CLZ r12, r7             29 */
      EXIT);
  check("ADDS result", cpu.r[1], 0);
  check("ADDS flags", cpu.r[2] >> 28, 0x6);
  check("SUBS result", cpu.r[4], 0x7FFFFFFF);
  check("SUBS flags", cpu.r[5] >> 28, 0x3);
  check("RRX", cpu.r[6], 0xC0000000);
  check("RRX carry", FLAGS & 2, 0);
  check("LSL by register", cpu.r[8], 64);
  check("MUL", cpu.r[9], 16);
  check("UMULL low", cpu.r[10], 1);
  check("UMULL high", cpu.r[11], 0xFFFFFFFE);
  check("CLZ", cpu.r[12], 29);

  /* Loads and stores: writeback, bytes, halfwords, post-indexing, an unaligned word, LDM/STM, SWP. */
  RUN(MODE_USR,
      0xE3A00A09,  /* MOV r0, #&9000 */
      0xE3A01078,  /* MOV r1, #&78 */
      0xE3811C56,  /* ORR r1, r1, #&5600 */
      0xE3811834,  /* ORR r1, r1, #&340000 */
      0xE3811412,  /* ORR r1, r1, #&12000000  r1 = &12345678 */
      0xE5A01004,  /* STR r1, [r0, #4]!       r0 = &9004 */
      0xE5D02000,  /* LDRB r2, [r0] */
      0xE1D030B2,  /* LDRH r3, [r0, #2] */
      0xE4105004,  /* LDR r5, [r0], #-4       r0 = &9000 */
      0xE5906005,  /* LDR r6, [r0, #5]        rotated */
      0xE3A0DA0A,  /* MOV sp, #&A000 */
      0xE92D0006,  /* STMDB sp!, {r1, r2} */
      0xE8BD0180,  /* LDMIA sp!, {r7, r8} */
      0xE1009091,  /* SWP r9, r1, [r0] */
      0xE590A000,  /* LDR r10, [r0] */
      EXIT);
  check("STR writeback", cpu.r[0], 0x9000);
  check("LDRB", cpu.r[2], 0x78);
  check("LDRH", cpu.r[3], 0x1234);
  check("LDR post-indexed", cpu.r[5], 0x12345678);
  check("LDR unaligned", cpu.r[6], 0x78123456);
  check("LDM r7", cpu.r[7], 0x12345678);
  check("LDM r8", cpu.r[8], 0x78);
  check("LDM writeback", cpu.r[13], 0xA000);
  check("SWP old", cpu.r[9], 0);
  check("SWP new", cpu.r[10], 0x12345678);

  /* Conditions and branches. */
  RUN(MODE_USR,
      0xE3A00001,  /* MOV r0, #1 */
      0xE3500001,  /* CMP r0, #1 */
      0x13A01005,  /* MOVNE r1, #5 */
      0x03A02006,  /* MOVEQ r2, #6 */
      0xEA000000,  /* B +8 */
      0xE3A03007,  /* MOV r3, #7 (skipped) */
      0xE3A04008,  /* MOV r4, #8 */
      0xEB000000,  /* BL +8 */
      EXIT,
      0xE1A0500E,  /* MOV r5, lr */
      0xE1A0F00E,  /* MOV pc, lr */
      EXIT);
  check("MOVNE", cpu.r[1], 0);
  check("MOVEQ", cpu.r[2], 6);
  check("B", cpu.r[3], 0);
  check("after B", cpu.r[4], 8);
  check("BL link", cpu.r[5], 0x8020);

  /* 26-bit: BL keeps the flags in R14, and MOVS pc, lr puts them back. */
  RUN(MODE_USR26,
      0xE3B00000,  /* MOVS r0, #0             Z */
      0xEB000000,  /* BL &800C */
      EXIT,
      0xE1A0100E,  /* MOV r1, lr */
      0xE3B02001,  /* MOVS r2, #1             Z clear */
      0xE1B0F00E,  /* MOVS pc, lr             Z again */
      EXIT);
  check("26-bit link", cpu.r[1], 0x4C008008);   /* Z, I and F (as reset leaves them), the address */
  check("26-bit flags restored", FLAGS, 0x4);
  check("26-bit mode kept", arm_get_psr(&cpu) & 0x1F, MODE_USR26);

  /* FPA: FLT, MUF and DVF by constants, FIX in three rounding modes, CMF, STFD. */
  RUN(MODE_USR,
      0xE3A01003,  /* MOV r1, #3 */
      0xEE001190,  /* FLTD f0, r1 */
      0xEE10118A,  /* MUFD f1, f0, #2         6 */
      0xEE102171,  /* FIXZ r2, f1 */
      0xEE41218C,  /* DVFD f2, f1, #4         1.5 */
      0xEE103112,  /* FIX r3, f2              2 (to nearest even) */
      0xEE104152,  /* FIXM r4, f2             1 */
      0xEE105132,  /* FIXP r5, f2             2 */
      0xEE92F119,  /* CMF f2, #1 */
      0xE10F6000,  /* MRS r6, CPSR */
      0xE3A07A09,  /* MOV r7, #&9000 */
      0xED872100,  /* STFS f2, [r7] */
      0xE5978000,  /* LDR r8, [r7] */
      0xED87A100,  /* STFD f2, [r7] */
      0xE5979000,  /* LDR r9, [r7] */
      EXIT);
  check("FLT/MUF/FIXZ", cpu.r[2], 6);
  check("FIX nearest", cpu.r[3], 2);
  check("FIXM", cpu.r[4], 1);
  check("FIXP", cpu.r[5], 2);
  check("CMF greater", cpu.r[6] >> 28, 0x2);
  check("STFS", cpu.r[8], 0x3FC00000);
  check("STFD high word first", cpu.r[9], 0x3FF80000);

  /* An undefined instruction is reported where it is. */
  RUN(MODE_USR, 0xE3A00001, 0xE7F000F0, EXIT);
  check("undefined instruction", (uint32_t)exc_kind, 2);
  check("undefined instruction's address", exc_pc, 0x8004);

  /* A data abort: a load from unmapped memory. */
  RUN(MODE_USR, 0xE3A00440, 0xE5901000, EXIT);  /* MOV r0, #&40000000; LDR r1, [r0] */
  check("data abort", (uint32_t)exc_kind, 0);
  check("data abort's address", exc_pc, 0x8004);
  /* An LDM that aborts leaves its base as it was (base-restored aborts, as OS_PlatformFeatures says). */
  RUN(MODE_USR, 0xE3A00440, 0xE8B00006, EXIT);  /* MOV r0, #&40000000; LDMIA r0!, {r1, r2} */
  check("LDM abort", (uint32_t)exc_kind, 0);
  check("LDM abort's base restored", cpu.r[0], 0x40000000);

  /* CP15 in a privileged mode: the processor's ID, a fault register kept as written, the control register as reset
   * leaves it. In a user mode it is an undefined instruction. */
  RUN(MODE_SVC,
      0xEE100F10,  /* MRC p15, 0, r0, c0, c0, 0 */
      0xE3A01A01,  /* MOV r1, #&1000 */
      0xEE061F10,  /* MCR p15, 0, r1, c6, c0, 0 */
      0xEE162F10,  /* MRC p15, 0, r2, c6, c0, 0 */
      0xEE113F10,  /* MRC p15, 0, r3, c1, c0, 0 */
      EXIT);
  check("CP15 ID", cpu.r[0], ARM_MIDR);
  check("CP15 FAR", cpu.r[2], 0x1000);
  check("CP15 control", cpu.r[3], ARM_CP15_CONTROL);
  RUN(MODE_USR, 0xEE100F10, EXIT);
  check("CP15 from user mode", (uint32_t)exc_kind, 2);

  if (failures) { printf("%d of %d failed\n", failures, checks); return 1; }
  printf("all %d passed\n", checks);
  return 0;
}
