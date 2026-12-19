/* OS_Heap over guest memory (also the RMA and the system heap), and OS_HeapSort.
 * A heap: a header (magic "Heap", the first free block, the high-water mark, the end, as offsets), then blocks.
 * An allocated block is a size word and the caller's bytes, in whole words; free blocks are a sorted list.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAGIC 0x70616548u
#define FIRST 20u                     /* the first block's offset: its caller's bytes then lie on 8 bytes */

static uint32_t rd(uint32_t h, uint32_t off) { return mem_rd32(h + off); }
static void wr(uint32_t h, uint32_t off, uint32_t v) { mem_wr32(h + off, v); }

void heap_init(uint32_t h, uint32_t size) {
  wr(h, 0, MAGIC); wr(h, 4, 0); wr(h, 8, FIRST); wr(h, 12, size);
}

/* The RMA is mapped as its heap grows past its high-water mark, as RISC OS grows the area for a claim (kernel.c, "memory
 * given as used"). */
static void grown(uint32_t h, uint32_t off, uint32_t need) { if (h == RMA_BASE) mem_map(h + off, need); }

static int valid(uint32_t h) { return mem_ptr(h) && rd(h, 0) == MAGIC; }

/* The size word and the bytes, in whole words as RISC OS's heap gives them (a heap's user, the Toolbox, reckons so). */
static uint32_t block_need(uint32_t n) { return (n + 4 + 3) & ~3u; }

uint32_t heap_alloc(uint32_t h, uint32_t size) {
  if (!valid(h)) return 0;
  uint32_t need = block_need(size ? size : 1);
  uint32_t prev = 0, f = rd(h, 4);
  while (f) {
    uint32_t next = rd(h, f), fsize = rd(h, f + 4);
    if (fsize >= need) {
      uint32_t after;
      if (fsize - need >= 8) { after = f + need; wr(h, after, next); wr(h, after + 4, fsize - need); }
      else { after = next; need = fsize; }
      if (prev) wr(h, prev, after); else wr(h, 4, after);
      wr(h, f, need);
      return h + f + 4;
    }
    prev = f; f = next;
  }
  uint32_t base = rd(h, 8), end = rd(h, 12);
  if (base + need > end) return 0;
  grown(h, base, need);
  wr(h, base, need); wr(h, 8, base + need);
  return h + base + 4;
}

int heap_free(uint32_t h, uint32_t block) {
  if (!valid(h) || block < h + FIRST + 4 || block >= h + rd(h, 8)) return 0;
  uint32_t b = block - 4 - h, size = rd(h, b);
  if (!size || (size & 3)) return 0;
  /* Insert in address order, joining neighbours. */
  uint32_t prev = 0, f = rd(h, 4);
  while (f && f < b) { prev = f; f = rd(h, f); }
  if (f == b) return 0;                           /* freed twice */
  wr(h, b, f); wr(h, b + 4, size);
  if (prev) wr(h, prev, b); else wr(h, 4, b);
  if (f && b + size == f) { wr(h, b, rd(h, f)); wr(h, b + 4, size + rd(h, f + 4)); size += rd(h, f + 4); }
  if (prev && prev + rd(h, prev + 4) == b) { wr(h, prev, rd(h, b)); wr(h, prev + 4, rd(h, prev + 4) + size); b = prev; size = rd(h, b + 4); }
  /* A free block at the high-water mark gives its room back. */
  if (b + rd(h, b + 4) == rd(h, 8)) {
    uint32_t p = 0, q = rd(h, 4);
    while (q && q != b) { p = q; q = rd(h, q); }
    if (p) wr(h, p, 0); else wr(h, 4, 0);
    wr(h, 8, b);
  }
  return 1;
}

/* The bytes a heap has given out and not had back, their size words included. */
uint32_t heap_used(uint32_t h) {
  if (!valid(h)) return 0;
  uint32_t used = rd(h, 8) - FIRST;
  for (uint32_t f = rd(h, 4); f; f = rd(h, f)) used -= rd(h, f + 4);
  return used;
}

static uint32_t block_size(uint32_t h, uint32_t block) { return rd(h, block - 4 - h) - 4; }

err_t swi_heap(void) {
  uint32_t r = cpu.r[0], h = cpu.r[1];
  if (r != 0 && !valid(h)) return mkerr(0x1C2, "Not a heap");
  switch (r) {
    case 0: if (cpu.r[3] < 32) return mkerr(0x1C3, "Heap too small"); heap_init(h, cpu.r[3]); return 0;
    case 1: {
      uint32_t largest = 0, total = 0;
      for (uint32_t f = rd(h, 4); f; f = rd(h, f)) { uint32_t s = rd(h, f + 4); total += s; if (s > largest) largest = s; }
      uint32_t tail = rd(h, 12) - rd(h, 8); total += tail; if (tail > largest) largest = tail;
      cpu.r[2] = largest > 4 ? largest - 4 : 0; cpu.r[3] = total;
      return 0;
    }
    case 2: { uint32_t b = heap_alloc(h, cpu.r[3]); if (!b) return mkerr(0x184, "Not enough memory in heap"); cpu.r[2] = b; return 0; }
    case 3: if (!heap_free(h, cpu.r[2])) return mkerr(0x1C1, "Bad block for heap"); return 0;
    case 4: {
      uint32_t b = cpu.r[2]; int32_t change = (int32_t)cpu.r[3];
      if (b == 0xFFFFFFFFu || !b) { if (change <= 0) return 0; b = heap_alloc(h, (uint32_t)change); if (!b) return mkerr(0x184, "Not enough memory in heap"); cpu.r[2] = b; return 0; }
      uint32_t old = block_size(h, b);
      int64_t want = (int64_t)old + change;
      if (want <= 0) { heap_free(h, b); cpu.r[2] = 0xFFFFFFFFu; return 0; }
      uint32_t need = block_need((uint32_t)want), have = old + 4;
      if (need <= have) return 0;                  /* shrinking: kept as it is */
      /* At the high-water mark it grows in place. */
      uint32_t off = b - 4 - h;
      if (off + have == rd(h, 8) && off + need <= rd(h, 12)) { grown(h, off, need); wr(h, off, need); wr(h, 8, off + need); return 0; }
      uint32_t n = heap_alloc(h, (uint32_t)want);
      if (!n) return mkerr(0x184, "Not enough memory in heap");
      uint8_t *tmp = malloc(old); mem_read(tmp, b, old); mem_write(n, tmp, old); free(tmp);
      heap_free(h, b);
      cpu.r[2] = n; return 0;
    }
    case 5: {
      /* By whole words, rounded towards 0. Asked to shrink past its high-water mark, it shrinks to that and the call
       * fails with R3 the bytes it did shrink by (a positive number), as RISC OS's does: a program shrinking a page at a
       * time stops at that error. */
      int32_t change = (int32_t)cpu.r[3];
      change = change < 0 ? -(int32_t)((uint32_t)-(int64_t)change & ~3u) : (int32_t)((uint32_t)change & ~3u);
      uint32_t old = rd(h, 12), base = rd(h, 8);
      if ((int64_t)old + change < base) { wr(h, 12, base); cpu.r[3] = old - base; return mkerr(0x187, "Can't shrink heap any further"); }
      wr(h, 12, (uint32_t)((int64_t)old + change)); cpu.r[3] = (uint32_t)change;
      return 0;
    }
    case 6: cpu.r[3] = block_size(h, cpu.r[2]); return 0;
    case 7: {
      /* Aligned: allocate enough to align within, as a plain block (the slack stays in it). */
      uint32_t align = cpu.r[2] ? cpu.r[2] : 8, size = cpu.r[3];
      uint32_t b = heap_alloc(h, size + align);
      if (!b) return mkerr(0x184, "Not enough memory in heap");
      if (b % align) {
        /* Rare: carve the block so the caller's bytes start aligned, keeping the size word just before. */
        uint32_t a = (b + align - 1) & ~(align - 1);
        uint32_t off = b - 4 - h, total = rd(h, off), shift = a - b;
        if (shift < 8) { a += align; shift += align; }
        wr(h, off, shift); heap_free(h, b);
        wr(h, a - 4 - h, total - shift);
        b = a;
      }
      cpu.r[2] = b; return 0;
    }
    default: return mkerr(0x1C4, "Bad heap reason code");
  }
}

/* OS_HeapSort: an array of words sorted by a built-in comparison or an ARM routine. */
static int sort_type; static uint32_t sort_ws, sort_proc;
static int cmp(const void *pa, const void *pb) {
  uint32_t a = *(const uint32_t *)pa, b = *(const uint32_t *)pb;
  switch (sort_type) {
    case 0: return a < b ? -1 : a > b;
    case 1: return (int32_t)a < (int32_t)b ? -1 : (int32_t)a > (int32_t)b;
    case 2: { uint32_t x = mem_rd32(a), y = mem_rd32(b); return x < y ? -1 : x > y; }
    case 3: { int32_t x = (int32_t)mem_rd32(a), y = (int32_t)mem_rd32(b); return x < y ? -1 : x > y; }
    case 4: case 5: {
      char x[256], y[256]; mem_str(x, sizeof x, a, 1); mem_str(y, sizeof y, b, 1);
      return sort_type == 4 ? strcmp(x, y) : strcasecmp(x, y);
    }
    default: {
      uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
      cpu.r[0] = a; cpu.r[1] = b; cpu.r[12] = sort_ws;
      uint32_t psr = call_arm(sort_proc, MODE_SVC);
      memcpy(cpu.r, regs, sizeof regs);
      int n = (psr >> 31) & 1, v = (psr >> 28) & 1, z = (psr >> 30) & 1;
      return n != v ? -1 : z ? 0 : 1;
    }
  }
}
/* r2 is a type (0 to 5) or a routine, called with r12 = r3. Flags (OS_HeapSort: the top bits of r1; OS_HeapSort32:
 * r7): bit 30, the array is first made as pointers to the objects at r4, r5 bytes each; bit 31, the objects
 * themselves are then put in order (and the pointers with them). */
err_t swi_heap_sort(uint32_t n) {
  uint32_t count = cpu.r[0], flags = n == 0x7F ? cpu.r[7] : cpu.r[1] & 0xE0000000u;
  uint32_t arr = n == 0x7F ? cpu.r[1] : cpu.r[1] & 0x1FFFFFFFu, type = cpu.r[2];
  uint32_t objs = cpu.r[4], size = cpu.r[5];
  if (!count) return 0;
  sort_type = type <= 5 ? (int)type : 6; sort_proc = type; sort_ws = cpu.r[3];
  if (flags & 0x40000000u) for (uint32_t i = 0; i < count; i++) mem_wr32(arr + 4 * i, objs + i * size);
  uint32_t *v = malloc(4 * (size_t)count);
  mem_read(v, arr, 4 * count);
  qsort(v, count, 4, cmp);
  if ((flags & 0x80000000u) && size) {
    uint8_t *tmp = malloc((size_t)count * size), *one = malloc(size);
    for (uint32_t i = 0; i < count; i++) { mem_read(one, v[i], size); memcpy(tmp + (size_t)i * size, one, size); }
    mem_write(objs, tmp, count * size);
    for (uint32_t i = 0; i < count; i++) v[i] = objs + i * size;
    free(tmp); free(one);
  }
  mem_write(arr, v, 4 * count);
  free(v);
  return 0;
}
