/* The ARM translator (jit.c): hot ARM code turned into WebAssembly while it runs, loaded into the program with
 * ossys_code_load (ADR 0086). It translates code from JIT_LO upward (applications, the RMA, dynamic areas, the ROM
 * modules) in the 32-bit and the 26-bit modes, with a write guard on the 4 KiB granules that hold translated code; RISCOS_JIT_RANGE=rom
 * keeps it to the ROM modules' range (JIT_ROM_LO upward), as stage 1 was. The interpreter (arm.c) offers it the target
 * of each taken branch at or above jit_lo.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_JIT_H
#define RISCOS_JIT_H

#include "arm.h"
#include <stdio.h>

#define JIT_LO 0x8000u
#define JIT_ROM_LO 0xFC000000u

/* The lowest address translated; ~0 while the translator is off (natively always). */
extern uint32_t jit_lo;
/* Why translated code last went back to the interpreter: 0 at a target not translated (or the translated range left),
 * 1 when the budget ran low, 2 at an instruction it does not translate (at r[15]), 3 at a SWI, 4 after a store that
 * overwrote translated code. */
extern int jit_exit;

/* The interpreter's question before jit_enter, inline: whether pc is translated (in the cache of targets), or this is
 * its turn to be counted (one entry in jit_every, by a ticket in a table indexed by the address, so that code not yet
 * hot costs the interpreter a load and a decrement at most entries rather than a call). */
typedef struct { uint32_t key; int32_t fn; } JitMap;
#define JIT_MAPN 4096u
#define JIT_TICKN 16384u
extern JitMap *jit_map;
extern uint8_t jit_tick[JIT_TICKN], jit_every;
static inline int jit_wanted(uint32_t pc) {
  /* (The cache's keys carry the mode in their low bits: jit.c's kbits.) */
  if (jit_map && (jit_map[(pc >> 2) & (JIT_MAPN - 1)].key ^ pc) < 4u) return 1;
  uint8_t *t = &jit_tick[(pc >> 2) & (JIT_TICKN - 1)];
  if (*t) { --*t; return 0; }
  *t = (uint8_t)(jit_every - 1);
  return 1;
}

/* Runs translated code from pc while it can, given the interpreter's budget (instructions until its next poll), and
 * returns what is left of it. s->r[15] is then where the interpreter goes on. Counts pc's heat, and translates hot
 * code, on the way. */
uint32_t jit_enter(Arm *s, uint32_t pc, uint32_t budget);
/* Page p's entry in mem_page changed (arm.c's mem_sync): generated code's own table for stores follows it. */
void jit_sync_page(uint32_t p);
/* Drops the translations of code in [lo, hi] (hi the last byte): its bytes are to change, or have. */
void jit_invalidate(uint32_t lo, uint32_t hi);
/* RISCOS_STATS: what the translator did. */
void jit_report(FILE *f);
/* For the tests: translate from lo upward (0 for everything), at hot entries (1: at once). */
void jit_configure(uint32_t lo, int hot);

#ifdef JIT_CHECK
/* The checking build (-DJIT_CHECK): every translated block is run, undone, interpreted, and the two compared. The
 * interpreter's side of it: while jit_ref is not 0 arm_run runs jit_ref - 1 instructions and returns, translating
 * nothing; while jit_ref_jmp is set an abort comes back there. */
extern uint32_t jit_ref;
extern jmp_buf *jit_ref_jmp;
extern unsigned long jit_checked, jit_mismatches, jit_selfmod;
#endif

#endif
