/* The RISC OS add-on: RISC OS 5's modules and fonts (with the 26-bit test programs and the licences), for a build
 * that names a site serving it, fetched by the program at its first start. (OSSys's own image carries the same files
 * in /usr/systems/riscos, for the group riscos, and its build names no address.)
 * The address and the archive's SHA-256 are compiled in by build.sh (RISCOS_ADDON_URL, RISCOS_ADDON_SHA256, from
 * OSSYS_RISCOS_ADDON_URL and addon.lock beside it); RISCOS_ADDON_URL in the environment names another address
 * (the hash stays the compiled one). The system's own HTTP fetches it (curl, else wget, as a child); the hash is
 * checked here; the ustar is unpacked by a small reader of ours into a sibling of the destination, renamed into place.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "addon.h"
#include <dirent.h>
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef RISCOS_ADDON_URL
#define RISCOS_ADDON_URL ""
#endif
#ifndef RISCOS_ADDON_SHA256
#define RISCOS_ADDON_SHA256 ""
#endif

extern char **environ;

/* ------------------------------------------------------------------------------------------------ SHA-256 (FIPS 180-4) */

typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } Sha;

static const uint32_t K[64] = {
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
  0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
  0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
  0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
  0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
  0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };

static uint32_t ror(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }

static void sha_block(Sha *s, const uint8_t *p) {
  uint32_t w[64], a[8];
  for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  memcpy(a, s->h, sizeof a);
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = a[7] + (ror(a[4], 6) ^ ror(a[4], 11) ^ ror(a[4], 25)) + ((a[4] & a[5]) ^ (~a[4] & a[6])) + K[i] + w[i];
    uint32_t t2 = (ror(a[0], 2) ^ ror(a[0], 13) ^ ror(a[0], 22)) + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
    memmove(a + 1, a, 7 * sizeof a[0]); a[4] += t1; a[0] = t1 + t2;
  }
  for (int i = 0; i < 8; i++) s->h[i] += a[i];
}

static void sha_init(Sha *s) {
  static const uint32_t h0[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
  memcpy(s->h, h0, sizeof h0); s->len = 0; s->n = 0;
}
static void sha_add(Sha *s, const uint8_t *p, size_t n) {
  s->len += n;
  while (n) {
    size_t k = 64 - s->n; if (k > n) k = n;
    memcpy(s->buf + s->n, p, k); s->n += k; p += k; n -= k;
    if (s->n == 64) { sha_block(s, s->buf); s->n = 0; }
  }
}
static void sha_end(Sha *s, uint8_t out[32]) {
  uint64_t bits = s->len * 8;
  uint8_t pad = 0x80; sha_add(s, &pad, 1);
  pad = 0; while (s->n != 56) sha_add(s, &pad, 1);
  uint8_t l[8]; for (int i = 0; i < 8; i++) l[i] = (uint8_t)(bits >> (56 - 8 * i));
  sha_add(s, l, 8);
  for (int i = 0; i < 8; i++) { out[4 * i] = (uint8_t)(s->h[i] >> 24); out[4 * i + 1] = (uint8_t)(s->h[i] >> 16); out[4 * i + 2] = (uint8_t)(s->h[i] >> 8); out[4 * i + 3] = (uint8_t)s->h[i]; }
}

void sha256_buf(const void *data, size_t len, uint8_t out[32]) { Sha s; sha_init(&s); sha_add(&s, data, len); sha_end(&s, out); }

/* ------------------------------------------------------------------------------------------------ files */

const char *addon_dir(void) {
  const char *d = getenv("RISCOS_ADDON_DIR");
  return d && *d ? d : "/home/!Boot/Resources/emulators/RISCOS";
}

static int mkdirs(const char *path) {
  char p[2048]; snprintf(p, sizeof p, "%s", path);
  for (char *s = p + 1; *s; s++) if (*s == '/') { *s = 0; if (mkdir(p, 0777) && errno != EEXIST) return -1; *s = '/'; }
  return mkdir(p, 0777) && errno != EEXIST ? -1 : 0;
}

static void remove_tree(const char *path) {
  struct stat st;
  if (lstat(path, &st)) return;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = opendir(path);
    struct dirent *e;
    while (d && (e = readdir(d))) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      char c[2048]; snprintf(c, sizeof c, "%s/%s", path, e->d_name);
      remove_tree(c);
    }
    if (d) closedir(d);
    rmdir(path);
  } else unlink(path);
}

static int has_modules(const char *dir) {
  char p[2048]; snprintf(p, sizeof p, "%s/System/Modules/Index", dir);
  return access(p, R_OK) == 0;
}

/* Runs a program to its end; its exit status, or -1 when it could not be started. */
static int run(char *const argv[]) {
  pid_t pid;
  if (posix_spawnp(&pid, argv[0], 0, 0, argv, environ)) return -1;
  int st;
  while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

static int fetch_to(const char *url, const char *file) {
  char *curl[] = { "curl", "-fsSL", "--compressed", "-o", (char *)file, (char *)url, 0 };
  int r = run(curl);
  if (r == 0) return 0;
  if (r > 0) { fprintf(stderr, "riscos: curl could not fetch %s (exit %d)\n", url, r); return -1; }
  char *wget[] = { "wget", "-q", "-O", (char *)file, (char *)url, 0 };
  r = run(wget);
  if (r == 0) return 0;
  fprintf(stderr, r < 0 ? "riscos: neither curl nor wget is here to fetch %s\n" : "riscos: wget could not fetch %s\n", url);
  return -1;
}

static int read_file(const char *path, uint8_t **data, size_t *len) {
  FILE *f = fopen(path, "rb"); if (!f) return -1;
  size_t cap = 1 << 20, n = 0; uint8_t *b = malloc(cap);
  for (;;) {
    if (n == cap) { cap *= 2; uint8_t *nb = realloc(b, cap); if (!nb) { free(b); fclose(f); return -1; } b = nb; }
    size_t k = fread(b + n, 1, cap - n, f); if (!k) break; n += k;
  }
  fclose(f);
  *data = b; *len = n;
  return 0;
}

static uint64_t octal(const uint8_t *p, int n) {
  uint64_t v = 0;
  for (int i = 0; i < n && p[i]; i++) { if (p[i] == ' ') continue; if (p[i] < '0' || p[i] > '7') break; v = v * 8 + (uint64_t)(p[i] - '0'); }
  return v;
}

/* A name inside the archive may not leave it: no absolute names, no ".." component. */
static int safe_name(const char *n) {
  if (!*n || *n == '/') return 0;
  for (const char *p = n; *p;) {
    const char *e = strchr(p, '/'); size_t l = e ? (size_t)(e - p) : strlen(p);
    if (l == 2 && p[0] == '.' && p[1] == '.') return 0;
    if (!e) break;
    p = e + 1;
  }
  return 1;
}

/* Unpacks a ustar into dir: plain files and directories only. */
static int untar(const uint8_t *t, size_t len, const char *dir) {
  for (size_t o = 0; o + 512 <= len;) {
    const uint8_t *h = t + o;
    int zero = 1; for (int i = 0; i < 512 && zero; i++) zero = !h[i];
    if (zero) return 0;
    uint64_t sum = 0; for (int i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? ' ' : h[i];
    if (sum != octal(h + 148, 8)) { fprintf(stderr, "riscos: the add-on's archive is damaged\n"); return -1; }
    char name[260] = "";
    if (h[345]) snprintf(name, sizeof name, "%.155s/%.100s", (const char *)h + 345, (const char *)h + 0);
    else snprintf(name, sizeof name, "%.100s", (const char *)h);
    uint64_t size = octal(h + 124, 12);
    char type = (char)h[156];
    o += 512;
    if (size > len - o) { fprintf(stderr, "riscos: the add-on's archive is cut short\n"); return -1; }
    size_t nl = strlen(name); while (nl && name[nl - 1] == '/') name[--nl] = 0;
    if (!safe_name(name)) { fprintf(stderr, "riscos: the add-on's archive names %s, outside it: refused\n", name); return -1; }
    char path[2048]; snprintf(path, sizeof path, "%s/%s", dir, name);
    if (type == '5') { if (mkdirs(path)) return -1; }
    else if (type == '0' || type == 0) {
      char *slash = strrchr(path, '/'); *slash = 0; if (mkdirs(path)) return -1; *slash = '/';
      FILE *f = fopen(path, "wb");
      if (!f || fwrite(t + o, 1, (size_t)size, f) != size) { if (f) fclose(f); fprintf(stderr, "riscos: cannot write %s\n", path); return -1; }
      if (fclose(f)) return -1;
    } else { fprintf(stderr, "riscos: the add-on's archive holds %s, not a file or a directory: refused\n", name); return -1; }
    o += (size_t)((size + 511) & ~(uint64_t)511);
  }
  return 0;
}

/* ------------------------------------------------------------------------------------------------ the first start */

const char *addon_fetch(void) {
  static char mods[2100];
  const char *dest = addon_dir();
  snprintf(mods, sizeof mods, "%s/System/Modules", dest);
  if (has_modules(dest)) return mods;
  const char *url = getenv("RISCOS_ADDON_URL");
  if (!url || !*url) url = RISCOS_ADDON_URL;
  const char *want = RISCOS_ADDON_SHA256;
  if (!*url) {
    /* (Where OSSys keeps them in the image, the group riscos's members have them; nothing is fetched.) */
    fprintf(stderr, "riscos: RISC OS's system files (RISC OS 5's modules and fonts) are not available to this user: they are\n"
                    "riscos: in %s for the members of the group riscos. Only riscos's own *commands work.\n", RISCOS_SYSTEM_DIR);
    return 0;
  }
  fprintf(stderr, "riscos: RISC OS 5's modules and fonts are not installed. They are an add-on (about 4 MB, RISC OS Open's,\n"
                  "riscos: under the Apache License 2.0 with BSD notices), fetched once into %s.\n", dest);
  if (strlen(want) != 64) { fprintf(stderr, "riscos: this riscos was built without the add-on's hash (addon.lock): not fetched\n"); return 0; }
  fprintf(stderr, "riscos: fetching %s\n", url);
  char parent[2048]; snprintf(parent, sizeof parent, "%s", dest);
  char *slash = strrchr(parent, '/'); if (slash && slash != parent) *slash = 0;
  if (mkdirs(parent)) { fprintf(stderr, "riscos: cannot make %s: %s\n", parent, strerror(errno)); return 0; }
  char tmp[2200], unpack[2200], old[2200];
  int pid = (int)getpid();
  snprintf(tmp, sizeof tmp, "%s.part-%d", dest, pid);
  snprintf(unpack, sizeof unpack, "%s.new-%d", dest, pid);
  snprintf(old, sizeof old, "%s.old-%d", dest, pid);
  const char *result = 0;
  uint8_t *data = 0; size_t len = 0;
  if (fetch_to(url, tmp) || read_file(tmp, &data, &len)) goto done;
  uint8_t h[32]; char hex[65];
  sha256_buf(data, len, h);
  for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
  if (strcmp(hex, want)) { fprintf(stderr, "riscos: what %s gave is not the add-on this riscos expects (SHA-256 %s, not %s): refused\n", url, hex, want); goto done; }
  remove_tree(unpack);
  if (mkdirs(unpack) || untar(data, len, unpack)) { remove_tree(unpack); goto done; }
  if (!has_modules(unpack)) { fprintf(stderr, "riscos: the add-on holds no System/Modules/Index\n"); remove_tree(unpack); goto done; }
  /* Into place: what is there (an earlier attempt's leavings) is set aside first. Another riscos may have won. */
  if (rename(unpack, dest)) {
    if (has_modules(dest)) remove_tree(unpack);
    else if (!rename(dest, old) && !rename(unpack, dest)) remove_tree(old);
    else { fprintf(stderr, "riscos: cannot put the add-on into %s: %s\n", dest, strerror(errno)); remove_tree(unpack); goto done; }
  }
  fprintf(stderr, "riscos: the RISC OS add-on is installed\n");
  result = mods;
done:
  free(data);
  unlink(tmp);
  return result;
}
