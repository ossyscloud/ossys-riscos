/* The screen: screen modes as a framebuffer of the mode's depth in guest memory, the palette, the VDU's graphics
 * (text and graphics windows, the origin, colours and GCOL actions, text in the system font at the text or the
 * graphics cursor), OS_Plot's primitives, and the SWIs that read and set them. The framebuffer is shown in the
 * task's window (window.c), converted to 32 bits and scaled by the mode's eigen factors.
 * Written for OSSys from the Programmer's Reference Manuals; the mode table and the exported horizontal line
 * routine's conventions follow RISC OS 5's kernel sources (Apache-2.0), read for behaviour.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "screen.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <unistd.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>

/* ------------------------------------------------------------------------------------------------ modes */

/* RISC OS 5's numbered modes (its kernel's VWSTAB table): pixels, depth, eigen factors, colours, flags. */
enum { MF_NONGRAPHIC = 1, MF_TELETEXT = 2, MF_GAP = 4, MF_BBCGAP = 8, MF_HIRESMONO = 16, MF_DOUBLEV = 32, MF_FULLPAL = 128 };
static const struct { short x, y; char bpp, xe, ye; unsigned char nc; unsigned char flags; } modes[54] = {
  {640,256,0,1,2,1,0}, {320,256,1,2,2,3,0}, {160,256,2,3,2,15,0}, {640,250,1,1,2,1,MF_NONGRAPHIC|MF_GAP|MF_BBCGAP},
  {320,256,0,2,2,1,0}, {160,256,1,3,2,3,0}, {320,250,1,2,2,1,MF_NONGRAPHIC|MF_GAP|MF_BBCGAP},
  {640,500,2,1,1,15,MF_NONGRAPHIC|MF_GAP|MF_TELETEXT|MF_DOUBLEV},
  {640,256,1,1,2,3,0}, {320,256,2,2,2,15,0}, {160,256,3,3,2,63,0}, {640,250,1,1,2,3,MF_GAP},
  {640,256,2,1,2,15,0}, {320,256,3,2,2,63,0}, {640,250,2,1,2,15,MF_GAP}, {640,256,3,1,2,63,0},
  {1056,256,2,1,2,15,0}, {1056,250,2,1,2,15,MF_GAP}, {640,512,0,1,1,1,0}, {640,512,1,1,1,3,0},
  {640,512,2,1,1,15,0}, {640,512,3,1,1,63,0}, {768,288,2,0,1,15,0}, {1152,896,0,1,1,1,MF_HIRESMONO|MF_DOUBLEV},
  {1056,256,3,1,2,63,0}, {640,480,0,1,1,1,0}, {640,480,1,1,1,3,0}, {640,480,2,1,1,15,0}, {640,480,3,1,1,63,0},
  {800,600,0,1,1,1,0}, {800,600,1,1,1,3,0}, {800,600,2,1,1,15,0}, {800,600,3,1,1,63,0},
  {768,288,0,1,2,1,0}, {768,288,1,1,2,3,0}, {768,288,2,1,2,15,0}, {768,288,3,1,2,63,0},
  {896,352,0,1,2,1,0}, {896,352,1,1,2,3,0}, {896,352,2,1,2,15,0}, {896,352,3,1,2,63,0},
  {640,352,0,1,2,1,0}, {640,352,1,1,2,3,0}, {640,352,2,1,2,15,0},
  {640,200,0,1,2,1,0}, {640,200,1,1,2,3,0}, {640,200,2,1,2,15,0},
  {360,480,3,2,2,63,0}, {320,480,2,2,1,15,0}, {320,480,3,2,1,63,0},
  {320,240,0,2,2,1,0}, {320,240,1,2,2,3,0}, {320,240,2,2,2,15,0}, {320,240,3,2,2,63,0},
};

static void mode_from_number(int n, Mode *m) {
  if (n < 0 || n >= 54) n = 28;
  m->number = n; m->xres = modes[n].x; m->yres = modes[n].y; m->log2bpp = modes[n].bpp;
  m->xeig = modes[n].xe; m->yeig = modes[n].ye; m->ncolour = modes[n].nc; m->flags = modes[n].flags;
}

static uint32_t ncolour_for(int log2bpp) {
  static const uint32_t nc[6] = { 1, 3, 15, 255, 65535, 0xFFFFFFFFu };
  return nc[log2bpp < 0 ? 0 : log2bpp > 5 ? 5 : log2bpp];
}

/* A mode selector block: flags, x, y, log2bpp, frame rate, then (variable, value) pairs to -1. */
static err_t mode_from_selector(uint32_t a, Mode *m) {
  if ((mem_rd32(a) & 0xFF) != 1) return mkerr(0x1E6, "Bad mode selector");
  int x = (int)mem_rd32(a + 4), y = (int)mem_rd32(a + 8), b = (int)mem_rd32(a + 12);
  if (x < 8 || y < 8 || b < 0 || b > 5) return mkerr(0x1E6, "Screen mode not available");
  m->number = -1; m->xres = x; m->yres = y; m->log2bpp = b; m->xeig = 1; m->yeig = 1;
  m->ncolour = ncolour_for(b); m->flags = b == 3 ? MF_FULLPAL : 0;
  for (uint32_t p = a + 20; p < a + 20 + 8 * 32; p += 8) {
    int32_t var = (int32_t)mem_rd32(p); if (var == -1) break;
    uint32_t v = mem_rd32(p + 4);
    if (var == 0) m->flags = v; else if (var == 3) m->ncolour = v; else if (var == 4) m->xeig = (int)v; else if (var == 5) m->yeig = (int)v;
  }
  return 0;
}

err_t mode_from_spec(uint32_t spec, Mode *m) {
  if (spec == 0xFFFFFFFFu) { *m = cur_mode; return 0; }
  if (spec < 256) { mode_from_number((int)(spec & 127), m); return 0; }
  if (spec & 1) {
    /* A sprite's mode word: type in bits 27-30, dots per inch in 1-13 and 14-26 (what a sprite's size in OS units needs). */
    static const int bpp[8] = { -1, 0, 1, 2, 3, 4, 5, -1 };
    int b = bpp[spec >> 27 & 7];
    if ((spec >> 27 & 15) > 7 || b < 0) return mkerr(0x1E6, "Bad mode");
    uint32_t xd = spec >> 1 & 0x1FFF, yd = spec >> 14 & 0x1FFF;
    *m = cur_mode; m->number = -1; m->flags = 0; m->log2bpp = b;
    m->xeig = xd >= 180 ? 0 : xd >= 90 ? 1 : xd >= 45 ? 2 : 3; m->yeig = yd >= 180 ? 0 : yd >= 90 ? 1 : yd >= 45 ? 2 : 3;
    m->ncolour = b == 5 ? 0xFFFFFFFFu : b == 4 ? 65535 : (1u << (1 << b)) - 1;
    return 0;
  }
  return mode_from_selector(spec, m);
}

/* A mode string ("X640 Y480 C256 EX1 EY1", "G16", "C16M") into a selector at buf. */
static err_t mode_string(const char *s, uint32_t buf) {
  int x = 640, y = 480, b = 3, ex = 1, ey = 1, f = -1, grey = 0; uint32_t nc = 0;
  for (const char *p = s; *p;) {
    while (*p == ' ' || *p == ',') p++;
    if (!*p) break;
    char k = (char)toupper((unsigned char)*p++);
    char k2 = (k == 'E' && (toupper((unsigned char)*p) == 'X' || toupper((unsigned char)*p) == 'Y')) ? (char)toupper((unsigned char)*p++) : 0;
    long v = strtol(p, (char **)&p, 10);
    char suffix = (char)toupper((unsigned char)*p);
    if (suffix == 'K' || suffix == 'M') p++;
    switch (k) {
      case 'X': x = (int)v; break;
      case 'Y': y = (int)v; break;
      case 'F': f = (int)v; break;
      case 'E': if (k2 == 'X') ex = (int)v; else ey = (int)v; break;
      case 'C': case 'G':
        grey = k == 'G';
        if (suffix == 'M') { b = 5; nc = 0xFFFFFFFFu; }
        else if (suffix == 'K') { b = 4; nc = v == 64 ? 65535 : 65535; }
        else { b = v <= 2 ? 0 : v <= 4 ? 1 : v <= 16 ? 2 : 3; nc = (uint32_t)v - 1; }
        break;
      default: return mkerr(0x1E6, "Bad mode string");
    }
  }
  (void)grey;
  mem_wr32(buf, 1); mem_wr32(buf + 4, (uint32_t)x); mem_wr32(buf + 8, (uint32_t)y); mem_wr32(buf + 12, (uint32_t)b);
  mem_wr32(buf + 16, (uint32_t)f);
  uint32_t p = buf + 20;
  mem_wr32(p, 4); mem_wr32(p + 4, (uint32_t)ex); p += 8;
  mem_wr32(p, 5); mem_wr32(p + 4, (uint32_t)ey); p += 8;
  if (nc) { mem_wr32(p, 3); mem_wr32(p + 4, nc); p += 8; }
  if (b == 3) { mem_wr32(p, 0); mem_wr32(p + 4, MF_FULLPAL); p += 8; }
  mem_wr32(p, 0xFFFFFFFFu);
  return 0;
}

/* ------------------------------------------------------------------------------------------------ state */

Mode cur_mode;
Target tgt;
int screen_on, screen_direct;

typedef struct {
  int gx0, gy0, gx1, gy1;        /* the graphics window, pixels, y up, inclusive */
  int ox, oy;                    /* the origin, OS units */
  int px[3], py[3];              /* the last three points, OS units after the origin (0 newest) */
  uint32_t gfcol, gbcol;         /* colour numbers and tints as set by GCOL, kept to remake the pixels */
  int gftint, gbtint, tftint, tbtint;
  uint32_t tfcol, tbcol;
  uint32_t gfpix, gbpix, tfpix, tbpix;  /* the pixel values */
  int gfact, gbact;              /* GCOL actions */
  int gfpat, gbpat;              /* a pattern (an ECF given to OS_SetColour) in place of the solid colour */
  uint32_t gfrows[8], gbrows[8]; /* its eight rows, each a word of packed pixels */
  int vdu5;
} Vdu;
static Vdu v;                    /* the current target's */
static Vdu screen_vdu;           /* the screen's, kept while output goes to a sprite */

static Target screen_tgt;
static int tl, tt, tr, tb;       /* the text window, character cells, from the top left, inclusive */
static int cx, cy;               /* the text cursor */
static int cols, rows, cellw, cellh;
static int gcw = 8, gch = 8, gsw = 8, gsh = 8;     /* VDU 5 characters' size and spacing, pixels (VDU 23,17,7) */
static int glyph_vdu5;
static uint32_t pal[256], border;
static uint8_t font[256][8];
static int have_font;
/* The screen's memory: one block, since rows are read and moved across pages, mapped at SCREEN_BASE. It is as long as
 * the area in whole pages (or as an address touched past it), and grows with the area, which may move it. */
static uint8_t *screen_mem;
static uint32_t screen_cap;
/* The screen's dynamic area (2): its size, and the banks in it, RISC OS's ScreenSize apart from its start: the one
 * the VDU drivers write (OS_Byte 112) and the one shown (OS_Byte 113), each from 1. */
static uint32_t scr_area = 0x200000u;
static int drv_bank = 1, disp_bank = 1;
/* A bank: the mode's screen, as ScreenSize (mode variable 7) gives it, whether or not the screen is shown yet. */
static uint32_t bank_size(void) { return ((((uint32_t)cur_mode.xres << cur_mode.log2bpp) / 8 + 3) & ~3u) * (uint32_t)cur_mode.yres; }
static uint32_t drv_off(void) { return (uint32_t)(drv_bank - 1) * bank_size(); }
static uint32_t disp_off(void) { return (uint32_t)(disp_bank - 1) * bank_size(); }
/* Shadowing (OS_Byte 114 0, or a mode number with bit 7 set, as MODE 128+n): the new mode's VDU drivers and display
 * both in bank 2, the area grown to hold two banks. A program that draws through the driver's address with bank 1
 * shown, then shows bank 2, so shows what it has drawn. */
static void screen_fit(uint32_t need) {
  if (mem_all || need > SCREEN_MAX) need = SCREEN_MAX;
  need = (need + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
  if (screen_mem && need <= screen_cap) return;
  uint8_t *m = realloc(screen_mem, need);
  if (!m) { fprintf(stderr, "riscos: no memory for the screen\n"); exit(70); }
  memset(m + screen_cap, 0, need - screen_cap);
  if (screen_mem && m != screen_mem) mem_moved++;
  screen_mem = m; screen_cap = need;
  for (uint32_t off = 0; off < need; off += PAGE_SIZE) { mem_page[(SCREEN_BASE + off) >> PAGE_SHIFT] = m + off; mem_sync((SCREEN_BASE + off) >> PAGE_SHIFT); }
}
int screen_place(uint32_t a) { return !screen_mem ? 0 : a - SCREEN_BASE < scr_area ? 1 : 2; }
uint8_t *screen_reach(uint32_t a) {
  if (!screen_mem || a - SCREEN_BASE >= SCREEN_MAX) return 0;
  screen_fit(a - SCREEN_BASE + 1);
  return mem_page[a >> PAGE_SHIFT];
}

static int shadow_state;
static void mode_shadowed(int shadow) {
  if (!shadow && !shadow_state) return;
  uint32_t two = 2 * bank_size();
  if (two > SCREEN_MAX) return;
  if (two > scr_area) scr_area = two;
  screen_fit(scr_area);
  memset(screen_mem + bank_size(), 0, bank_size());
  drv_bank = disp_bank = 2;
  screen_tgt.base = SCREEN_BASE + drv_off();
  if (tgt.is_screen) tgt.base = screen_tgt.base;
  screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1);
}
static uint32_t dot_pattern = 0xAAAAAAAAu;
static int dot_len = 8;
static int cursor_on = 1;
static int paged;

/* Damage, in screen pixels from the top row. */
static int dx0 = 1 << 30, dy0 = 1 << 30, dx1 = -1, dy1 = -1;
static double last_present;
static uint32_t *conv; static size_t conv_size;
static int win_w, win_h;

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }

/* ------------------------------------------------------------------------------------------------ colours */

/* The 256-colour default: a GCOL number's %BBGGRR with the tint's two bits under each component. */
static uint32_t rgb256(uint32_t p) {
  uint32_t t = p & 3;
  uint32_t r = ((p >> 4 & 1) << 3) | ((p >> 2 & 1) << 2) | t;
  uint32_t g = ((p >> 6 & 1) << 3) | ((p >> 5 & 1) << 2) | t;
  uint32_t b = ((p >> 7 & 1) << 3) | ((p >> 3 & 1) << 2) | t;
  return (b * 17) << 24 | (g * 17) << 16 | (r * 17) << 8;
}
static uint32_t gcol256(uint32_t c, int tint) {
  c &= 63;
  return ((uint32_t)tint >> 6 & 3) | (c & 1) << 2 | (c >> 4 & 1) << 3 | (c >> 1 & 1) << 4 | (c >> 2 & 1) << 5 | (c >> 3 & 1) << 6 | (c >> 5 & 1) << 7;
}

uint32_t default_palette_rgb(int log2bpp, uint32_t p) {
  static const uint32_t c16[8] = { 0x00000000, 0x0000FF00, 0x00FF0000, 0x00FFFF00, 0xFF000000, 0xFF00FF00, 0xFFFF0000, 0xFFFFFF00 };
  switch (log2bpp) {
    case 0: return p & 1 ? 0xFFFFFF00u : 0;
    case 1: { static const uint32_t c4[4] = { 0, 0x0000FF00, 0x00FFFF00, 0xFFFFFF00 }; return c4[p & 3]; }
    case 2: return c16[p & 7];
    case 3: return rgb256(p & 255);
    case 4: { uint32_t r = p & 31, g = p >> 5 & 31, b = p >> 10 & 31;
      return ((b << 3 | b >> 2) << 24) | ((g << 3 | g >> 2) << 16) | ((r << 3 | r >> 2) << 8); }
    default: return (p & 0xFFFFFF) << 8;
  }
}

static uint32_t pack_true(int log2bpp, uint32_t c) {
  uint32_t r = c >> 8 & 255, g = c >> 16 & 255, b = c >> 24 & 255;
  if (log2bpp == 4) return (r >> 3) | (g >> 3) << 5 | (b >> 3) << 10;
  return r | g << 8 | b << 16;
}

uint32_t palette_rgb(uint32_t p) {
  if (cur_mode.log2bpp >= 4) return default_palette_rgb(cur_mode.log2bpp, p);
  return pal[p & 255];
}

static uint32_t target_rgb(const Target *t, uint32_t p) {
  if (t->log2bpp >= 4) return default_palette_rgb(t->log2bpp, p);
  if (t->palette) return mem_rd32(t->palette + 8 * (p & 255));
  if (t->is_screen) return pal[p & 255];
  return default_palette_rgb(t->log2bpp, p);
}

uint32_t rgb_to_pixel(const Target *t, uint32_t c) {
  if (t->is_mask) return (c >> 8 & 255) + (c >> 16 & 255) + (c >> 24 & 255) > 384 ? (t->log2bpp >= 5 ? 0xFFFFFF : (1u << (1 << t->log2bpp)) - 1) : 0;
  if (t->log2bpp >= 4) return pack_true(t->log2bpp, c);
  int n = 1 << (1 << t->log2bpp), best = 0; long bd = 0x7FFFFFFF;
  int r = (int)(c >> 8 & 255), g = (int)(c >> 16 & 255), b = (int)(c >> 24 & 255);
  for (int i = 0; i < n; i++) {
    uint32_t q = target_rgb(t, (uint32_t)i);
    long dr = r - (int)(q >> 8 & 255), dg = g - (int)(q >> 16 & 255), db = b - (int)(q >> 24 & 255);
    long d = 2 * dr * dr + 4 * dg * dg + db * db;
    if (d < bd) { bd = d; best = i; if (!d) break; }
  }
  return (uint32_t)best;
}

/* A GCOL or COLOUR number (with its tint) as a pixel value of the target. */
static uint32_t colour_pixel(uint32_t c, int tint) {
  if (tgt.is_mask) return (c & 1) ? (tgt.log2bpp >= 5 ? 0xFFFFFF : (1u << (1 << tgt.log2bpp)) - 1) : 0;
  switch (tgt.log2bpp) {
    case 0: return c & 1;
    case 1: return c & 3;
    case 2: return c & 15;
    case 3: return (tgt.is_screen && cur_mode.ncolour == 255 && !(cur_mode.flags & MF_FULLPAL)) ? c & 255 : gcol256(c, tint);
    default: return pack_true(tgt.log2bpp, rgb256(gcol256(c, tint)));
  }
}

static void write_ora_eor(void);
static void remake_colours(void) {
  v.gfpix = colour_pixel(v.gfcol, v.gftint); v.gbpix = colour_pixel(v.gbcol, v.gbtint);
  v.gfpat = v.gbpat = 0;
  v.tfpix = colour_pixel(v.tfcol, v.tftint); v.tbpix = colour_pixel(v.tbcol, v.tbtint);
  write_ora_eor();
}

static void default_colours(void) {
  uint32_t top = tgt.log2bpp >= 3 ? 63 : (uint32_t)(1 << (1 << tgt.log2bpp)) - 1;
  if (tgt.log2bpp == 2) top = 7;
  v.gfcol = v.tfcol = top; v.gbcol = v.tbcol = 0;
  v.gftint = v.tftint = tgt.log2bpp >= 3 ? 0xC0 : 0; v.gbtint = v.tbtint = 0;
  v.gfact = v.gbact = 0;
  remake_colours();
}

static void default_palette(void) {
  for (int i = 0; i < 256; i++) pal[i] = default_palette_rgb(cur_mode.log2bpp > 3 ? 3 : cur_mode.log2bpp, (uint32_t)i);
  border = 0;
}

/* ------------------------------------------------------------------------------------------------ pixels */

uint32_t pget(const Target *t, int x, int row) {
  uint32_t a = t->base + (uint32_t)row * t->linelen;
  int b = t->log2bpp;
  if (b >= 3) {
    a += (uint32_t)x << (b - 3);
    if (b == 3) return mem_rd8(a);
    if (b == 4) return (uint32_t)mem_rd8(a) | (uint32_t)mem_rd8(a + 1) << 8;
    uint8_t *p = mem_ptr(a); uint32_t w = 0; if (p) memcpy(&w, p, 4); return w;
  }
  uint32_t bit = (uint32_t)x << b;
  return (uint32_t)mem_rd8(a + (bit >> 3)) >> (bit & 7) & ((1u << (1 << b)) - 1);
}

void pset(const Target *t, int x, int row, uint32_t val) {
  uint32_t a = t->base + (uint32_t)row * t->linelen;
  int b = t->log2bpp;
  if (b >= 3) {
    a += (uint32_t)x << (b - 3);
    uint8_t *p = mem_ptr(a); if (!p) return;
    if (b == 3) *p = (uint8_t)val;
    else if (b == 4) { p[0] = (uint8_t)val; p[1] = (uint8_t)(val >> 8); }
    else memcpy(p, &val, 4);
    return;
  }
  uint32_t bit = (uint32_t)x << b, m = (1u << (1 << b)) - 1;
  uint8_t *p = mem_ptr(a + (bit >> 3)); if (!p) return;
  *p = (uint8_t)((*p & ~(m << (bit & 7))) | ((val & m) << (bit & 7)));
}

static uint32_t act(uint32_t old, uint32_t col, int action) {
  switch (action & 7) {
    case 0: return col;
    case 1: return old | col;
    case 2: return old & col;
    case 3: return old ^ col;
    case 4: return ~old;
    case 5: return old;
    case 6: return old & ~col;
    default: return old | ~col;
  }
}

static uint32_t pixmask(void) { return tgt.log2bpp >= 5 ? 0x00FFFFFFu : (1u << (1 << tgt.log2bpp)) - 1; }

/* The colour and action a plot uses: 1 foreground, 2 inverse, 3 background. */
static uint32_t pcol; static int pact;
static void choose(int k) {
  if (k == 1) { pcol = v.gfpix; pact = v.gfact; }
  else if (k == 2) { pcol = pixmask(); pact = 4; }
  else if (k == 3) { pcol = v.gbpix; pact = v.gbact; }
  else { pcol = 0; pact = 5; }
}

/* OS_ChangedBox's box (pixels, y up, inclusive), kept in its block while enabled: what was plotted since it was reset. */
static int changed_on;
void vdu_changed(int x0, int y0, int x1, int y1) {
  if (!changed_on) return;
  uint32_t b = VDU_ENTRY + 0x100;
  if (x0 < (int)mem_rd32(b + 4)) mem_wr32(b + 4, (uint32_t)x0);
  if (y0 < (int)mem_rd32(b + 8)) mem_wr32(b + 8, (uint32_t)y0);
  if (x1 > (int)mem_rd32(b + 12)) mem_wr32(b + 12, (uint32_t)x1);
  if (y1 > (int)mem_rd32(b + 16)) mem_wr32(b + 16, (uint32_t)y1);
}

static void note_damage(int x0, int y0, int x1, int y1) {
  if (changed_on) vdu_changed(x0, y0, x1, y1);
  if (!tgt.is_screen) return;
  screen_damage(x0, tgt.h - 1 - y1, x1, tgt.h - 1 - y0);
}

/* A point, pixels with y up, clipped to the graphics window. */
static void point(int x, int y) {
  if (x < v.gx0 || x > v.gx1 || y < v.gy0 || y > v.gy1) return;
  int row = tgt.h - 1 - y;
  uint32_t old = pact == 0 ? 0 : pget(&tgt, x, row);
  pset(&tgt, x, row, act(old, pcol, pact) & pixmask());
  note_damage(x, y, x, y);
}

static void hline(int x0, int x1, int y) {
  if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
  if (y < v.gy0 || y > v.gy1) return;
  if (x0 < v.gx0) x0 = v.gx0;
  if (x1 > v.gx1) x1 = v.gx1;
  if (x0 > x1) return;
  int row = tgt.h - 1 - y;
  if (pact == 0 && tgt.log2bpp == 5) {
    uint32_t a = tgt.base + (uint32_t)row * tgt.linelen + 4u * (uint32_t)x0;
    uint8_t *p = mem_ptr(a);
    if (p && ((a + 4u * (uint32_t)(x1 - x0)) >> PAGE_SHIFT) == (a >> PAGE_SHIFT)) {
      uint32_t *w = (uint32_t *)(void *)p;
      for (int x = x0; x <= x1; x++) *w++ = pcol;
      note_damage(x0, y, x1, y);
      return;
    }
  }
  if (pact == 0 && tgt.log2bpp == 3) {
    uint8_t *p = mem_ptr(tgt.base + (uint32_t)row * tgt.linelen + (uint32_t)x0);
    if (p) { memset(p, (int)pcol, (size_t)(x1 - x0 + 1)); note_damage(x0, y, x1, y); return; }
  }
  if (pact == 5) return;
  for (int x = x0; x <= x1; x++) {
    uint32_t old = pact == 0 ? 0 : pget(&tgt, x, row);
    pset(&tgt, x, row, act(old, pcol, pact) & pixmask());
  }
  note_damage(x0, y, x1, y);
}

/* ------------------------------------------------------------------------------------------------ the target */

static void vdu_reset_windows(void) {
  v.gx0 = 0; v.gy0 = 0; v.gx1 = tgt.w - 1; v.gy1 = tgt.h - 1;
  v.ox = v.oy = 0;
}

static void text_geometry(void) {
  cellw = 8; cellh = 8; gcw = gch = gsw = gsh = 8;
  if (cur_mode.flags & MF_TELETEXT) { cols = 40; rows = 25; cellw = cur_mode.xres / 40; cellh = cur_mode.yres / 25; }
  else if (cur_mode.flags & MF_GAP) { cols = cur_mode.xres / 8; rows = 25; cellh = cur_mode.yres / 25; }
  else { cols = cur_mode.xres / 8; rows = cur_mode.yres / 8; }
  if (cols < 1) cols = 1;
  if (rows < 1) rows = 1;
  tl = 0; tt = 0; tr = cols - 1; tb = rows - 1; cx = cy = 0;
}

/* The screen's OS_ChangedBox (its block's five words), kept while output goes to a sprite. */
static uint32_t screen_changed[5];
static int screen_changed_on;

/* The text window, the text cursor and the cells: part of a target's VDU state as the rest of it is. The screen's are
 * kept while output goes to a sprite, whose own are its save area's, else the whole sprite's in cells of 8 pixels. */
typedef struct { int tl, tt, tr, tb, cx, cy, cols, rows, cellw, cellh; } TextState;
static TextState screen_text;
static TextState text_now(void) { return (TextState){ tl, tt, tr, tb, cx, cy, cols, rows, cellw, cellh }; }
static int text_set(const TextState *s) {
  if (s->cols < 1 || s->rows < 1 || s->cellw < 1 || s->cellh < 1 || s->tl < 0 || s->tt < 0 || s->tl > s->tr || s->tt > s->tb
      || s->tr >= s->cols || s->tb >= s->rows) return 0;
  tl = s->tl; tt = s->tt; tr = s->tr; tb = s->tb; cols = s->cols; rows = s->rows; cellw = s->cellw; cellh = s->cellh;
  cx = s->cx < tl || s->cx > tr ? tl : s->cx; cy = s->cy < tt || s->cy > tb ? tt : s->cy;
  return 1;
}
static void text_whole(const Target *t) {
  TextState s = { 0, 0, 0, 0, 0, 0, t->w / 8 > 0 ? t->w / 8 : 1, t->h / 8 > 0 ? t->h / 8 : 1, 8, 8 };
  s.tr = s.cols - 1; s.tb = s.rows - 1;
  text_set(&s);
}

void target_screen(void) {
  if (tgt.is_screen) return;
  tgt = screen_tgt; v = screen_vdu; text_set(&screen_text);
  mem_write(VDU_ENTRY + 0x100, screen_changed, sizeof screen_changed);
  changed_on = screen_changed_on;
}

/* A sprite's VDU state (its windows, origin, cursors and colours) in a save area of OS_SpriteOp 60 and 61's R3, as
 * RISC OS's kernel keeps it: "VOTS" then the state, written when output leaves the sprite; 1 is the kernel's own. */
#define VOTS 0x53544F56u
static Vdu mos_save;
static TextState mos_text;
static int mos_saved;
void vdu_save_to(uint32_t area) {
  if (tgt.is_screen || !area) return;
  TextState t = text_now();
  if (area == 1) { mos_save = v; mos_text = t; mos_saved = 1; return; }
  uint32_t w = mem_rd32(area);
  if ((w == 0 || w == VOTS) && mem_write(area + 4, &v, sizeof v) && mem_write(area + 4 + sizeof v, &t, sizeof t)) mem_wr32(area, VOTS);
}
static int vdu_saved_in(uint32_t area) {
  if (area == 1) { if (mos_saved) { v = mos_save; text_set(&mos_text); } return mos_saved; }
  TextState t;
  if (area > 1 && mem_rd32(area) == VOTS && mem_read(&v, area + 4, sizeof v) && mem_read(&t, area + 4 + sizeof v, sizeof t)) {
    if (!text_set(&t)) text_whole(&tgt);
    return 1;
  }
  return 0;
}

/* Output goes to a sprite or its mask. With a save area that holds its state, that state again; else the defaults,
 * as RISC OS sets them for a save area of 0 or one not yet used: the whole sprite the graphics window and the text
 * window, the origin and cursors at 0, the default colours (white on black; in a mask, solid on transparent) and OS_ChangedBox disabled. */
void screen_set_target(const Target *t, uint32_t area) {
  if (tgt.is_screen) {
    screen_vdu = v; screen_text = text_now();
    mem_read(screen_changed, VDU_ENTRY + 0x100, sizeof screen_changed);
    screen_changed_on = changed_on;
  }
  tgt = *t;
  if (vdu_saved_in(area)) {
    if (v.gx1 > tgt.w - 1) v.gx1 = tgt.w - 1;
    if (v.gy1 > tgt.h - 1) v.gy1 = tgt.h - 1;
    if (v.gx0 > v.gx1 || v.gy0 > v.gy1) vdu_reset_windows();
    write_ora_eor();
    return;
  }
  vdu_reset_windows();
  text_whole(&tgt);
  for (int i = 0; i < 3; i++) v.px[i] = v.py[i] = 0;
  v.vdu5 = 0;
  default_colours();
  changed_on = 0; mem_wr32(VDU_ENTRY + 0x100, 0);
}

/* ------------------------------------------------------------------------------------------------ mode change */

static void fill_rect_pix(int x0, int y0, int x1, int y1, uint32_t col, int action);

static void screen_take(void);
static err_t set_mode(const Mode *m) {
  uint32_t linelen = ((uint32_t)m->xres << m->log2bpp) / 8;
  linelen = (linelen + 3) & ~3u;
  uint64_t size = (uint64_t)linelen * (uint64_t)m->yres;
  if (size > SCREEN_MAX || m->xres > 4096 || m->yres > 4096) return mkerr(0x1E6, "Screen mode not available");
  cur_mode = *m;
  /* The area grows to what the mode needs, as RISC OS takes it from the free pool; it never shrinks here. */
  uint32_t need = ((uint32_t)size + PAGE4K - 1) & ~(PAGE4K - 1);
  if (need > scr_area) scr_area = need;
  screen_fit(scr_area);
  memset(screen_mem, 0, (size_t)size);
  drv_bank = disp_bank = 1;
  screen_tgt.base = SCREEN_BASE; screen_tgt.w = m->xres; screen_tgt.h = m->yres; screen_tgt.log2bpp = m->log2bpp;
  screen_tgt.xeig = m->xeig; screen_tgt.yeig = m->yeig; screen_tgt.linelen = linelen; screen_tgt.ncolour = m->ncolour;
  screen_tgt.is_screen = 1; screen_tgt.is_mask = 0; screen_tgt.palette = 0;
  tgt = screen_tgt;
  default_palette();
  vdu_reset_windows();
  for (int i = 0; i < 3; i++) v.px[i] = v.py[i] = 0;
  v.vdu5 = 0;
  default_colours();
  text_geometry();
  /* The window: the mode's size in OS units, two to a canvas pixel. */
  int w = (m->xres << m->xeig) / 2, h = (m->yres << m->yeig) / 2;
  while (w > 2048 || h > 2048) { w /= 2; h /= 2; }
  if (w < 1) w = 1;
  if (h < 1) h = 1;
  win_w = w; win_h = h;
  if (screen_on) win_resize(w, h);
  screen_damage(0, 0, m->xres - 1, m->yres - 1);
  /* Service_ModeChange: ColourTrans and others forget what they knew of the old mode. */
  uint32_t keep[4]; memcpy(keep, cpu.r, sizeof keep);
  cpu.r[2] = m->number >= 0 ? (uint32_t)m->number : 28; cpu.r[3] = 0;
  service_call(0x46);
  memcpy(cpu.r, keep, sizeof keep);
  if (win_suppressed && !screen_wimp_selecting) screen_take();
  return 0;
}

/* A Wimp task whose windows OSSys shows that selects a mode of its own leaves the desktop for the whole screen, as a
 * game started from the icon bar does on RISC OS: the screen is shown in a window of its own, its keys the program's
 * (INKEY, OS_ReadC), until the task polls the Wimp again. */
int screen_taken, screen_wimp_selecting;
static void screen_take(void) {
  extern char task_name[];
  win_suppressed = 0; win_wimp_mode = 0;
  if (win_open(win_w, win_h, task_name[0] ? task_name : "RISC OS")) { win_suppressed = 1; win_wimp_mode = 1; return; }
  screen_taken = 1;
  screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1);
}
void screen_give_back(void) {
  if (!screen_taken) return;
  screen_taken = 0;
  win_close();
  win_suppressed = 1; win_wimp_mode = 1; screen_direct = 0;
}

void screen_activate(void) {
  if (screen_on) return;
  if (!screen_mem || !cur_mode.xres) { Mode m; mode_from_number(28, &m); set_mode(&m); }
  screen_on = 1;
  vdu_flush();
  char title[80]; cli_title(title, sizeof title);
  win_open(win_w, win_h, title);
  screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1);
}

/* ------------------------------------------------------------------------------------------------ presenting */

void screen_damage(int x0, int y0, int x1, int y1) {
  if (x0 < dx0) dx0 = x0;
  if (y0 < dy0) dy0 = y0;
  if (x1 > dx1) dx1 = x1;
  if (y1 > dy1) dy1 = y1;
}

void screen_present(int force) {
  if (!screen_on || !win_is_open()) { dx1 = -1; return; }
  double t = now_ms();
  if (!force && t - last_present < 16) return;
  if (screen_direct) screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1);
  if (dx1 < 0) return;
  int X = cur_mode.xres, Y = cur_mode.yres;
  if (dx0 < 0) dx0 = 0;
  if (dy0 < 0) dy0 = 0;
  if (dx1 >= X) dx1 = X - 1;
  if (dy1 >= Y) dy1 = Y - 1;
  /* The damage in canvas pixels. */
  int cx0 = (int)((int64_t)dx0 * win_w / X), cx1 = (int)(((int64_t)(dx1 + 1) * win_w + X - 1) / X);
  int cy0 = (int)((int64_t)dy0 * win_h / Y), cy1 = (int)(((int64_t)(dy1 + 1) * win_h + Y - 1) / Y);
  if (cx1 > win_w) cx1 = win_w;
  if (cy1 > win_h) cy1 = win_h;
  size_t need = (size_t)win_w * (size_t)win_h;
  if (conv_size < need) { free(conv); conv = malloc(need * 4); conv_size = need; }
  Target *s = &screen_tgt;
  uint32_t lut[256];
  if (s->log2bpp <= 3) for (int i = 0; i < 256; i++) { uint32_t c = pal[i]; lut[i] = (c >> 8 & 255) | (c >> 8 & 0xFF00) | (c >> 8 & 0xFF0000) | 0xFF000000u; }
  for (int y = cy0; y < cy1; y++) {
    int row = (int)((int64_t)y * Y / win_h);
    const uint8_t *src = screen_mem + disp_off() + (size_t)row * s->linelen;
    uint32_t *dst = conv + (size_t)y * (size_t)win_w;
    for (int x = cx0; x < cx1; x++) {
      int px = X == win_w ? x : (int)((int64_t)x * X / win_w);
      uint32_t p, c;
      switch (s->log2bpp) {
        case 5: { uint32_t w; memcpy(&w, src + 4 * px, 4); c = w | 0xFF000000u; break; }
        case 4: { p = (uint32_t)src[2 * px] | (uint32_t)src[2 * px + 1] << 8; uint32_t q = default_palette_rgb(4, p); c = (q >> 8 & 255) | (q >> 8 & 0xFF00) | (q >> 8 & 0xFF0000) | 0xFF000000u; break; }
        case 3: c = lut[src[px]]; break;
        default: { int b = s->log2bpp; uint32_t bit = (uint32_t)px << b; p = (uint32_t)src[bit >> 3] >> (bit & 7) & ((1u << (1 << b)) - 1); c = lut[p]; break; }
      }
      dst[x] = c;
    }
  }
  win_present(conv, win_w * 4, cx0, cy0, cx1 - cx0, cy1 - cy0);
  dx0 = dy0 = 1 << 30; dx1 = dy1 = -1;
  last_present = t;
}

/* ------------------------------------------------------------------------------------------------ text */

static void cell_origin(int col, int row, int *px, int *py) {
  /* Pixel coordinates (y up) of a cell's top left pixel. */
  *px = col * cellw; *py = tgt.h - 1 - row * cellh;
}

static void fill_rect_pix(int x0, int y0, int x1, int y1, uint32_t col, int action) {
  uint32_t sc = pcol; int sa = pact;
  pcol = col; pact = action;
  if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
  for (int y = y0; y <= y1; y++) hline(x0, x1, y);
  pcol = sc; pact = sa;
}

/* Fills a block of text cells with the text background, ignoring the graphics window. */
static void clear_cells(int c0, int r0, int c1, int r1) {
  int gx0 = v.gx0, gy0 = v.gy0, gx1 = v.gx1, gy1 = v.gy1;
  v.gx0 = 0; v.gy0 = 0; v.gx1 = tgt.w - 1; v.gy1 = tgt.h - 1;
  int x0, y0, x1, y1;
  cell_origin(c0, r0, &x0, &y0); cell_origin(c1, r1, &x1, &y1);
  fill_rect_pix(x0, y1 - cellh + 1, x1 + cellw - 1, y0, v.tbpix, 0);
  v.gx0 = gx0; v.gy0 = gy0; v.gx1 = gx1; v.gy1 = gy1;
}

static void scroll_text(int dir) {
  /* Moves the text window's contents up (dir 1) or down (-1) a row, clearing the row uncovered. */
  int x0 = tl * cellw, x1 = (tr + 1) * cellw - 1;
  int rtop = tt * cellh, rbot = (tb + 1) * cellh - 1;   /* rows of the target from the top */
  if (rbot >= tgt.h) rbot = tgt.h - 1;
  if (x1 >= tgt.w) x1 = tgt.w - 1;
  int full = x0 == 0 && x1 == tgt.w - 1 && tgt.is_screen;
  if (dir > 0) {
    for (int r = rtop; r + cellh <= rbot; r++) {
      if (full) memmove(screen_mem + drv_off() + (size_t)r * tgt.linelen, screen_mem + drv_off() + (size_t)(r + cellh) * tgt.linelen, tgt.linelen);
      else for (int x = x0; x <= x1; x++) pset(&tgt, x, r, pget(&tgt, x, r + cellh));
    }
    clear_cells(tl, tb, tr, tb);
  } else {
    for (int r = rbot; r - cellh >= rtop; r--) {
      if (full) memmove(screen_mem + drv_off() + (size_t)r * tgt.linelen, screen_mem + drv_off() + (size_t)(r - cellh) * tgt.linelen, tgt.linelen);
      else for (int x = x0; x <= x1; x++) pset(&tgt, x, r, pget(&tgt, x, r - cellh));
    }
    clear_cells(tl, tt, tr, tt);
  }
  note_damage(x0, tgt.h - 1 - rbot, x1, tgt.h - 1 - rtop);   /* (OS_ChangedBox too: the whole window moved) */
}

static void glyph(uint8_t c, int px, int py, int opaque, uint32_t fg, uint32_t bg, int fgact) {
  /* An 8 by 8 glyph scaled to the cell, its top left at pixel (px, py), y up. */
  const uint8_t *g = font[c];
  int cw = glyph_vdu5 ? gcw : cellw, ch = glyph_vdu5 ? gch : cellh;
  int sx = cw / 8 > 0 ? cw / 8 : 1, sy = ch / 8 > 0 ? ch / 8 : 1;
  uint32_t sc = pcol; int sa = pact;
  for (int r = 0; r < 8; r++) {
    uint8_t bits = g[r];
    for (int k = 0; k < 8; k++) {
      int on = bits >> (7 - k) & 1;
      if (!on && !opaque) continue;
      pcol = on ? fg : bg; pact = on ? fgact : 0;
      for (int yy = 0; yy < sy; yy++) for (int xx = 0; xx < sx; xx++) point(px + k * sx + xx, py - r * sy - yy);
    }
  }
  if (opaque && cellh > 8 * sy) {      /* the gap rows of a gap mode */
    pcol = bg; pact = 0;
    for (int yy = 8 * sy; yy < cellh; yy++) for (int xx = 0; xx < cellw; xx++) point(px + xx, py - yy);
  }
  pcol = sc; pact = sa;
}

static void text_newline_down(void) {
  if (cy < tb) cy++;
  else scroll_text(1);
}

void screen_char(uint8_t c) {
  if (!screen_on && tgt.is_screen) return;
  if (v.vdu5) {
    int gx0 = v.gx0; (void)gx0;
    int px = v.px[0] >> tgt.xeig, py = v.py[0] >> tgt.yeig;
    glyph_vdu5 = 1; glyph(c, px, py, 0, v.gfpix, 0, v.gfact); glyph_vdu5 = 0;
    v.px[0] += gsw << tgt.xeig;
    return;
  }
  /* Text: the cell under the cursor, then the cursor moves on, wrapping and scrolling. */
  int gx0 = v.gx0, gy0 = v.gy0, gx1 = v.gx1, gy1 = v.gy1;
  v.gx0 = 0; v.gy0 = 0; v.gx1 = tgt.w - 1; v.gy1 = tgt.h - 1;
  if (cx > tr) { cx = tl; text_newline_down(); }
  int px, py; cell_origin(cx, cy, &px, &py);
  glyph(c, px, py, 1, v.tfpix, v.tbpix, 0);
  v.gx0 = gx0; v.gy0 = gy0; v.gx1 = gx1; v.gy1 = gy1;
  cx++;
}

void screen_text_flush(void) {}
const uint8_t *screen_glyph(uint8_t c) { return font[c]; }

/* ------------------------------------------------------------------------------------------------ plotting */

static int clampi(int x, int lo, int hi) { return x < lo ? lo : x > hi ? hi : x; }

static void line(int x0, int y0, int x1, int y1, int skip_first, int skip_last, int dotted) {
  int dx = abs(x1 - x0), dy = -abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx + dy;
  int n = 0, first = 1;
  for (;;) {
    int last = x0 == x1 && y0 == y1;
    int draw = !(first && skip_first) && !(last && skip_last);
    if (dotted) { draw = draw && (dot_pattern >> (n % dot_len) & 1); n++; }
    if (draw) point(x0, y0);
    if (last) break;
    first = 0;
    int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}

/* A convex polygon in OS units, filled: each pixel row's span between the edges, sampled at the row's centre. */
static void fill_convex(const double *xs, const double *ys, int n) {
  double ymin = 1e18, ymax = -1e18;
  for (int i = 0; i < n; i++) { if (ys[i] < ymin) ymin = ys[i]; if (ys[i] > ymax) ymax = ys[i]; }
  int ye = tgt.yeig, xe = tgt.xeig;
  int r0 = (int)floor(ymin / (1 << ye)), r1 = (int)floor(ymax / (1 << ye));
  r0 = clampi(r0, v.gy0, v.gy1 + 1); r1 = clampi(r1, v.gy0 - 1, v.gy1);
  for (int r = r0; r <= r1; r++) {
    double lo = 1e18, hi = -1e18;
    /* Sample the row's whole height so thin shapes keep their rows. */
    double ya = (double)(r << ye), yb = (double)(((r + 1) << ye) - 1);
    for (int i = 0; i < n; i++) {
      double x0 = xs[i], y0 = ys[i], x1 = xs[(i + 1) % n], y1 = ys[(i + 1) % n];
      double ylo = y0 < y1 ? y0 : y1, yhi = y0 < y1 ? y1 : y0;
      if (yhi < ya || ylo > yb) continue;
      double c0 = ya > ylo ? ya : ylo, c1 = yb < yhi ? yb : yhi;
      double xa, xb;
      if (y1 == y0) { xa = x0; xb = x1; }
      else { xa = x0 + (c0 - y0) * (x1 - x0) / (y1 - y0); xb = x0 + (c1 - y0) * (x1 - x0) / (y1 - y0); }
      if (xa < lo) lo = xa;
      if (xb < lo) lo = xb;
      if (xa > hi) hi = xa;
      if (xb > hi) hi = xb;
    }
    if (lo > hi) continue;
    hline((int)floor(lo / (1 << xe)), (int)floor(hi / (1 << xe)), r);
  }
}

static void polyline(const double *xs, const double *ys, int n, int closed) {
  for (int i = 0; i + 1 < n + (closed ? 1 : 0); i++) {
    int j = (i + 1) % n;
    line((int)floor(xs[i] / (1 << tgt.xeig)), (int)floor(ys[i] / (1 << tgt.yeig)),
         (int)floor(xs[j] / (1 << tgt.xeig)), (int)floor(ys[j] / (1 << tgt.yeig)), i > 0, 0, 0);
  }
}

/* Points around an ellipse: centre (cx, cy), horizontal semi-axis a, height b, shear s; from angle t0 to t1. */
static int ellipse_points(double cxo, double cyo, double a, double b, double s, double t0, double t1, double *xs, double *ys, int max) {
  double size = fabs(a) + fabs(b) + fabs(s);
  int n = (int)(size / (1 << (tgt.xeig < tgt.yeig ? tgt.xeig : tgt.yeig)) * fabs(t1 - t0) / 2);
  if (n < 12) n = 12;
  if (n > max - 2) n = max - 2;
  for (int i = 0; i <= n; i++) {
    double t = t0 + (t1 - t0) * i / n;
    xs[i] = cxo + a * cos(t) + s * sin(t);
    ys[i] = cyo + b * sin(t);
  }
  return n + 1;
}

static void ellipse_fill(double cxo, double cyo, double a, double b, double s) {
  /* Row by row: at height y the ellipse spans cx + s*k +/- a*sqrt(1-k^2), k = (y-cy)/b. */
  int ye = tgt.yeig, xe = tgt.xeig;
  if (b < 0) { b = -b; s = -s; }
  if (b < 1) { hline((int)floor((cxo - fabs(a)) / (1 << xe)), (int)floor((cxo + fabs(a)) / (1 << xe)), (int)floor(cyo / (1 << ye))); return; }
  int r0 = (int)floor((cyo - b) / (1 << ye)), r1 = (int)floor((cyo + b) / (1 << ye));
  for (int r = clampi(r0, v.gy0, v.gy1 + 1); r <= clampi(r1, v.gy0 - 1, v.gy1); r++) {
    double y = (double)(r << ye) + ((1 << ye) - 1) / 2.0, k = (y - cyo) / b;
    if (k < -1) k = -1;
    if (k > 1) k = 1;
    double w = fabs(a) * sqrt(1 - k * k), m = cxo + s * k;
    hline((int)floor((m - w) / (1 << xe) + 0.5), (int)floor((m + w) / (1 << xe) + 0.5) - (w > 0 ? 0 : 0), r);
  }
}

static int is_bg(int x, int y) { return pget(&tgt, x, tgt.h - 1 - y) == v.gbpix; }
static int is_fg(int x, int y) { return pget(&tgt, x, tgt.h - 1 - y) == v.gfpix; }

static void flood(int x, int y, int to_fg) {
  /* Fills the region of background (or of anything but the foreground) around a point, row by row. */
  if (x < v.gx0 || x > v.gx1 || y < v.gy0 || y > v.gy1) return;
  int (*inside)(int, int) = to_fg ? 0 : is_bg;
  #define IN(X, Y) (to_fg ? !is_fg(X, Y) : inside(X, Y))
  if (!IN(x, y)) return;
  if (to_fg && pcol == v.gfpix && pact == 0) { /* filling with the boundary colour: the usual case */ }
  int cap = 1 << 16, n = 0;
  int *st = malloc(sizeof(int) * 2 * (size_t)cap);
  uint8_t *seen = calloc((size_t)tgt.w * (size_t)tgt.h / 8 + 1, 1);
  #define SEEN(X, Y) (seen[((size_t)(Y) * (size_t)tgt.w + (size_t)(X)) >> 3] >> (((size_t)(Y) * (size_t)tgt.w + (size_t)(X)) & 7) & 1)
  #define MARK(X, Y) (seen[((size_t)(Y) * (size_t)tgt.w + (size_t)(X)) >> 3] |= (uint8_t)(1 << (((size_t)(Y) * (size_t)tgt.w + (size_t)(X)) & 7)))
  st[n++] = x; st[n++] = y;
  while (n) {
    int yy = st[--n], xx = st[--n];
    if (SEEN(xx, yy) || !IN(xx, yy)) continue;
    int l = xx, r = xx;
    while (l > v.gx0 && !SEEN(l - 1, yy) && IN(l - 1, yy)) l--;
    while (r < v.gx1 && !SEEN(r + 1, yy) && IN(r + 1, yy)) r++;
    for (int k = l; k <= r; k++) MARK(k, yy);
    hline(l, r, yy);
    for (int dy = -1; dy <= 1; dy += 2) {
      int ny = yy + dy;
      if (ny < v.gy0 || ny > v.gy1) continue;
      for (int k = l; k <= r; k++) {
        if (!SEEN(k, ny) && IN(k, ny) && (k == l || SEEN(k - 1, ny) || !IN(k - 1, ny))) {
          if (n + 2 > 2 * cap) { cap *= 2; st = realloc(st, sizeof(int) * 2 * (size_t)cap); }
          st[n++] = k; st[n++] = ny;
        }
      }
    }
  }
  free(st); free(seen);
  #undef IN
  #undef SEEN
  #undef MARK
}

static void block_copy(int move) {
  /* The rectangle between the two points before last goes to the newest point (its bottom left). */
  int ax = v.px[2] >> tgt.xeig, ay = v.py[2] >> tgt.yeig, bx = v.px[1] >> tgt.xeig, by = v.py[1] >> tgt.yeig;
  if (ax > bx) { int t = ax; ax = bx; bx = t; }
  if (ay > by) { int t = ay; ay = by; by = t; }
  int dxp = v.px[0] >> tgt.xeig, dyp = v.py[0] >> tgt.yeig;
  int w = bx - ax + 1, h = by - ay + 1;
  if (w <= 0 || h <= 0) return;
  uint32_t *buf = malloc(sizeof(uint32_t) * (size_t)w * (size_t)h);
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
    int sx = ax + x, sy = ay + y;
    buf[(size_t)y * (size_t)w + (size_t)x] = (sx >= 0 && sx < tgt.w && sy >= 0 && sy < tgt.h) ? pget(&tgt, sx, tgt.h - 1 - sy) : v.gbpix;
  }
  if (move) fill_rect_pix(ax, ay, bx, by, v.gbpix, 0);
  uint32_t sc = pcol; int sa = pact; pact = 0;
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { pcol = buf[(size_t)y * (size_t)w + (size_t)x]; point(dxp + x, dyp + y); }
  pcol = sc; pact = sa;
  free(buf);
}

static double angle_of(double x, double y) { double a = atan2(y, x); return a < 0 ? a + 2 * M_PI : a; }

void plot(int code, int x, int y) {
  if (!screen_on && tgt.is_screen) screen_activate();
  int k = code & 3, grp = code & ~7;
  int X, Y;
  if (code & 4) { X = x + v.ox; Y = y + v.oy; } else { X = v.px[0] + x; Y = v.py[0] + y; }
  v.px[2] = v.px[1]; v.py[2] = v.py[1]; v.px[1] = v.px[0]; v.py[1] = v.py[0]; v.px[0] = X; v.py[0] = Y;
  if (k == 0 && grp != 184) return;          /* a move */
  choose(k);
  int xe = tgt.xeig, ye = tgt.yeig;
  int x0 = v.px[1] >> xe, y0 = v.py[1] >> ye, x1 = X >> xe, y1 = Y >> ye;
  static double xs[4100], ys[4100];
  switch (grp) {
    case 0: case 8: case 16: case 24: case 32: case 40: case 48: case 56: {
      int dotted = grp & 16, skip_last = grp & 8, skip_first = grp & 32;
      line(x0, y0, x1, y1, skip_first, skip_last, dotted);
      break;
    }
    case 64: point(x1, y1); break;
    case 72: case 104: {                               /* fill left and right: to non-background, or to the foreground */
      if (x1 < v.gx0 || x1 > v.gx1 || y1 < v.gy0 || y1 > v.gy1) break;
      int to_fg = grp == 104;
      #define STOP(xx) (to_fg ? is_fg(xx, y1) : !is_bg(xx, y1))
      if (STOP(x1)) break;
      int l = x1, r = x1;
      while (l > v.gx0 && !STOP(l - 1)) l--;
      while (r < v.gx1 && !STOP(r + 1)) r++;
      hline(l, r, y1);
      v.px[0] = r << xe;                               /* the cursor goes to the right end, as RISC OS does */
      break;
    }
    case 88: case 120: {                               /* fill right: to background, or to non-foreground */
      if (x1 < v.gx0 || x1 > v.gx1 || y1 < v.gy0 || y1 > v.gy1) break;
      int to_bg = grp == 88;
      #define STOP2(xx) (to_bg ? is_bg(xx, y1) : !is_fg(xx, y1))
      if (STOP2(x1)) break;
      int r = x1;
      while (r < v.gx1 && !STOP2(r + 1)) r++;
      hline(x1, r, y1);
      v.px[0] = r << xe;
      break;
    }
    case 80: { double px3[3] = { v.px[2], v.px[1], X }, py3[3] = { v.py[2], v.py[1], Y }; fill_convex(px3, py3, 3); break; }
    case 96: {
      int ax = x0 < x1 ? x0 : x1, bx = x0 < x1 ? x1 : x0, ay = y0 < y1 ? y0 : y1, by = y0 < y1 ? y1 : y0;
      for (int yy = ay; yy <= by; yy++) hline(ax, bx, yy);
      break;
    }
    case 112: {
      double px4[4] = { v.px[2], v.px[1], X, v.px[2] + X - v.px[1] }, py4[4] = { v.py[2], v.py[1], Y, v.py[2] + Y - v.py[1] };
      fill_convex(px4, py4, 4);
      break;
    }
    case 128: case 136: flood(x1, y1, grp == 136); break;
    case 144: case 152: {                              /* circle outline, fill: centre the point before */
      double r = hypot((double)(X - v.px[1]), (double)(Y - v.py[1]));
      if (grp == 152) ellipse_fill(v.px[1], v.py[1], r, r, 0);
      else { int n = ellipse_points(v.px[1], v.py[1], r, r, 0, 0, 2 * M_PI, xs, ys, 4096); polyline(xs, ys, n, 1); }
      break;
    }
    case 160: case 168: case 176: {                    /* arc, segment, sector: centre, start, end */
      double ccx = v.px[2], ccy = v.py[2];
      double r = hypot(v.px[1] - ccx, v.py[1] - ccy);
      double a0 = angle_of(v.px[1] - ccx, v.py[1] - ccy), a1 = angle_of(X - ccx, Y - ccy);
      if (a1 <= a0) a1 += 2 * M_PI;
      int n = ellipse_points(ccx, ccy, r, r, 0, a0, a1, xs, ys, 4000);
      if (grp == 160) polyline(xs, ys, n, 0);
      else if (grp == 168) fill_convex(xs, ys, n);
      else {
        /* A sector may be more than a half: fill it as two halves, each convex. */
        int mid = n / 2;
        static double hx[2100], hy[2100];
        int m = 0; hx[m] = ccx; hy[m] = ccy; m++;
        for (int i = 0; i <= mid; i++) { hx[m] = xs[i]; hy[m] = ys[i]; m++; }
        fill_convex(hx, hy, m);
        m = 0; hx[m] = ccx; hy[m] = ccy; m++;
        for (int i = mid; i < n; i++) { hx[m] = xs[i]; hy[m] = ys[i]; m++; }
        fill_convex(hx, hy, m);
      }
      v.px[0] = X; v.py[0] = Y;
      break;
    }
    case 184: if (k) block_copy(k == 1); break;
    case 192: case 200: {                              /* ellipse: centre, end of the horizontal axis, top */
      double ccx = v.px[2], ccy = v.py[2], a = v.px[1] - ccx, s = X - ccx, b = Y - ccy;
      if (grp == 200) ellipse_fill(ccx, ccy, a, b, s);
      else { int n = ellipse_points(ccx, ccy, a, b, s, 0, 2 * M_PI, xs, ys, 4096); polyline(xs, ys, n, 1); }
      break;
    }
    case 232: case 240: {                              /* sprites: the selected one, at the point */
      uint32_t sp = sprite_selected();
      if (sp) sprite_plot_at(0, sp, X, Y, k == 1 ? v.gfact : k == 3 ? v.gbact : 0, 0, 0, grp == 240);
      break;
    }
    default: break;
  }
  (void)clampi;
}

void vdu_cursor(int *x, int *y) { *x = v.px[0]; *y = v.py[0]; }
void vdu_origin(int *x, int *y) { *x = v.ox; *y = v.oy; }
void vdu_last_two(int *x0, int *y0, int *x1, int *y1) { *x0 = v.px[1]; *y0 = v.py[1]; *x1 = v.px[0]; *y1 = v.py[0]; }
void vdu_gwindow(int *x0, int *y0, int *x1, int *y1) { *x0 = v.gx0; *y0 = v.gy0; *x1 = v.gx1; *y1 = v.gy1; }
void vdu_set_gwindow(int x0, int y0, int x1, int y1, int ox, int oy) { v.gx0 = x0; v.gy0 = y0; v.gx1 = x1; v.gy1 = y1; v.ox = ox; v.oy = oy; }
uint32_t vdu_fg(void) { return v.gfpix; }

/* ------------------------------------------------------------------------------------------------ VDU codes */

int screen_wants(uint8_t code) { return code == 22 || code == 25 || code == 16; }

static void set_text_window(int l, int b, int r, int t) {
  if (l > r || t > b || r >= cols || b >= rows) return;
  tl = l; tb = b; tr = r; tt = t;
  cx = tl; cy = tt;
}

static void set_graphics_window(int l, int b, int r, int t) {
  int x0 = (l + v.ox) >> tgt.xeig, y0 = (b + v.oy) >> tgt.yeig, x1 = (r + v.ox) >> tgt.xeig, y1 = (t + v.oy) >> tgt.yeig;
  if (x0 > x1 || y0 > y1 || x0 < 0 || y0 < 0 || x1 >= tgt.w || y1 >= tgt.h) return;
  v.gx0 = x0; v.gy0 = y0; v.gx1 = x1; v.gy1 = y1;
}

static int s16(const uint8_t *q) { return (int16_t)(q[0] | q[1] << 8); }

static void vdu23(const uint8_t *q) {
  uint8_t n = q[0];
  if (n >= 32) { memcpy(font[n], q + 1, 8); return; }
  switch (n) {
    case 1: cursor_on = q[1] != 0; break;
    case 6: dot_pattern = 0; for (int i = 0; i < 8; i++) dot_pattern |= (uint32_t)q[1 + i] << (8 * (i & 3)); dot_len = 32; break;
    case 7: {                                    /* scroll: q[1] 0 text window else screen, q[2] direction */
      if (q[2] == 2 || q[2] == 0) scroll_text(q[2] == 2 ? 1 : -1);
      else if (q[2] == 3) scroll_text(-1);
      break;
    }
    case 17: {
      int what = q[1];
      if (what <= 3) {
        int t = q[2] & 0xC0;
        if (what == 0) v.tftint = t; else if (what == 1) v.tbtint = t; else if (what == 2) v.gftint = t; else v.gbtint = t;
        remake_colours();
      } else if (what == 7) {                    /* characters' size (bit 1) and spacing (bit 2) for VDU 5, in pixels */
        int fl = q[2], x = q[3] | q[4] << 8, y = q[5] | q[6] << 8;
        if (x < 1 || y < 1) break;
        if (fl & 2) { gcw = x; gch = y; }
        if (fl & 4) { gsw = x; gsh = y; }
      } else if (what == 5) {                    /* swap the text colours */
        uint32_t c = v.tfcol; v.tfcol = v.tbcol; v.tbcol = c; int t = v.tftint; v.tftint = v.tbtint; v.tbtint = t; remake_colours();
      }
      break;
    }
    default: break;                              /* ECFs, the cursor's shape, flashing: accepted */
  }
}

void screen_control(uint8_t code, const uint8_t *q) {
  if (screen_wants(code) && !screen_on && code != 25) {
    if (code == 22) { Mode m; mode_from_number(q[0] & 127, &m); if (!set_mode(&m)) mode_shadowed(q[0] & 128); }
    screen_activate();
    if (code == 22) return;
  }
  int live = screen_on || !tgt.is_screen;
  switch (code) {
    case 4: v.vdu5 = 0; break;
    case 5: v.vdu5 = 1; break;
    case 8:
      if (!live) break;
      if (v.vdu5) v.px[0] -= gsw << tgt.xeig;
      else if (cx > tl) cx--; else { cx = tr; if (cy > tt) cy--; else scroll_text(-1); }
      break;
    case 9:
      if (!live) break;
      if (v.vdu5) v.px[0] += gsw << tgt.xeig;
      else { cx++; if (cx > tr) { cx = tl; text_newline_down(); } }
      break;
    case 10:
      if (!live) break;
      if (v.vdu5) v.py[0] -= gsh << tgt.yeig; else text_newline_down();
      break;
    case 11:
      if (!live) break;
      if (v.vdu5) v.py[0] += gsh << tgt.yeig; else if (cy > tt) cy--; else scroll_text(-1);
      break;
    case 12:
      if (!live) break;
      if (v.vdu5) { choose(3); for (int y = v.gy0; y <= v.gy1; y++) hline(v.gx0, v.gx1, y); v.px[0] = v.gx0 << tgt.xeig; v.py[0] = ((v.gy1 + 1) << tgt.yeig) - 1; }
      else { clear_cells(tl, tt, tr, tb); cx = tl; cy = tt; }
      break;
    case 13:
      if (!live) break;
      if (v.vdu5) v.px[0] = v.gx0 << tgt.xeig; else cx = tl;
      break;
    case 14: paged = 1; break;
    case 15: paged = 0; break;
    case 16: if (live) { choose(3); for (int y = v.gy0; y <= v.gy1; y++) hline(v.gx0, v.gx1, y); } break;
    case 17: {
      uint32_t c = q[0];
      if (c & 128) { v.tbcol = c & 127; } else v.tfcol = c;
      if (tgt.log2bpp >= 3) { if (c & 128) v.tbcol = c & 63; else v.tfcol = c & 63; }
      remake_colours();
      break;
    }
    case 18: {
      int a = q[0]; uint32_t c = q[1];
      if (c & 128) { v.gbcol = c & 127; v.gbact = a & 7; } else { v.gfcol = c; v.gfact = a & 7; }
      if (tgt.log2bpp >= 3) { if (c & 128) v.gbcol = c & 63; else v.gfcol = c & 63; }
      remake_colours();
      break;
    }
    case 19: {
      int l = q[0], p = q[1];
      uint32_t rgb = (uint32_t)q[2] << 8 | (uint32_t)q[3] << 16 | (uint32_t)q[4] << 24;
      if (p == 16) pal[l & 255] = rgb;
      else if (p == 24) border = rgb;
      else if (p < 16) pal[l & 255] = default_palette_rgb(cur_mode.log2bpp > 3 ? 3 : cur_mode.log2bpp, (uint32_t)p);
      if (screen_on) screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1);
      break;
    }
    case 20: default_colours(); if (tgt.is_screen) default_palette(); if (screen_on) screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1); break;
    case 22: { Mode m; mode_from_number(q[0] & 127, &m); target_screen(); if (!set_mode(&m)) mode_shadowed(q[0] & 128); break; }
    case 23: vdu23(q); break;
    case 24: set_graphics_window(s16(q), s16(q + 2), s16(q + 4), s16(q + 6)); break;
    case 25: plot(q[0], s16(q + 1), s16(q + 3)); break;
    case 26: vdu_reset_windows(); tl = 0; tt = 0; tr = cols - 1; tb = rows - 1; cx = cy = 0; break;
    case 28: set_text_window(q[0], q[1], q[2], q[3]); break;
    case 29: v.ox = s16(q); v.oy = s16(q + 2); break;
    case 30: if (v.vdu5) { v.px[0] = v.gx0 << tgt.xeig; v.py[0] = ((v.gy1 + 1) << tgt.yeig) - 1; } else { cx = tl; cy = tt; } break;
    case 31: { int x = tl + q[0], y = tt + q[1]; if (x <= tr && y <= tb) { cx = x; cy = y; } break; }
    case 127:
      if (!live) break;
      if (v.vdu5) { v.px[0] -= cellw << tgt.xeig; int px = v.px[0] >> tgt.xeig, py = v.py[0] >> tgt.yeig; choose(3); for (int y = 0; y < cellh; y++) hline(px, px + cellw - 1, py - y); }
      else { if (cx > tl) cx--; else if (cy > tt) { cy--; cx = tr; } clear_cells(cx, cy, cx, cy); }
      break;
    default: break;
  }
}

/* ------------------------------------------------------------------------------------------------ variables */

err_t mode_variable(uint32_t spec, uint32_t var, uint32_t *out) {
  Mode m; err_t e = mode_from_spec(spec, &m); if (e) return e;
  int c = m.xres / 8, r = (m.flags & MF_GAP) ? 25 : m.yres / 8;
  if (m.flags & MF_TELETEXT) { c = 40; r = 25; }
  uint32_t ll = (((uint32_t)m.xres << m.log2bpp) / 8 + 3) & ~3u;
  if (spec == 0xFFFFFFFFu && !tgt.is_screen) {
    /* Output to a sprite: its size and depth. */
    m.xres = tgt.w; m.yres = tgt.h; m.log2bpp = tgt.log2bpp; m.xeig = tgt.xeig; m.yeig = tgt.yeig; ll = tgt.linelen; m.ncolour = tgt.ncolour;
  }
  switch (var) {
    case 0: *out = m.flags; return 0;
    case 1: *out = (uint32_t)c - 1; return 0;
    case 2: *out = (uint32_t)r - 1; return 0;
    case 3: *out = m.ncolour; return 0;
    case 4: *out = (uint32_t)m.xeig; return 0;
    case 5: *out = (uint32_t)m.yeig; return 0;
    case 6: *out = ll; return 0;
    case 7: *out = ll * (uint32_t)m.yres; return 0;
    case 8: *out = 0; return 0;
    case 9: case 10: *out = (uint32_t)m.log2bpp; return 0;
    case 11: *out = (uint32_t)m.xres - 1; return 0;
    case 12: *out = (uint32_t)m.yres - 1; return 0;
    default: return mkerr(0x1E6, "Bad mode variable");
  }
}

static uint32_t vdu_variable(uint32_t n) {
  uint32_t val = 0;
  if (n < 13) { mode_variable(0xFFFFFFFFu, n, &val); return val; }
  switch (n) {
    case 128: return (uint32_t)v.gx0;
    case 129: return (uint32_t)v.gy0;
    case 130: return (uint32_t)v.gx1;
    case 131: return (uint32_t)v.gy1;
    case 132: return (uint32_t)tl;
    case 133: return (uint32_t)tb;
    case 134: return (uint32_t)tr;
    case 135: return (uint32_t)tt;
    case 136: return (uint32_t)v.ox;
    case 137: return (uint32_t)v.oy;
    case 138: return (uint32_t)(v.px[0] - v.ox);
    case 139: return (uint32_t)(v.py[0] - v.oy);
    case 140: return (uint32_t)(v.px[2] >> tgt.xeig);
    case 141: return (uint32_t)(v.py[2] >> tgt.yeig);
    case 142: return (uint32_t)(v.px[1] >> tgt.xeig);
    case 143: return (uint32_t)(v.py[1] >> tgt.yeig);
    case 144: return (uint32_t)(v.px[0] >> tgt.xeig);
    case 145: return (uint32_t)(v.py[0] >> tgt.yeig);
    case 146: return (uint32_t)(v.px[0] >> tgt.xeig);
    case 147: return (uint32_t)(v.py[0] >> tgt.yeig);
    case 148: case 149:
      /* A module starting that notes where the screen is (ArtWorks's GDraw) has the memory made but no window opened:
       * that waits for something drawn. */
      if (tgt.is_screen && !screen_on && modules_starting) {
        if (!screen_mem || !cur_mode.xres) { Mode m; mode_from_number(28, &m); set_mode(&m); }
        return SCREEN_BASE + (n == 148 ? drv_off() : disp_off());
      }
      if (tgt.is_screen) { if (!screen_on) screen_activate(); screen_direct = 1; return SCREEN_BASE + (n == 148 ? drv_off() : disp_off()); }
      return n == 148 ? tgt.base : SCREEN_BASE + disp_off();
    case 150: return scr_area;
    case 151: return (uint32_t)v.gfact;
    case 152: return (uint32_t)v.gbact;
    case 153: return v.gfpix;
    case 154: return v.gbpix;
    case 155: return v.tfpix;
    case 156: return v.tbpix;
    case 157: return (uint32_t)v.gftint;
    case 158: return (uint32_t)v.gbtint;
    case 159: return (uint32_t)v.tftint;
    case 160: return (uint32_t)v.tbtint;
    case 161: return 53;
    case 162: return (uint32_t)gcw;
    case 163: return (uint32_t)gch;
    case 164: return (uint32_t)gsw;
    case 165: return (uint32_t)gsh;
    case 166: return VDU_ENTRY;
    case 167: case 168: case 169: case 170: return 8;
    case 171: return VDU_ENTRY + 0x40;
    case 172: return 24000;
    case 256: return (uint32_t)tgt.w - 1;
    case 257: return (uint32_t)tgt.h - 1;
    default: return 0;
  }
}

/* The colour block GcolOraEorAddr points at: (OR, EOR) pairs for eight rows of the foreground's and the
 * background's pattern, as the kernel keeps them (solid colours only: no ECFs). Kept current at every change of
 * colour, as the kernel keeps it: Draw reads the block's address once and the block at each fill. */
static void write_ora_eor(void) {
  uint32_t a = VDU_ENTRY + 0x40;
  uint32_t fill = 0, bits = 1u << tgt.log2bpp;
  for (int s = 0; s < 2; s++) {
    uint32_t col = s ? v.gbpix : v.gfpix; int ac = s ? v.gbact : v.gfact;
    const uint32_t *pat = (s ? v.gbpat : v.gfpat) ? (s ? v.gbrows : v.gfrows) : 0;
    for (int r = 0; r < 8; r++) {
      fill = 0;
      if (pat) fill = pat[r];
      else for (uint32_t b = 0; b < 32; b += bits) fill |= (col & pixmask()) << b;
      uint32_t ora, eor;
      switch (ac & 7) { case 0: ora = 0xFFFFFFFFu; eor = ~fill; break; case 1: ora = fill; eor = 0; break; case 2: ora = ~fill; eor = ~fill; break;
        case 3: ora = 0; eor = fill; break; case 4: ora = 0; eor = 0xFFFFFFFFu; break; case 5: ora = 0; eor = 0; break;
        case 6: ora = fill; eor = fill; break; default: ora = ~fill; eor = 0; break; }
      mem_wr32(a + (uint32_t)(s * 64 + r * 8), ora); mem_wr32(a + (uint32_t)(s * 64 + r * 8 + 4), eor);
    }
  }
}

/* The kernel's exported horizontal line (VDU variable HLineAddr): R0, R2 the ends, R1 the row, both in pixels;
 * R3 0 none, 1 foreground, 2 invert, 3 background, or the address of eight (OR, EOR) pairs, one a row. */
static void exported_hline(void) {
  int x0 = (int)cpu.r[0], x1 = (int)cpu.r[2], y = (int)cpu.r[1];
  uint32_t r3 = cpu.r[3];
  if (r3 < 4) { choose((int)r3); hline(x0, x1, y); return; }
  if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
  if (y < v.gy0 || y > v.gy1) return;
  if (x0 < v.gx0) x0 = v.gx0;
  if (x1 > v.gx1) x1 = v.gx1;
  uint32_t ora = mem_rd32(r3 + 8u * (uint32_t)(y & 7)), eor = mem_rd32(r3 + 8u * (uint32_t)(y & 7) + 4);
  int row = tgt.h - 1 - y, b = tgt.log2bpp;
  for (int x = x0; x <= x1; x++) {
    uint32_t shift = b >= 5 ? 0 : ((uint32_t)x << b) & 31, m = pixmask();
    uint32_t o = (ora >> shift) & m, e = (eor >> shift) & m;
    pset(&tgt, x, row, ((pget(&tgt, x, row) | o) ^ e) & m);
  }
  note_damage(x0, y, x1, y);
}

/* OS_ScreenMode 2, as RISC OS 5's ScreenModes answers it from its mode file: an entry for each resolution and depth
 * the screen can show. R2 the entries to pass over; R6 a block (0 to count), R7 its size; on exit R1 0 (claimed), R2
 * past the last given, R6 past it, R7 what is left (with R6 0, less what the whole list needs); with none left to
 * give, R2 0, which callers take as the end (one at a time, asking from 0 up), and R1 Service_EnumerateScreenModes,
 * unclaimed. Each entry is
 * format 0: its size, flags 1, x and y in pixels, log2 of the bits a pixel, the frame rate, a name (empty). */
static void enumerate_modes(void) {
  static const short res[][2] = { {320,200}, {320,240}, {320,256}, {640,200}, {640,256}, {640,400}, {640,480}, {640,512},
    {800,600}, {1024,768}, {1152,864}, {1280,720}, {1280,960}, {1280,1024}, {1600,1200}, {1920,1080}, {2560,1440} };
  uint32_t skip = cpu.r[2], at = cpu.r[6], left = cpu.r[7], index = 0;
  for (unsigned r = 0; r < sizeof res / sizeof res[0]; r++)
    for (int b = 5; b >= 0; b--) {
      if ((uint64_t)res[r][0] * res[r][1] << b >> 3 > SCREEN_MAX) continue;
      if (index++ < skip) continue;
      if (at) {
        if (left < 28) { index--; goto done; }
        uint32_t e[7] = { 28, 1, (uint32_t)res[r][0], (uint32_t)res[r][1], (uint32_t)b, 60, 0 };
        for (int i = 0; i < 7; i++) mem_wr32(at + 4u * (uint32_t)i, e[i]);
        at += 28;
      }
      left -= 28;
    }
done:
  if (index <= skip) { cpu.r[1] = 0x8D; cpu.r[2] = 0; return; }   /* none left: R2 0, the service unclaimed (the end) */
  cpu.r[1] = 0; cpu.r[2] = index; cpu.r[6] = at; cpu.r[7] = left;
}

/* ------------------------------------------------------------------------------------------------ SWIs */

err_t swi_screen(uint32_t n) {
  switch (n) {
    case 0x45: plot((int)(cpu.r[0] & 255), (int32_t)cpu.r[1], (int32_t)cpu.r[2]); return 0;     /* OS_Plot */
    case 0x31: {                                                                                  /* OS_ReadVduVariables */
      for (uint32_t in = cpu.r[0], out = cpu.r[1];; in += 4, out += 4) {
        uint32_t var = mem_rd32(in);
        if (var == 0xFFFFFFFFu) break;
        uint32_t val = vdu_variable(var);
        if (!screen_on && tgt.is_screen) {
          if (var == 1 || var == 134) val = (uint32_t)vdu_cols() - 1;
          if (var == 2 || var == 133) val = (uint32_t)vdu_rows() - 1;
        }
        if (var == 171) write_ora_eor();
        mem_wr32(out, val);
      }
      return 0;
    }
    case 0x35: {                                                                                  /* OS_ReadModeVariable */
      uint32_t val; err_t e = mode_variable(cpu.r[0], cpu.r[1], &val);
      if (e) { cpu.cpsr |= PSR_C; return 0; }
      if (!screen_on && tgt.is_screen && cpu.r[0] == 0xFFFFFFFFu) {
        if (cpu.r[1] == 1) val = (uint32_t)vdu_cols() - 1;
        if (cpu.r[1] == 2) val = (uint32_t)vdu_rows() - 1;
      }
      cpu.r[2] = val; cpu.cpsr &= ~PSR_C; return 0;
    }
    case 0x32: {                                                                                  /* OS_ReadPoint */
      int x = ((int32_t)cpu.r[0] + v.ox) >> tgt.xeig, y = ((int32_t)cpu.r[1] + v.oy) >> tgt.yeig;
      if (x < 0 || y < 0 || x >= tgt.w || y >= tgt.h) { cpu.r[2] = 0; cpu.r[3] = 0; cpu.r[4] = 0xFFFFFFFFu; return 0; }
      uint32_t p = pget(&tgt, x, tgt.h - 1 - y);
      if (tgt.log2bpp == 3) {
        /* Back to a GCOL number and tint. */
        uint32_t c = (p >> 2 & 1) | (p >> 4 & 1) << 1 | (p >> 5 & 1) << 2 | (p >> 6 & 1) << 3 | (p >> 3 & 1) << 4 | (p >> 7 & 1) << 5;
        cpu.r[2] = c; cpu.r[3] = (p & 3) << 6;
      } else { cpu.r[2] = p; cpu.r[3] = 0; }
      cpu.r[4] = 0; return 0;
    }
    case 0x2F: {                                                                                  /* OS_ReadPalette */
      uint32_t l = cpu.r[0], type = cpu.r[1], c;
      if (type == 24) c = border;
      else if (type == 25) c = l == 1 ? 0x00FFFF00u : l == 2 ? 0x0000FF00u : 0xFFFF0000u;
      else c = cur_mode.log2bpp >= 4 ? default_palette_rgb(3, l) : pal[l & 255];
      cpu.r[2] = c | 0x10; cpu.r[3] = c | 0x10; return 0;
    }
    case 0x61: {                                                                                  /* OS_SetColour */
      uint32_t f = cpu.r[0];
      if (f & 0x80) {                                                                             /* read */
        int bg = (f & 0x10) != 0, text = (f & 0x40) != 0;
        cpu.r[0] = (uint32_t)(text ? 0 : bg ? v.gbact : v.gfact) | (f & 0x50);
        cpu.r[1] = text ? (bg ? v.tbpix : v.tfpix) : (bg ? v.gbpix : v.gfpix);
        return 0;
      }
      uint32_t pix = cpu.r[1] & pixmask();
      uint32_t rows[8]; int pat = (f & 0x20) != 0;
      if (pat) {
        /* Bit 5: R1 points to a pattern of eight words, one a row (ColourTrans's dithering in palette modes). Our
         * own plotting takes its first pixel; the colour block that Draw fills from takes the whole pattern. */
        for (int r = 0; r < 8; r++) rows[r] = mem_rd32(cpu.r[1] + 4u * (uint32_t)r);
        pix = rows[0] & pixmask();
      }
      if (f & 0x40) { if (f & 0x10) v.tbpix = pix; else v.tfpix = pix; return 0; }
      if (f & 0x10) { v.gbpix = pix; v.gbact = (int)(f & 7); v.gbpat = pat; if (pat) memcpy(v.gbrows, rows, sizeof rows); }
      else { v.gfpix = pix; v.gfact = (int)(f & 7); v.gfpat = pat; if (pat) memcpy(v.gfrows, rows, sizeof rows); }
      write_ora_eor();
      return 0;
    }
    case 0x65: {                                                                                  /* OS_ScreenMode */
      switch (cpu.r[0]) {
        case 0: { Mode m; err_t e = mode_from_spec(cpu.r[1], &m); if (e) return e; target_screen(); e = set_mode(&m); if (e) return e; screen_activate(); return 0; }
        case 1: cpu.r[1] = cur_mode.number >= 0 ? (uint32_t)cur_mode.number : 28; return 0;
        case 2: enumerate_modes(); return 0;
        case 7: cpu.r[1] = 1; return 0;
        case 8: case 9: case 10: case 11: case 12: return 0;
        case 13: {                                       /* a mode string to a selector */
          char str[256]; mem_str(str, sizeof str, cpu.r[1], 0);
          if (cpu.r[3] < 64) return mkerr(0x1E4, "Buffer overflow");
          return mode_string(str, cpu.r[2]);
        }
        case 14: {                                       /* a selector to a mode string */
          Mode m; err_t e = mode_from_spec(cpu.r[1], &m); if (e) return e;
          static const char *cols[] = { "C2", "C4", "C16", "C256", "C32K", "C16M" };
          char str[96]; int n = snprintf(str, sizeof str, "X%d Y%d %s EX%d EY%d", m.xres, m.yres, cols[m.log2bpp], m.xeig, m.yeig);
          if (cpu.r[3] < (uint32_t)n + 1) { cpu.r[3] = (uint32_t)-(n + 1); return 0; }
          mem_write(cpu.r[2], str, (uint32_t)n + 1); cpu.r[3] = 0; return 0;
        }
        case 15: {                                       /* select a mode by its string */
          char str[256]; mem_str(str, sizeof str, cpu.r[1], 0);
          uint32_t buf = KBUF_BASE + 0x7400;
          err_t e = mode_string(str, buf); if (e) return e;
          Mode m; e = mode_from_spec(buf, &m); if (e) return e;
          target_screen(); e = set_mode(&m); if (e) return e; screen_activate(); return 0;
        }
        default: return 0;
      }
    }
    case 0x3F: {                                                                                  /* OS_CheckModeValid */
      Mode m; if (mode_from_spec(cpu.r[0], &m)) { cpu.r[0] = 0xFFFFFFFFu; cpu.r[1] = 28; cpu.cpsr |= PSR_C; return 0; }
      cpu.cpsr &= ~PSR_C; return 0;
    }
    case 0x1C: {                                                                                  /* OS_Mouse */
      win_poll(0);
      cpu.r[0] = (uint32_t)(mouse_x - v.ox); cpu.r[1] = (uint32_t)(mouse_y - v.oy); cpu.r[2] = (uint32_t)mouse_buttons; cpu.r[3] = mouse_time;
      return 0;
    }
    case 0x5A: {                                       /* OS_ChangedBox: a block of ours (enabled, x0, y0, x1, y1) */
      uint32_t b = VDU_ENTRY + 0x100, was = mem_rd32(b);   /* (after the colour block, +0x40 to +0xC0) */
      if (cpu.r[0] == 0 || cpu.r[0] == 1) { mem_wr32(b, cpu.r[0]); changed_on = (int)cpu.r[0]; }
      else if (cpu.r[0] == 2) { mem_wr32(b + 4, 0x7FFFFFFF); mem_wr32(b + 8, 0x7FFFFFFF); mem_wr32(b + 12, 0x80000000u); mem_wr32(b + 16, 0x80000000u); }
      cpu.r[0] = was; cpu.r[1] = b; return 0;
    }
    case 0x36: case 0x37: case 0x56: case 0x64: return 0;
    case 0x2E: return swi_spriteop();
  }
  return mkerr(0x1E6, "SWI &%X not known", n);
}

/* A word a program stores into VIDC20 itself, as old programs set the palette on a Risc PC: its top four bits choose
 * the register. The palette's pointer (1) and its entries (0, red in the low byte, the pointer moving on), the border
 * (4) are kept as VDU 19 keeps them; the cursor's colours and the timing and sound registers are let be. */
void vidc20_write(uint32_t v) {
  static int index;
  switch (v >> 28) {
    case 0: pal[index] = (v & 0xFFFFFFu) << 8; index = (index + 1) & 255; break;
    case 1: index = (int)(v & 255); return;
    case 4: border = (v & 0xFFFFFFu) << 8; return;
    default: return;
  }
  if (screen_on && cur_mode.log2bpp <= 3) screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1);
}

/* The kernel's private entries in guest memory: the horizontal line routine, called with BL. */
void screen_entry(void) { exported_hline(); }

err_t screen_osbyte(uint32_t a, uint32_t x, uint32_t y, int *handled) {
  *handled = 1;
  switch (a) {
    case 19:
      screen_present(1);
      if (sound_live) sound_pump(1);
      /* (In pieces while sound is made, so that a fill is not held up by the frame.) */
      for (int left = 40; win_is_open() && left > 0; ) {
        int w = sound_live && sound_wait_ms() < left ? sound_wait_ms() : left;
        if (win_wait_frame(w)) break;
        left -= w;
        if (sound_live) sound_pump(1);
      }
      return 0;
    case 112: case 113: {                    /* the VDU drivers' bank, the bank shown: 0 is 1; one past the area is ignored */
      if (!screen_on) screen_activate();       /* (the screen there first, in its mode, as RISC OS's always is) */
      int old = a == 112 ? drv_bank : disp_bank, want = x ? (int)x : 1;
      cpu.r[1] = (uint32_t)old;
      if ((uint64_t)want * bank_size() > scr_area || want == old) return 0;
      if (a == 112) {
        drv_bank = want; screen_tgt.base = SCREEN_BASE + drv_off();
        if (tgt.is_screen) tgt.base = screen_tgt.base;
      } else {
        disp_bank = want;
        screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1);
      }
      return 0;
    }
    case 250: cpu.r[1] = (uint32_t)drv_bank; return 0;
    case 251: cpu.r[1] = (uint32_t)disp_bank; return 0;
    case 106: return 0;
    case 114: cpu.r[1] = shadow_state ? 0 : 1; shadow_state = x == 0; return 0;   /* the next mode change shadowed: 0 */
    case 117: cpu.r[1] = (v.vdu5 ? 0x20 : 0) | (paged ? 0x04 : 0) | (cursor_on ? 0 : 0x40); return 0;
    case 134: {
      if (!screen_on && tgt.is_screen) { *handled = 0; return 0; }   /* (the terminal's; a sprite's cursor is its own) */
      cpu.r[1] = (uint32_t)(cx - tl); cpu.r[2] = (uint32_t)(cy - tt); return 0;
    }
    case 135: {
      cpu.r[2] = cur_mode.number >= 0 ? (uint32_t)cur_mode.number : 28;
      cpu.r[1] = 0;
      if (screen_on || !tgt.is_screen) {
        /* The character under the cursor, by matching the cell's pixels against the font. */
        int px, py; cell_origin(cx, cy, &px, &py);
        for (int c = 32; c < 256 && !cpu.r[1]; c++) {
          int ok = 1;
          for (int r = 0; r < 8 && ok; r++) for (int k = 0; k < 8 && ok; k++) {
            int on = pget(&tgt, px + k * (cellw / 8), tgt.h - 1 - (py - r * (cellh / 8))) != v.tbpix;
            if (on != (font[c][r] >> (7 - k) & 1)) ok = 0;
          }
          if (ok) cpu.r[1] = (uint32_t)c;
        }
      }
      return 0;
    }
    case 160: cpu.r[1] = vdu_variable(x) & 0xFF; cpu.r[2] = vdu_variable(x) >> 8 & 0xFF; return 0;
    case 218: cpu.r[1] = vdu_queue_byte(x, y); cpu.r[2] = 0; return 0;
    case 121: case 122: {
      /* A keyboard scan: from internal key x (bit 7 set: only that key), or the first key held at or above x. */
      win_poll(0);
      if (a == 121 && (x & 0x80)) { cpu.r[1] = key_held((int)(x & 0x7F)) ? 0xFF : 0; return 0; }
      uint32_t from = a == 122 ? 16 : x;
      cpu.r[1] = 0xFF;
      for (uint32_t k = from; k < 128; k++) if (key_held((int)k)) { cpu.r[1] = k; break; }
      return 0;
    }
    case 129:
      /* A negative INKEY is Y with bit 7 set, as the kernel's Osbyte81 has it: X 0 is the OS's identifier (answered by
       * the kernel's side), X &80 to &FF tests internal key X EOR &FF, X 1 to &7F scans from internal key X EOR &7F.
       * Y with bit 7 clear is a timed read of a character. */
      if (!(y & 0x80) || x == 0) { *handled = 0; return 0; }
      win_poll(0);
      if (x >= 0x80) {                            /* is internal key X EOR &FF down? C set if so */
        int down = key_held((int)(x ^ 0xFF));
        cpu.r[1] = cpu.r[2] = down ? 0xFF : 0;
        if (down) cpu.cpsr |= PSR_C; else cpu.cpsr &= ~PSR_C;
        return 0;
      }
      cpu.r[1] = 0xFF; cpu.cpsr |= PSR_C;           /* a scan: the first key down from X EOR &7F, C clear if one is */
      for (int k = (int)(x ^ 0x7F); k < 128; k++) if (key_held(k)) { cpu.r[1] = (uint32_t)k; cpu.cpsr &= ~PSR_C; break; }
      return 0;
    default: *handled = 0; return 0;
  }
  (void)y;
}

err_t screen_osword(uint32_t a, uint32_t b, int *handled) {
  *handled = 1;
  switch (a) {
    case 9: {                                     /* read a point: x, y (16 bits each) to its colour */
      int x = ((int16_t)(mem_rd8(b) | mem_rd8(b + 1) << 8) + v.ox) >> tgt.xeig, y = ((int16_t)(mem_rd8(b + 2) | mem_rd8(b + 3) << 8) + v.oy) >> tgt.yeig;
      mem_wr8(b + 4, (x < 0 || y < 0 || x >= tgt.w || y >= tgt.h) ? 0xFF : (uint8_t)pget(&tgt, x, tgt.h - 1 - y));
      return 0;
    }
    case 10: { uint8_t c = mem_rd8(b); mem_write(b + 1, font[c], 8); return 0; }
    case 11: {                                    /* read the palette */
      uint32_t l = mem_rd8(b), c = pal[l & 255];
      mem_wr8(b + 1, 16); mem_wr8(b + 2, (uint8_t)(c >> 8)); mem_wr8(b + 3, (uint8_t)(c >> 16)); mem_wr8(b + 4, (uint8_t)(c >> 24));
      return 0;
    }
    case 12: { uint8_t q[5]; mem_read(q, b, 5); screen_control(19, q); return 0; }
    case 13: {                                    /* the last two graphics cursor positions */
      int16_t w[4] = { (int16_t)(v.px[1] - v.ox), (int16_t)(v.py[1] - v.oy), (int16_t)(v.px[0] - v.ox), (int16_t)(v.py[0] - v.oy) };
      mem_write(b, w, 8); return 0;
    }
    case 21:                                      /* the pointer, OSSys's own: its position read (4 the mouse's, 6 its own) */
      if (mem_rd8(b) == 1) {                       /* its bounding box, from the graphics origin, inclusive */
        int16_t q[4]; for (int k = 0; k < 4; k++) q[k] = (int16_t)(mem_rd8(b + 1 + 2 * k) | mem_rd8(b + 2 + 2 * k) << 8);
        mouse_bound(q[0] + v.ox, q[1] + v.oy, q[2] + v.ox, q[3] + v.oy);
        return 0;
      }
      if (mem_rd8(b) == 3 || mem_rd8(b) == 5) {    /* put somewhere (within the box): for what the program reads after */
        int x = (int16_t)(mem_rd8(b + 1) | mem_rd8(b + 2) << 8) + v.ox, y = (int16_t)(mem_rd8(b + 3) | mem_rd8(b + 4) << 8) + v.oy;
        mouse_clamp(&x, &y); mouse_x = x; mouse_y = y;
        return 0;
      }
      if (mem_rd8(b) == 4 || mem_rd8(b) == 6) {    /* from the graphics origin, as OS_Mouse */
        int x = mouse_x - v.ox, y = mouse_y - v.oy;
        mem_wr8(b + 1, (uint8_t)x); mem_wr8(b + 2, (uint8_t)(x >> 8)); mem_wr8(b + 3, (uint8_t)y); mem_wr8(b + 4, (uint8_t)(y >> 8));
      }
      return 0;
    default: *handled = 0; return 0;
  }
}

/* ------------------------------------------------------------------------------------------------ start and end */

/* The screen's dynamic area for the kernel: its size, the least it may shrink to (what the mode needs), and a change. */
uint32_t screen_area_size(void) { return scr_area; }
uint32_t screen_area_min(void) { return bank_size(); }
void screen_area_set(uint32_t size) {
  scr_area = size;
  if (screen_mem) screen_fit(size);
  /* A bank no longer in the area is the first again. */
  if ((uint64_t)drv_bank * bank_size() > size) { drv_bank = 1; screen_tgt.base = SCREEN_BASE; if (tgt.is_screen) tgt.base = SCREEN_BASE; }
  if ((uint64_t)disp_bank * bank_size() > size) { disp_bank = 1; screen_damage(0, 0, cur_mode.xres - 1, cur_mode.yres - 1); }
}

void screen_init(const char *resources) {
  /* The system font: RISC OS 5's, from the add-on (the fetch tool takes it out of the ROM's kernel). */
  char path[1200]; snprintf(path, sizeof path, "%s/SystemFont", resources ? resources : "");
  FILE *f = resources ? fopen(path, "rb") : 0;
  if (f) { if (fread(font[32], 8, 224, f) == 224) have_font = 1; fclose(f); }
  if (!have_font) for (int c = 33; c < 256; c++) { font[c][0] = 0x7E; for (int r = 1; r < 6; r++) font[c][r] = 0x42; font[c][6] = 0x7E; }
  memset(font[127], 0, 8);
  Mode m; mode_from_number(28, &m); cur_mode = m;
  screen_tgt.w = m.xres; screen_tgt.h = m.yres; screen_tgt.log2bpp = m.log2bpp; screen_tgt.xeig = m.xeig; screen_tgt.yeig = m.yeig;
  screen_tgt.linelen = (uint32_t)m.xres; screen_tgt.base = SCREEN_BASE; screen_tgt.is_screen = 1; screen_tgt.ncolour = m.ncolour;
  tgt = screen_tgt;
  default_palette();
  vdu_reset_windows();
  default_colours();
  text_geometry();
  /* The trampolines in the kernel's page: BL to them reaches native code. */
  mem_wr32(VDU_ENTRY, 0xEF000000u | (TRAP_SWI_BASE + TRAP_HLINE));
  mem_wr32(VDU_ENTRY + 4, 0xE1A0F00Eu);           /* MOV pc, lr */
  sprites_init();
}

void screen_end(void) {
  if (!screen_on) return;
  screen_present(1);
  /* For the tests: the screen as a sprite file, as *ScreenSave would write it, once the program has ended. */
  const char *save = getenv("RISCOS_SCREENSAVE");
  if (save && *save) { target_screen(); sprite_save_screen(save); }
  if (!win_is_open() || getenv("RISCOS_SCREEN_NOWAIT")) { win_close(); return; }
  /* The picture stays up, as a single-tasking program's screen does, until the window is closed or a key pressed. */
  char name[80]; cli_title(name, sizeof name);
  char title[120]; snprintf(title, sizeof title, "%.60s (finished: close, or press a key)", name);
  win_set_title(title);
  while (key_take() >= 0) {}
  for (;;) {
    win_poll(200);
    if (win_closed || key_take() >= 0) break;
    struct pollfd p = { 0, POLLIN, 0 };                 /* or a key in the Terminal it was started from */
    if (isatty(0) && poll(&p, 1, 0) > 0) { char c; if (read(0, &c, 1) <= 0 || c) break; }
  }
  win_close();
}
