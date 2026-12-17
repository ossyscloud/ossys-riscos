/* What the Filer reads of a RISC OS application, without starting the machine:
 *   riscos --sprites <file> <directory>   a sprite file's sprites as PNG files there, named as the sprites (lower case)
 *   riscos --boot <application> <file>    what the application's !Boot,feb gives the desktop, written to <file> as the
 *                                         Filer's own plain lines: `filer sprites` for its converted !Sprites (each
 *                                         named riscos_<name>, PREFIX below), `filer
 *                                         type` for each file type it runs (Alias$@RunType_xxx), by `riscos -open`
 *   riscos --boot <application> <file> --into <directory>
 *                                         the same, the sprites converted into <directory>/1, /2 ... (the image's build)
 *   riscos --boot <application> <file> --types <variables>
 *                                         the same, the file types those a run of its !Boot set (types_from, below)
 * Nothing of the !Boot is run: Set, SetMacro and IconSprites are read (an "If "<X>"="" Then" before one too), the rest
 * is left for the task, which runs the whole file when the application starts. A sprite file is converted once: its
 * PNGs are kept in /tmp/riscos-icons, under a name made of its path, size and time.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "screen.h"
#include "wimp.h"
#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define ICONS "/tmp/riscos-icons"
/* With --into <dir>, an application's sprites are converted into <dir>/1, <dir>/2, ... in place of the cache (the build of
 * the image's own applications), and the `filer sprites` lines name those. */
static const char *into; static int into_n;
/* What a RISC OS application's sprites are called in the desktop's pool: RISC OS's names behind a prefix of their
 * own, so that its !help or file_xxx never replaces OSSys's own or an icon set's, while RISC OS applications still share
 * them among themselves as RISC OS means (file_xxx, !name, sm!name). The back end's icon-bar sprites have it too. */
#define PREFIX "riscos_"

/* ------------------------------------------------------------------------------------------------ PNG */

static void png_u32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
  static uint32_t t[256]; static int made;
  if (!made) { for (uint32_t k = 0; k < 256; k++) { uint32_t v = k; for (int j = 0; j < 8; j++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1; t[k] = v; } made = 1; }
  c = ~c; while (n--) c = t[(c ^ *p++) & 255] ^ (c >> 8);
  return ~c;
}
static void chunk(FILE *f, const char *type, const uint8_t *d, uint32_t n) {
  uint8_t b[8]; png_u32(b, n); memcpy(b + 4, type, 4); fwrite(b, 1, 8, f);
  if (n) fwrite(d, 1, n, f);
  uint32_t c = crc(crc(0, (const uint8_t *)type, 4), d, n); png_u32(b, c); fwrite(b, 1, 4, f);
}
/* Its image data stored, not compressed: an icon is small. */
int png_write(const char *path, const uint8_t *rgba, int w, int h) {
  FILE *f = fopen(path, "wb"); if (!f) return -1;
  fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
  uint8_t hdr[13]; png_u32(hdr, (uint32_t)w); png_u32(hdr + 4, (uint32_t)h); hdr[8] = 8; hdr[9] = 6; hdr[10] = hdr[11] = hdr[12] = 0;
  chunk(f, "IHDR", hdr, 13);
  size_t raw = (size_t)h * (size_t)(w * 4 + 1), blocks = (raw + 65534) / 65535;
  uint8_t *z = malloc(raw + blocks * 5 + 6), *q = z; uint8_t *r = malloc(raw);
  for (int y = 0; y < h; y++) { r[(size_t)y * (size_t)(w * 4 + 1)] = 0; memcpy(r + (size_t)y * (size_t)(w * 4 + 1) + 1, rgba + (size_t)y * (size_t)w * 4, (size_t)w * 4); }
  *q++ = 0x78; *q++ = 0x01;
  uint32_t a = 1, b2 = 0;
  for (size_t k = 0; k < raw; k++) { a = (a + r[k]) % 65521; b2 = (b2 + a) % 65521; }
  for (size_t off = 0; off < raw || off == 0; off += 65535) {
    size_t n = raw - off > 65535 ? 65535 : raw - off;
    *q++ = off + n >= raw ? 1 : 0; *q++ = (uint8_t)n; *q++ = (uint8_t)(n >> 8); *q++ = (uint8_t)~n; *q++ = (uint8_t)(~n >> 8);
    memcpy(q, r + off, n); q += n;
    if (off + n >= raw) break;
  }
  png_u32(q, (b2 << 16) | a); q += 4;
  chunk(f, "IDAT", z, (uint32_t)(q - z));
  chunk(f, "IEND", 0, 0);
  free(z); free(r);
  return fclose(f) ? -1 : 0;
}

/* ------------------------------------------------------------------------------------------------ sprite files */

static uint32_t rd(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* One sprite (its header at s, `room` bytes left in the file) as RGBA, its pixels made square as the Wimp shows them.
 * Colours without a palette are the Wimp's, as it plots an icon: its 16 colours at 4 bits a pixel (1, 2 and 4 of them
 * below that), the standard 256 at 8. NULL if it cannot be read. */
static uint8_t *sprite_rgba(const uint8_t *s, size_t room, int *ow, int *oh) {
  if (room < 44) return 0;
  uint32_t ww = rd(s + 16) + 1, hh = rd(s + 20) + 1, fb = rd(s + 24) & 31, lb = rd(s + 28) & 31, io = rd(s + 32), mo = rd(s + 36), mode = rd(s + 40);
  int bpp, xe, ye, mk = 0;
  if (mode < 256) { Mode m; mode_from_spec(mode, &m); bpp = m.log2bpp; xe = m.xeig; ye = m.yeig; }
  else if (mode & 1) {
    static const int b[8] = { -1, 0, 1, 2, 3, 4, 5, -1 };
    bpp = b[mode >> 27 & 7];
    if ((mode >> 27 & 15) > 7 || bpp < 0) return 0;
    uint32_t xd = mode >> 1 & 0x1FFF, yd = mode >> 14 & 0x1FFF;
    xe = xd >= 180 ? 0 : xd >= 90 ? 1 : xd >= 45 ? 2 : 3; ye = yd >= 180 ? 0 : yd >= 90 ? 1 : yd >= 45 ? 2 : 3;
    mk = (mode & 0x80000000u) ? 8 : 1;
  } else return 0;
  if (ww > 1024 || hh > 1024) return 0;
  int w = (int)(((ww * 32) - fb - (31 - lb)) >> bpp), h = (int)hh;
  uint32_t row = ww * 4, mrow = mk == 1 ? (uint32_t)((w + 31) / 32) * 4 : mk == 8 ? (uint32_t)((w + 3) & ~3) : row;
  int masked = mo != io;
  if (w < 1 || io + row * hh > room || (masked && mo + mrow * hh > room)) return 0;
  uint32_t first = io < mo ? io : mo;
  const uint8_t *pal = first > 44 ? s + 44 : 0; uint32_t npal = pal ? (first - 44) / 8 : 0;
  int sx = xe > ye ? 1 << (xe - ye) : 1, sy = ye > xe ? 1 << (ye - xe) : 1;
  if (w * sx > 512 || h * sy > 512) return 0;
  uint8_t *out = malloc((size_t)(w * sx) * (size_t)(h * sy) * 4);
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
    uint32_t bit = fb + ((uint32_t)x << bpp);
    const uint8_t *a = s + io + (uint32_t)y * row + (bit >> 3);
    uint32_t p = bpp == 5 ? rd(a) & 0xFFFFFF : bpp == 4 ? (uint32_t)a[0] | (uint32_t)a[1] << 8 : bpp == 3 ? a[0] : (uint32_t)a[0] >> (bit & 7) & ((1u << (1 << bpp)) - 1);
    static const int two[4] = { 0, 2, 4, 7 };
    uint32_t c = bpp >= 4 ? default_palette_rgb(bpp, p) : pal && p < npal ? rd(pal + 8 * p) : bpp == 3 ? default_palette_rgb(3, p)
      : bpp == 2 ? wimp_palette[p] : bpp == 1 ? wimp_palette[two[p]] : wimp_palette[p ? 7 : 0];
    int alpha = 255;
    if (masked) {
      const uint8_t *m = s + mo + (uint32_t)y * mrow;
      if (mk == 1) alpha = m[x >> 3] >> (x & 7) & 1 ? 255 : 0;
      else if (mk == 8) alpha = m[x];
      else alpha = (bpp >= 3 ? m[bit >> 3] : (m[bit >> 3] >> (bit & 7) & ((1u << (1 << bpp)) - 1))) ? 255 : 0;
    }
    for (int j = 0; j < sy; j++) for (int i = 0; i < sx; i++) {
      uint8_t *d = out + (((size_t)(y * sy + j) * (size_t)(w * sx)) + (size_t)(x * sx + i)) * 4;
      d[0] = (uint8_t)(c >> 8); d[1] = (uint8_t)(c >> 16); d[2] = (uint8_t)(c >> 24); d[3] = (uint8_t)alpha;
    }
  }
  *ow = w * sx; *oh = h * sy;
  return out;
}

/* Every sprite of a sprite file's bytes (a sprite area without its first word, its size: offsets in it are 4 more than in
 * the file) as <dir>/<prefix><name>.png. How many. */
int sprite_file_to_pngs(const uint8_t *b, size_t n, const char *dir, const char *prefix) {
  if (n < 12) return 0;
  uint32_t count = rd(b), at = rd(b + 4) - 4;
  int made = 0;
  mkdir(dir, 0755);
  for (uint32_t k = 0; k < count && at + 44 <= (uint32_t)n; k++) {
    const uint8_t *s = b + at; uint32_t next = rd(s);
    char name[13]; int l = 0;
    /* (A '/' in a RISC OS name stands for a dot: "!notes/txt" is the sprite of an application !Notes.txt.) */
    for (; l < 12 && s[4 + l] > ' ' && s[4 + l] < 127; l++) name[l] = s[4 + l] == '/' ? '.' : (char)tolower(s[4 + l]);
    name[l] = 0;
    int w, h; uint8_t *rgba = l && name[0] != '.' ? sprite_rgba(s, (size_t)n - at, &w, &h) : 0;
    if (rgba) {
      char path[2100]; snprintf(path, sizeof path, "%s/%s%s.png", dir, prefix, name);
      if (!png_write(path, rgba, w, h)) made++;
      free(rgba);
    }
    if (next < 44) break;
    at += next;
  }
  return made;
}

/* Every sprite of a sprite file as <dir>/<prefix><name>.png. How many, or -1 if the file cannot be read as one. */
static int sprites_to_pngs(const char *file, const char *dir, const char *prefix) {
  FILE *f = fopen(file, "rb"); if (!f) return -1;
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  if (n < 12 || n > 16 << 20) { fclose(f); return -1; }
  uint8_t *b = malloc((size_t)n);
  size_t got = fread(b, 1, (size_t)n, f); fclose(f);
  if (got != (size_t)n) { free(b); return -1; }
  int made = sprite_file_to_pngs(b, (size_t)n, dir, prefix);
  free(b);
  return made;
}

/* ------------------------------------------------------------------------------------------------ !Boot */

/* A leaf in a host directory as RISC OS finds it: without regard to case, with any ,xxx suffix. */
static int find_in(const char *dir, const char *leaf, char *out, size_t size) {
  DIR *d = opendir(dir); if (!d) return 0;
  struct dirent *e; int ok = 0; size_t n = strlen(leaf);
  while (!ok && (e = readdir(d))) {
    size_t m = strlen(e->d_name);
    if (strncasecmp(e->d_name, leaf, n) || (m != n && !(m == n + 4 && e->d_name[n] == ','))) continue;
    snprintf(out, size, "%s/%s", dir, e->d_name); ok = 1;
  }
  closedir(d);
  return ok;
}

static struct { char name[64], value[512]; } vars[32];
static int nvars;
static const char *var(const char *name) { for (int i = 0; i < nvars; i++) if (!strcasecmp(vars[i].name, name)) return vars[i].value; return 0; }
static void set(const char *name, const char *value) {
  int i = 0; while (i < nvars && strcasecmp(vars[i].name, name)) i++;
  if (i == nvars) { if (nvars == 32) return; nvars++; }
  snprintf(vars[i].name, sizeof vars[i].name, "%s", name); snprintf(vars[i].value, sizeof vars[i].value, "%s", value);
}
/* <Var> expanded, as GSTrans does (an unset one is nothing); anything else as it is. */
static void expand(const char *in, char *out, size_t size) {
  size_t o = 0;
  for (const char *p = in; *p && o < size - 1;) {
    const char *end = *p == '<' ? strchr(p, '>') : 0;
    if (end && end - p < 64) {
      char n[64]; memcpy(n, p + 1, (size_t)(end - p - 1)); n[end - p - 1] = 0;
      const char *v = var(n);
      for (; v && *v && o < size - 1; v++) out[o++] = *v;
      p = end + 1;
    } else out[o++] = *p++;
  }
  out[o] = 0;
}

/* The types the Filer shows as OSSys's own (by their extensions): a run action for them would never be asked for. */
static int filer_own(unsigned type) { static const unsigned own[] = { 0xFFF, 0xB60, 0xC85, 0x695, 0xFAF, 0xADF, 0xA91 }; for (size_t i = 0; i < sizeof own / sizeof *own; i++) if (own[i] == type) return 1; return 0; }

/* A PNG's width and height from its header; 0 if it is not one. */
static int png_size(const char *path, uint32_t *w, uint32_t *h) {
  uint8_t head[24]; FILE *f = fopen(path, "rb"); if (!f) return 0;
  size_t got = fread(head, 1, sizeof head, f); fclose(f);
  if (got < sizeof head) return 0;
  *w = (uint32_t)head[16] << 24 | (uint32_t)head[17] << 16 | (uint32_t)head[18] << 8 | head[19];
  *h = (uint32_t)head[20] << 24 | (uint32_t)head[21] << 16 | (uint32_t)head[22] << 8 | head[23];
  return 1;
}

/* The pictures of a finer sprite file (!Sprites11) as companions of those already in `dir`: a sprite of the same name at exactly
 * twice the pixels is kept there as <name>@2x.png (which the desktop chooses by the size drawn); any other is left out. */
void sprite_companions(const char *file, const char *dir) {
  char tmp[2300]; snprintf(tmp, sizeof tmp, "%s.2x", dir);
  if (sprites_to_pngs(file, tmp, PREFIX) <= 0) { rmdir(tmp); return; }
  DIR *d = opendir(tmp); if (!d) return;
  struct dirent *e;
  while ((e = readdir(d))) {
    size_t n = strlen(e->d_name);
    if (n < 5 || strcmp(e->d_name + n - 4, ".png")) continue;
    char from[2500], base[2500], to[2500]; uint32_t bw, bh, w, h;
    snprintf(from, sizeof from, "%s/%s", tmp, e->d_name); snprintf(base, sizeof base, "%s/%s", dir, e->d_name);
    snprintf(to, sizeof to, "%s/%.*s@2x.png", dir, (int)(n - 4), e->d_name);
    if (png_size(base, &bw, &bh) && png_size(from, &w, &h) && w == 2 * bw && h == 2 * bh) rename(from, to); else unlink(from);
  }
  closedir(d);
  rmdir(tmp);
}

/* IconSprites <name>: the application's own sprite file, the finest it has (!Sprites11, else !Sprites22, else !Sprites), converted into the cache unless it is there already. */
static void icon_sprites(const char *app, const char *name, FILE *out) {
  /* Only a file of the application's own: <Obey$Dir> is "\1", the application's directory. */
  if (name[0] != 1 || name[1] != '.') return;
  char dir[2048]; snprintf(dir, sizeof dir, "%s", app);
  const char *p = name + 2;
  for (;;) {
    const char *dot = strchr(p, '.');
    char comp[256]; size_t n = dot ? (size_t)(dot - p) : strlen(p); if (!n || n >= sizeof comp) return;
    memcpy(comp, p, n); comp[n] = 0;
    for (char *c = comp; *c; c++) if (*c == '/') *c = '.';
    if (!dot) {
      char found[2400], big[2400], want[300];
      /* The finest the application has is !Sprites11 (twice the pixels of !Sprites22 or !Sprites, for 180 dots an inch): with the
       * other, its pictures are their companions; alone, it is the application's sprites. */
      snprintf(want, sizeof want, "%s11", comp);
      int have_big = find_in(dir, want, big, sizeof big);
      snprintf(want, sizeof want, "%s22", comp);
      if (!find_in(dir, want, found, sizeof found) && !find_in(dir, comp, found, sizeof found)) {
        if (!have_big) return;
        snprintf(found, sizeof found, "%s", big);
        have_big = 0;
      }
      struct stat st, bs = { 0 }; if (stat(found, &st) || !S_ISREG(st.st_mode)) return;
      if (have_big && (stat(big, &bs) || !S_ISREG(bs.st_mode))) have_big = 0;
      uint32_t h = 2166136261u;
      for (const char *c = found; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
      char cache[2200]; snprintf(cache, sizeof cache, ICONS "/%08x-%llx-%llx-%llx-" PREFIX, h, (unsigned long long)st.st_size, (unsigned long long)st.st_mtime, (unsigned long long)(have_big ? bs.st_size ^ bs.st_mtime : 0));
      struct stat cs;
      if (into) {
        snprintf(cache, sizeof cache, "%s/%d", into, ++into_n);
        if (sprites_to_pngs(found, cache, PREFIX) <= 0) { rmdir(cache); return; }
        if (have_big) sprite_companions(big, cache);
      } else {
        mkdir(ICONS, 0755);
        if (stat(cache, &cs)) {
          if (sprites_to_pngs(found, cache, PREFIX) <= 0) { rmdir(cache); return; }
          if (have_big) sprite_companions(big, cache);
        }
      }
      fprintf(out, "filer sprites %s\n", cache);
      return;
    }
    char sub[2400]; if (!find_in(dir, comp, sub, sizeof sub)) return;
    snprintf(dir, sizeof dir, "%s", sub);
    p = dot + 1;
  }
}

/* A file type the application runs, as a `filer type` line (none for a type the Filer shows as OSSys's own). */
static void claim(FILE *out, unsigned type) {
  if (!filer_own(type)) fprintf(out, "filer type %03x /usr/bin/riscos -open \"$APP\"\n", type);
  /* An archiver's types that OSSys names by their extensions too, a zip (Archive, &DDC, before RISC OS 5's Zip,
   * &A91) and a tar file (&C46), are OSSys's own archives' (archivefs) unless the user asks for the archiver to
   * open them: RISCOS_ARCHIVES=1 in the environment (set in their !Boot). Typed names (,ddc) are its anyway. */
  const char *ext = type == 0xDDC || type == 0xA91 ? "zip" : type == 0xC46 ? "tar" : 0;
  const char *want = getenv("RISCOS_ARCHIVES");
  if (ext && want && !strcmp(want, "1")) fprintf(out, "filer type %s /usr/bin/riscos -open \"$APP\"\n", ext);
}
static unsigned run_type(const char *name) {
  unsigned type; char end;
  return !strncasecmp(name, "Alias$@RunType_", 15) && strlen(name) == 18 && sscanf(name + 15, "%3x%c", &type, &end) == 1 ? type : ~0u;
}

/* With --types <file>, the types are those of the variables a run of the !Boot set (riscos -vars, one "<kind> <name>
 * <value>" a line: the build gives those its run of the application's !Boot set or changed), as RISC OS's Filer has them
 * once it has seen the application, in place of those read from its Set lines. */
static const char *types_from;

static int boot(const char *app, const char *outfile) {
  char path[2100], line[1024], sprites_done = 0;
  FILE *out = fopen(outfile, "w"); if (!out) { perror(outfile); return 1; }
  set("Obey$Dir", "\1");
  FILE *f = find_in(app, "!Boot", path, sizeof path) ? fopen(path, "r") : 0;
  while (f && fgets(line, sizeof line, f)) {
    /* Obey's parameters: there are none (%0 ... and %*0 are nothing), and %% is %. */
    char text[1024]; size_t o = 0;
    for (const char *p = line; *p && *p != '\n' && *p != '\r' && o < sizeof text - 1; p++) {
      if (*p == '%' && p[1] == '%') { text[o++] = '%'; p++; }
      else if (*p == '%' && (isdigit((unsigned char)p[1]) || (p[1] == '*' && isdigit((unsigned char)p[2])))) p += p[1] == '*' ? 2 : 1;
      else text[o++] = *p;
    }
    text[o] = 0;
    char *c = text; while (*c == ' ' || *c == '*') c++;
    if (!strncasecmp(c, "If ", 3)) {
      /* Only the guard applications put round setting their own variables: If "<X>"="" Then ... */
      char *then = strstr(c, " Then "); if (!then) then = strstr(c, " THEN ");
      char n[64];
      if (!then || sscanf(c + 3, " \"<%63[^>]>\" = \"\"", n) != 1 || (var(n) && *var(n))) continue;
      c = then + 6; while (*c == ' ') c++;
    }
    char cmd[32] = "", a[256] = ""; int k = -1;
    if (sscanf(c, "%31s %255s %n", cmd, a, &k) < 2) continue;
    const char *rest = k < 0 ? "" : c + k;
    char v[1024];
    if (!strcasecmp(cmd, "Set") || !strcasecmp(cmd, "SetMacro")) {
      if (!strcasecmp(cmd, "Set")) expand(rest, v, sizeof v); else snprintf(v, sizeof v, "%s", rest);
      set(a, v);
      unsigned type = run_type(a);
      if (type != ~0u && !types_from) claim(out, type);
    } else if (!strcasecmp(cmd, "IconSprites")) {
      expand(a, v, sizeof v);
      icon_sprites(app, v, out);
      sprites_done = 1;
    }
  }
  if (f) fclose(f);
  /* With no !Boot, or one that loads no sprites, the Filer does as RISC OS's does: the !Sprites beside it. */
  if (!sprites_done) icon_sprites(app, "\1.!Sprites", out);
  FILE *t = types_from ? fopen(types_from, "r") : 0;
  if (types_from && !t) { perror(types_from); fclose(out); return 1; }
  while (t && fgets(line, sizeof line, t)) {
    char name[64]; unsigned type;
    if (sscanf(line, "%*s %63s", name) == 1 && (type = run_type(name)) != ~0u) claim(out, type);
  }
  if (t) fclose(t);
  return fclose(out) ? 1 : 0;
}

int icons_main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "--sprites")) {
    int n = sprites_to_pngs(argv[2], argv[3], "");
    if (n < 0) fprintf(stderr, "riscos: %s is not a sprite file\n", argv[2]);
    return n < 0;
  }
  if (argc >= 4 && !(argc & 1) && !strcmp(argv[1], "--boot")) {
    int k = 4;
    for (; k + 1 < argc; k += 2) {
      if (!strcmp(argv[k], "--into") && !into) { into = argv[k + 1]; mkdir(into, 0755); }
      else if (!strcmp(argv[k], "--types") && !types_from) types_from = argv[k + 1];
      else break;
    }
    if (k == argc) return boot(argv[2], argv[3]);
  }
  fprintf(stderr, "usage: riscos --sprites <file> <directory> | riscos --boot <application> <file> [--into <directory>] [--types <variables>]\n");
  return 2;
}
