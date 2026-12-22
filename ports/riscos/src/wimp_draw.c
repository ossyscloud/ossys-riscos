/* What the Wimp draws itself into a window's pixels, as RISC OS 5's Wimp draws it (by design, the
 * personality draws everything inside the visible area): icons with their text, sprites, borders and the validation
 * string's commands (R borders and slabs, S sprite names, A allowed characters, D hidden text), and the caret, by
 * EOR so it can be taken off again without a redraw. All of it goes into the framebuffer (wimp.h), clipped to a box.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "wimp.h"
#include <stdlib.h>
#include <string.h>

Box clip;
int caret_win = -1, caret_icon = -1, caret_x, caret_y, caret_h, caret_index = -1;
int caret_shown;
static Box caret_drawn[8]; static int ncaret_drawn, caret_drawn_win = -1; static uint32_t caret_eor;

uint32_t wimp_rgb(int colour) { return wimp_palette[colour & 15]; }

/* ------------------------------------------------------------------------------------------------ pixels */

static Target scr(void) {
  Target t; memset(&t, 0, sizeof t);
  t.base = SCREEN_BASE; t.w = cur_mode.xres; t.h = cur_mode.yres; t.log2bpp = cur_mode.log2bpp;
  t.xeig = cur_mode.xeig; t.yeig = cur_mode.yeig; t.linelen = (((uint32_t)cur_mode.xres << cur_mode.log2bpp) / 8 + 3) & ~3u;
  t.ncolour = cur_mode.ncolour; t.is_screen = 1;
  return t;
}

/* A box in OS units to inclusive pixel columns and rows (rows from the top). */
static int to_pixels(const Target *t, Box b, int *px0, int *py0, int *px1, int *py1) {
  b = box_and(b, clip);
  b = box_and(b, (Box){ 0, 0, t->w << t->xeig, t->h << t->yeig });
  if (box_empty(&b)) return 0;
  *px0 = b.x0 >> t->xeig; *px1 = (b.x1 - 1) >> t->xeig;
  *py1 = t->h - 1 - (b.y0 >> t->yeig); *py0 = t->h - 1 - ((b.y1 - 1) >> t->yeig);
  return *px0 <= *px1 && *py0 <= *py1;
}

void draw_damage(Box b) {
  Target t = scr(); int x0, y0, x1, y1;
  Box keep = clip; clip = (Box){ -0x7FFFFFF, -0x7FFFFFF, 0x7FFFFFF, 0x7FFFFFF };
  if (to_pixels(&t, b, &x0, &y0, &x1, &y1)) screen_damage(x0, y0, x1, y1);
  clip = keep;
}

void draw_fill(Box b, uint32_t rgb) {
  if (!screen_on) return;
  Target t = scr(); int x0, y0, x1, y1;
  if (!to_pixels(&t, b, &x0, &y0, &x1, &y1)) return;
  uint32_t p = rgb_to_pixel(&t, rgb);
  for (int y = y0; y <= y1; y++) {
    if (t.log2bpp == 5) { uint32_t *row = (uint32_t *)(void *)mem_ptr(t.base + (uint32_t)y * t.linelen); if (row) for (int x = x0; x <= x1; x++) row[x] = p; }
    else for (int x = x0; x <= x1; x++) pset(&t, x, y, p);
  }
  screen_damage(x0, y0, x1, y1);
}

void draw_frame(Box b, uint32_t rgb, int width) {
  draw_fill((Box){ b.x0, b.y0, b.x1, b.y0 + width }, rgb);
  draw_fill((Box){ b.x0, b.y1 - width, b.x1, b.y1 }, rgb);
  draw_fill((Box){ b.x0, b.y0, b.x0 + width, b.y1 }, rgb);
  draw_fill((Box){ b.x1 - width, b.y0, b.x1, b.y1 }, rgb);
}

/* A 3D border four OS units wide: light above and left when raised, below and right when sunk. */
void draw_slab(Box b, int in, uint32_t face) {
  uint32_t light = 0xFFFFFF00u, dark = wimp_rgb(4);
  uint32_t tl = in ? dark : light, br = in ? light : dark;
  if (face) draw_fill((Box){ b.x0 + 4, b.y0 + 4, b.x1 - 4, b.y1 - 4 }, face);
  draw_fill((Box){ b.x0, b.y1 - 4, b.x1, b.y1 }, tl);
  draw_fill((Box){ b.x0, b.y0, b.x0 + 4, b.y1 }, tl);
  draw_fill((Box){ b.x0 + 2, b.y0, b.x1, b.y0 + 4 }, br);
  draw_fill((Box){ b.x1 - 4, b.y0, b.x1, b.y1 - 2 }, br);
}

/* The system font as the Wimp uses it: eight pixels by sixteen (each row twice), 16 by 32 OS units at eigen 1. */
static void text_glyphs(Target *tp, int cx0, int cy0, int cx1, int cy1, int32_t x, int32_t y, const char *s, int n, uint32_t rgb) {
  Target t = *tp;
  uint32_t p = rgb_to_pixel(&t, rgb);
  int sx = 16 >> t.xeig, sy = 32 >> t.yeig; if (sx < 1) sx = 1; if (sy < 1) sy = 1;
  int top = t.h - 1 - ((y + 32 - 1) >> t.yeig);
  for (int i = 0; i < n; i++) {
    const uint8_t *g = screen_glyph((uint8_t)s[i]);
    int left = (x + 16 * i) >> t.xeig;
    for (int r = 0; r < sy; r++) {
      int row = top + r; if (row < cy0 || row > cy1) continue;
      uint8_t bits = g[r * 8 / sy];
      for (int c = 0; c < sx; c++) {
        int col = left + c; if (col < cx0 || col > cx1) continue;
        if (bits >> (7 - c * 8 / sx) & 1) pset(&t, col, row, p);
      }
    }
  }
}

void draw_text(int32_t x, int32_t y, const char *s, int n, uint32_t rgb) {
  if (!screen_on) return;
  Target t = scr();
  int cx0, cy0, cx1, cy1;
  if (!to_pixels(&t, (Box){ -0x7FFFFFF, -0x7FFFFFF, 0x7FFFFFF, 0x7FFFFFF }, &cx0, &cy0, &cx1, &cy1)) return;
  text_glyphs(&t, cx0, cy0, cx1, cy1, x, y, s, n, rgb);
  Box b = { x, y, x + 16 * n, y + 32 };
  draw_damage(box_and(b, clip));
}

/* The same into a sprite that output is switched to, inside its graphics window (pixels, y up). */
void draw_text_sprite(int32_t x, int32_t y, const char *s, int n, uint32_t rgb) {
  int g0, g1, g2, g3; vdu_gwindow(&g0, &g1, &g2, &g3);
  text_glyphs(&tgt, g0, tgt.h - 1 - g3, g2, tgt.h - 1 - g1, x, y, s, n, rgb);
}

/* ------------------------------------------------------------------------------------------------ the desktop font */

/* With Homerton.Medium as the desktop font (Configure ▸ RISC OS), the Wimp's own text (icons' text, writable icons'
 * carets, Wimp_TextOp) is in it, painted and measured by the Font Manager, as RISC OS 5's Wimp does with WimpFont 8:
 * its handle (0 with the system font, or if it cannot be found), its bounding box's bottom and top (OS units), and the
 * string given to the Font Manager in the kernel's buffers. Each call keeps the task's registers, its current font and
 * its font colours, as the Wimp's `remembercurrentfont` does. */
#define FONT_TEXT (KBUF_BASE + 0x5C00)          /* (0x300 bytes) */
static int32_t font_y0, font_y1;

uint32_t wimp_font(void) {
  static int known; static uint32_t h;
  if (!desktop_outline) return 0;
  if (known) return h;
  known = 1;
  h = desktop_font_handle();
  if (h) {
    uint32_t r[16], psr = cpu.cpsr; memcpy(r, cpu.r, sizeof r);
    cpu.r[0] = h; cpu.cpsr &= ~PSR_V;
    if (!swi_call(0x40084u)) { font_y0 = (int32_t)cpu.r[2]; font_y1 = (int32_t)cpu.r[4]; }   /* Font_ReadInfo */
    else h = 0;
    memcpy(cpu.r, r, sizeof r); cpu.cpsr = psr;
  }
  return h;
}

/* The width of n characters of s (OS units): in the desktop font, or 16 a character in the system font. */
int32_t text_width(const char *s, int n) {
  uint32_t h = wimp_font();
  if (!h || n <= 0) return n > 0 ? 16 * n : 0;
  if (n > 0x2FF) n = 0x2FF;
  uint32_t r[16], psr = cpu.cpsr; memcpy(r, cpu.r, sizeof r);
  mem_write(FONT_TEXT, s, (uint32_t)n); mem_wr8(FONT_TEXT + (uint32_t)n, 0);
  cpu.r[0] = h; cpu.r[1] = FONT_TEXT; cpu.r[2] = 0x180; cpu.r[3] = cpu.r[4] = 0x7FFFFFFF; cpu.r[7] = (uint32_t)n;
  cpu.cpsr &= ~PSR_V;
  err_t e = swi_call(0x400A1u);                                   /* Font_ScanString: R3 the width, millipoints */
  int32_t w = e ? 16 * n : ((int32_t)cpu.r[3] + 200) / 400;       /* (400 millipoints an OS unit) */
  memcpy(cpu.r, r, sizeof r); cpu.cpsr = psr;
  return w;
}

/* The character boundary of s nearest dx OS units from its start. */
int text_index_at(const char *s, int n, int32_t dx) {
  if (!wimp_font()) { int i = (int)((dx + 8) / 16); return i < 0 ? 0 : i > n ? n : i; }
  int best = 0; int32_t bd = dx < 0 ? -dx : dx;
  for (int i = 1; i <= n; i++) {
    int32_t d = text_width(s, i) - dx; if (d < 0) d = -d;
    if (d < bd) { bd = d; best = i; }
  }
  return best;
}

/* n characters of s with the bottom left of the system font's cell at x, y (the outline font's baseline placed so that
 * its bounding box is centred in that cell), in rgb, anti-aliased against bg (&BBGGRR00), clipped to the clip box. */
void draw_text_font(int32_t x, int32_t y, const char *s, int n, uint32_t rgb, uint32_t bg) {
  uint32_t h = wimp_font();
  if (!h) { draw_text(x, y, s, n, rgb); return; }
  if (!screen_on || n <= 0) return;
  if (n > 0x2FF) n = 0x2FF;
  uint32_t r[16], psr = cpu.cpsr; memcpy(r, cpu.r, sizeof r);
  cpu.cpsr &= ~PSR_V;
  uint32_t was = 0, wbg = 0, wfg = 0, woff = 0;
  if (!swi_call(0x4008Bu)) { was = cpu.r[0]; wbg = cpu.r[1]; wfg = cpu.r[2]; woff = cpu.r[3]; }   /* Font_CurrentFont */
  int g[4], o[2]; vdu_gwindow(&g[0], &g[1], &g[2], &g[3]); vdu_origin(&o[0], &o[1]);
  draw_gwindow(clip);
  cpu.r[0] = h; cpu.r[1] = bg; cpu.r[2] = rgb; cpu.r[3] = 14; cpu.cpsr &= ~PSR_V;
  swi_call(0x4074Fu);                                             /* ColourTrans_SetFontColours */
  mem_write(FONT_TEXT, s, (uint32_t)n); mem_wr8(FONT_TEXT + (uint32_t)n, 0);
  int32_t base = y + 16 - (font_y0 + font_y1) / 2;
  cpu.r[0] = h; cpu.r[1] = FONT_TEXT; cpu.r[2] = 0x190; cpu.r[3] = (uint32_t)x; cpu.r[4] = (uint32_t)base; cpu.r[7] = (uint32_t)n;
  cpu.cpsr &= ~PSR_V;
  swi_call(0x40086u);                                             /* Font_Paint: OS units, a length, the handle */
  vdu_set_gwindow(g[0], g[1], g[2], g[3], o[0], o[1]);
  if (was) {                                                      /* (the task's current font and colours again) */
    cpu.r[0] = was; cpu.cpsr &= ~PSR_V; swi_call(0x4008Au);       /* Font_SetFont */
    cpu.r[0] = 0; cpu.r[1] = wbg; cpu.r[2] = wfg; cpu.r[3] = woff; cpu.cpsr &= ~PSR_V; swi_call(0x40092u);   /* Font_SetFontColours */
  }
  memcpy(cpu.r, r, sizeof r); cpu.cpsr = psr;
  draw_damage(box_and((Box){ x - 8, base + font_y0 - 4, x + text_width(s, n) + 8, base + font_y1 + 4 }, clip));
}

void draw_copy(Box src, int32_t dx, int32_t dy) {
  Target t = scr();
  Box keep = clip; clip = (Box){ -0x7FFFFFF, -0x7FFFFFF, 0x7FFFFFF, 0x7FFFFFF };
  int x0, y0, x1, y1;
  if (to_pixels(&t, src, &x0, &y0, &x1, &y1)) {
    int pdx = dx >> t.xeig, pdy = -(dy >> t.yeig);
    int bpp = 1 << t.log2bpp;
    if (bpp >= 8) {
      size_t bytes = (size_t)(x1 - x0 + 1) * (size_t)(bpp / 8);
      int from = pdy > 0 ? y1 : y0, to = pdy > 0 ? y0 - 1 : y1 + 1, step = pdy > 0 ? -1 : 1;
      for (int y = from; y != to; y += step) {
        int ny = y + pdy; if (ny < 0 || ny >= t.h || x0 + pdx < 0 || x1 + pdx >= t.w) continue;
        uint8_t *s = mem_ptr(t.base + (uint32_t)y * t.linelen + (uint32_t)(x0 * bpp / 8));
        uint8_t *d = mem_ptr(t.base + (uint32_t)ny * t.linelen + (uint32_t)((x0 + pdx) * bpp / 8));
        if (s && d) memmove(d, s, bytes);
      }
      screen_damage(x0 + pdx, y0 + pdy, x1 + pdx, y1 + pdy);
    }
  }
  clip = keep;
}

void draw_gwindow(Box b) {
  vdu_wrch(26);
  int32_t g[4] = { b.x0, b.y0, b.x1 - 1, b.y1 - 1 };
  vdu_wrch(24);
  for (int i = 0; i < 4; i++) { vdu_wrch((uint8_t)g[i]); vdu_wrch((uint8_t)(g[i] >> 8)); }
}

/* ------------------------------------------------------------------------------------------------ sprites */

static err_t sprite_find(const char *name, uint32_t area, uint32_t *area_out, uint32_t *sprite) {
  uint32_t r[16]; memcpy(r, cpu.r, sizeof r);
  uint32_t nb = KBUF_BASE + 0x5500; mem_write(nb, name, (uint32_t)strlen(name) + 1);
  uint32_t areas[2] = { area ? area : pool, area ? 0 : rompool };
  err_t e = 1;
  for (int k = 0; k < 2 && e; k++) {
    if (!areas[k]) continue;
    cpu.r[0] = 256 + 24; cpu.r[1] = areas[k]; cpu.r[2] = nb;
    e = swi_call(0x2E);
    if (!e) { *area_out = areas[k]; *sprite = cpu.r[2]; }
  }
  memcpy(cpu.r, r, sizeof r);
  return e;
}

static void size_of(uint32_t sprite, uint32_t *w, uint32_t *h) {
  uint32_t wwords = mem_rd32(sprite + 16) + 1, hrows = mem_rd32(sprite + 20) + 1;
  uint32_t first = mem_rd32(sprite + 24), last = mem_rd32(sprite + 28), mode = mem_rd32(sprite + 40);
  uint32_t l2 = 0, xe = 1, ye = 1;
  mode_variable(mode, 9, &l2); mode_variable(mode, 4, &xe); mode_variable(mode, 5, &ye);
  uint32_t bits = wwords * 32 - first - (31 - last);
  uint32_t px = bits >> l2;
  *w = px << xe; *h = hrows << ye;
}

int sprite_size(const char *name, uint32_t *w, uint32_t *h) { return sprite_size_in(name, 0, w, h); }
uint32_t sprite_address(const char *name) { uint32_t a, s; return sprite_find(name, 0, &a, &s) ? 0 : s; }
int sprite_size_in(const char *name, uint32_t area, uint32_t *w, uint32_t *h) {
  uint32_t a, s;
  if (sprite_find(name, area, &a, &s)) return -1;
  size_of(s, w, h);
  return 0;
}

static int plot_sprite_in(const char *name, uint32_t area, int32_t x, int32_t y, int half, uint32_t *w, uint32_t *h) {
  uint32_t a, s;
  if (sprite_find(name, area, &a, &s)) return -1;
  size_of(s, w, h);
  uint32_t f = 0;
  if (half) { f = KBUF_BASE + 0x5600; mem_wr32(f, 1); mem_wr32(f + 4, 1); mem_wr32(f + 8, 2); mem_wr32(f + 12, 2); *w /= 2; *h /= 2; }
  /* A sprite of up to 16 colours without a palette is in the Wimp's colours (as Wimp_ReadPixTrans gives them). */
  uint32_t trans = 0, mode = mem_rd32(s + 40), l2 = 0;
  mode_variable(mode, 9, &l2);
  if (l2 <= 2 && mem_rd32(s + 32) <= 44) {
    static const uint8_t two[4] = { 0, 2, 4, 7 };
    Target t = scr(); trans = KBUF_BASE + 0x5640;
    for (int i = 0; i < (1 << (1 << l2)); i++) {
      int c = l2 == 0 ? (i ? 7 : 0) : l2 == 1 ? two[i] : i;
      mem_wr32(trans + 4u * (uint32_t)i, rgb_to_pixel(&t, wimp_rgb(c)));
    }
  }
  /* (The task's graphics window and origin are given back after: a redraw's rectangle, or the task's own around
   * Wimp_PlotIcon, holds for what the task draws next.) */
  int g[4], o[2]; vdu_gwindow(&g[0], &g[1], &g[2], &g[3]); vdu_origin(&o[0], &o[1]);
  draw_gwindow(clip);
  uint32_t r[16]; memcpy(r, cpu.r, sizeof r);
  sprite_plot_at(a, s, x, y, trans ? 8 | 0x20 : 8, trans, f, 0);
  memcpy(cpu.r, r, sizeof r);
  vdu_set_gwindow(g[0], g[1], g[2], g[3], o[0], o[1]);
  return 0;
}
int draw_sprite(const char *name, int32_t x, int32_t y, int half, uint32_t *w, uint32_t *h) { return plot_sprite_in(name, 0, x, y, half, w, h); }
int draw_sprite_in(const char *name, uint32_t area, int32_t x, int32_t y, uint32_t *w, uint32_t *h) { return plot_sprite_in(name, area, x, y, 0, w, h); }

/* ------------------------------------------------------------------------------------------------ icons */

int icon_text_of(const uint8_t *ic, char *buf, int size) {
  uint32_t f = (uint32_t)rdw(ic, 16);
  int n = 0;
  if (f & 0x100) n = mem_str(buf, size, (uint32_t)rdw(ic, 20), 0);
  else { for (; n < 12 && n < size - 1 && ic[20 + n] >= 32; n++) buf[n] = (char)ic[20 + n]; buf[n] = 0; }
  return n;
}

const char *icon_validation(const uint8_t *ic, char *buf, int size) {
  uint32_t f = (uint32_t)rdw(ic, 16), v = (uint32_t)rdw(ic, 24);
  buf[0] = 0;
  if ((f & 0x101) == 0x101 && v && v != 0xFFFFFFFFu) mem_str(buf, size, v, 0);
  return buf;
}

/* A command of a validation string: commands are separated by ';', each its letter and its argument. */
int valid_command(const char *v, char cmd, char *out, int size) {
  for (const char *p = v; *p;) {
    if ((*p | 32) == (cmd | 32)) {
      int n = 0; p++;
      while (*p && *p != ';' && n < size - 1) { if (*p == '\\' && p[1]) p++; out[n++] = *p++; }
      out[n] = 0;
      return 1;
    }
    while (*p && *p != ';') { if (*p == '\\' && p[1]) p++; p++; }
    if (*p == ';') p++;
  }
  return 0;
}

/* An icon's text as it is shown (the D command's character for each, hidden), and where a line of it tw wide starts in
 * an icon from x0 to x1 without a sprite, as draw_icon places it: for the caret and a click to agree with what is drawn. */
int icon_shown_text(const uint8_t *ic, char *buf, int size) {
  int n = icon_text_of(ic, buf, size);
  char v[256], arg[64]; icon_validation(ic, v, sizeof v);
  if (valid_command(v, 'D', arg, sizeof arg) && arg[0]) for (int i = 0; i < n; i++) buf[i] = arg[0];
  return n;
}
int32_t icon_text_left(const uint8_t *ic, int32_t x0, int32_t x1, int32_t tw) {
  uint32_t f = (uint32_t)rdw(ic, 16);
  char v[256], arg[64]; icon_validation(ic, v, sizeof v);
  int rtype = valid_command(v, 'R', arg, sizeof arg) ? atoi(arg) : 0;
  int in = rtype ? (rtype == 3 || rtype == 4 || rtype == 6 ? 8 : 4) : (f & 4) ? 2 : 0;
  x0 += in; x1 -= in;
  return (f & 8) ? (x0 + x1 - tw) / 2 : (f & 0x200) ? x1 - tw - 12 : x0 + (rtype || (f & 4) ? 8 : 4);
}

void draw_icon(const Win *win, int k, const uint8_t *ic, int32_t ox, int32_t oy) {
  (void)k;
  uint32_t f = (uint32_t)rdw(ic, 16);
  if (f & 0x800000) return;
  Box b = { rdw(ic, 0) + ox, rdw(ic, 4) + oy, rdw(ic, 8) + ox, rdw(ic, 12) + oy };
  int fg = (int)((f >> 24) & 15), bg = (int)((f >> 28) & 15);
  if (f & 0x40) { fg = 7; bg = 1; }                              /* an outline font's handle in the colour bits */
  int sel = (f & 0x200000) != 0, shaded = (f & 0x400000) != 0;
  char v[256]; icon_validation(ic, v, sizeof v);
  char arg[64];
  int rtype = valid_command(v, 'R', arg, sizeof arg) ? atoi(arg) : 0;
  Box inner = b;
  uint32_t face = (f & 0x20) ? wimp_rgb(bg) : 0;
  if (sel && (f & 0x20) && !rtype) { face = wimp_rgb(fg); }
  if (rtype) {
    int in = rtype == 2 || rtype == 4 || rtype == 7 || ((rtype == 5 || rtype == 6) && sel);
    if (rtype == 6) { draw_frame(b, wimp_rgb(7), 2); inner = (Box){ b.x0 + 4, b.y0 + 4, b.x1 - 4, b.y1 - 4 }; }
    if (rtype == 3 || rtype == 4) {                              /* ridge and channel: two slabs */
      draw_slab(inner, rtype == 4, 0); inner = (Box){ inner.x0 + 4, inner.y0 + 4, inner.x1 - 4, inner.y1 - 4 };
      draw_slab(inner, rtype == 3, face);
    } else draw_slab(inner, in, face ? face : (f & 0x20) ? wimp_rgb(bg) : 0);
    inner = (Box){ inner.x0 + 4, inner.y0 + 4, inner.x1 - 4, inner.y1 - 4 };
  } else {
    if (f & 0x20) draw_fill(b, face);
    if (f & 4) { draw_frame(b, wimp_rgb(fg), 2); inner = (Box){ b.x0 + 2, b.y0 + 2, b.x1 - 2, b.y1 - 2 }; }
  }
  uint32_t trgb = wimp_rgb(sel && (f & 0x20) && !rtype ? bg : fg);
  if (shaded) trgb = wimp_rgb(3);
  char text[256]; int n = (f & 1) ? icon_text_of(ic, text, sizeof text) : 0;
  if ((f & 1) && valid_command(v, 'D', arg, sizeof arg) && arg[0]) for (int i = 0; i < n; i++) text[i] = arg[0];
  /* The sprite: by the S command, or the icon's text when it has no text (indirected: name and area). */
  char sname[40] = ""; uint32_t sarea = 0;
  if (f & 2) {
    if (f & 1) { if (valid_command(v, 'S', arg, sizeof arg)) { char *c = strchr(arg, ','); if (c) { if (sel) memmove(arg, c + 1, strlen(c)); else *c = 0; } snprintf(sname, sizeof sname, "%s", arg); } }
    else if (f & 0x100) {
      uint32_t area = (uint32_t)rdw(ic, 24), len = (uint32_t)rdw(ic, 28);
      if (len) mem_str(sname, sizeof sname, (uint32_t)rdw(ic, 20), 0);
      if (area != 1 && area) sarea = area;
    } else { int i = 0; for (; i < 12 && ic[20 + i] > 32; i++) sname[i] = (char)ic[20 + i]; sname[i] = 0; }
  }
  if (!sarea && win) { uint32_t wa = (uint32_t)rdw(win->def, 64); if (wa != 1 && wa >= 0x8000) { uint32_t a, s; if (!sprite_find(sname, wa, &a, &s)) sarea = wa; } }
  Box keep = clip; clip = box_and(clip, inner);
  uint32_t sw = 0, sh = 0;
  int have_sprite = sname[0] && !((sarea ? 0 : sprite_size(sname, &sw, &sh)) && 1);
  if (sname[0] && sarea) { uint32_t a, s; have_sprite = !sprite_find(sname, sarea, &a, &s); if (have_sprite) size_of(s, &sw, &sh); }
  if (have_sprite && (f & 0x800)) { sw /= 2; sh /= 2; }
  /* (An icon with a font handle of its own, bit 6, keeps the system font here; the rest are in the desktop font.) */
  int own_font = (f & 0x40) != 0;
  uint32_t tbg = (f & 0x20) ? (sel && !rtype ? wimp_rgb(fg) : wimp_rgb(bg)) : win && win->def[35] != 255 ? wimp_rgb(win->def[35]) : wimp_rgb(0);
  int32_t tw = own_font ? 16 * n : text_width(text, n);
  int32_t sx, sy, tx, ty;
  if (have_sprite && n) {
    if (f & 8) { sx = (inner.x0 + inner.x1 - (int32_t)sw) / 2; sy = inner.y1 - (int32_t)sh; tx = (inner.x0 + inner.x1 - tw) / 2; ty = inner.y0 + 4; }
    else { sx = inner.x0; sy = (inner.y0 + inner.y1 - (int32_t)sh) / 2; tx = inner.x0 + (int32_t)sw + 8; ty = (inner.y0 + inner.y1 - 32) / 2; }
    if (f & 0x200) { tx = inner.x1 - tw - 4; }
  } else {
    sx = (f & 8) ? (inner.x0 + inner.x1 - (int32_t)sw) / 2 : (f & 0x200) ? inner.x1 - (int32_t)sw : inner.x0;
    sy = (f & 16) ? (inner.y0 + inner.y1 - (int32_t)sh) / 2 : inner.y0;
    tx = (f & 8) ? (inner.x0 + inner.x1 - tw) / 2 : (f & 0x200) ? inner.x1 - tw - 12 : inner.x0 + (rtype || (f & 4) ? 8 : 4);
    ty = (f & 16) ? (inner.y0 + inner.y1 - 32) / 2 : inner.y0 + 4;
  }
  if (have_sprite) { uint32_t w2, h2; plot_sprite_in(sname, sarea, sx & ~1, sy & ~1, (f & 0x800) != 0, &w2, &h2); }
  if (n && !have_sprite && valid_command(v, 'L', arg, sizeof arg)) {
    /* The L command: the text formatted over as many lines as it needs, broken at spaces, each line arg OS units below
     * the last (40 when not given), the lines placed as one line would be (centred, right or left; the block centred
     * upright when the icon is). */
    int pitch = atoi(arg) > 0 ? atoi(arg) : 40, room = inner.x1 - inner.x0 - 16, starts[64], lens[64], lines = 0;
    for (int p = 0; p < n && lines < 64;) {
      while (p < n && text[p] == ' ') p++;
      if (p >= n) break;
      int e = p + 1;                                              /* (as many characters as fit, at least one) */
      while (e < n && (own_font ? 16 * (e + 1 - p) : text_width(text + p, e + 1 - p)) <= room) e++;
      if (e < n) { int s = e; while (s > p && text[s] != ' ') s--; if (s > p) e = s; }
      starts[lines] = p; lens[lines] = e - p;
      while (lens[lines] && text[p + lens[lines] - 1] == ' ') lens[lines]--;
      lines++; p = e;
    }
    int32_t y = (f & 16) ? (inner.y0 + inner.y1 + (lines - 1) * pitch - 32) / 2 : inner.y1 - 4 - 32;
    for (int i = 0; i < lines; i++, y -= pitch) {
      int32_t w = own_font ? 16 * lens[i] : text_width(text + starts[i], lens[i]), x = (f & 8) ? (inner.x0 + inner.x1 - w) / 2 : (f & 0x200) ? inner.x1 - w - 12 : inner.x0 + (rtype || (f & 4) ? 8 : 4);
      if (own_font) draw_text(x & ~1, y & ~1, text + starts[i], lens[i], trgb);
      else draw_text_font(x & ~1, y & ~1, text + starts[i], lens[i], trgb, tbg);
    }
  }
  else if (n && own_font) draw_text(tx & ~1, ty & ~1, text, n, trgb);
  else if (n) draw_text_font(tx & ~1, ty & ~1, text, n, trgb, tbg);
  if (sel && !(f & 0x20) && !rtype && (f & 1) && !have_sprite) {   /* selected, unfilled: inverted by EOR */
    Target t = scr(); int x0, y0, x1, y1;
    if (to_pixels(&t, inner, &x0, &y0, &x1, &y1) && t.log2bpp == 5)
      for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) pset(&t, x, y, pget(&t, x, y) ^ 0xFFFFFF);
  }
  clip = keep;
  (void)win;
}

/* ------------------------------------------------------------------------------------------------ the caret */

static int caret_box(Box *b) {
  if (caret_win < 0 || !wins[caret_win].used || !wins[caret_win].open) return 0;
  Win *w = &wins[caret_win];
  if (caret_h & (1 << 25)) return 0;                              /* invisible */
  int32_t x, y, h;
  if (caret_icon >= 0 && caret_icon < w->nicons) {
    const uint8_t *ic = w->icons[caret_icon];
    uint32_t f = (uint32_t)rdw(ic, 16);
    char t[256]; int n = icon_shown_text(ic, t, sizeof t);
    int32_t x0 = rdw(ic, 0) + win_wx(w), x1 = rdw(ic, 8) + win_wx(w), y0 = rdw(ic, 4) + win_wy(w), y1 = rdw(ic, 12) + win_wy(w);
    int own = (f & 0x40) != 0;
    int32_t tx = icon_text_left(ic, x0, x1, own ? 16 * n : text_width(t, n));
    int idx = caret_index < 0 || caret_index > n ? n : caret_index;
    x = tx + (own ? 16 * idx : text_width(t, idx)) - 2; h = 40; y = (f & 16) ? (y0 + y1 - h) / 2 : y0 + 2;
  } else {
    x = caret_x + win_wx(w); y = caret_y + win_wy(w); h = caret_h & 0xFFFF;
    if (!h) h = 40;
  }
  *b = (Box){ x & ~1, y, (x & ~1) + 4, y + h };
  return 1;
}

static void eor_box(Box b, uint32_t e) {
  Target t = scr(); int x0, y0, x1, y1;
  if (!to_pixels(&t, b, &x0, &y0, &x1, &y1)) return;
  for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) pset(&t, x, y, pget(&t, x, y) ^ e);
  screen_damage(x0, y0, x1, y1);
}

void caret_show(void) {
  if (caret_shown || !screen_on) return;
  Box b; if (!caret_box(&b)) return;
  Win *w = &wins[caret_win];
  int colour = (caret_h & (1 << 26)) ? (int)((caret_h >> 16) & 15) : 11;
  Target t = scr();
  caret_eor = rgb_to_pixel(&t, wimp_rgb(colour)) ^ rgb_to_pixel(&t, wimp_rgb(w->def[35] == 255 ? 0 : w->def[35]));
  Box parts[3] = { b, { b.x0 - 4, b.y1 - 4, b.x0, b.y1 }, { b.x1, b.y1 - 4, b.x1 + 4, b.y1 } };
  ncaret_drawn = wimp_pieces(caret_win, parts, 1, caret_drawn, 8);
  if (be->fetch) be->fetch(caret_win);               /* (a back end with a picture a window: that window's in place) */
  caret_drawn_win = caret_win;
  Box keep = clip; clip = (Box){ -0x7FFFFFF, -0x7FFFFFF, 0x7FFFFFF, 0x7FFFFFF };
  for (int i = 0; i < ncaret_drawn; i++) eor_box(caret_drawn[i], caret_eor);
  clip = keep;
  caret_shown = 1;
  if (be->present) for (int i = 0; i < ncaret_drawn; i++) be->present(caret_win, &caret_drawn[i]);
}

void caret_hide(void) {
  if (!caret_shown) return;
  int w = caret_drawn_win;
  caret_shown = 0;
  if (w < 0 || !wins[w].used || !wins[w].open) return;  /* gone with its window */
  if (be->fetch) be->fetch(w);
  Box keep = clip; clip = (Box){ -0x7FFFFFF, -0x7FFFFFF, 0x7FFFFFF, 0x7FFFFFF };
  for (int i = 0; i < ncaret_drawn; i++) eor_box(caret_drawn[i], caret_eor);
  clip = keep;
  if (be->present) for (int i = 0; i < ncaret_drawn; i++) be->present(w, &caret_drawn[i]);
}

void draw_caret(void) { if (caret_shown) caret_hide(); else caret_show(); }
