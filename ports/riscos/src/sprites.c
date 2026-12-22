/* OS_SpriteOp: sprite areas (the system area and the user's), sprites in every depth with their masks and
 * palettes, plotting plain, scaled and transformed through translation tables, and output switched to a sprite or
 * its mask. Written for OSSys from the Programmer's Reference Manuals.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "screen.h"
#include "wimp.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

/* A sprite, decoded from its header. */
typedef struct {
  uint32_t addr;                 /* the header */
  int w, h, log2bpp, xeig, yeig;
  int first_bit;
  uint32_t image, mask;          /* guest addresses */
  int has_mask, mask_kind;       /* mask_kind 0: as the image (old sprites), 1: one bit a pixel, 8: alpha */
  uint32_t row_bytes, mask_row;
  uint32_t palette; int npal;    /* the palette's address (pairs of words) and its size in entries */
  uint32_t mode;
} Spr;

static uint32_t sys_area;        /* the system sprite area (dynamic area 3), once it has been wanted */
static uint32_t selected;        /* the sprite SpriteOp 24 selected (for PLOT &E8 and SpriteOp 28) */
static struct { uint32_t op, area, sprite, save; } out_state;   /* where output goes: sprite 0 is the screen */

uint32_t sprite_selected(void) { return selected; }

static int bpp_of_type(uint32_t t) { static const int b[8] = { -1, 0, 1, 2, 3, 4, 5, -1 }; return t < 8 ? b[t] : -1; }
static int eig_of_dpi(uint32_t d) { return d >= 180 ? 0 : d >= 90 ? 1 : d >= 45 ? 2 : 3; }

static int mode_info(uint32_t mode, int *bpp, int *xe, int *ye, int *mask_kind) {
  *mask_kind = 0;
  if (mode < 256) { Mode m; mode_from_spec(mode, &m); *bpp = m.log2bpp; *xe = m.xeig; *ye = m.yeig; return 0; }
  if (mode & 1) {
    int b = bpp_of_type(mode >> 27 & 15);
    if (b < 0) return -1;
    *bpp = b; *xe = eig_of_dpi(mode >> 1 & 0x1FFF); *ye = eig_of_dpi(mode >> 14 & 0x1FFF);
    *mask_kind = (mode & 0x80000000u) ? 8 : 1;
    return 0;
  }
  Mode m; if (mode_from_spec(mode, &m)) return -1;
  *bpp = m.log2bpp; *xe = m.xeig; *ye = m.yeig; *mask_kind = 1;
  return 0;
}

static int decode(uint32_t a, Spr *s) {
  memset(s, 0, sizeof *s);
  s->addr = a;
  uint32_t ww = mem_rd32(a + 16) + 1, hh = mem_rd32(a + 20) + 1, fb = mem_rd32(a + 24), lb = mem_rd32(a + 28);
  s->mode = mem_rd32(a + 40);
  if (mode_info(s->mode, &s->log2bpp, &s->xeig, &s->yeig, &s->mask_kind)) return -1;
  s->first_bit = (int)(fb & 31);
  s->row_bytes = ww * 4;
  s->w = (int)(((ww * 32) - fb - (31 - (lb & 31))) >> s->log2bpp);
  s->h = (int)hh;
  s->image = a + mem_rd32(a + 32);
  s->mask = a + mem_rd32(a + 36);
  s->has_mask = s->mask != s->image;
  if (s->mask_kind == 1) s->mask_row = (uint32_t)((s->w + 31) / 32) * 4;
  else if (s->mask_kind == 8) s->mask_row = (uint32_t)((s->w + 3) & ~3);
  else s->mask_row = s->row_bytes;
  uint32_t first = mem_rd32(a + 32) < mem_rd32(a + 36) ? mem_rd32(a + 32) : mem_rd32(a + 36);
  if (first > 44) { s->palette = a + 44; s->npal = (int)((first - 44) / 8); }
  return s->w > 0 && s->h > 0 ? 0 : -1;
}

static uint32_t spix(const Spr *s, int x, int row) {
  uint32_t bit = (uint32_t)s->first_bit + ((uint32_t)x << s->log2bpp);
  uint32_t a = s->image + (uint32_t)row * s->row_bytes + (bit >> 3);
  switch (s->log2bpp) {
    case 5: return mem_rd32(a) & 0xFFFFFF;
    case 4: return (uint32_t)mem_rd8(a) | (uint32_t)mem_rd8(a + 1) << 8;
    case 3: return mem_rd8(a);
    default: return (uint32_t)mem_rd8(a) >> (bit & 7) & ((1u << (1 << s->log2bpp)) - 1);
  }
}
static void sset(const Spr *s, int x, int row, uint32_t v) {
  Target t = { s->image, s->w, s->h, s->log2bpp, s->xeig, s->yeig, s->row_bytes, 0, 0, 0, 0 };
  pset(&t, x, row, v);
}
/* How opaque a sprite's pixel is: 0 to 255. */
static int smask(const Spr *s, int x, int row) {
  if (!s->has_mask) return 255;
  if (s->mask_kind == 1) return mem_rd8(s->mask + (uint32_t)row * s->mask_row + (uint32_t)(x >> 3)) >> (x & 7) & 1 ? 255 : 0;
  if (s->mask_kind == 8) return mem_rd8(s->mask + (uint32_t)row * s->mask_row + (uint32_t)x);
  uint32_t bit = (uint32_t)s->first_bit + ((uint32_t)x << s->log2bpp);
  uint32_t a = s->mask + (uint32_t)row * s->mask_row + (bit >> 3);
  uint32_t v = s->log2bpp >= 3 ? mem_rd8(a) : (uint32_t)mem_rd8(a) >> (bit & 7) & ((1u << (1 << s->log2bpp)) - 1);
  return v ? 255 : 0;
}
static void smask_set(const Spr *s, int x, int row, int on) {
  if (!s->has_mask) return;
  if (s->mask_kind == 1) {
    uint32_t a = s->mask + (uint32_t)row * s->mask_row + (uint32_t)(x >> 3);
    uint8_t b = mem_rd8(a); mem_wr8(a, (uint8_t)(on ? b | 1 << (x & 7) : b & ~(1 << (x & 7)))); return;
  }
  if (s->mask_kind == 8) { mem_wr8(s->mask + (uint32_t)row * s->mask_row + (uint32_t)x, on ? 255 : 0); return; }
  Target t = { s->mask, s->w, s->h, s->log2bpp, s->xeig, s->yeig, s->row_bytes, 0, 0, 0, 0 };
  pset(&t, x, row, on ? 0xFFFFFFFFu : 0);
}

static uint32_t spr_rgb(const Spr *s, uint32_t p) {
  if (s->log2bpp >= 4) return default_palette_rgb(s->log2bpp, p);
  if (s->palette && (int)p < s->npal) return mem_rd32(s->palette + 8 * p);
  if (s->log2bpp == 3 && !s->palette) return default_palette_rgb(3, p);
  return default_palette_rgb(s->log2bpp, p);
}

/* ------------------------------------------------------------------------------------------------ areas */

/* The system sprite area is dynamic area 3, its control block at the area's base with the area's size as its own. It
 * is empty until first wanted, and then 256 KiB unless something has sized it. */
uint32_t sprite_area_size(void) { return sys_area ? mem_rd32(sys_area) : 0; }
uint32_t sprite_area_used(void) { uint32_t f = sys_area ? mem_rd32(sys_area + 12) : 0; return f <= 16 ? 0 : f; }
void sprite_area_set(uint32_t size) {
  if (!size && !sys_area) return;
  mem_map(SPRITE_DA_BASE, size ? size : 1);
  if (!sys_area) { sys_area = SPRITE_DA_BASE; mem_wr32(sys_area + 4, 0); mem_wr32(sys_area + 8, 16); mem_wr32(sys_area + 12, 16); }
  mem_wr32(sys_area, size);
}

static uint32_t system_area(void) {
  if (!sprite_area_size()) sprite_area_set(256 * 1024);
  return sys_area;
}

static int name_eq(uint32_t a, const char *name) {
  char n[13]; for (int i = 0; i < 12; i++) n[i] = (char)mem_rd8(a + 4 + (uint32_t)i); n[12] = 0;
  return !strncasecmp(n, name, 12) && (strlen(name) >= 12 || n[strlen(name)] == 0);
}

static uint32_t find(uint32_t area, const char *name) {
  uint32_t n = mem_rd32(area + 4), p = area + mem_rd32(area + 8);
  for (uint32_t i = 0; i < n; i++) { if (name_eq(p, name)) return p; uint32_t next = mem_rd32(p); if (!next) break; p += next; }
  return 0;
}

static void set_name(uint32_t a, const char *name) {
  for (int i = 0; i < 12; i++) mem_wr8(a + 4 + (uint32_t)i, 0);
  for (int i = 0; i < 12 && name[i] && name[i] > ' '; i++) mem_wr8(a + 4 + (uint32_t)i, (uint8_t)tolower((unsigned char)name[i]));
}

static err_t sprite_not_found(const char *n) { return mkerr(0x86, "Sprite '%s' not found", n); }
static err_t no_room(void) { return mkerr(0x82, "No room to get sprite"); }

static void delete_sprite(uint32_t area, uint32_t s) {
  uint32_t size = mem_rd32(s), free = mem_rd32(area + 12), end = area + free;
  uint32_t from = s + size;
  for (uint32_t p = from; p < end; p += 4) mem_wr32(p - size, mem_rd32(p));
  mem_wr32(area + 4, mem_rd32(area + 4) - 1);
  mem_wr32(area + 12, free - size);
  if (selected == s) selected = 0;
}

/* Makes room for a new sprite of `size` bytes at the end of the area: its address, or 0. */
static uint32_t append(uint32_t area, uint32_t size) {
  uint32_t free = mem_rd32(area + 12), total = mem_rd32(area);
  if (free + size > total) return 0;
  uint32_t s = area + free;
  for (uint32_t i = 0; i < size; i += 4) mem_wr32(s + i, 0);
  mem_wr32(s, size);
  mem_wr32(area + 4, mem_rd32(area + 4) + 1);
  mem_wr32(area + 12, free + size);
  return s;
}

/* A new sprite: w by h pixels of a mode, with or without a palette. */
static err_t create(uint32_t area, const char *name, int pal, int w, int h, uint32_t mode, uint32_t *out) {
  int bpp, xe, ye, mk;
  if (mode_info(mode, &bpp, &xe, &ye, &mk)) return mkerr(0x1E6, "Bad mode for a sprite");
  uint32_t old = find(area, name); if (old) delete_sprite(area, old);
  uint32_t bits = (uint32_t)w << bpp, words = (bits + 31) / 32;
  uint32_t npal = pal && bpp <= 3 ? (uint32_t)(1 << (1 << bpp)) : 0;
  if (bpp == 3 && pal) npal = 256;
  uint32_t size = 44 + 8 * npal + words * 4 * (uint32_t)h;
  uint32_t s = append(area, size); if (!s) return no_room();
  set_name(s, name);
  mem_wr32(s + 16, words - 1); mem_wr32(s + 20, (uint32_t)h - 1); mem_wr32(s + 24, 0); mem_wr32(s + 28, (bits - 1) & 31);
  mem_wr32(s + 32, 44 + 8 * npal); mem_wr32(s + 36, 44 + 8 * npal); mem_wr32(s + 40, mode);
  for (uint32_t i = 0; i < npal; i++) {
    uint32_t c = tgt.is_screen && bpp == tgt.log2bpp ? palette_rgb(i) : default_palette_rgb(bpp, i);
    mem_wr32(s + 44 + 8 * i, c); mem_wr32(s + 48 + 8 * i, c);
  }
  for (uint32_t o = 44 + 8 * npal; o < size; o += 4) mem_wr32(s + o, 0);   /* the image cleared to 0, as RISC OS makes it */
  if (out) *out = s;
  return 0;
}

static err_t add_mask(uint32_t area, uint32_t s) {
  Spr sp; if (decode(s, &sp)) return mkerr(0x1E6, "Bad sprite");
  if (sp.has_mask) return 0;
  uint32_t msize = sp.mask_kind == 0 ? sp.row_bytes * (uint32_t)sp.h : sp.mask_row * (uint32_t)sp.h;
  msize = (msize + 3) & ~3u;
  uint32_t free = mem_rd32(area + 12), total = mem_rd32(area);
  if (free + msize > total) return no_room();
  /* Open a gap at the sprite's end and move what follows. */
  uint32_t end = s + mem_rd32(s), last = area + free;
  for (uint32_t p = last; p > end; p -= 4) mem_wr32(p - 4 + msize, mem_rd32(p - 4));
  for (uint32_t i = 0; i < msize; i += 4) mem_wr32(end + i, 0xFFFFFFFFu);
  mem_wr32(s + 36, end - s);
  mem_wr32(s, mem_rd32(s) + msize);
  mem_wr32(area + 12, free + msize);
  return 0;
}

/* ------------------------------------------------------------------------------------------------ plotting */

/* A table of bytes for a destination of more than 256 colours, as ColourTrans_SelectTable makes it for such a mode
 * (and so Wimp_ReadPixTrans), and as SpriteExtend reads it: each byte %BBGGRRTT, two bits of each component over the
 * two of a tint shared by all three. */
static uint32_t deep_byte_rgb(uint32_t v) {
  uint32_t t = v & 3, r = ((v >> 2 & 3) << 2 | t) * 17, g = ((v >> 4 & 3) << 2 | t) * 17, b = ((v >> 6 & 3) << 2 | t) * 17;
  return b << 24 | g << 16 | r << 8;
}
static uint32_t deep_byte_of(uint32_t c) {
  int r = (int)(c >> 8 & 255), g = (int)(c >> 16 & 255), b = (int)(c >> 24 & 255), best = 0; long bd = 0x7FFFFFFF;
  for (int i = 0; i < 256; i++) {
    uint32_t q = deep_byte_rgb((uint32_t)i);
    long dr = r - (int)(q >> 8 & 255), dg = g - (int)(q >> 16 & 255), db = b - (int)(q >> 24 & 255);
    long d = 2 * dr * dr + 4 * dg * dg + db * db;
    if (d < bd) { bd = d; best = i; if (!d) break; }
  }
  return (uint32_t)best;
}

/* Translation tables of bytes, by where they were made for: ColourTrans's (made for a mode, -1 the current output, the
 * screen or a sprite) and Wimp_ReadPixTrans's (the current output's). A table is read in the colours of the
 * destination it was made for: so a table made while output went to a sprite of 256 colours and then used on a screen
 * of more, or the other way round, shows the colours meant, as on a screen of the depth the program was written for.
 * A table not known here is read as SpriteExtend reads one for its destination. */
static struct { uint32_t at; int log2bpp; } made[32];
static int nmade;
static void table_made_for(uint32_t at, int log2bpp) {
  int k = 0;
  while (k < nmade && made[k].at != at) k++;
  if (k == nmade) { if (nmade < 32) nmade++; else { memmove(made, made + 1, sizeof made[0] * 31); k = 31; } }
  made[k].at = at; made[k].log2bpp = log2bpp;
}
void sprite_table_made(uint32_t table, uint32_t dest_mode) {
  uint32_t l2 = 0;
  if (dest_mode == 0xFFFFFFFFu) l2 = (uint32_t)tgt.log2bpp;
  else if (mode_variable(dest_mode, 9, &l2)) return;
  table_made_for(table, (int)l2);
}
/* The depth a table was made for, or -1 if not known. */
static int table_made(uint32_t at) {
  for (int k = 0; k < nmade; k++) if (made[k].at == at) return made[k].log2bpp;
  return -1;
}

typedef struct { double a, b, c, d, e, f; } Mat;  /* source pixel (x, y up) to destination OS units: (a x + c y + e, b x + d y + f) */

/* Plots through an inverse mapping over the destination's pixels: every destination pixel whose centre maps into
 * the sprite takes that source pixel. */
static void plot_mapped(const Spr *s, const Mat *m, int action, uint32_t trans, int wide, int use_mask, int mask_only, uint32_t mask_colour) {
  double det = m->a * m->d - m->b * m->c;
  if (fabs(det) < 1e-12) return;
  /* The destination's bounding box. */
  double xs[4] = { 0, (double)s->w, (double)s->w, 0 }, ys[4] = { 0, 0, (double)s->h, (double)s->h };
  double xmin = 1e18, xmax = -1e18, ymin = 1e18, ymax = -1e18;
  for (int i = 0; i < 4; i++) {
    double X = m->a * xs[i] + m->c * ys[i] + m->e, Y = m->b * xs[i] + m->d * ys[i] + m->f;
    xmin = fmin(xmin, X); xmax = fmax(xmax, X); ymin = fmin(ymin, Y); ymax = fmax(ymax, Y);
  }
  int xe = tgt.xeig, ye = tgt.yeig;
  int gx0, gy0, gx1, gy1; vdu_gwindow(&gx0, &gy0, &gx1, &gy1);
  int px0 = (int)floor(xmin / (1 << xe)), px1 = (int)ceil(xmax / (1 << xe)), py0 = (int)floor(ymin / (1 << ye)), py1 = (int)ceil(ymax / (1 << ye));
  if (px0 < gx0) px0 = gx0;
  if (py0 < gy0) py0 = gy0;
  if (px1 > gx1) px1 = gx1;
  if (py1 > gy1) py1 = gy1;
  uint32_t pm = tgt.log2bpp >= 5 ? 0xFFFFFF : (1u << (1 << tgt.log2bpp)) - 1;
  /* Colours: a translation table (one of bytes read as made, see made[]), else the same depth without a palette as raw
   * values, else through RGB. */
  int raw = !trans && s->log2bpp == tgt.log2bpp && (!s->palette || !tgt.is_screen) && s->log2bpp <= 3;
  if (s->log2bpp == tgt.log2bpp && s->log2bpp >= 4) raw = 1;
  uint32_t lut[256]; int have_lut = 0;
  if (!raw && s->log2bpp <= 3) {
    int n = 1 << (1 << s->log2bpp);
    for (int i = 0; i < n; i++) {
      if (trans && wide) lut[i] = mem_rd32(trans + 4 * (uint32_t)i);
      else if (trans) {
        uint32_t v = mem_rd8(trans + (uint32_t)i);
        int l2 = table_made(trans);
        if (l2 < 0) l2 = tgt.log2bpp > 3 ? 5 : 3;
        /* (Made for up to 256 colours and plotted into as many: the bytes are the target's colour numbers.) */
        lut[i] = l2 <= 3 && tgt.log2bpp <= 3 ? v : rgb_to_pixel(&tgt, l2 > 3 ? deep_byte_rgb(v) : default_palette_rgb(l2, v));
      }
      else lut[i] = rgb_to_pixel(&tgt, spr_rgb(s, (uint32_t)i));
    }
    have_lut = 1;
  }
  for (int py = py0; py <= py1; py++) {
    double Y = (py + 0.5) * (1 << ye);
    int row = tgt.h - 1 - py;
    for (int px = px0; px <= px1; px++) {
      double X = (px + 0.5) * (1 << xe);
      double u = ((X - m->e) * m->d - (Y - m->f) * m->c) / det, w = ((Y - m->f) * m->a - (X - m->e) * m->b) / det;
      if (u < 0 || w < 0 || u >= s->w || w >= s->h) continue;
      int sx = (int)u, sy = s->h - 1 - (int)w;
      if ((use_mask || mask_only) && smask(s, sx, sy) < 128) continue;
      uint32_t col;
      if (mask_only) col = mask_colour;
      else {
        uint32_t p = spix(s, sx, sy);
        col = raw ? p : have_lut ? lut[p & 255] : rgb_to_pixel(&tgt, spr_rgb(s, p));
      }
      uint32_t old = (action & 7) ? pget(&tgt, px, row) : 0, nv;
      switch (action & 7) { case 0: nv = col; break; case 1: nv = old | col; break; case 2: nv = old & col; break; case 3: nv = old ^ col; break;
        case 4: nv = ~old; break; case 5: nv = old; break; case 6: nv = old & ~col; break; default: nv = old | ~col; break; }
      pset(&tgt, px, row, nv & pm);
    }
  }
  vdu_changed(px0, py0, px1, py1);
  if (tgt.is_screen) screen_damage(px0, tgt.h - 1 - py1, px1, tgt.h - 1 - py0);
}

/* Plots a sprite with its bottom left at (x, y) OS units, scaled by factors (xmul, ymul, xdiv, ydiv) if given. */
err_t sprite_plot_at(uint32_t area, uint32_t sprite, int x, int y, int action, uint32_t trans, uint32_t factors, int mask_only) {
  (void)area;
  Spr s; if (decode(sprite, &s)) return mkerr(0x1E6, "Bad sprite");
  if (tgt.is_screen && !screen_on) screen_activate();
  double sxs = 1 << tgt.xeig, sys = 1 << tgt.yeig;
  if (factors) {
    double xm = (int32_t)mem_rd32(factors), ym = (int32_t)mem_rd32(factors + 4), xd = (int32_t)mem_rd32(factors + 8), yd = (int32_t)mem_rd32(factors + 12);
    if (xd && yd) { sxs = sxs * xm / xd; sys = sys * ym / yd; }
  }
  Mat m = { sxs, 0, 0, sys, (double)((x >> tgt.xeig) << tgt.xeig), (double)((y >> tgt.yeig) << tgt.yeig) };
  plot_mapped(&s, &m, action, trans, (action & 0x20) != 0, (action & 8) != 0 || mask_only, mask_only, vdu_fg());
  return 0;
}

/* ------------------------------------------------------------------------------------------------ files */

static err_t load_file(uint32_t area, const char *name, int merge) {
  uint32_t size, type;
  err_t e = fs_load(name, 0xFFFFFFFFu, &size, &type); if (e) return e;
  uint32_t tmp = heap_alloc(RMA_BASE, size + 16); if (!tmp) return mkerr(0x184, "Not enough memory");
  e = fs_load(name, tmp, 0, 0);
  if (e) { heap_free(RMA_BASE, tmp); return e; }
  /* The file is an area without its first word. */
  uint32_t n = mem_rd32(tmp), first = mem_rd32(tmp + 4);
  if (!merge) { mem_wr32(area + 4, 0); mem_wr32(area + 8, 16); mem_wr32(area + 12, 16); }
  uint32_t p = tmp + first - 4;
  for (uint32_t i = 0; i < n && p < tmp + size; i++) {
    uint32_t len = mem_rd32(p); if (!len) break;
    char nm[13]; for (int k = 0; k < 12; k++) nm[k] = (char)mem_rd8(p + 4 + (uint32_t)k); nm[12] = 0;
    uint32_t old = find(area, nm); if (old) delete_sprite(area, old);
    uint32_t d = append(area, len);
    if (!d) { heap_free(RMA_BASE, tmp); return no_room(); }
    for (uint32_t k = 0; k < len; k += 4) mem_wr32(d + k, mem_rd32(p + k));
    p += len;
  }
  heap_free(RMA_BASE, tmp);
  return 0;
}

static err_t save_file(uint32_t area, const char *name) {
  uint32_t free = mem_rd32(area + 12);
  return save_block_typed(name, 0xFF9, area + 4, area + free);
}

err_t sprite_save_screen(const char *name) {
  uint32_t area = heap_alloc(RMA_BASE, SCREEN_MAX / 2 + 4096);
  if (!area) return mkerr(0x184, "Not enough memory to save the screen");
  mem_wr32(area, SCREEN_MAX / 2 + 4096); mem_wr32(area + 4, 0); mem_wr32(area + 8, 16); mem_wr32(area + 12, 16);
  uint32_t mode = cur_mode.number >= 0 ? (uint32_t)cur_mode.number
    : (1u | (uint32_t)(180 >> cur_mode.xeig) << 1 | (uint32_t)(180 >> cur_mode.yeig) << 14 | (uint32_t)(cur_mode.log2bpp + 1) << 27);
  uint32_t s; err_t e = create(area, "screendump", cur_mode.log2bpp <= 3, cur_mode.xres, cur_mode.yres, mode, &s);
  if (!e) {
    Spr sp; decode(s, &sp);
    for (int row = 0; row < sp.h; row++) for (int x = 0; x < sp.w; x++) sset(&sp, x, row, pget(&tgt, x, row));
    if (sp.palette) for (int i = 0; i < sp.npal; i++) { uint32_t c = palette_rgb((uint32_t)i); mem_wr32(sp.palette + 8 * (uint32_t)i, c); mem_wr32(sp.palette + 8 * (uint32_t)i + 4, c); }
    e = save_file(area, name);
  }
  heap_free(RMA_BASE, area);
  return e;
}

err_t sprite_load_screen(const char *name) {
  uint32_t area = heap_alloc(RMA_BASE, SCREEN_MAX / 2 + 4096);
  if (!area) return mkerr(0x184, "Not enough memory to load the screen");
  mem_wr32(area, SCREEN_MAX / 2 + 4096);
  err_t e = load_file(area, name, 0);
  if (!e && mem_rd32(area + 4)) e = sprite_plot_at(area, area + mem_rd32(area + 8), 0, 0, 0, 0, 0, 0);
  heap_free(RMA_BASE, area);
  return e;
}

/* ------------------------------------------------------------------------------------------------ the SWI */

static void name_arg(uint32_t a, char *out) { int i = 0; for (; i < 12; i++) { uint8_t c = mem_rd8(a + (uint32_t)i); if (c <= ' ') break; out[i] = (char)c; } out[i] = 0; }

static Target sprite_target(const Spr *s, int mask) {
  Target t;
  memset(&t, 0, sizeof t);
  t.w = s->w; t.h = s->h; t.xeig = s->xeig; t.yeig = s->yeig;
  if (mask) {
    t.base = s->mask; t.is_mask = 1;                  /* colour 0 clear, any other solid (all ones, in an old mask) */
    t.log2bpp = s->mask_kind == 1 ? 0 : s->mask_kind == 8 ? 3 : s->log2bpp;
    t.linelen = s->mask_row; t.ncolour = 1;
  } else {
    t.base = s->image; t.log2bpp = s->log2bpp; t.linelen = s->row_bytes;
    t.ncolour = s->log2bpp >= 5 ? 0xFFFFFFFFu : s->log2bpp == 4 ? 65535 : (uint32_t)((1 << (1 << s->log2bpp)) - 1);
    t.palette = s->palette && s->npal >= (1 << (1 << s->log2bpp)) ? s->palette : 0;
  }
  return t;
}

/* RISC OS 5 gives some reasons to SpriteExtend, which claims SpriteV: palettes made and removed (37), scaled and
 * transformed plotting (50 to 56). (The pointer's shape, 36, stays ours, and is ignored: OSSys's pointer stays; SpriteExtend's
 * own version draws into a buffer of the pointer's that is not here, and never came back.) It runs here as ARM code, plotting into the framebuffer
 * itself; what it passes on, and everything else, is ours. RISCOS_SPRITEEXTEND=0 keeps them all ours. */
static int sprext;               /* 0 not yet tried, 1 there, -1 not */

static int sprext_ready(void) {
  if (!sprext) { const char *e = getenv("RISCOS_SPRITEEXTEND"); sprext = (e && *e == '0') || module_ensure("SpriteExtend") ? -1 : 1; }
  return sprext > 0;
}

static int sprext_reason(uint32_t op) { return op == 17 || (op >= 35 && op <= 38 && op != 36) || (op >= 50 && op <= 53) || (op >= 55 && op <= 58) || op == 65; }

static err_t spriteop(void);
static int in_spritev;
static err_t spritev_default(void *a) { (void)a; return spriteop(); }

/* While a printer driver is on, OS_SpriteOp goes through SpriteV whole, to the driver first (it plots what is plotted,
 * and passes the rest on), as RISC OS sends it whenever SpriteV has a claimant besides its own; the call as it was
 * at the chain's end. (Otherwise only what SpriteExtend does goes there, below.) */
err_t swi_spriteop(void) {
  if (printer_on && !in_spritev && vector_has_claimants(0x1F)) {
    in_spritev = 1;
    int claimed = call_vector_through(0x1F, spritev_default, 0);
    in_spritev = 0;
    if (claimed) return (cpu.cpsr & PSR_V) ? cpu.r[0] : 0;
  }
  return spriteop();
}

static err_t spriteop(void) {
  uint32_t r0 = cpu.r[0], op = r0 & 255, how = r0 & 0x300;
  /* (A sprite plotted through a table of bytes into more than 256 colours, or into fewer through one made for more, is
   * plotted here, the table read as it was made: see made[].) */
  int table_across = (op == 52 || op == 56) && cpu.r[7] && !(cpu.r[5] & 0x20) && (tgt.log2bpp > 3 || table_made(cpu.r[7]) > 3);
  if (sprext_reason(op) && !table_across) {
    if (sprext_ready() && call_vector(0x1F)) return (cpu.cpsr & PSR_V) ? cpu.r[0] : 0;
    cpu.r[0] = r0;
  }
  uint32_t area = how ? cpu.r[1] : system_area();
  char name[16] = "";
  uint32_t s = 0;
  /* Most calls name a sprite (r2): by name in an area, or by address. */
  int named = !(op <= 13 || op == 15 || op == 62 || (op >= 2 && op <= 3) || op == 14 || op == 16);
  if (named) {
    if (how == 0x200) s = cpu.r[2];
    else if (op == 60 || op == 61) { if (cpu.r[2]) { name_arg(cpu.r[2], name); s = find(area, name); if (!s) return sprite_not_found(name); } }
    else { name_arg(cpu.r[2], name); s = find(area, name); if (!s) return sprite_not_found(name); }
  }
  Spr sp;
  if (s && decode(s, &sp)) return mkerr(0x1E6, "Bad sprite");
  switch (op) {
    case 2: { char n[256]; mem_str(n, sizeof n, cpu.r[2], 0); return sprite_save_screen(n); }
    case 3: { char n[256]; mem_str(n, sizeof n, cpu.r[2], 0); return sprite_load_screen(n); }
    case 8: cpu.r[2] = mem_rd32(area); cpu.r[3] = mem_rd32(area + 4); cpu.r[4] = mem_rd32(area + 8); cpu.r[5] = mem_rd32(area + 12); return 0;
    case 9: mem_wr32(area + 4, 0); mem_wr32(area + 8, 16); mem_wr32(area + 12, 16); return 0;
    case 10: case 11: { char n[256]; mem_str(n, sizeof n, cpu.r[2], 0); return load_file(area, n, op == 11); }
    case 12: { char n[256]; mem_str(n, sizeof n, cpu.r[2], 0); return save_file(area, n); }
    case 13: {
      uint32_t k = cpu.r[4], n = mem_rd32(area + 4), p = area + mem_rd32(area + 8);
      if (k < 1 || k > n) return mkerr(0x86, "Sprite doesn't exist");
      for (uint32_t i = 1; i < k; i++) p += mem_rd32(p);
      char nm[13]; for (int i = 0; i < 12; i++) nm[i] = (char)mem_rd8(p + 4 + (uint32_t)i); nm[12] = 0;
      uint32_t len = (uint32_t)strlen(nm);
      if (cpu.r[3] < len + 1) return mkerr(0x1E4, "Buffer overflow");
      mem_write(cpu.r[2], nm, len + 1); cpu.r[3] = len; return 0;
    }
    case 14: case 16: {                                /* get a sprite from the screen (14: user coordinates) */
      char n[16]; name_arg(cpu.r[2], n);
      int x0, y0, x1, y1, ox, oy; vdu_origin(&ox, &oy);
      if (op == 14) { x0 = ((int32_t)cpu.r[4] + ox) >> tgt.xeig; y0 = ((int32_t)cpu.r[5] + oy) >> tgt.yeig; x1 = ((int32_t)cpu.r[6] + ox) >> tgt.xeig; y1 = ((int32_t)cpu.r[7] + oy) >> tgt.yeig; }
      else { vdu_last_two(&x0, &y0, &x1, &y1); x0 >>= tgt.xeig; y0 >>= tgt.yeig; x1 >>= tgt.xeig; y1 >>= tgt.yeig; }
      if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
      if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
      int w = x1 - x0 + 1, h = y1 - y0 + 1;
      uint32_t mode = cur_mode.number >= 0 ? (uint32_t)cur_mode.number
        : (1u | (uint32_t)(180 >> cur_mode.xeig) << 1 | (uint32_t)(180 >> cur_mode.yeig) << 14 | (uint32_t)(cur_mode.log2bpp + 1) << 27);
      uint32_t ns; err_t e = create(area, n, (int)cpu.r[3], w, h, mode, &ns); if (e) return e;
      Spr d; decode(ns, &d);
      for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        int sx = x0 + x, sy = y0 + y;
        uint32_t p = (sx >= 0 && sy >= 0 && sx < tgt.w && sy < tgt.h) ? pget(&tgt, sx, tgt.h - 1 - sy) : 0;
        sset(&d, x, h - 1 - y, p);
      }
      cpu.r[2] = ns; return 0;
    }
    case 15: {
      char n[16]; name_arg(cpu.r[2], n);
      return create(area, n, (int)(cpu.r[3] & 1), (int)cpu.r[4], (int)cpu.r[5], cpu.r[6], 0);
    }
    case 24: selected = s; cpu.r[2] = s; return 0;
    case 25: delete_sprite(area, s); return 0;
    case 26: { char n[16]; name_arg(cpu.r[3], n); if (find(area, n) && find(area, n) != s) return mkerr(0x87, "Sprite name already exists"); set_name(s, n); return 0; }
    case 27: {
      char n[16]; name_arg(cpu.r[3], n);
      uint32_t len = mem_rd32(s), d = append(area, len); if (!d) return no_room();
      s = find(area, name);
      for (uint32_t k = 4; k < len; k += 4) mem_wr32(d + k, mem_rd32(s + k));
      set_name(d, n); return 0;
    }
    case 28: { int x, y; vdu_cursor(&x, &y); return sprite_plot_at(area, s, x, y, (int)cpu.r[5], 0, 0, 0); }
    case 29: return add_mask(area, s);
    case 30: {
      if (!sp.has_mask) return 0;
      uint32_t msize = mem_rd32(s) - mem_rd32(s + 36);
      uint32_t from = sp.mask + msize, last = area + mem_rd32(area + 12);
      for (uint32_t p = from; p < last; p += 4) mem_wr32(p - msize, mem_rd32(p));
      mem_wr32(s + 36, mem_rd32(s + 32)); mem_wr32(s, mem_rd32(s) - msize); mem_wr32(area + 12, mem_rd32(area + 12) - msize);
      return 0;
    }
    case 33: {                                          /* flip top to bottom */
      for (int y = 0; y < sp.h / 2; y++) for (int x = 0; x < sp.w; x++) {
        uint32_t a = spix(&sp, x, y), b = spix(&sp, x, sp.h - 1 - y); sset(&sp, x, y, b); sset(&sp, x, sp.h - 1 - y, a);
        if (sp.has_mask) { int ma = smask(&sp, x, y), mb = smask(&sp, x, sp.h - 1 - y); smask_set(&sp, x, y, mb >= 128); smask_set(&sp, x, sp.h - 1 - y, ma >= 128); }
      }
      return 0;
    }
    case 47: {                                          /* flip left to right */
      for (int y = 0; y < sp.h; y++) for (int x = 0; x < sp.w / 2; x++) {
        uint32_t a = spix(&sp, x, y), b = spix(&sp, sp.w - 1 - x, y); sset(&sp, x, y, b); sset(&sp, sp.w - 1 - x, y, a);
        if (sp.has_mask) { int ma = smask(&sp, x, y), mb = smask(&sp, sp.w - 1 - x, y); smask_set(&sp, x, y, mb >= 128); smask_set(&sp, sp.w - 1 - x, y, ma >= 128); }
      }
      return 0;
    }
    case 34: return sprite_plot_at(area, s, (int32_t)cpu.r[3], (int32_t)cpu.r[4], (int)cpu.r[5], 0, 0, 0);
    case 36: {                                          /* the pointer's shape (wimp.c): R3 its number and flags */
      uint32_t f = cpu.r[3], tt = cpu.r[7];
      if (!(f & 0x20) && sp.palette && sp.npal >= 4 && sp.log2bpp <= 1)   /* (bit 5: the colours left as they are) */
        for (int c = 1; c < 4; c++) pointer_palette(c, mem_rd32(sp.palette + 8u * (uint32_t)c) >> 8);
      if (!(f & 0x10)) {                                /* (bit 4: the shape left as it is) */
        int w = sp.w > 128 ? 128 : sp.w, h = sp.h > 128 ? 128 : sp.h;
        uint8_t *idx = malloc((size_t)(w * h));
        if (!idx) return 0;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
          uint32_t p = spix(&sp, x, y);
          idx[y * w + x] = smask(&sp, x, y) < 128 ? 0 : (uint8_t)((tt && sp.log2bpp <= 3 ? mem_rd8(tt + p) : p) & 3);
        }
        char nm[13] = ""; for (int i = 0; i < 12; i++) nm[i] = (char)mem_rd8(s + 4 + (uint32_t)i);
        pointer_define((int)(f & 15), idx, w, h, (int)cpu.r[4], (int)cpu.r[5], sp.xeig > 1 ? 1 << (sp.xeig - 1) : 1,
                       sp.yeig > 1 ? 1 << (sp.yeig - 1) : 1, nm);
        free(idx);
      }
      if (!(f & 0x40)) pointer_select((int)(f & 15));  /* (bit 6: the shape chosen left as it is) */
      return 0;
    }
    case 37: {                                          /* as SpriteExtend does it */
      int32_t f = (int32_t)cpu.r[3];
      if (f == -1) { cpu.r[3] = sp.palette ? (uint32_t)sp.npal : 0; cpu.r[4] = sp.palette; cpu.r[5] = sp.mode; return 0; }
      if (sp.log2bpp > 3) return f ? mkerr(0x1E6, "Sprites of more than 256 colours have no palette") : 0;
      uint32_t have = sp.palette ? (uint32_t)sp.npal : 0;
      uint32_t want = f == 0 ? 0 : (uint32_t)(((1 << (1 << sp.log2bpp)) - 1) & ((f & 0x80000000) ? 255 : 63)) + 1;
      static const uint32_t base[4][16] = {
        { 0, 0xFFFFFF00 },
        { 0, 0x0000FF00, 0x00FFFF00, 0xFFFFFF00 },
        { 0, 0x0000FF00, 0x00FF0000, 0x00FFFF00, 0xFF000000, 0xFF00FF00, 0xFFFF0000, 0xFFFFFF00,
          0, 0x0000FF00, 0x00FF0000, 0x00FFFF00, 0xFF000000, 0xFF00FF00, 0xFFFF0000, 0xFFFFFF00 },
        { 0, 0x10101000, 0x20202000, 0x30303000, 0x00004000, 0x10105000, 0x20206000, 0x30307000,
          0x40000000, 0x50101000, 0x60202000, 0x70303000, 0x40004000, 0x50105000, 0x60206000, 0x70307000 } };
      uint32_t from[16];                                /* the first 16 of the old palette, else the defaults */
      for (uint32_t i = 0; i < 16; i++) from[i] = have ? (i < have ? mem_rd32(sp.palette + 8 * i) : 0) : base[sp.log2bpp][i];
      int32_t delta = (int32_t)(want - have) * 8;
      uint32_t free = mem_rd32(area + 12), last = area + free, at = s + 44 + have * 8;
      if (delta > 0) {
        if (free + (uint32_t)delta > mem_rd32(area)) return mkerr(0x82, "Not enough room in the sprite area");
        for (uint32_t p = last; p > at; p -= 4) mem_wr32(p - 4 + (uint32_t)delta, mem_rd32(p - 4));
      } else if (delta < 0) {
        for (uint32_t p = at; p < last; p += 4) mem_wr32(p + (uint32_t)delta, mem_rd32(p));
      }
      mem_wr32(s, mem_rd32(s) + (uint32_t)delta); mem_wr32(s + 32, mem_rd32(s + 32) + (uint32_t)delta); mem_wr32(s + 36, mem_rd32(s + 36) + (uint32_t)delta);
      mem_wr32(area + 12, free + (uint32_t)delta);
      for (uint32_t i = 0; i < want; i++) {
        uint32_t c = from[i & 15];
        if (sp.log2bpp == 3) {
          c = (c & ~0x80000000u) | (i & 0x80) << 24; c = (c & ~0x00C00000u) | (i & 0x60) << 17; c = (c & ~0x00008000u) | (i & 0x10) << 11;
          c &= ~0x0F0F0F00u; c |= c >> 4;
        }
        c |= 0x10;
        mem_wr32(s + 44 + 8 * i, c); mem_wr32(s + 48 + 8 * i, c);
      }
      return 0;
    }
    case 40: cpu.r[3] = (uint32_t)sp.w; cpu.r[4] = (uint32_t)sp.h; cpu.r[5] = (uint32_t)sp.has_mask; cpu.r[6] = sp.mode; return 0;
    case 41: {
      int x = (int)cpu.r[3], y = sp.h - 1 - (int)cpu.r[4];
      if (x < 0 || x >= sp.w || y < 0 || y >= sp.h) return mkerr(0x1E6, "Invalid sprite coordinates");
      uint32_t p = spix(&sp, x, y);
      if (sp.log2bpp == 3) { cpu.r[5] = (p >> 2 & 1) | (p >> 4 & 1) << 1 | (p >> 5 & 1) << 2 | (p >> 6 & 1) << 3 | (p >> 3 & 1) << 4 | (p >> 7 & 1) << 5; cpu.r[6] = (p & 3) << 6; }
      else { cpu.r[5] = p; cpu.r[6] = 0; }
      return 0;
    }
    case 42: {
      int x = (int)cpu.r[3], y = sp.h - 1 - (int)cpu.r[4];
      if (x < 0 || x >= sp.w || y < 0 || y >= sp.h) return mkerr(0x1E6, "Invalid sprite coordinates");
      uint32_t c = cpu.r[5], p = c;
      if (sp.log2bpp == 3) { c &= 63; p = (cpu.r[6] >> 6 & 3) | (c & 1) << 2 | (c >> 4 & 1) << 3 | (c >> 1 & 1) << 4 | (c >> 2 & 1) << 5 | (c >> 3 & 1) << 6 | (c >> 5 & 1) << 7; }
      sset(&sp, x, y, p); return 0;
    }
    case 43: case 44: {                                  /* a mask's pixel, read or written: within the sprite only */
      int x = (int)cpu.r[3], y = sp.h - 1 - (int)cpu.r[4];
      if (x < 0 || x >= sp.w || y < 0 || y >= sp.h) return mkerr(0x1E6, "Invalid sprite coordinates");
      if (op == 43) cpu.r[5] = smask(&sp, x, y) >= 128;
      else smask_set(&sp, x, y, cpu.r[5] != 0);
      return 0;
    }
    case 48: case 49: case 50: {
      int ox, oy; vdu_origin(&ox, &oy);
      int x = (int32_t)cpu.r[3] + ox, y = (int32_t)cpu.r[4] + oy;
      if (op == 48) vdu_cursor(&x, &y);
      return sprite_plot_at(area, s, x, y, 0, 0, op == 50 ? cpu.r[6] : 0, 1);
    }
    case 52: case 53: case 56: case 55: {
      int ox, oy; vdu_origin(&ox, &oy);
      if (op == 52 || op == 53) return sprite_plot_at(area, s, (int32_t)cpu.r[3] + (int)ox, (int32_t)cpu.r[4] + (int)oy, (int)cpu.r[5], cpu.r[7], cpu.r[6], 0);
      /* Transformed: a matrix (16.16, with the translation in 1/256 OS units) or a destination parallelogram. */
      if (tgt.is_screen && !screen_on) screen_activate();
      uint32_t flags = cpu.r[3], m6 = cpu.r[6];
      Spr src = sp;
      if (flags & 2) {                                  /* a source rectangle: only that part */
        uint32_t r4 = cpu.r[4];
        int sx0 = (int32_t)mem_rd32(r4), sy0 = (int32_t)mem_rd32(r4 + 4), sx1 = (int32_t)mem_rd32(r4 + 8), sy1 = (int32_t)mem_rd32(r4 + 12);
        (void)sx0; (void)sy0; (void)sx1; (void)sy1;
      }
      Mat m;
      if (flags & 1) {
        double x0 = (int32_t)mem_rd32(m6) / 256.0, y0 = (int32_t)mem_rd32(m6 + 4) / 256.0, x1 = (int32_t)mem_rd32(m6 + 8) / 256.0, y1 = (int32_t)mem_rd32(m6 + 12) / 256.0;
        double x3 = (int32_t)mem_rd32(m6 + 24) / 256.0, y3 = (int32_t)mem_rd32(m6 + 28) / 256.0;
        /* Corners: (0,0) to (x0,y0), (w,0) to (x1,y1), (0,h) to (x3,y3). */
        m.a = (x1 - x0) / src.w; m.b = (y1 - y0) / src.w; m.c = (x3 - x0) / src.h; m.d = (y3 - y0) / src.h; m.e = x0 + ox; m.f = y0 + oy;
      } else {
        m.a = (int32_t)mem_rd32(m6) / 65536.0 * (1 << sp.xeig); m.b = (int32_t)mem_rd32(m6 + 4) / 65536.0 * (1 << sp.xeig);
        m.c = (int32_t)mem_rd32(m6 + 8) / 65536.0 * (1 << sp.yeig); m.d = (int32_t)mem_rd32(m6 + 12) / 65536.0 * (1 << sp.yeig);
        m.e = (int32_t)mem_rd32(m6 + 16) / 256.0 + ox; m.f = (int32_t)mem_rd32(m6 + 20) / 256.0 + oy;
      }
      uint32_t fg = vdu_fg();
      plot_mapped(&src, &m, op == 55 ? 0 : (int)cpu.r[5], op == 55 ? 0 : cpu.r[7], (cpu.r[5] & 0x20) != 0, op == 55 || (cpu.r[5] & 8), op == 55, fg);
      return 0;
    }
    case 54: return 0;
    case 60: case 61: {
      uint32_t r4 = cpu.r[4], r5 = cpu.r[5];
      uint32_t prev0 = out_state.op, prev1 = out_state.area, prev2 = out_state.sprite, prev3 = out_state.save;
      if (cpu.r[2] && op == 61 && !sp.has_mask) return mkerr(0x1E6, "Sprite has no mask");
      vdu_save_to(prev3);
      if (!cpu.r[2]) { target_screen(); out_state.op = 0; out_state.area = 0; out_state.sprite = 0; }
      else {
        Target t = sprite_target(&sp, op == 61);
        screen_set_target(&t, cpu.r[3]);
        out_state.op = r0; out_state.area = area; out_state.sprite = s;
      }
      out_state.save = cpu.r[3];
      /* Service_SwitchingOutputToSprite, once output has moved (R2 the reason, R3 the area, R4 the sprite or 0 for the
         screen, R5 the save area), then ColourTrans's cache invalidated: ColourTrans works out a destination's colours
         again only when its palette changes, and the screen and a sprite without a palette both have none, so a GCOL
         for a sprite of 256 colours would otherwise stay a screen's of 16 million. */
      cpu.r[2] = r0; cpu.r[3] = out_state.area; cpu.r[4] = out_state.sprite; cpu.r[5] = out_state.save;
      service_call(0x72);
      if (module_running("ColourTrans")) swi_call(0x60750);   /* XColourTrans_InvalidateCache */
      cpu.r[0] = prev0 ? prev0 : 0x200 + 60; cpu.r[1] = prev1; cpu.r[2] = prev2; cpu.r[3] = prev3; cpu.r[4] = r4; cpu.r[5] = r5;
      return 0;
    }
    case 62: cpu.r[3] = 1024; return 0;
    case 31: case 32: case 45: case 46: {                /* a row or a column: RISC OS 5's kernel passes these to SpriteExtend's 57 and 58 */
      if (!sprext_ready()) return mkerr(0x1E6, "OS_SpriteOp %u needs SpriteExtend", op);
      cpu.r[0] = (op < 40 ? 57u : 58u) | 512u; cpu.r[1] = area; cpu.r[2] = s; cpu.r[4] = (op == 31 || op == 45) ? 1u : 0xFFFFFFFFu;
      if (call_vector(0x1F) && (cpu.cpsr & PSR_V)) return cpu.r[0];
      cpu.r[0] = r0;
      return 0;
    }
    case 35: return mkerr(0x1E6, "OS_SpriteOp %u is not supported yet", op);
    case 51: return 0;
    default: return mkerr(0x1E6, "OS_SpriteOp %u is not supported", op);
  }
}

/* Wimp_ReadPixTrans, answered natively until the Wimp is ours: scale factors from the sprite's
 * pixels to the screen's, and a byte table from its colours to the screen's nearest: in a mode of more than 256
 * colours, a byte as ColourTrans gives it for such a mode (deep_byte_rgb). A sprite of up to 16 colours without a
 * palette is in the Wimp's colours. */
err_t wimp_read_pix_trans(void) {
  uint32_t how = cpu.r[0] & 0x300, area = how ? cpu.r[1] : system_area(), s;
  if (how == 0x200) s = cpu.r[2];
  else { char n[16]; name_arg(cpu.r[2], n); s = find(area, n); if (!s) return sprite_not_found(n); }
  Spr sp; if (decode(s, &sp)) return mkerr(0x1E6, "Bad sprite");
  if (cpu.r[6]) {
    uint32_t f = cpu.r[6];
    mem_wr32(f, (uint32_t)(1 << sp.xeig)); mem_wr32(f + 4, (uint32_t)(1 << sp.yeig));
    mem_wr32(f + 8, (uint32_t)(1 << tgt.xeig)); mem_wr32(f + 12, (uint32_t)(1 << tgt.yeig));
  }
  if (cpu.r[7] && sp.log2bpp <= 3) {
    int n = 1 << (1 << sp.log2bpp); if (n > 16) n = 16;
    static const uint8_t two[4] = { 0, 2, 4, 7 };
    for (int i = 0; i < n; i++) {
      uint32_t rgb = sp.palette || sp.log2bpp > 2 ? spr_rgb(&sp, (uint32_t)i) : wimp_rgb(sp.log2bpp == 0 ? (i ? 7 : 0) : sp.log2bpp == 1 ? two[i] : i);
      mem_wr8(cpu.r[7] + (uint32_t)i, (uint8_t)(tgt.log2bpp <= 3 ? rgb_to_pixel(&tgt, rgb) : deep_byte_of(rgb)));
    }
    table_made_for(cpu.r[7], tgt.log2bpp);
  }
  return 0;
}

void sprites_init(void) {}
