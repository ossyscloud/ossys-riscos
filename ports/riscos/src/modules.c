/* The module loader: relocatable modules from files, run as ARM code. Modules in the add-on's directory are
 * known by an index (title, SWI chunk and names, *commands) and loaded the first time one of them is wanted:
 * a SWI in its chunk, one of its commands, RMEnsure, OS_Module's lookups.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "shadow.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

char modules_dir[1024];
int modules_no_lazy;      /* while the core modules start: a SWI of one not yet loaded is unknown, as in a ROM's order */

typedef struct Mod {
  char title[64];
  char file[1024];        /* where it is loaded from, when known and not yet loaded */
  uint32_t swibase;       /* its SWI chunk, or 0 */
  char prefix[64];
  char **swis; int nswis;
  char **cmds; int ncmds;
  uint32_t base;          /* in the RMA once loaded */
  uint32_t pw;            /* its private word */
  uint32_t romaddr;       /* where it ran in the ROM: it is put back there (some hold addresses within themselves) */
  int loading;
  int is26;               /* a 26-bit module: its code in the 26-bit modules' heap, entered in the 26-bit SVC mode */
  int instances;          /* instantiations made beyond the first (OS_Module 14): all share the one workspace */
  int from_record;        /* known because another task of the session loaded it (shared.c) */
  uint32_t len;           /* its code's length, once loaded */
} Mod;

/* Each a block of its own, so that a module's entry stays where it is while a module's start loads another. */
static Mod **mods; static int nmods;

static uint32_t hdr(Mod *m, int off) { return mem_rd32(m->base + (uint32_t)off); }

static Mod *add_mod(const char *title) {
  mods = realloc(mods, sizeof *mods * (size_t)(nmods + 1));
  Mod *m = mods[nmods++] = calloc(1, sizeof *m);
  snprintf(m->title, sizeof m->title, "%s", title);
  return m;
}

static Mod *by_title(const char *t) {
  for (int i = 0; i < nmods; i++) if (!strcasecmp(mods[i]->title, t)) return mods[i];
  return 0;
}

int module_running(const char *title) { Mod *m = by_title(title); return m && m->base && !m->loading; }
int module_extent(const char *title, uint32_t *base, uint32_t *len) {
  Mod *m = by_title(title);
  if (!m || !m->base) return 0;
  *base = m->base; *len = m->len;
  return 1;
}

/* Reads a module's header from a host buffer: title, SWI chunk and names, commands. */
static void describe(Mod *m, const uint8_t *d, uint32_t len) {
  #define W(o) ((o) + 4 <= len ? (uint32_t)d[o] | (uint32_t)d[(o) + 1] << 8 | (uint32_t)d[(o) + 2] << 16 | (uint32_t)d[(o) + 3] << 24 : 0)
  uint32_t t = W(16);
  if (t && t < len) snprintf(m->title, sizeof m->title, "%.*s", (int)strnlen((const char *)d + t, len - t < 63 ? len - t : 63), (const char *)d + t);
  m->swibase = W(28) & ~63u;
  uint32_t dec = W(36);
  if (m->swibase && dec && dec < len) {
    const char *p = (const char *)d + dec;
    snprintf(m->prefix, sizeof m->prefix, "%s", p);
    p += strlen(p) + 1;
    while ((const uint8_t *)p < d + len && *p) { m->swis = realloc(m->swis, sizeof(char *) * (size_t)(m->nswis + 1)); m->swis[m->nswis++] = strdup(p); p += strlen(p) + 1; }
  }
  uint32_t ct = W(24);
  if (ct && ct < len) {
    uint32_t o = ct;
    while (o < len && d[o]) {
      const char *name = (const char *)d + o;
      m->cmds = realloc(m->cmds, sizeof(char *) * (size_t)(m->ncmds + 1)); m->cmds[m->ncmds++] = strdup(name);
      o += (uint32_t)strlen(name) + 1; o = (o + 3) & ~3u; o += 16;
    }
  }
  #undef W
}

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* One of a squeezed module's two tables of words, each entry a step from the one before (the first from -1): a byte
 * below 10 is a run of steps of one (0: a literal step follows, in four bytes for the first table, three for the
 * second), up to 91 a step of 0 to 81, up to 173 a step in that byte and the next, and above in that byte and two more (the low byte first).
 * Gives the position after it, or 0 if it runs past `end`. */
static const uint8_t *sqz_table(const uint8_t *p, const uint8_t *end, uint32_t *t, uint32_t n, int four) {
  uint32_t prev = 0xFFFFFFFFu, k = 0;
  while (k < n) {
    if (p >= end) return 0;
    uint32_t b = *p++;
    if (b == 0) {
      if (p + 3 + four > end) return 0;
      uint32_t v = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (four ? (uint32_t)p[3] << 24 : 0); p += 3 + four;
      t[k++] = prev += v;
    } else if (b < 10) {
      for (; b && k < n; b--) t[k++] = ++prev;
    } else if (b < 92) t[k++] = prev += b - 10;
    else if (b < 174) { if (p >= end) return 0; t[k++] = prev += (b - 92) << 8 | p[0]; p++; }
    else { if (p + 2 > end) return 0; t[k++] = prev += (b - 174) << 16 | (uint32_t)p[1] << 8 | p[0]; p += 2; }
  }
  return p;
}

/* A squeezed module (the init entry's offset with its top bit set: the rest is the size of the squeezed module, whose
 * last five words give the sizes of the module, of the code and of the tables, and the tables' lengths) as the module
 * itself, as RISC OS's kernel expands one when it is loaded; 0 if it is not one or does not decode. The code is read
 * backwards, a byte at a time, each byte two nibbles saying how the next two words (from the top down) are made:
 * 0 a zero word, 1 a literal word, 2 to 8 an entry of the second table (with the next byte for its index's low half)
 * shifted up a byte with a byte more, 9 to 15 an entry of the first table. */
static uint8_t *unsqueeze(const uint8_t *d, uint32_t len, uint32_t *out_len) {
  if (len < 28 || !(le32(d + 4) & 0x80000000u)) return 0;
  uint32_t size = le32(d + 4) & 0x7FFFFFFFu;
  if (size < 20 || size > len) return 0;
  const uint8_t *end = d + size - 20;
  uint32_t dsize = le32(end), esize = le32(end + 4), tsize = le32(end + 8), nshort = le32(end + 12), nlong = le32(end + 16);
  if (tsize > (uint32_t)(end - d) || esize > (uint32_t)(end - d) - tsize || (dsize & 7) || dsize > 64u << 20 || nshort > 0x700 || nlong > 0x700) return 0;
  const uint8_t *tab = end - tsize, *code = tab - esize;
  uint32_t *shorts = calloc(nshort + nlong + 1, 4), *longs = shorts + nshort;
  uint8_t *m = malloc(dsize + 1);
  if (m) m[dsize] = 0;   /* (a terminator past the end, for describe's names) */
  const uint8_t *rest = shorts && m ? sqz_table(tab, end, shorts, nshort, 1) : 0;
  int ok = rest && sqz_table(rest, end, longs, nlong, 0);
  uint8_t *at = m + dsize;
  for (const uint8_t *q = tab; ok && q > code;) {
    uint32_t pair = *--q, w[2];
    for (int h = 0; h < 2 && ok; h++) {
      uint32_t nib = h ? pair >> 4 : pair & 15;
      if (nib >= 9) { if (q <= code) { ok = 0; break; } uint32_t i = (nib - 9) << 8 | *--q; ok = i < nshort; w[h] = ok ? shorts[i] : 0; }
      else if (nib >= 2) { if (q - 2 < code) { ok = 0; break; } uint32_t i = (nib - 2) << 8 | *--q; ok = i < nlong; w[h] = ok ? longs[i] << 8 | *--q : 0; }
      else if (nib == 0) w[h] = 0;
      else { if (q - 4 < code) { ok = 0; break; } uint32_t v = *--q; v |= (uint32_t)*--q << 8; v |= (uint32_t)*--q << 16; v |= (uint32_t)*--q << 24; w[h] = v; }
    }
    if (!ok || at - 8 < m) { ok = 0; break; }
    at -= 8;
    for (int h = 0; h < 2; h++) { at[4 * h] = (uint8_t)w[h]; at[4 * h + 1] = (uint8_t)(w[h] >> 8); at[4 * h + 2] = (uint8_t)(w[h] >> 16); at[4 * h + 3] = (uint8_t)(w[h] >> 24); }
  }
  free(shorts);
  if (!ok || at != m) { free(m); return 0; }
  *out_len = dsize;
  return m;
}

static uint8_t *read_host(const char *path, uint32_t *len) {
  int fd = sh_open(path, O_RDONLY, 0); if (fd < 0) return 0;
  struct stat st; if (fstat(fd, &st)) { close(fd); return 0; }
  uint8_t *d = malloc((size_t)st.st_size + 1);
  if (!d) { close(fd); return 0; }
  ssize_t n = read(fd, d, (size_t)st.st_size); close(fd);
  if (n != st.st_size) { free(d); return 0; }
  d[n] = 0;   /* (a terminator past the end: describe reads names that a module may leave unterminated) */
  *len = (uint32_t)n;
  uint32_t ulen; uint8_t *u = unsqueeze(d, *len, &ulen);
  if (u) { free(d); *len = ulen; return u; }
  return d;
}

/* UtilityModule is the kernel's own, first in the chain and always there (OS_Module 18 finds it; its help gives the
 * OS's version); HostFS is the filing system's module. Their headers have no code behind them: the kernel here does
 * their work. */
#define UTILITY_BASE 0xFC017C1Cu   /* where RISC OS 5.30's IOMD ROM has it */
#define HOSTFS_BASE  0xFC017F00u   /* (in the same page) */
/* A resident module of the kernel's own, a header with no code: the module stands for something the kernel provides
 * in C, so that a program that looks it up (OS_Module 18) or reads the current filing system's module (OS_FSControl
 * 20) finds what RISC OS has. */
static Mod *resident_module(uint32_t base, const char *title, const char *help) {
  Mod *m = add_mod(title);
  mem_map(base & ~0xFFFu, 0x1000);
  uint32_t tl = (uint32_t)strlen(title) + 1, hl = (uint32_t)strlen(help) + 1;
  uint32_t t = 0x34, h = t + tl, f = (h + hl + 3) & ~3u;
  for (uint32_t o = 0; o < 0x34; o += 4) mem_wr32(base + o, 0);
  mem_wr32(base + 16, t); mem_wr32(base + 20, h); mem_wr32(base + 48, f);
  mem_write(base + t, title, tl); mem_write(base + h, help, hl);
  mem_wr32(base + f, 1);                         /* 32-bit */
  m->base = base; m->romaddr = base;
  m->pw = heap_alloc(SYSHEAP_BASE, 4); mem_wr32(m->pw, 0);
  return m;
}

uint32_t hostfs_base, hostfs_pw;
static void resident_modules(void) {
  resident_module(UTILITY_BASE, "UtilityModule", "MOS Utilities\t5.30 (15 May 2024)");
  Mod *h = resident_module(HOSTFS_BASE, "HostFS", "HostFS\t1.00 (12 Dec 2026)");
  hostfs_base = h->base; hostfs_pw = h->pw;
}

/* The index the fetch tool writes: one module a line, tab-separated: title, file, SWI base, prefix,
 * SWI names (comma-separated), commands (comma-separated). Without one, every ",ffa" file is read. */
/* One index's lines: a file's name relative to dir, or whole; with skip_known, a title already known is passed over. */
static Mod *index_line(char *line, const char *dir, int skip_known) {
  line[strcspn(line, "\n")] = 0;
  char *fields[7] = { 0 }; int nf = 0;
  for (char *p = line; nf < 7;) { fields[nf++] = p; char *t = strchr(p, '\t'); if (!t) break; *t = 0; p = t + 1; }
  if (nf < 2 || line[0] == '#' || (skip_known && by_title(fields[0]))) return 0;
  Mod *m = add_mod(fields[0]);
  if (fields[1][0] == '/') snprintf(m->file, sizeof m->file, "%s", fields[1]); else snprintf(m->file, sizeof m->file, "%s/%s", dir, fields[1]);
  if (nf > 2) m->swibase = (uint32_t)strtoul(fields[2], 0, 16);
  if (nf > 3) snprintf(m->prefix, sizeof m->prefix, "%s", fields[3]);
  if (nf > 4 && *fields[4]) for (char *s = strtok(fields[4], ","); s; s = strtok(0, ",")) { m->swis = realloc(m->swis, sizeof(char *) * (size_t)(m->nswis + 1)); m->swis[m->nswis++] = strdup(s); }
  if (nf > 6) m->romaddr = (uint32_t)strtoul(fields[6], 0, 16);
  if (nf > 5 && *fields[5]) for (char *s = strtok(fields[5], ","); s; s = strtok(0, ",")) { m->cmds = realloc(m->cmds, sizeof(char *) * (size_t)(m->ncmds + 1)); m->cmds[m->ncmds++] = strdup(s); }
  return m;
}
static void read_index(FILE *f, const char *dir, int skip_known) {
  char line[16384];
  while (fgets(line, sizeof line, f)) index_line(line, dir, skip_known);
}

/* A module's line of an index of whole paths. */
static int format_line(const Mod *m, const char *file, char *out, size_t size) {
  size_t o = (size_t)snprintf(out, size, "%s\t%s\t%X\t%s\t", m->title, file, m->swibase, m->prefix);
  for (int k = 0; k < m->nswis && o < size; k++) o += (size_t)snprintf(out + o, size - o, "%s%s", k ? "," : "", m->swis[k]);
  if (o < size) o += (size_t)snprintf(out + o, size - o, "\t");
  for (int k = 0; k < m->ncmds && o < size; k++) o += (size_t)snprintf(out + o, size - o, "%s%s", k ? "," : "", m->cmds[k]);
  return o < size ? 0 : -1;
}
static int in_system(const char *file) { size_t dl = strlen(modules_dir); return dl && !strncmp(file, modules_dir, dl) && file[dl] == '/'; }

/* What another task of the session loaded and killed (shared.c): known, and loaded here when first used, as the system's
 * are; a title known here already stays as it is. */
void modules_take(const char *line) {
  char l[16384]; snprintf(l, sizeof l, "%s", line);
  Mod *m = index_line(l, "", 1);
  if (m) m->from_record = 1;
}
void modules_forget(const char *title) {
  Mod *m = by_title(title);
  if (m && m->from_record && !m->base) m->file[0] = 0;
}

void modules_init(const char *dir) {
  snprintf(modules_dir, sizeof modules_dir, "%s", dir);
  resident_modules();
  char path[1200]; snprintf(path, sizeof path, "%s/Index", dir);
  FILE *f = fopen(path, "r");
  if (f) {
    read_index(f, dir, 0);
    fclose(f);
    return;
  }
  DIR *d = opendir(dir); if (!d) return;
  struct dirent *e;
  while ((e = readdir(d))) {
    size_t n = strlen(e->d_name);
    if (n < 5 || strcasecmp(e->d_name + n - 4, ",ffa")) continue;
    char p[2048]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
    uint32_t len; uint8_t *data = read_host(p, &len); if (!data) continue;
    Mod *m = add_mod(""); describe(m, data, len); snprintf(m->file, sizeof m->file, "%s", p);
    free(data);
  }
  closedir(d);
}

/* Modules known beyond the system's own (resources' modules the build found loaded, !Boot/Modules): an index of whole
 * paths, each loaded when first used as the system's are; a title the system's modules have is theirs. */
void modules_index(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) return;
  read_index(f, "", 1);
  fclose(f);
}

/* The modules loaded now from outside the system's directory, appended to an index of whole paths (riscos -vars). */
int modules_save_loaded(const char *path) {
  FILE *f = fopen(path, "a");
  if (!f) return -1;
  char line[16384];
  for (int i = 0; i < nmods; i++) {
    Mod *m = mods[i];
    if (!m->base || m->file[0] != '/' || in_system(m->file)) continue;
    if (!format_line(m, m->file, line, sizeof line)) fprintf(f, "%s\n", line);
  }
  return fclose(f);
}

/* Initialises a module that is in memory. */
int modules_starting;          /* module initialisations under way */
static uint32_t init_instance;     /* R11 for an initialisation: the instantiation's number, 0 for the first */
static err_t init_module(Mod *m, const char *tail) {
  if (!m->pw) { m->pw = heap_alloc(SYSHEAP_BASE, 4); mem_wr32(m->pw, 0); }
  uint32_t init = hdr(m, 4);
  if (!init) return 0;
  uint32_t env = 0;
  if (tail && *tail) { env = heap_alloc(SYSHEAP_BASE, (uint32_t)strlen(tail) + 1); mem_write(env, tail, (uint32_t)strlen(tail) + 1); }
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
  cpu.r[10] = env; cpu.r[11] = init_instance; cpu.r[12] = m->pw;
  if (verbose) fprintf(stderr, "[riscos] initialising %s\n", m->title);
  modules_starting++;
  uint32_t psr = call_arm(m->base + init, MODE_SVC);
  modules_starting--;
  err_t e = (psr & PSR_V) ? cpu.r[0] : 0;
  memcpy(cpu.r, regs, sizeof regs);
  if (e && verbose) fprintf(stderr, "[riscos] %s failed to start: %s\n", m->title, errmsg(e));
  /* As RISC OS discards a module that will not start: a later start begins with a private word of nothing, not the
   * one the failed start left. */
  if (e) mem_wr32(m->pw, 0);
  return e;
}

/* Puts a module's bytes into the RMA and starts it. */
static err_t insert(Mod *m, const uint8_t *data, uint32_t len, const char *tail) {
  uint32_t b;
  if (m->is26) {
    /* (With RISCOS$26Bit Off, as RISC OS 5 does: refused, for an emulator the user has loaded to take.) */
    if (!own26()) return mkerr(0x10D, "Module '%s' is not 32-bit compatible", m->title);
    err_t e = mod26_area(); if (e) return e;
  }
  /* A ROM module is preceded by its length (plus the word's own 4), as the ROM's module chain is laid out: what reads
   * a module's size from the word before it, as from an RMA block's, finds it so (an emulator copying BASIC). */
  if (m->romaddr) { b = m->romaddr; mem_map(b - 4, len + 4); mem_wr32(b - 4, len + 4); }
  else if (!(b = heap_alloc(m->is26 ? MOD26_BASE : RMA_BASE, len))) return mkerr(0x184, "Not enough room in the RMA for %s", m->title);
  mem_write(b, data, len);
  jit_invalidate(b - 4, b + len - 1);    /* (code translated where it now is, a ROM module's address, is not its) */
  m->base = b; m->len = len;
  m->loading = 1;
  err_t e = init_module(m, tail);
  m->loading = 0;
  if (e) { if (!m->romaddr) heap_free(m->is26 ? MOD26_BASE : RMA_BASE, b); m->base = 0; return e; }
  if (verbose) fprintf(stderr, "[riscos] %s at &%08X\n", m->title, b);
  /* A module started while a printer driver is on (the FontManager, first used by what is being printed) is told so,
   * as it would have been had it been there, as in a ROM, when the driver said so. */
  uint32_t svc = printer_on ? hdr(m, 12) : 0;
  if (svc) {
    uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
    cpu.r[1] = 0x41; cpu.r[2] = 0xFFFFFFFFu; cpu.r[12] = m->pw;
    call_arm(m->base + svc, MODE_SVC);
    memcpy(cpu.r, regs, sizeof regs);
  }
  /* Others may want to know: Service_ModuleStarted would go here. */
  return 0;
}

/* Whether a module from the ROM, at its ROM address, branches with link into the ROM's SharedCLibrary. (Data that
 * happens to decode as such a branch would only start the library early.) */
static int rom_calls_clib(uint32_t at, const uint8_t *d, uint32_t len) {
  static uint32_t lo, hi; static int known;
  if (!known) {
    known = 1;
    Mod *c = by_title("SharedCLibrary");
    struct stat st;
    if (c && c->romaddr && c->file[0] && !stat(c->file, &st)) { lo = c->romaddr; hi = c->romaddr + (uint32_t)st.st_size; }
  }
  if (!lo) return 0;
  for (uint32_t o = 0; o + 4 <= len; o += 4) {
    uint32_t w = (uint32_t)d[o] | (uint32_t)d[o + 1] << 8 | (uint32_t)d[o + 2] << 16 | (uint32_t)d[o + 3] << 24;
    if ((w & 0x0F000000u) != 0x0B000000u || (w >> 28) == 0xF) continue;
    uint32_t target = at + o + 8 + (uint32_t)((int32_t)(w << 8) >> 6);
    if (target >= lo && target < hi) return 1;
  }
  return 0;
}

static int says_32bit(const uint8_t *d, uint32_t len);
static err_t ensure_loaded(Mod *m) {
  if (m->base) return 0;
  if (m->loading) return mkerr(0x101, "Module %s is starting", m->title);
  if (!m->file[0]) return mkerr(0x102, "Module %s not found", m->title);
  /* The Wimp is the personality's own (wimp.c): RISC OS's WindowManager, which owns a whole screen, never runs. */
  if (!strcmp(m->title, "WindowManager")) return mkerr(0x101, "WindowManager is the personality's own");
  if (!strcmp(m->title, "SoundDMA")) return mkerr(0x101, "SoundDMA is the personality's own");
  if (!strcmp(m->title, "ADFS")) return mkerr(0x101, "ADFS is the personality's own: its files are the disc");
  if (!strcmp(m->title, "TaskWindow")) return mkerr(0x101, "TaskWindow is the personality's own");
  /* Modules with no SWIs are started for those that need them: the ROM's fonts (in ResourceFS) for the FontManager. */
  if (!strcmp(m->title, "FontManager")) module_ensure("ROMFonts");
  uint32_t len; uint8_t *d = read_host(m->file, &len);
  if (!d) return mkerr(0x101, "Module %s can't be read", m->title);
  /* As for one loaded from its file by name: one that does not say it is 32-bit (one another task loaded, known from
   * the session's record) runs in the 26-bit modes, its code in their heap. */
  m->is26 = !m->romaddr && !says_32bit(d, len);
  /* A ROM C module is linked against the ROM's copy of the C library: its stubs branch straight into the
   * SharedCLibrary at its ROM address (_Shared_Lib_Module_SWI_Code, then every library routine), with no SWI to
   * load it on the way. So the library is started first. */
  if (m->romaddr && strcmp(m->title, "SharedCLibrary") && rom_calls_clib(m->romaddr, d, len)) {
    err_t ce = module_ensure("SharedCLibrary");
    if (ce) { free(d); return ce; }
  }
  err_t e = insert(m, d, len, "");
  free(d);
  /* The Toolbox's object classes must be there before a task calls Toolbox_Initialise: each learns of the task by
   * the service call that it sends then (Service_ToolboxTaskBorn), as all are resident in a ROM. */
  if (!e && !strcmp(m->title, "Toolbox")) {
    static const char *const classes[] = { "Window", "ToolAction", "Menu", "Iconbar", "ColourDbox", "ColourMenu", "DCS",
      "FileInfo", "FontDbox", "FontMenu", "PrintDbox", "ProgInfo", "SaveAs", "Scale", "TextGadgets", 0 };
    for (int i = 0; classes[i]; i++) {
      Mod *c = by_title(classes[i]);
      if (c && !c->base) { err_t ce = ensure_loaded(c); if (ce && verbose) fprintf(stderr, "[riscos] %s: %s\n", classes[i], errmsg(ce)); }
    }
  }
  /* The printer drivers: PDriver shares the PDriver SWIs among the drivers that declare themselves to it, and
   * PostScript's, PDriverPS (no SWIs of its own), is made the current printer, set up as !Printers would set it up for
   * a PostScript printer, so that a program prints without !Printers having been run (print.c). */
  if (!e && !strcmp(m->title, "PDriver")) print_driver_start();
  /* The ROM's voices (no SWIs of their own) install themselves with SoundChannels as it starts, as in a ROM. */
  if (!e && !strcmp(m->title, "SoundChannels")) {
    static const char *const voices[] = { "WaveSynth", "StringLib", "Percussion", 0 };
    for (int i = 0; voices[i]; i++) {
      Mod *c = by_title(voices[i]);
      if (c && !c->base) { err_t ce = ensure_loaded(c); if (ce && verbose) fprintf(stderr, "[riscos] %s: %s\n", voices[i], errmsg(ce)); }
    }
  }
  return e;
}

err_t module_ensure(const char *title) {
  Mod *m = by_title(title);
  if (!m) return mkerr(0x102, "Module '%s' not found", title);
  return ensure_loaded(m);
}

/* Whether a module says it is 32-bit, as RISC OS 5's kernel asks before it takes one: a SWI chunk of the usual form,
 * the later header fields word-aligned offsets within it, and bit 0 of the word its flags field points to. */
static int says_32bit(const uint8_t *d, uint32_t len) {
  if (len < 0x34) return 0;
  uint32_t chunk = le32(d + 0x1C);
  if ((chunk & 0xFF000000u) || (chunk & 63)) return 0;
  for (uint32_t at = 0x20; at <= 0x30; at += 4) {
    uint32_t o = le32(d + at);
    if ((at != 0x24 && (o & 3)) || o >= len) return 0;
  }
  uint32_t f = le32(d + 0x30);
  return f + 4 <= len && (le32(d + f) & 1);
}

/* Whether a module file is a 26-bit one (it does not say it is 32-bit). */
int module_file_is26(const char *host) {
  uint32_t len; uint8_t *d = read_host(host, &len);
  if (!d) return 0;
  int r = !says_32bit(d, len);
  free(d);
  return r;
}

/* Whether a module, loaded or not, offers a *command of this name. */
int module_has_command(const char *name) {
  for (int i = 0; i < nmods; i++) for (int k = 0; k < mods[i]->ncmds; k++) if (!strcasecmp(mods[i]->cmds[k], name)) return 1;
  return 0;
}

/* Ends a module: its finalisation, and its code freed. */
static void kill_module(Mod *m) {
  m->instances = 0;
  if (!m->base) return;
  uint32_t fin = hdr(m, 8);
  if (fin) { uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs); cpu.r[10] = 0; cpu.r[12] = m->pw; call_arm(m->base + fin, MODE_SVC); memcpy(cpu.r, regs, sizeof regs); }
  if (!m->romaddr) heap_free(m->is26 ? MOD26_BASE : RMA_BASE, m->base);
  jit_invalidate(m->base, m->base + m->len - 1);
  m->base = 0;
}

int module_was_loaded;   /* set when a load is refused because a module of that title is loaded already */
int module_keep_loaded;  /* while set, a load of a module loaded already is refused (module_was_loaded) */
err_t module_load_file(const char *host, const char *tail, uint32_t *base) {
  uint32_t len; uint8_t *d = read_host(host, &len);
  if (!d) return mkerr(0xD6, "File not found");
  Mod probe; memset(&probe, 0, sizeof probe); describe(&probe, d, len);
  Mod *m = by_title(probe.title);
  if (m && m->base && module_keep_loaded) { free(d); module_was_loaded = 1; return mkerr(0x101, "Module %s is already loaded", probe.title); }
  /* One loaded already is replaced, as RISC OS's OS_Module 1 does: it is finalised and the file's started in its
   * place (an application that finds an older one by *RMEnsure, or none it can read the version of, loads its own).
   * One from the ROM gives way to the file's in the RMA, its own code left where it was. */
  if (m && m->base) {
    if (m->loading) { free(d); return mkerr(0x101, "Module %s is starting", m->title); }
    kill_module(m);
    if (strcmp(m->file, host)) { snprintf(m->file, sizeof m->file, "%s", host); m->romaddr = 0; }
  }
  if (m && m->from_record) { snprintf(m->file, sizeof m->file, "%s", host); m->from_record = 0; }
  if (!m) { m = add_mod(probe.title); m->swibase = probe.swibase; snprintf(m->prefix, sizeof m->prefix, "%s", probe.prefix); m->swis = probe.swis; m->nswis = probe.nswis; m->cmds = probe.cmds; m->ncmds = probe.ncmds; }
  if (!m->file[0]) snprintf(m->file, sizeof m->file, "%s", host);
  /* One that does not say it is 32-bit (which RISC OS 5 refuses) runs in the 26-bit modes. */
  m->is26 = !m->romaddr && !says_32bit(d, len);
  err_t e = insert(m, d, len, tail);
  free(d);
  if (!e && base) *base = m->base;
  /* For the session's other tasks, which load it when they first use it. */
  if (!e && shared_recording && !m->romaddr && host[0] == '/' && !in_system(host)) {
    char line[16384]; if (!format_line(m, host, line, sizeof line)) shared_module(m->title, line);
  }
  return e;
}

/* RISCOS_STATS: the modules loaded, each with its place and its code's length; the totals of the ROM's (at their ROM
 * addresses, the same bytes in every process) and of the rest (in the RMA or the 26-bit modules' heap). */
void modules_report(FILE *f, uint32_t *rom, uint32_t *own) {
  *rom = *own = 0;
  for (int i = 0; i < nmods; i++) {
    Mod *m = mods[i];
    if (!m->base || !m->len) continue;
    fprintf(f, "[riscos]   %-20s &%08X %7u %s\n", m->title, m->base, m->len, m->romaddr ? "rom" : m->is26 ? "26-bit" : "rma");
    if (m->romaddr) *rom += m->len; else *own += m->len;
  }
}

/* ------------------------------------------------------------------------------------------------ SWIs */

err_t module_swi(uint32_t number, int *found) {
  uint32_t chunk = number & ~63u;
  for (int i = 0; i < nmods; i++) {
    Mod *m = mods[i];
    if (m->swibase != chunk) continue;
    if (!m->base && modules_no_lazy) return 0;
    *found = 1;
    err_t e = ensure_loaded(m); if (e) return e;
    uint32_t h = hdr(m, 32);
    if (!h) return mkerr(0x1E6, "SWI &%X not known", number);
    uint32_t r10 = cpu.r[10], r11 = cpu.r[11], r12 = cpu.r[12];
    uint32_t caller = cpu.cpsr;
    cpu.r[11] = number & 63; cpu.r[12] = m->pw;
    /* A handler is entered with V clear, as RISC OS's dispatcher's comparisons leave it: one that returns without
     * touching V (the FontManager's Font_ListFonts) must not give back the caller's V as an error. (A 26-bit handler
     * returns with the flags of its R14, where V set is an error.) */
    cpu.cpsr &= ~PSR_V;
    uint32_t psr = call_arm(m->base + h, MODE_SVC);
    cpu.r[10] = r10; cpu.r[11] = r11; cpu.r[12] = r12;
    /* The handler's flags go back to the caller (C, and V for an error). */
    cpu.cpsr = (caller & 0x0FFFFFFFu) | (psr & 0xF0000000u);
    if (psr & PSR_V) return cpu.r[0];
    return 0;
  }
  return 0;
}

uint32_t module_swi_number(const char *name) {
  const char *us = strchr(name, '_');
  if (!us) return ~0u;
  for (int i = 0; i < nmods; i++) {
    Mod *m = mods[i];
    if (!m->swibase || strncmp(m->prefix, name, (size_t)(us - name)) || m->prefix[us - name]) continue;
    for (int k = 0; k < m->nswis; k++) if (!strcmp(m->swis[k], us + 1)) return m->swibase + (uint32_t)k;
  }
  return ~0u;
}

const char *module_swi_name(uint32_t number, char *buf, int size) {
  for (int i = 0; i < nmods; i++) {
    Mod *m = mods[i];
    if (m->swibase != (number & ~63u) || !m->prefix[0]) continue;
    uint32_t k = number & 63;
    if (k < (uint32_t)m->nswis) snprintf(buf, (size_t)size, "%s_%s", m->prefix, m->swis[k]);
    else snprintf(buf, (size_t)size, "%s_%u", m->prefix, k);
    return buf;
  }
  return 0;
}

/* ------------------------------------------------------------------------------------------------ commands */

int module_find_command(const char *name, err_t *e, const char *tail) {
  for (int i = 0; i < nmods; i++) {
    Mod *m = mods[i];
    int has = 0;
    for (int k = 0; k < m->ncmds; k++) if (!strcasecmp(m->cmds[k], name)) { has = 1; break; }
    if (!has) continue;
    if ((*e = ensure_loaded(m))) return 1;
    uint32_t ct = hdr(m, 24);
    for (uint32_t o = m->base + ct;;) {
      char cn[128]; int n = mem_str(cn, sizeof cn, o, 1);
      if (!n) break;
      uint32_t w = (o + (uint32_t)n + 1 + 3) & ~3u;
      uint32_t code = mem_rd32(w), info = mem_rd32(w + 4);
      if (!strcasecmp(cn, name)) {
        if (!code) return 0;
        /* Count the parameters as RISC OS does: words, quotes keeping spaces. */
        int count = 0; const char *p = tail;
        for (;;) {
          while (*p == ' ') p++;
          if (!*p) break;
          count++;
          if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; }
          else while (*p && *p != ' ') p++;
        }
        int min = (int)(info & 0xFF), max = (int)((info >> 16) & 0xFF);
        if (count < min || count > max) {
          uint32_t syn = mem_rd32(w + 8);
          char s[256] = "";
          if (syn && !(info & 0x20000000)) mem_str(s, sizeof s, m->base + syn, 1);
          *e = mkerr(0xDC, "Syntax: %s", *s ? s : name);
          return 1;
        }
        uint32_t t = heap_alloc(SYSHEAP_BASE, (uint32_t)strlen(tail) + 2);
        mem_write(t, tail, (uint32_t)strlen(tail)); mem_wr8(t + (uint32_t)strlen(tail), 13);
        uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
        cpu.r[0] = t; cpu.r[1] = (uint32_t)count; cpu.r[12] = m->pw;
        /* A command of a module that has claimed CliV (an emulator's AemuExecute): what it runs is its own, all of it
         * offered to it (cli_offer). */
        int claimant = vector_claimed_in(5, m->base, m->base + mem_rd32(m->base - 4));
        cli_claimant_depth += claimant;
        uint32_t psr = call_arm(m->base + code, MODE_SVC);
        cli_claimant_depth -= claimant;
        *e = (psr & PSR_V) ? cpu.r[0] : 0;
        memcpy(cpu.r, regs, sizeof regs);
        heap_free(SYSHEAP_BASE, t);
        return 1;
      }
      o = w + 16;
    }
  }
  return 0;
}

/* Whether a module that is loaded has a *command of this name. */
int module_loaded_command(const char *name) {
  for (int i = 0; i < nmods; i++) {
    if (!mods[i]->base) continue;
    for (int k = 0; k < mods[i]->ncmds; k++) if (!strcasecmp(mods[i]->cmds[k], name)) return 1;
  }
  return 0;
}

/* Whether a module loaded from a file (*RMLoad, not RISC OS 5's own) has a *command of this name: a run action that
 * names one acts in the process that loaded the module. */
int module_file_command(const char *name) {
  for (int i = 0; i < nmods; i++) {
    if (!mods[i]->base || mods[i]->romaddr) continue;
    for (int k = 0; k < mods[i]->ncmds; k++) if (!strcasecmp(mods[i]->cmds[k], name)) return 1;
  }
  return 0;
}

/* *Help for a module or a command: its help text. */
int module_help(const char *topic) {
  for (int i = 0; i < nmods; i++) {
    Mod *m = mods[i];
    int match = !strcasecmp(m->title, topic);
    for (int k = 0; k < m->ncmds && !match; k++) if (!strcasecmp(m->cmds[k], topic)) match = 1;
    if (!match) continue;
    if (ensure_loaded(m)) return 0;
    if (!strcasecmp(m->title, topic)) {
      char h[256]; mem_str(h, sizeof h, m->base + hdr(m, 20), 1);
      printf_vdu("Module is: %s\n", h);
      printf_vdu("Commands provided:\n");
      for (int k = 0; k < m->ncmds; k++) printf_vdu("  %s\n", m->cmds[k]);
      return 1;
    }
    uint32_t ct = hdr(m, 24);
    for (uint32_t o = m->base + ct;;) {
      char cn[128]; int n = mem_str(cn, sizeof cn, o, 1);
      if (!n) break;
      uint32_t w = (o + (uint32_t)n + 1 + 3) & ~3u;
      if (!strcasecmp(cn, topic)) {
        uint32_t help = mem_rd32(w + 12), info = mem_rd32(w + 4);
        if (help && !(info & 0x20000000)) {
          char s[1024]; mem_str(s, sizeof s, m->base + help, 1);
          printf_vdu("==> Help on keyword %s\n%s\n", cn, s);
        }
        return 1;
      }
      o = w + 16;
    }
  }
  return 0;
}

/* ------------------------------------------------------------------------------------------------ services */

void service_call(uint32_t service) {
  for (int i = 0; i < nmods; i++) {
    Mod *m = mods[i];
    if (!m->base || m->loading) continue;
    uint32_t s = hdr(m, 12);
    if (!s) continue;
    uint32_t r12 = cpu.r[12];
    cpu.r[1] = service; cpu.r[12] = m->pw;
    call_arm(m->base + s, MODE_SVC);
    cpu.r[12] = r12;
    if (cpu.r[1] == 0) return;      /* claimed */
  }
}

/* ------------------------------------------------------------------------------------------------ OS_Module */

static Mod *mod_by_number(uint32_t n) {
  uint32_t k = 0;
  for (int i = 0; i < nmods; i++) { if (!mods[i]->base || mods[i]->loading) continue; if (k++ == n) return mods[i]; }
  return 0;
}

static err_t enter(Mod *m, const char *params) {
  uint32_t start = hdr(m, 0);
  if (!start) return 0;                  /* (as RISC OS does: *RMRun of a module with no start code only loads it) */
  snprintf(env_cmdline, sizeof env_cmdline, "%s%s%s", m->title, *params ? " " : "", params);
  /* A module that is not 32-bit (flags word bit 0) runs in the 26-bit modes. */
  uint32_t fo = hdr(m, 48), flags = fo ? mem_rd32(m->base + fo) : 0;
  extern int task_is26;
  task_is26 = !(flags & 1);
  env_defaults(); shim26_reset();
  cpu.r[12] = m->pw;
  /* R0 the parameters, as RISC OS's kernel enters a module's start code (a module that takes a command reads it). */
  uint32_t pb = KBUF_BASE + 0x6000;
  mem_write(pb, params, (uint32_t)strlen(params) + 1);
  cpu.r[0] = pb;
  enter_user(m->base + start, task_is26 ? MODE_USR26 : MODE_USR);
}

err_t swi_modules(uint32_t n) {
  (void)n;
  uint32_t r = cpu.r[0];
  switch (r) {
    case 6: { uint32_t b = heap_alloc(RMA_BASE, cpu.r[3]); if (!b) return mkerr(0x184, "Not enough memory in the RMA"); cpu.r[2] = b; return 0; }
    case 7: if (!heap_free(RMA_BASE, cpu.r[2])) return mkerr(0x1C1, "Bad block for RMA"); return 0;
    case 13: {
      uint32_t regs[4] = { cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3] };
      cpu.r[0] = 4; cpu.r[1] = RMA_BASE; err_t e = swi_heap();
      cpu.r[0] = regs[0]; cpu.r[1] = regs[1];
      return e;
    }
    case 5: { uint32_t s = cpu.r[1]; cpu.r[0] = 1; cpu.r[1] = RMA_BASE; err_t e = swi_heap(); cpu.r[0] = 5; cpu.r[1] = s; return e; }
    case 8: case 9: return 0;
    case 0: case 1: {
      char cmd[1024]; mem_str(cmd, sizeof cmd, cpu.r[1], 0);
      char name[1024]; const char *t = cmd; int o = 0; while (*t == ' ') t++;
      while (*t && *t != ' ' && o < 1023) name[o++] = *t++;
      name[o] = 0;
      while (*t == ' ') t++;
      char host[2048]; err_t e = fs_resolve(name, host, sizeof host, 0, 1); if (e) return e;
      uint32_t base; e = module_load_file(host, t, &base); if (e) return e;
      if (r == 0) { for (int i = 0; i < nmods; i++) if (mods[i]->base == base) return enter(mods[i], t); }
      return 0;
    }
    case 2: case 18: case 3: case 4: case 14: case 16: {
      char name[256]; mem_str(name, sizeof name, cpu.r[1], 0);
      char *sp = strchr(name, ' '); if (sp) *sp = 0;
      char *pct = strchr(name, '%'); if (pct) *pct = 0;
      Mod *m = by_title(name);
      if (!m) return mkerr(0x102, "Module '%s' not found", name);
      /* A module that is starting is not in the chain yet (the ROM applications' wrapper counts its instances so). */
      if (r == 18 && m->loading) return mkerr(0x102, "Module '%s' not found", name);
      /* Instantiations (module%name), as far as one at a time: a new one ends the one there was and starts afresh, and
       * deleting one of several leaves the module, so a program that makes a fresh instance and deletes the old (to
       * reset the module) has a module started anew. */
      if (r == 14 && m->base) {
        uint32_t fin = hdr(m, 8);
        if (fin) { uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs); cpu.r[10] = 0; cpu.r[12] = m->pw; call_arm(m->base + fin, MODE_SVC); memcpy(cpu.r, regs, sizeof regs); }
        mem_wr32(m->pw, 0);
        init_instance = (uint32_t)m->instances + 1;
        err_t e = init_module(m, ""); init_instance = 0; if (e) return e;
        m->instances++; return 0;
      }
      if (r == 4 && pct && m->instances) { m->instances--; return 0; }
      if (r == 4) {
        if (shared_recording && m->base && !m->romaddr && m->file[0] == '/' && !in_system(m->file)) shared_killed(m->title);
        kill_module(m); return 0;
      }
      err_t e = ensure_loaded(m); if (e) return e;
      if (r == 2) { char params[1024] = ""; if (cpu.r[2]) mem_str(params, sizeof params, cpu.r[2], 0); return enter(m, params); }
      if (r == 18) {
        uint32_t k = 0; for (int i = 0; i < nmods && mods[i] != m; i++) if (mods[i]->base && !mods[i]->loading) k++;
        cpu.r[1] = k; cpu.r[2] = 0; cpu.r[3] = m->base; cpu.r[4] = mem_rd32(m->pw); cpu.r[5] = 0;
      }
      return 0;
    }
    case 10: case 11: {
      uint32_t a = cpu.r[1], len = r == 11 ? cpu.r[2] : mem_rd32(a - 4) - 4;
      uint8_t *d = malloc(len); mem_read(d, a, len);
      Mod probe; memset(&probe, 0, sizeof probe); describe(&probe, d, len);
      Mod *m = by_title(probe.title);
      if (!m) { m = add_mod(probe.title); m->swibase = probe.swibase; snprintf(m->prefix, sizeof m->prefix, "%s", probe.prefix); m->swis = probe.swis; m->nswis = probe.nswis; m->cmds = probe.cmds; m->ncmds = probe.ncmds; }
      if (!m->base) m->is26 = !m->romaddr && !says_32bit(d, len);
      err_t e = insert(m, d, len, "");
      free(d);
      return e;
    }
    case 12: {
      Mod *m = mod_by_number(cpu.r[1]);
      if (!m) return mkerr(0x108, "No more modules");
      /* R5 points to the incarnation's postfix: the base incarnation's is empty. */
      uint32_t pf = KBUF_BASE + 0x1DFC; mem_wr32(pf, 0);
      cpu.r[3] = m->base; cpu.r[4] = mem_rd32(m->pw); cpu.r[5] = pf;
      cpu.r[1] = cpu.r[1] + 1; cpu.r[2] = 0;
      return 0;
    }
    case 19: case 20: {
      uint32_t k = cpu.r[1];
      if (k >= (uint32_t)nmods) return mkerr(0x108, "No more modules");
      Mod *m = mods[k];
      uint32_t s = KBUF_BASE + 0x1E00; mem_write(s, m->title, (uint32_t)strlen(m->title) + 1);
      cpu.r[3] = s; cpu.r[4] = m->base ? 1 : 0; cpu.r[5] = 0xFFFFFFFFu; cpu.r[6] = 0;
      cpu.r[1] = k + 1; cpu.r[2] = 0xFFFFFFFFu;
      return 0;
    }
    default: return mkerr(0x1E6, "OS_Module %u not supported", r);
  }
}

/* *Modules: what is loaded. */
void modules_list(void (*line)(const char *)) {
  int k = 1;
  line("No. Position Workspace Name");
  for (int i = 0; i < nmods; i++) {
    if (!mods[i]->base) continue;
    char s[128]; snprintf(s, sizeof s, "%3d %08X %08X  %s", k++, mods[i]->base, mem_rd32(mods[i]->pw), mods[i]->title);
    line(s);
  }
}
