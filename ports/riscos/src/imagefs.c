/* Filing systems in modules: image filing systems (OS_FSControl 35), whose image files (an archive of a type the
 * module names) FileSwitch opens as directories, and the plain kind (OS_FSControl 12), registered but reached only
 * by the module's own SWIs. FileSwitch here is ours (files.c), over OSSys's files: a name that runs through an image
 * file goes on inside it, and what is asked of the part inside is asked of the image filing system's entry points,
 * which read and write the image through a FileSwitch handle on the file, as on RISC OS.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "imagefs.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* The entries of an image filing system's information block, after its two words (information, file type). */
enum { IE_OPEN, IE_GETBYTES, IE_PUTBYTES, IE_ARGS, IE_CLOSE, IE_FILE, IE_FUNC, IE_COUNT };
typedef struct { uint32_t type, base, pw, info, entry[IE_COUNT]; } ImageFS;
static ImageFS ifs[32]; static int nifs;

/* Filing systems of the plain kind: their names and numbers (*FS, OS_FSControl 13 and 33 do not reach them). */
typedef struct { char name[32]; uint32_t number, base, pw; } PlainFS;
static PlainFS pfs[16]; static int npfs;

/* Images open in an image filing system: the file, its FileSwitch handle and the image filing system's. */
typedef struct { int used, fs; char host[2048]; uint32_t fh, ih; long long mtime, size; unsigned last; } Mount;
static Mount mounts[8]; static unsigned clock_tick;

int imagefs_any(void) { return nifs; }

int imagefs_for_type(uint32_t type) {
  for (int i = nifs - 1; i >= 0; i--) if (ifs[i].type == type) return i;
  /* A zip file is Zip (&A91) to RISC OS 5 and Archive (&DDC) to the archivers of before, SparkFS among them, whose
   * image filing system then takes it. */
  if (type == 0xA91) return imagefs_for_type(0xDDC);
  return -1;
}

int imagefs_of_plain(const char *name) {
  for (int i = 0; i < npfs; i++) {
    if (strcasecmp(pfs[i].name, name)) continue;
    for (int k = nifs - 1; k >= 0; k--) if (ifs[k].base == pfs[i].base) return k;
    return -1;
  }
  return -2;
}

/* Calls an entry with r[0..7] (in and out), R12 the filing system's word: the caller's registers are kept. */
static err_t call_entry(uint32_t addr, uint32_t pw, uint32_t r[8]) {
  uint32_t save[16]; memcpy(save, cpu.r, sizeof save);
  uint32_t flags = cpu.cpsr & 0xF0000000u;
  memcpy(cpu.r, r, 8 * sizeof *r);
  cpu.r[12] = pw;
  cpu.cpsr &= ~PSR_V;
  uint32_t psr = call_arm(addr, MODE_SVC);
  memcpy(r, cpu.r, 8 * sizeof *r);
  err_t e = (psr & PSR_V) ? cpu.r[0] : 0;
  memcpy(cpu.r, save, sizeof save);
  arm_set_flags(&cpu, flags);
  return e;
}

static err_t call_ifs(int fs, int entry, uint32_t r[8]) {
  ImageFS *f = &ifs[fs];
  if (!f->entry[entry]) return mkerr(0x1E6, "The image filing system has no entry for this");
  uint32_t in0 = r[0];
  if (verbose > 1) fprintf(stderr, "[riscos] image filing system entry %d (%u) r1=%08X r2=%08X r3=%08X r4=%08X r6=%08X\n", entry, in0, r[1], r[2], r[3], r[4], r[6]);
  err_t e = call_entry(f->base + f->entry[entry], f->pw, r);
  if (e && verbose) fprintf(stderr, "[riscos] image filing system entry %d (%u): %s\n", entry, in0, errmsg(e));
  return e;
}

/* A guest string for an entry: in the kernel's buffers (a ring of four, so a call may name two). */
static uint32_t gstr(const char *s) {
  static int k;
  uint32_t a = KBUF_BASE + 0x4000 + 0x400u * (uint32_t)(k++ & 3);
  size_t n = strlen(s); if (n > 0x3FF) n = 0x3FF;
  mem_write(a, s, (uint32_t)n); mem_wr8(a + (uint32_t)n, 0);
  return a;
}

static err_t unmount(Mount *m) {
  if (!m->used) return 0;
  uint32_t r[8] = { 22, m->ih };
  call_ifs(m->fs, IE_FUNC, r);
  m->used = 0;
  return fs_close_handle(m->fh);
}

/* The image filing system's handle for an image file, opening it the first time (and again if the file changed). */
static err_t mount(int fs, const char *host, uint32_t *ih) {
  if (fs < 0 || fs >= nifs) return mkerr(0x1E6, "The image filing system has gone");
  struct stat st; if (stat(host, &st)) return mkerr(0xD6, "File '%s' not found", host);
  Mount *free_slot = 0, *oldest = &mounts[0];
  for (int i = 0; i < (int)(sizeof mounts / sizeof *mounts); i++) {
    Mount *m = &mounts[i];
    if (!m->used) { if (!free_slot) free_slot = m; continue; }
    if (m->last < oldest->last) oldest = m;
    if (m->fs != fs || strcmp(m->host, host)) continue;
    if (m->mtime == (long long)st.st_mtime && m->size == (long long)st.st_size) { m->last = ++clock_tick; *ih = m->ih; return 0; }
    unmount(m);
    if (!free_slot) free_slot = m;
  }
  Mount *m = free_slot ? free_slot : oldest;
  unmount(m);
  uint32_t fh; err_t e = fs_open_host(host, &fh); if (e) return e;
  uint32_t r[8] = { 21, fh, 0 };
  e = call_ifs(fs, IE_FUNC, r);
  if (e) { fs_close_handle(fh); return e; }
  m->used = 1; m->fs = fs; snprintf(m->host, sizeof m->host, "%s", host); m->fh = fh; m->ih = r[1];
  m->mtime = (long long)st.st_mtime; m->size = (long long)st.st_size; m->last = ++clock_tick;
  *ih = m->ih;
  return 0;
}

err_t imagefs_info(int fs, const char *host, const char *inner, ImgCat *c) {
  memset(c, 0, sizeof *c);
  uint32_t ih; err_t e = mount(fs, host, &ih); if (e) return e;
  uint32_t r[8] = { 5, gstr(inner), 0, 0, 0, 0, ih };
  e = call_ifs(fs, IE_FILE, r); if (e) return e;
  c->kind = r[0]; c->load = r[2]; c->exec = r[3]; c->len = r[4]; c->attr = r[5];
  return 0;
}

err_t imagefs_list(int fs, const char *host, const char *inner, const char *pat, ImgEntry **out, int *count) {
  *out = 0; *count = 0;
  uint32_t ih; err_t e = mount(fs, host, &ih); if (e) return e;
  char dir[1024]; snprintf(dir, sizeof dir, "%s", inner);
  const uint32_t size = 4096;
  uint32_t buf = heap_alloc(RMA_BASE, size); if (!buf) return mkerr(0x184, "Not enough memory in the RMA");
  ImgEntry *list = 0; int n = 0;
  for (uint32_t off = 0; off != 0xFFFFFFFFu;) {
    uint32_t r[8] = { 15, gstr(dir), buf, 64, off, size, ih };
    e = call_ifs(fs, IE_FUNC, r); if (e) break;
    uint32_t at = buf;
    for (uint32_t k = 0; k < r[3]; k++) {
      ImgEntry x; memset(&x, 0, sizeof x);
      x.c.load = mem_rd32(at); x.c.exec = mem_rd32(at + 4); x.c.len = mem_rd32(at + 8); x.c.attr = mem_rd32(at + 12); x.c.kind = mem_rd32(at + 16);
      int l = mem_str(x.name, sizeof x.name, at + 20, 1);
      at = (at + 20 + (uint32_t)l + 1 + 3) & ~3u;
      if (pat && !fs_wild(pat, x.name)) continue;
      list = realloc(list, sizeof *list * (size_t)(n + 1)); list[n++] = x;
    }
    if (r[4] == off && !r[3]) break;                /* (no progress) */
    off = r[4];
  }
  heap_free(RMA_BASE, buf);
  if (e) { free(list); return e; }
  *out = list; *count = n;
  return 0;
}

err_t imagefs_read(int fs, const char *host, const char *inner, uint8_t **data, uint32_t *len) {
  uint32_t ih; err_t e = mount(fs, host, &ih); if (e) return e;
  uint32_t r[8] = { 0, gstr(inner), 0, 0, 0, 0, ih };
  e = call_ifs(fs, IE_OPEN, r); if (e) return e;
  uint32_t h = r[1], length = r[3], bs = r[2] >= 64 && r[2] <= 1024 && !(r[2] & (r[2] - 1)) ? r[2] : 1024;
  if (!h) return mkerr(0xD6, "File '%s' not found", inner);
  /* Read in whole buffers, as FileSwitch reads, into the RMA a piece at a time. */
  uint32_t chunk = 64 * bs, buf = heap_alloc(RMA_BASE, chunk);
  uint8_t *d = malloc(length ? length : 1);
  if (!buf || !d) e = mkerr(0x184, "Not enough memory to read '%s'", inner);
  for (uint32_t at = 0; !e && at < length; at += chunk) {
    uint32_t want = length - at < chunk ? (length - at + bs - 1) & ~(bs - 1) : chunk;
    uint32_t g[8] = { 0, h, buf, want, at };
    e = call_ifs(fs, IE_GETBYTES, g);
    if (!e) mem_read(d + at, buf, length - at < chunk ? length - at : chunk);
  }
  uint32_t c[8] = { 0, h, 0, 0 };
  err_t ce = call_ifs(fs, IE_CLOSE, c);
  if (buf) heap_free(RMA_BASE, buf);
  if (!e) e = ce;
  if (e) { free(d); return e; }
  *data = d; *len = length;
  return 0;
}

/* ---- Writing. The image file's handle is made writable the first time (until then it is open for reading, so that
 * an archive only looked at is never opened for writing), the image filing system's entry is called, and the image is
 * then closed (Func 22) so that whatever it keeps is written into the file before the call returns; the next question
 * opens it again (Func 21), from the file as it now is. */

static err_t writable(int fs, const char *host, uint32_t *ih) {
  err_t e = mount(fs, host, ih); if (e) return e;
  for (int i = 0; i < (int)(sizeof mounts / sizeof *mounts); i++)
    if (mounts[i].used && mounts[i].ih == *ih && mounts[i].fs == fs && !strcmp(mounts[i].host, host)) return fs_handle_writable(mounts[i].fh);
  return 0;
}
static err_t written(int fs, const char *host, err_t e) {
  for (int i = 0; i < (int)(sizeof mounts / sizeof *mounts); i++)
    if (mounts[i].used && mounts[i].fs == fs && !strcmp(mounts[i].host, host)) { err_t c = unmount(&mounts[i]); if (!e) e = c; }
  return e;
}

err_t imagefs_save(int fs, const char *host, const char *inner, uint32_t load, uint32_t exec, uint32_t start, uint32_t end, int create_only) {
  uint32_t ih; err_t e = writable(fs, host, &ih); if (e) return e;
  uint32_t r[8] = { create_only ? 7u : 0u, gstr(inner), load, exec, start, end, ih };
  return written(fs, host, call_ifs(fs, IE_FILE, r));
}

err_t imagefs_save_data(int fs, const char *host, const char *inner, uint32_t load, uint32_t exec, const uint8_t *data, uint32_t len) {
  uint32_t buf = heap_alloc(RMA_BASE, len ? len : 4); if (!buf) return mkerr(0x184, "Not enough memory in the RMA to write '%s'", inner);
  mem_write(buf, data, len);
  err_t e = imagefs_save(fs, host, inner, load, exec, buf, buf + len, 0);
  heap_free(RMA_BASE, buf);
  return e;
}

err_t imagefs_delete(int fs, const char *host, const char *inner) {
  uint32_t ih; err_t e = writable(fs, host, &ih); if (e) return e;
  uint32_t r[8] = { 6, gstr(inner), 0, 0, 0, 0, ih };
  return written(fs, host, call_ifs(fs, IE_FILE, r));
}

err_t imagefs_mkdir(int fs, const char *host, const char *inner, uint32_t load, uint32_t exec) {
  uint32_t ih; err_t e = writable(fs, host, &ih); if (e) return e;
  uint32_t r[8] = { 8, gstr(inner), load, exec, 0, 0, ih };
  return written(fs, host, call_ifs(fs, IE_FILE, r));
}

err_t imagefs_set_cat(int fs, const char *host, const char *inner, uint32_t load, uint32_t exec, uint32_t attr) {
  uint32_t ih; err_t e = writable(fs, host, &ih); if (e) return e;
  uint32_t r[8] = { 1, gstr(inner), load, exec, 0, attr, ih };
  return written(fs, host, call_ifs(fs, IE_FILE, r));
}

err_t imagefs_rename(int fs, const char *host, const char *from, const char *to) {
  uint32_t ih; err_t e = writable(fs, host, &ih); if (e) return e;
  uint32_t r[8] = { 8, gstr(from), gstr(to), 0, 0, 0, ih };
  e = written(fs, host, call_ifs(fs, IE_FUNC, r));
  if (!e && !r[1]) return 0;
  /* Not done (SparkFS's Zip does not rename): a file is saved under its new name, with its own catalogue
   * information, and then deleted under the old. */
  ImgCat c; uint8_t *d; uint32_t len;
  if (imagefs_info(fs, host, from, &c) || c.kind != 1) return e ? e : mkerr(0xB0, "Bad rename");
  ImgCat there; if (!imagefs_info(fs, host, to, &there) && there.kind) return mkerr(0xC4, "'%s' is already there", to);
  if ((e = imagefs_read(fs, host, from, &d, &len))) return e;
  e = imagefs_save_data(fs, host, to, c.load, c.exec, d, len);
  free(d);
  if (!e && c.attr) imagefs_set_cat(fs, host, to, c.load, c.exec, c.attr);
  return e ? e : imagefs_delete(fs, host, from);
}

/* OS_FSControl 12 (AddFS), 16 (RemoveFS), 35 (RegisterImageFS), 36 (DeregisterImageFS). */
err_t imagefs_fscontrol(uint32_t reason) {
  switch (reason) {
    case 12: {
      uint32_t blk = cpu.r[1] + cpu.r[2];
      if (npfs == (int)(sizeof pfs / sizeof *pfs)) return mkerr(0x1E6, "Too many filing systems");
      PlainFS *p = &pfs[npfs];
      mem_str(p->name, sizeof p->name, cpu.r[1] + mem_rd32(blk), 0);
      p->number = mem_rd32(blk + 0x20) & 0xFF; p->base = cpu.r[1]; p->pw = cpu.r[3];
      for (int i = 0; i < npfs; i++) if (!strcasecmp(pfs[i].name, p->name)) return mkerr(0x1E6, "Filing system %s is already present", p->name);
      npfs++;
      if (verbose) fprintf(stderr, "[riscos] filing system %s (%u) from a module\n", p->name, p->number);
      return 0;
    }
    case 16: {
      char name[32]; mem_str(name, sizeof name, cpu.r[1], 0);
      for (int i = 0; i < npfs; i++) if (!strcasecmp(pfs[i].name, name)) { pfs[i] = pfs[--npfs]; break; }
      return 0;
    }
    case 35: {
      if (nifs == (int)(sizeof ifs / sizeof *ifs)) return mkerr(0x1E6, "Too many image filing systems");
      uint32_t blk = cpu.r[1] + cpu.r[2];
      ImageFS *f = &ifs[nifs];
      f->info = mem_rd32(blk); f->type = mem_rd32(blk + 4) & 0xFFF; f->base = cpu.r[1]; f->pw = cpu.r[3];
      for (int i = 0; i < IE_COUNT; i++) f->entry[i] = mem_rd32(blk + 8 + 4u * (uint32_t)i);
      nifs++;
      if (verbose) fprintf(stderr, "[riscos] image filing system for type &%03X from a module\n", f->type);
      return 0;
    }
    case 36: {
      uint32_t type = cpu.r[1] & 0xFFF;
      for (int i = 0; i < nifs; i++) {
        if (ifs[i].type != type) continue;
        for (int k = 0; k < (int)(sizeof mounts / sizeof *mounts); k++) if (mounts[k].used && mounts[k].fs == i) { mounts[k].used = 0; fs_close_handle(mounts[k].fh); }
        for (int k = 0; k < (int)(sizeof mounts / sizeof *mounts); k++) if (mounts[k].used && mounts[k].fs > i) mounts[k].fs--;
        memmove(ifs + i, ifs + i + 1, sizeof *ifs * (size_t)(nifs - i - 1)); nifs--;
        break;
      }
      return 0;
    }
  }
  return mkerr(0x1E6, "OS_FSControl %u not supported", reason);
}

/* A filing system's name by number, for OS_FSControl 33: the modules' own. */
const char *imagefs_plain_name(uint32_t number) {
  for (int i = 0; i < npfs; i++) if (pfs[i].number == number) return pfs[i].name;
  return 0;
}
