/* The thin RISC OS kernel: SWI dispatch, errors and the environment handlers, calls into ARM code, exceptions,
 * and the kernel's own SWIs (OS_Byte, OS_Word, OS_GetEnv, OS_Exit, OS_ChangeEnvironment, the conversions...).
 * Written for OSSys from the Programmer's Reference Manuals; RISC OS 5's kernel sources (Apache-2.0) were read
 * for the exact behaviour of a few calls.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "screen.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>

Arm cpu;
EnvHandler env[ENV_COUNT];
uint32_t app_end = APP_END;
char env_cmdline[1024];
int verbose;
int task_is26;                       /* the task runs in the 26-bit modes */

/* Whether the personality runs 26-bit programs itself: so by default. With the system variable RISCOS$26Bit set to
 * Off it does as RISC OS 5 does (a program runs in the 32-bit modes, and the C library refuses an APCS-R one), which
 * leaves 26-bit programs to an emulator the user has loaded. */
int own26(void) {
  const char *v = vars_get("RISCOS$26Bit", 0);
  return !(v && !strcasecmp(v, "Off"));
}
int oneshot;                         /* started with a command: exit when it ends */
int started_by_wimp;                 /* started by another task's Wimp_StartTask */
char start_command[1024], task_rerun[1024];
int in_desktop;
const char *start_app;

/* The error that ends a command run alone: on the task's output, or, for a task another started with Wimp_StartTask
 * (an applet's !Install run by its application, an application's !Run), in an error box, as RISC OS's Wimp reports
 * an error that ends such a task. */
static void oneshot_error(err_t e) {
  if (taskwin_on) { taskwin_error(errmsg(e)); return; }         /* (in a task window: where its output goes) */
  if (started_by_wimp) {
    cpu.r[0] = e; cpu.r[1] = 1; cpu.r[2] = 0;
    if (!swi_call(0x600DFu)) return;                            /* XWimp_ReportError */
  }
  fprintf(stderr, "%s\n", errmsg(e));
}
static uint8_t start_time[5];
static uint8_t osbyte_vars[256];

/* Where the kernel's buffers lie in guest memory. */
#define ERRRING   (KBUF_BASE + 0x0000)   /* 8 x 256 bytes */
#define ERRBUF    (KBUF_BASE + 0x0800)   /* the default error handler's buffer */
#define CBBUF     (KBUF_BASE + 0x0A00)
#define EXCDUMP   (KBUF_BASE + 0x0C00)
#define ENVSTR    (KBUF_BASE + 0x1000)   /* OS_GetEnv's command line */
#define STARTTIME (KBUF_BASE + 0x1400)
#define SCRATCH   (KBUF_BASE + 0x2000)   /* 8 KiB for answers */

/* ------------------------------------------------------------------------------------------------ errors */

err_t mkerr(uint32_t number, const char *fmt, ...) {
  static int next;
  uint32_t a = ERRRING + 256u * (uint32_t)(next++ & 7);
  char msg[248];
  va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
  mem_wr32(a, number);
  mem_write(a + 4, msg, (uint32_t)strlen(msg) + 1);
  return a;
}
const char *errmsg(err_t e) {
  static char buf[256];
  mem_str(buf, sizeof buf, e + 4, 1);
  return buf;
}

/* ------------------------------------------------------------------------------------------------ time */

uint32_t monotonic_cs(void) {
  static struct timespec t0; static int have;
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  if (!have) { t0 = t; have = 1; }
  return (uint32_t)((t.tv_sec - t0.tv_sec) * 100 + (t.tv_nsec - t0.tv_nsec) / 10000000);
}
void time_5byte(uint8_t out[5]) {
  struct timeval tv; gettimeofday(&tv, 0);
  /* 1900 to 1970 is 2208988800 seconds. */
  uint64_t cs = ((uint64_t)tv.tv_sec + 2208988800ull) * 100 + (uint64_t)tv.tv_usec / 10000;
  for (int i = 0; i < 5; i++) out[i] = (uint8_t)(cs >> (8 * i));
}

/* ------------------------------------------------------------------------------------------------ handlers */

void env_defaults(void) {
  memset(env, 0, sizeof env);
  env[ENV_MEMLIMIT].handler = app_end;
  env[ENV_UNDEF].handler = TRAP_ADDR(TRAP_UNDEF);
  env[ENV_PABORT].handler = TRAP_ADDR(TRAP_PABORT);
  env[ENV_DABORT].handler = TRAP_ADDR(TRAP_DABORT);
  env[ENV_ADDREX].handler = TRAP_ADDR(TRAP_ADDREX);
  env[ENV_ERROR] = (EnvHandler){ TRAP_ADDR(TRAP_ERROR), 0, ERRBUF };
  env[ENV_CALLBACK] = (EnvHandler){ TRAP_ADDR(TRAP_CALLBACK), 0, CBBUF };
  env[ENV_BREAK] = (EnvHandler){ TRAP_ADDR(TRAP_BREAK), 0, CBBUF };
  env[ENV_ESCAPE].handler = TRAP_ADDR(TRAP_ESCAPE);
  env[ENV_EVENT].handler = TRAP_ADDR(TRAP_EVENT);
  env[ENV_EXIT].handler = TRAP_ADDR(TRAP_EXIT);
  env[ENV_UNUSEDSWI].handler = TRAP_ADDR(TRAP_UNUSEDSWI);
  env[ENV_EXCDUMP].handler = EXCDUMP;
  env[ENV_APPSPACE].handler = app_end;
  env[ENV_UPCALL].handler = TRAP_ADDR(TRAP_UPCALL);
}
static EnvHandler env_default(int n) {
  EnvHandler save[ENV_COUNT]; memcpy(save, env, sizeof env);
  env_defaults(); EnvHandler d = env[n];
  memcpy(env, save, sizeof env);
  return d;
}

/* ------------------------------------------------------------------------------------------------ control flow */

enum { TOP_START = 0, TOP_RUN = 1, TOP_SUPERVISOR = 2 };
static jmp_buf top_jb;
static int top_status, top_by_exit;

static void reset_stacks(void) {
  uint32_t mode = cpu.cpsr & 0x1F;
  arm_set_mode(&cpu, MODE_SVC); cpu.r[13] = SVC_STACK_TOP;
  arm_set_mode(&cpu, MODE_UND); cpu.r[13] = UND_STACK_TOP;
  arm_set_mode(&cpu, MODE_ABT); cpu.r[13] = ABT_STACK_TOP;
  arm_set_mode(&cpu, MODE_IRQ); cpu.r[13] = IRQ_STACK_TOP;
  arm_set_mode(&cpu, mode);
}

int arm_depth;

void enter_user(uint32_t pc, uint32_t mode) {
  arm_depth = 0;
  reset_stacks();
  arm_set_mode(&cpu, mode);
  cpu.cpsr &= ~(PSR_I | PSR_F);
  cpu.r[14] = KEXIT;
  cpu.r[15] = pc;
  cpu.abort_jmp = 0;
  longjmp(top_jb, TOP_RUN);
}

__attribute__((noreturn)) static void to_supervisor(int status) {
  arm_depth = 0;
  top_status = status;
  cpu.abort_jmp = 0;
  longjmp(top_jb, TOP_SUPERVISOR);
}

static uint32_t user_mode(void) { return task_is26 ? MODE_USR26 : MODE_USR; }

void raise_error(err_t e, uint32_t pc) {
  /* Copy first: the error may lie in the buffer it is copied to. */
  uint8_t blk[256]; memset(blk, 0, sizeof blk);
  mem_read(blk, e, 4); mem_str((char *)blk + 4, 252, e + 4, 1);
  uint32_t buf = env[ENV_ERROR].buffer;
  mem_wr32(buf, pc);
  mem_write(buf + 4, blk, 256 - 4);
  cpu.r[0] = env[ENV_ERROR].r12;
  enter_user(env[ENV_ERROR].handler, user_mode());
}

uint32_t call_arm(uint32_t addr, uint32_t mode) {
  uint32_t saved_pc = cpu.r[15], saved_mode = cpu.cpsr & 0x1F;
  /* A 26-bit module's code, or a 26-bit task's own, is entered in the 26-bit SVC (or IRQ) mode, its return address
   * carrying the flags. */
  int m26 = (mode == MODE_SVC || mode == MODE_IRQ) && is_code26(addr);
  arm_set_mode(&cpu, m26 ? mode & ~0x10u : mode);
  uint32_t saved_r14 = cpu.r[14];
  cpu.r[14] = m26 ? arm_r15_26(&cpu, TRAP_ADDR(TRAP_RETURN)) : TRAP_ADDR(TRAP_RETURN);
  cpu.r[15] = addr;
  arm_depth++;
  arm_run(&cpu);
  arm_depth--;
  uint32_t psr = cpu.cpsr;
  cpu.r[14] = saved_r14;
  arm_set_mode(&cpu, saved_mode);
  cpu.r[15] = saved_pc;
  return psr;
}

/* Callbacks added by OS_AddCallBack, run when a SWI returns to a user mode. */
static struct { uint32_t addr, r12; } callbacks[32];
static int ncallbacks;

static void run_callbacks(void) {
  while (ncallbacks) {
    uint32_t a = callbacks[0].addr, w = callbacks[0].r12;
    memmove(callbacks, callbacks + 1, sizeof callbacks[0] * (size_t)--ncallbacks);
    uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs); uint32_t flags = cpu.cpsr & 0xF0000000u;
    cpu.r[12] = w;
    call_arm(a, MODE_SVC);
    memcpy(cpu.r, regs, sizeof regs); arm_set_flags(&cpu, flags);
  }
}

/* ------------------------------------------------------------------------------------------------ processor vectors */

/* The processor vectors (OS_ClaimProcessorVector): 0 branch through zero, 1 undefined instruction, 2 SWI, 3 prefetch
 * abort, 4 data abort, 5 address exception, 6 IRQ. Each holds the routine the exception enters; the kernel's own
 * are trampolines into the C below. While a vector holds the kernel's routine its exception is handled in C as it
 * always was; once a module claims it, the exception is taken as the processor takes it (procvec_enter), into the
 * claimant, which may pass it on to the routine it replaced. */
static uint32_t procvec[PROCVECS];

static uint32_t procvec_default(int v) { return TRAP_ADDR(TRAP_PV_BRANCH0 + v); }
static void procvec_reset(void) { for (int v = 0; v < PROCVECS; v++) procvec[v] = procvec_default(v); }
static int procvec_claimed(int v) { return procvec[v] != procvec_default(v); }

/* Takes an exception as the processor does in its 32-bit configuration (also from a 26-bit mode): the exception's
 * mode, its R14 the return address, its SPSR the CPSR of the interrupted code, IRQs disabled, and the PC the
 * vector's routine. */
static void procvec_enter(int v, uint32_t mode, uint32_t lr) {
  uint32_t old = cpu.cpsr;
  arm_set_mode(&cpu, mode);
  cpu.spsr = old;
  cpu.r[14] = lr;
  cpu.cpsr |= PSR_I;
  cpu.r[15] = procvec[v];
}

/* OS_ClaimProcessorVector: R0 the vector, bit 8 set to claim (R1 the routine; R1 out the one replaced) or clear to
 * release (R2 the routine that must be there now, R1 the one to put back). */
static err_t os_claim_processor_vector(void) {
  uint32_t v = cpu.r[0] & 0xFF;
  if (v >= PROCVECS) return mkerr(0x1E7, "Bad vector number");
  if (cpu.r[0] & 0x100) { uint32_t old = procvec[v]; procvec[v] = cpu.r[1]; cpu.r[1] = old; return 0; }
  if (procvec[v] != cpu.r[2]) return mkerr(0x1A1, "Bad vector release");
  procvec[v] = cpu.r[1];
  return 0;
}

static void exception_default(Arm *s, int kind, uint32_t pc, uint32_t addr);
static void swi_dispatch(Arm *s, uint32_t n);

/* The kernel's routine on a vector, reached when a claimant passes the exception on: the state is as the exception
 * left it (the exception's mode, R14, SPSR), and the kernel handles it as it would have unclaimed. */
static void procvec_default_routine(int v) {
  uint32_t lr = cpu.r[14], spsr = cpu.spsr;
  uint32_t r14 = arm_is26(&cpu) ? lr & PC26_MASK : lr;
  /* Back in the interrupted mode, as the kernel's handlers see a caller. */
  uint32_t flags = spsr & 0xF00000FFu;
  arm_set_mode(&cpu, spsr & 0x1F);
  cpu.cpsr = (cpu.cpsr & ~0xF00000FFu) | flags;
  switch (v) {
    case 2: {                                      /* SWI: the number from the instruction before the return address */
      cpu.r[15] = r14;
      swi_dispatch(&cpu, mem_rd32(r14 - 4) & 0x00FFFFFFu);
      return;
    }
    case 4: exception_default(&cpu, 0, r14 - 8, cpu.cp15[6]); return;
    case 3: exception_default(&cpu, 1, r14 - 4, r14 - 4); return;
    case 1: exception_default(&cpu, 2, r14 - 4, r14 - 4); return;
    default: exception_default(&cpu, 3, r14 - 4, r14 - 4); return;
  }
}

/* ------------------------------------------------------------------------------------------------ the SWI entry */

static int vec_claimed;

static void trap(uint32_t n) {
  switch (n) {
    case TRAP_RETURN: cpu.stop = 1; return;
    case TRAP_VENEER_RET: shim26_return(); return;
    case TRAP_HLINE: screen_entry(); return;
    case TRAP_VEC_PASS: vec_claimed = 0; cpu.stop = 1; return;
    case TRAP_VEC_CLAIM: vec_claimed = 1; cpu.stop = 1; return;
    case TRAP_PV_BRANCH0:
      /* Reached at address 0, a branch through zero: to the vector's claimant, else RISC OS's error. */
      if (cpu.r[15] == 4) {
        if (procvec_claimed(0)) { cpu.r[15] = procvec[0]; return; }
        raise_error(mkerr(0x80000005u, "Internal error: branch through zero"), 0);
      }
      /* fall through */
    case TRAP_PV_UNDEF: case TRAP_PV_SWI: case TRAP_PV_PABORT: case TRAP_PV_DABORT:
    case TRAP_PV_ADDREX: case TRAP_PV_IRQ:
      procvec_default_routine((int)(n - TRAP_PV_BRANCH0)); return;
    case TRAP_ESCAPE: case TRAP_EVENT: case TRAP_UPCALL: case TRAP_CALLBACK:
      cpu.r[15] = cpu.r[14] & (arm_is26(&cpu) ? PC26_MASK : ~3u); return;
    case TRAP_ERROR: {
      /* The default error handler: report the error from its buffer and go back to the supervisor. */
      uint32_t buf = ERRBUF; char msg[256];
      mem_str(msg, sizeof msg, buf + 8, 1);
      vdu_flush();
      uint32_t num = mem_rd32(buf + 4);
      if (verbose) fprintf(stderr, "[riscos] error &%X at &%08X\n", num, mem_rd32(buf));
      obey_abandon(0);
      if (oneshot) { fflush(stdout); oneshot_error(buf + 4); to_supervisor(1); }
      for (const char *p = msg; *p; p++) vdu_wrch((uint8_t)*p);
      vdu_wrch(10); vdu_wrch(13);
      to_supervisor(1);
    }
    case TRAP_EXIT: {
      const char *rc = vars_get("Sys$ReturnCode", 0);
      top_by_exit = 1;
      to_supervisor(rc ? atoi(rc) : 0);
    }
    default: {
      err_t e = mkerr(0x1E6, "Internal error: no handler (trap %u)", n);
      raise_error(e, cpu.r[15]);
    }
  }
}

void kernel_swi(Arm *s, uint32_t n) {
  uint32_t num = n & ~0x20000u;
  if (num >= TRAP_SWI_BASE && num < TRAP_SWI_BASE + TRAP_COUNT) { trap(num - TRAP_SWI_BASE); return; }
  if (num - HAL_SWI_BASE < 32u) { hal_call(num - HAL_SWI_BASE); return; }
  if (shim26_is_veneer(num)) { shim26_call(num); return; }
  /* A claimed SWI vector: the SWI is taken as an exception, into the claimant. */
  if (procvec_claimed(2)) { procvec_enter(2, MODE_SVC, s->r[15]); return; }
  swi_dispatch(s, n);
}

/* A SWI handled by the kernel, from the caller's state (registers in s->r, r[15] the return address). */
static void swi_dispatch(Arm *s, uint32_t n) {
  uint32_t ret = s->r[15];
  uint32_t mode = s->cpsr & 0x1F;
  if (verbose > 1) { char b[64]; fprintf(stderr, "[swi] %s r0=%08X r1=%08X r2=%08X r3=%08X @%08X\n", swi_name(n, b, sizeof b), s->r[0], s->r[1], s->r[2], s->r[3], ret - 4);
    if (verbose > 2) fprintf(stderr, "      &%X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X r12=%08X r13=%08X r14=%08X psr=%08X\n", n, s->r[4], s->r[5], s->r[6], s->r[7], s->r[8], s->r[9], s->r[10], s->r[11], s->r[12], s->r[13], s->r[14], s->cpsr); }
  err_t e = swi_call(n);
  if (e) {
    s->r[0] = e; s->cpsr |= PSR_V;
    if (verbose > 1) { char b[64]; fprintf(stderr, "[swi] %s -> error &%X %s\n", swi_name(n, b, sizeof b), mem_rd32(e), errmsg(e)); }
    if (!(n & 0x20000)) raise_error(e, ret);
  } else s->cpsr &= ~PSR_V;
  if (ncallbacks && (mode == MODE_USR || mode == MODE_USR26)) run_callbacks();
}

/* ------------------------------------------------------------------------------------------------ exceptions */

static const char *fp_names[] = { "invalid operation", "division by zero", "overflow", "underflow", "inexact operation" };
static const uint32_t fp_numbers[] = { 0, 2, 1, 3, 4 };

/* A store into VIDC20 (nothing is mapped there): STR of a word or STM, given to the screen word by word and finished as
 * the processor would, writeback and all, so that the program goes on after it. 0 for anything else. */
static int vidc20_store(Arm *s, uint32_t pc) {
  uint32_t ins = mem_rd32(pc), *R = s->r, rn = (ins >> 16) & 15;
  if ((ins & 0x0C500000u) == 0x04000000u) {                           /* STR (a word) */
    uint32_t rd = (ins >> 12) & 15, off = ins & 0xFFF;
    if (ins & 0x02000000u) { if (ins & 0x70) return 0; off = R[ins & 15] << ((ins >> 7) & 31); }   /* (LSL alone) */
    if (rd == 15 || rn == 15) return 0;
    vidc20_write(R[rd]);
    uint32_t a = (ins & 0x00800000u) ? R[rn] + off : R[rn] - off;
    if (!(ins & 0x01000000u) || (ins & 0x00200000u)) R[rn] = a;
  } else if ((ins & 0x0E500000u) == 0x08000000u) {                    /* STM, not the user bank's */
    uint32_t list = ins & 0xFFFF, n = (uint32_t)__builtin_popcount(list);
    if ((list & 0x8000) || rn == 15) return 0;
    for (int i = 0; i < 15; i++) if (list >> i & 1) vidc20_write(R[i]);
    if (ins & 0x00200000u) R[rn] = (ins & 0x00800000u) ? R[rn] + 4 * n : R[rn] - 4 * n;
  } else return 0;
  R[15] = pc + 4;
  return 1;
}

void kernel_exception(Arm *s, int kind, uint32_t pc, uint32_t addr) {
  /* A page given memory when first touched: the instruction is done again now that it is there. Any that aborts is
   * done so again safely (a load or store writes its base back after the transfer, an LDM keeps the base it loads till
   * last); one moving the user bank's registers had left its mode for the user mode, and goes back to it. */
  if ((kind == 0 || kind == 1) && mem_lazy(addr)) {
    uint32_t ins = mem_rd32(pc);
    if (kind == 0 && (ins & 0x0E400000u) == 0x08400000u && s->ubank_from) { arm_set_mode(s, s->ubank_from); s->ubank_from = 0; }
    s->r[15] = pc;
    return;
  }
  if (kind == 0 && addr - VIDC20_BASE < 0x100000u && vidc20_store(s, pc)) return;
  /* A claimed processor vector: the exception goes to its claimant, as the processor would send it. A data abort's
   * status and address are in CP15's fault registers, as the MMU leaves them (a section translation fault: there is
   * nothing mapped there). */
  int v = kind == 0 ? 4 : kind == 1 ? 3 : kind == 2 ? 1 : kind == 3 ? 5 : -1;
  if (v >= 0 && procvec_claimed(v)) {
    if (kind == 0) { s->cp15[5] = 0x5; s->cp15[6] = addr; }
    procvec_enter(v, kind == 2 ? MODE_UND : MODE_ABT, kind == 0 ? pc + 8 : pc + 4);
    return;
  }
  exception_default(s, kind, pc, addr);
}

static void exception_default(Arm *s, int kind, uint32_t pc, uint32_t addr) {
  /* The registers at the time, for handlers that read them (the C library's). */
  uint32_t dump = env[ENV_EXCDUMP].handler;
  for (int i = 0; i < 15; i++) mem_wr32(dump + 4u * (uint32_t)i, s->r[i]);
  mem_wr32(dump + 60, pc + 8);
  if (kind == 4) {
    err_t e = mkerr(0x80000200u + fp_numbers[addr], "Floating point exception: %s", fp_names[addr]);
    raise_error(e, pc + 4);
  }
  int envn = kind == 0 ? ENV_DABORT : kind == 1 ? ENV_PABORT : kind == 2 ? ENV_UNDEF : ENV_ADDREX;
  uint32_t h = env[envn].handler;
  if (h == env_default(envn).handler || !h) {
    err_t e;
    if (kind == 0) e = mkerr(0x80000002u, "Internal error: abort on data transfer at &%08X", pc);
    else if (kind == 1) e = mkerr(0x80000001u, "Internal error: abort on instruction fetch at &%08X", pc);
    else if (kind == 2) e = mkerr(0x80000000u, "Internal error: undefined instruction at &%08X", pc);
    else e = mkerr(0x80000003u, "Internal error: address exception at &%08X", pc);
    if (verbose) {
      fprintf(stderr, "[riscos] %s (address &%08X), mode %02X\n", errmsg(e), addr, s->cpsr & 0x1F);
      for (int i = 0; i < 16; i++) fprintf(stderr, "  r%-2d=%08X%s", i, s->r[i], i % 4 == 3 ? "\n" : "");
      for (uint32_t a = pc - 32; a <= pc + 8; a += 4) fprintf(stderr, "  %08X: %08X%s\n", a, mem_rd32(a), a == pc ? " <" : "");
#ifdef ARM_TRACE
      /* The jumps that led here: each instruction not at the one before's address + 4. */
      fprintf(stderr, "  came by:");
      for (unsigned i = arm_trace_pos - (ARM_TRACE_N - 1), prev = 0; i != arm_trace_pos; i++) {
        uint32_t a = arm_trace_ring[i & (ARM_TRACE_N - 1)];
        if (prev && a != prev + 4) fprintf(stderr, " %08X>%08X", prev, a);
        prev = a;
      }
      fprintf(stderr, "\n  last:");
      for (unsigned i = arm_trace_pos - 16; i != arm_trace_pos; i++) fprintf(stderr, " %08X", arm_trace_ring[i & (ARM_TRACE_N - 1)]);
      fprintf(stderr, "\n");
#endif
    }
    raise_error(e, pc + 4);
  }
  /* An application's handler: enter it as the processor would, in the exception's mode. */
  uint32_t old = s->cpsr;
  uint32_t mode = kind == 2 ? MODE_UND : MODE_ABT;
  if (arm_is26(s)) mode = MODE_SVC26;
  arm_set_mode(s, mode);
  s->spsr = old;
  s->r[14] = (kind == 0 ? pc + 8 : pc + 4);
  if (mode == MODE_SVC26) s->r[14] = arm_r15_26(s, s->r[14]) ;
  s->cpsr |= PSR_I;
  s->r[15] = h;
}

volatile int escape_pending;
int escape_enabled = 1;
static int escape_flag;

/* The escape handler told the condition's new state, R11 &40 set (or &FF, by OS_Byte 125) or 0 cleared, as RISC OS's
 * kernel tells it whenever the condition is set, cleared or acknowledged: a program keeping its own flag from it (BASIC)
 * would otherwise go on seeing an Escape it has already reported. */
static void escape_handler(uint32_t r11) {
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs); uint32_t flags = cpu.cpsr & 0xF0000000u;
  cpu.r[11] = r11; cpu.r[12] = env[ENV_ESCAPE].r12;
  call_arm(env[ENV_ESCAPE].handler, MODE_SVC);
  memcpy(cpu.r, regs, sizeof regs); arm_set_flags(&cpu, flags);
}

static void escape_event(void) {
  escape_pending = 0;
  if (!escape_enabled) return;
  escape_flag = 1;
  escape_handler(0x40);
}

void kernel_note_escape(void) { escape_event(); }

/* The 100 Hz ticker, the vertical sync and the keyboard, as RISC OS's interrupts give them: TickerV's claimants once a
 * centisecond (each centisecond gone by, up to ten at once), and while OS_Byte 14 has them enabled EventV with event 4
 * at 60 Hz and with event 11 as each key or mouse button goes down (R1 1) or comes up (R1 0), R2 its low-level key
 * number; in the IRQ mode, as an interrupt calls them. Made at safe points, as the sound's interrupt is: interrupts
 * enabled, not inside a routine of ours. Only once a program has claimed TickerV or enabled one of the events
 * (async_wanted); otherwise one test. */
static int vector_call(uint32_t vec, uint32_t mode, err_t (*dflt)(void *), void *arg);
static int async_wanted, ticker_claimed, in_async;
static uint32_t events_on, ticked_cs;
static uint64_t vsync_us;
static void async_update(void) {
  if (!ticker_claimed) ticked_cs = monotonic_cs();                 /* (counted from the first claim) */
  ticker_claimed = vector_has_claimants(0x1C);
  key_transitions_wanted = events_on >> 11 & 1;
  async_wanted = ticker_claimed || (events_on & (1u << 4 | 1u << 11));
}
/* Internal key numbers (INKEY's) to the low-level ones the key transition event gives; bit 7 marks a number given. */
#define L(n) (0x80 | (n))
static const uint8_t low_level[128] = {
  [3] = L(0x4C), [4] = L(0x3B), [5] = L(0x5E), [6] = L(0x58), [7] = L(0x61), [8] = L(0x60), [9] = L(0x70),
  [10] = L(0x71), [11] = L(0x72), [16] = L(0x27), [17] = L(0x13), [18] = L(0x14), [19] = L(0x15), [20] = L(0x04),
  [21] = L(0x18), [22] = L(0x07), [23] = L(0x1B), [25] = L(0x62), [26] = L(0x4A), [27] = L(0x37), [28] = L(0x0B),
  [29] = L(0x0C), [30] = L(0x0A), [31] = L(0x0E), [32] = L(0x0D), [33] = L(0x28), [34] = L(0x29), [35] = L(0x2B),
  [36] = L(0x17), [37] = L(0x2E), [38] = L(0x19), [39] = L(0x1A), [41] = L(0x63), [42] = L(0x38), [43] = L(0x39),
  [44] = L(0x0F), [45] = L(0x10), [47] = L(0x1E), [48] = L(0x11), [49] = L(0x12), [50] = L(0x3E), [51] = L(0x2A),
  [52] = L(0x16), [53] = L(0x2D), [54] = L(0x2F), [55] = L(0x30), [56] = L(0x31), [57] = L(0x59), [58] = L(0x4B),
  [59] = L(0x3A), [60] = L(0x67), [61] = L(0x1F), [62] = L(0x20), [63] = L(0x21), [64] = L(0x5D), [65] = L(0x3C),
  [66] = L(0x4F), [67] = L(0x3F), [68] = L(0x2C), [69] = L(0x42), [70] = L(0x43), [73] = L(0x47), [74] = L(0x23),
  [76] = L(0x66), [77] = L(0x22), [78] = L(0x36), [79] = L(0x46), [81] = L(0x3D), [82] = L(0x50), [83] = L(0x40),
  [84] = L(0x41), [85] = L(0x53), [86] = L(0x44), [87] = L(0x45), [88] = L(0x32), [89] = L(0x34), [91] = L(0x24),
  [93] = L(0x1C), [96] = L(0x26), [97] = L(0x4E), [98] = L(0x5F), [99] = L(0x51), [100] = L(0x52), [101] = L(0x54),
  [102] = L(0x55), [103] = L(0x56), [104] = L(0x57), [105] = L(0x35), [106] = L(0x65), [107] = L(0x5A),
  [108] = L(0x5C), [112] = L(0x00), [113] = L(0x01), [114] = L(0x02), [115] = L(0x03), [116] = L(0x05),
  [117] = L(0x06), [118] = L(0x08), [119] = L(0x09), [120] = L(0x33), [121] = L(0x64), [122] = L(0x48),
  [123] = L(0x49), [124] = L(0x5B) };
#undef L
static void kernel_async(void) {
  uint32_t mode = cpu.cpsr & 0x1F;
  if (in_async || (cpu.cpsr & PSR_I) || arm_depth) return;
  if (mode != MODE_USR && mode != MODE_SVC && mode != MODE_SYS && mode != MODE_USR26 && mode != MODE_SVC26) return;
  uint32_t cs = monotonic_cs(), ticks = ticker_claimed ? cs - ticked_cs : 0;
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  uint64_t us = (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
  int frame = (events_on >> 4 & 1) && us - vsync_us >= 16667, key = key_transition_take();
  if (!ticks && !frame && key < 0) return;
  if (ticks > 10) ticks = 10;
  ticked_cs = cs;
  if (frame) vsync_us = us;
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
  uint32_t psr = cpu.cpsr;
  in_async = 1;
  cpu.cpsr |= PSR_I;
  for (uint32_t i = 0; i < ticks; i++) vector_call(0x1C, MODE_IRQ, 0, 0);
  if (frame) { cpu.r[0] = 4; vector_call(0x10, MODE_IRQ, 0, 0); }
  for (; key >= 0; key = key_transition_take())
    if ((low_level[key & 127] & 0x80) && (events_on >> 11 & 1)) {
      cpu.r[0] = 11; cpu.r[1] = (uint32_t)key >> 7; cpu.r[2] = low_level[key & 127] & 0x7Fu;
      vector_call(0x10, MODE_IRQ, 0, 0);
    }
  in_async = 0;
  arm_set_mode(&cpu, psr & 0x1F);
  memcpy(cpu.r, regs, sizeof regs);
  cpu.cpsr = psr;
}

void kernel_poll(Arm *s) {
  (void)s;
  if (async_wanted) kernel_async();
  /* With the screen up: show what was drawn, and hear the keyboard (Escape, INKEY's scans), every 20 ms or so. */
  if (screen_on) {
    static uint32_t last;
    uint32_t now = monotonic_cs();
    if (now - last >= 2) { last = now; screen_present(0); win_poll(0); }
  }
  if (taskwin_on) taskwin_poll();
  if (escape_pending) escape_event();
  if (sound_live) sound_pump(0);
}

/* ------------------------------------------------------------------------------------------------ OS_Byte, OS_Word */

/* CMOS RAM as RISC OS 5 resets it, where it matters to a module run here: the font cache (FontSize &86, 64 pages
 * of 4K; FontMax &C8 to &CB, stored as the kernel's table has them); the sound (SoundCMOS &94: speaker on, loudness 7,
 * voice 1). */
static uint8_t cmos[256] = { [0x86] = 64, [0x94] = 0xF0, [0xC8] = 64, [0xCA] = 36 ^ 12, [0xCB] = 36 ^ 24, [0xCC] = 16 };

static err_t os_byte(void) {
  uint32_t a = cpu.r[0] & 0xFF, x = cpu.r[1], y = cpu.r[2];
  int handled; err_t se = screen_osbyte(a, x & 0xFF, y & 0xFF, &handled);
  if (handled) return se;
  switch (a) {
    case 0:
      if (x == 0) return mkerr(0xF7, "RISC OS 5.30 (OSSys)");
      cpu.r[1] = 6; return 0;
    case 13: case 14: {                                   /* disable, enable an event: R1 says whether it was on */
      uint32_t bit = x < 32 ? 1u << x : 0;
      cpu.r[1] = (events_on & bit) ? 1 : 0;
      if (a == 14) events_on |= bit; else events_on &= ~bit;
      async_update(); return 0;
    }
    case 106: cpu.r[1] = (uint32_t)pointer_select((int)x); return 0;   /* the pointer's shape chosen (wimp.c) */
    case 4: case 9: case 10: case 11: case 12: case 15: case 21: case 19: case 112: case 113:
    case 114: case 118: case 120: case 138: case 153: case 202: case 225: case 226: case 227: case 228:
      cpu.r[1] = 0; return 0;
    case 70: cpu.r[1] = x == 127 || x == 1 ? 1 : 0; return 0;  /* the country: the UK's (1), the only one present */
    case 145: {                                           /* a byte from a buffer: only the keyboard's has any */
      int c = x == 0 && !wimp_task_active() ? vdu_rdch(0) : -1;
      if (c < 0) { cpu.cpsr |= PSR_C; return 0; }           /* empty */
      cpu.r[2] = (uint32_t)c; cpu.cpsr &= ~PSR_C; return 0;
    }
    case 124: escape_flag = 0; escape_handler(0); return 0;
    case 125: escape_flag = 1; escape_handler(0xFF); return 0;
    case 126: { int was = escape_flag; escape_flag = 0; escape_handler(0); cpu.r[1] = was ? 0xFF : 0; return 0; }
    case 127: {                                           /* end of file on a handle: OS_Args 5 */
      uint32_t r0 = cpu.r[0], r2 = cpu.r[2];
      cpu.r[0] = 5; cpu.r[1] = x;
      err_t e = swi_files(0x09);
      uint32_t eof = cpu.r[2];
      cpu.r[0] = r0; cpu.r[2] = r2; cpu.r[1] = eof ? 0xFF : 0;
      return e;
    }
    case 129: {
      if ((y & 0x80) && (x & 0xFF) == 0) { cpu.r[1] = 0xAA; cpu.r[2] = 0; return 0; }       /* INKEY(-256): RISC OS 5 */
      if (y >= 0x80) { cpu.r[1] = 0; cpu.r[2] = 0; return 0; }                    /* a key scan: none pressed */
      if (wimp_task_active()) { cpu.r[1] = 0xFF; cpu.r[2] = 0xFF; cpu.cpsr |= PSR_C; return 0; }   /* typed ahead: nothing */
      vdu_flush();
      int c = vdu_rdch((int)((y << 8) | (x & 0xFF)));
      if (c < 0) { cpu.r[1] = 0xFF; cpu.r[2] = 0xFF; cpu.cpsr |= PSR_C; return 0; }
      if (c == 27 && escape_enabled) { escape_flag = 1; cpu.r[1] = 27; cpu.r[2] = 0x1B; cpu.cpsr |= PSR_C; return 0; }
      cpu.r[1] = (uint32_t)c; cpu.r[2] = 0; cpu.cpsr &= ~PSR_C; return 0;
    }
    case 130: cpu.r[1] = 0xFF; cpu.r[2] = 0xFF; return 0;    /* high word of user addresses */
    case 131: cpu.r[1] = 0; cpu.r[2] = 0; return 0;          /* OSHWM */
    case 132: { uint32_t t = app_end; cpu.r[1] = t & 0xFF; cpu.r[2] = (t >> 8) & 0xFF; return 0; }
    case 133: cpu.r[1] = 0; cpu.r[2] = 0x80; return 0;
    case 134: { int px, py; vdu_pos(&px, &py); cpu.r[1] = (uint32_t)px; cpu.r[2] = (uint32_t)py; return 0; }
    case 135: cpu.r[1] = 0; cpu.r[2] = 28; return 0;         /* the character at the cursor, and the mode */
    case 160: cpu.r[1] = 0; cpu.r[2] = 0; return 0;
    case 161: cpu.r[2] = cmos[x & 0xFF]; return 0;            /* CMOS RAM: a task's own, from RISC OS 5's defaults */
    case 162: cmos[x & 0xFF] = (uint8_t)y; return 0;
    case 200: case 229: {
      uint32_t old = osbyte_vars[a];
      osbyte_vars[a] = (uint8_t)((old & y) ^ x);
      if (a == 229) escape_enabled = osbyte_vars[a] == 0;
      cpu.r[1] = old; cpu.r[2] = osbyte_vars[a + 1]; return 0;
    }
    case 218: cpu.r[1] = vdu_queue_byte(x, y); cpu.r[2] = 0; return 0;
    case 220: cpu.r[1] = 27; return 0;
    default:
      if (a >= 166) {
        uint32_t old = osbyte_vars[a];
        osbyte_vars[a] = (uint8_t)((old & y) ^ x);
        cpu.r[1] = old; cpu.r[2] = osbyte_vars[(a + 1) & 0xFF]; return 0;
      }
      return 0;
  }
}

static uint8_t clock_base[5];      /* OS_Word 2's TIME origin */
static uint32_t clock_mono;

static err_t os_word(void) {
  uint32_t a = cpu.r[0] & 0xFF, b = cpu.r[1];
  int handled; err_t se = screen_osword(a, b, &handled);
  if (handled) return se;
  switch (a) {
    case 0: {                                         /* read a line, old style */
      uint32_t buf = mem_rd32(b); uint32_t max = mem_rd8(b + 4);
      cpu.r[0] = buf; cpu.r[1] = max; cpu.r[2] = mem_rd8(b + 5); cpu.r[3] = mem_rd8(b + 6);
      err_t e = swi_call(0x0E);
      return e;
    }
    case 1: {                                         /* read TIME */
      uint64_t base = 0; for (int i = 0; i < 5; i++) base |= (uint64_t)clock_base[i] << (8 * i);
      uint64_t t = base + (monotonic_cs() - clock_mono);
      for (int i = 0; i < 5; i++) mem_wr8(b + (uint32_t)i, (uint8_t)(t >> (8 * i)));
      return 0;
    }
    case 2: for (int i = 0; i < 5; i++) clock_base[i] = mem_rd8(b + (uint32_t)i); clock_mono = monotonic_cs(); return 0;
    case 14: {
      uint32_t r = mem_rd8(b);
      if (r == 0) {                                   /* the date as a string: "Wed,08 Dec 2026.15:42:24" */
        time_t t = time(0); struct tm tm; localtime_r(&t, &tm);
        char s[32]; strftime(s, sizeof s, "%a,%d %b %Y.%H:%M:%S", &tm);
        mem_write(b, s, (uint32_t)strlen(s)); mem_wr8(b + (uint32_t)strlen(s), 13);
        return 0;
      }
      if (r == 3) { uint8_t t[5]; time_5byte(t); mem_write(b, t, 5); return 0; }
      if (r == 1 || r == 2) { /* BCD forms: rare */ uint8_t z[7] = { 0 }; mem_write(b, z, 7); return 0; }
      return 0;
    }
    case 7: {                                         /* SOUND: Sound_ControlPacked with the block's two words */
      uint32_t w[2] = { 0, 0 };
      for (uint32_t i = 0; i < 8; i++) w[i / 4] |= (uint32_t)mem_rd8(b + i) << (8 * (i & 3));
      cpu.r[0] = w[0]; cpu.r[1] = w[1];
      return swi_call(0x40186u);
    }
    case 15: return 0;                                /* setting the clock is refused quietly */
    case 10: { uint8_t z[8] = { 0 }; mem_write(b + 1, z, 8); return 0; }   /* character definitions */
    case 11: { mem_wr32(b + 1, 0); return 0; }
    case 21:                                          /* the pointer: 0 defines a shape (wimp.c), the rest not yet */
      if (mem_rd8(b) == 0) {
        uint32_t data = 0; for (int i = 0; i < 4; i++) data |= (uint32_t)mem_rd8(b + 6 + (uint32_t)i) << (8 * i);
        pointer_program(mem_rd8(b + 1), data, mem_rd8(b + 2), mem_rd8(b + 3), mem_rd8(b + 4), mem_rd8(b + 5));
      }
      return 0;
    default: return 0;
  }
}

/* ------------------------------------------------------------------------------------------------ conversions */

static err_t put_answer(const char *s) {
  uint32_t buf = cpu.r[1], size = cpu.r[2];
  uint32_t n = (uint32_t)strlen(s);
  if (n + 1 > size) return mkerr(0x1E4, "Buffer overflow");
  mem_write(buf, s, n + 1);
  cpu.r[0] = buf; cpu.r[1] = buf + n; cpu.r[2] = size - n;
  return 0;
}

static err_t convert(uint32_t n) {
  char s[64]; uint32_t v = cpu.r[0];
  switch (n) {
    case 0xD0: snprintf(s, sizeof s, "%01X", v & 0xF); break;
    case 0xD1: snprintf(s, sizeof s, "%02X", v & 0xFF); break;
    case 0xD2: snprintf(s, sizeof s, "%04X", v & 0xFFFF); break;
    case 0xD3: snprintf(s, sizeof s, "%06X", v & 0xFFFFFF); break;
    case 0xD4: snprintf(s, sizeof s, "%08X", v); break;
    case 0xD5: snprintf(s, sizeof s, "%u", v & 0xFF); break;
    case 0xD6: snprintf(s, sizeof s, "%u", v & 0xFFFF); break;
    case 0xD7: snprintf(s, sizeof s, "%u", v & 0xFFFFFF); break;
    case 0xD8: snprintf(s, sizeof s, "%u", v); break;
    case 0xD9: snprintf(s, sizeof s, "%d", (int8_t)v); break;
    case 0xDA: snprintf(s, sizeof s, "%d", (int16_t)v); break;
    case 0xDB: snprintf(s, sizeof s, "%d", ((int32_t)(v << 8)) >> 8); break;
    case 0xDC: snprintf(s, sizeof s, "%d", (int32_t)v); break;
    case 0xDD: case 0xDE: case 0xDF: case 0xE0: {
      int bits = (int)(n - 0xDC) * 8; for (int i = 0; i < bits; i++) s[i] = (char)('0' + ((v >> (bits - 1 - i)) & 1)); s[bits] = 0; break;
    }
    case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: case 0xE6: case 0xE7: case 0xE8: {
      int sz = (int)((n - 0xE1) & 3) + 1; int sign = n >= 0xE5;
      uint64_t mag; int neg = 0;
      if (sign) { int32_t sv = (int32_t)(v << (32 - 8 * sz)) >> (32 - 8 * sz); neg = sv < 0; mag = (uint64_t)(neg ? -(int64_t)sv : sv); }
      else mag = sz == 4 ? v : v & ((1u << (8 * sz)) - 1);
      char d[32]; snprintf(d, sizeof d, "%llu", (unsigned long long)mag);
      int len = (int)strlen(d), o = 0; if (neg) s[o++] = '-';
      for (int i = 0; i < len; i++) { s[o++] = d[i]; if ((len - 1 - i) % 3 == 0 && i != len - 1) s[o++] = ' '; }
      s[o] = 0; break;
    }
    case 0xEB: case 0xEC: {
      const char *u = "bytes"; uint32_t q = v;
      if (q >= 4096) { q /= 1024; u = "Kbytes"; if (q >= 4096) { q /= 1024; u = "Mbytes"; } }
      if (n == 0xEB) snprintf(s, sizeof s, "%4u %s", q, u); else snprintf(s, sizeof s, "%u %s", q, u);
      if (q == 1 && !strcmp(u, "bytes")) snprintf(s, sizeof s, n == 0xEB ? "%4u byte " : "%u byte", q);
      break;
    }
    case 0xE9: case 0xEA: snprintf(s, sizeof s, "%u.%u", mem_rd32(v + 4), mem_rd32(v)); break;
    default: return mkerr(0x1E6, "SWI &%X not known", n);
  }
  return put_answer(s);
}

/* OS_ConvertStandardDateAndTime / OS_ConvertDateAndTime: a five-byte time through a format. */
static err_t convert_time(int standard) {
  uint8_t t[5]; mem_read(t, cpu.r[0], 5);
  uint64_t cs = 0; for (int i = 0; i < 5; i++) cs |= (uint64_t)t[i] << (8 * i);
  time_t secs = (time_t)(cs / 100) - (time_t)2208988800ll;
  struct tm tm; localtime_r(&secs, &tm);
  char fmt[256];
  if (standard) { const char *f = vars_get("Sys$DateFormat", 0); snprintf(fmt, sizeof fmt, "%s", f ? f : "%24:%mi:%se %dy-%m3-%ce%yr"); }
  else mem_str(fmt, sizeof fmt, cpu.r[3], 0);
  char out[256]; int o = 0;
  static const char *days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
  static const char *months[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
  for (const char *p = fmt; *p && o < 200; p++) {
    if (*p != '%') { out[o++] = *p; continue; }
    char a = (char)tolower(p[1]), b2 = p[1] ? (char)tolower(p[2]) : 0;
    char tmp[32]; tmp[0] = 0;
    if (a == 'z') { p++; continue; }
    if (a == 'c' && b2 == 's') snprintf(tmp, sizeof tmp, "%02d", (int)(cs % 100));
    else if (a == 's' && b2 == 'e') snprintf(tmp, sizeof tmp, "%02d", tm.tm_sec);
    else if (a == 'm' && b2 == 'i') snprintf(tmp, sizeof tmp, "%02d", tm.tm_min);
    else if (a == '1' && b2 == '2') snprintf(tmp, sizeof tmp, "%02d", tm.tm_hour % 12 ? tm.tm_hour % 12 : 12);
    else if (a == '2' && b2 == '4') snprintf(tmp, sizeof tmp, "%02d", tm.tm_hour);
    else if (a == 'a' && b2 == 'm') snprintf(tmp, sizeof tmp, "%s", tm.tm_hour < 12 ? "am" : "pm");
    else if (a == 'p' && b2 == 'm') snprintf(tmp, sizeof tmp, "%s", tm.tm_hour < 12 ? "am" : "pm");
    else if (a == 'w' && b2 == 'e') snprintf(tmp, sizeof tmp, "%s", days[tm.tm_wday]);
    else if (a == 'w' && b2 == '3') snprintf(tmp, sizeof tmp, "%.3s", days[tm.tm_wday]);
    else if (a == 'w' && b2 == 'n') snprintf(tmp, sizeof tmp, "%d", tm.tm_wday + 1);
    else if (a == 'd' && b2 == 'y') snprintf(tmp, sizeof tmp, "%02d", tm.tm_mday);
    else if (a == 's' && b2 == 't') { int d = tm.tm_mday; snprintf(tmp, sizeof tmp, "%s", (d % 10 == 1 && d != 11) ? "st" : (d % 10 == 2 && d != 12) ? "nd" : (d % 10 == 3 && d != 13) ? "rd" : "th"); }
    else if (a == 'm' && b2 == 'o') snprintf(tmp, sizeof tmp, "%s", months[tm.tm_mon]);
    else if (a == 'm' && b2 == '3') snprintf(tmp, sizeof tmp, "%.3s", months[tm.tm_mon]);
    else if (a == 'm' && b2 == 'n') snprintf(tmp, sizeof tmp, "%02d", tm.tm_mon + 1);
    else if (a == 'c' && b2 == 'e') snprintf(tmp, sizeof tmp, "%02d", (tm.tm_year + 1900) / 100);
    else if (a == 'y' && b2 == 'r') snprintf(tmp, sizeof tmp, "%02d", tm.tm_year % 100);
    else if (a == 'w' && b2 == 'k') snprintf(tmp, sizeof tmp, "%02d", tm.tm_yday / 7 + 1);
    else if (a == 'd' && b2 == 'n') snprintf(tmp, sizeof tmp, "%03d", tm.tm_yday + 1);
    else if (a == '0') { out[o++] = 0; break; }
    else if (a == '%') { out[o++] = '%'; p++; continue; }
    else { out[o++] = '%'; continue; }
    /* Upper-case words when the format's letters are. */
    if (isupper((unsigned char)p[1])) for (char *q = tmp; *q; q++) *q = (char)toupper((unsigned char)*q);
    for (char *q = tmp; *q && o < 250; q++) out[o++] = *q;
    p += 2;
  }
  out[o] = 0;
  return put_answer(out);
}

/* ------------------------------------------------------------------------------------------------ the rest */

static err_t os_read_unsigned(void) {
  uint32_t flags = cpu.r[0], p = cpu.r[1];
  int base = (int)(flags & 0x7F); if (base < 2 || base > 36) base = 10;
  char s[64]; mem_str(s, sizeof s, p, 1);
  const char *q = s;
  while (*q == ' ') q++;                               /* (leading spaces skipped, as RISC OS does: *ChannelVoice 2 1) */
  /* A base prefix: &hex, base_digits. */
  if (*q == '&') { base = 16; q++; }
  else { const char *u = strchr(q, '_'); if (u && u - q <= 2 && isdigit((unsigned char)*q)) { base = atoi(q); q = u + 1; } }
  uint64_t v = 0; int any = 0;
  for (;; q++) {
    int d = isdigit((unsigned char)*q) ? *q - '0' : isalpha((unsigned char)*q) ? tolower((unsigned char)*q) - 'a' + 10 : 99;
    if (d >= base) break;
    v = v * (uint64_t)base + (uint64_t)d; any = 1;
    if (v > 0xFFFFFFFFull) return mkerr(0x16B, "Number too big");
  }
  if (!any) return mkerr(0x16A, "Bad number");
  if ((flags & 0x40000000) && v > 0xFF) return mkerr(0x16B, "Number too big");        /* bit 30: a byte */
  if ((flags & 0x20000000) && v > cpu.r[2]) return mkerr(0x16B, "Number too big");    /* bit 29: up to r2 */
  if ((flags & 0x80000000) && *q > ' ') return mkerr(0x16A, "Bad number");
  cpu.r[1] = p + (uint32_t)(q - s); cpu.r[2] = (uint32_t)v;
  return 0;
}

/* OS_ReadArgs: keywords /A /K /S /E /G, with an output vector of pointers. */
static err_t os_read_args(void) {
  char keys[512], in[1024];
  mem_str(keys, sizeof keys, cpu.r[0], 0);
  mem_str(in, sizeof in, cpu.r[1], 0);
  uint32_t out = cpu.r[2], size = cpu.r[3];
  struct { char names[4][32]; int n, a, k, s, e, g; char val[512]; int set; } k[32];
  int nk = 0;
  for (char *p = keys; *p && nk < 32;) {
    memset(&k[nk], 0, sizeof k[nk]);
    char *end = strchr(p, ','); if (end) *end = 0;
    char *sl = strchr(p, '/');
    char *names = p;
    if (sl) { for (char *q = sl; *q; q++) if (*q == '/') { char f = (char)toupper((unsigned char)q[1]); if (f == 'A') k[nk].a = 1; if (f == 'K') k[nk].k = 1; if (f == 'S') k[nk].s = 1; if (f == 'E') k[nk].e = 1; if (f == 'G') k[nk].g = 1; } *sl = 0; }
    for (char *q = strtok(names, "="); q && k[nk].n < 4; q = strtok(0, "=")) snprintf(k[nk].names[k[nk].n++], 32, "%s", q);
    nk++;
    if (!end) break;
    p = end + 1;
  }
  /* Split the input into words (quotes kept together). */
  char words[64][256]; int nw = 0;
  for (char *p = in; *p && nw < 64;) {
    while (*p == ' ') p++;
    if (!*p) break;
    int o = 0;
    if (*p == '"') { p++; while (*p && *p != '"' && o < 255) words[nw][o++] = *p++; if (*p) p++; }
    else while (*p && *p != ' ' && o < 255) words[nw][o++] = *p++;
    words[nw++][o] = 0;
  }
  int pos = 0;
  for (int w = 0; w < nw; w++) {
    char *word = words[w];
    int matched = -1;
    if (word[0] == '-') {
      for (int i = 0; i < nk && matched < 0; i++) for (int j = 0; j < k[i].n; j++) if (!strcasecmp(k[i].names[j], word + 1)) { matched = i; break; }
      if (matched >= 0) {
        if (k[matched].s) { k[matched].set = 1; continue; }
        if (w + 1 < nw) { snprintf(k[matched].val, 512, "%s", words[++w]); k[matched].set = 1; continue; }
        return mkerr(0xFD, "Syntax: %s", keys);
      }
    }
    for (int i = 0; i < nk && matched < 0; i++) for (int j = 0; j < k[i].n; j++)
      if (!strcasecmp(k[i].names[j], word) && !k[i].set) { matched = i; break; }
    if (matched >= 0 && !k[matched].s && w + 1 < nw && k[matched].k) { snprintf(k[matched].val, 512, "%s", words[++w]); k[matched].set = 1; continue; }
    if (matched >= 0 && k[matched].s) { k[matched].set = 1; continue; }
    /* Positional: the next unset keyword that is not /K or /S. */
    for (; pos < nk; pos++) if (!k[pos].set && !k[pos].k && !k[pos].s) break;
    if (pos >= nk) return mkerr(0xFD, "Bad parameters");
    snprintf(k[pos].val, 512, "%s", word); k[pos].set = 1; pos++;
  }
  uint32_t free_at = out + 4u * (uint32_t)nk, end = out + size;
  for (int i = 0; i < nk; i++) {
    if (k[i].a && !k[i].set) return mkerr(0xFD, "Syntax error");
    if (!k[i].set) { mem_wr32(out + 4u * (uint32_t)i, 0); continue; }
    if (k[i].s) { mem_wr32(out + 4u * (uint32_t)i, 1); continue; }
    if (k[i].e) {
      int is_str; int32_t v; char sv[256];
      err_t e = eval_expression(k[i].val, &is_str, &v, sv, sizeof sv); if (e) return e;
      if (free_at + 6 > end) return mkerr(0x1E4, "Buffer overflow");
      mem_write(free_at, is_str ? "\x01" : "\x00", 1);
      if (is_str) { int n = (int)strlen(sv); mem_wr8(free_at + 1, (uint8_t)n); mem_write(free_at + 2, sv, (uint32_t)n); mem_wr32(out + 4u * (uint32_t)i, free_at); free_at += (uint32_t)n + 2; }
      else { mem_write(free_at + 1, &v, 4); mem_wr32(out + 4u * (uint32_t)i, free_at); free_at += 5; }
      continue;
    }
    char v[512];
    if (k[i].g) { int len; err_t e = gstrans(k[i].val, v, sizeof v, 0, &len); if (e) return e;
      if (free_at + 2 + (uint32_t)len > end) return mkerr(0x1E4, "Buffer overflow");
      mem_wr8(free_at, (uint8_t)len); mem_wr8(free_at + 1, (uint8_t)(len >> 8)); mem_write(free_at + 2, v, (uint32_t)len);
      mem_wr32(out + 4u * (uint32_t)i, free_at); free_at += 2 + (uint32_t)len; continue; }
    uint32_t n = (uint32_t)strlen(k[i].val);
    if (free_at + n + 1 > end) return mkerr(0x1E4, "Buffer overflow");
    mem_write(free_at, k[i].val, n + 1); mem_wr32(out + 4u * (uint32_t)i, free_at); free_at += n + 1;
  }
  cpu.r[3] = end - free_at;
  return 0;
}

/* The soft limit of application space (OS_DynamicArea 26): the exclusive top address a slot may reach. Lowering it
 * leaves the space above free for dynamic areas placed there. */
static uint32_t apl_limit = APP_LIMIT;

/* Dynamic areas: a simple list, each given address space from DA_BASE. */
static struct { int number; uint32_t base, size, max, handler, ws; char name[32]; } areas[32];
static int nareas;
static uint32_t da_next = DA_BASE;
static uint32_t ramdisc_size;

/* The system's numbered areas, as RISC OS 5 has them: 0 the system heap, 1 the RMA, 2 the screen, 3 the system
 * sprites, 4 the font cache (the FontManager's own, in the list, made when it starts), 5 the RAM disc, 6 the free
 * pool. The free pool is what the machine's memory (RAM_TOTAL) leaves when the rest is counted; areas 2, 3 and 5
 * grow from it and shrink into it. 1 if n is one of them (4 excepted), with its place, size, largest size and name. */
uint32_t free_pool(void);
static int sys_area(uint32_t n, uint32_t *base, uint32_t *size, uint32_t *max, const char **name) {
  switch (n) {
    case 0: *base = SYSHEAP_BASE; *size = *max = SYSHEAP_SIZE; *name = "System heap"; return 1;
    case 1: *base = RMA_BASE; *size = *max = RMA_SIZE; *name = "Module area"; return 1;
    case 2: *base = SCREEN_BASE; *size = screen_area_size(); *max = SCREEN_MAX; *name = "Screen memory"; return 1;
    case 3: *base = SPRITE_DA_BASE; *size = sprite_area_size(); *max = SPRITE_DA_MAX; *name = "System sprites"; return 1;
    case 5: *base = RAMDISC_DA_BASE; *size = ramdisc_size; *max = RAMDISC_DA_MAX; *name = "RAM disc"; return 1;
    case 6: *base = FREEPOOL_BASE; *size = free_pool(); *max = RAM_TOTAL; *name = "Free pool"; return 1;
  }
  return 0;
}

uint32_t free_pool(void) {
  uint64_t used = (uint64_t)app_end + RMA_SIZE + SYSHEAP_SIZE + screen_area_size() + sprite_area_size() + ramdisc_size;
  for (int i = 0; i < nareas; i++) used += areas[i].size;
  return used >= RAM_TOTAL ? 0 : (uint32_t)(RAM_TOTAL - used);
}

/* The font cache is the FontManager's area 4, which it makes as it starts; on RISC OS 5 it is always there, so a
 * question about area 4 starts the FontManager (unless it is starting, and asking itself). */
static int area_index(uint32_t n) {
  for (int i = 0; i < nareas; i++) if ((uint32_t)areas[i].number == n) return i;
  if (n == 4 && !module_ensure("FontManager")) for (int i = 0; i < nareas; i++) if (areas[i].number == 4) return i;
  return -1;
}

/* "Unable to move memory", with R1 what was moved, as RISC OS answers a change it could only partly make. */
static int area_present(int n) { for (int i = 0; i < nareas; i++) if (areas[i].number == n) return 1; return 0; }

static err_t not_all_moved(uint32_t moved) { cpu.r[1] = moved; return mkerr(0x1C1, "Unable to move memory"); }

static err_t os_dynamic_area(void) {
  switch (cpu.r[0]) {
    case 0: {
      if (nareas >= 32) return mkerr(0x1E5, "Too many dynamic areas");
      uint32_t max = cpu.r[5]; if ((int32_t)max < 0 || max > 0x4000000) max = 0x1000000;
      max = (max + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
      int num = (int32_t)cpu.r[1] > 0 ? (int)cpu.r[1] : 256 + nareas;
      { uint32_t b, z, m; const char *nm; if (sys_area((uint32_t)num, &b, &z, &m, &nm) || area_present(num)) return mkerr(0x1C4, "Dynamic area already exists"); }
      uint32_t base = cpu.r[3] != 0xFFFFFFFFu ? cpu.r[3] : da_next;
      if (cpu.svc26_hi && base < cpu.svc26_hi && base + max > cpu.svc26_lo - MOD26_BELOW) return mkerr(0x1E5, "Overlapping areas");
      if (cpu.r[3] == 0xFFFFFFFFu) da_next += max;
      areas[nareas].number = num; areas[nareas].base = base; areas[nareas].size = (cpu.r[2] + PAGE4K - 1) & ~(PAGE4K - 1); areas[nareas].max = max;   /* in whole pages */
      areas[nareas].handler = cpu.r[6]; areas[nareas].ws = cpu.r[7] == 0xFFFFFFFFu ? base : cpu.r[7];
      mem_str(areas[nareas].name, 32, cpu.r[8], 1);
      if (areas[nareas].size > max) areas[nareas].size = max;
      /* Its address space is held to the maximum, but memory is given only as it grows (OS_ChangeDynamicArea): an
       * area's maximum is often far more than it uses (the FontManager's cache asks for 32 MiB). */
      mem_map(base, mem_all ? max : areas[nareas].size ? areas[nareas].size : 1);
      nareas++;
      cpu.r[1] = (uint32_t)num; cpu.r[3] = base; cpu.r[5] = max;
      return 0;
    }
    case 1: for (int i = 0; i < nareas; i++) if (areas[i].number == (int)cpu.r[1]) { areas[i] = areas[--nareas]; return 0; } return mkerr(0x1E5, "Unknown dynamic area");
    case 2: {
      { uint32_t b, z, m; const char *nm;
        if (sys_area(cpu.r[1], &b, &z, &m, &nm)) {
          cpu.r[2] = z; cpu.r[3] = b; cpu.r[4] = cpu.r[1] == 2 ? 0x60 : 0; cpu.r[5] = m; cpu.r[6] = 0; cpu.r[7] = 0;
          cpu.r[8] = KBUF_BASE + 0x1800; mem_write(cpu.r[8], nm, (uint32_t)strlen(nm) + 1);
          return 0;
        }
        if (cpu.r[1] == 4) area_index(4); }
      for (int i = 0; i < nareas; i++) if (areas[i].number == (int)cpu.r[1]) {
        cpu.r[2] = areas[i].size; cpu.r[3] = areas[i].base; cpu.r[4] = 0; cpu.r[5] = areas[i].max; cpu.r[6] = areas[i].handler; cpu.r[7] = areas[i].ws;
        cpu.r[8] = KBUF_BASE + 0x1800; mem_write(cpu.r[8], areas[i].name, 32);
        return 0;
      }
      return mkerr(0x1E5, "Unknown dynamic area");
    }
    case 3: {                                  /* enumerate: the system's areas first, then the list */
      static const uint32_t sys[] = { 0, 1, 2, 3, 5, 6 };
      uint32_t r1 = cpu.r[1];
      if (r1 == 0xFFFFFFFFu) { cpu.r[1] = 0; return 0; }
      for (int k = 0; k < 6; k++) if (sys[k] == r1) { cpu.r[1] = k < 5 ? sys[k + 1] : nareas ? (uint32_t)areas[0].number : 0xFFFFFFFFu; return 0; }
      int next = -1;
      for (int i = 0; i < nareas; i++) if (areas[i].number == (int)r1) { next = i + 1; break; }
      cpu.r[1] = next >= 0 && next < nareas ? (uint32_t)areas[next].number : 0xFFFFFFFFu;
      return 0;
    }
    case 26: {                                 /* the application space limit: R1 the new one (0 reads), R1 out the old */
      uint32_t want = cpu.r[1], old = apl_limit;
      if (want && want != old) {
        if ((want & 0xFFF) || want < APP_BASE + 0x1000 || want > APP_LIMIT) return mkerr(0x1E5, "Bad application space limit");
        if (want < app_end) return mkerr(0x1E5, "Application space in use");
        for (int i = 0; i < nareas; i++) if (want > old && areas[i].base < want && areas[i].base + areas[i].max > old) return mkerr(0x1E5, "Dynamic area in the way");
        apl_limit = want;
      }
      cpu.r[1] = old;
      return 0;
    }
    default: return 0;
  }
}

/* Calls an area's handler (PreGrow 0, PostGrow 1, PreShrink 2, PostShrink 3): the error from a Pre call refuses
 * the change; PreShrink may lessen it (r3). There are no physical pages: the page block is empty. */
static err_t area_handler(int i, uint32_t reason, uint32_t *change, uint32_t size) {
  if (!areas[i].handler) return 0;
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
  cpu.r[0] = reason; cpu.r[1] = KBUF_BASE + 0x1800; cpu.r[2] = 0; cpu.r[3] = *change; cpu.r[4] = size; cpu.r[5] = 4096u;
  cpu.r[12] = areas[i].ws;
  uint32_t psr = call_arm(areas[i].handler, MODE_SVC);
  err_t e = (psr & PSR_V) && (reason == 0 || reason == 2) ? cpu.r[0] : 0;
  if (reason == 2 && !e) *change = cpu.r[3];
  memcpy(cpu.r, regs, sizeof regs);
  return e;
}

static err_t os_change_dynamic_area(void) {
  int32_t delta = (int32_t)cpu.r[1];
  /* Rounded towards plus infinity in whole pages, as RISC OS does: a growth up, a shrink down (a shrink of less
   * than a page is none). The FontManager shrinks its cache by what it no longer needs, and keeps the rest. */
  uint32_t change = delta >= 0 ? ((uint32_t)delta + PAGE4K - 1) & ~(PAGE4K - 1) : (uint32_t)-delta & ~(PAGE4K - 1);
  uint32_t n = cpu.r[0];
  uint32_t base, size, max; const char *name;
  if (sys_area(n, &base, &size, &max, &name)) {
    if (n == 1 && delta >= 0) { cpu.r[1] = change; return 0; }          /* the RMA: it has room */
    if (n <= 1 || n == 6) return not_all_moved(0);                      /* held as they are here */
    uint32_t to;
    if (delta >= 0) {
      /* A growth that cannot be made whole moves nothing. */
      if (!change) { cpu.r[1] = 0; return 0; }
      if ((uint64_t)size + change > max || change > free_pool()) return not_all_moved(0);
      to = size + change;
    } else {
      /* A shrink goes as far as the area can spare: the screen keeps a bank of its mode, the sprites what they
       * hold. Less than asked is "Unable to move memory", with what was moved. */
      uint32_t least = n == 2 ? screen_area_min() : n == 3 ? sprite_area_used() : 0;
      uint32_t spare = size > least ? (size - least) & ~(PAGE4K - 1) : 0;
      uint32_t moved = change < spare ? change : spare;
      to = size - moved;
      if (n == 2) screen_area_set(to); else if (n == 3) sprite_area_set(to); else ramdisc_size = to;
      if (moved < change) return not_all_moved(moved);
      cpu.r[1] = moved;
      return 0;
    }
    if (n == 2) screen_area_set(to);
    else if (n == 3) sprite_area_set(to);
    else { mem_map(RAMDISC_DA_BASE, to); ramdisc_size = to; }
    cpu.r[1] = change;
    return 0;
  }
  int i = area_index(n);
  if (i < 0) return mkerr(0x1E5, "Unknown dynamic area");
  if (delta >= 0) {
    if (!change) { cpu.r[1] = 0; return 0; }
    if ((uint64_t)areas[i].size + change > areas[i].max) return not_all_moved(0);
    err_t e = area_handler(i, 0, &change, areas[i].size); if (e) return e;
    mem_map(areas[i].base, areas[i].size + change);
    areas[i].size += change;
    area_handler(i, 1, &change, areas[i].size);
  } else {
    uint32_t want = change;
    if (change > areas[i].size) change = areas[i].size;
    if (!change) return want ? not_all_moved(0) : (cpu.r[1] = 0, 0);
    err_t e = area_handler(i, 2, &change, areas[i].size); if (e) return e;
    areas[i].size -= change;
    area_handler(i, 3, &change, areas[i].size);
    if (change < want) return not_all_moved(change);
  }
  cpu.r[1] = change;
  return 0;
}

/* The memory map as OS_ReadMemMapInfo describes it: 4 KiB pages, MEMMAP_PAGES of them. There is no physical memory
 * behind the logical, so the page that holds a logical address in the first MEMMAP_PAGES pages is that address's own
 * page number, and a page never moves. OS_FindMemMapEntries finds pages so; OS_SetMemMapEntries sets a page's
 * protection level where it already is, which is noted and answered back but not enforced, and refuses to move one. */
#define MEMMAP_PAGES 16384u
static uint8_t page_ppl[MEMMAP_PAGES];

static err_t os_find_mem_map_entries(void) {
  for (uint32_t a = cpu.r[0]; mem_rd32(a) != 0xFFFFFFFFu; a += 12) {
    uint32_t la = mem_rd32(a + 4), pn = la >> 12;
    if (pn < MEMMAP_PAGES && mem_ptr(la)) { mem_wr32(a, pn); mem_wr32(a + 8, page_ppl[pn]); }
    else { mem_wr32(a, 0xFFFFFFFFu); mem_wr32(a + 8, 3); }
    if (!mem_ptr(a + 12)) break;
  }
  return 0;
}

static err_t os_set_mem_map_entries(void) {
  uint32_t a;
  for (a = cpu.r[0]; mem_ptr(a) && mem_rd32(a) < MEMMAP_PAGES; a += 12)       /* the list ends at a page number past the last */
    if (mem_rd32(a + 4) != mem_rd32(a) << 12 || !mem_ptr(mem_rd32(a + 4))) return mkerr(0x1E6, "Pages cannot be moved here");
  for (a = cpu.r[0]; mem_ptr(a) && mem_rd32(a) < MEMMAP_PAGES; a += 12) page_ppl[mem_rd32(a)] = (uint8_t)(mem_rd32(a + 8) & 3);
  return 0;
}

/* OS_ReadDynamicArea: R0 the base, R1 the size; R2 the largest size when bit 7 is set on a number below &80 (it
 * is kept otherwise), and always for &100 up. -1 is the application space. */
static err_t os_read_dynamic_area(void) {
  uint32_t r0 = cpu.r[0];
  if (r0 == 0xFFFFFFFFu) { cpu.r[0] = APP_BASE; cpu.r[1] = app_end - APP_BASE; cpu.r[2] = apl_limit - APP_BASE; return 0; }
  uint32_t n = r0 < 0x100 ? r0 & 0x7F : r0;
  int want_max = r0 >= 0x80;
  uint32_t base, size, max; const char *name;
  if (sys_area(n, &base, &size, &max, &name)) { cpu.r[0] = base; cpu.r[1] = size; if (want_max) cpu.r[2] = max; return 0; }
  int i = area_index(n);
  if (i >= 0) { cpu.r[0] = areas[i].base; cpu.r[1] = areas[i].size; if (want_max) cpu.r[2] = areas[i].max; return 0; }
  return mkerr(0x1E5, "Unknown dynamic area");
}

/* The most a slot may reach: APP_MAX, or the 26-bit modules' area once it is made. */
static uint32_t app_cap = APP_MAX;
static int mod26_made;              /* the 26-bit modules' area is made (given memory as used) */

/* Makes the 26-bit modules' area (MOD26_BASE) when the first 26-bit module loads, so a process that loads none, or
 * one where an emulator of 26-bit RISC OS has the space, never has it. The slot then stops below it. */
err_t mod26_area(void) {
  if (cpu.svc26_hi) return 0;
  if (app_end > MOD26_BASE - MOD26_BELOW) return mkerr(0x1E5, "26-bit modules need the top %uK of application space, which is in use", MOD26_SIZE / 1024);
  int held = apl_limit < MOD26_BASE + MOD26_SIZE;
  for (int i = 0; i < nareas && !held; i++) held = areas[i].base < MOD26_BASE + MOD26_SIZE && areas[i].base + areas[i].max > MOD26_BASE - MOD26_BELOW;
  if (held) return mkerr(0x10D, "26-bit modules cannot be loaded here: another module (an emulator of 26-bit RISC OS) holds the space they need, and runs them itself");
  if (mem_all) mem_map(MOD26_BASE - MOD26_BELOW, MOD26_BELOW + MOD26_SIZE);
  mod26_made = 1;
  heap_init(MOD26_BASE, MOD26_SIZE);
  app_cap = MOD26_BASE - MOD26_BELOW;
  cpu.svc26_lo = MOD26_BASE; cpu.svc26_hi = MOD26_BASE + MOD26_SIZE;
  return 0;
}

/* ------------------------------------------------------------------------------------------------ memory given as used
 * Application space, the RMA, the 26-bit modules' heap, the privileged modes' stacks, the sound's workspace and the
 * screen are given memory where they are first touched, a page at a time, not mapped whole when they are made: a task
 * writes a few MiB of them at most. What a program sees is as before: the slot, the RMA and the screen have the sizes
 * RISC OS gives them, and an address in them reads as zero until written, whether or not memory is behind it yet. The
 * RMA is mapped as its heap grows and the screen for its area (the mode's banks, or what OS_ChangeDynamicArea gave it);
 * a page touched past those, or past the slot, is given all the same, as these regions were mapped whole before, and
 * counted (mem_beyond, which RISCOS_STATS prints). With mem_all (RISCOS_MAP_ALL, or Configure's choice) every one of them
 * and every dynamic area's maximum is mapped at the start, as before. */
int mem_all;
uint32_t mem_beyond[3];             /* pages given past the slot, the RMA's heap, the screen's area */
static uint32_t app_reach = APP_END; /* application space is given up to the largest slot yet (as it was mapped before) */

static int on_page(uint32_t a, uint32_t page) { return (a >> PAGE_SHIFT) == (page >> PAGE_SHIFT); }
/* 0 where nothing is given; else the place: 1 application space, 2 the RMA, 3 the screen, 4 any other. */
static int lazy_place(uint32_t a) {
  if (a < app_reach) return 1;
  if (a - RMA_BASE < RMA_SIZE) return 2;
  if (a - SCREEN_BASE < SCREEN_MAX) return screen_place(a) ? 3 : 0;
  if (mod26_made && a - (MOD26_BASE - MOD26_BELOW) < MOD26_BELOW + MOD26_SIZE) return 4;
  if (on_page(a, IRQ_STACK_BASE) || on_page(a, SVC_STACK_BASE) || on_page(a, ABT_STACK_BASE) || on_page(a, UND_STACK_BASE) || on_page(a, SOUND_WS)) return 4;
  return 0;
}
int mem_lazy_has(uint32_t a) { return lazy_place(a) != 0; }
uint8_t *mem_lazy(uint32_t a) {
  int k = lazy_place(a);
  if (!k) return 0;
  uint32_t hwm = mem_page[RMA_BASE >> PAGE_SHIFT] ? mem_rd32(RMA_BASE + 8) : 0;
  int beyond = k == 1 ? a >= app_end : k == 2 ? a - RMA_BASE >= hwm : k == 3 ? screen_place(a) == 2 : 0;
  if (beyond) {
    mem_beyond[k - 1]++;
    if (verbose) fprintf(stderr, "[riscos] memory given at &%08X, past the %s, for the instruction at &%08X\n", a,
                         k == 1 ? "slot" : k == 2 ? "RMA's heap" : "screen's area", cpu.r[15] - 8);
  }
  if (k == 3) return screen_reach(a);
  mem_map(a, 1);
  return mem_page[a >> PAGE_SHIFT];
}

/* Sets the end of application space (a WimpSlot). */
void set_app_end(uint32_t end) {
  end = (end + PAGE4K - 1) & ~(PAGE4K - 1);        /* in whole pages, as the Wimp gives a slot */
  if (end < APP_BASE + 0x8000) end = APP_BASE + 0x8000;
  if (end > app_cap) end = app_cap;
  if (end > apl_limit) end = apl_limit;
  if (end > app_reach) app_reach = end;
  if (mem_all) mem_map(0, end);
  app_end = end;
  env[ENV_MEMLIMIT].handler = end;
  env[ENV_APPSPACE].handler = end;
}

static err_t os_change_environment(void) {
  uint32_t n = cpu.r[0];
  if (n >= ENV_COUNT) return mkerr(0x1E5, "Bad environment number");
  EnvHandler *h = &env[n];
  uint32_t r1 = cpu.r[1], r2 = cpu.r[2], r3 = cpu.r[3];
  int has_r12 = n == ENV_ERROR || n == ENV_CALLBACK || n == ENV_BREAK || n == ENV_ESCAPE || n == ENV_EVENT || n == ENV_EXIT || n == ENV_UNUSEDSWI || n == ENV_UPCALL;
  int has_buf = n == ENV_ERROR || n == ENV_CALLBACK || n == ENV_BREAK;
  if (n != ENV_OTHER) { cpu.r[1] = h->handler; if (r1) h->handler = r1; }
  if (has_r12) { cpu.r[2] = h->r12; if (r2) h->r12 = r2; }
  if (has_buf) { cpu.r[3] = h->buffer; if (r3) h->buffer = r3; }
  if (n == ENV_MEMLIMIT && r1) app_end = r1;
  if (n == ENV_APPSPACE && r1) { /* the application space's size is the kernel's to set */ }
  return 0;
}

/* Vectors: each a chain of claimants, the newest (OS_Claim) first and those OS_AddToVector added last. A claimant
 * is called in SVC mode with r14 the way on to the next; it claims the call by pulling the address the kernel
 * pushed. Nothing of the machine calls through them (there are no interrupts): only OS_CallAVector, and the
 * modules that offer their SWIs through a vector, as ColourTrans does through ColourV. */
static struct { uint32_t vec, code, r12; } claims[64];   /* the last is called first */
static int nclaims;

static err_t os_vector(uint32_t n) {
  uint32_t v = cpu.r[0], c = cpu.r[1], w = cpu.r[2];
  for (int i = nclaims - 1; i >= 0; i--)
    if (claims[i].vec == v && claims[i].code == c && claims[i].r12 == w) {
      memmove(claims + i, claims + i + 1, sizeof claims[0] * (size_t)(nclaims - i - 1)); nclaims--;
      if (v == 0x1C) async_update();
      if (n == 0x20) return 0;
      break;
    }
  if (n == 0x20) return mkerr(0x1A1, "Bad vector release");
  if (nclaims == 64) return mkerr(0x1A1, "No room for another vector claim");
  if (n == 0x47) { memmove(claims + 1, claims, sizeof claims[0] * (size_t)nclaims); claims[0].vec = v; claims[0].code = c; claims[0].r12 = w; }
  else { claims[nclaims].vec = v; claims[nclaims].code = c; claims[nclaims].r12 = w; }
  nclaims++;
  if (v == 0x1C) async_update();
  return 0;
}

/* Whether a vector has a claimant whose routine lies between lo and hi (a module's code). */
int vector_claimed_in(uint32_t vec, uint32_t lo, uint32_t hi) {
  for (int i = 0; i < nclaims; i++) if (claims[i].vec == vec && claims[i].code >= lo && claims[i].code < hi) return 1;
  return 0;
}

int vector_has_claimants(uint32_t vec) {
  for (int i = 0; i < nclaims; i++) if (claims[i].vec == vec) return 1;
  return 0;
}

/* Through a vector's claimants, newest first, then (when none claims it) its default routine: dflt, in C, with
 * cpu.r[], as RISC OS's own routine at the chain's end. The return address is pushed once, as RISC OS's kernel pushes
 * it: a claimant claims the call by pulling it, and one that passes the call on may first push an address of its own,
 * to see the results (an emulator watching OS_CLI does): the default routine's return then pulls that, as RISC OS's
 * does. Returns 1 when the call was claimed, or the default routine ran so: its results are in cpu.r[] (an error as V
 * set and r0). Returns 0 when the caller is to do the default itself (no dflt given, nothing pushed). */
/* In the SVC mode, or for what an interrupt raises (TickerV, an event) the IRQ mode, as RISC OS calls them there. */
static int vector_call(uint32_t vec, uint32_t mode, err_t (*dflt)(void *), void *arg) {
  uint32_t saved_pc = cpu.r[15], saved_mode = cpu.cpsr & 0x1F, saved_r12 = cpu.r[12];
  arm_set_mode(&cpu, mode);
  uint32_t saved_r14 = cpu.r[14];
  cpu.r[13] -= 4; uint32_t slot = cpu.r[13]; mem_wr32(slot, TRAP_ADDR(TRAP_VEC_CLAIM));
  int claimed = 0;
  for (int i = nclaims - 1; i >= 0 && !claimed; i--) {
    if (claims[i].vec != vec) continue;
    int m26 = is_code26(claims[i].code);
    arm_set_mode(&cpu, m26 ? mode & ~0x10u : mode);
    cpu.r[12] = claims[i].r12; cpu.r[15] = claims[i].code;
    cpu.r[14] = m26 ? arm_r15_26(&cpu, TRAP_ADDR(TRAP_VEC_PASS)) : TRAP_ADDR(TRAP_VEC_PASS);
    vec_claimed = 0;
    arm_run(&cpu);
    if (vec_claimed) claimed = 1;
    if (i > nclaims) i = nclaims;
  }
  if (!claimed && cpu.r[13] != slot && dflt) {
    /* Passed on with a routine pushed: the default routine, then its return pulls the routine, which ends by pulling
     * the address pushed first. */
    err_t e = dflt(arg);
    if (e) { cpu.r[0] = e; cpu.cpsr |= PSR_V; } else cpu.cpsr &= ~PSR_V;
    uint32_t to = mem_rd32(cpu.r[13]); cpu.r[13] += 4;
    arm_set_mode(&cpu, is_code26(to) ? mode & ~0x10u : mode);
    cpu.r[15] = to & (arm_is26(&cpu) ? PC26_MASK : ~3u);
    vec_claimed = 0;
    arm_run(&cpu);
    claimed = 1;
  }
  if (!claimed) cpu.r[13] = slot + 4;
  cpu.r[14] = saved_r14;
  arm_set_mode(&cpu, saved_mode);
  cpu.r[15] = saved_pc; cpu.r[12] = saved_r12;
  return claimed;
}
int call_vector_through(uint32_t vec, err_t (*dflt)(void *), void *arg) { return vector_call(vec, MODE_SVC, dflt, arg); }
int call_vector(uint32_t vec) { return vector_call(vec, MODE_SVC, 0, 0); }

/* OS_ReadSysInfo 6: the kernel's words that others share (the C library's, the IRQ semaphore, the
 * monotonic time's) live in a page of ours; the rest are none. */
static uint32_t sysinfo6(uint32_t item) {
  switch (item) {
    case 15: return UND_STACK_TOP;
    case 16: return SVC_STACK_TOP;
    case 21: case 67: case 25: return IRQ_STACK_TOP;
    case 88: return ABT_STACK_TOP;
    case 71: return KWORDS + 0x400;                        /* OS_Byte's variables */
    case 23: case 69: case 70: case 74: case 76: case 77: case 78: case 79: case 80: case 81: case 82: case 85:
      if (item == 77) mem_wr32(KWORDS + 4 * 77, monotonic_cs());
      return KWORDS + 4 * item;
    default: return 0;
  }
}

static err_t os_read_sys_info(void) {
  switch (cpu.r[0]) {
    case 0: cpu.r[0] = 0x200000; return 0;
    case 1: cpu.r[0] = 28; cpu.r[1] = 0; cpu.r[2] = 0; return 0;
    case 2: cpu.r[0] = 0x00000101; cpu.r[1] = 0; cpu.r[2] = 0; return 0;
    case 3: cpu.r[0] = 0; cpu.r[1] = 0; cpu.r[2] = 0; return 0;
    case 4: cpu.r[0] = 0; cpu.r[1] = 0; return 0;
    case 6: {
      if (cpu.r[1] == 0) { cpu.r[2] = sysinfo6(cpu.r[2]); return 0; }
      uint32_t in = cpu.r[1], out = cpu.r[2];
      for (;; in += 4, out += 4) { uint32_t idx = mem_rd32(in); if (idx == 0xFFFFFFFFu) break; mem_wr32(out, sysinfo6(idx)); }
      return 0;
    }
    case 7: cpu.r[1] = 0; cpu.r[2] = 0; cpu.r[3] = 0; return 0;
    case 8: cpu.r[0] = 0; cpu.r[1] = 0; cpu.r[2] = 0; return 0;
    case 9: {
      uint32_t a = KBUF_BASE + 0x1C00;
      const char *s = cpu.r[1] == 0 ? "RISC OS 5.30 (OSSys)" : cpu.r[1] == 1 ? "OSSys" : "";
      mem_write(a, s, (uint32_t)strlen(s) + 1); cpu.r[0] = a; return 0;
    }
    default: return mkerr(0x1E6, "OS_ReadSysInfo %u not supported", cpu.r[0]);
  }
}

err_t kernel_mode_variable(uint32_t var, uint32_t *out) {
  err_t e = mode_variable(0xFFFFFFFFu, var, out);
  if (!screen_on && var == 1) *out = (uint32_t)vdu_cols() - 1;
  if (!screen_on && var == 2) *out = (uint32_t)vdu_rows() - 1;
  return e;
}

/* OS_PlatformFeatures, as RISC OS 5 answers on the processor the interpreter presents (an SA-110 before revision T,
 * ARM_MIDR): 0 the code features (the kernel's ProcessorFlags: synchronise code areas, the interrupt delay, PC+8
 * stored, base restored aborts, split caches, a 32-bit OS, long multiplies, aborts not restartable, unknown reason
 * codes fixed) with the routine that delays after enabling interrupts; 32 the processor vectors (at 0, 256 bytes);
 * 33 the caches (split, 16K each, 32-byte lines); 34 the CPU features (none read); 35 no exclusive monitor to clear. */
#define PLATFEAT_IRQDELAY (KPAGE + 0x700)
static err_t os_platform_features(void) {
  switch (cpu.r[0]) {
    case 0: cpu.r[0] = 0x8002017Bu; cpu.r[1] = PLATFEAT_IRQDELAY; return 0;
    case 32: cpu.r[0] = 0; cpu.r[1] = 256; return 0;
    case 33:
      if (cpu.r[1] == 0) { cpu.r[0] = 3; cpu.r[1] = 32; cpu.r[2] = 16384; cpu.r[3] = 32; cpu.r[4] = 16384; }
      else { cpu.r[0] = cpu.r[1] = cpu.r[2] = cpu.r[3] = cpu.r[4] = 0; }
      return 0;
    case 34: cpu.r[0] = 0; return 0;
    case 35: cpu.r[1] = 0; return 0;
    default: return mkerr(0x1E6, "OS_PlatformFeatures %u not supported", cpu.r[0]);
  }
}

static err_t os_exit(void) {
  char rc[16];
  if (cpu.r[1] == 0x58454241u) { snprintf(rc, sizeof rc, "%d", (int32_t)cpu.r[2]); vars_set("Sys$ReturnCode", rc, 1); }
  else vars_set("Sys$ReturnCode", "0", 1);
  vdu_flush();
  cpu.r[12] = env[ENV_EXIT].r12;
  enter_user(env[ENV_EXIT].handler, user_mode());
}

static err_t files_default(void *n) { return swi_files((uint32_t)(uintptr_t)n); }

/* Service_International, as RISC OS's kernel answers it for its one country here, the UK (1, alphabet Latin1, 101):
 * 0 a country's name to its number, 1 an alphabet's name to its number, 2 a country's number to its name, 3 an
 * alphabet's number to its name, 4 a country's number to its alphabet. */
static void international(void) {
  char n[32]; uint32_t r2 = cpu.r[2], r3 = cpu.r[3];
  switch (r2) {
    case 0: mem_str(n, sizeof n, r3, 0); if (!strcasecmp(n, "UK")) { cpu.r[4] = 1; cpu.r[1] = 0; } break;
    case 1: mem_str(n, sizeof n, r3, 0); if (!strcasecmp(n, "Latin1")) { cpu.r[4] = 101; cpu.r[1] = 0; } break;
    case 2: case 3: {
      const char *s = r2 == 2 ? (r3 == 1 ? "UK" : 0) : (r3 == 101 ? "Latin1" : 0);
      if (!s) break;
      uint32_t l = (uint32_t)strlen(s);
      if (l > cpu.r[5]) l = cpu.r[5];
      mem_write(cpu.r[4], s, l); cpu.r[5] = l; cpu.r[1] = 0;
      break;
    }
    case 4: if (r3 == 1) { cpu.r[4] = 101; cpu.r[1] = 0; } break;
  }
}

/* The kernel's own SWIs. */
static err_t swi_os(uint32_t n) {
  if (n >= 0x100) { vdu_wrch((uint8_t)n); return 0; }   /* OS_WriteI */
  switch (n) {
    case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x0E: case 0x31: case 0x36: case 0x37: case 0x44:
    case 0x45: case 0x46: case 0x7D: case 0x2F: case 0x32: case 0x2E: case 0x61: case 0x65: case 0x64: case 0x1C:
    case 0x56: case 0x3F: case 0x5A: case 0x5D:
      return swi_vdu(n);
    case 0x05: {                                            /* OS_CLI keeps the caller's registers */
      /* Through CliV first, whose default owner is the command interpreter below: a claimant may take the line (one
       * that runs a 26-bit program the personality runs itself is not offered unless listed: cli_offer). */
      char s[1024]; mem_str(s, sizeof s, cpu.r[0], 0);
      if (vector_has_claimants(5) && cli_offer(s) && call_vector_through(5, cli_default, s)) return (cpu.cpsr & PSR_V) ? cpu.r[0] : 0;
      uint32_t regs[13]; memcpy(regs, cpu.r, sizeof regs);
      err_t e = os_cli(s);
      memcpy(cpu.r, regs, sizeof regs);
      return e;
    }
    case 0x06: return os_byte();
    case 0x07: return os_word();
    case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D:
      /* Through FileV, ArgsV, BGetV, BPutV, GBPBV and FindV (numbered as the SWIs) when something claims one: a
       * module may see or change what is read (an old game's loader decrypts so), the filing system its default. */
      if (vector_has_claimants(n) && call_vector_through(n, files_default, (void *)(uintptr_t)n))
        return (cpu.cpsr & PSR_V) ? cpu.r[0] : 0;
      return swi_files(n);
    case 0x29:
      return swi_files(n);
    case 0x10:
      mem_write(ENVSTR, env_cmdline, (uint32_t)strlen(env_cmdline) + 1);
      mem_write(STARTTIME, start_time, 5);
      cpu.r[0] = ENVSTR; cpu.r[1] = app_end; cpu.r[2] = STARTTIME;
      return 0;
    case 0x11: case 0x50: return os_exit();
    case 0x12: return 0;                                     /* OS_SetEnv: obsolete */
    case 0x13: cpu.cpsr &= ~PSR_I; return 0;
    case 0x14: cpu.cpsr |= PSR_I; return 0;
    case 0x15: case 0x1B: return 0;                          /* OS_CallBack, OS_SetCallBack: no transient work */
    case 0x16: arm_set_mode(&cpu, arm_is26(&cpu) ? MODE_SVC26 : MODE_SVC); return 0;
    case 0x7C: arm_set_mode(&cpu, arm_is26(&cpu) ? MODE_USR26 : MODE_USR); return 0;
    case 0x73: arm_set_mode(&cpu, MODE_USR); return 0;
    case 0x74: arm_set_mode(&cpu, MODE_USR26); return 0;
    case 0x17: case 0x18: case 0x19: case 0x1A: return 0;
    case 0x1D: return swi_heap();
    case 0x1E: return swi_modules(n);
    case 0x1F: case 0x47: case 0x20: return os_vector(n);
    case 0x34:                                               /* OS_CallAVector: an error comes back as V set */
      call_vector(cpu.r[9]);
      return (cpu.cpsr & PSR_V) ? cpu.r[0] : 0;
    case 0x21: return os_read_unsigned();
    case 0x22: return 0;                                     /* OS_GenerateEvent */
    case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x2D: return swi_vars(n);
    case 0x28: { char s[16]; snprintf(s, sizeof s, "%d", (int32_t)cpu.r[0]); uint32_t len = (uint32_t)strlen(s);
      if (len > cpu.r[2]) return mkerr(0x1E4, "Buffer overflow");
      mem_write(cpu.r[1], s, len); cpu.r[2] = len; return 0; }
    case 0x2A: return os_change_dynamic_area();
    case 0x2B: return cpu.r[0];                              /* OS_GenerateError: as an error from this SWI */
    case 0x2C: if (escape_flag) cpu.cpsr |= PSR_C; else cpu.cpsr &= ~PSR_C; return 0;
    case 0x30:
      if (cpu.r[1] == 0x41) printer_on = cpu.r[2] != 0;     /* Service_Print: a printer driver on or off */
      service_call(cpu.r[1]);
      if (cpu.r[1] == 0x43) international();                 /* the kernel's own claim, after any module's */
      return 0;
    case 0x33: return 0;                                     /* OS_UpCall */
    case 0x35: return swi_screen(n);
    case 0x38: { char b[128]; swi_name(cpu.r[0], b, sizeof b); uint32_t l = (uint32_t)strlen(b);
      if (l + 1 > cpu.r[2]) return mkerr(0x1E4, "Buffer overflow");
      mem_write(cpu.r[1], b, l + 1); cpu.r[2] = l + 1; return 0; }
    case 0x39: {
      char b[128]; mem_str(b, sizeof b, cpu.r[1], 0); int k = swi_number(b);
      if (k < 0) return mkerr(0x1E6, "SWI name not known");
      cpu.r[0] = (uint32_t)k; return 0;
    }
    case 0x3A: if (mem_mapped(cpu.r[0], cpu.r[1] > cpu.r[0] ? cpu.r[1] - cpu.r[0] : 1)) cpu.cpsr &= ~PSR_C; else cpu.cpsr |= PSR_C; return 0;
    case 0x3B: case 0x3C: case 0x3D: return 0;              /* tickers: not yet */
    case 0x3E: cpu.r[0] = 0; return 0;
    case 0x40: return os_change_environment();
    case 0x42: cpu.r[0] = monotonic_cs(); return 0;
    case 0x43: case 0x7E: return swi_vars(n);
    case 0x48: { char s[1024]; mem_str(s, sizeof s, cpu.r[0], 0); snprintf(env_cmdline, sizeof env_cmdline, "%s", s); return 0; }
    case 0x49: return os_read_args();
    case 0x4A: cpu.r[0] = 0; cpu.r[1] = 0; return 0;
    case 0x4B: case 0x4C: return 0;
    case 0x4D: cpu.r[0] = 0; cpu.r[1] = 0; return 0;         /* DelinkApplication: nothing linked */
    case 0x4E: return 0;
    case 0x4F: case 0x7F: return swi_heap_sort(n);
    case 0x51: cpu.r[0] = 4096; cpu.r[1] = MEMMAP_PAGES; return 0;
    case 0x53: return os_set_mem_map_entries();
    case 0x60: return os_find_mem_map_entries();
    case 0x54: if (ncallbacks < 32) { callbacks[ncallbacks].addr = cpu.r[0]; callbacks[ncallbacks].r12 = cpu.r[1]; ncallbacks++; } return 0;
    case 0x5F: for (int i = 0; i < ncallbacks; i++) if (callbacks[i].addr == cpu.r[0] && callbacks[i].r12 == cpu.r[1]) { memmove(callbacks + i, callbacks + i + 1, sizeof callbacks[0] * (size_t)(ncallbacks - i - 1)); ncallbacks--; break; } return 0;
    case 0x55: { if (cpu.r[0] >= ENV_COUNT) return mkerr(0x1E5, "Bad environment number");
      EnvHandler d = env_default((int)cpu.r[0]); cpu.r[1] = d.handler; cpu.r[2] = d.r12; cpu.r[3] = d.buffer; return 0; }
    case 0x58: return os_read_sys_info();
    case 0x5B: {                                              /* OS_CRC */
      uint32_t crc = cpu.r[0] & 0xFFFF, step = cpu.r[3] ? cpu.r[3] : 1;
      for (uint32_t a = cpu.r[1]; a < cpu.r[2]; a += step) {
        crc ^= mem_rd8(a);
        for (int i = 0; i < 8; i++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
      }
      cpu.r[0] = crc; return 0;
    }
    case 0x5C: return os_read_dynamic_area();
    case 0x5E: cpu.r[0] = 0; cpu.r[1] = 0; return 0;
    case 0x66: return os_dynamic_area();
    case 0x68: {                                              /* OS_Memory */
      uint32_t r = cpu.r[0] & 0xFF;
      if (r == 24) { cpu.r[1] = mem_mapped(cpu.r[1], cpu.r[2] - cpu.r[1]) ? 0x0F : 0; return 0; }
      if (r == 6 || r == 7 || r == 8) { cpu.r[1] = 0; cpu.r[2] = 0; return 0; }
      /* A controller's address: VIDC20 (type 3), whose palette registers a store there sets (vidc20_store); no other
       * (no IOC, no IOMD's own registers, no podules). */
      if (r == 9) { cpu.r[1] = (cpu.r[1] & ~0xFFu) == 0x300 && !(cpu.r[1] & 0xFF) ? VIDC20_BASE : 0; return 0; }
      return mkerr(0x1E6, "OS_Memory %u not supported", r);
    }
    case 0x6C: return 0;
    case 0x6D: return os_platform_features();
    case 0x6E:                                                /* OS_SynchroniseCodeAreas: translations dropped */
      if (cpu.r[0] & 1) jit_invalidate(cpu.r[1], cpu.r[2]); else jit_invalidate(0, ~0u);
      return 0;
    case 0x6F: case 0x71: {                                  /* OS_CallASWI, OS_CallASWIR12 */
      uint32_t num = n == 0x6F ? cpu.r[10] : cpu.r[12];
      if (verbose > 1) { char b[64]; fprintf(stderr, "[swi]  = %s r4=%08X r5=%08X\n", swi_name(num, b, sizeof b), cpu.r[4], cpu.r[5]); }
      err_t e = swi_call(num);
      if (verbose > 2) fprintf(stderr, "[swi]  -> r0=%08X r1=%08X r2=%08X r3=%08X r4=%08X r5=%08X\n", cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[4], cpu.r[5]);
      return e;
    }
    case 0x76: cpu.r[1] = 0; return 0;
    case 0x7A: return swi_hardware();
    case 0x69: return os_claim_processor_vector();
    case 0xC0: return convert_time(1);
    case 0xC1: return convert_time(0);
    default:
      if (n >= 0xD0 && n <= 0xEC) return convert(n);
      return mkerr(0x1E6, "SWI &%X not known", n);
  }
}

/* SWIs of modules this kernel provides itself, in place of RISC OS's: ResourceFS (its files are kept in place). */
static err_t swi_native(uint32_t num, int *found) {
  *found = 1;
  switch (num) {
    case 0x41B40: resfs_register(cpu.r[0]); return 0;           /* ResourceFS_RegisterFiles */
    case 0x41B41: resfs_deregister(cpu.r[0]); return 0;         /* ResourceFS_DeregisterFiles */
    case 0x41B42: case 0x41B43: return 0;                       /* ResourceFS_(De)RegisterFilesExternal... */
    case 0x40480: cpu.r[0] = 0x430; return 0;                   /* FPEmulator_Version: the FPA is the interpreter's */
    case 0x80681: if (own26()) return shim26_lib_init(0);      /* SharedCLibrary_LibInitAPCS_R: the 26-bit shim */
      break;                                                    /* (else the library's own, which refuses it) */
    case 0x80682: return shim26_lib_init(1);                    /* SharedCLibrary_LibInitModule: the same for a module */
  }
  if ((num & ~63u) == 0x400C0u) return swi_wimp(num);           /* the Wimp is ours (wimp.c): never RISC OS's WindowManager */
  if ((num & ~63u) == 0x40140u) return swi_sound0(num);         /* SoundDMA is ours (sound.c): there is no sound controller */
  if ((num & ~63u) == 0x41200u) return swi_socket(num);         /* the Internet module's sockets are ours (internet.c): */
  if ((num & ~63u) == 0x46000u) return swi_resolver(num);       /* the process's own, carried by OSSys's Net module */
  /* TaskManager's, from the task list: in the desktop, where RISC OS's Task Manager is always running, also for a program
   * not yet a task (a module loaded by an application's !Run lists the tasks); outside it, RISC OS's TaskManager answers. */
  if ((num & ~63u) == 0x42680u && (wimp_task_active() || in_desktop)) return swi_taskmanager(num);
  if ((num & ~63u) == 0x406C0u && wimp_task_active()) return swi_hourglass(num);  /* Hourglass: the desktop's busy pointer */
  if (num == 0x43380u) { cpu.r[0] = taskwin_on && cpu.r[0] == 0; return 0; }   /* TaskWindow_TaskInfo 0: whether the program runs in a task window */
  *found = 0;
  return 0;
}

/* ------------------------------------------------------------------------------------------------ the desktop font */

int desktop_outline;                /* Configure ▸ RISC OS's desktop font: Homerton.Medium (1) or the system font (0) */

/* RISC OS 5's default desktop font, Homerton.Medium at 12 point (the size its Wimp gives a font chosen by CMOS), found
 * in this process's Font Manager once, when first wanted: its handle, or 0 if it cannot be found. */
uint32_t desktop_font_handle(void) {
  static uint32_t handle, tried;
  if (tried) return handle;
  tried = 1;
  uint32_t r[16], psr = cpu.cpsr; memcpy(r, cpu.r, sizeof r);
  static const char name[] = "Homerton.Medium";
  uint32_t nb = heap_alloc(SYSHEAP_BASE, sizeof name);
  if (nb) {
    mem_write(nb, name, sizeof name);
    cpu.r[1] = nb; cpu.r[2] = cpu.r[3] = 192; cpu.r[4] = cpu.r[5] = 0; cpu.cpsr &= ~PSR_V;
    err_t fe = swi_call(0x40081u);                             /* Font_FindFont */
    if (!fe) handle = cpu.r[0];
    if (verbose) fprintf(stderr, "[riscos] the desktop font, Homerton.Medium: %s\n", fe ? errmsg(fe) : "found");
    heap_free(SYSHEAP_BASE, nb);
  }
  memcpy(cpu.r, r, sizeof r); cpu.cpsr = psr;
  return handle;
}

/* A Font_ call on the current font (handle 0) refused with "Undefined font handle": if the process has no current font
 * (none was ever set, the Font Manager's own first handle not being one), the desktop font is made current, as on
 * RISC OS 5, where the current font a task has not set is the Wimp's outline desktop font (the first font found, the
 * Font Manager's handle 1 at its start). 1 if it was, so that the call can be made again. */
static int font_supply(void) {
  static int busy;                                               /* (its own calls are not supplied for) */
  if (busy) return 0;
  busy = 1;
  uint32_t r[16], psr = cpu.cpsr; memcpy(r, cpu.r, sizeof r);
  int supplied = 0;
  cpu.cpsr &= ~PSR_V;                                            /* (the refusal's V, which a handler would keep) */
  if (!swi_call(0x4008Bu)) {                                     /* Font_CurrentFont */
    uint32_t h = cpu.r[0];
    int none = !h || swi_call(0x40084u);                        /* Font_ReadInfo of it (R0): an undefined one refuses */
    uint32_t d = none ? desktop_font_handle() : 0;
    if (d) { cpu.r[0] = d; supplied = !swi_call(0x4008Au); }    /* Font_SetFont */
  }
  memcpy(cpu.r, r, sizeof r); cpu.cpsr = psr;
  busy = 0;
  return supplied;
}

err_t swi_call(uint32_t n) {
  uint32_t num = n & ~0x20000u;
  if (num < 0x200) return swi_os(num);
  if (num - 0x40140u < 0xC0u) sound_touch();                    /* SoundDMA's, SoundChannels' or SoundScheduler's */
  int native;
  err_t ne = swi_native(num, &native);
  if (native) return ne;
  int found = 0;
  /* (ColourTrans_SelectTable and GenerateTable: what each table was made for, for its plotting, sprites.c.) */
  int table = (num == 0x40740u || num == 0x40763u) && cpu.r[4];
  uint32_t dest = cpu.r[2], at = cpu.r[4];
  int font = (num & ~63u) == 0x40080u;
  uint32_t in[16], psr = cpu.cpsr; if (font) memcpy(in, cpu.r, sizeof in);
  err_t e = module_swi(num, &found);
  /* "Undefined font handle", on the current font (handle 0, or a call that takes none) with none set: a call given a
   * handle of its own that is lost or invalid keeps RISC OS's error. */
  uint32_t fn = num & 63u;
  /* ReadDefn, ReadInfo, CharBBox, ReadFontMetrics take a handle in R0; Paint and ScanString only with R2's bit 8. */
  int by_handle = font && (fn == 3 || fn == 4 || fn == 0xE || fn == 0x1F || ((fn == 6 || fn == 0x21) && (in[2] & 0x100)));
  if (found && e && font && mem_rd32(e) == 0x208 && (!by_handle || !in[0]) && font_supply()) {
    memcpy(cpu.r, in, sizeof in); cpu.cpsr = psr;
    e = module_swi(num, &found);
  }
  if (found && !e && table) sprite_table_made(at, dest);
  if (found) return e;
  return mkerr(0x1E6, "SWI &%X not known", num);
}

/* RISCOS_STATS, at the end: the guest memory mapped (in the interpreter's pages of 1 MiB) and written (its 4 KiB pages
 * not all zero, which is what a browser gives real memory to) by region, the modules' code, and the process's memory. */
static uint32_t touched(uint32_t lo, uint32_t hi, uint32_t *mapped) {
  uint32_t t = 0; *mapped = 0;
  for (uint64_t p = lo >> PAGE_SHIFT; p < ((uint64_t)hi + PAGE_SIZE - 1) >> PAGE_SHIFT; p++) {
    uint8_t *m = mem_page[p]; if (!m) continue;
    *mapped += PAGE_SIZE;
    for (uint32_t o = 0; o < PAGE_SIZE; o += PAGE4K) {
      const uint64_t *w = (const uint64_t *)(m + o); uint64_t any = 0;
      for (uint32_t k = 0; k < PAGE4K / 8; k++) any |= w[k];
      if (any) t += PAGE4K;
    }
  }
  return t;
}
void mem_report(FILE *f) {
  static const struct { const char *name; uint32_t lo, hi; } rg[] = {
    { "application space", 0, MOD26_BASE - MOD26_BELOW }, { "26-bit modules' heap", MOD26_BASE - MOD26_BELOW, APP_MAX },
    { "application space above", APP_MAX, RMA_BASE }, { "RMA", RMA_BASE, RMA_BASE + RMA_SIZE },
    { "system heap, buffers", SYSHEAP_BASE, SCREEN_BASE }, { "screen", SCREEN_BASE, SPRITE_DA_BASE },
    { "system sprites", SPRITE_DA_BASE, RAMDISC_DA_BASE }, { "RAM disc", RAMDISC_DA_BASE, DA_BASE },
    { "dynamic areas", DA_BASE, IRQ_STACK_BASE }, { "stacks, sound", IRQ_STACK_BASE, 0xFC000000u },
    { "ROM modules", 0xFC000000u, 0xFFFFFFFFu } };
  uint32_t all = 0, allt = 0;
  fprintf(f, "[riscos] memory: region, mapped, written (KiB)\n");
  for (unsigned i = 0; i < sizeof rg / sizeof *rg; i++) {
    uint32_t m, t = touched(rg[i].lo, rg[i].hi, &m);
    if (m) fprintf(f, "[riscos]   %-24s %7u %7u\n", rg[i].name, m >> 10, t >> 10);
    all += m; allt += t;
  }
  fprintf(f, "[riscos]   %-24s %7u %7u\n", "guest memory", all >> 10, allt >> 10);
  for (int i = 0; i < nareas; i++) {
    uint32_t m, t = touched(areas[i].base, areas[i].base + areas[i].max, &m);
    fprintf(f, "[riscos]   area %d \"%s\": size %u, max %u, mapped %u, written %u (KiB)\n", areas[i].number, areas[i].name,
            areas[i].size >> 10, areas[i].max >> 10, m >> 10, t >> 10);
  }
  fprintf(f, "[riscos]   RMA in use %u KiB\n", heap_used(RMA_BASE) >> 10);
  fprintf(f, "[riscos]   pages given past the slot %u, the RMA's heap %u, the screen's area %u%s\n", mem_beyond[0], mem_beyond[1], mem_beyond[2],
          mem_all ? " (all mapped at the start)" : "");
  fprintf(f, "[riscos] modules: title, base, bytes\n");
  uint32_t rom, own; modules_report(f, &rom, &own);
  fprintf(f, "[riscos]   ROM modules' code %u KiB, others' %u KiB\n", rom >> 10, own >> 10);
#ifdef __wasm__
  { uint32_t end = (uint32_t)__builtin_wasm_memory_size(0) * 65536u, t = 0;
    for (uint32_t o = PAGE4K; o < end; o += PAGE4K) {
      const uint64_t *w = (const uint64_t *)(uintptr_t)o; uint64_t any = 0;
      for (uint32_t k = 0; k < PAGE4K / 8; k++) any |= w[k];
      if (any) t += PAGE4K;
    }
    fprintf(f, "[riscos] wasm memory %u KiB, written %u KiB\n", end >> 10, t >> 10); }
#endif
}

/* ------------------------------------------------------------------------------------------------ start */

void kernel_init(void) {
  arm_reset(&cpu);
  if (mem_all) {
    mem_map(0, app_end);
    mem_map(RMA_BASE, RMA_SIZE);
    mem_map(IRQ_STACK_BASE, PAGE_SIZE); mem_map(SVC_STACK_BASE, PAGE_SIZE); mem_map(ABT_STACK_BASE, PAGE_SIZE); mem_map(UND_STACK_BASE, PAGE_SIZE);
    mem_map(SOUND_WS, SOUND_WS_SIZE);
  }
  /* The desktop font by CMOS, as RISC OS 5 configures it: WimpFont 8, the ROM's seventh font, Homerton.Medium. */
  if (desktop_outline) cmos[0x8C] = (uint8_t)((cmos[0x8C] & ~0x1Eu) | 8u << 1);
  mem_map(RMA_BASE, 1);              /* (its heap's header: the rest as the heap grows) */
  mem_map(SYSHEAP_BASE, SYSHEAP_SIZE);
  mem_map(KBUF_BASE, PAGE_SIZE);
  mem_map(KPAGE, PAGE_SIZE);
  for (uint32_t i = 0; i < TRAP_COUNT; i++) mem_wr32(TRAP_ADDR(i), 0xEF000000u | (TRAP_SWI_BASE + i));
  mem_wr32(0, 0xEF000000u | (TRAP_SWI_BASE + TRAP_PV_BRANCH0));   /* the branch through zero vector, at 0 */
  hal_init();
  procvec_reset();
  for (uint32_t i = 0; i < 5; i++) mem_wr32(PLATFEAT_IRQDELAY + 4 * i, 0xE1A00000u);   /* MOV r0, r0 */
  mem_wr32(PLATFEAT_IRQDELAY + 20, 0xE1A0F00Eu);                                     /* MOV pc, lr */
  mem_wr32(KEXIT, 0xEF000011u);                                                      /* SWI OS_Exit */
  heap_init(RMA_BASE, RMA_SIZE);
  heap_init(SYSHEAP_BASE, SYSHEAP_SIZE);
  env_defaults();
  reset_stacks();
  arm_set_mode(&cpu, MODE_SVC);
  time_5byte(start_time);
  memcpy(clock_base, (uint8_t[5]){ 0 }, 5); clock_mono = monotonic_cs();
  osbyte_vars[229] = 0;
}

/* The top level: runs a command (oneshot) or the supervisor's prompt, and whatever they start. */
int kernel_main(const char *command) {
  int k = setjmp(top_jb);
  if (k == TOP_RUN) { arm_run(&cpu); fprintf(stderr, "riscos: internal error: the top level returned\n"); return 70; }
  if (k == TOP_SUPERVISOR && top_by_exit && obey_pending()) {
    /* An application that an Obey file started has ended: the Obey file goes on. */
    top_by_exit = 0; ncallbacks = 0;
    env_defaults(); task_is26 = 0; shim26_reset();
    arm_set_mode(&cpu, MODE_SVC); reset_stacks();
    err_t e = obey_continue();
    vdu_flush();
    if (taskwin_on) { if (e) taskwin_error(errmsg(e)); taskwin_finished(); }
    if (oneshot) { if (e) { oneshot_error(e); return 1; } return 0; }
    if (e) { const char *m = errmsg(e); for (const char *p = m; *p; p++) vdu_wrch((uint8_t)*p); vdu_wrch(10); vdu_wrch(13); }
    cli_supervisor();
    return 0;
  }
  top_by_exit = 0;
  if (k == TOP_SUPERVISOR) {
    obey_abandon(0);
    cli_claimant_depth = 0;
    fs_close_all();
    ncallbacks = 0;
    if (oneshot && task_rerun[0]) {
      /* A module's task that started itself again in a new task (wimp.c): this process is that task. */
      char again[1024]; snprintf(again, sizeof again, "%s", task_rerun); task_rerun[0] = 0;
      env_defaults(); task_is26 = 0; shim26_reset();
      arm_set_mode(&cpu, MODE_SVC); reset_stacks();
      snprintf(env_cmdline, sizeof env_cmdline, "%s", again);
      err_t e = cli_vectored(again);
      vdu_flush();
      if (e) { oneshot_error(e); return 1; }
      return 0;
    }
    if (taskwin_on) { env_defaults(); task_is26 = 0; shim26_reset(); arm_set_mode(&cpu, MODE_SVC); reset_stacks(); taskwin_finished(); }
    if (oneshot) { vdu_flush(); return top_status; }
    env_defaults(); shim26_reset();
  }
  if (k == TOP_START && command) {
    oneshot = 1;
    snprintf(env_cmdline, sizeof env_cmdline, "%s", command);
    err_t e = cli_vectored(command);
    vdu_flush();
    if (e) { oneshot_error(e); return 1; }
    return 0;
  }
  task_is26 = 0;
  arm_set_mode(&cpu, MODE_SVC);
  cli_supervisor();
  return 0;
}
