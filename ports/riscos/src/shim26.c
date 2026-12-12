/* The 26-bit shim: 26-bit (APCS-R) C programs on RISC OS 5's 32-bit SharedCLibrary.
 *
 * A program linked with the old stubs starts the library with SharedCLibrary_LibInitAPCS_R (SWI &80681), which
 * RISC OS 5's library refuses ("Application is not 32-bit compatible"). We answer that SWI ourselves:
 *  - the library is started as for an APCS-32 client (LibInitAPCS_32, &80683), on a copy of the program's stub
 *    description whose entry vectors are ours and twice the size, so the library has room for its LDR PC table and
 *    the routines' addresses after it; the program's static data areas are its own, so the library's statics and
 *    the client flags land where the program's stubs expect them;
 *  - each entry of the program's own vector becomes a SWI of ours (a veneer: &DE000 + n), so a call through the
 *    vector (BL printf) comes to the kernel, which notes the caller's return address, flags and mode on a shadow
 *    stack, switches a 26-bit caller to the 32-bit user mode (the library lies at &FC000000, out of a 26-bit PC's
 *    reach) and enters the routine with a return trap in R14; at the trap the flags and the mode are put back, as
 *    APCS-R's MOVS pc, lr would. The arguments, the stack and R0 to R3 pass untouched, so stacked arguments work.
 *  - from then on the task's handlers are entered in the 32-bit user mode (they are the library's).
 *
 * Callbacks the library makes into the program (main itself, qsort's comparison, atexit, signal handlers, the
 * event handlers RISC_OSLib calls) put the program back in the 26-bit user mode: the interpreter notices the
 * 32-bit user mode reaching the application space (kernel_enter26), and a call, whose return lies in the library
 * out of a 26-bit PC's reach, is given a return trap in R14 with the flags, as BL would have saved them, and noted
 * on the same shadow stack. So the program's code always runs as on a 26-bit machine: Norcroft's APCS-R code
 * counts on a call giving back the caller's flags (MOVS pc, lr), and a test made before a call is read after it.
 * A jump that is no call (a longjmp, whose R14 is the program's own) only changes the mode. A longjmp out of nested
 * calls leaves entries on the shadow stack; a return finds its own by the stack pointer (APCS keeps it across a
 * call), so stale entries are dropped then.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <string.h>

#define MAX_VENEERS 4096
static uint32_t target[MAX_VENEERS];
static uint8_t splits[MAX_VENEERS];          /* the stack-extension entries, after which the stack pointer has moved */
static int nveneers;

typedef struct { uint32_t ret, flags, mode, sp, split; } Frame;
static Frame shadow[512];
static int nshadow;

int shim26_active;

int shim26_is_veneer(uint32_t num) { return num >= VENEER_SWI_BASE && num < VENEER_SWI_BASE + MAX_VENEERS; }

void shim26_call(uint32_t num) {
  uint32_t k = num - VENEER_SWI_BASE;
  if (k >= (uint32_t)nveneers) {
    err_t e = mkerr(0x1E6, "SWI &%X not known", num);
    raise_error(e, cpu.r[15]);
  }
  Frame f;
  f.mode = cpu.cpsr & 0x1F;
  if (arm_is26(&cpu)) { f.ret = cpu.r[14] & PC26_MASK; f.flags = cpu.r[14] & 0xF0000000u; }
  else { f.ret = cpu.r[14]; f.flags = cpu.cpsr & 0xF0000000u; }
  f.sp = cpu.r[13]; f.split = splits[k];
  /* Frames deeper than this call's stack pointer are dead (a longjmp went past them). */
  while (nshadow && shadow[nshadow - 1].sp < f.sp) nshadow--;
  if (nshadow == (int)(sizeof shadow / sizeof *shadow)) { memmove(shadow, shadow + 1, sizeof shadow - sizeof *shadow); nshadow--; }
  shadow[nshadow++] = f;
  if (arm_is26(&cpu)) arm_set_mode(&cpu, (f.mode & 3) == 0 ? MODE_USR : MODE_SVC);
  cpu.r[14] = TRAP_ADDR(TRAP_VENEER_RET);
  cpu.r[15] = target[k];
}

void shim26_return(void) {
  uint32_t sp = cpu.r[13];
  /* The stack extension comes back on a new chunk of stack, its frame's stack pointer left behind on the old. */
  int split = nshadow && shadow[nshadow - 1].split;
  while (!split && nshadow && shadow[nshadow - 1].sp < sp) nshadow--;
  if (!nshadow || (!split && shadow[nshadow - 1].sp != sp)) {
    err_t e = mkerr(0x1E6, "Internal error: a library call from 26-bit code returned with its stack changed");
    raise_error(e, cpu.r[15]);
  }
  Frame f = shadow[--nshadow];
  arm_set_mode(&cpu, f.mode);
  arm_set_flags(&cpu, f.flags);
  cpu.r[15] = f.ret;
}

/* The 32-bit library entering the program's code (see the top): back to the 26-bit user mode, and a call's return
 * through the trap. */
void kernel_enter26(Arm *s) {
  uint32_t lr = s->r[14];
  arm_set_mode(s, MODE_USR26);                                    /* (the same registers as the 32-bit user mode) */
  if (lr & ~PC26_MASK & ~3u) {                                    /* beyond a 26-bit PC: a call from the library */
    Frame f = { lr, s->cpsr & 0xF0000000u, MODE_USR, s->r[13], 0 };
    while (nshadow && shadow[nshadow - 1].sp < f.sp) nshadow--;
    if (nshadow == (int)(sizeof shadow / sizeof *shadow)) { memmove(shadow, shadow + 1, sizeof shadow - sizeof *shadow); nshadow--; }
    shadow[nshadow++] = f;
    s->r[14] = arm_r15_26(s, TRAP_ADDR(TRAP_VENEER_RET));
  }
}

/* A new program, or none: the shim is off until it starts the library through LibInitAPCS_R. */
void shim26_reset(void) {
  shim26_active = 0; nveneers = 0; nshadow = 0;
  cpu.enter26_lo = cpu.enter26_hi = 0;
}

/* SharedCLibrary_LibInitAPCS_R, answered by starting the library as for APCS-32 on vectors of ours. */
err_t shim26_lib_init(void) {
  uint32_t desc = cpu.r[0];
  int nchunks = 0;
  while (nchunks < 16 && mem_rd32(desc + 20u * (uint32_t)nchunks) != 0xFFFFFFFFu) nchunks++;
  if (nchunks == 16) return mkerr(0x800E86, "Application is not 32-bit compatible (bad stub description)");
  uint32_t fake = heap_alloc(RMA_BASE, 20u * (uint32_t)nchunks + 4);
  uint32_t vec[16], n[16];
  for (int c = 0; c < nchunks; c++) {
    uint32_t d = desc + 20u * (uint32_t)c;
    uint32_t base = mem_rd32(d + 4), limit = mem_rd32(d + 8);
    n[c] = (limit - base) / 4;
    vec[c] = n[c] ? heap_alloc(RMA_BASE, 8 * n[c]) : 0;
    if (n[c] && !vec[c]) return mkerr(0x184, "Not enough room in the RMA for the 26-bit shim");
    mem_wr32(fake + 20u * (uint32_t)c, mem_rd32(d));
    mem_wr32(fake + 20u * (uint32_t)c + 4, vec[c]);
    mem_wr32(fake + 20u * (uint32_t)c + 8, vec[c] + 4 * n[c]);
    mem_wr32(fake + 20u * (uint32_t)c + 12, mem_rd32(d + 12));
    mem_wr32(fake + 20u * (uint32_t)c + 16, mem_rd32(d + 16));
  }
  mem_wr32(fake + 20u * (uint32_t)nchunks, 0xFFFFFFFFu);
  cpu.r[0] = fake;
  int found = 0;
  err_t e = module_swi(0x80683, &found);
  if (!found) return mkerr(0x1E6, "SharedCLibrary is not available");
  if (e) return e;
  uint32_t out0 = cpu.r[0];
  for (int c = 0; c < nchunks; c++) {
    uint32_t base = mem_rd32(desc + 20u * (uint32_t)c + 4);
    for (uint32_t i = 0; i < n[c]; i++) {
      if (nveneers == MAX_VENEERS) return mkerr(0x1E6, "Too many library entries for the 26-bit shim");
      target[nveneers] = mem_rd32(vec[c] + 4 * n[c] + 4 * i);
      /* (_kernel_stkovf_split_0frame and _kernel_stkovf_split in the kernel's chunk, and the C library's names for
         them, x$stack_overflow and x$stack_overflow_1) */
      uint32_t id = mem_rd32(desc + 20u * (uint32_t)c);
      splits[nveneers] = (id == 1 && (i == 27 || i == 28)) || (id == 2 && (i == 4 || i == 5));
      mem_wr32(base + 4 * i, 0xEF000000u | (VENEER_SWI_BASE + (uint32_t)nveneers));
      nveneers++;
    }
  }
  if (verbose) fprintf(stderr, "[riscos] 26-bit shim: %d library entries in %d chunks\n", nveneers, nchunks);
  cpu.r[0] = out0;
  /* The task's handlers are now the library's, which run in the 32-bit modes. */
  task_is26 = 0;
  shim26_active = 1;
  cpu.enter26_lo = APP_BASE; cpu.enter26_hi = RMA_BASE;
  return 0;
}
