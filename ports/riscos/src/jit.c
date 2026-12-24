/* The ARM translator: hot ARM code turned into WebAssembly while it runs. Written for OSSys from the ARM Architecture
 * Reference Manual's descriptions and arm.c's own semantics; no other translator's code is used.
 *
 * A block runs from an address entered by a taken branch to the first instruction that writes the PC (B, BL, a data
 * processing instruction, LDR or LDM to R15), to an instruction not translated (SWIs, floating point, MSR but of the
 * flags alone, coprocessors, LDM and STM with ^ but where noted below, SWP...), to 64 instructions, or to a 4 KiB granule's end, whichever
 * is first.
 * Conditional instructions stay inside it as ifs. Each block is a WebAssembly function (budget) -> budget: it keeps the
 * registers it uses in locals for its length (all loaded at its start, the ones it writes stored at every exit) and
 * N, Z, C and V in locals, a flag computed only where a later instruction or an exit may read it. Memory goes through
 * the interpreter's table of 1 MiB pages; a null page writes the exact state back (registers, flags, R15 = the
 * instruction + 8) and calls jit_abort, which counts the instructions and raises the abort as the interpreter would,
 * by longjmp (a WebAssembly exception under -ossys-sjlj, which passes through generated frames).
 *
 * Blocks entered about 50 times (RISCOS_JIT_HOT; the interpreter asks about one entry in eight, jit_wanted in jit.h)
 * are compiled in batches of up to 48, one module each (ossys_code_load).
 * A block goes on to the next by a tail call through the table: a direct exit through a link word, filled by jit_chain
 * the first time; an indirect one (MOV pc, lr; LDR pc; LDM ..., pc) through a small cache of targets. A block's start
 * checks the budget, so that the interpreter's poll (sound, the screen, Escape, the desktop) comes as often as it
 * does without translation. A block with too little budget left, at a target not translated or an instruction not
 * translated, goes back to the interpreter.
 *
 * Code is translated from JIT_LO upward: applications, the RMA, dynamic areas, the ROM modules.
 *
 * In the 26-bit modes too (the shim's, ADR 0084): a block is keyed by its address and the mode it runs in, in the key's
 * low bits (kbits: 0 the 32-bit modes, 1 the 26-bit user mode, 3 the 26-bit privileged ones), so that 26-bit and
 * 32-bit code at one address are never confused, and the key's mode is the block's throughout: nothing inside a block
 * changes the mode, which changes only at its exit, by jit_psr26, back to jit_enter, which looks the next block up in
 * the new mode. In a 26-bit block R15 read as an operand carries the PSR as arm.c's arm_r15_26 makes it (DP's Rm, STR
 * and STM of the PC, BL's R14); a write of the PC is arm.c's pc26: MOVS pc and LDM ^ with the PC take the flags (in the
 * user mode) or the whole PSR (by jit_psr26, where I, F or the mode change), TEQP and the like likewise, and under
 * the shim a user-mode return with I and F set enters the 32-bit library as arm.c's does. The shim's checks where the
 * PC changes page (arm_run) come only where blocks start, since a block stays inside a granule; quiet26 makes them
 * there, at entry and when a link is made. Left to the interpreter in the 26-bit modes, as in the 32-bit ones: LDM and
 * STM with ^ in a privileged mode but a load of the PC (the user bank), SWIs, floating point, MSR and MRS of the SPSR,
 * SWP, LDRD and STRD, coprocessors and media instructions. RISCOS_JIT26=0 leaves 26-bit code to the interpreter.
 *
 * What may change translated code:
 * - generated code's stores: they go through wtab, by 4 KiB granule (Gran), null where the granule holds translated
 *   code; there jit_wslow drops the blocks the store overwrites, and the block goes back to the interpreter after
 *   that store, so that a block writing its own instructions runs what it wrote, as the processor would;
 * - the interpreter's stores: in a page holding translated code (mem_code), one to a granule holding it (jit_gbits) is
 *   noted in jit_ring, inline (arm.h's JIT_NOTE), and treated as the kernel's writes are:
 * - the kernel's writes (mem_ptr, mem_write: mem_touch): the granules they reach are marked, and before translated code
 *   next runs (jit_enter) each block there is compared with the instructions it was made from, kept in wpool;
 * - the kernel replacing code (a module's loading and killing, mem_unmap, OS_SynchroniseCodeAreas, the 26-bit shim's
 *   scanf patch): jit_invalidate.
 * A block dropped three times by overwrites stays interpreted. A change of the shim's ranges, which links and the
 * 26-bit blocks were made under, flushes everything.
 *
 * RISCOS_JIT=0 turns it off; RISCOS_JIT_RANGE=rom keeps it to the ROM modules' range (stage 1's); RISCOS_JIT_HOT=n sets
 * the threshold; RISCOS_STATS reports what it did, and where 26-bit code went back to the interpreter, by kind.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "jit.h"
#include <stdlib.h>
#include <string.h>

int jit_exit;
JitMap *jit_map;
uint8_t jit_tick[JIT_TICKN], jit_every = 1;
uint16_t mem_code[1u << (32 - PAGE_SHIFT)];
uint32_t *jit_gbits, jit_ring[JIT_RINGN], jit_nring;

#ifndef __wasm__

uint32_t jit_lo = ~0u;
void mem_touch(uint32_t a, uint32_t n) { (void)a; (void)n; }
void mem_touch_write(uint32_t a, uint32_t n) { (void)a; (void)n; }
void jit_sync_page(uint32_t p) { (void)p; }
uint32_t jit_enter(Arm *s, uint32_t pc, uint32_t budget) { (void)s; (void)pc; return budget; }
void jit_invalidate(uint32_t lo, uint32_t hi) { (void)lo; (void)hi; }
void jit_report(FILE *f) { (void)f; }
void jit_configure(uint32_t lo, int hot) { (void)lo; (void)hot; }
#ifdef JIT_CHECK
uint32_t jit_ref; jmp_buf *jit_ref_jmp; unsigned long jit_checked, jit_mismatches, jit_selfmod;
#endif

#else

#include <time.h>
#include <ossys/code.h>

uint32_t jit_lo = JIT_LO;

#define MAXN 64                 /* instructions in a block at most */
#define GRANULE 4096u           /* a block never crosses one (stage 2's write guard works in these) */
#define BATCH 48
#define ENT_BITS 14
#define ENTN (1u << ENT_BITS)   /* entries: every address counted, translated or refused */
#define MAPN JIT_MAPN           /* the cache of targets: direct-mapped */
#define NBLK 16384              /* blocks translated, until everything is flushed */
#define NWORDS (1u << 17)       /* their instructions, kept to compare with memory (mem_touch) */
#define SUSPN 1024              /* granules the kernel or the interpreter may have changed, to look at again */
#define NLINK 65536             /* link words */
#define NMOD 2048               /* modules loaded */
#define DROPS 3                 /* a block dropped this often stays interpreted */

enum { FN_NONE = 0, FN_NEVER = -1, FN_QUEUED = -2 };
typedef struct { uint32_t key; int32_t fn, blk; uint16_t count; uint8_t drops, pad; } Ent;
typedef JitMap Map;
typedef struct {
  uint32_t start, end;          /* the bytes translated: [start, end) */
  int32_t ent, mod, links;      /* its entry (-1 once dropped), its module, the first link word that leads to it */
  int32_t gnext;                /* the next block in its granule, + 1 */
  uint32_t wofs;                /* its instructions in wpool */
} Blk;
/* A 4 KiB granule of a page holding translated code: its blocks (a list through gnext, + 1), how many, and whether the
 * kernel may have written to it since it was last looked at. The generated stores read n (offset 4). */
typedef struct { int32_t first; uint16_t n; uint8_t suspect, pad; } Gran;
typedef struct { int32_t first, live; } Mod;

static Arm *cpu_;
static int ready, configured, off, hot = 50;
static uint32_t jit_last;       /* the interpreter's budget at jit_enter: what an abort counts from */
static Ent *ent; static unsigned ent_used;
static Map *jmap;
static Blk *blk; static int nblk, nlive;
static uint32_t *link_fn; static int32_t *link_next; static int nlink;
static Mod mods[NMOD]; static int nmod;
static int32_t pend[BATCH]; static int npend;
static Gran *gran[1u << (32 - PAGE_SHIFT)];      /* each page's 256 granules, once it has held code */
static uint32_t *wpool; static uint32_t nwords;
static uint32_t susp[SUSPN]; static int nsusp, susp_all;
static int jit_dropped;                         /* a generated store dropped translated code */
/* Generated code's table for stores, by 4 KiB granule: the granule's memory, or null where it holds translated code (or
 * is not mapped), so that a store elsewhere in a page holding code costs no more than in any other page. */
static uint8_t **wtab;
static uint32_t ranges26[4];                    /* the 26-bit shim's ranges the translations were made under */
static int no26;                                /* RISCOS_JIT26=0: 26-bit code left to the interpreter */
/* A block is keyed by its address and the mode it runs in, in the address's low bits: 0 for the 32-bit modes, 1 for
 * the 26-bit user mode, 3 for the 26-bit privileged modes. kbits is the block's while it is decoded and written. */
static uint32_t kbits;
static inline uint32_t mode_bits(uint32_t cpsr) { return (cpsr & 0x10) ? 0 : (cpsr & 3) ? 3 : 1; }
static struct { unsigned long blocks, blocks26, entries26, modules, bytes, insns, entries, offered, chained, drops, flushes, never, failed, guarded, verified, changed; double secs; } st;

static void flush_all(void);

static void configure(void) {
  const char *e;
  configured = 1;
  if ((e = getenv("RISCOS_JIT")) && !strcmp(e, "0")) off = 1;
  if ((e = getenv("RISCOS_JIT_HOT")) && atoi(e) > 0) hot = atoi(e);
  if ((e = getenv("RISCOS_JIT_RANGE")) && !strcmp(e, "rom")) jit_lo = JIT_ROM_LO;   /* stage 1's range alone */
  if ((e = getenv("RISCOS_JIT26")) && !strcmp(e, "0")) no26 = 1;
  jit_every = hot >= 32 ? 8 : 1;
}

void jit_configure(uint32_t lo, int h) {
  configured = 1; off = 0;
  jit_lo = lo;
  if (h > 0) hot = h;
  jit_every = hot >= 32 ? 8 : 1;
  memset(jit_tick, 0, sizeof jit_tick);
  if (ready) flush_all();       /* (a test's code is new each time: nothing of the last, its back-off included) */
}

static int setup(Arm *s) {
  if (!configured) configure();
  if (off) return 0;
  ent = calloc(ENTN, sizeof *ent); jmap = calloc(MAPN, sizeof *jmap); blk = calloc(NBLK, sizeof *blk);
  link_fn = calloc(NLINK, sizeof *link_fn); link_next = calloc(NLINK, sizeof *link_next); wpool = malloc(NWORDS * 4);
  wtab = calloc(1u << 20, sizeof *wtab); jit_gbits = calloc(1u << 15, 4);
  if (!ent || !jmap || !blk || !link_fn || !link_next || !wpool || !wtab || !jit_gbits) return 0;
  for (uint32_t p = 0; p < (1u << (32 - PAGE_SHIFT)); p++) if (mem_page[p]) jit_sync_page(p);
  jit_map = jmap;
  cpu_ = s;
  ready = 1;
  return 1;
}

static Ent *find(uint32_t key, int add) {
  if (!key) return 0;
  for (unsigned i = (key * 0x9E3779B1u) >> (32 - ENT_BITS);; i = (i + 1) & (ENTN - 1)) {
    if (ent[i].key == key) return &ent[i];
    if (!ent[i].key) {
      if (!add || ent_used >= ENTN / 4 * 3) return 0;
      ent_used++;
      ent[i].key = key; ent[i].blk = -1;
      return &ent[i];
    }
  }
}

static void flush_all(void) {
  for (int i = 0; i < nmod; i++) if (mods[i].live) ossys_code_unload(mods[i].first);
  memset(ent, 0, ENTN * sizeof *ent); memset(jmap, 0, MAPN * sizeof *jmap); memset(link_fn, 0, NLINK * sizeof *link_fn);
  ent_used = 0; nblk = nlive = nlink = nmod = npend = 0;
  for (uint32_t p = 0; p < (1u << (32 - PAGE_SHIFT)); p++)
    if (gran[p]) { memset(gran[p], 0, 256 * sizeof(Gran)); memset(&jit_gbits[p << 3], 0, 32); mem_code[p] = 0; jit_sync_page(p); }
  nwords = 0; nsusp = susp_all = 0; jit_nring = 0;
  st.flushes++;
}

/* Drops block b; counted (an overwrite seen by the guard or on looking again, not the kernel's own invalidation of
 * code it is replacing) towards the back-off. */
static void drop(int b, int counted) {
  Blk *k = &blk[b];
  if (k->ent < 0) return;
  Ent *e = &ent[k->ent];
  Map *m = &jmap[(e->key >> 2) & (MAPN - 1)];
  if (m->key == e->key) { m->key = 0; m->fn = 0; }
  for (int l = k->links; l >= 0; l = link_next[l]) link_fn[l] = 0;
  if (counted && e->drops < 255) e->drops++;
  e->fn = e->drops >= DROPS ? FN_NEVER : FN_NONE;
  e->count = 0; e->blk = -1;
  if (!--mods[k->mod].live) ossys_code_unload(mods[k->mod].first);
  Gran *g = &gran[k->start >> PAGE_SHIFT][(k->start >> 12) & 255];
  int32_t *pp = &g->first;
  while (*pp && *pp != b + 1) pp = &blk[*pp - 1].gnext;
  if (*pp) *pp = k->gnext;
  if (!--g->n) {
    uint32_t p = k->start >> PAGE_SHIFT, gi = k->start >> 12;
    if (mem_page[p]) wtab[gi] = mem_page[p] + (k->start & 0xFF000u);
    jit_gbits[gi >> 5] &= ~(1u << (gi & 31));
    mem_code[p]--;
  }
  k->ent = -1;
  nlive--; st.drops++;
}

void jit_invalidate(uint32_t lo, uint32_t hi) {
  if (!ready) return;
  if (!lo && hi == ~0u) { if (nblk || ent_used) flush_all(); return; }   /* (everything: as new) */
  for (int b = 0; b < nblk && nlive; b++)
    if (blk[b].ent >= 0 && blk[b].start <= hi && blk[b].end - 1 >= lo) drop(b, 0);
  /* (An address refused because of what was there may be translatable now: asked again, its back-off forgotten.) */
  if (hi - lo >= GRANULE)
    for (unsigned i = 0; i < ENTN; i++)
      if (ent[i].fn == FN_NEVER && ent[i].key >= lo && ent[i].key <= hi) ent[i].fn = FN_NONE, ent[i].count = 0, ent[i].drops = 0;
}

/* ---- The write guard ------------------------------------------------------------------------------------------- */

static Gran *gran_of(uint32_t a, int make) {
  uint32_t p = a >> PAGE_SHIFT;
  if (!gran[p]) { if (!make || !(gran[p] = calloc(256, sizeof(Gran)))) return 0; }
  return &gran[p][(a >> 12) & 255];
}

/* wtab's entries for page p, from mem_page (arm.c's mem_sync calls this whenever the page changes). */
void jit_sync_page(uint32_t p) {
  if (!wtab) return;
  uint8_t *m = mem_page[p];
  for (uint32_t g = 0; g < 256; g++) wtab[(p << 8) | g] = m && !(gran[p] && gran[p][g].n) ? m + (g << 12) : 0;
}

/* Generated code's store of size bytes at a (aligned) into a granule holding translated code: the blocks it overwrites
 * are dropped, and the block goes back to the interpreter after that store (jit_dropped). */
static void jit_stored(uint32_t a, uint32_t size) {
  Gran *g = gran_of(a, 0);
  if (!g || !g->n) return;
  for (int32_t x = g->first; x;) {
    Blk *k = &blk[x - 1];
    int32_t next = k->gnext;
    if (k->start < a + size && a < k->end) { drop(x - 1, 1); st.guarded++; jit_dropped = 1; }
    x = next;
  }
}
/* From generated code: the page a store at a goes to, its overwritten blocks dropped; 0 if unmapped (an abort). */
static uint32_t jit_wslow(uint32_t a, uint32_t size) {
  uint8_t *p = mem_page[a >> PAGE_SHIFT];
  if (!p) return 0;
  jit_stored(a, size);
  return (uint32_t)(uintptr_t)(p + (a & 0xFF000u));
}

/* The kernel's access to guest memory at a, n bytes (a lone pointer, n 1: its granule and the next, which is as far
 * as the kernel's writes through mem_ptr go; longer ones are mem_write's, which give the whole range): the granules
 * holding translated code are looked at again before translated code next runs. */
static void mark(uint32_t g) {
  Gran *x = gran[g >> 8] ? &gran[g >> 8][g & 255] : 0;
  if (!x || !x->n || x->suspect) return;
  x->suspect = 1;
  if (nsusp < SUSPN) susp[nsusp++] = g; else susp_all = 1;
}
void mem_touch(uint32_t a, uint32_t n) {
  /* (The ROM modules' range is written only by the kernel's loading of a module and the scanf patch, which invalidate;
     its reads, which are many, MessageTrans's and ResourceFS's among them, need no looking again.) */
  if (!ready || !n || a >= JIT_ROM_LO) return;
  uint64_t end = (uint64_t)a + n + (n == 1 ? 4096 : 0);
  if (end > 0x100000000ull) end = 0x100000000ull;
  for (uint64_t g = a >> 12; g <= (end - 1) >> 12; g++) mark((uint32_t)g);
}
/* The kernel's writes by mem_write, mem_wr32 and mem_wr8, the ROM modules' range included: a SWI may be asked to put a
   program's bytes there (OS_File's load, OS_GBPB), and a block translated from what was there must not run again. */
void mem_touch_write(uint32_t a, uint32_t n) {
  if (!ready || !n) return;
  uint64_t end = (uint64_t)a + n;
  if (end > 0x100000000ull) end = 0x100000000ull;
  for (uint64_t g = a >> 12; g <= (end - 1) >> 12; g++) mark((uint32_t)g);
}
/* The granules the interpreter's stores noted (JIT_NOTE), marked as the kernel's writes are. */
static void take_ring(void) {
  if (jit_nring > JIT_RINGN) susp_all = 1;
  else for (uint32_t i = 0; i < jit_nring; i++) mark(jit_ring[i]);
  jit_nring = 0;
}
/* Each block of a granule looked at again: dropped if its instructions are not what it was translated from. */
static void verify_gran(Gran *g) {
  g->suspect = 0;
  for (int32_t x = g->first; x;) {
    Blk *k = &blk[x - 1];
    int32_t next = k->gnext;
    uint8_t *p = mem_page[k->start >> PAGE_SHIFT];
    st.verified++;
    if (!p || memcmp(p + (k->start & (PAGE_SIZE - 1)), &wpool[k->wofs], k->end - k->start)) { drop(x - 1, 1); st.changed++; }
    x = next;
  }
}
static void verify(void) {
  if (susp_all) {
    for (uint32_t p = 0; p < (1u << (32 - PAGE_SHIFT)); p++) if (gran[p]) for (int i = 0; i < 256; i++) verify_gran(&gran[p][i]);
  } else {
    for (int i = 0; i < nsusp; i++) { Gran *g = gran[susp[i] >> 8] ? &gran[susp[i] >> 8][susp[i] & 255] : 0; if (g && g->suspect) verify_gran(g); }
  }
  nsusp = susp_all = 0;
}

/* Whether arm_run's checks where the PC changes page (the 26-bit shim's) would leave pc alone in the current mode. */
static int quiet26(Arm *s, uint32_t pc) {
  uint32_t m = s->cpsr & 0x1F;
  if (m == MODE_USR && s->enter26_hi) {
    if (pc - s->enter26_lo < s->enter26_hi - s->enter26_lo) return 0;
    if (pc >> 28 && !(pc & 0x0C000003u) && (pc & PC26_MASK) - s->enter26_lo < s->enter26_hi - s->enter26_lo) return 0;
  }
  if ((m == MODE_SVC || m == MODE_IRQ) && (pc & PC26_MASK) - s->svc26_lo < s->svc26_hi - s->svc26_lo) return 0;
  /* (The 26-bit privileged modes alike, FIQ26 with SVC26 and IRQ26: their blocks share a key, and the answer is then
     the same for each; going to the interpreter where it would not act is never wrong.) */
  if (m < 0x10 && (m & 3) && s->svc26_hi && pc - s->svc26_lo >= s->svc26_hi - s->svc26_lo) return 0;
  return 1;
}

/* ---- What generated code calls ------------------------------------------------------------------------------------ */

/* The table index of the block at key (an address and its mode's bits), filling the link word at link (if not 0) and
 * the cache; 0 if none. */
static int32_t jit_chain(uint32_t key, uint32_t link) {
  Arm *s = cpu_;
  uint32_t target = key & ~3u;
  if (target < jit_lo || mode_bits(s->cpsr) != (key & 3)) return 0;
  if ((s->enter26_hi | s->svc26_hi) && !quiet26(s, target)) return 0;
  Ent *e = find(key, 0);
  if (!e || e->fn <= 0) return 0;
  Map *m = &jmap[(target >> 2) & (MAPN - 1)];
  m->key = key; m->fn = e->fn;
  if (link) {
    int l = (int)((uint32_t *)(uintptr_t)link - link_fn);
    link_fn[l] = (uint32_t)e->fn;
    link_next[l] = blk[e->blk].links; blk[e->blk].links = l;
  }
  st.chained++;
  return e->fn;
}

#ifdef JIT_CHECK
static jmp_buf *chk_jmp;
static uint32_t chk_fpc, chk_faddr, chk_fb;
#endif

/* An abort in generated code, the state written back: counted, and raised as the interpreter raises it. */
static void jit_abort(uint32_t pc, uint32_t addr, uint32_t budget) {
#ifdef JIT_CHECK
  if (chk_jmp) { chk_fpc = pc; chk_faddr = addr; chk_fb = budget; longjmp(*chk_jmp, 1); }
#endif
  cpu_->count += jit_last - budget;
  arm_fault(cpu_, 0, pc, addr);
}

/* A 26-bit privileged mode's MOVS pc, LDM ^ with the PC, or TEQP: the PSR from v (the mode, I and F too, with the
 * banked registers switched), the state already written back; the block then ends, the PC at pc. */
static void jit_psr26(uint32_t v, uint32_t pc) { arm_psr26(cpu_, v); cpu_->r[15] = pc; }

/* The carry out of a shift by a register (amt is already the register's low byte), as arm.c's shift_reg. */
static uint32_t jit_shc(uint32_t v, uint32_t amt, uint32_t type, uint32_t cin) {
  if (!amt) return cin;
  switch (type) {
    case 0: return amt < 32 ? (v >> (32 - amt)) & 1 : amt == 32 ? v & 1 : 0;
    case 1: return amt < 32 ? (v >> (amt - 1)) & 1 : amt == 32 ? v >> 31 : 0;
    case 2: return amt < 32 ? (v >> (amt - 1)) & 1 : v >> 31;
    default: amt &= 31; return amt ? (v >> (amt - 1)) & 1 : v >> 31;
  }
}

#ifdef JIT_CHECK
static struct { uint32_t addr, size; uint8_t old[4], now[4]; } chk_log[MAXN * 16];
static int chk_n;
static void jit_chk(uint32_t addr, uint32_t size) {
  if (chk_n == (int)(sizeof chk_log / sizeof *chk_log)) return;
  addr &= ~(size - 1);                    /* (where a word or a halfword goes: aligned down) */
  uint8_t *p = mem_ptr(addr);
  chk_log[chk_n].addr = addr; chk_log[chk_n].size = size;
  memcpy(chk_log[chk_n].old, p, size);
  chk_n++;
}
#endif

/* ---- Decoding ----------------------------------------------------------------------------------------------------- */

enum { K_NO, K_NOP, K_DP, K_MUL, K_MULL, K_LS, K_HW, K_LSM, K_B, K_CLZ, K_MRS, K_MSRF };
enum { E_BRANCH, E_NEXT, E_UNTRANS };          /* how a block ends: by its last instruction, falling through, or before one not translated */
enum { FN = 8, FZ = 4, FC = 2, FV = 1 };

typedef struct {
  uint32_t w, addr;
  uint8_t kind, pcw;            /* pcw: writes the PC (indirect: the block's last) */
  uint8_t reads, writes, live;  /* flags read (to load them), written, read for liveness (memory: all, for exact aborts) */
  uint8_t need;                 /* flags written that something later may read */
  uint8_t mem;                  /* may abort */
  uint16_t ru, rw;              /* registers read, written (R15 left out) */
  uint8_t x26, s26;             /* in a 26-bit block: X_PCW a PC written (s26: with the PSR), X_PSR TEQP and the like */
} Ins;
enum { X_NONE, X_PCW, X_PSR };

static const uint8_t cond_reads[16] = { FZ, FZ, FC, FC, FN, FN, FV, FV, FC | FZ, FC | FZ, FN | FV, FN | FV, FN | FZ | FV, FN | FZ | FV, 0, 0 };

#define BIT(r) ((r) == 15 ? 0 : 1u << (r))

/* In a 26-bit block, whether STM stores the PC alone (under the shim: arm.c's LDM/STM), as the ranges stand: the
 * translations are flushed when they change. */
static int stm_pc_alone(void) { return (kbits & 2) ? cpu_->svc26_hi != 0 : cpu_->enter26_hi != 0; }

/* Fills in what an instruction is, reads and writes; 0 if it is not translated. */
static int classify(Ins *in) {
  uint32_t w = in->w, cond = w >> 28, op = (w >> 20) & 0xFF;
  in->kind = K_NO; in->pcw = in->reads = in->writes = in->live = in->need = in->mem = 0; in->ru = in->rw = 0;
  in->x26 = in->s26 = 0;
  int b26 = kbits & 1, user26 = kbits == 1;
  if (cond == 15) { in->kind = K_NOP; return 1; }      /* never, as arm.c: a no-op */
  in->reads = cond_reads[cond];
  uint32_t rn = (w >> 16) & 15, rd = (w >> 12) & 15, rs = (w >> 8) & 15, rm = w & 15;
  switch (op >> 5) {
    case 0: case 1: {
      int imm = (op & 0x20) != 0;
      if (!imm && (w & 0x90) == 0x90) {
        uint32_t sh = (w >> 5) & 3;
        if (sh == 0) {
          if ((op & 0xFC) == 0x00) {                  /* MUL, MLA: Rd is 16-19, Rn 12-15 */
            if (rn == 15) return 0;
            in->kind = K_MUL; in->ru = BIT(rm) | BIT(rs) | ((op & 2) ? BIT(rd) : 0); in->rw = BIT(rn);
            if (op & 1) in->writes = FN | FZ;
            return 1;
          }
          if ((op & 0xF8) == 0x08) {                  /* UMULL, UMLAL, SMULL, SMLAL: RdHi 16-19, RdLo 12-15 */
            if (rn == 15 || rd == 15) return 0;
            in->kind = K_MULL; in->ru = BIT(rm) | BIT(rs) | ((op & 2) ? BIT(rn) | BIT(rd) : 0); in->rw = BIT(rn) | BIT(rd);
            if (op & 1) in->writes = FN | FZ;
            return 1;
          }
          return 0;                                    /* SWP, LDREX, STREX */
        }
        int load = op & 1, wb = !(op & 0x10) || (op & 2);
        if (load ? rd == 15 : sh != 1) return 0;       /* a load to the PC; LDRD, STRD */
        if (wb && rn == 15) return 0;
        in->kind = K_HW; in->mem = 1;
        in->ru = BIT(rn) | ((op & 4) ? 0 : BIT(rm)) | (load ? 0 : BIT(rd));
        in->rw = (wb ? BIT(rn) : 0) | (load ? BIT(rd) : 0);
        return 1;
      }
      if ((op & 0x19) == 0x10) {     /* the miscellaneous instructions: CLZ, MRS, and MSR of the CPSR's flags alone */
        uint32_t low = (w >> 4) & 15;
        if (!imm && op == 0x16 && low == 1 && rd != 15) { in->kind = K_CLZ; in->ru = BIT(rm); in->rw = BIT(rd); return 1; }
        if (!imm && (op == 0x10 || op == 0x14) && low == 0 && rd != 15) {
          in->kind = K_MRS; in->rw = BIT(rd);
          if (op == 0x10) in->reads |= FN | FZ | FC | FV;
          return 1;
        }
        /* (The flags field alone sets bits 31-24 in every mode: what set_cpsr does with that mask.) */
        if (((op == 0x12 && low == 0 && rm != 15) || op == 0x32) && ((w >> 16) & 15) == 8) {
          in->kind = K_MSRF; in->writes = FN | FZ | FC | FV;
          if (!imm) in->ru = BIT(rm);
          return 1;
        }
        return 0;
      }
      uint32_t opc = (op >> 1) & 15, S = op & 1;
      int cmp = opc >= 8 && opc <= 11, logical = opc <= 1 || opc == 8 || opc == 9 || opc >= 12;
      int regsh = !imm && (w & 0x10);
      in->kind = K_DP;
      if (b26) {
        /* R15 as Rm carries the PSR; Rd = 15 writes the PC (with S, the PSR from the result too), and a comparison
           with Rd = 15 the PSR alone (TEQP): from the result's bits, not as a comparison's flags. In a privileged
           mode the PSR's I, F and mode may change: the block ends there, the helper switching the mode. */
        if (!imm && rm == 15) in->reads |= FN | FZ | FC | FV;
        /* (With S, the flags are also read: under the shim a value with I and F set leaves them as they were.) */
        if (rd == 15) {
          if (cmp) { in->x26 = X_PSR; if (user26) in->writes = FN | FZ | FC | FV; else in->pcw = 1; }
          else { in->x26 = X_PCW; in->s26 = (uint8_t)S; in->pcw = 1; if (S) in->writes = in->reads = FN | FZ | FC | FV; }
          if (opc != 13 && opc != 15) in->ru |= BIT(rn);
          if (!imm) in->ru |= BIT(rm) | (regsh ? BIT(rs) : 0);
          if (opc == 5 || opc == 6 || opc == 7) in->reads |= FC;
          if (!imm && !regsh && ((w >> 5) & 3) == 3 && !((w >> 7) & 31)) in->reads |= FC;
          if (regsh) in->reads |= FC;
          return 1;
        }
      }
      if (rd == 15 && !cmp) { if (S) return 0; in->pcw = 1; }
      if (opc != 13 && opc != 15) in->ru |= BIT(rn);
      if (!imm) in->ru |= BIT(rm) | (regsh ? BIT(rs) : 0);
      if (!cmp && rd != 15) in->rw = BIT(rd);
      if (opc == 5 || opc == 6 || opc == 7) in->reads |= FC;
      if (!imm && !regsh && ((w >> 5) & 3) == 3 && !((w >> 7) & 31)) in->reads |= FC;   /* RRX */
      if (S) {
        if (!logical) in->writes = FN | FZ | FC | FV;
        else {
          in->writes = FN | FZ;
          /* the shifter's carry, unless it is the carry in (an immediate not rotated, LSL #0) */
          if (imm ? ((w >> 8) & 15) != 0 : regsh || (w & 0xFF0) != 0) in->writes |= FC;
          if (regsh) in->reads |= FC;
        }
      }
      return 1;
    }
    case 2: case 3: {
      if ((op & 0x20) && (w & 0x10)) return 0;          /* the media instructions */
      int load = op & 1, wb = !(op & 0x10) || (op & 2);
      if (wb && rn == 15) return 0;
      in->kind = K_LS; in->mem = 1;
      if (load && rd == 15) { in->pcw = 1; if (b26) in->x26 = X_PCW; }
      if (!load && rd == 15 && b26) in->reads |= FN | FZ | FC | FV;      /* R15 stored with its PSR */
      in->ru = BIT(rn) | ((op & 0x20) ? BIT(rm) : 0) | (load ? 0 : BIT(rd));
      in->rw = (wb ? BIT(rn) : 0) | (load ? BIT(rd) : 0);
      if ((op & 0x20) && ((w >> 5) & 3) == 3 && !((w >> 7) & 31)) in->reads |= FC;      /* RRX */
      return 1;
    }
    case 4: {
      uint32_t list = w & 0xFFFF;
      if (rn == 15 || !list) return 0;
      /* ^: the user bank, or the SPSR, in the 32-bit modes and the 26-bit privileged ones (not translated); in the
         26-bit user mode the user bank is the one in use. A load of the PC with ^ in a 26-bit mode is the return
         with the flags (the PSR from the word). */
      if ((op & 4) && !(b26 && ((op & 1) && (list & 0x8000)) ) && !user26) return 0;
      in->kind = K_LSM; in->mem = 1;
      if (op & 1) {
        if (list & 0x8000) {
          in->pcw = 1;
          if (b26) { in->x26 = X_PCW; in->s26 = (op & 4) != 0; if (in->s26) in->writes = in->reads = FN | FZ | FC | FV; }
        }
        in->ru = BIT(rn); in->rw = (uint16_t)((list & 0x7FFF) | ((op & 2) ? BIT(rn) : 0));
      } else {
        in->ru = (uint16_t)(BIT(rn) | (list & 0x7FFF)); in->rw = (op & 2) ? BIT(rn) : 0;
        if ((list & 0x8000) && b26 && !stm_pc_alone()) in->reads |= FN | FZ | FC | FV;
      }
      return 1;
    }
    case 5:
      in->kind = K_B;
      if (op & 0x10) { in->rw = BIT(14); if (b26) in->reads |= FN | FZ | FC | FV; }   /* R14 with the PSR */
      return 1;
    default:
      return 0;
  }
}

/* The block from pc: its instructions (at most MAXN), how it ends; 0 if it cannot start there. */
static int decode(uint32_t pc, Ins *out, int *end) {
  uint8_t *p = mem_page[pc >> PAGE_SHIFT];
  if (!p || (pc & 3)) return 0;
  int n = 0;
  for (;;) {
    uint32_t a = pc + 4u * (uint32_t)n;
    if (n == MAXN || (n && !(a & (GRANULE - 1)))) { *end = E_NEXT; break; }
    Ins *in = &out[n];
    memcpy(&in->w, p + (a & (PAGE_SIZE - 1)), 4);
    in->addr = a;
    if (!classify(in)) { if (!n) return 0; *end = E_UNTRANS; break; }
    n++;
    if (in->kind == K_B || in->pcw) { *end = E_BRANCH; break; }
  }
  /* Which flags each instruction's writes must really be computed for: read later in the block, at an abort (any
     memory access may abort), or at its exits. */
  uint8_t live = FN | FZ | FC | FV;
  for (int i = n; i--;) {
    Ins *in = &out[i];
    if (in->mem) in->live = FN | FZ | FC | FV;
    in->need = in->writes & live;
    if ((in->w >> 28) == 14) live &= (uint8_t)~in->writes;
    live |= in->reads | in->live;
  }
  return n;
}

/* ---- WebAssembly ------------------------------------------------------------------------------------------------- */

typedef struct { uint8_t *p; size_t n, cap; int bad; } Buf;

static void put(Buf *b, const void *d, size_t k) {
  if (b->n + k > b->cap) {
    size_t cap = (b->n + k) * 2 + 256; uint8_t *p = realloc(b->p, cap);
    if (!p) { b->bad = 1; return; }
    b->p = p; b->cap = cap;
  }
  memcpy(b->p + b->n, d, k); b->n += k;
}
static void byte_to(Buf *b, uint8_t x) { put(b, &x, 1); }
static void uleb_to(Buf *b, uint32_t x) { do { uint8_t c = x & 127; x >>= 7; byte_to(b, c | (x ? 128 : 0)); } while (x); }
static void sleb_to(Buf *b, int64_t x) {
  for (;;) {
    uint8_t c = x & 127; x >>= 7;
    if ((x == 0 && !(c & 64)) || (x == -1 && (c & 64))) { byte_to(b, c); return; }
    byte_to(b, c | 128);
  }
}
static void name_to(Buf *b, const char *s) { uleb_to(b, (uint32_t)strlen(s)); put(b, s, strlen(s)); }
static void section(Buf *mod, uint8_t id, Buf *body) { byte_to(mod, id); uleb_to(mod, (uint32_t)body->n); put(mod, body->p, body->n); body->n = 0; }

enum {
  W_UNREACHABLE = 0x00, W_BLOCK = 0x02, W_IF = 0x04, W_ELSE = 0x05, W_END = 0x0b, W_BR = 0x0c, W_RETURN = 0x0f, W_CALL = 0x10,
  W_RETCALLIND = 0x13, W_SELECT = 0x1b, W_GET = 0x20, W_SET = 0x21, W_TEE = 0x22,
  W_LOAD = 0x28, W_LOAD8S = 0x2c, W_LOAD8U = 0x2d, W_LOAD16S = 0x2e, W_LOAD16U = 0x2f,
  W_STORE = 0x36, W_STORE8 = 0x3a, W_STORE16 = 0x3b, W_CONST = 0x41, W_CONST64 = 0x42,
  W_EQZ = 0x45, W_EQ = 0x46, W_NE = 0x47, W_LTU = 0x49, W_LEU = 0x4d, W_GEU = 0x4f, W_EQZ64 = 0x50,
  W_CLZ = 0x67, W_ADD = 0x6a, W_SUB = 0x6b, W_MUL = 0x6c, W_AND = 0x71, W_OR = 0x72, W_XOR = 0x73, W_SHL = 0x74,
  W_SHRS = 0x75, W_SHRU = 0x76, W_ROTR = 0x78, W_ADD64 = 0x7c, W_MUL64 = 0x7e, W_OR64 = 0x84, W_SHL64 = 0x86,
  W_SHRU64 = 0x88, W_WRAP = 0xa7, W_EXTS = 0xac, W_EXTU = 0xad, W_VOID = 0x40,
};
/* Types: a block (budget) -> budget; jit_chain (target, link) -> index, and jit_wslow (addr, size) -> page;
 * jit_abort (pc, addr, budget); jit_shc (v, amount, type, carry in) -> carry; jit_chk (addr, size), and jit_psr26
 * (v, pc). */
enum { T_BLOCK, T_CHAIN, T_ABORT, T_SHC, T_CHK };
/* Imported functions, by index. */
enum { F_CHAIN, F_ABORT, F_SHC, F_WSLOW, F_PSR26, F_CHK };
#ifdef JIT_CHECK
#define NIMP 6
#else
#define NIMP 5
#endif

/* Locals: the budget (the parameter), R0 to R14, N Z C V, scratch; one i64. */
enum { L_B, L_R, L_N = L_R + 15, L_Z, L_C, L_V, L_A, L_BV, L_RES, L_ADDR, L_PAGE, L_SC, L_T, L_FI, L_FA, L_X, L_Y, L_W, L_FN, L_SL, L_P, L_Q };
#define NI32 (L_Q - 1)

static Buf *c;                  /* the function being written */
static int depth;               /* constructs open inside the block the aborts leave by */
static uint32_t wrote;          /* the registers it writes */
static int flags_used, flags_written;
static int blk_n;               /* the block's length */

static void B(uint8_t x) { byte_to(c, x); }
static void U(uint32_t x) { uleb_to(c, x); }
static void K(uint32_t v) { B(W_CONST); sleb_to(c, (int32_t)v); }
static void G(int l) { B(W_GET); U((uint32_t)l); }
static void SET(int l) { B(W_SET); U((uint32_t)l); }
static void TEE(int l) { B(W_TEE); U((uint32_t)l); }
static void MEM(uint8_t op, uint32_t align, uint32_t off) { B(op); U(align); U(off); }
static void IF(void) { B(W_IF); B(W_VOID); depth++; }
static void END(void) { B(W_END); depth--; }
#define ADDR(p) ((uint32_t)(uintptr_t)(p))
static void ST(uint32_t at, int l) { K(0); G(l); MEM(W_STORE, 2, at); }        /* *at = local */
static void STK(uint32_t at, uint32_t v) { K(0); K(v); MEM(W_STORE, 2, at); }  /* *at = v */

/* A register's value, R15 as the instruction sees it (its address + 8, or + 12 with a shift by a register). */
static void reg(uint32_t r, uint32_t pc) { if (r == 15) K(pc); else G(L_R + (int)r); }
static void setreg(uint32_t r) { SET(L_R + (int)r); }
/* R15 as a 26-bit mode reads it where it carries the PSR (arm_r15_26): pc with the flags, I, F and the mode. The
 * block never changes I, F or the mode before its end, so the CPSR in memory has them. */
static void r15_26(uint32_t pc) {
  K(pc & PC26_MASK);
  G(L_N); K(31); B(W_SHL); B(W_OR); G(L_Z); K(30); B(W_SHL); B(W_OR);
  G(L_C); K(29); B(W_SHL); B(W_OR); G(L_V); K(28); B(W_SHL); B(W_OR);
  K(0); MEM(W_LOAD, 2, ADDR(&cpu_->cpsr)); TEE(L_P); K(0xC0); B(W_AND); K(20); B(W_SHL); B(W_OR);
  G(L_P); K(3); B(W_AND); B(W_OR);
}
/* A register as an operand that, in a 26-bit block, carries the PSR when it is R15. */
static void reg26(uint32_t r, uint32_t pc) { if (r == 15 && (kbits & 1)) r15_26(pc); else reg(r, pc); }
/* N, Z, C and V from bits 31 to 28 of local l. */
static void flags_from(int l) {
  G(l); K(31); B(W_SHRU); SET(L_N);
  G(l); K(30); B(W_SHRU); K(1); B(W_AND); SET(L_Z);
  G(l); K(29); B(W_SHRU); K(1); B(W_AND); SET(L_C);
  G(l); K(28); B(W_SHRU); K(1); B(W_AND); SET(L_V);
}

/* A condition's truth, 0 or 1, from the flags' locals. */
static void cond(uint32_t cc) {
  switch (cc) {
    case 0: G(L_Z); break;
    case 1: G(L_Z); B(W_EQZ); break;
    case 2: G(L_C); break;
    case 3: G(L_C); B(W_EQZ); break;
    case 4: G(L_N); break;
    case 5: G(L_N); B(W_EQZ); break;
    case 6: G(L_V); break;
    case 7: G(L_V); B(W_EQZ); break;
    case 8: G(L_C); G(L_Z); B(W_EQZ); B(W_AND); break;
    case 9: G(L_C); B(W_EQZ); G(L_Z); B(W_OR); break;
    case 10: G(L_N); G(L_V); B(W_EQ); break;
    case 11: G(L_N); G(L_V); B(W_NE); break;
    case 12: G(L_Z); B(W_EQZ); G(L_N); G(L_V); B(W_EQ); B(W_AND); break;
    default: G(L_Z); G(L_N); G(L_V); B(W_NE); B(W_OR); break;
  }
}

/* Writes back what the block changed: the registers, and the flags merged into the CPSR. */
static void writeback(void) {
  for (int r = 0; r < 15; r++) if (wrote & (1u << r)) ST(ADDR(&cpu_->r[r]), L_R + r);
  if (flags_written) {
    K(0);
    K(0); MEM(W_LOAD, 2, ADDR(&cpu_->cpsr)); K(0x0FFFFFFFu); B(W_AND);
    G(L_N); K(31); B(W_SHL); B(W_OR); G(L_Z); K(30); B(W_SHL); B(W_OR);
    G(L_C); K(29); B(W_SHL); B(W_OR); G(L_V); K(28); B(W_SHL); B(W_OR);
    MEM(W_STORE, 2, ADDR(&cpu_->cpsr));
  }
}

/* On to the block at a fixed address: through a link word, filled by jit_chain the first time. */
static void exit_direct(uint32_t target) {
  writeback();
  STK(ADDR(&cpu_->r[15]), target);
#ifndef JIT_CHECK
  uint32_t l = ADDR(&link_fn[nlink++]);
  K(0); MEM(W_LOAD, 2, l); TEE(L_FN); IF(); G(L_B); G(L_FN); B(W_RETCALLIND); U(T_BLOCK); U(0); END();
  K(target | kbits); K(l); B(W_CALL); U(F_CHAIN); TEE(L_FN); IF(); G(L_B); G(L_FN); B(W_RETCALLIND); U(T_BLOCK); U(0); END();
#endif
  G(L_B); B(W_RETURN);
}

/* On to the block at the address in L_T: through the cache of targets, else jit_chain. */
static void exit_indirect(void) {
  writeback();
  ST(ADDR(&cpu_->r[15]), L_T);
#ifndef JIT_CHECK
  G(L_T); K(2); B(W_SHRU); K(MAPN - 1); B(W_AND); K(3); B(W_SHL); TEE(L_Y);
  MEM(W_LOAD, 2, ADDR(&jmap[0].key)); G(L_T); if (kbits) { K(kbits); B(W_OR); } B(W_EQ);
  IF(); G(L_B); G(L_Y); MEM(W_LOAD, 2, ADDR(&jmap[0].fn)); B(W_RETCALLIND); U(T_BLOCK); U(0); END();
  G(L_T); if (kbits) { K(kbits); B(W_OR); } K(0); B(W_CALL); U(F_CHAIN); TEE(L_FN); IF(); G(L_B); G(L_FN); B(W_RETCALLIND); U(T_BLOCK); U(0); END();
#endif
  G(L_B); B(W_RETURN);
}

/* Back to the interpreter for the instruction at x, which is not translated (3 for a SWI, after which the interpreter
 * offers the return address anyway). */
static void exit_untranslated(uint32_t x, uint32_t w) {
  writeback();
  STK(ADDR(&cpu_->r[15]), x);
  STK(ADDR(&jit_exit), (w & 0x0F000000u) == 0x0F000000u ? 3 : 2);
  G(L_B); B(W_RETURN);
}

/* A 26-bit block's last instruction wrote the PC, the value in L_T (arm.c's pc26): under the shim, in the user mode,
 * a value with I and F both set enters the 32-bit library in the 32-bit user mode (back to jit_enter, which looks the
 * target up in that mode); with S (MOVS pc, LDM ^), the PSR from it: the flags, and in a privileged mode where I, F or
 * the mode change, the helper, which switches the mode (back to jit_enter); else on to the target. */
static void exit_pc26(int S) {
  int user = kbits == 1;
  if (S && !user) {
    /* (I, F and the mode as they are, the common return: the flags alone, as in the user mode) */
    G(L_T); K(0x0C000003u); B(W_AND);
    K(0); MEM(W_LOAD, 2, ADDR(&cpu_->cpsr)); TEE(L_P); K(0xC0); B(W_AND); K(20); B(W_SHL); G(L_P); K(3); B(W_AND); B(W_OR);
    B(W_NE); IF();
      writeback();
      G(L_T); G(L_T); K(PC26_MASK); B(W_AND); B(W_CALL); U(F_PSR26);
      G(L_B); B(W_RETURN);
    END();
  }
  if (user && cpu_->enter26_hi) {
    G(L_T); K(0x0C000000u); B(W_AND); K(0x0C000000u); B(W_EQ); IF();
      writeback();
      K(0); K(0); MEM(W_LOAD, 2, ADDR(&cpu_->cpsr)); K(~0x1Fu); B(W_AND); K(MODE_USR); B(W_OR); MEM(W_STORE, 2, ADDR(&cpu_->cpsr));
      K(0); G(L_T); K(~3u); B(W_AND); MEM(W_STORE, 2, ADDR(&cpu_->r[15]));
      G(L_B); B(W_RETURN);
    END();
  }
  if (S) flags_from(L_T);
  G(L_T); K(PC26_MASK); B(W_AND); SET(L_T);
  exit_indirect();
}
/* TEQP and the like in a 26-bit privileged mode, the result in L_RES: the PSR from it by the helper, which may change
 * the mode, and the block ends after it. */
static void exit_psr26(uint32_t next) {
  writeback();
  G(L_RES); K(next); B(W_CALL); U(F_PSR26);
  G(L_B); B(W_RETURN);
}

/* The host address for the guest address in local la (mask: the offset in the page, aligned down for a word or a
 * halfword), or an abort at instruction i. */
static void host(int la, int i, uint32_t mask) {
  G(la); K(PAGE_SHIFT); B(W_SHRU); K(2); B(W_SHL); MEM(W_LOAD, 2, ADDR(mem_page)); TEE(L_PAGE);
  B(W_EQZ); IF(); G(la); SET(L_FA); K((uint32_t)i); SET(L_FI); B(W_BR); U((uint32_t)depth); END();
  G(L_PAGE); G(la); K(mask); B(W_AND); B(W_ADD);
}
/* The host address for a store of size bytes at the address in local la: through wtab, by granule; where that is
 * null, jit_wslow (L_SL then set) drops what the store overwrites, or gives 0 for a page not mapped: the abort. */
static void host_st(int la, int i, uint32_t mask, uint32_t size) {
  G(la); K(12); B(W_SHRU); K(2); B(W_SHL); MEM(W_LOAD, 2, ADDR(wtab)); TEE(L_PAGE);
  B(W_EQZ); IF();
    G(la); K(~(size - 1)); B(W_AND); K(size); B(W_CALL); U(F_WSLOW); TEE(L_PAGE); K(1); SET(L_SL);
    B(W_EQZ); IF(); G(la); SET(L_FA); K((uint32_t)i); SET(L_FI); B(W_BR); U((uint32_t)depth); END();
  END();
  G(L_PAGE); G(la); K(mask & 0xFFFu); B(W_AND); B(W_ADD);
}
/* After instruction i's stores: if one went the slow way and dropped translated code (this block's own, perhaps), back
 * to the interpreter at the next instruction, as the instruction's own effects stand. */
static void after_store(const Ins *in, int i) {
  G(L_SL); IF(); K(0); SET(L_SL);
    K(0); MEM(W_LOAD, 2, ADDR(&jit_dropped)); IF();
      STK(ADDR(&jit_dropped), 0);
      writeback();
      STK(ADDR(&cpu_->r[15]), in->addr + 4); STK(ADDR(&jit_exit), 4);
      G(L_B); K((uint32_t)(blk_n - 1 - i)); B(W_ADD); B(W_RETURN);
    END();
  END();
}
static void stored(int la, uint32_t size) {
#ifdef JIT_CHECK
  G(la); K(size); B(W_CALL); U(F_CHK);
#else
  (void)la; (void)size;
#endif
}

/* Operand 2 of a data processing instruction, on the stack; with needc, the shifter's carry out in L_SC. */
static void op2(const Ins *in, int needc) {
  uint32_t w = in->w;
  if (w & (1u << 25)) {
    uint32_t rot = ((w >> 8) & 15) * 2, v = w & 0xFF;
    if (rot) v = (v >> rot) | (v << (32 - rot));
    K(v);
    if (needc) { if (rot) K(v >> 31); else G(L_C); SET(L_SC); }
    return;
  }
  uint32_t rm = w & 15, type = (w >> 5) & 3;
  if (!(w & 0x10)) {
    uint32_t amt = (w >> 7) & 31;
    reg26(rm, in->addr + 8); SET(L_X);
    switch (type) {
      case 0: G(L_X); if (amt) { K(amt); B(W_SHL); } break;
      case 1: if (amt) { G(L_X); K(amt); B(W_SHRU); } else K(0); break;
      case 2: G(L_X); K(amt ? amt : 31); B(W_SHRS); break;
      default:
        if (amt) { G(L_X); K(amt); B(W_ROTR); }
        else { G(L_C); K(31); B(W_SHL); G(L_X); K(1); B(W_SHRU); B(W_OR); }
        break;
    }
    if (needc) {
      if (type == 0 && !amt) G(L_C);
      else {
        uint32_t bit = type == 0 ? 32 - amt : type == 3 && !amt ? 0 : amt ? amt - 1 : 31;
        G(L_X); if (bit) { K(bit); B(W_SHRU); } K(1); B(W_AND);
      }
      SET(L_SC);
    }
    return;
  }
  uint32_t rs = (w >> 8) & 15;
  reg26(rm, in->addr + 12); SET(L_X);
  if (rs == 15) K((in->addr + 8) & 0xFF); else { G(L_R + (int)rs); K(0xFF); B(W_AND); }
  SET(L_Y);
  switch (type) {
    case 0: G(L_X); G(L_Y); B(W_SHL); K(0); G(L_Y); K(32); B(W_LTU); B(W_SELECT); break;
    case 1: G(L_X); G(L_Y); B(W_SHRU); K(0); G(L_Y); K(32); B(W_LTU); B(W_SELECT); break;
    case 2: G(L_X); G(L_Y); K(31); G(L_Y); K(32); B(W_LTU); B(W_SELECT); B(W_SHRS); break;
    default: G(L_X); G(L_Y); B(W_ROTR); break;
  }
  if (needc) { G(L_X); G(L_Y); K(type); G(L_C); B(W_CALL); U(F_SHC); SET(L_SC); }
}

static void nz(uint8_t need) {
  if (need & FN) { G(L_RES); K(31); B(W_SHRU); SET(L_N); }
  if (need & FZ) { G(L_RES); B(W_EQZ); SET(L_Z); }
}
/* V for an addition x + y = res, or a subtraction x - y = res. */
static void vadd(int x, int y) { G(x); G(y); B(W_XOR); K(~0u); B(W_XOR); G(x); G(L_RES); B(W_XOR); B(W_AND); K(31); B(W_SHRU); SET(L_V); }
static void vsub(int x, int y) { G(x); G(y); B(W_XOR); G(x); G(L_RES); B(W_XOR); B(W_AND); K(31); B(W_SHRU); SET(L_V); }
/* x + y + C (y inverted when inv) in 64 bits: the result in L_RES, the carry out in L_C if wanted. */
static void add_carry(int x, int y, int inv, uint8_t need) {
  if (!(need & FC)) {
    G(x); G(y); if (inv) { K(~0u); B(W_XOR); } B(W_ADD); G(L_C); B(W_ADD); SET(L_RES);
    return;
  }
  G(x); B(W_EXTU); G(y); if (inv) { K(~0u); B(W_XOR); } B(W_EXTU); B(W_ADD64); G(L_C); B(W_EXTU); B(W_ADD64); SET(L_Q);
  G(L_Q); B(W_WRAP); SET(L_RES);
  G(L_Q); B(W_CONST64); sleb_to(c, 32); B(W_SHRU64); B(W_WRAP); SET(L_C);
}

static void dp(const Ins *in) {
  uint32_t w = in->w, op = (w >> 20) & 0xFF, opc = (op >> 1) & 15;
  uint32_t rn = (w >> 16) & 15, rd = (w >> 12) & 15;
  int regsh = !(w & (1u << 25)) && (w & 0x10);
  uint8_t need = in->x26 ? 0 : in->need;           /* (a 26-bit PC or PSR write: the PSR from the result instead) */
  int logical = opc <= 1 || opc == 8 || opc == 9 || opc >= 12;
  op2(in, logical && (need & FC));
  SET(L_BV);
  if (opc != 13 && opc != 15) {
    if (rn == 15 && (kbits & 1)) K((in->addr + (regsh ? 12 : 8)) & PC26_MASK);
    else reg(rn, in->addr + (regsh ? 12 : 8));
    SET(L_A);
  }
  switch (opc) {
    case 0: case 8: G(L_A); G(L_BV); B(W_AND); SET(L_RES); break;
    case 1: case 9: G(L_A); G(L_BV); B(W_XOR); SET(L_RES); break;
    case 2: case 10:
      G(L_A); G(L_BV); B(W_SUB); SET(L_RES);
      if (need & FC) { G(L_A); G(L_BV); B(W_GEU); SET(L_C); }
      if (need & FV) vsub(L_A, L_BV);
      break;
    case 3:
      G(L_BV); G(L_A); B(W_SUB); SET(L_RES);
      if (need & FC) { G(L_BV); G(L_A); B(W_GEU); SET(L_C); }
      if (need & FV) vsub(L_BV, L_A);
      break;
    case 4: case 11:
      G(L_A); G(L_BV); B(W_ADD); SET(L_RES);
      if (need & FC) { G(L_RES); G(L_A); B(W_LTU); SET(L_C); }
      if (need & FV) vadd(L_A, L_BV);
      break;
    case 5: add_carry(L_A, L_BV, 0, need); if (need & FV) vadd(L_A, L_BV); break;
    case 6: add_carry(L_A, L_BV, 1, need); if (need & FV) vsub(L_A, L_BV); break;
    case 7: add_carry(L_BV, L_A, 1, need); if (need & FV) vsub(L_BV, L_A); break;
    case 12: G(L_A); G(L_BV); B(W_OR); SET(L_RES); break;
    case 13: G(L_BV); SET(L_RES); break;
    case 14: G(L_A); G(L_BV); K(~0u); B(W_XOR); B(W_AND); SET(L_RES); break;
    default: G(L_BV); K(~0u); B(W_XOR); SET(L_RES); break;
  }
  nz(need);
  if (logical && (need & FC)) { G(L_SC); SET(L_C); }
  if (opc >= 8 && opc <= 11) { if (in->x26 == X_PSR && kbits == 1) flags_from(L_RES); return; }
  if (rd == 15) { G(L_RES); if (!(kbits & 1)) { K(~3u); B(W_AND); } SET(L_T); }
  else { G(L_RES); setreg(rd); }
}

static void mul(const Ins *in) {
  uint32_t w = in->w, op = (w >> 20) & 0xFF, rd = (w >> 16) & 15, rn = (w >> 12) & 15, rs = (w >> 8) & 15, rm = w & 15;
  reg(rm, in->addr + 8); reg(rs, in->addr + 8); B(W_MUL);
  if (op & 2) { reg(rn, in->addr + 8); B(W_ADD); }
  SET(L_RES); G(L_RES); setreg(rd);
  nz(in->need);
}

static void mull(const Ins *in) {
  uint32_t w = in->w, op = (w >> 20) & 0xFF, hi = (w >> 16) & 15, lo = (w >> 12) & 15, rs = (w >> 8) & 15, rm = w & 15;
  uint8_t ext = (op & 4) ? W_EXTS : W_EXTU;
  reg(rm, in->addr + 8); B(ext); reg(rs, in->addr + 8); B(ext); B(W_MUL64);
  if (op & 2) { reg(hi, 0); B(W_EXTU); B(W_CONST64); sleb_to(c, 32); B(W_SHL64); reg(lo, 0); B(W_EXTU); B(W_OR64); B(W_ADD64); }
  SET(L_Q);
  G(L_Q); B(W_WRAP); setreg(lo);
  G(L_Q); B(W_CONST64); sleb_to(c, 32); B(W_SHRU64); B(W_WRAP); setreg(hi);
  if (in->need & FN) { G(L_Q); B(W_CONST64); sleb_to(c, 63); B(W_SHRU64); B(W_WRAP); SET(L_N); }
  if (in->need & FZ) { G(L_Q); B(W_EQZ64); SET(L_Z); }
}

/* LDR, STR, LDRB, STRB. A load to the PC leaves the target in L_T. */
static void ls(const Ins *in, int i) {
  uint32_t w = in->w, op = (w >> 20) & 0xFF, rn = (w >> 16) & 15, rd = (w >> 12) & 15;
  int load = op & 1, wb = !(op & 0x10) || (op & 2), byte = (op & 4) != 0;
  if (op & 0x20) {
    uint32_t rm = w & 15, type = (w >> 5) & 3, amt = (w >> 7) & 31;
    reg(rm, in->addr + 8); SET(L_X);
    switch (type) {
      case 0: G(L_X); if (amt) { K(amt); B(W_SHL); } break;
      case 1: if (amt) { G(L_X); K(amt); B(W_SHRU); } else K(0); break;
      case 2: G(L_X); K(amt ? amt : 31); B(W_SHRS); break;
      default:
        if (amt) { G(L_X); K(amt); B(W_ROTR); }
        else { G(L_C); K(31); B(W_SHL); G(L_X); K(1); B(W_SHRU); B(W_OR); }
        break;
    }
  } else K(w & 0xFFF);
  SET(L_Y);
  if (rn == 15 && (kbits & 1)) K((in->addr + 8) & PC26_MASK); else reg(rn, in->addr + 8);
  SET(L_A);
  G(L_A); G(L_Y); B((op & 8) ? W_ADD : W_SUB); SET(L_W);
  G((op & 0x10) ? L_W : L_A); SET(L_ADDR);
  if (load) {
    host(L_ADDR, i, byte ? 0xFFFFFu : 0xFFFFCu);
    if (byte) MEM(W_LOAD8U, 0, 0);
    else { MEM(W_LOAD, 2, 0); G(L_ADDR); K(3); B(W_AND); K(3); B(W_SHL); B(W_ROTR); }
    SET(L_T);
    if (wb) { G(L_W); setreg(rn); }
    if (rd == 15) { if (!(kbits & 1)) { G(L_T); K(~3u); B(W_AND); SET(L_T); } }
    else { G(L_T); setreg(rd); }
  } else {
    host_st(L_ADDR, i, byte ? 0xFFFFFu : 0xFFFFCu, byte ? 1 : 4);
    stored(L_ADDR, byte ? 1 : 4);
    reg26(rd, in->addr + 12);
    if (byte) MEM(W_STORE8, 0, 0); else MEM(W_STORE, 2, 0);
    if (wb) { G(L_W); setreg(rn); }
    after_store(in, i);
  }
}

/* LDRH, STRH, LDRSB, LDRSH. */
static void hw(const Ins *in, int i) {
  uint32_t w = in->w, op = (w >> 20) & 0xFF, rn = (w >> 16) & 15, rd = (w >> 12) & 15, sh = (w >> 5) & 3;
  int load = op & 1, wb = !(op & 0x10) || (op & 2);
  if (op & 4) K(((w >> 4) & 0xF0) | (w & 15)); else reg(w & 15, in->addr + 8);
  SET(L_Y);
  reg(rn, in->addr + 8); SET(L_A);
  G(L_A); G(L_Y); B((op & 8) ? W_ADD : W_SUB); SET(L_W);
  G((op & 0x10) ? L_W : L_A); SET(L_ADDR);
  if (load) {
    host(L_ADDR, i, sh == 2 ? 0xFFFFFu : 0xFFFFEu);
    MEM(sh == 1 ? W_LOAD16U : sh == 2 ? W_LOAD8S : W_LOAD16S, sh == 2 ? 0 : 1, 0);
    SET(L_T);
    if (wb) { G(L_W); setreg(rn); }
    G(L_T); setreg(rd);
  } else {
    host_st(L_ADDR, i, 0xFFFFEu, 2);
    stored(L_ADDR, 2);
    reg(rd, in->addr + 12);
    MEM(W_STORE16, 1, 0);
    if (wb) { G(L_W); setreg(rn); }
    after_store(in, i);
  }
}

/* LDM, STM (not ^). The base is written back after the transfers, so that an abort leaves it as it was; a load of
 * the base itself stands. A load of the PC leaves the target in L_T. */
static void lsm(const Ins *in, int i) {
  uint32_t w = in->w, op = (w >> 20) & 0xFF, rn = (w >> 16) & 15, list = w & 0xFFFF;
  uint32_t n = (uint32_t)__builtin_popcount(list);
  int up = (op & 8) != 0, pre = (op & 0x10) != 0, wbf = (op & 2) != 0;
  uint32_t first = up ? (pre ? 4 : 0) : (pre ? -4 * n : -4 * n + 4), last = up ? 4 * n : -4 * n;
  G(L_R + (int)rn); SET(L_A);
  uint32_t k = 0;
  if (op & 1) {
    int inl = (list & 0x7FFF & (1u << rn)) != 0;
    for (uint32_t r = 0; r < 16; r++) {
      if (!(list & (1u << r))) continue;
      G(L_A); K(first + 4 * k++); B(W_ADD); SET(L_ADDR);
      host(L_ADDR, i, 0xFFFFCu);
      MEM(W_LOAD, 2, 0);
      if (r == 15) { if (!(kbits & 1)) { K(~3u); B(W_AND); } SET(L_T); }
      else if (r == rn && inl) SET(L_X);
      else setreg(r);
    }
    if (inl) { G(L_X); setreg(rn); }
    else if (wbf) { G(L_A); K(last); B(W_ADD); setreg(rn); }
  } else {
    int firstreg = 1;
    for (uint32_t r = 0; r < 16; r++) {
      if (!(list & (1u << r))) continue;
      G(L_A); K(first + 4 * k++); B(W_ADD); SET(L_ADDR);
      host_st(L_ADDR, i, 0xFFFFCu, 4);
      stored(L_ADDR, 4);
      if (r == 15) { if ((kbits & 1) && !stm_pc_alone()) r15_26(in->addr + 12); else K(in->addr + 12); }
      else if (r == rn && !firstreg && wbf) { G(L_A); K(last); B(W_ADD); }
      else G(L_R + (int)r);
      MEM(W_STORE, 2, 0);
      firstreg = 0;
    }
    if (wbf) { G(L_A); K(last); B(W_ADD); setreg(rn); }
    after_store(in, i);
  }
}

/* One instruction's work (not its condition, not its exit). */
static void body(const Ins *in, int i) {
  switch (in->kind) {
    case K_DP: dp(in); break;
    case K_MUL: mul(in); break;
    case K_MULL: mull(in); break;
    case K_LS: ls(in, i); break;
    case K_HW: hw(in, i); break;
    case K_LSM: lsm(in, i); break;
    case K_CLZ: reg(in->w & 15, in->addr + 8); B(W_CLZ); setreg((in->w >> 12) & 15); break;
    case K_MRS:
      if (in->w & (1u << 22)) { K(0); MEM(W_LOAD, 2, ADDR(&cpu_->spsr)); }
      else {
        K(0); MEM(W_LOAD, 2, ADDR(&cpu_->cpsr)); K(0x0FFFFFFFu); B(W_AND);
        G(L_N); K(31); B(W_SHL); B(W_OR); G(L_Z); K(30); B(W_SHL); B(W_OR);
        G(L_C); K(29); B(W_SHL); B(W_OR); G(L_V); K(28); B(W_SHL); B(W_OR);
      }
      setreg((in->w >> 12) & 15);
      break;
    case K_MSRF: {
      uint32_t w = in->w;
      if (w & (1u << 25)) { uint32_t r = ((w >> 8) & 15) * 2, v = w & 0xFF; K(r ? v >> r | v << (32 - r) : v); }
      else G(L_R + (int)(w & 15));
      SET(L_X);
      /* bits 27-24 into the CPSR itself; N, Z, C, V into their locals, merged at the exits */
      K(0); K(0); MEM(W_LOAD, 2, ADDR(&cpu_->cpsr)); K(0xF0FFFFFFu); B(W_AND); G(L_X); K(0x0F000000u); B(W_AND); B(W_OR);
      MEM(W_STORE, 2, ADDR(&cpu_->cpsr));
      G(L_X); K(31); B(W_SHRU); SET(L_N);
      G(L_X); K(30); B(W_SHRU); K(1); B(W_AND); SET(L_Z);
      G(L_X); K(29); B(W_SHRU); K(1); B(W_AND); SET(L_C);
      G(L_X); K(28); B(W_SHRU); K(1); B(W_AND); SET(L_V);
      break;
    }
    case K_B: if (in->rw) { if (kbits & 1) r15_26(in->addr + 4); else K(in->addr + 4); setreg(14); } break;
    default: break;
  }
}

/* A block's function: its locals, then its code. */
static void emit(Buf *out, const Ins *in, int n, int end) {
  uint32_t start = in[0].addr, used = 0;
  int mem = 0;
  c = out; depth = 0; blk_n = n;
  wrote = 0; flags_used = flags_written = 0;
  for (int i = 0; i < n; i++) {
    used |= in[i].ru | in[i].rw; wrote |= in[i].rw;
    flags_used |= in[i].reads | in[i].writes; flags_written |= in[i].writes;
    mem |= in[i].mem;
  }
  /* locals: i32 the rest, one i64 */
  B(2); U(NI32); B(0x7f); U(1); B(0x7e);
  /* too little budget: back to the interpreter, which polls */
  G(L_B); K((uint32_t)n); B(W_LEU); IF();
  STK(ADDR(&cpu_->r[15]), start); STK(ADDR(&jit_exit), 1); G(L_B); B(W_RETURN);
  END();
  G(L_B); K((uint32_t)n); B(W_SUB); SET(L_B);
  for (int r = 0; r < 15; r++) if (used & (1u << r)) { K(0); MEM(W_LOAD, 2, ADDR(&cpu_->r[r])); setreg((uint32_t)r); }
  if (flags_used) {
    K(0); MEM(W_LOAD, 2, ADDR(&cpu_->cpsr)); TEE(L_X); K(31); B(W_SHRU); SET(L_N);
    G(L_X); K(30); B(W_SHRU); K(1); B(W_AND); SET(L_Z);
    G(L_X); K(29); B(W_SHRU); K(1); B(W_AND); SET(L_C);
    G(L_X); K(28); B(W_SHRU); K(1); B(W_AND); SET(L_V);
  }
  /* The block the aborts leave by. */
  B(W_BLOCK); B(W_VOID); depth = 0;
  for (int i = 0; i < n; i++) {
    const Ins *x = &in[i];
    uint32_t cc = x->w >> 28, next = x->addr + 4;
    int lastone = i == n - 1 && end == E_BRANCH;
    if (x->kind == K_NOP) continue;
    if (lastone && x->kind == K_B) {
      int32_t off = (int32_t)(x->w << 8) >> 6;
      uint32_t target = x->addr + 8 + (uint32_t)off;
      if (kbits & 1) target &= PC26_MASK;
      if (cc != 14) { cond(cc); IF(); }
      body(x, i);
      exit_direct(target);
      if (cc != 14) { END(); exit_direct(next); }
      continue;
    }
    if (lastone) {                                     /* writes the PC */
      if (cc != 14) { cond(cc); IF(); }
      body(x, i);
      if (x->x26 == X_PCW) exit_pc26(x->s26);
      else if (x->x26 == X_PSR) exit_psr26(next);
      else exit_indirect();
      if (cc != 14) { END(); exit_direct(next); }
      continue;
    }
    if (cc != 14) { cond(cc); IF(); }
    body(x, i);
    if (cc != 14) END();
  }
  if (end == E_NEXT) exit_direct(in[n - 1].addr + 4);
  else if (end == E_UNTRANS) { uint32_t x = in[n - 1].addr + 4, w; memcpy(&w, mem_page[x >> PAGE_SHIFT] + (x & (PAGE_SIZE - 1)), 4); exit_untranslated(x, w); }
  B(W_END);
  /* An abort at instruction L_FI, at address L_FA: the state written back, counted from the budget it had. */
  if (mem) {
    writeback();
    K(0); G(L_FI); K(2); B(W_SHL); K(start + 8); B(W_ADD); MEM(W_STORE, 2, ADDR(&cpu_->r[15]));
    G(L_FI); K(2); B(W_SHL); K(start); B(W_ADD);
    G(L_FA);
    G(L_B); K((uint32_t)n - 1); B(W_ADD); G(L_FI); B(W_SUB);
    B(W_CALL); U(F_ABORT);
  }
  B(W_UNREACHABLE);
  B(W_END);
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

/* Translates the blocks waiting, as one module. */
static void compile(void) {
  static Ins ins[BATCH][MAXN];
  int lens[BATCH], ends[BATCH], which[BATCH], nb = 0;
  uint32_t kb[BATCH];
  if (nlink + BATCH * 2 > NLINK || nmod == NMOD || nblk + BATCH > NBLK || nwords + BATCH * MAXN > NWORDS) { flush_all(); return; }
  double t0 = now();
  for (int i = 0; i < npend; i++) {
    Ent *e = &ent[pend[i]];
    if (e->fn != FN_QUEUED) continue;
    kbits = e->key & 3;
    if (((kbits & 1) && no26) || !(lens[nb] = decode(e->key & ~3u, ins[nb], &ends[nb])) || !gran_of(e->key, 1)) { e->fn = FN_NEVER; st.never++; continue; }
    kb[nb] = kbits;
    which[nb++] = pend[i];
  }
  npend = 0;
  if (!nb) return;
  Buf mod = { 0 }, sec = { 0 }, code = { 0 }, fn = { 0 };
  put(&mod, "\0asm\1\0\0\0", 8);
  byte_to(&sec, 5);
  put(&sec, (const uint8_t[]){ 0x60, 1, 0x7f, 1, 0x7f }, 5);                       /* block */
  put(&sec, (const uint8_t[]){ 0x60, 2, 0x7f, 0x7f, 1, 0x7f }, 6);                 /* jit_chain */
  put(&sec, (const uint8_t[]){ 0x60, 3, 0x7f, 0x7f, 0x7f, 0 }, 6);                 /* jit_abort */
  put(&sec, (const uint8_t[]){ 0x60, 4, 0x7f, 0x7f, 0x7f, 0x7f, 1, 0x7f }, 8);     /* jit_shc */
  put(&sec, (const uint8_t[]){ 0x60, 2, 0x7f, 0x7f, 0 }, 5);                       /* jit_chk */
  section(&mod, 1, &sec);
  uleb_to(&sec, 2 + NIMP);
  name_to(&sec, "env"); name_to(&sec, "memory"); byte_to(&sec, 2);
#ifdef _REENTRANT
  byte_to(&sec, 3); byte_to(&sec, 0); uleb_to(&sec, 65536);
#else
  byte_to(&sec, 0); byte_to(&sec, 0);
#endif
  name_to(&sec, "env"); name_to(&sec, "table"); byte_to(&sec, 1); byte_to(&sec, 0x70); byte_to(&sec, 0); byte_to(&sec, 0);
  static const uint8_t types[] = { T_CHAIN, T_ABORT, T_SHC, T_CHAIN, T_CHK, T_CHK };
  for (int k = 0; k < NIMP; k++) { char num[4] = { (char)('0' + k), 0 }; name_to(&sec, "fn"); name_to(&sec, num); byte_to(&sec, 0); uleb_to(&sec, types[k]); }
  section(&mod, 2, &sec);
  uleb_to(&sec, (uint32_t)nb);
  for (int i = 0; i < nb; i++) byte_to(&sec, T_BLOCK);
  section(&mod, 3, &sec);
  uleb_to(&sec, (uint32_t)nb);
  for (int i = 0; i < nb; i++) { char num[12]; snprintf(num, sizeof num, "%d", i); name_to(&sec, num); byte_to(&sec, 0); uleb_to(&sec, (uint32_t)(NIMP + i)); }
  section(&mod, 7, &sec);
  int link0 = nlink;
  uleb_to(&code, (uint32_t)nb);
  for (int i = 0; i < nb; i++) {
    kbits = kb[i];
    emit(&fn, ins[i], lens[i], ends[i]);
    uleb_to(&code, (uint32_t)fn.n); put(&code, fn.p, fn.n); fn.n = 0;
  }
  section(&mod, 10, &code);
  uint32_t funcs[NIMP] = { ADDR(jit_chain), ADDR(jit_abort), ADDR(jit_shc), ADDR(jit_wslow), ADDR(jit_psr26)
#ifdef JIT_CHECK
    , ADDR(jit_chk)
#endif
  };
  int first = mod.bad || sec.bad || code.bad || fn.bad ? -1 : ossys_code_load(mod.p, mod.n, funcs, NIMP);
  if (first < 0) {
    char why[200] = "out of memory";
    if (!mod.bad) ossys_code_error(why, sizeof why);
    if (!st.failed++) fprintf(stderr, "riscos: the ARM translator is off: %s\n", why);
    off = 1; jit_lo = ~0u;
    nlink = link0;
    for (int i = 0; i < nb; i++) ent[which[i]].fn = FN_NEVER;
  } else {
    mods[nmod].first = first; mods[nmod].live = nb;
    for (int i = 0; i < nb; i++) {
      Ent *e = &ent[which[i]];
      Blk *k = &blk[nblk];
      k->start = e->key & ~3u; k->end = k->start + 4u * (uint32_t)lens[i]; k->ent = which[i]; k->mod = nmod; k->links = -1;
      k->wofs = nwords;
      for (int j = 0; j < lens[i]; j++) wpool[nwords++] = ins[i][j].w;
      /* its granule guarded: stores there now take the slow path */
      Gran *g = gran_of(k->start, 1);
      k->gnext = g->first; g->first = nblk + 1;
      if (!g->n++) { uint32_t gi = k->start >> 12; wtab[gi] = 0; jit_gbits[gi >> 5] |= 1u << (gi & 31); mem_code[k->start >> PAGE_SHIFT]++; }
      e->fn = first + i; e->blk = nblk++;
      st.insns += (unsigned long)lens[i];
      if (kb[i]) st.blocks26++;
    }
    nmod++; nlive += nb;
    st.blocks += (unsigned long)nb; st.modules++; st.bytes += mod.n;
  }
  free(mod.p); free(sec.p); free(code.p); free(fn.p);
  st.secs += now() - t0;
}

/* ---- The checking build ------------------------------------------------------------------------------------------ */

#ifdef JIT_CHECK
uint32_t jit_ref; jmp_buf *jit_ref_jmp; unsigned long jit_checked, jit_mismatches, jit_selfmod;

static void mismatch(const Blk *k, const char *what, uint32_t got, uint32_t want) {
  if (jit_mismatches++ < 20) {
    fprintf(stderr, "riscos: translator check: block &%08X (", k->start);
    for (uint32_t a = k->start; a < k->end; a += 4) fprintf(stderr, "%s%08X", a == k->start ? "" : " ", wpool[k->wofs + (a - k->start) / 4]);
    fprintf(stderr, "): %s &%08X, the interpreter &%08X\n", what, got, want);
  }
}

/* The block at fn run, its stores undone, the same instructions interpreted from the same state, and the two
 * compared; the interpreter's result stands. */
static uint32_t check(Arm *s, int32_t fn, uint32_t pc, uint32_t key, uint32_t budget) {
  Ent *e = find(key, 0);
  const Blk *k = &blk[e->blk];
  for (uint32_t a = k->start; a < k->end; a += 4)
    if (mem_rd32(a) != wpool[k->wofs + (a - k->start) / 4]) { mismatch(k, "an instruction changed under it", mem_rd32(a), wpool[k->wofs + (a - k->start) / 4]); break; }
  Arm a0 = *s;
  jmp_buf jb, *aj = s->abort_jmp;
  volatile int tf = 0;
  volatile uint32_t b1 = budget;
  chk_n = 0;
  chk_jmp = &jb;
  if (!setjmp(jb)) b1 = ((uint32_t (*)(uint32_t))(uintptr_t)fn)(budget);
  else { tf = 1; b1 = chk_fb; }
  chk_jmp = 0;
  int x1 = jit_exit;
  if (!tf && x1 == 1) return b1;
  /* (A block that stores into its own instructions goes back to the interpreter after that store, the write guard
     having dropped it: compared as any other, and counted.) */
  int own = 0;
  for (int i = 0; i < chk_n; i++) own |= chk_log[i].addr < k->end && chk_log[i].addr + chk_log[i].size > k->start;
  if (own) jit_selfmod++;
  Arm a1 = *s;
  for (int i = 0; i < chk_n; i++) memcpy(chk_log[i].now, mem_ptr(chk_log[i].addr), chk_log[i].size);
  for (int i = chk_n; i--;) memcpy(mem_ptr(chk_log[i].addr), chk_log[i].old, chk_log[i].size);
  uint32_t n = budget - b1;
  *s = a0;
  uint64_t c0 = s->count;
  jmp_buf rj;
  volatile int rf = 0;
  jit_ref = n + 1; jit_ref_jmp = &rj;
  s->r[15] = pc;
  if (!setjmp(rj)) arm_run(s);
  else rf = 1;
  jit_ref = 0; jit_ref_jmp = 0;
  s->abort_jmp = aj;
  jit_checked++;
  if (tf != rf) mismatch(k, tf ? "aborted at" : "went on from", tf ? chk_fpc : a1.r[15], rf ? s->abort_pc : s->r[15]);
  else if (tf && (chk_fpc != s->abort_pc || chk_faddr != s->abort_addr)) mismatch(k, "aborted at", chk_fpc, s->abort_pc);
  if ((uint64_t)n != s->count - c0) mismatch(k, "instructions", n, (uint32_t)(s->count - c0));
  for (int r = 0; r < 16; r++) if (a1.r[r] != s->r[r]) { char what[8]; snprintf(what, sizeof what, "R%d", r); mismatch(k, what, a1.r[r], s->r[r]); }
  if (a1.cpsr != s->cpsr) mismatch(k, "CPSR", a1.cpsr, s->cpsr);
  for (int i = 0; i < chk_n; i++) {
    uint32_t got = 0, want = 0;
    memcpy(&got, chk_log[i].now, chk_log[i].size); memcpy(&want, mem_ptr(chk_log[i].addr), chk_log[i].size);
    if (got != want) { char what[40]; snprintf(what, sizeof what, "the store at &%08X", chk_log[i].addr); mismatch(k, what, got, want); }
  }
  if (rf) {
    s->count += jit_last - budget;
    arm_fault(s, s->abort_kind, s->abort_pc, s->abort_addr);
  }
  s->count = c0;
  jit_exit = x1;
  return budget - n;
}
#endif

/* What stops 26-bit translated code, for RISCOS_STATS: the instruction a block stopped before (going back to the
 * interpreter for it), or one a block could not start at, by kind. */
enum { S_SWI, S_CP, S_LSMU, S_PSR, S_SWP, S_DUAL, S_MEDIA, S_OTHER, NSTOP };
static const char *const stop_name[NSTOP] = { "SWI", "coprocessor (FPA)", "LDM/STM ^ (user bank)", "MRS SPSR, MSR",
  "SWP, LDREX/STREX", "LDRD/STRD", "media", "other" };
static uint32_t raw32(uint32_t a) { uint32_t w = 0; uint8_t *p = mem_page[a >> PAGE_SHIFT]; if (p) memcpy(&w, p + (a & (PAGE_SIZE - 1) & ~3u), 4); return w; }
static unsigned long stop26[NSTOP], never26[NSTOP];
static int stop_kind(uint32_t w) {
  uint32_t op = (w >> 20) & 0xFF;
  if ((w & 0x0F000000u) == 0x0F000000u) return S_SWI;
  if ((w & 0x0C000000u) == 0x0C000000u) return S_CP;
  if ((w & 0x0E400000u) == 0x08400000u) return S_LSMU;
  if ((w & 0x0E000010u) == 0x06000010u) return S_MEDIA;
  if ((w & 0x0C000000u) == 0) {
    if (!(op & 0x20) && (w & 0x90) == 0x90) return ((w >> 5) & 3) ? S_DUAL : S_SWP;
    if ((op & 0x19) == 0x10) return S_PSR;
  }
  return S_OTHER;
}

/* ---- Entering ---------------------------------------------------------------------------------------------------- */

uint32_t jit_enter(Arm *s, uint32_t pc, uint32_t budget) {
  if (!ready && !setup(s)) { jit_lo = ~0u; return budget; }
  if (s != cpu_) { flush_all(); cpu_ = s; }
  jit_last = budget;
  /* (The kernel's writes since translated code last ran; the 26-bit shim's ranges, which links were made under.) */
  if (jit_nring) take_ring();
  if (nsusp | susp_all) verify();
  if (s->enter26_lo != ranges26[0] || s->enter26_hi != ranges26[1] || s->svc26_lo != ranges26[2] || s->svc26_hi != ranges26[3]) {
    if (nblk) flush_all();
    ranges26[0] = s->enter26_lo; ranges26[1] = s->enter26_hi; ranges26[2] = s->svc26_lo; ranges26[3] = s->svc26_hi;
  }
  for (;;) {
    jit_exit = 0;
    uint32_t key = pc | mode_bits(s->cpsr);
    if (pc < jit_lo || ((key & 1) && no26)) return budget;
    if ((s->enter26_hi | s->svc26_hi) && !quiet26(s, pc)) return budget;
    Map *m = &jmap[(pc >> 2) & (MAPN - 1)];
    int32_t fn = m->key == key ? m->fn : 0;
    if (!fn) {
      st.offered++;
      Ent *e = find(key, 1);
      if (!e) { if (ent_used >= ENTN / 4 * 3) flush_all(); return budget; }
      /* (Each call stands for jit_every entries: jit_wanted's ticket.) */
      if (e->fn == FN_NONE) {
        if ((e->count += jit_every) >= hot) { e->fn = FN_QUEUED; pend[npend++] = (int32_t)(e - ent); }
      } else if (e->fn == FN_QUEUED && e->count < 0xFFF0) e->count += jit_every;
      if (e->fn == FN_QUEUED && (npend == BATCH || e->count >= 4 * hot || hot == 1)) compile();
      if (e->fn <= 0) { if (e->fn == FN_NEVER && (key & 1)) never26[stop_kind(raw32(pc))]++; return budget; }
      fn = e->fn; m->key = key; m->fn = fn;
    }
    st.entries++;
    if (key & 1) st.entries26++;
#ifdef JIT_CHECK
    budget = check(s, fn, pc, key, budget);
#else
    budget = ((uint32_t (*)(uint32_t))(uintptr_t)fn)(budget);
#endif
    if (jit_exit) {
      if ((key & 1) && (jit_exit == 2 || jit_exit == 3)) stop26[stop_kind(raw32(s->r[15]))]++;
      return budget;
    }
    pc = s->r[15];
  }
}

void jit_report(FILE *f) {
  if (off && !st.failed) { fprintf(f, "[riscos] the ARM translator: off\n"); return; }
  fprintf(f, "[riscos] the ARM translator: %lu blocks (%lu of them 26-bit; %lu instructions) in %lu modules, %lu bytes, %.1f ms compiling; "
          "%lu entries from the interpreter (%lu into 26-bit code; %lu looked up), %lu links made, %lu dropped (%lu by its own stores, %lu of %lu looked at again after other writes), %lu never, %lu flushes\n",
          st.blocks, st.blocks26, st.insns, st.modules, st.bytes, st.secs * 1e3, st.entries, st.entries26, st.offered, st.chained, st.drops, st.guarded, st.changed, st.verified, st.never, st.flushes);
  if (st.blocks26) {
    fprintf(f, "[riscos] the ARM translator, 26-bit code left to the interpreter: stopped before (offered at, never translated):");
    for (int k = 0; k < NSTOP; k++) if (stop26[k] || never26[k]) fprintf(f, " %s %lu (%lu);", stop_name[k], stop26[k], never26[k]);
    fprintf(f, "\n");
  }
#ifdef JIT_CHECK
  fprintf(f, "[riscos] the ARM translator's check: %lu blocks run both ways, %lu mismatches; %lu of the blocks wrote their own code\n", jit_checked, jit_mismatches, jit_selfmod);
#endif
}

#endif
