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
 *
 * A 26-bit C module (linked with the old module stubs) is served the same way: SharedCLibrary_LibInitModule is
 * answered by LibInitModuleAPCS_32 on our vectors, its calls into the library leave the 26-bit SVC mode for the
 * 32-bit one through the same veneers, and the library's calls back into it (its handlers, qsort's comparison) put it
 * back in the 26-bit SVC mode: its code lies in a part of the RMA of its own (svc26_lo), so the interpreter knows it.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <string.h>

/* A library entry's veneer is fixed by its chunk and index (the library's routines do not move), so the veneers are
 * shared by every client, programs and modules alike, and outlive each program. */
#define MAX_VENEERS 4096
#define CHUNK_SLOTS 455                      /* chunks 1 to 9, each its own run of veneers */
static uint32_t target[MAX_VENEERS];
static uint8_t splits[MAX_VENEERS];          /* the stack-extension entries, after which the stack pointer has moved */

/* Two shadow stacks: the user mode's (a program, on its own stack) and the SVC mode's (modules, on the SVC stack),
 * each kept in its stack's order. */
typedef struct { uint32_t ret, flags, mode, sp, split, jmpbuf, scanf; } Frame;
typedef struct { Frame f[512]; int n; } Shadow;
static Shadow shadow[2];

int shim26_active;

/* setjmp and longjmp (the C library's chunk, entries 130 and 131). A 26-bit client's jmp_buf keeps v1 to v6, then fp,
 * sp and sl (the old APCS-A order, which the 26-bit library kept), then the PC with its PSR, then f4 to f7; the 32-bit
 * library's keeps sl, fp and sp in that order, and its setjmp keeps the return address it was given (here our trap).
 * So a 26-bit client's setjmp is put into its own form on return, and its longjmp is given a copy in the library's
 * form (its own buffer may be used again). The FP registers lie alike in both. */
#define SJ_ENTRY      (CHUNK_SLOTS + 130)
#define LJ_ENTRY      (CHUNK_SLOTS + 131)
#define JMPBUF_WORDS  22
static uint32_t lj_copy;                     /* the library's form of the buffer a longjmp was given, in the RMA */

/* scanf, fscanf and sscanf (the C library's chunk, entries 94 to 96). The 26-bit libraries let "%[...]" match no
 * characters, storing an empty string and going on; RISC OS 5's refuses it, as ISO C does, ending the conversion
 * (rd_string_map in its c/scanf: "if (charcount == 0) return CVTFAIL"). Programs written for the old libraries count
 * on it ("%[^,],%d" over "x,0"). So while a 26-bit client's scanf runs, the branch that leaves on an empty match is
 * made a no-op: the routine then stores the empty string and returns 0 characters, as the old ones did. It is put
 * back when the call returns, so 32-bit programs and modules never see it. The branch is found by the code around it; if a library lacks it, it is left alone. */
#define SCANF_FIRST   (CHUNK_SLOTS + 94)
#define SCANF_LAST    (CHUNK_SLOTS + 96)
static const uint32_t empty_map[8] = {
  0xE3550000u,                               /* CMP     r5, #0          charcount */
  0x03E00001u,                               /* MVNEQ   r0, #1          CVTFAIL */
  0x0A000003u,                               /* BEQ     return          (the branch made a no-op) */
  0xE3580000u,                               /* CMP     r8, #0          storing? */
  0x03A00000u, 0x05C60000u,                  /* MOVEQ r0, #0; STREQB r0, [r6]   the string's terminator */
  0xE1A00005u,                               /* MOV     r0, r5 */
  0xE91BABF0u };                             /* LDMDB   fp, {r4-r9, fp, sp, pc} */
#define NOP 0xE1A00000u                      /* MOV r0, r0 */
static uint32_t empty_at;                    /* the branch's address, once found */
static int empty_depth, empty_missing;

static void scanf_begin(void) {
  if (empty_depth++) return;
  if (!empty_at || mem_rd32(empty_at) != empty_map[2]) {
    empty_at = 0;
    uint32_t b, len;
    if (module_extent("SharedCLibrary", &b, &len))
      for (uint32_t a = b; a + sizeof empty_map <= b + len && !empty_at; a += 4) {
        int i = 0;
        while (i < 8 && mem_rd32(a + 4u * (uint32_t)i) == empty_map[i]) i++;
        if (i == 8) empty_at = a + 8;
      }
    if (empty_at && verbose) fprintf(stderr, "[riscos] 26-bit shim: an empty %%[ match allowed in scanf (&%08X)\n", empty_at);
    if (!empty_at) {
      if (!empty_missing) fprintf(stderr, "[riscos] 26-bit shim: this SharedCLibrary's scanf is not the one known: an empty %%[ match fails\n");
      empty_missing = 1;
      return;
    }
  }
  mem_wr32(empty_at, NOP);
  jit_invalidate(empty_at, empty_at + 3);    /* (and the translator's code of it) */
}

static void scanf_end(void) {
  if (empty_depth <= 0 || --empty_depth) return;
  if (empty_at && mem_rd32(empty_at) == NOP) { mem_wr32(empty_at, empty_map[2]); jit_invalidate(empty_at, empty_at + 3); }
}

int shim26_is_veneer(uint32_t num) { return num >= VENEER_SWI_BASE && num < VENEER_SWI_BASE + MAX_VENEERS; }

/* A frame taken off a shadow stack, whether returned through or dead. */
static Frame pop(Shadow *sh) {
  Frame f = sh->f[--sh->n];
  if (f.scanf) scanf_end();
  return f;
}

static void push(Shadow *sh, Frame f) {
  /* Frames deeper than this call's stack pointer are dead (a longjmp went past them). */
  while (sh->n && sh->f[sh->n - 1].sp < f.sp) pop(sh);
  if (sh->n == (int)(sizeof sh->f / sizeof *sh->f)) {
    if (sh->f[0].scanf) scanf_end();
    memmove(sh->f, sh->f + 1, sizeof sh->f - sizeof *sh->f); sh->n--;
  }
  sh->f[sh->n++] = f;
}

void shim26_call(uint32_t num) {
  uint32_t k = num - VENEER_SWI_BASE;
  if (!target[k]) {
    err_t e = mkerr(0x1E6, "SWI &%X not known", num);
    raise_error(e, cpu.r[15]);
  }
  if (k == LJ_ENTRY) {
    if (!lj_copy) lj_copy = heap_alloc(RMA_BASE, 4 * JMPBUF_WORDS);
    if (lj_copy) {
      uint32_t b = cpu.r[0], w[JMPBUF_WORDS];
      for (int i = 0; i < JMPBUF_WORDS; i++) w[i] = mem_rd32(b + 4u * (uint32_t)i);
      uint32_t fp = w[6], sp = w[7], sl = w[8];
      w[6] = sl; w[7] = fp; w[8] = sp;
      for (int i = 0; i < JMPBUF_WORDS; i++) mem_wr32(lj_copy + 4u * (uint32_t)i, w[i]);
      cpu.r[0] = lj_copy;
    }
  }
  Frame f;
  f.jmpbuf = k == SJ_ENTRY ? cpu.r[0] : 0;
  f.mode = cpu.cpsr & 0x1F;
  if (arm_is26(&cpu)) { f.ret = cpu.r[14] & PC26_MASK; f.flags = cpu.r[14] & 0xF0000000u; }
  else { f.ret = cpu.r[14]; f.flags = cpu.cpsr & 0xF0000000u; }
  f.sp = cpu.r[13]; f.split = splits[k];
  f.scanf = k >= SCANF_FIRST && k <= SCANF_LAST;
  push(&shadow[(f.mode & 3) != 0], f);
  if (f.scanf) scanf_begin();
  if (arm_is26(&cpu)) arm_set_mode(&cpu, (f.mode & 3) == 0 ? MODE_USR : MODE_SVC);
  cpu.r[14] = TRAP_ADDR(TRAP_VENEER_RET);
  cpu.r[15] = target[k];
}

void shim26_return(void) {
  Shadow *sh = &shadow[(cpu.cpsr & 3) != 0];
  uint32_t sp = cpu.r[13];
  /* The stack extension comes back on a new chunk of stack, its frame's stack pointer left behind on the old. */
  int split = sh->n && sh->f[sh->n - 1].split;
  while (!split && sh->n && sh->f[sh->n - 1].sp < sp) pop(sh);
  if (!sh->n || (!split && sh->f[sh->n - 1].sp != sp)) {
    err_t e = mkerr(0x1E6, "Internal error: a library call from 26-bit code returned with its stack changed");
    raise_error(e, cpu.r[15]);
  }
  Frame f = pop(sh);
  arm_set_mode(&cpu, f.mode);
  arm_set_flags(&cpu, f.flags);
  cpu.r[15] = f.ret;
  if (f.jmpbuf) {                            /* setjmp: the buffer in the 26-bit library's form (see the top) */
    uint32_t b = f.jmpbuf, sl = mem_rd32(b + 24), fp = mem_rd32(b + 28), sp = mem_rd32(b + 32);
    mem_wr32(b + 24, fp); mem_wr32(b + 28, sp); mem_wr32(b + 32, sl);
    mem_wr32(b + 36, arm_is26(&cpu) ? arm_r15_26(&cpu, f.ret) : f.ret);
  }
}

/* The 32-bit library entering 26-bit code (see the top): a program's in the user mode, a module's in SVC mode. Back
 * to the 26-bit mode, and a call's return through the trap. */
void kernel_enter26(Arm *s) {
  uint32_t lr = s->r[14], pc = s->r[15];
  if ((s->cpsr & 0x1F) == MODE_IRQ) {
    /* A voice entered by the sound system's channel handler, which stacked the address to return to (out of a 26-bit
       PC's reach) and jumped: the voice's return through it is noted, as a call's, for kernel_leave26. */
    arm_set_mode(s, MODE_IRQ26);
    uint32_t ret = mem_rd32(s->r[13]);
    if (ret & ~PC26_MASK & ~3u) { Frame f = { ret, s->cpsr & 0xF0000000u, MODE_IRQ, s->r[13], 0, 0, 0 }; push(&shadow[1], f); }
    return;
  }
  int svc = (s->cpsr & 0x1F) == MODE_SVC;
  arm_set_mode(s, svc ? MODE_SVC26 : MODE_USR26);                /* (the same registers as the 32-bit mode) */
  if (pc & ~PC26_MASK) {
    /* A 26-bit return address, flags and all, that the module stacked and the library returned through (as
       _kernel_moduleinit does): the flags and I and F are put back, as the module's own return would have. */
    s->cpsr = (s->cpsr & ~(0xF0000000u | PSR_I | PSR_F)) | (pc & 0xF0000000u) | ((pc >> 20) & (PSR_I | PSR_F));
    s->r[15] = pc & PC26_MASK;
    return;
  }
  if (lr & ~PC26_MASK & ~3u) {                                    /* beyond a 26-bit PC: a call from the library */
    Frame f = { lr, s->cpsr & 0xF0000000u, svc ? MODE_SVC : MODE_USR, s->r[13], 0, 0, 0 };
    push(&shadow[svc], f);
    s->r[14] = arm_r15_26(s, TRAP_ADDR(TRAP_VENEER_RET));
  } else if (svc && (lr >> PAGE_SHIFT) == (KPAGE >> PAGE_SHIFT)) {
    s->r[14] = arm_r15_26(s, lr);                                 /* a trap of ours: returned to in the same mode */
  }
}

/* 26-bit module code going outside its range in the 26-bit SVC mode. Most often a call (a trap of ours, a 26-bit
 * program's code), but it may be a return to the 32-bit code that called it, made not through R14 but by loading the
 * PC from where that code stacked it: SoundChannels calls a voice generator so (it stacks the PC, then jumps), and the
 * generator's LDMFD sp!, {..., pc} cut the address to 26 bits. Such a return is known by its address, the 26-bit part
 * of the return address of the call on top of the SVC mode's shadow stack (within a word or two: the stacked PC and
 * R14 may differ by one instruction): the address is made whole again and the 32-bit SVC mode put back. The flags
 * stay as they are, as a 32-bit return by LDM leaves them. */
void kernel_leave26(Arm *s) {
  Shadow *sh = &shadow[1];
  if (!sh->n) return;
  Frame *f = &sh->f[sh->n - 1];
  if (f->mode != ((s->cpsr & 0x1F) | 0x10u) || !(f->ret & ~PC26_MASK & ~3u)) return;
  uint32_t pc = (f->ret & ~PC26_MASK) | (s->r[15] & PC26_MASK);
  if (pc - f->ret + 8u > 16u) return;
  sh->n--;
  arm_set_mode(s, f->mode);
  s->r[15] = pc;
}

/* A new program, or none: the shim is off for programs until one starts the library through LibInitAPCS_R. (The
 * veneers stay: modules' are in use, and every client's are the same.) The SVC stack starts again with the program. */
void shim26_reset(void) {
  shim26_active = 0; shadow[0].n = shadow[1].n = 0;
  if (empty_depth) { empty_depth = 1; scanf_end(); }
  cpu.enter26_lo = cpu.enter26_hi = 0;
}

/* SharedCLibrary_LibInitAPCS_R (or LibInitModule, for a module), answered by starting the library as for APCS-32
 * (LibInitAPCS_32, LibInitModuleAPCS_32) on vectors of ours. */
err_t shim26_lib_init(int module) {
  uint32_t desc = cpu.r[0];
  int nchunks = 0;
  while (nchunks < 16 && mem_rd32(desc + 20u * (uint32_t)nchunks) != 0xFFFFFFFFu) nchunks++;
  if (nchunks == 16) return mkerr(0x800E86, "Application is not 32-bit compatible (bad stub description)");
  uint32_t vec[16], n[16];
  for (int c = 0; c < nchunks; c++) {
    uint32_t d = desc + 20u * (uint32_t)c, id = mem_rd32(d);
    n[c] = (mem_rd32(d + 8) - mem_rd32(d + 4)) / 4;
    if (id < 1 || id > MAX_VENEERS / CHUNK_SLOTS || n[c] > CHUNK_SLOTS)
      return mkerr(0x1E6, "Library chunk %u is not known to the 26-bit shim", id);
  }
  uint32_t fake = heap_alloc(RMA_BASE, 20u * (uint32_t)nchunks + 4);
  if (!fake) return mkerr(0x184, "Not enough room in the RMA for the 26-bit shim");
  for (int c = 0; c < nchunks; c++) {
    uint32_t d = desc + 20u * (uint32_t)c;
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
  err_t e = module_swi(module ? 0x80684 : 0x80683, &found);
  if (!found) e = mkerr(0x1E6, "SharedCLibrary is not available");
  uint32_t out0 = cpu.r[0];
  int count = 0;
  for (int c = 0; c < nchunks && !e; c++) {
    uint32_t base = mem_rd32(desc + 20u * (uint32_t)c + 4), id = mem_rd32(desc + 20u * (uint32_t)c);
    for (uint32_t i = 0; i < n[c]; i++) {
      uint32_t k = (id - 1) * CHUNK_SLOTS + i;
      target[k] = mem_rd32(vec[c] + 4 * n[c] + 4 * i);
      /* (_kernel_stkovf_split_0frame and _kernel_stkovf_split in the kernel's chunk, and the C library's names for
         them, x$stack_overflow and x$stack_overflow_1) */
      splits[k] = (id == 1 && (i == 27 || i == 28)) || (id == 2 && (i == 4 || i == 5));
      mem_wr32(base + 4 * i, 0xEF000000u | (VENEER_SWI_BASE + k));
      count++;
    }
  }
  for (int c = 0; c < nchunks; c++) if (vec[c]) heap_free(RMA_BASE, vec[c]);
  heap_free(RMA_BASE, fake);
  if (e) return e;
  if (verbose) fprintf(stderr, "[riscos] 26-bit shim: %d library entries in %d chunks for a %s\n", count, nchunks, module ? "module" : "program");
  cpu.r[0] = out0;
  if (module) return 0;
  /* The task's handlers are now the library's, which run in the 32-bit modes. */
  task_is26 = 0;
  shim26_active = 1;
  cpu.enter26_lo = APP_BASE; cpu.enter26_hi = APP_MAX;
  return 0;
}
