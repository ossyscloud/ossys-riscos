/* Archives in OSSys's Filer. *Filer_OpenDir (which SparkFS's SparkFSFiler_OpenDir and ArcFS's filer give a directory
 * inside an archive, SparkFS#<archive>:$...) opens a viewer of OSSys's Filer on it. The archive is served first: the
 * task listens on an abstract socket of its own and runs OSSys's *servefs, which connects to it, mounts the archive's
 * tree at /tmp/served/<name> for as long as the connection lasts and shows it in a viewer (a confined program cannot
 * reach the Filer itself); every program, of whatever kind, then reads the archive's files there. What ServedFS asks is
 * answered from Wimp_Poll (serve_pump), by the image filing system's own entries, as FileSwitch asks them for a name
 * inside the archive: listings, catalogue information and files, and the changes (a file written whole, deleted,
 * renamed, a directory made, a time set), which the image filing system makes in the archive file itself. The mount
 * is writable when the archive file is; an image filing system that cannot write says so, and that is the answer.
 * The task that loaded the image filing system serves; when it ends, the mount goes.
 *
 * The messages (ServedFS's comment has them whole): each a 32-bit length and that many bytes; "S" path, "L" path, "R"
 * offset length path; "W" mtime path-length path data, "D" path, "M" path, "N" from-length from to, "T" mtime path;
 * answered with a status byte and what was asked. Paths are as OSSys names the files: "/" between names, each a RISC
 * OS name with dots for slashes and its type's ,xxx suffix unless its extension says as much.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "imagefs.h"
#include "wimp.h"
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <sys/stat.h>
#include <strings.h>
#include <time.h>
#ifdef __wasm__
#include <ossys.h>
#include <ossys/abi.h>
#endif

enum { ST_OK, ST_NOENT, ST_NOTDIR, ST_ISDIR, ST_IO, ST_ACCESS, ST_INVAL, ST_EXIST, ST_NOTEMPTY, ST_ROFS };

/* The archives this task serves: the image file, its image filing system, the connection and where it is mounted. */
/* (`when`: the archive's own time, in ms, for what inside has none.) */
typedef struct { int fd, fs; char host[2048], mount[1024]; uint8_t *buf; size_t len, cap; uint64_t when; } Served;
static Served served[8]; static int nserved;
/* The file read last, kept whole: ServedFS asks for a file a piece at a time. */
static struct { int fs; char host[2048], inner[512]; uint8_t *data; uint32_t len; } last;

/* A stream socket listening on an abstract name. */
static int listen_on(const char *abstract) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); if (fd < 0) return -1;   /* (not inherited by the tasks it starts) */
  struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX;
  size_t n = strlen(abstract); if (n > sizeof a.sun_path - 2) n = sizeof a.sun_path - 2;
  memcpy(a.sun_path + 1, abstract, n);
  if (bind(fd, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n)) || listen(fd, 1)) { close(fd); return -1; }
  return fd;
}

/* Runs one of OSSys's *commands: its return code, what it printed in `out`. -1 if it could not be run. */
static int ossys_command(const char *line, char *out, size_t size) {
  out[0] = 0;
#ifdef __wasm__
  static ossys_handle modules;
  int p[2];
  if ((!modules && ossys_lookup(OSSYS_KERNEL_MODULES, &modules) != 0) || pipe(p)) return -1;
  int32_t code = -1; ossys_kernel_error_t kerr;
  int r = ossys_kernel_modules_run_command(modules, line, (ossys_handle)ossys_fd_handle(p[1]), &code, &kerr);
  close(p[1]);
  size_t got = 0;
  for (ssize_t k; got < size - 1 && (k = read(p[0], out + got, size - 1 - got)) > 0;) got += (size_t)k;
  close(p[0]);
  out[got] = 0;
  if (r != 0) { snprintf(out, size, "%s", kerr == OSSYS_KERNEL_ERROR_NOT_FOUND ? "the ServedFS module is not loaded" : kerr == OSSYS_KERNEL_ERROR_DENIED ? "*servefs is not in the RISC OS personality's reach" : "it could not be run"); return -1; }
  return code;
#else
  (void)line; snprintf(out, size, "OSSys's *commands are not here");
  return -1;
#endif
}

/* An error from *servefs's words: its last line, without "servefs: ". */
static err_t servefs_error(const char *said) {
  char t[300]; snprintf(t, sizeof t, "%s", said);
  size_t n = strlen(t); while (n && (t[n - 1] == '\n' || t[n - 1] == ' ')) t[--n] = 0;
  const char *l = strrchr(t, '\n'); l = l ? l + 1 : t;
  if (!strncmp(l, "servefs: ", 9)) l += 9;
  return mkerr(0x1E6, "The archive cannot be shown in OSSys's Filer: %s", *l ? l : "ServedFS did not say why");
}

static int write_all(int fd, const void *p, size_t n) {
  const uint8_t *b = p;
  while (n) { ssize_t w = write(fd, b, n); if (w < 0 && errno == EINTR) continue; if (w <= 0) return -1; b += w; n -= (size_t)w; }
  return 0;
}
/* One message: its length, then it (a status byte, then the rest). */
static int send_msg(int fd, uint8_t first, const void *rest, size_t n) {
  uint32_t len = (uint32_t)(n + 1);
  return write_all(fd, &len, 4) || write_all(fd, &first, 1) || (n && write_all(fd, rest, n)) ? -1 : 0;
}

/* A served path ("a/b,ffb") as the path inside the image ("a.b"). */
static void inner_of(const char *path, char *out, int size) {
  int o = 0; out[0] = 0;
  for (const char *p = path; *p && o < size - 1;) {
    size_t n = strcspn(p, "/"); char comp[256], ro[256];
    if (n >= sizeof comp) n = sizeof comp - 1;
    memcpy(comp, p, n); comp[n] = 0;
    if (*comp) { fs_ro_leaf(comp, ro, sizeof ro); o += snprintf(out + o, (size_t)(size - o), "%s%s", o ? "." : "", ro); }
    p += n; while (*p == '/') p++;
  }
}

/* An object's time in ms since 1970, from its date stamp; the archive's own if it has none (or one before 1970, as
 * SparkFS gives a zip's files without the date's top byte). */
static uint64_t mtime_ms(const Served *s, const ImgCat *c) {
  if ((c->load >> 20) != 0xFFF) return s->when;
  uint64_t cs = ((uint64_t)(c->load & 0xFF) << 32) | c->exec;
  return cs >= 220898880000ull ? (cs - 220898880000ull) * 10 : s->when;
}
static uint32_t type_of(const ImgCat *c) { return c->kind != 2 && (c->load >> 20) == 0xFFF ? (c->load >> 8) & 0xFFF : 0xFFFFFFFFu; }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* A date stamp of a type at a time in ms since 1970 (0: now). */
static void stamp_ms(uint32_t type, uint64_t ms, uint32_t *load, uint32_t *exec) {
  if (!ms) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); ms = (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
  uint64_t cs = ms / 10 + 220898880000ull;
  *load = 0xFFF00000u | ((type & 0xFFF) << 8) | (uint32_t)((cs >> 32) & 0xFF);
  *exec = (uint32_t)cs;
}
/* The status for a RISC OS error from a change. */
static uint8_t status_of(err_t e) {
  const char *m = errmsg(e);
  if (strstr(m, "not empty")) return ST_NOTEMPTY;
  if (strstr(m, "read only") || strstr(m, "read-only") || strstr(m, "cannot be written") || strstr(m, "not support")) return ST_ROFS;
  if (strstr(m, "already there") || strstr(m, "already exists")) return ST_EXIST;
  if (strstr(m, "not found")) return ST_NOENT;
  return ST_IO;
}

/* The answer to one question. */
/* Whether a path's last name is the one the tree lists the object by (with its type's suffix where it has one), so
 * that "prog" is not found beside "prog,ffb" and the type is never lost. */
static int named_as(const char *path, const char *inner, const ImgCat *c) {
  const char *leaf = strrchr(path, '/'); leaf = leaf ? leaf + 1 : path;
  const char *ro = strrchr(inner, '.'); ro = ro ? ro + 1 : inner;
  char want[300]; fs_host_leaf(ro, type_of(c), want, sizeof want);
  return !strcmp(leaf, want);
}

static void answer(Served *s, const uint8_t *q, uint32_t n) {
  if (!n) return;
  char path[1024]; uint8_t op = q[0];
  const uint8_t *p = q + 1; uint32_t pn = n - 1; uint64_t off = 0; uint32_t want = 0;
  const uint8_t *data = 0; uint32_t dn = 0;
  if (op == 'R') { if (pn < 12) { send_msg(s->fd, ST_IO, 0, 0); return; } memcpy(&off, p, 8); memcpy(&want, p + 8, 4); p += 12; pn -= 12; }
  if (op == 'T') { if (pn < 8) { send_msg(s->fd, ST_INVAL, 0, 0); return; } memcpy(&off, p, 8); p += 8; pn -= 8; }
  /* (W and N: a path whose length comes first, then the data or the second path.) */
  if (op == 'W' || op == 'N') {
    uint32_t l;
    if (op == 'W') { if (pn < 12) { send_msg(s->fd, ST_INVAL, 0, 0); return; } memcpy(&off, p, 8); p += 8; pn -= 8; }
    if (pn < 4 || (memcpy(&l, p, 4), l > pn - 4)) { send_msg(s->fd, ST_INVAL, 0, 0); return; }
    data = p + 4 + l; dn = pn - 4 - l; pn = l; p += 4;
  }
  if (pn >= sizeof path) pn = sizeof path - 1;
  memcpy(path, p, pn); path[pn] = 0;
  char inner[512]; inner_of(path, inner, sizeof inner);
  if (op == 'W' || op == 'D' || op == 'M' || op == 'N' || op == 'T') {
    /* A change: the file read last may be another now. */
    free(last.data); last.data = 0;
    if (!*inner) { send_msg(s->fd, op == 'M' ? ST_EXIST : ST_INVAL, 0, 0); return; }
    const char *leaf = strrchr(path, '/'); leaf = leaf ? leaf + 1 : path;
    ImgCat c; int there = !imagefs_info(s->fs, s->host, inner, &c) && c.kind;
    err_t e = 0;
    if (op == 'W') {
      if (there && c.kind == 2) { send_msg(s->fd, ST_ISDIR, 0, 0); return; }
      uint32_t load, exec; stamp_ms(fs_type_of_leaf(leaf), off, &load, &exec);
      e = imagefs_save_data(s->fs, s->host, inner, load, exec, data, dn);
    } else if (op == 'D') {
      if (!there) { send_msg(s->fd, ST_NOENT, 0, 0); return; }
      e = imagefs_delete(s->fs, s->host, inner);
    } else if (op == 'M') {
      if (there) { send_msg(s->fd, ST_EXIST, 0, 0); return; }
      uint32_t load, exec; stamp_ms(0xFFD, 0, &load, &exec);
      e = imagefs_mkdir(s->fs, s->host, inner, load, exec);
    } else if (op == 'T') {
      if (!there) { send_msg(s->fd, ST_NOENT, 0, 0); return; }
      uint32_t load = c.load, exec = c.exec;
      if ((c.load >> 20) == 0xFFF) stamp_ms((c.load >> 8) & 0xFFF, off ? off : 1, &load, &exec);
      e = imagefs_set_cat(s->fs, s->host, inner, load, exec, c.attr);
    } else {
      char to[1024], tinner[512]; size_t tn = dn < sizeof to ? dn : sizeof to - 1;
      memcpy(to, data, tn); to[tn] = 0; inner_of(to, tinner, sizeof tinner);
      if (!there) { send_msg(s->fd, ST_NOENT, 0, 0); return; }
      if (!*tinner) { send_msg(s->fd, ST_INVAL, 0, 0); return; }
      const char *tleaf = strrchr(to, '/'); tleaf = tleaf ? tleaf + 1 : to;
      ImgCat d; int was = !imagefs_info(s->fs, s->host, tinner, &d) && d.kind;
      if (was && strcasecmp(inner, tinner)) {
        /* What is at the new name goes, as rename(2) has it: a file, or a directory that is empty. */
        if (d.kind == 2 && c.kind != 2) { send_msg(s->fd, ST_ISDIR, 0, 0); return; }
        if (d.kind != 2 && c.kind == 2) { send_msg(s->fd, ST_NOTDIR, 0, 0); return; }
        e = imagefs_delete(s->fs, s->host, tinner);
      }
      if (!e) e = imagefs_rename(s->fs, s->host, inner, tinner);
      /* The new name's type, where it says one other than the file's. */
      uint32_t t = fs_type_of_leaf(tleaf);
      if (!e && c.kind != 2 && (c.load >> 20) == 0xFFF && ((c.load >> 8) & 0xFFF) != t)
        e = imagefs_set_cat(s->fs, s->host, tinner, (c.load & 0xFFF000FFu) | (t << 8), c.exec, c.attr);
    }
    if (e && verbose) fprintf(stderr, "[riscos] %c %s: %s\n", op, path, errmsg(e));
    send_msg(s->fd, e ? status_of(e) : ST_OK, 0, 0);
    return;
  }
  if (op == 'S') {
    uint8_t r[17]; memset(r, 0, sizeof r);
    if (!*inner) { r[0] = 2; put64(r + 9, s->when); }
    else {
      ImgCat c; if (imagefs_info(s->fs, s->host, inner, &c) || !c.kind || !named_as(path, inner, &c)) { send_msg(s->fd, ST_NOENT, 0, 0); return; }
      r[0] = c.kind == 2 ? 2 : 1; put64(r + 1, c.kind == 2 ? 0 : c.len); put64(r + 9, mtime_ms(s, &c));
    }
    send_msg(s->fd, ST_OK, r, sizeof r);
  } else if (op == 'L') {
    ImgEntry *list; int count;
    if (*inner) { ImgCat c; if (imagefs_info(s->fs, s->host, inner, &c) || !c.kind) { send_msg(s->fd, ST_NOENT, 0, 0); return; } if (c.kind != 2) { send_msg(s->fd, ST_NOTDIR, 0, 0); return; } }
    if (imagefs_list(s->fs, s->host, inner, 0, &list, &count)) { send_msg(s->fd, ST_IO, 0, 0); return; }
    uint8_t *out = malloc((size_t)count * (19 + 256) + 1); size_t o = 0;
    for (int i = 0; i < count; i++) {
      char leaf[300]; fs_host_leaf(list[i].name, type_of(&list[i].c), leaf, sizeof leaf);
      uint16_t l = (uint16_t)strlen(leaf);
      out[o] = list[i].c.kind == 2 ? 2 : 1; put64(out + o + 1, list[i].c.kind == 2 ? 0 : list[i].c.len); put64(out + o + 9, mtime_ms(s, &list[i].c));
      memcpy(out + o + 17, &l, 2); memcpy(out + o + 19, leaf, l); o += 19 + l;
    }
    free(list);
    send_msg(s->fd, ST_OK, out, o);
    free(out);
  } else if (op == 'R') {
    if (!last.data || last.fs != s->fs || strcmp(last.host, s->host) || strcmp(last.inner, inner)) {
      free(last.data); last.data = 0;
      ImgCat c; if (!*inner || imagefs_info(s->fs, s->host, inner, &c) || !c.kind || !named_as(path, inner, &c)) { send_msg(s->fd, ST_NOENT, 0, 0); return; }
      if (c.kind == 2) { send_msg(s->fd, ST_ISDIR, 0, 0); return; }
      if (imagefs_read(s->fs, s->host, inner, &last.data, &last.len)) { last.data = 0; send_msg(s->fd, ST_IO, 0, 0); return; }
      last.fs = s->fs; snprintf(last.host, sizeof last.host, "%s", s->host); snprintf(last.inner, sizeof last.inner, "%s", inner);
    }
    uint32_t from = off < last.len ? (uint32_t)off : last.len, k = last.len - from < want ? last.len - from : want;
    send_msg(s->fd, ST_OK, last.data + from, k);
  } else send_msg(s->fd, ST_IO, 0, 0);
}

static void drop(int i) {
  close(served[i].fd); free(served[i].buf);
  served[i] = served[--nserved];
}

void serve_pump(void) {
  if (!nserved) return;
  struct pollfd pf[8];
  for (int i = 0; i < nserved; i++) { pf[i].fd = served[i].fd; pf[i].events = POLLIN; pf[i].revents = 0; }
  if (poll(pf, (nfds_t)nserved, 0) <= 0) return;
  for (int i = nserved - 1; i >= 0; i--) {
    if (!pf[i].revents) continue;
    Served *s = &served[i];
    uint8_t tmp[16384];
    ssize_t r = read(s->fd, tmp, sizeof tmp);
    if (r <= 0) { if (r < 0 && errno == EINTR) continue; drop(i); continue; }
    if (s->len + (size_t)r > s->cap) { s->cap = (s->len + (size_t)r) * 2; s->buf = realloc(s->buf, s->cap); }
    memcpy(s->buf + s->len, tmp, (size_t)r); s->len += (size_t)r;
    size_t at = 0;
    while (s->len - at >= 4) {
      uint32_t n; memcpy(&n, s->buf + at, 4);
      if (s->len - at < 4 + (size_t)n) break;
      answer(s, s->buf + at + 4, n);
      at += 4 + n;
    }
    memmove(s->buf, s->buf + at, s->len - at); s->len -= at;
  }
}

/* A name in quotes for *servefs: a double quote in it cannot be passed. */
static int quotable(const char *s) { return !strchr(s, '"') && !strpbrk(s, "\r\n"); }

/* Shows a directory of an archive in a viewer, serving the archive first if this task does not yet: `inside` is the
 * directory's path within the tree, as the mount names it. */
static err_t serve_and_open(int fs, const char *host, const char *inside) {
  char said[1200], line[2600];
  for (int i = 0; i < nserved; i++) {
    if (served[i].fs != fs || strcmp(served[i].host, host)) continue;
    snprintf(line, sizeof line, "servefs -open \"%s%s%s\"", served[i].mount, *inside ? "/" : "", inside);
    return ossys_command(line, said, sizeof said) ? servefs_error(said) : 0;
  }
  if (!wimp_inited) return mkerr(0x1E6, "Only a desktop task can show an archive in a directory viewer");
  if (nserved == (int)(sizeof served / sizeof *served)) return mkerr(0x1E6, "Too many archives open in viewers");
  /* Named as the archive is, without its type's suffix. */
  const char *leaf = strrchr(host, '/'); leaf = leaf ? leaf + 1 : host;
  char name[300]; snprintf(name, sizeof name, "%s", leaf);
  size_t nl = strlen(name); if (nl > 4 && name[nl - 4] == ',') name[nl - 4] = 0;
  if (!quotable(name) || !quotable(inside)) return mkerr(0x1E6, "The archive cannot be shown in OSSys's Filer: its name holds a double quote");
  static int made;
  char sock[64]; snprintf(sock, sizeof sock, "riscos-served-%d-%d", (int)getpid(), ++made);
  int l = listen_on(sock); if (l < 0) return mkerr(0x1E6, "The archive cannot be shown in OSSys's Filer: no socket (%s)", strerror(errno));
  snprintf(line, sizeof line, "servefs @%s \"%s\"%s -open \"%s\"", sock, name, access(host, W_OK) ? "" : " -rw", inside);
  int code = ossys_command(line, said, sizeof said);
  /* Mounted (its path said first), ServedFS's connection is waiting, whether or not the viewer opened. */
  int fd = code >= 0 && said[0] == '/' ? accept(l, 0, 0) : -1;
  close(l);
  if (fd < 0) return servefs_error(said);
  Served *s = &served[nserved++]; memset(s, 0, sizeof *s);
  s->fd = fd; s->fs = fs; snprintf(s->host, sizeof s->host, "%s", host);
  struct stat st; if (!stat(host, &st)) s->when = (uint64_t)st.st_mtim.tv_sec * 1000 + (uint64_t)st.st_mtim.tv_nsec / 1000000;
  snprintf(s->mount, sizeof s->mount, "%.*s", (int)strcspn(said, "\n"), said);
  if (verbose) fprintf(stderr, "[riscos] %s served at %s\n", host, s->mount);
  return code ? servefs_error(said) : 0;
}

err_t serve_open_dir(const char *name) {
  int fs; char host[2048], inner[512];
  err_t e = fs_place(name, &fs, host, sizeof host, inner, sizeof inner); if (e) return e;
  if (fs < 0) return mkerr(0x1E6, "OSSys's Filer is asked here only for directories inside archives: '%s' is in its own viewers", name);
  /* The place inside: each directory's name as the mount lists it. */
  char path[1600]; int o = 0; path[0] = 0;
  for (const char *p = inner; *p && o < (int)sizeof path - 1;) {
    size_t n = strcspn(p, "."); char ro[256], leaf[300];
    if (n >= sizeof ro) n = sizeof ro - 1;
    memcpy(ro, p, n); ro[n] = 0;
    fs_host_leaf(ro, 0xFFFFFFFFu, leaf, sizeof leaf);
    o += snprintf(path + o, sizeof path - (size_t)o, "%s%s", o ? "/" : "", leaf);
    p += n; if (*p) p++;
  }
  return serve_and_open(fs, host, path);
}
