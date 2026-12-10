/* The single-screen back end: every window of the task drawn into R2's framebuffer, shown in one OSSys window, with
 * a plain frame of our own (title bar with back, close and toggle-size icons, scroll bars, a resize corner), an icon
 * bar along the bottom with the task's icons, and its menus drawn as RISC OS draws them. It is not the intended end
 * state (wimp_ossys.c puts each window in an OSSys window of its own), but it lets a RISC OS application be seen and used now,
 * and proves what wimp_ossys.c keeps unchanged behind its back end: redraw, icons, the caret, scrolling, dialogue boxes.
 *
 * The desktop here behaves as RISC OS's does with the task's own requests: moving, sizing and scrolling a window
 * send Open_Window_Request, and nothing moves until the task opens the window there (RISC OS's protocol; wimp_ossys.c
 * moves first and tells afterwards, which the core already allows).
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "wimp.h"
#include <stdlib.h>
#include <string.h>

#define BAR_H 132                         /* the icon bar's height, OS units */
#define TOOL 40                           /* the furniture's tools */

static int started;
static Box last[MAXWIN]; static int shown[MAXWIN];
static int32_t px, py; static int pbuttons;           /* the pointer */
static char title_now[80];

/* Input waiting to be handled (from the window, or injected by a script), and events made from it. */
static WinInput pending[64]; static int npending;
static BeEvent out[16]; static int nout;
static void emit(const BeEvent *e) { if (nout < 16) out[nout++] = *e; }

/* What a press on the furniture started. */
static struct { int kind, win; int32_t x, y; int32_t geom[7]; } grab;  /* kind 1 move, 2 resize, 3 vertical bar, 4 horizontal bar, 5 a task's drag */
static struct { int type; Box box, bounds; int32_t x0, y0; } drag;

/* Menus: each level a RISC OS menu block shown at a place. */
typedef struct { uint32_t m; Box box; int n; int32_t top[64], bottom[64]; int hl; int32_t itemw; } Level;
static Level lv[8]; static int nlv;

static int32_t scr_w(void) { return cur_mode.xres << cur_mode.xeig; }
static int32_t scr_h(void) { return cur_mode.yres << cur_mode.yeig; }
static Box all_screen(void) { return (Box){ 0, 0, scr_w(), scr_h() }; }
static Box bar_box(void) { return (Box){ 0, 0, scr_w(), BAR_H }; }

/* ------------------------------------------------------------------------------------------------ furniture */

typedef struct { int back, close, title, toggle, vs, hs, resize; } Furn;
static Furn furniture(int i) {
  uint32_t f = win_flags(&wins[i]);
  Furn r;
  if (f & 0x80000000u) { r.back = (f >> 24) & 1; r.close = (f >> 25) & 1; r.title = (f >> 26) & 1; r.toggle = (f >> 27) & 1; r.vs = (f >> 28) & 1; r.resize = (f >> 29) & 1; r.hs = (f >> 30) & 1; }
  else { r.title = f & 1; r.back = r.close = r.toggle = r.title; r.vs = (f >> 2) & 1; r.hs = (f >> 3) & 1; r.resize = r.vs || r.hs; }
  return r;
}

/* A tool: a raised slab with a letter or a shape: '<' '>' '^' 'v' arrows, 'b' back (two overlapping squares),
 * 't' toggle size (a square in a square), 'r' resize. */
static void arrow(int32_t cx, int32_t cy, int dir, uint32_t ink) {
  for (int k = 0; k < 8; k++) {
    int32_t a = 2 * k, half = 2 * k;                           /* row k of the triangle, from its point */
    switch (dir) {
      case '^': draw_fill((Box){ cx - half, cy + 8 - a - 2, cx + half + 2, cy + 8 - a }, ink); break;
      case 'v': draw_fill((Box){ cx - half, cy - 8 + a, cx + half + 2, cy - 8 + a + 2 }, ink); break;
      case '<': draw_fill((Box){ cx - 8 + a, cy - half, cx - 8 + a + 2, cy + half + 2 }, ink); break;
      case '>': draw_fill((Box){ cx + 8 - a - 2, cy - half, cx + 8 - a, cy + half + 2 }, ink); break;
    }
  }
}
static void tool(Box b, const char *glyph) {
  draw_slab(b, 0, wimp_rgb(1));
  if (!glyph) return;
  int32_t cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2;
  uint32_t ink = wimp_rgb(7);
  switch (glyph[0]) {
    case 'b': draw_frame((Box){ cx - 10, cy - 2, cx + 6, cy + 12 }, ink, 2); draw_fill((Box){ cx - 6, cy - 12, cx + 10, cy + 2 }, wimp_rgb(1)); draw_frame((Box){ cx - 6, cy - 12, cx + 10, cy + 2 }, ink, 2); return;
    case 't': draw_frame((Box){ cx - 12, cy - 12, cx + 12, cy + 12 }, ink, 2); draw_frame((Box){ cx - 12, cy - 2, cx + 2, cy + 12 }, ink, 2); return;
    case '<': case '>': case '^': case 'v': arrow(cx, cy, glyph[0], ink); return;
    case 'r': for (int k = 0; k < 3; k++) draw_fill((Box){ cx - 12 + 8 * k, cy - 12, cx - 8 + 8 * k, cy - 8 + 8 * k + 4 }, ink); return;
  }
  draw_text(cx - 8 * (int32_t)strlen(glyph), (cy - 16) & ~1, glyph, (int)strlen(glyph), ink);
}

/* The window's frame, drawn within the current clip. */
static void draw_furniture(int i) {
  Win *w = &wins[i];
  Furn f = furniture(i);
  Box o = wimp_outline(i), v = win_visible(w);
  if (o.x0 < v.x0) draw_frame(o, wimp_rgb(7), 2);
  int focus = caret_win == i;
  if (f.title) {
    Box t = { o.x0 + 2, v.y1 + 2, o.x1 - 2, o.y1 - 2 };
    uint8_t bg = focus ? w->def[38] : w->def[33];
    draw_fill(t, wimp_rgb(bg == 255 ? 2 : bg));
    draw_fill((Box){ t.x0, v.y1, t.x1, v.y1 + 2 }, wimp_rgb(7));
    int32_t lx = t.x0, rx = t.x1;
    if (f.back) { tool((Box){ lx, t.y0, lx + TOOL, t.y1 }, "b"); lx += TOOL; }
    if (f.close) { tool((Box){ lx, t.y0, lx + TOOL, t.y1 }, "x"); lx += TOOL; }
    if (f.toggle) { rx -= TOOL; tool((Box){ rx, t.y0, rx + TOOL, t.y1 }, "t"); }
    uint8_t ic[32]; memset(ic, 0, sizeof ic);
    wrw(ic, 0, (uint32_t)lx); wrw(ic, 4, (uint32_t)t.y0); wrw(ic, 8, (uint32_t)rx); wrw(ic, 12, (uint32_t)t.y1);
    uint32_t tf = (uint32_t)rdw(w->def, 56);
    tf = (tf & 0x00FFF9BFu) | 0x19u | (uint32_t)(w->def[32] == 255 ? 7 : w->def[32]) << 24;   /* text, centred, no border, not filled */
    wrw(ic, 16, tf & ~0x22u); memcpy(ic + 20, w->def + 72, 12);
    Box keep = clip; clip = box_and(clip, (Box){ lx, t.y0, rx, t.y1 });
    draw_icon(w, -1, ic, 0, 0);
    clip = keep;
  }
  int32_t ex0 = rdw(w->def, 40), ey0 = rdw(w->def, 44), ex1 = rdw(w->def, 48), ey1 = rdw(w->def, 52);
  int32_t sx = rdw(w->def, 16), sy = rdw(w->def, 20);
  if (f.vs) {
    Box s = { v.x1, v.y0, o.x1 - 2, v.y1 };
    draw_fill((Box){ v.x1, v.y0, v.x1 + 2, v.y1 }, wimp_rgb(7));
    s.x0 += 2;
    tool((Box){ s.x0, s.y1 - TOOL, s.x1, s.y1 }, "^");
    tool((Box){ s.x0, s.y0, s.x1, s.y0 + TOOL }, "v");
    Box well = { s.x0, s.y0 + TOOL, s.x1, s.y1 - TOOL };
    draw_fill(well, wimp_rgb(w->def[36] == 255 ? 3 : w->def[36]));
    int32_t H = ey1 - ey0, vh = v.y1 - v.y0, len = well.y1 - well.y0;
    if (H > 0 && len > 0) {
      int32_t th = (int32_t)((int64_t)len * vh / H); if (th < 24) th = 24; if (th > len) th = len;
      int32_t off = (int32_t)((int64_t)(len - th) * (ey1 - sy) / (H - vh > 0 ? H - vh : 1));
      if (off < 0) off = 0;
      if (off > len - th) off = len - th;
      draw_slab((Box){ well.x0 + 2, well.y1 - off - th, well.x1 - 2, well.y1 - off }, 0, wimp_rgb(w->def[37] == 255 ? 1 : w->def[37]));
    }
  }
  if (f.hs) {
    Box s = { v.x0, o.y0 + 2, v.x1, v.y0 };
    draw_fill((Box){ v.x0, v.y0 - 2, v.x1, v.y0 }, wimp_rgb(7));
    s.y1 -= 2;
    tool((Box){ s.x0, s.y0, s.x0 + TOOL, s.y1 }, "<");
    tool((Box){ s.x1 - TOOL, s.y0, s.x1, s.y1 }, ">");
    Box well = { s.x0 + TOOL, s.y0, s.x1 - TOOL, s.y1 };
    draw_fill(well, wimp_rgb(w->def[36] == 255 ? 3 : w->def[36]));
    int32_t W = ex1 - ex0, vw = v.x1 - v.x0, len = well.x1 - well.x0;
    if (W > 0 && len > 0) {
      int32_t tw = (int32_t)((int64_t)len * vw / W); if (tw < 24) tw = 24; if (tw > len) tw = len;
      int32_t off = (int32_t)((int64_t)(len - tw) * (sx - ex0) / (W - vw > 0 ? W - vw : 1));
      if (off < 0) off = 0;
      if (off > len - tw) off = len - tw;
      draw_slab((Box){ well.x0 + off, well.y0 + 2, well.x0 + off + tw, well.y1 - 2 }, 0, wimp_rgb(w->def[37] == 255 ? 1 : w->def[37]));
    }
  }
  if ((f.vs || f.hs) && f.resize) tool((Box){ v.x1 + 2, o.y0 + 2, o.x1 - 2, v.y0 - 2 }, "r");
}

/* ------------------------------------------------------------------------------------------------ the icon bar */

static int32_t bar_x[MAXBAR];
static void bar_layout(void) {
  int32_t lx = 32, rx = scr_w() - 32;
  for (int k = 0; k < nbaricons; k++) {
    int32_t pos = rdw(baricons[k], 0); if (pos == 0x7FFFFFFF) continue;
    const uint8_t *ic = baricons[k] + 4; int32_t w = rdw(ic, 8) - rdw(ic, 0);
    if (pos == -2) { bar_x[k] = lx; lx += w + 24; } else { rx -= w; bar_x[k] = rx; rx -= 24; }
  }
}
static int bar_icon_at(int32_t x, int32_t y) {
  bar_layout();
  for (int k = 0; k < nbaricons; k++) {
    if (rdw(baricons[k], 0) == 0x7FFFFFFF) continue;
    const uint8_t *ic = baricons[k] + 4;
    if (x >= bar_x[k] && x < bar_x[k] + rdw(ic, 8) - rdw(ic, 0) && y < BAR_H) return k;
  }
  return -1;
}
static void draw_bar(void) {
  Box b = bar_box();
  draw_fill(b, wimp_rgb(1));
  draw_fill((Box){ b.x0, b.y1 - 2, b.x1, b.y1 }, wimp_rgb(7));
  bar_layout();
  for (int k = 0; k < nbaricons; k++) {
    if (rdw(baricons[k], 0) == 0x7FFFFFFF) continue;
    const uint8_t *ic = baricons[k] + 4;
    int32_t oy = BAR_H / 2 - (rdw(ic, 4) + rdw(ic, 12)) / 2;
    draw_icon(0, -1, ic, bar_x[k] - rdw(ic, 0), oy & ~1);
  }
}

/* ------------------------------------------------------------------------------------------------ menus */

static void entry_text(uint32_t e, char *t, int size) {
  uint32_t f = mem_rd32(e + 8);
  t[0] = 0;
  if (f & 0x100) mem_str(t, size, mem_rd32(e + 12), 0);
  else { int i = 0; for (; i < 12 && i < size - 1 && mem_rd8(e + 12 + (uint32_t)i) >= 32; i++) t[i] = (char)mem_rd8(e + 12 + (uint32_t)i); t[i] = 0; }
}

static void level_layout(Level *l, uint32_t m, int32_t x, int32_t y) {
  l->m = m; l->hl = -1;
  int32_t h = (int32_t)mem_rd32(m + 20), gap = (int32_t)mem_rd32(m + 24), w = (int32_t)mem_rd32(m + 16);
  if (h <= 0) h = 44;
  char t[128]; int n = 0;
  for (uint32_t e = m + 28; n < 64; e += 24) { entry_text(e, t, sizeof t); if ((int32_t)strlen(t) * 16 + 16 > w) w = (int32_t)strlen(t) * 16 + 16; n++; if (mem_rd32(e) & 0x80) break; }
  char title[64]; if (mem_rd32(m + 28) & 0x100) mem_str(title, sizeof title, mem_rd32(m), 0); else { int i = 0; for (; i < 12 && mem_rd8(m + (uint32_t)i) >= 32; i++) title[i] = (char)mem_rd8(m + (uint32_t)i); title[i] = 0; }
  if ((int32_t)strlen(title) * 16 + 16 > w) w = (int32_t)strlen(title) * 16 + 16;
  l->itemw = w; l->n = n;
  int32_t cy = y - 44;
  for (int k = 0; k < n; k++) {
    l->top[k] = cy; cy -= h; l->bottom[k] = cy; cy -= gap;
    if (mem_rd32(m + 28 + 24u * (uint32_t)k) & 2) cy -= 24;
  }
  int32_t W = w + 72;
  if (x + W > scr_w()) x = scr_w() - W;
  if (x < 0) x = 0;
  int32_t shift = 0;
  if (cy - 8 < BAR_H) shift = BAR_H - (cy - 8);
  if (y + shift > scr_h()) shift = scr_h() - y;
  for (int k = 0; k < n; k++) { l->top[k] += shift; l->bottom[k] += shift; }
  l->box = (Box){ x, cy - 8 + shift, x + W, y + shift };
}

static void draw_level(Level *l) {
  uint32_t m = l->m;
  Box keep = clip; clip = all_screen();
  draw_fill(l->box, wimp_rgb(0));
  draw_frame(l->box, wimp_rgb(7), 2);
  Box tb = { l->box.x0 + 2, l->box.y1 - 44, l->box.x1 - 2, l->box.y1 - 2 };
  uint8_t tfg = mem_rd8(m + 12), tbg = mem_rd8(m + 13);
  draw_fill(tb, wimp_rgb(tbg == 255 ? 2 : tbg));
  char title[64]; if (mem_rd32(m + 28) & 0x100) mem_str(title, sizeof title, mem_rd32(m), 0); else { int i = 0; for (; i < 12 && mem_rd8(m + (uint32_t)i) >= 32; i++) title[i] = (char)mem_rd8(m + (uint32_t)i); title[i] = 0; }
  draw_text((tb.x0 + tb.x1) / 2 - 8 * (int32_t)strlen(title), tb.y0 + 6, title, (int)strlen(title), wimp_rgb(tfg == 255 ? 7 : tfg));
  for (int k = 0; k < l->n; k++) {
    uint32_t e = m + 28 + 24u * (uint32_t)k, f = mem_rd32(e), sub = mem_rd32(e + 4), iflags = mem_rd32(e + 8);
    Box eb = { l->box.x0 + 2, l->bottom[k], l->box.x1 - 2, l->top[k] };
    int fg = (int)((iflags >> 24) & 15), bg = (int)((iflags >> 28) & 15);
    if (iflags & 0x400000) fg = 2;
    if (k == l->hl && !(iflags & 0x400000)) { int t = fg; fg = bg; bg = t; }
    draw_fill(eb, wimp_rgb(bg));
    char t[128]; entry_text(e, t, sizeof t);
    int32_t ty = (eb.y0 + eb.y1) / 2 - 16;
    draw_text(eb.x0 + 32, ty & ~1, t, (int)strlen(t), wimp_rgb(fg));
    if (f & 1) {                                                   /* a tick */
      for (int s = 0; s < 6; s++) draw_fill((Box){ eb.x0 + 6 + 2 * s, ty + 12 - 2 * s, eb.x0 + 10 + 2 * s, ty + 16 - 2 * s }, wimp_rgb(fg));
      for (int s = 0; s < 8; s++) draw_fill((Box){ eb.x0 + 18 + 2 * s, ty + 4 + 3 * s, eb.x0 + 22 + 2 * s, ty + 8 + 3 * s }, wimp_rgb(fg));
    }
    if (sub != 0xFFFFFFFFu) arrow(eb.x1 - 20, (eb.y0 + eb.y1) / 2, '>', wimp_rgb(fg));
    if (f & 2) for (int32_t x = eb.x0 + 8; x < eb.x1 - 8; x += 12) draw_fill((Box){ x, eb.y0 - 14, x + 6, eb.y0 - 10 }, wimp_rgb(7));
  }
  clip = keep;
}

static void paint(Box b);

static void close_levels(int from) {
  while (nlv > from) { Box b = lv[--nlv].box; paint(b); }
}

static void open_level(int at, uint32_t m, int32_t x, int32_t y) {
  close_levels(at);
  if (at >= 8 || m < 0x8000 || (m & 3) || !mem_mapped(m, 28)) return;
  caret_hide();
  level_layout(&lv[at], m, x, y);
  nlv = at + 1;
  draw_level(&lv[at]);
}

/* ------------------------------------------------------------------------------------------------ composing */

/* What lies under a box of the screen, drawn again: the background, the icon bar, each window's frame from the bottom
 * up, its work area asked of the task (through the core's invalid list), and the menus on top. */
static void paint(Box b) {
  if (!screen_on) return;
  caret_hide();
  b = box_and(b, all_screen());
  if (box_empty(&b)) return;
  Box keep = clip; clip = b;
  draw_fill(b, 0x77777700u);
  Box bb = box_and(b, bar_box());
  if (!box_empty(&bb)) { clip = bb; draw_bar(); clip = b; }
  for (int k = nstack - 1; k >= 0; k--) {
    int i = stack[k];
    Box o = wimp_outline(i);
    Box x = box_and(o, b);
    if (box_empty(&x)) continue;
    clip = x;
    draw_furniture(i);
    wimp_invalidate(i, x);
    clip = b;
  }
  clip = keep;
  for (int k = 0; k < nlv; k++) { Box x = box_and(lv[k].box, b); if (!box_empty(&x)) draw_level(&lv[k]); }
}

/* A window's frame alone (its scroll bars moved, its title changed), where nothing covers it. */
static void reframe(int i) {
  Box o = wimp_outline(i);
  Box pieces[64]; int n = 1; pieces[0] = o;
  int p = -1; for (int k = 0; k < nstack; k++) if (stack[k] == i) p = k;
  for (int k = 0; k < p; k++) {
    Box occ = wimp_outline(stack[k]); Box nb[64]; int m = 0;
    for (int j = 0; j < n; j++) { Box q[4]; int c = box_minus(pieces[j], occ, q); for (int r = 0; r < c && m < 64; r++) nb[m++] = q[r]; }
    memcpy(pieces, nb, sizeof nb[0] * (size_t)m); n = m;
  }
  Box keep = clip;
  for (int j = 0; j < n; j++) { clip = pieces[j]; draw_furniture(i); }
  clip = keep;
  for (int k = 0; k < nlv; k++) { Box x = box_and(lv[k].box, o); if (!box_empty(&x)) draw_level(&lv[k]); }
}

/* ------------------------------------------------------------------------------------------------ the back end */

static int scr_start(void) {
  if (started) return 0;
  started = 1;
  win_wimp_mode = 1;
  ensure_screen();
  wlog("  (the single-screen Wimp: %dx%d, %s)", cur_mode.xres, cur_mode.yres, screen_on ? "on" : "no screen");
  if (!screen_on) return -1;
  paint(all_screen());
  return 0;
}

static void scr_opened(int i, int first) {
  (void)first;
  caret_hide();
  Box o = wimp_outline(i);
  if (shown[i] && !memcmp(&last[i], &o, sizeof o)) reframe(i);
  else { if (shown[i]) paint(last[i]); paint(o); }
  last[i] = o; shown[i] = 1;
}

static void scr_closed(int i) { if (shown[i]) { shown[i] = 0; caret_hide(); paint(last[i]); } }
static void scr_retitle(int i) { if (wins[i].open) { caret_hide(); reframe(i); } }

static void scr_flush(void) {
  if (task_name[0] && strcmp(title_now, task_name)) { snprintf(title_now, sizeof title_now, "%s", task_name); win_set_title(title_now); }
  screen_present(1);
}

static void scr_iconbar(int icon, int op) {
  (void)icon; (void)op;
  if (!started) return;
  caret_hide();
  Box keep = clip; clip = bar_box(); draw_bar(); clip = keep;
}

static void scr_menu(uint32_t tree, int32_t x, int32_t y) {
  if (!tree) { close_levels(0); return; }
  if (nlv && lv[0].m == tree) { draw_level(&lv[0]); return; }     /* shown again where it is (adjust kept it) */
  open_level(0, tree, x, y);
}

static void scr_submenu(uint32_t sub, int32_t x, int32_t y) {
  int at = nlv; for (int k = 0; k < nlv; k++) if (lv[k].hl >= 0 && mem_rd32(lv[k].m + 28 + 24u * (uint32_t)lv[k].hl + 4) == sub) at = k + 1;
  open_level(at, sub, x, y);
}

static int scr_overlays(Box *o, int max) {
  int n = 0;
  if (n < max) o[n++] = bar_box();
  for (int k = 0; k < nlv && n < max; k++) o[n++] = lv[k].box;
  return n;
}

static void scr_pointer(PointerInfo *p) {
  p->x = px; p->y = py; p->buttons = pbuttons; p->window = 0xFFFFFFFFu; p->icon = -1;
  if (py < BAR_H) { int k = bar_icon_at(px, py); p->window = 0xFFFFFFFEu; p->icon = k < 0 ? -1 : tasks_slot() == 0xF ? k : tasks_slot() * MAXBAR + k; return; }
  int i = wimp_window_at(px, py);
  if (i >= 0) {
    p->window = wins[i].handle;
    Box v = win_visible(&wins[i]);
    p->icon = px >= v.x0 && px < v.x1 && py >= v.y0 && py < v.y1 ? wimp_which_icon(i, px, py) : -3;
  }
}

static void scr_drag(int type, const Box *box, const Box *bounds) {
  if (type < 0) { drag.type = 0; if (grab.kind == 5) grab.kind = 0; return; }
  drag.type = type; drag.box = *box; drag.bounds = *bounds; drag.x0 = px; drag.y0 = py;
  grab.kind = 5;
  if (!pbuttons) {                                                /* already released: it ends at once */
    BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_DRAG_END; e.box = *box; emit(&e); grab.kind = 0; drag.type = 0;
  }
}

/* The caret moved: the windows that lost and gained the input focus have their title bars coloured again. */
static int focus_was = -1;
static void scr_focus(int i) {
  if (focus_was >= 0 && focus_was != i && wins[focus_was].used && wins[focus_was].open) { caret_hide(); reframe(focus_was); }
  if (i >= 0 && wins[i].used && wins[i].open) { caret_hide(); reframe(i); }
  focus_was = i;
}

/* The menu entry at a point: its level and index, or -1. */
static int menu_hit(int32_t x, int32_t y, int *level) {
  for (int k = nlv - 1; k >= 0; k--) {
    Level *l = &lv[k];
    if (x < l->box.x0 || x >= l->box.x1 || y < l->box.y0 || y >= l->box.y1) continue;
    *level = k;
    for (int j = 0; j < l->n; j++) if (y < l->top[j] && y >= l->bottom[j]) return j;
    return -2;
  }
  return -1;
}

static void menu_hover(int32_t x, int32_t y) {
  int k, j = menu_hit(x, y, &k);
  if (j < 0) return;
  Level *l = &lv[k];
  if (l->hl == j) return;
  int old = l->hl; l->hl = j;
  close_levels(k + 1);
  if (menu_win >= 0 && k + 1 >= nlv) wimp_close_menus_window_only();
  (void)old;
  draw_level(l);
  uint32_t e = l->m + 28 + 24u * (uint32_t)j, f = mem_rd32(e), sub = mem_rd32(e + 4), iflags = mem_rd32(e + 8);
  if (sub == 0xFFFFFFFFu || (iflags & 0x400000)) return;
  int32_t sx = l->box.x1 - 4, sy = l->top[j] + 44;
  if (f & 8) {                                                    /* a menu warning: the task makes the submenu */
    BeEvent ev; memset(&ev, 0, sizeof ev); ev.kind = BE_MENU_WARN; ev.sub = sub; ev.x = sx; ev.y = sy;
    for (int d = 0; d <= k; d++) ev.path[d] = lv[d].hl;
    ev.npath = k + 1;
    emit(&ev);
    return;
  }
  int w = wimp_by_handle(sub);
  if (w >= 0) wimp_open_menu_window(w, sx, sy);
  else open_level(k + 1, sub, sx, sy);
}

static void geom_of(int i, int32_t *g) {
  for (int k = 0; k < 6; k++) g[k] = rdw(wins[i].def, 4 * k);
  g[6] = -1;
}

static void open_request(int i, const int32_t *g) {
  BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_OPEN; e.win = i; memcpy(e.geom, g, sizeof e.geom); emit(&e);
}

/* A scroll by the tools: Scroll_Request when the window asks for them (flags bits 8 and 9), else an open request. */
static void scroll(int i, int dx, int dy, int page) {
  Win *w = &wins[i]; uint32_t f = win_flags(w);
  int32_t g[7]; geom_of(i, g);
  if (f & 0x300) {
    BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_SCROLL; e.win = i; memcpy(e.geom, g, sizeof g);
    e.x = dx * (page ? 2 : 1); e.y = dy * (page ? 2 : 1); emit(&e);
    return;
  }
  int32_t vw = g[2] - g[0], vh = g[3] - g[1];
  g[4] += dx * (page ? vw : 32); g[5] += dy * (page ? vh : 32);
  open_request(i, g);
}

static void press(int32_t x, int32_t y, int buttons) {
  BeEvent e; memset(&e, 0, sizeof e);
  e.x = x; e.y = y; e.buttons = buttons;
  /* Menus first: a choice, or a click outside them closes them. */
  if (nlv) {
    int k, j = menu_hit(x, y, &k);
    if (j >= 0) {
      uint32_t ent = lv[k].m + 28 + 24u * (uint32_t)j;
      if (mem_rd32(ent + 8) & 0x400000) return;
      lv[k].hl = j;
      e.kind = BE_MENU; for (int d = 0; d <= k; d++) e.path[d] = lv[d].hl; e.npath = k + 1;
      if (!(buttons & 1)) wimp_close_menus();
      emit(&e);
      return;
    }
    if (j == -2) return;
    int in_box = menu_win >= 0 && wimp_window_at(x, y) == menu_win;
    if (!in_box) { wimp_close_menus(); e.kind = BE_MENU_GONE; emit(&e); return; }
  } else if (menu_win >= 0 && wimp_window_at(x, y) != menu_win) { wimp_close_menus(); e.kind = BE_MENU_GONE; emit(&e); return; }
  if (y < BAR_H) {
    int k = bar_icon_at(x, y);
    if (k >= 0) { e.kind = BE_ICONBAR; e.icon = tasks_slot() == 0xF ? k : tasks_slot() * MAXBAR + k; emit(&e); }
    return;
  }
  int i = wimp_window_at(x, y);
  if (i < 0) return;
  Win *w = &wins[i];
  Box v = win_visible(w), o = wimp_outline(i);
  if (x >= v.x0 && x < v.x1 && y >= v.y0 && y < v.y1) { e.kind = BE_PRESS; e.win = i; emit(&e); return; }
  Furn f = furniture(i);
  int32_t g[7]; geom_of(i, g);
  if (f.title && y >= v.y1) {
    int32_t lx = o.x0 + 2, rx = o.x1 - 2;
    if (f.back) { if (x < lx + TOOL) { g[6] = -2; open_request(i, g); return; } lx += TOOL; }
    if (f.close) { if (x < lx + TOOL) { e.kind = BE_CLOSE; e.win = i; emit(&e); return; } lx += TOOL; }
    if (f.toggle && x >= rx - TOOL) {
      int32_t ex0 = rdw(w->def, 40), ey0 = rdw(w->def, 44), ex1 = rdw(w->def, 48), ey1 = rdw(w->def, 52);
      int32_t W = ex1 - ex0, H = ey1 - ey0, maxw = scr_w() - 80, maxh = scr_h() - BAR_H - 100;
      if (W > maxw) W = maxw;
      if (H > maxh) H = maxh;
      g[0] = 20; g[3] = scr_h() - 60; g[2] = g[0] + W; g[1] = g[3] - H;
      open_request(i, g); return;
    }
    grab.kind = 1; grab.win = i; grab.x = x; grab.y = y; memcpy(grab.geom, g, sizeof g);
    g[6] = -1; open_request(i, g);                                 /* raised at once */
    return;
  }
  if (f.vs && x >= v.x1) {
    if (y < v.y0) { grab.kind = 2; grab.win = i; grab.x = x; grab.y = y; memcpy(grab.geom, g, sizeof g); return; }
    if (y >= v.y1 - TOOL) { scroll(i, 0, buttons & 1 ? -1 : 1, 0); return; }
    if (y < v.y0 + TOOL) { scroll(i, 0, buttons & 1 ? 1 : -1, 0); return; }
    grab.kind = 3; grab.win = i; grab.x = x; grab.y = y; memcpy(grab.geom, g, sizeof g);
    return;
  }
  if (f.hs && y < v.y0) {
    if (x < v.x0 + TOOL) { scroll(i, buttons & 1 ? 1 : -1, 0, 0); return; }
    if (x >= v.x1 - TOOL) { scroll(i, buttons & 1 ? -1 : 1, 0, 0); return; }
    grab.kind = 4; grab.win = i; grab.x = x; grab.y = y; memcpy(grab.geom, g, sizeof g);
    return;
  }
}

static void move_to(int32_t x, int32_t y) {
  if (nlv) menu_hover(x, y);
  if (grab.kind == 5 && drag.type) {
    BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_MOVE; e.x = x; e.y = y; emit(&e);
    return;
  }
  if (!grab.kind) { BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_MOVE; e.x = x; e.y = y; emit(&e); }
}

static void release(int32_t x, int32_t y, int buttons) {
  BeEvent e; memset(&e, 0, sizeof e);
  e.x = x; e.y = y; e.buttons = buttons;
  int32_t dx = x - grab.x, dy = y - grab.y;
  int32_t g[7]; memcpy(g, grab.geom, sizeof g);
  switch (grab.kind) {
    case 1: if (dx || dy) { g[0] += dx; g[2] += dx; g[1] += dy; g[3] += dy; g[6] = -1; open_request(grab.win, g); } break;
    case 2: if (dx || dy) { g[2] += dx; g[1] += dy; if (g[2] - g[0] < 100) g[2] = g[0] + 100; if (g[3] - g[1] < 100) g[1] = g[3] - 100; g[6] = -1; open_request(grab.win, g); } break;
    case 3: case 4: {
      Win *w = &wins[grab.win]; Box v = win_visible(w);
      if (grab.kind == 3) {
        int32_t H = rdw(w->def, 52) - rdw(w->def, 44), len = v.y1 - v.y0 - 2 * TOOL;
        if (len > 0 && dy) { g[5] += (int32_t)((int64_t)dy * H / len); open_request(grab.win, g); }
        else if (!dy) { int32_t vh = v.y1 - v.y0; g[5] += y > (v.y0 + v.y1) / 2 ? vh : -vh; open_request(grab.win, g); }
      } else {
        int32_t W = rdw(w->def, 48) - rdw(w->def, 40), len = v.x1 - v.x0 - 2 * TOOL;
        if (len > 0 && dx) { g[4] += (int32_t)((int64_t)dx * W / len); open_request(grab.win, g); }
        else if (!dx) { int32_t vw = v.x1 - v.x0; g[4] += x > (v.x0 + v.x1) / 2 ? vw : -vw; open_request(grab.win, g); }
      }
      break;
    }
    case 5:
      if (drag.type) {
        e.kind = BE_DRAG_END;
        int32_t mx = x - drag.x0, my = y - drag.y0;
        e.box = (Box){ drag.box.x0 + mx, drag.box.y0 + my, drag.box.x1 + mx, drag.box.y1 + my };
        drag.type = 0;
        emit(&e);
      }
      break;
    default: e.kind = BE_RELEASE; emit(&e); break;
  }
  grab.kind = 0;
}

static void handle(const WinInput *in) {
  px = in->x; py = in->y;
  switch (in->kind) {
    case 1: pbuttons |= in->buttons; press(in->x, in->y, in->buttons); break;
    case 2: pbuttons &= ~in->buttons; release(in->x, in->y, in->buttons); break;
    case 3: pbuttons = in->buttons; move_to(in->x, in->y); break;
    case 4: { BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_KEY; e.key = in->key; emit(&e); break; }
  }
}

void screen_inject(int32_t x, int32_t y, int buttons) {
  if (npending > 60) return;
  pending[npending++] = (WinInput){ 3, x, y, 0, 0 };
  pending[npending++] = (WinInput){ 1, x, y, buttons, 0 };
  pending[npending++] = (WinInput){ 2, x, y, buttons, 0 };
}

/* One of them alone (a script's down, move and up): a stroke, the button held between. */
void screen_inject_one(int kind, int32_t x, int32_t y, int buttons) {
  if (npending > 62) return;
  pending[npending++] = (WinInput){ kind, x, y, buttons, 0 };
}

static int scr_poll(int timeout_cs, BeEvent *e) {
  for (int round = 0; round < 2; round++) {
    if (nout) { *e = out[0]; memmove(out, out + 1, sizeof out[0] * (size_t)--nout); return 1; }
    WinInput in;
    if (npending) { in = pending[0]; memmove(pending, pending + 1, sizeof pending[0] * (size_t)--npending); handle(&in); continue; }
    if (win_input(&in)) { handle(&in); continue; }
    if (round) break;
    if (win_is_open()) win_poll(timeout_cs * 10);
    else tasks_receive(timeout_cs * 10);
    if (win_input(&in)) handle(&in);
    round = -1;
    if (!nout) return 0;
  }
  if (nout) { *e = out[0]; memmove(out, out + 1, sizeof out[0] * (size_t)--nout); return 1; }
  return 0;
}

const WimpBackend wimp_screen_backend = {
  .name = "screen", .shared_screen = 1, .start = scr_start, .opened = scr_opened, .closed = scr_closed,
  .retitle = scr_retitle, .flush = scr_flush, .poll = scr_poll, .menu = scr_menu, .submenu = scr_submenu,
  .iconbar = scr_iconbar, .pointer = scr_pointer, .drag = scr_drag, .focus = scr_focus, .overlays = scr_overlays,
};
