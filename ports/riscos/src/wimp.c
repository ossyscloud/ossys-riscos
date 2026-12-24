/* The Wimp proper, kept by the personality: RISC OS's own WindowManager is never run (it owns a whole screen); its
 * SWIs come here. Windows and their icons (validation strings, indirected data), templates, the redraw rectangle
 * list, the caret, menus as RISC OS blocks, Wimp_Poll's queue with its mask and idle time, and messages, within the
 * task and to other tasks through the channel (wimp_tasks.c). What shows the windows and brings input is a back end
 * (wimp.h): the recording one (a log and a script, for tests), the single-screen one (every window of the task in
 * one OSSys window), or OSSys's own windows, one a RISC OS window (wimp_ossys.c). Every call is written to a log:
 *   RISCOS_WIMP         the back end: "record", "screen" or "ossys" (by default ossys when a desktop is there and no
 *                       script, else screen, else record)
 *   RISCOS_WIMP_LOG     where the log goes: a host file, or "-" for standard error
 *   RISCOS_WIMP_SCRIPT  a host file of events, one a line (wimp_record.c)
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "wimp.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define WIMP_VERSION 585u               /* what Wimp_Initialise answers: RISC OS 5.30's WindowManager is 5.85 */

static const char *const names[64] = {
  "Initialise", "CreateWindow", "CreateIcon", "DeleteWindow", "DeleteIcon", "OpenWindow", "CloseWindow", "Poll",
  "RedrawWindow", "UpdateWindow", "GetRectangle", "GetWindowState", "GetWindowInfo", "SetIconState", "GetIconState",
  "GetPointerInfo", "DragBox", "ForceRedraw", "SetCaretPosition", "GetCaretPosition", "CreateMenu", "DecodeMenu",
  "WhichIcon", "SetExtent", "SetPointerShape", "OpenTemplate", "CloseTemplate", "LoadTemplate", "ProcessKey",
  "CloseDown", "StartTask", "ReportError", "GetWindowOutline", "PollIdle", "PlotIcon", "SetMode", "SetPalette",
  "ReadPalette", "SetColour", "SendMessage", "CreateSubMenu", "SpriteOp", "BaseOfSprites", "BlockCopy", "SlotSize",
  "ReadPixTrans", "ClaimFreeMemory", "CommandWindow", "TextColour", "TransferBlock", "ReadSysInfo", "SetFontColours",
  "GetMenuState", "RegisterFilter", "AddMessages", "RemoveMessages", "SetColourMapping", "TextOp", "SetWatchdogState",
  "Extend", "ResizeIcon", "AutoScroll", 0, 0,
};

/* The Wimp's sixteen colours, as RISC OS 3 to 5 set them (&BBGGRR00). */
const uint32_t wimp_palette[16] = {
  0xFFFFFF00, 0xDDDDDD00, 0xBBBBBB00, 0x99999900, 0x77777700, 0x55555500, 0x33333300, 0x00000000,
  0x99440000, 0x00EEEE00, 0x00CC0000, 0x0000DD00, 0xBBEEEE00, 0x00885500, 0x00BBFF00, 0xFFBB0000,
};

Win wins[MAXWIN];
int nwins;
int stack[MAXWIN], nstack;
uint8_t baricons[MAXBAR][36];
int nbaricons;
int wimp_inited;
uint32_t task_handle = 0x00010001u;
static int polled_since_start;                    /* whether the task has called Wimp_Poll since its Wimp_Initialise */
char task_name[64];
int menu_win = -1;
uint32_t menu_tree;
uint32_t pool, rompool;
const WimpBackend *be = &wimp_record_backend;

static FILE *logf;
static struct { uint32_t code, r12; } filters[8][8];   /* by type: pre (0), post (1), ... */
static int nfilters[8];
static uint32_t msgs[64]; static int nmsgs; static int all_msgs;
static uint32_t next_ref = 0x100;

/* Events waiting: the redraws the Wimp makes itself, input, messages. */
typedef struct { uint32_t reason; uint8_t block[256]; } Event;
static Event queue[64]; static int nqueue;
static int quit_sent;

/* A window closed (by the task, or by the Wimp with the menu tree it was opened in) has nothing left waiting that asks
 * it to open: on RISC OS an Open_Window_Request is only ever for a window that is open. One left in the queue by the
 * desktop's move or raise would otherwise open it again after it closed: a menu's dialogue box then came back as a
 * window of its own, which Escape and a click elsewhere no longer close. */
static void drop_open_requests(int i) {
  uint32_t h = wins[i].handle;
  for (int k = 0; k < nqueue;) {
    if (queue[k].reason == 2 && (uint32_t)rdw(queue[k].block, 0) == h) {
      memmove(queue + k, queue + k + 1, sizeof queue[0] * (size_t)(nqueue - k - 1)); nqueue--;
      wlog("  (Open_Window_Request for &%X dropped: closed)", h);
    } else k++;
  }
  wins[i].held = 0;
}

/* ------------------------------------------------------------------------------------------------ the log */

void wlog(const char *fmt, ...) {
  if (!logf) return;
  va_list ap; va_start(ap, fmt); vfprintf(logf, fmt, ap); va_end(ap);
  fputc('\n', logf); fflush(logf);
}

static void wimp_setup(void) {
  static int done;
  if (done) return;
  done = 1;
  const char *l = getenv("RISCOS_WIMP_LOG");
  if (l && !strcmp(l, "-")) logf = stderr;
  else if (l && *l) logf = fopen(l, "w");
  const char *b = getenv("RISCOS_WIMP");
  if (b && !strcasecmp(b, "screen")) be = &wimp_screen_backend;
  else if (b && !strcasecmp(b, "record")) be = &wimp_record_backend;
  else if (b && !strcasecmp(b, "ossys")) be = &wimp_ossys_backend;
  else if (!script_active()) {
#ifdef __wasm__
    be = &wimp_ossys_backend;
#endif
  }
}

/* The back end starts with the task (Wimp_Initialise), not at a Wimp SWI of a program that is not one (the
 * SharedCLibrary asks Wimp_ReadSysInfo 0 whether the desktop is running). */
static void wimp_start(void) {
  static int started;
  if (started) return;
  started = 1;
  wimp_setup();
  /* OSSys's windows need a desktop; without one, the single screen (which needs a desktop too), then none. */
  if (be == &wimp_ossys_backend && be->start()) be = &wimp_screen_backend;
  if (be->start()) { be = &wimp_record_backend; be->start(); }
}

static char *str_at(uint32_t a, char *buf, int size) { if (!a || a == 0xFFFFFFFFu) snprintf(buf, (size_t)size, "-"); else mem_str(buf, size, a, 0); return buf; }

/* An icon's text, for the log: indirected or not. */
static void icon_desc(const uint8_t *ic, char *out, int size) {
  uint32_t flags = (uint32_t)rdw(ic, 16);
  out[0] = 0;
  if (!(flags & 1) && !(flags & 2)) return;
  if (flags & 0x100) {
    char t[128], v[128]; str_at((uint32_t)rdw(ic, 20), t, sizeof t); str_at((uint32_t)rdw(ic, 24), v, sizeof v);
    if (flags & 1) snprintf(out, (size_t)size, "\"%s\"%s%s", t, (uint32_t)rdw(ic, 24) + 1 > 1 ? " valid=" : "", (uint32_t)rdw(ic, 24) + 1 > 1 ? v : "");
    else snprintf(out, (size_t)size, "sprite \"%s\"", t);
  } else {
    char t[13]; int i = 0; for (; i < 12 && ic[20 + i] >= 32; i++) t[i] = (char)ic[20 + i]; t[i] = 0;
    snprintf(out, (size_t)size, (flags & 1) ? "\"%s\"" : "sprite \"%s\"", t);
  }
}

/* ------------------------------------------------------------------------------------------------ boxes */

int box_minus(Box a, Box b, Box out[4]) {
  Box i = box_and(a, b);
  if (box_empty(&i)) { out[0] = a; return 1; }
  int n = 0;
  if (a.y1 > i.y1) out[n++] = (Box){ a.x0, i.y1, a.x1, a.y1 };
  if (i.y0 > a.y0) out[n++] = (Box){ a.x0, a.y0, a.x1, i.y0 };
  if (i.x0 > a.x0) out[n++] = (Box){ a.x0, i.y0, i.x0, i.y1 };
  if (a.x1 > i.x1) out[n++] = (Box){ i.x1, i.y0, a.x1, i.y1 };
  return n;
}

/* ------------------------------------------------------------------------------------------------ windows */

int wimp_by_handle(uint32_t h) {
  for (int i = 0; i < nwins; i++) if (wins[i].used && wins[i].handle == h) return i;
  return -1;
}
uint32_t wimp_handle_of(int i) { return ((uint32_t)tasks_slot() << 20) + 1u + 0x100u * (uint32_t)i; }

static err_t bad_window(uint32_t h) { return mkerr(0x288, "Illegal window handle (&%X)", h); }

void wimp_invalidate(int i, Box b) {
  Win *w = &wins[i];
  if (!w->open) return;
  b = box_and(b, win_visible(w));
  if (box_empty(&b)) return;
  for (int k = 0; k < w->ninval; k++) {                /* within one already there: nothing new */
    Box *o = &w->inval[k];
    if (b.x0 >= o->x0 && b.y0 >= o->y0 && b.x1 <= o->x1 && b.y1 <= o->y1) return;
  }
  if (w->ninval == MAXINVAL) {                          /* too many: one box round them all */
    Box u = b;
    for (int k = 0; k < w->ninval; k++) {
      Box *o = &w->inval[k];
      if (o->x0 < u.x0) u.x0 = o->x0;
      if (o->y0 < u.y0) u.y0 = o->y0;
      if (o->x1 > u.x1) u.x1 = o->x1;
      if (o->y1 > u.y1) u.y1 = o->y1;
    }
    w->inval[0] = u; w->ninval = 1;
    return;
  }
  w->inval[w->ninval++] = b;
}
static void invalidate_all(int i) { wimp_invalidate(i, (Box){ -0x7FFFFFF, -0x7FFFFFF, 0x7FFFFFF, 0x7FFFFFF }); }

void wimp_expose(Box b) { for (int k = nstack - 1; k >= 0; k--) wimp_invalidate(stack[k], b); }

Box wimp_outline(int i) {
  Win *w = &wins[i];
  Box o = win_visible(w);
  uint32_t f = win_flags(w);
  int newfmt = (f & 0x80000000u) != 0;
  int title = newfmt ? (f & (1u << 26)) != 0 : (f & 1) != 0;
  int vs = newfmt ? (f & (1u << 28)) != 0 : (f & 4) != 0;
  int hs = newfmt ? (f & (1u << 30)) != 0 : (f & 8) != 0;
  int border = !(f & 0x20) || title || vs || hs;       /* panes without furniture have none */
  if (border) { o.x0 -= 2; o.y0 -= 2; o.x1 += 2; o.y1 += 2; }
  if (title) o.y1 += 40;
  if (vs) o.x1 += 40;
  if (hs) o.y0 -= 40;
  return o;
}

int wimp_window_at(int32_t x, int32_t y) {
  for (int k = 0; k < nstack; k++) {
    Box o = wimp_outline(stack[k]);
    if (x >= o.x0 && x < o.x1 && y >= o.y0 && y < o.y1) return stack[k];
  }
  return -1;
}

static void stack_group(void);
static void stack_remove(int i) {
  for (int k = 0; k < nstack; k++) if (stack[k] == i) { memmove(stack + k, stack + k + 1, sizeof stack[0] * (size_t)(nstack - k - 1)); nstack--; return; }
}
/* Places a window in the stack as "behind" says: -1 the top, -2 the bottom, -3 where it is, else under that window. */
static void stack_place(int i, int32_t behind) {
  int was = 0; for (int k = 0; k < nstack; k++) if (stack[k] == i) was = 1;
  if (was && (behind == -3 || (behind != -1 && behind != -2 && wimp_by_handle((uint32_t)behind) == i))) return;   /* (behind itself: where it is) */
  stack_remove(i);
  int at = 0;
  if (behind == -2) at = nstack;
  else if (behind == -3) at = 0;
  else if (behind != -1) { int j = wimp_by_handle((uint32_t)behind); for (int k = 0; k < nstack; k++) if (stack[k] == j) at = k + 1; }
  memmove(stack + at + 1, stack + at, sizeof stack[0] * (size_t)(nstack - at));
  stack[at] = i; nstack++;
  stack_group();
}
static int stack_pos(int i) { for (int k = 0; k < nstack; k++) if (stack[k] == i) return k; return -1; }

/* Nested windows (Wimp_OpenWindow with "TASK" in R2): a window's children are stacked among themselves directly above
 * it, wherever it goes in the stack, as RISC OS keeps them within their parent. A child whose parent is not open stands
 * where it is. */
static int nest_parent(int i) { int p = wins[i].nest_in - 1; return p >= 0 && wins[p].used && wins[p].open ? p : -1; }
static int grouped[MAXWIN], ngrouped;
static void group_put(int i, int depth) {
  for (int k = 0; k < nstack && depth < 8; k++) if (nest_parent(stack[k]) == i) group_put(stack[k], depth + 1);
  grouped[ngrouped++] = i;
}
static void stack_group(void) {
  int any = 0; for (int k = 0; k < nstack; k++) if (wins[stack[k]].nest_in) any = 1;
  if (!any) return;
  ngrouped = 0;
  for (int k = 0; k < nstack; k++) if (nest_parent(stack[k]) < 0) group_put(stack[k], 0);
  if (ngrouped == nstack) memcpy(stack, grouped, sizeof stack[0] * (size_t)nstack);
}
int wimp_top(void) { for (int k = 0; k < nstack; k++) if (nest_parent(stack[k]) < 0) return stack[k]; return -1; }
int wimp_above(int i) {
  int p = nest_parent(i);
  for (int k = stack_pos(i) - 1; k >= 0; k--) if (nest_parent(stack[k]) == p) return stack[k];
  return -1;
}

/* On the desktop each window is drawn apart, but what RISC OS's Wimp leaves out of a redraw under a window's panes and
 * the windows nested in them (a toolbar, a pane of details kept over the window) is left out here too: a task may
 * count on it (a list drawn below its toolbar, from the rectangle's top). Those are the windows directly above it in
 * the stack that are panes (flag bit 5) or nested in it or in one of them: their outlines, in occ; how many. */
static int over_panes(int i, Box *occ) {
  int run[MAXWIN], nrun = 0, n = 0;
  run[nrun++] = i;
  for (int k = stack_pos(i) - 1; k >= 0; k--) {
    int j = stack[k], in = (win_flags(&wins[j]) & 0x20) != 0;
    for (int q = wins[j].nest_in - 1, d = 0; q >= 0 && d < 16 && !in; q = wins[q].nest_in - 1, d++)
      for (int r = 0; r < nrun; r++) if (run[r] == q) in = 1;
    if (!in) break;
    run[nrun++] = j; occ[n++] = wimp_outline(j);
  }
  return n;
}
/* A pane, or a nested window, moved off or closed: what it covered of the windows below it is drawn again. */
static int pane_like(int i) { return (win_flags(&wins[i]) & 0x20) || wins[i].nest_in; }
static void uncover(int i, Box o) {
  if (be->shared_screen || !pane_like(i)) return;
  for (int k = stack_pos(i) + 1; k < nstack; k++) wimp_invalidate(stack[k], o);
}

/* The pieces of a box of window i that show: within its visible area, below nothing above it (on a shared screen),
 * and under no overlay of the back end's. */
static int visible_pieces(int i, const Box *from, int nfrom, Box *out, int max) {
  static Box a[512], b[512];
  int na = 0;
  Box vis = win_visible(&wins[i]);
  for (int k = 0; k < nfrom && na < 512; k++) { Box x = box_and(from[k], vis); if (!box_empty(&x)) a[na++] = x; }
  Box occ[MAXWIN + 32]; int nocc = 0;
  if (be->shared_screen) { int p = stack_pos(i); for (int k = 0; k < p; k++) occ[nocc++] = wimp_outline(stack[k]); }
  else nocc = over_panes(i, occ);
  if (be->overlays) nocc += be->overlays(occ + nocc, 32);
  for (int o = 0; o < nocc; o++) {
    int nb = 0;
    for (int k = 0; k < na; k++) {
      Box p[4]; int n = box_minus(a[k], occ[o], p);
      for (int j = 0; j < n && nb < 512; j++) b[nb++] = p[j];
    }
    memcpy(a, b, sizeof a[0] * (size_t)nb); na = nb;
  }
  if (na > max) na = max;
  memcpy(out, a, sizeof a[0] * (size_t)na);
  return na;
}

int wimp_pieces(int i, const Box *from, int nfrom, Box *out, int max) { return visible_pieces(i, from, nfrom, out, max); }

/* The program's screen, opened at the first redraw: a 16-million-colour "desktop" of 1024 by 768 pixels at two OS
 * units a pixel (OSSys's windows: the desktop's size), which is what the program is told it runs in. */
int wimp_scr_w = 1024, wimp_scr_h = 768;
void ensure_screen(void) {
  /* (A screen a program turned on before it became a Wimp task, as SpriteExtend does when RMEnsured at its start, is
   * in another mode: the Wimp's mode is selected all the same, as RISC OS's desktop has its own.) */
  if (screen_on && cur_mode.xres == wimp_scr_w && cur_mode.yres == wimp_scr_h && cur_mode.log2bpp == 5) return;
  uint32_t b = KBUF_BASE + 0x5000;
  uint32_t sel[] = { 1, (uint32_t)wimp_scr_w, (uint32_t)wimp_scr_h, 5, 0xFFFFFFFFu, 4, 1, 5, 1, 0xFFFFFFFFu };
  mem_write(b, sel, sizeof sel);
  uint32_t r[16]; memcpy(r, cpu.r, sizeof r);
  screen_wimp_selecting = 1;
  cpu.r[0] = 0; cpu.r[1] = b; swi_call(0x65);
  screen_wimp_selecting = 0;
  memcpy(cpu.r, r, sizeof r);
  /* As RISC OS's Wimp sets it: VDU 5 characters 16 by 32 OS units, whatever the mode's eigen factors. */
  static const uint8_t size[] = { 23, 17, 7, 6, 0, 0, 0, 0, 0, 0 };
  uint8_t q[10]; memcpy(q, size, sizeof q);
  int px = 16 >> cur_mode.xeig, py = 32 >> cur_mode.yeig;
  q[4] = (uint8_t)px; q[6] = (uint8_t)py;
  for (int k = 0; k < 10; k++) vdu_wrch(q[k]);
}

static void vdu_word(uint8_t code, int n, const int32_t *v) {
  vdu_wrch(code);
  for (int i = 0; i < n; i++) { vdu_wrch((uint8_t)v[i]); vdu_wrch((uint8_t)(v[i] >> 8)); }
}

static err_t set_wimp_colour(uint32_t c) {
  uint32_t r[16]; memcpy(r, cpu.r, sizeof r);
  cpu.r[0] = wimp_palette[c & 15]; cpu.r[3] = (c & 128) ? 0x80 : 0; cpu.r[4] = (c >> 4) & 7;
  err_t e = swi_call(0x40743);                                  /* ColourTrans_SetGCOL */
  memcpy(cpu.r, r, sizeof r);
  return e;
}

/* The redraw (or update) under way: its rectangles, handed out one at a time. */
static Box rlist[256]; static int rn, rpos, rwin = -1, rfill;
static Box rcur; static int rhave;

static void redraw_begin(int i, const Box *from, int nfrom, int fill) {
  caret_hide();
  rn = visible_pieces(i, from, nfrom, rlist, 256); rpos = 0; rwin = i; rfill = fill; rhave = 0;
  if (rn) { ensure_screen(); if (be->fetch) be->fetch(i); }
}

static void draw_icons_in(int i, Box r) {
  Win *w = &wins[i];
  clip = r;
  for (int k = 0; k < w->nicons; k++) {
    const uint8_t *ic = w->icons[k];
    if ((uint32_t)rdw(ic, 16) & 0x800000) continue;
    Box ib = { rdw(ic, 0) + win_wx(w), rdw(ic, 4) + win_wy(w), rdw(ic, 8) + win_wx(w), rdw(ic, 12) + win_wy(w) };
    Box x = box_and(ib, r);
    if (!box_empty(&x)) draw_icon(w, k, ic, win_wx(w), win_wy(w));
  }
}

/* Hands out the next rectangle: the graphics window set to it and the background filled (a redraw, not an update).
 * The icons of the rectangle before are drawn first, over what the task drew there, as RISC OS's Wimp draws them, in
 * an update as in a redraw: the Toolbox shows a gadget's new text (a display field's) by an update of its box that
 * draws nothing itself. 0 when there are no more. */
static int redraw_next(uint32_t blk) {
  if (rhave && rwin >= 0) draw_icons_in(rwin, rcur);
  if (rhave && be->present) be->present(rwin, &rcur);
  rhave = 0;
  if (rwin < 0 || rpos >= rn) { vdu_wrch(26); rwin = -1; return 0; }
  Win *w = &wins[rwin];
  Box r = rlist[rpos++];
  int32_t g[4] = { r.x0, r.y0, r.x1 - 1, r.y1 - 1 };
  vdu_wrch(26);
  vdu_word(24, 4, g);
  /* RISC OS's Wimp leaves the work area's colours set for each rectangle, in an update as in a redraw: the foreground
     for what the task draws without choosing a colour, the background for its CLG (white for a window it does not fill). */
  uint8_t bg = w->def[35];
  set_wimp_colour(w->def[34] & 15);
  set_wimp_colour(128u | (bg == 255 ? 0 : bg & 15));
  if (rfill && bg != 255) vdu_wrch(16);
  if (blk) {
    mem_write(blk + 4, w->def, 24);
    mem_wr32(blk + 28, (uint32_t)r.x0); mem_wr32(blk + 32, (uint32_t)r.y0); mem_wr32(blk + 36, (uint32_t)r.x1); mem_wr32(blk + 40, (uint32_t)r.y1);
  }
  wlog("  rectangle %d,%d,%d,%d", r.x0, r.y0, r.x1, r.y1);
  rcur = r; rhave = 1;
  return 1;
}

static void state_block(int i, uint32_t blk) {
  Win *w = &wins[i];
  mem_wr32(blk, w->handle);
  mem_write(blk + 4, w->def, 28);
  /* Behind: the task's own window above it, or -1 at the top. */
  int a = wimp_above(i);
  mem_wr32(blk + 28, a >= 0 ? wins[a].handle : 0xFFFFFFFFu);
  uint32_t flags = win_flags(w);
  if (w->open) flags |= 0x10000u; else flags &= ~0x30000u;
  if (w->open && a < 0) flags |= 0x20000u; else flags &= ~0x20000u;
  mem_wr32(blk + 32, flags);
}

/* Moves what shows of a window by dx, dy (scrolling), and asks for what comes into view. */
static void scroll_by(int i, int32_t dx, int32_t dy) {
  Win *w = &wins[i];
  Box vis = win_visible(w);
  for (int k = 0; k < w->ninval; k++) { Box *o = &w->inval[k]; o->x0 += dx; o->x1 += dx; o->y0 += dy; o->y1 += dy; *o = box_and(*o, vis); }
  Box src = box_and(vis, (Box){ vis.x0 - dx, vis.y0 - dy, vis.x1 - dx, vis.y1 - dy });
  Box pieces[4]; int ok = 0;
  if (!box_empty(&src)) {
    int n = visible_pieces(i, &src, 1, pieces, 4);
    Box dst = { src.x0 + dx, src.y0 + dy, src.x1 + dx, src.y1 + dy };
    Box dp[4]; int nd = visible_pieces(i, &dst, 1, dp, 4);
    if (n == 1 && nd == 1 && !memcmp(&pieces[0], &src, sizeof src) && !memcmp(&dp[0], &dst, sizeof dst)) {
      ensure_screen();
      if (be->fetch) be->fetch(i);
      draw_copy(src, dx, dy);
      if (be->present) be->present(i, &dst);
      Box rest[4]; int nr = box_minus(vis, dst, rest);
      for (int k = 0; k < nr; k++) wimp_invalidate(i, rest[k]);
      ok = 1;
    }
  }
  if (!ok) invalidate_all(i);
}

/* A parent moved, sized or scrolled (from was: visible x0, y0, x1, y1, scroll x, y): its nested windows follow, each
 * edge and scroll offset as R4 linked it when it was opened (bits 16 to 27, two bits each: left, bottom, right, top,
 * scroll x, scroll y; for an edge 0 the parent's work area origin, 1 its visible area's left or bottom, 2 its right or
 * top; for a scroll offset 0 nothing). */
static void open_window(int i, uint8_t nb[28]);
static void move_children(int i, const int32_t was[6], int first) {
  Win *w = &wins[i];
  int32_t dx0 = rdw(w->def, 0) - was[0], dy0 = rdw(w->def, 4) - was[1], dx1 = rdw(w->def, 8) - was[2], dy1 = rdw(w->def, 12) - was[3];
  int32_t dox = dx0 - (rdw(w->def, 16) - was[4]), doy = dy1 - (rdw(w->def, 20) - was[5]);
  if (!first && !dx0 && !dy0 && !dx1 && !dy1 && !dox && !doy) return;
  /* (A parent opening: the children it had open when it closed, and those opened while it was closed, come with it,
     moved by as much as it has moved since, in the order they were stacked in: the lowest first, each opened on top.) */
  int order[MAXWIN], n = 0;
  for (int j = 0; j < nwins; j++) if (first && j != i && wins[j].used && wins[j].nest_hidden && wins[j].nest_in == i + 1) order[n++] = j;
  for (int a = 1; a < n; a++) for (int b = a; b > 0 && wins[order[b - 1]].nest_order < wins[order[b]].nest_order; b--) { int t = order[b]; order[b] = order[b - 1]; order[b - 1] = t; }
  for (int jj = 0; jj < (first ? n : nwins); jj++) {
    int j = first ? order[jj] : jj;
    if (!first && (j == i || !wins[j].used || !wins[j].open || nest_parent(j) != i)) continue;
    uint32_t f = wins[j].nest_flags;
    int32_t dx[3] = { dox, dx0, dx1 }, dy[3] = { doy, dy0, dy1 };
#define LINK(b) ((int)((f >> (b)) & 3) == 3 ? 0 : (int)((f >> (b)) & 3))
    uint8_t nb[28]; memcpy(nb, wins[j].def, 24); wrw(nb, 24, (uint32_t)-3);
    wrw(nb, 0, (uint32_t)(rdw(nb, 0) + dx[LINK(16)]));
    wrw(nb, 4, (uint32_t)(rdw(nb, 4) + dy[LINK(18)]));
    wrw(nb, 8, (uint32_t)(rdw(nb, 8) + dx[LINK(20)]));
    wrw(nb, 12, (uint32_t)(rdw(nb, 12) + dy[LINK(22)]));
    if (LINK(24)) wrw(nb, 16, (uint32_t)(rdw(nb, 16) + dx[LINK(24)]));
    if (LINK(26)) wrw(nb, 20, (uint32_t)(rdw(nb, 20) + dy[LINK(26)]));
#undef LINK
    if (first) wins[j].nest_hidden = 0;
    else if (!memcmp(nb, wins[j].def, 24)) continue;
    wlog("  (the nested &%X %s &%X to %d,%d,%d,%d)", wins[j].handle, first ? "opens with" : "follows", w->handle, rdw(nb, 0), rdw(nb, 4), rdw(nb, 8), rdw(nb, 12));
    open_window(j, nb);
  }
}

/* Wimp_OpenWindow's work: the visible area kept within the extent, as the Wimp does; what has to be drawn again (on a
 * screen of its own, a window moved or resized with its work area where it was at the top left keeps its picture,
 * and only what is new is asked for); the back end told. */
static void open_window(int i, uint8_t nb[28]) {
  Win *w = &wins[i];
  int32_t ex0 = rdw(w->def, 40), ey0 = rdw(w->def, 44), ex1 = rdw(w->def, 48), ey1 = rdw(w->def, 52);
  int32_t vw = rdw(nb, 8) - rdw(nb, 0), vh = rdw(nb, 12) - rdw(nb, 4);
  if (ex1 > ex0 && vw > ex1 - ex0) wrw(nb, 8, (uint32_t)(rdw(nb, 0) + (ex1 - ex0)));
  if (ey1 > ey0 && vh > ey1 - ey0) wrw(nb, 4, (uint32_t)(rdw(nb, 12) - (ey1 - ey0)));
  vw = rdw(nb, 8) - rdw(nb, 0); vh = rdw(nb, 12) - rdw(nb, 4);
  /* On the screen, as the Wimp keeps a window unless its flags let it go off (bit 6): templates made on a bigger
     screen (WinEd's Monitor and Icon picker) ask for places beyond this one. Room is left for the title bar. */
  /* (Not where the desktop has put it, or the task asks for that place again: OSSys lets a window be moved or sized
     partly beyond its room, and one pushed back while the user drags its size icon down grows upwards instead.) */
  int desk_placed = w->open && rdw(nb, 0) == w->desk[0] && rdw(nb, 4) == w->desk[1] && rdw(nb, 8) == w->desk[2] && rdw(nb, 12) == w->desk[3];
  if (!(win_flags(w) & 0x40) && !desk_placed) {
    int32_t sw = 2 * wimp_scr_w, sh = 2 * wimp_scr_h - ((win_flags(w) & 0x04000000u) ? 44 : 0);
    int32_t x0 = rdw(nb, 0), y1 = rdw(nb, 12);
    if (x0 + vw > sw) x0 = sw - vw;
    if (x0 < 0) x0 = 0;
    if (y1 > sh) y1 = sh;
    if (y1 - vh < 0) y1 = vh < sh ? vh : sh;
    if (x0 != rdw(nb, 0) || y1 != rdw(nb, 12)) {
      wlog("  (kept on the screen: &%X at %d,%d rather than %d,%d)", w->handle, x0, y1, rdw(nb, 0), rdw(nb, 12));
      wrw(nb, 0, (uint32_t)x0); wrw(nb, 8, (uint32_t)(x0 + vw)); wrw(nb, 12, (uint32_t)y1); wrw(nb, 4, (uint32_t)(y1 - vh));
    }
  }
  int32_t sx = rdw(nb, 16), sy = rdw(nb, 20);
  if (ex1 > ex0) { if (sx > ex1 - vw) sx = ex1 - vw; if (sx < ex0) sx = ex0; }
  if (ey1 > ey0) { if (sy < ey0 + vh) sy = ey0 + vh; if (sy > ey1) sy = ey1; }
  if (sx != rdw(nb, 16) || sy != rdw(nb, 20)) wlog("  (scroll kept within the extent %d,%d,%d,%d: %d,%d)", ex0, ey0, ex1, ey1, sx, sy);
  wrw(nb, 16, (uint32_t)sx); wrw(nb, 20, (uint32_t)sy);
  int first = !w->open;
  Box oldo = wimp_outline(i), oldv = win_visible(w);
  int same_place = !first && !memcmp(nb, w->def, 16);
  int32_t dsx = sx - rdw(w->def, 16), dsy = sy - rdw(w->def, 20);
  int oldpos = stack_pos(i);
  int32_t was[6]; memcpy(was, w->def, 24);
  memcpy(w->def, nb, 24);
  w->open = 1;
  stack_place(i, rdw(nb, 24));
  int raised = stack_pos(i) < oldpos;
  if (first) invalidate_all(i);
  else if (same_place) { if (dsx || dsy) scroll_by(i, -dsx, -dsy); }
  else if (!be->shared_screen && !dsx && !dsy) {
    Box nv = win_visible(w);
    int32_t mx = nv.x0 - oldv.x0, my = nv.y1 - oldv.y1;
    for (int k = 0; k < w->ninval; k++) { Box *o = &w->inval[k]; o->x0 += mx; o->x1 += mx; o->y0 += my; o->y1 += my; *o = box_and(*o, nv); }
    Box kept = box_and(nv, (Box){ nv.x0, nv.y1 - (oldv.y1 - oldv.y0), nv.x0 + (oldv.x1 - oldv.x0), nv.y1 });
    Box rest[4]; int n = box_empty(&kept) ? (rest[0] = nv, 1) : box_minus(nv, kept, rest);
    for (int k = 0; k < n; k++) wimp_invalidate(i, rest[k]);
  } else invalidate_all(i);
  if (be->shared_screen && !first && (!same_place || raised)) { if (!same_place) wimp_expose(oldo); if (raised) invalidate_all(i); }
  if (!first && !same_place) uncover(i, oldo);
  if (be->opened) be->opened(i, first);
  move_children(i, was, first);
  tasks_publish();
}

/* Wimp_CloseWindow's work: the window off the stack and the desktop; its open nested windows go with it, to come
 * back when it opens again in the order they were stacked in. As on RISC OS they stay open within it (their task hears
 * nothing, and Wimp_GetWindowState says they are open), only not shown. */
static int hidden_seq;
static void close_win(int i) {
  Box o = wimp_outline(i);
  int was = wins[i].open;
  wins[i].open = 0; wins[i].ninval = 0;
  stack_remove(i);
  if (was && be->closed) be->closed(i);
  if (was && be->shared_screen) wimp_expose(o);
  if (was) uncover(i, o);
  if (rwin == i) rwin = -1;
  if (caret_win == i) caret_win = -1;
  if (menu_win == i) menu_win = -1;
  drop_open_requests(i);
  if (!was) return;
  int kids[MAXWIN], n = 0;
  for (int k = 0; k < nstack; k++) { int j = stack[k]; if (j != i && wins[j].used && wins[j].nest_in == i + 1) { kids[n++] = j; wins[j].nest_order = k; } }
  for (int k = 0; k < n; k++) { close_win(kids[k]); wins[kids[k]].nest_hidden = 1; }
}

/* A window the back end has moved, sized or scrolled already (OSSys moves first): the Wimp
 * takes the new place, and the task hears of it afterwards as an Open_Window_Request; an answer that differs is
 * applied by the back end as a correction. g: visible x0, y0, x1, y1, scroll x, y, behind. */
void wimp_reopen(int i, const int32_t g[7]) {
  if (i < 0 || !wins[i].used || !wins[i].open) return;
  uint8_t nb[28]; for (int k = 0; k < 7; k++) wrw(nb, 4 * k, (uint32_t)g[k]);
  for (int k = 0; k < 4; k++) wins[i].desk[k] = g[k];
  wlog("  (the desktop moved &%X to %d,%d,%d,%d scroll %d,%d)", wins[i].handle, g[0], g[1], g[2], g[3], g[4], g[5]);
  open_window(i, nb);
  wins[i].held = 1;
  BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_OPEN; e.win = i;
  for (int k = 0; k < 6; k++) e.geom[k] = rdw(wins[i].def, 4 * k);
  e.geom[6] = g[6];
  wimp_input(&e);
}

/* A window the user brought to the front on the desktop, at the top of the Wimp's stack too. */
void wimp_stack_top(int i) { if (i >= 0 && wins[i].used && wins[i].open) stack_place(i, -1); }

/* ------------------------------------------------------------------------------------------------ templates */

static uint8_t *tfile; static uint32_t tlen; static char tname[1024];

static err_t open_template(uint32_t name) {
  char n[256]; mem_str(n, sizeof n, name, 0);
  free(tfile); tfile = 0;
  err_t e = fs_read_all(n, &tfile, &tlen);
  wlog("Wimp_OpenTemplate \"%s\"%s", n, e ? " (not found)" : "");
  if (e) return e;
  snprintf(tname, sizeof tname, "%s", n);
  return 0;
}

static int wild_match(const char *pat, const char *s) {
  for (; *pat; pat++, s++) {
    if (*pat == '*') { for (;; s++) { if (wild_match(pat + 1, s)) return 1; if (!*s) return 0; } }
    if (!*s) return 0;
    if (*pat != '#' && tolower((unsigned char)*pat) != tolower((unsigned char)*s)) return 0;
  }
  return !*s;
}

/* Wimp_LoadTemplate: R1 the buffer (<= 0 to ask the sizes), R2 and R3 the indirected data's workspace, R4 the font
 * array, R5 the name (wildcarded), R6 where to start in the index. */
static err_t load_template(void) {
  if (!tfile) return mkerr(0x2A2, "Template file not open");
  char pat[16]; mem_str(pat, sizeof pat, cpu.r[5], 0);
  uint32_t start = cpu.r[6];
  if (tlen < 20) return mkerr(0x2A2, "Bad template file");
  for (uint32_t k = 0, off = 16;; k++, off += 24) {
    if (off + 4 > tlen || !rdw(tfile, (int)off)) { cpu.r[6] = 0; wlog("Wimp_LoadTemplate \"%s\" -> not found", pat); return 0; }
    if (off + 24 > tlen) break;
    const uint8_t *ent = tfile + off;
    char nm[13]; int i = 0; for (; i < 12 && ent[12 + i] >= 32; i++) nm[i] = (char)ent[12 + i]; nm[i] = 0;
    if (k < start || rdw(ent, 8) != 1 || !wild_match(pat, nm)) continue;
    uint32_t doff = (uint32_t)rdw(ent, 0), size = (uint32_t)rdw(ent, 4);
    if (doff > tlen || size > tlen - doff || size < 88) return mkerr(0x2A2, "Bad template file");
    uint8_t *d = malloc(size); memcpy(d, tfile + doff, size);
    uint32_t nicons = (uint32_t)rdw(d, 84), fixed = 88 + 32 * nicons;
    if (nicons > MAXICON || fixed > size) { free(d); return mkerr(0x2A2, "Bad template file"); }
    /* As the Wimp does: each indirected buffer gets the length its icon gives (more than the file holds, often:
     * a program writes a sprite's name into "icn"'s), each validation string its own length. */
    uint32_t items[1 + MAXICON]; int nitems = 0;                  /* offsets of the 12-byte data, flags at -4 */
    items[nitems++] = 72;
    for (uint32_t c = 0; c < nicons && c < MAXICON; c++) items[nitems++] = 88 + 32 * c + 20;
    uint32_t ind = 0;
    for (int t = 0; t < nitems; t++) {
      uint32_t o = items[t], f = (uint32_t)rdw(d, (int)(t ? o - 4 : 56));
      if (!(f & 0x100)) continue;
      int32_t len = rdw(d, (int)o + 8), v = rdw(d, (int)o + 4);
      if (len > 0) ind += (uint32_t)len;
      if (v > 87 && (uint32_t)v < size) { uint32_t q = (uint32_t)v; while (q < size && d[q] >= 32) q++; ind += q - (uint32_t)v + 1; }
    }
    /* A wildcarded name gets the found one's 12 bytes from the index, as they are (a control character ends it), in
     * the call asking the sizes too, as the Wimp does: a program keeps the name the sizes call found (!MemNow). */
    if (strpbrk(pat, "*#") && !(cpu.r[5] & 3)) mem_write(cpu.r[5], ent + 12, 12);
    if ((int32_t)cpu.r[1] <= 0) {
      cpu.r[1] = fixed; cpu.r[2] = ind; cpu.r[6] = k + 1; free(d);
      wlog("Wimp_LoadTemplate \"%s\" (sizes) -> %u, %u", nm, fixed, ind);
      return 0;
    }
    uint32_t ws = cpu.r[2], wsend = cpu.r[3];
    if (ws + ind > wsend) { free(d); return mkerr(0x2A3, "Template buffer too small"); }
    for (int t = 0; t < nitems; t++) {
      uint32_t o = items[t], f = (uint32_t)rdw(d, (int)(t ? o - 4 : 56));
      if (!(f & 0x100)) continue;
      int32_t len = rdw(d, (int)o + 8), v = rdw(d, (int)o + 4), ptr = rdw(d, (int)o);
      if (len > 0) {
        uint8_t buf[1024]; uint32_t n = 0;
        if (ptr >= 0 && (uint32_t)ptr < size) for (uint32_t q = (uint32_t)ptr; q < size && n < (uint32_t)len && n < sizeof buf; q++) { buf[n++] = d[q]; if (d[q] < 32) break; }
        if (n == 0 || (buf[n - 1] >= 32 && n < (uint32_t)len)) buf[n++] = 13;
        mem_write(ws, buf, n); wrw(d, (int)o, ws); ws += (uint32_t)len;
      }
      if (v > 87 && (uint32_t)v < size) {
        uint32_t q = (uint32_t)v; while (q < size && d[q] >= 32) q++;
        uint32_t n = q - (uint32_t)v + 1;
        mem_write(ws, d + v, q < size ? n : n - 1); if (q >= size) mem_wr8(ws + n - 1, 13);
        wrw(d, (int)o + 4, ws); ws += n;
      }
    }
    mem_write(cpu.r[1], d, fixed);
    free(d);
    cpu.r[2] = ws;
    cpu.r[6] = k + 1;
    wlog("Wimp_LoadTemplate \"%s\" from %s -> \"%s\": %u icons, %u bytes indirected", pat, tname, nm, nicons, ind);
    return 0;
  }
  cpu.r[6] = 0;
  return 0;
}

/* ------------------------------------------------------------------------------------------------ menus */

static void log_menu(uint32_t m, int depth) {
  if (depth > 6 || m < 0x8000 || (m & 3) || !mem_mapped(m, 28)) { wlog("%*s(window &%X)", 2 * depth + 2, "", m); return; }
  char t[64];
  uint32_t first = mem_rd32(m + 28);
  if (first & 0x100) str_at(mem_rd32(m), t, sizeof t); else { int i = 0; for (; i < 12 && mem_rd8(m + (uint32_t)i) >= 32; i++) t[i] = (char)mem_rd8(m + (uint32_t)i); t[i] = 0; }
  wlog("%*smenu \"%s\" width %u", 2 * depth + 2, "", t, mem_rd32(m + 16));
  for (uint32_t e = m + 28, k = 0; k < 64; e += 24, k++) {
    uint32_t f = mem_rd32(e), sub = mem_rd32(e + 4), iflags = mem_rd32(e + 8);
    uint8_t ic[32]; memset(ic, 0, sizeof ic); wrw(ic, 16, iflags); mem_read(ic + 20, e + 12, 12);
    char txt[160]; icon_desc(ic, txt, sizeof txt);
    wlog("%*s%u %s%s%s%s%s%s", 2 * depth + 4, "", k, txt, f & 1 ? " ticked" : "", f & 2 ? " separator" : "", f & 4 ? " writable" : "",
         f & 8 ? " warning" : "", iflags & 0x400000 ? " shaded" : "");
    if (sub != 0xFFFFFFFFu && !(f & 8)) log_menu(sub, depth + 2);   /* (a warning's is the task's to make: the Toolbox's points anywhere) */
    if (f & 0x80) break;
  }
}

/* Closes the menu tree and the dialogue boxes it opened. */
void wimp_close_menus_window_only(void) {
  if (menu_win < 0) return;
  int mw = menu_win; Win *w = &wins[mw];
  menu_win = -1;
  drop_open_requests(mw);
  if (w->open) { Box o = wimp_outline(mw); w->open = 0; w->ninval = 0; stack_remove(mw); if (be->closed) be->closed(mw); if (be->shared_screen) wimp_expose(o); }
}

void wimp_close_menus(void) {
  wimp_close_menus_window_only();
  if (menu_tree && be->menu) be->menu(0, 0, 0);
  menu_tree = 0;
}

/* A dialogue box opened as a menu (or a menu's submenu), its top left at x, y: it closes with the menu tree. */
void wimp_open_menu_window(int i, int32_t x, int32_t y) {
  Win *w = &wins[i];
  Box oldo = wimp_outline(i); int was = w->open;
  int32_t wd = rdw(w->def, 8) - rdw(w->def, 0), ht = rdw(w->def, 12) - rdw(w->def, 4);
  wrw(w->def, 0, (uint32_t)x); wrw(w->def, 12, (uint32_t)y); wrw(w->def, 8, (uint32_t)(x + wd)); wrw(w->def, 4, (uint32_t)(y - ht));
  w->open = 1; w->as_menu = 1; menu_win = i;
  stack_place(i, -1);
  if (was && be->shared_screen) wimp_expose(oldo);
  invalidate_all(i);
  if (be->opened) be->opened(i, !was);
}

/* ------------------------------------------------------------------------------------------------ events */

void wimp_push(uint32_t reason, const void *b, int n) {
  if (nqueue == 64) { wlog("  (the queue is full: event %u lost)", reason); return; }
  queue[nqueue].reason = reason; memset(queue[nqueue].block, 0, 256); memcpy(queue[nqueue].block, b, (size_t)(n > 256 ? 256 : n));
  nqueue++;
}

int wimp_queue_room(void) { return 64 - nqueue; }

int wimp_take_message(uint32_t *reason, uint8_t block[256]) {
  for (int k = 0; k < nqueue; k++) if (queue[k].reason >= 17 && queue[k].reason <= 19) {
    *reason = queue[k].reason; memcpy(block, queue[k].block, 256);
    memmove(queue + k, queue + k + 1, sizeof queue[0] * (size_t)(nqueue - k - 1)); nqueue--;
    return 1;
  }
  nqueue = 0;                                   /* (nothing else is waited for here) */
  return 0;
}

int wimp_which_icon(int i, int32_t x, int32_t y) {
  Win *w = &wins[i];
  int32_t lx = x - win_wx(w), ly = y - win_wy(w);
  for (int k = w->nicons - 1; k >= 0; k--) {
    const uint8_t *ic = w->icons[k];
    if ((uint32_t)rdw(ic, 16) & 0x800000) continue;                  /* deleted */
    if (lx >= rdw(ic, 0) && lx < rdw(ic, 8) && ly >= rdw(ic, 4) && ly < rdw(ic, 12)) return k;
  }
  return -1;
}

static void invalidate_icon(int i, int k) {
  Win *w = &wins[i]; const uint8_t *x = w->icons[k];
  wimp_invalidate(i, (Box){ rdw(x, 0) + win_wx(w), rdw(x, 4) + win_wy(w), rdw(x, 8) + win_wx(w), rdw(x, 12) + win_wy(w) });
}

static int writable(const uint8_t *ic) { uint32_t f = (uint32_t)rdw(ic, 16); return (f & 0x100) && (f & 1) && ((f >> 12) & 15) >= 14; }

/* Gives the caret to a place, as Wimp_SetCaretPosition does: Lose_Caret to the window that had it, Gain_Caret to
 * the one that gets it. */
static void caret_to(int i, int icon, int32_t x, int32_t y, int32_t h, int32_t index, int notify) {
  caret_hide();
  /* In an icon, a height of -1 is the Wimp's to work out (with the place, from the index): a caret of the icon's
   * text, seen, not one whose flags (bit 25 invisible among them) are all set. */
  if (i >= 0 && icon >= 0 && h == -1) h = 0x1000028;
  if (notify && i != caret_win) {
    uint8_t b[24];
    if (caret_win >= 0) { wrw(b, 0, wins[caret_win].handle); wrw(b, 4, (uint32_t)caret_icon); wrw(b, 8, (uint32_t)caret_x); wrw(b, 12, (uint32_t)caret_y); wrw(b, 16, (uint32_t)caret_h); wrw(b, 20, (uint32_t)caret_index); wimp_push(11, b, 24); }
    if (i >= 0) { wrw(b, 0, wins[i].handle); wrw(b, 4, (uint32_t)icon); wrw(b, 8, (uint32_t)x); wrw(b, 12, (uint32_t)y); wrw(b, 16, (uint32_t)h); wrw(b, 20, (uint32_t)index); wimp_push(12, b, 24); }
  }
  int was = caret_win;
  caret_win = i; caret_icon = icon; caret_x = x; caret_y = y; caret_h = h; caret_index = index;
  if (i >= 0 && icon >= 0 && icon < wins[i].nicons) {
    char t[256]; int n = icon_text_of(wins[i].icons[icon], t, sizeof t);
    if (caret_index < 0 || caret_index > n) caret_index = n;
  }
  if (i != was && be->focus) be->focus(i);
}
void wimp_set_caret(int i, int icon, int32_t x, int32_t y, int32_t h, int32_t index) { caret_to(i, icon, x, y, h, index, 1); }

/* A key: in a writable icon the Wimp edits the text itself; Return, the cursor keys up and down, Escape, the function
 * keys and the rest go to the task. */
void wimp_key(int code) {
  if (caret_win >= 0 && caret_icon >= 0 && caret_icon < wins[caret_win].nicons && writable(wins[caret_win].icons[caret_icon])) {
    uint8_t *ic = wins[caret_win].icons[caret_icon];
    uint32_t buf = (uint32_t)rdw(ic, 20), len = (uint32_t)rdw(ic, 28);
    char t[256]; int n = icon_text_of(ic, t, sizeof t);
    int at = caret_index < 0 || caret_index > n ? n : caret_index, done = 1;
    char v[256]; icon_validation(ic, v, sizeof v);
    char allowed[128];
    if ((code >= 32 && code < 127) || (code >= 160 && code < 256)) {
      int ok = 1;
      if (valid_command(v, 'A', allowed, sizeof allowed)) {
        /* A~ excludes what follows, a-z a range, \ escapes. */
        int in = 0, want = 1; ok = 0;
        for (const char *p = allowed; *p; p++) {
          if (*p == '~') { want = !want; if (p == allowed) ok = 1; continue; }
          int c0 = (unsigned char)(*p == '\\' && p[1] ? *++p : *p), c1 = c0;
          if (p[1] == '-' && p[2]) { c1 = (unsigned char)(p[2] == '\\' && p[3] ? p[3] : p[2]); p += p[2] == '\\' ? 3 : 2; }
          if (code >= c0 && code <= c1) { ok = want; in = 1; }
        }
        (void)in;
      }
      if (ok && (uint32_t)n + 1 < len) {
        memmove(t + at + 1, t + at, (size_t)(n - at + 1)); t[at] = (char)code;
        n++; t[n] = 0; at++;
        mem_write(buf, t, (uint32_t)n); mem_wr8(buf + (uint32_t)n, 13);
        wlog("  (the Wimp puts '%c' into icon %d: \"%s\")", code, caret_icon, t);
      }
    } else if ((code == 8 || code == 127) && at > 0) {
      memmove(t + at - 1, t + at, (size_t)(n - at + 1)); n--; at--;
      mem_write(buf, t, (uint32_t)n); mem_wr8(buf + (uint32_t)n, 13);
    } else if (code == 0x18B && at < n) {                         /* Copy: delete to the right */
      memmove(t + at, t + at + 1, (size_t)(n - at)); n--;
      mem_write(buf, t, (uint32_t)n); mem_wr8(buf + (uint32_t)n, 13);
    } else if (code == 21) { n = at = 0; mem_wr8(buf, 13); }      /* Ctrl-U */
    else if (code == 0x18C) { if (at > 0) at--; }
    else if (code == 0x18D) { if (at < n) at++; }
    else if (code == 0x19C || code == 0x1AC) at = 0;              /* Shift- or Ctrl-left */
    else if (code == 0x19D || code == 0x1AD) at = n;
    else done = 0;
    if (done) {
      caret_hide();
      caret_index = at;
      invalidate_icon(caret_win, caret_icon);
      return;
    }
  }
  uint8_t b[28];
  wrw(b, 0, caret_win >= 0 ? wins[caret_win].handle : 0xFFFFFFFFu); wrw(b, 4, (uint32_t)caret_icon);
  wrw(b, 8, (uint32_t)caret_x); wrw(b, 12, (uint32_t)caret_y); wrw(b, 16, (uint32_t)caret_h); wrw(b, 20, (uint32_t)caret_index);
  wrw(b, 24, (uint32_t)code);
  wimp_push(8, b, 28);
}

void wimp_message(uint32_t reason, uint32_t action, const uint32_t *words, int n, uint32_t sender) {
  uint8_t b[256]; memset(b, 0, sizeof b);
  if (n > 59) n = 59;
  wrw(b, 0, 20 + 4u * (uint32_t)n); wrw(b, 4, sender); wrw(b, 8, next_ref++); wrw(b, 12, 0); wrw(b, 16, action);
  for (int k = 0; k < n; k++) wrw(b, 20 + 4 * k, words[k]);
  wimp_push(reason, b, 20 + 4 * n);
}

/* A drag of a box (Wimp_DragBox 5 to 12) keeps the pointer where the box stays within its parent: a rubber box's corner
 * (6, 9) within the parent, any other box moved with the pointer whole within it. Its end, or its cancelling, lifts the
 * bound, as RISC OS's Wimp sets the screen's again. A drag out of the window (a save box's icon) is bounded by the
 * screen, which is none. */
static int drag_bounded;
static void drag_bound(int type, Box box, Box p) {
  if (type < 5 || type > 12) return;
  int32_t x = mouse_x, y = mouse_y;
  if (type == 6 || type == 9) mouse_bound(p.x0, p.y0, p.x1 - 1, p.y1 - 1);
  else mouse_bound(p.x0 + (x - box.x0), p.y0 + (y - box.y0), p.x1 - (box.x1 - x) - 1, p.y1 - (box.y1 - y) - 1);
  drag_bounded = mouse_bounded();
  if (drag_bounded) wlog("  (the pointer bounded by the drag's parent)");
}
static void drag_unbound(void) { if (drag_bounded) { drag_bounded = 0; mouse_unbound(); } }

/* Raw input from the back end: the button types of the icon or work area under the pointer decide what is reported
 * (PRM 3, "Icon button types"): clicks, double clicks (within half a second, close by), drags, releases. */
static struct { int down, win, icon, type, dragged; int32_t x, y; int buttons; uint32_t t; } press;
static struct { int win, icon; int32_t x, y; uint32_t t; int buttons; } lastclick = { -1, -1, 0, 0, 0, 0 };

static int button_type(int i, int icon) {
  if (icon >= 0) return (int)(((uint32_t)rdw(wins[i].icons[icon], 16) >> 12) & 15);
  return (int)(((uint32_t)rdw(wins[i].def, 60) >> 12) & 15);
}

static void click(int i, int icon, int32_t x, int32_t y, int buttons) {
  uint8_t b[20];
  wrw(b, 0, (uint32_t)x); wrw(b, 4, (uint32_t)y); wrw(b, 8, (uint32_t)buttons);
  wrw(b, 12, i >= 0 ? wins[i].handle : 0xFFFFFFFFu); wrw(b, 16, (uint32_t)icon);
  wimp_push(6, b, 20);
}

static void caret_at_click(int i, int icon, int32_t x) {
  const uint8_t *ic = wins[i].icons[icon];
  char t[256]; int n = icon_shown_text(ic, t, sizeof t);
  int32_t ix0 = rdw(ic, 0) + win_wx(&wins[i]), ix1 = rdw(ic, 8) + win_wx(&wins[i]);
  uint32_t f = (uint32_t)rdw(ic, 16);
  int own = (f & 0x40) != 0;                                     /* (a font handle of its own: the system font here) */
  int32_t tx = icon_text_left(ic, ix0, ix1, own ? 16 * n : text_width(t, n));
  int idx = own ? (int)((x - tx + 8) / 16) : text_index_at(t, n, x - tx);
  if (idx < 0) idx = 0;
  if (idx > n) idx = n;
  caret_to(i, icon, 0, 0, 0x1000028, idx, 1);
}

void wimp_input(const BeEvent *e) {
  uint32_t now = monotonic_cs();
  switch (e->kind) {
    case BE_PRESS: {
      int i = e->win;
      if (i < 0 || !wins[i].used) return;
      int icon = wimp_which_icon(i, e->x, e->y), type = button_type(i, icon), bt = e->buttons;
      press.down = 1; press.win = i; press.icon = icon; press.type = type; press.dragged = 0; press.x = e->x; press.y = e->y; press.buttons = bt; press.t = now;
      if (bt & 2) { click(i, icon, e->x, e->y, 2); return; }        /* menu: always reported */
      int dbl = lastclick.win == i && lastclick.icon == icon && now - lastclick.t < 50 && abs(e->x - lastclick.x) < 16 && abs(e->y - lastclick.y) < 16 && lastclick.buttons == bt;
      lastclick.win = i; lastclick.icon = icon; lastclick.x = e->x; lastclick.y = e->y; lastclick.t = now; lastclick.buttons = bt;
      if (dbl) lastclick.win = -1;
      if (icon >= 0 && (type == 14 || type == 15) && writable(wins[i].icons[icon])) { caret_at_click(i, icon, e->x); if (type == 15) return; }
      if (icon >= 0 && type == 11) {                                 /* radio: select it, deselect its group */
        uint8_t *ic = wins[i].icons[icon]; uint32_t esg = ((uint32_t)rdw(ic, 16) >> 16) & 31;
        if (esg) for (int k = 0; k < wins[i].nicons; k++) {
          uint8_t *o = wins[i].icons[k]; uint32_t f = (uint32_t)rdw(o, 16);
          if (k != icon && ((f >> 16) & 31) == esg && (f & 0x200000)) { wrw(o, 16, f & ~0x200000u); invalidate_icon(i, k); }
        }
        wrw(ic, 16, (uint32_t)rdw(ic, 16) | 0x200000u); invalidate_icon(i, icon);
      }
      switch (type) {
        case 1: case 2: case 3: case 6: case 9: case 11: click(i, icon, e->x, e->y, bt); break;
        case 5: if (dbl) click(i, icon, e->x, e->y, bt); break;
        case 7: break;
        case 8: case 10: click(i, icon, e->x, e->y, dbl ? bt : bt * 256); break;
        case 14: click(i, icon, e->x, e->y, bt * 256); break;
        default: break;
      }
      return;
    }
    case BE_MOVE:
      if (press.down && !press.dragged && (abs(e->x - press.x) >= 16 || abs(e->y - press.y) >= 16)) {
        press.dragged = 1;
        int t = press.type;
        if (t == 6 || t == 7 || t == 8 || t == 10 || t == 11 || t == 14) click(press.win, press.icon, press.x, press.y, (press.buttons & 5) * 16);
      }
      return;
    case BE_RELEASE:
      if (press.down && !press.dragged && press.win >= 0 && wins[press.win].used) {
        int over = wimp_window_at(e->x, e->y) == press.win && wimp_which_icon(press.win, e->x, e->y) == press.icon;
        if ((press.type == 4 || press.type == 7) && over) click(press.win, press.icon, e->x, e->y, press.buttons);
      }
      press.down = 0;
      return;
    case BE_KEY: wimp_key(e->key); return;
    case BE_ICONBAR: {
      uint8_t b[20];
      wrw(b, 0, (uint32_t)e->x); wrw(b, 4, (uint32_t)e->y); wrw(b, 8, (uint32_t)e->buttons); wrw(b, 12, 0xFFFFFFFEu); wrw(b, 16, (uint32_t)e->icon);
      wimp_push(6, b, 20);
      return;
    }
    case BE_OPEN: case BE_CLOSE: {
      int i = e->win; if (i < 0 || !wins[i].used) return;
      uint8_t b[32]; wrw(b, 0, wins[i].handle); memcpy(b + 4, wins[i].def, 28);
      if (e->kind == BE_OPEN) for (int k = 0; k < 7; k++) wrw(b, 4 + 4 * k, (uint32_t)e->geom[k]);
      wimp_push(e->kind == BE_OPEN ? 2 : 3, b, e->kind == BE_OPEN ? 32 : 4);
      return;
    }
    case BE_SCROLL: {
      int i = e->win; if (i < 0 || !wins[i].used) return;
      uint8_t b[40]; wrw(b, 0, wins[i].handle); memcpy(b + 4, wins[i].def, 28);
      for (int k = 0; k < 7; k++) wrw(b, 4 + 4 * k, (uint32_t)e->geom[k]);
      wrw(b, 32, (uint32_t)e->x); wrw(b, 36, (uint32_t)e->y);
      wimp_push(10, b, 40);
      return;
    }
    case BE_MENU: {
      uint8_t b[68]; int n = e->npath > 15 ? 15 : e->npath;
      for (int k = 0; k < n; k++) wrw(b, 4 * k, (uint32_t)e->path[k]);
      wrw(b, 4 * n, 0xFFFFFFFFu);
      wimp_push(9, b, 4 * n + 4);
      return;
    }
    case BE_MENU_WARN: {
      uint32_t w[20] = { e->sub, (uint32_t)e->x, (uint32_t)e->y }; int n = e->npath > 15 ? 15 : e->npath;
      for (int k = 0; k < n; k++) w[3 + k] = (uint32_t)e->path[k];
      w[3 + n] = 0xFFFFFFFFu;
      wimp_message(17, 0x400C0, w, 4 + n, 0);
      return;
    }
    case BE_MENU_GONE: {
      if (menu_win >= 0) wimp_close_menus();
      uint32_t w[1] = { e->sub };
      menu_tree = 0;
      wimp_message(17, 0x400C9, w, 1, 0);                             /* Message_MenusDeleted */
      return;
    }
    case BE_DRAG_END: {
      drag_unbound();
      uint8_t b[16]; wrw(b, 0, (uint32_t)e->box.x0); wrw(b, 4, (uint32_t)e->box.y0); wrw(b, 8, (uint32_t)e->box.x1); wrw(b, 12, (uint32_t)e->box.y1);
      wimp_push(7, b, 16);
      return;
    }
    case BE_FOCUS_OUT: return;
    case BE_QUIT: wimp_message(17, 0, 0, 0, 0); return;
  }
}

/* Calls the filters of a type (0 pre, 1 post): R0 the reason or mask, R1 the block, R2 the task. */
static void call_filters(int type) {
  for (int k = 0; k < nfilters[type]; k++) {
    uint32_t r12 = cpu.r[12];
    cpu.r[2] = task_handle; cpu.r[12] = filters[type][k].r12;
    call_arm(filters[type][k].code, MODE_SVC);
    cpu.r[12] = r12;
  }
}

static const char *reason_name(uint32_t r) {
  static const char *n[] = { "Null_Reason_Code", "Redraw_Window_Request", "Open_Window_Request", "Close_Window_Request",
    "Pointer_Leaving_Window", "Pointer_Entering_Window", "Mouse_Click", "User_Drag_Box", "Key_Pressed", "Menu_Selection",
    "Scroll_Request", "Lose_Caret", "Gain_Caret", "PollWord_NonZero", "?", "?", "?", "User_Message", "User_Message_Recorded",
    "User_Message_Acknowledge" };
  return r < 20 ? n[r] : "?";
}

/* The auto-redraw windows (dialogue boxes): the Wimp draws them without asking the task. */
static void auto_redraws(void) {
  for (int i = 0; i < nwins; i++) {
    Win *w = &wins[i];
    if (!w->used || !w->open || !w->ninval || !(win_flags(w) & 0x10)) continue;
    redraw_begin(i, w->inval, w->ninval, 1); w->ninval = 0;
    while (redraw_next(0)) {}
    wlog("  (the Wimp redraws &%X itself: auto-redraw)", w->handle);
  }
}

/* Wimp_AutoScroll: while a task drags in one of its windows, the Wimp scrolls the window when the pointer is held near
 * its edge, as RISC OS 5's Wimp does. R0 bit 0 horizontal, bit 1 vertical, bit 2 Scroll_Request rather than
 * Open_Window_Request, bit 7 read the state; R1 a block: the window, the pause zones' sizes (left, bottom, right, top),
 * the pause in cs (0 none, -1 the default), a pointer routine (0 none, 1 the Wimp's) and its workspace. The state's
 * status bits: 8 scrolling, 9 the pointer outside the visible area, 10 in a pause zone, 11 in the centre, 12-15 left
 * of, below, right of, above the centre, 16-19 work area left, below, right, above what is visible. At each poll the
 * pointer is looked at: leaving the centre for a pause zone starts the pause (restarted while the pointer moves), and
 * when it ends, or at once without a pause, scrolling starts; it goes on every 8 cs at least, the window scrolled by
 * how far the pointer is past the centre's edge times the time since the last step, over 32, by an Open_Window_
 * Request with the new scroll offsets (or by a Scroll_Request of 3 or -3 for each direction to scroll); the pointer
 * back in the centre stops it. */
#define AS_DEFAULT_PAUSE 50             /* cs: the configured drag delay, half a second */
#define AS_DELAY 8                      /* cs between steps at the least */
static struct {
  uint32_t state, handle, rout, ws, urout;
  int32_t pz[4], pause;
  int scrolling, pausing;
  uint32_t next_t, last_t;
  int32_t last_x, last_y;
} as;

static Box as_centre(int i) {
  int32_t z[4]; for (int k = 0; k < 4; k++) z[k] = as.pz[k] < 0 ? 0 : as.pz[k];
  if ((as.state & 3) == 2) z[0] = z[2] = 0;           /* (vertical only: no pause zones at the sides) */
  if ((as.state & 3) == 1) z[1] = z[3] = 0;
  Box v = win_visible(&wins[i]);
  Box c = { v.x0 + z[0], v.y0 + z[1], v.x1 - z[2], v.y1 - z[3] };
  if (c.x1 < c.x0) c.x0 = c.x1 = (c.x0 + c.x1) / 2;
  if (c.y1 < c.y0) c.y0 = c.y1 = (c.y0 + c.y1) / 2;
  return c;
}

/* The status bits from the pointer and the window now. */
static void as_status(void) {
  int i = wimp_by_handle(as.handle);
  if (!(as.state & 3) || i < 0 || !wins[i].open) { as.state = 0; as.scrolling = as.pausing = 0; return; }
  uint32_t s = as.state & ~0xFFF00u;
  int32_t x = mouse_x, y = mouse_y;
  Box v = win_visible(&wins[i]), c = as_centre(i);
  if (x < v.x0 || x > v.x1 - 1 || y < v.y0 || y > v.y1 - 1) s |= 0x200;
  else if (x < c.x0 || x > c.x1 - 1 || y < c.y0 || y > c.y1 - 1) s |= 0x400;
  else { s |= 0x800; as.scrolling = as.pausing = 0; }
  if (as.scrolling) s |= 0x100;
  if (x < c.x0) s |= 0x1000;
  if (y < c.y0) s |= 0x2000;
  if (x > c.x1 - 1) s |= 0x4000;
  if (y > c.y1 - 1) s |= 0x8000;
  /* The visible area in work area co-ordinates, against the extent. */
  int32_t sx = rdw(wins[i].def, 16), sy = rdw(wins[i].def, 20);
  int32_t wx0 = sx, wx1 = sx + (v.x1 - v.x0), wy1 = sy, wy0 = sy - (v.y1 - v.y0);
  const uint8_t *d = wins[i].def;
  if (wx0 > rdw(d, 40)) s |= 0x10000;
  if (wy0 > rdw(d, 44)) s |= 0x20000;
  if (wx1 < rdw(d, 48)) s |= 0x40000;
  if (wy1 < rdw(d, 52)) s |= 0x80000;
  if ((s & 3) == 2) s &= ~0x50000u;                   /* (the directions not asked for) */
  if ((s & 3) == 1) s &= ~0xA0000u;
  as.state = s;
}

/* The Wimp's own pointer routine (1), as RISC OS 5's: while it scrolls towards a side there is more work area on, the
 * pointer is the Wimp's autoscroll pointer for the directions asked for (ptr_autoscrh horizontal, ptr_autoscrv
 * vertical, ptr_autoscr both, from its sprites), its hot spot in the middle, in the pointer's colours (the Wimp's
 * palette's last three: cyan, dark blue, red; colour 0 shows through); otherwise the task's own again. The sprites are
 * two bits a pixel; each pixel is as big as one of a mode with square pixels at 90 dpi, scaled as for the mode. */
static int as_shown;
static void task_pointer(int again);
static void as_pointer(uint32_t st) {
  int on = (st & 0x100) && (st & (st << 4) & 0xF0000u) && (st & 3);
  if (on == as_shown) return;
  as_shown = on;
  if (!on) { task_pointer(1); return; }                 /* (the task's own again) */
  static const char *names[3] = { "ptr_autoscrh", "ptr_autoscrv", "ptr_autoscr" };
  static const uint32_t colours[4] = { 0, 0xFFFF00u, 0x990000u, 0x0000FFu };   /* &BBGGRR */
  const char *name = names[(st & 3) - 1];
  uint32_t a = sprite_address(name);
  if (!a) { wlog("  (the pointer: no %s)", name); return; }
  uint32_t ww = mem_rd32(a + 16) + 1, hh = mem_rd32(a + 20) + 1, fb = mem_rd32(a + 24) & 31, lb = mem_rd32(a + 28) & 31;
  uint32_t io = mem_rd32(a + 32), mode = mem_rd32(a + 40), l2 = 0, xe = 1, ye = 1;
  mode_variable(mode, 9, &l2); mode_variable(mode, 4, &xe); mode_variable(mode, 5, &ye);
  int w = (int)((ww * 32 - fb - (31 - lb)) >> 1), h = (int)hh;
  int sx = xe > 1 ? 1 << (xe - 1) : 1, sy = ye > 1 ? 1 << (ye - 1) : 1;
  if (l2 != 1 || w < 1 || w * sx > 128 || h * sy > 128) { wlog("  (the pointer: %s is no pointer shape)", name); return; }
  uint8_t *rgba = calloc((size_t)(w * sx * h * sy), 4);
  if (!rgba) return;
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
    uint32_t bit = fb + 2 * (uint32_t)x, p = mem_rd8(a + io + (uint32_t)y * ww * 4 + (bit >> 3)) >> (bit & 7) & 3;
    if (!p) continue;
    for (int j = 0; j < sy; j++) for (int i = 0; i < sx; i++) {
      uint8_t *d = rgba + (((size_t)(y * sy + j) * (size_t)(w * sx)) + (size_t)(x * sx + i)) * 4;
      d[0] = (uint8_t)colours[p]; d[1] = (uint8_t)(colours[p] >> 8); d[2] = (uint8_t)(colours[p] >> 16); d[3] = 255;
    }
  }
  int hx = w / 2 * sx, hy = h / 2 * sy;
  wlog("  (the pointer: %s, %d x %d, hot spot %d,%d)", name, w * sx, h * sy, hx, hy);
  if (be->shape) be->shape(rgba, w * sx, h * sy, hx, hy);
  free(rgba);
}

/* The task's own pointer shapes, 1 to 4, as RISC OS's kernel keeps them: each programmed by OS_SpriteOp 36 (and
 * Wimp_SpriteOp 36), Wimp_SetPointerShape or OS_Word 21,0, two bits a pixel in the pointer's colours 1 to 3 (0 shows
 * through), and one of them chosen by OS_Byte 106 (0: none). The one chosen is the pointer over the task's windows (the
 * back end's shape), so that it is the desktop's own again once the pointer leaves them, and when the task ends; the
 * Wimp's autoscroll pointer goes over it while it is on. Shape 1 is the Wimp's ptr_default, the desktop's own pointer,
 * until a task programs it with another. */
static struct { uint8_t *idx; int w, h, hx, hy, sx, sy, deflt; unsigned gen; char name[13]; } shapes[5] = { [1] = { .deflt = 1 } };
static uint32_t ptr_pal[4] = { 0, 0xFFFF00u, 0x990000u, 0x0000FFu };   /* &BBGGRR: the Wimp's palette's last three */
static int ptr_number = 1;
static unsigned ptr_gen;

static void task_pointer(int again) {
  static int shown_n = -1; static unsigned shown_gen;
  int n = ptr_number & 0x7F;
  if (n > 4) n = 1;
  if (as_shown) return;
  if (!again && n == shown_n && shapes[n].gen == shown_gen) return;
  shown_n = n; shown_gen = shapes[n].gen;
  if (n && (!shapes[n].idx || shapes[n].deflt)) { wlog("  (the pointer: the desktop's own)"); if (be->shape) be->shape(0, 0, 0, 0, 0); return; }
  if (!n) { static const uint8_t none[4]; wlog("  (the pointer: none)"); if (be->shape) be->shape(none, 1, 1, 0, 0); return; }
  int w = shapes[n].w * shapes[n].sx, h = shapes[n].h * shapes[n].sy;
  uint8_t *rgba = calloc((size_t)(w * h), 4);
  if (!rgba) return;
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
    int c = shapes[n].idx[(y / shapes[n].sy) * shapes[n].w + x / shapes[n].sx];
    if (!c) continue;
    uint8_t *d = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4;
    d[0] = (uint8_t)ptr_pal[c]; d[1] = (uint8_t)(ptr_pal[c] >> 8); d[2] = (uint8_t)(ptr_pal[c] >> 16); d[3] = 255;
  }
  int hx = shapes[n].hx * shapes[n].sx, hy = shapes[n].hy * shapes[n].sy;
  wlog("  (the pointer: shape %d, %s, %d x %d, hot spot %d,%d)", n, shapes[n].name[0] ? shapes[n].name : "the task's", w, h, hx, hy);
  if (be->shape) be->shape(rgba, w, h, hx, hy);
  free(rgba);
}

void pointer_define(int n, const uint8_t *idx, int w, int h, int hx, int hy, int sx, int sy, const char *name) {
  if (n < 1 || n > 4 || w < 1 || h < 1) return;
  if (sx < 1) sx = 1;
  if (sy < 1) sy = 1;
  while (w * sx > 128 && sx > 1) sx >>= 1;           /* (the page takes a pointer of 128 by 128 at most) */
  while (h * sy > 128 && sy > 1) sy >>= 1;
  if (w * sx > 128) w = 128 / sx;
  if (h * sy > 128) h = 128 / sy;
  uint8_t *copy = malloc((size_t)(w * h));
  if (!copy) return;
  memcpy(copy, idx, (size_t)(w * h));
  free(shapes[n].idx);
  shapes[n].idx = copy; shapes[n].w = w; shapes[n].h = h; shapes[n].hx = hx; shapes[n].hy = hy;
  shapes[n].sx = sx; shapes[n].sy = sy; shapes[n].gen = ++ptr_gen;
  snprintf(shapes[n].name, sizeof shapes[n].name, "%s", name ? name : "");
  shapes[n].deflt = name && !strcasecmp(name, "ptr_default");
  if (n == (ptr_number & 0x7F)) task_pointer(0);
}
void pointer_palette(int c, uint32_t bbggrr) {
  if (c < 1 || c > 3 || ptr_pal[c] == (bbggrr & 0xFFFFFFu)) return;
  ptr_pal[c] = bbggrr & 0xFFFFFFu;
  for (int n = 1; n <= 4; n++) shapes[n].gen = ++ptr_gen;   /* (shown again in its new colours) */
  task_pointer(0);
}
void pointer_program(uint32_t n, uint32_t data, uint32_t width, uint32_t height, uint32_t hx, uint32_t hy) {
  if (n < 1 || n > 4 || !data || data == 0xFFFFFFFFu || width < 1 || width > 32 || height < 1 || height > 128) return;
  int w = (int)width * 4, h = (int)height;
  uint8_t idx[128 * 128];
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++)
    idx[y * w + x] = (uint8_t)(mem_rd8(data + (uint32_t)(y * (int)width + x / 4)) >> (2 * (x & 3)) & 3);
  uint32_t xe = 1, ye = 1; kernel_mode_variable(4, &xe); kernel_mode_variable(5, &ye);
  pointer_define((int)n, idx, w, h, (int)hx, (int)hy, xe > 1 ? 1 << (xe - 1) : 1, ye > 1 ? 1 << (ye - 1) : 1, 0);
}
int pointer_select(int n) {
  int old = ptr_number;
  ptr_number = n & 0xFF;
  task_pointer(0);
  return old;
}

int wimp_autoscrolling(void) { return (as.state & 3) != 0; }

/* While autoscrolling is on the pointer counts as over no window for Pointer_Leaving/Entering_Window, as on RISC OS:
 * the window it was over hears that it left at the next poll after autoscrolling is turned on, and the one it is over
 * that it entered at the next after it is turned off (the back end says nothing between). */
static int as_away;
static void as_enter_leave(void) {
  as_away = !as_away;
  PointerInfo p = { 640, 512, 0, 0xFFFFFFFFu, -1 };
  if (be->pointer) be->pointer(&p);
  if (wimp_by_handle(p.window) < 0) return;
  uint8_t b[4]; wrw(b, 0, p.window); wimp_push(as_away ? 4 : 5, b, 4);
}

/* A new state: the pointer routine is called when it changes (R0 the new, R1 the old). */
static void as_update(uint32_t s) {
  uint32_t old = as.state;
  as.state = s;
  as_status();
  if (as.state == old) return;
  if (as.rout == 1) { as_pointer(as.state); return; }
  if (as.rout < 0x8000) return;
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs); uint32_t psr = cpu.cpsr;
  cpu.r[0] = as.state; cpu.r[1] = old; cpu.r[12] = as.ws;
  call_arm(as.rout, MODE_SVC);
  memcpy(cpu.r, regs, sizeof regs); cpu.cpsr = psr;
}

static err_t autoscroll_swi(void) {
  uint32_t f = cpu.r[0], blk = cpu.r[1];
  if (f & 0x80) {                                     /* read */
    if (blk < 0x8000) return mkerr(0x28A, "Bad pointer in R1");
    as_status();
    cpu.r[0] = as.state;
    if (as.state & 3) {
      mem_wr32(blk, as.handle);
      for (int k = 0; k < 4; k++) mem_wr32(blk + 4 + 4 * k, (uint32_t)as.pz[k]);
      mem_wr32(blk + 20, (uint32_t)as.pause); mem_wr32(blk + 24, as.urout); mem_wr32(blk + 28, as.ws);
    }
    return 0;
  }
  if (!wimp_inited) return mkerr(0x280, "Wimp_AutoScroll: not a Wimp task");
  uint32_t h = as.handle; int32_t pz[4] = { 0, 0, 0, 0 }, pause = 0; uint32_t rout = 0, ws = 0;
  if (f & 3) {
    if (blk < 0x8000) return mkerr(0x28A, "Bad pointer in R1");
    h = mem_rd32(blk);
    if (wimp_by_handle(h) < 0) return bad_window(h);
    for (int k = 0; k < 4; k++) pz[k] = (int32_t)mem_rd32(blk + 4 + 4 * k);
    pause = (int32_t)mem_rd32(blk + 20); rout = mem_rd32(blk + 24); ws = mem_rd32(blk + 28);
  }
  as_update(0);                                       /* (any autoscroll there was, off) */
  as.handle = h; memcpy(as.pz, pz, sizeof pz);
  as.pause = pause == -1 ? AS_DEFAULT_PAUSE : pause;
  as.urout = rout; as.rout = rout >= 0x8000 ? rout : rout & 1; as.ws = ws;   /* (any odd number below &8000: the Wimp's own) */
  as_update(f & 7);
  wlog("Wimp_AutoScroll &%X window &%X zones %d,%d,%d,%d pause %d -> &%X", f, h, pz[0], pz[1], pz[2], pz[3], pause, as.state);
  cpu.r[0] = as.state;
  return 0;
}

/* At each poll while autoscrolling: whether to scroll now, and the event that does it (2 or 10, its block in b; none
 * else). The block names the window itself as the one it is behind, so it stays where it is in the stack. */
static uint32_t as_poll(uint8_t b[256]) {
  const uint32_t none = 0xFFFFFFFFu;
  as_update(as.state);
  int i = wimp_by_handle(as.handle);
  if (!(as.state & 3) || i < 0) return none;
  Win *w = &wins[i];
  uint32_t now = monotonic_cs();
  wrw(b, 0, w->handle); memcpy(b + 4, w->def, 24); wrw(b, 28, w->handle);
  if (!as.scrolling) {
    if (as.pausing) {
      if (!(as.state & 0x400)) { as.pausing = 0; return none; }
      if (mouse_x != as.last_x || mouse_y != as.last_y) { as.next_t = now + (uint32_t)as.pause; as.last_x = mouse_x; as.last_y = mouse_y; return none; }
      if ((int32_t)(now - as.next_t) < 0) return none;
    } else {
      if (as.state & 0x800) return none;
      if (as.pause) {
        if (as.state & 0x200) return none;
        as.next_t = now + (uint32_t)as.pause; as.last_x = mouse_x; as.last_y = mouse_y; as.pausing = 1;
        return none;
      }
    }
    as.scrolling = 1; as.pausing = 0;
    as_update(as.state);
    as.last_t = now; as.next_t = now + AS_DELAY;
    if (!(as.state & 4)) return none;
    wrw(b, 32, 0); wrw(b, 36, 0);                     /* (a Scroll_Request of no direction: scrolling starts) */
    return 10;
  }
  if ((int32_t)(now - as.next_t) < 0) return none;
  int32_t dt = (int32_t)(now - as.last_t);
  as.last_t = now; as.next_t = now + AS_DELAY;
  uint32_t s = as.state & (as.state << 4);            /* (the directions there is room in that the pointer is towards) */
  if (as.state & 4) {
    int32_t dx = 0, dy = 0;
    if (s & 0x10000) dx = -3;
    if (s & 0x20000) dy = -3;
    if (s & 0x40000) dx = 3;
    if (s & 0x80000) dy = 3;
    wrw(b, 32, (uint32_t)dx); wrw(b, 36, (uint32_t)dy);
    return 10;
  }
  if (!(s & 0xF0000)) return none;
  Box c = as_centre(i);
  c.x1 -= 2; c.y1 -= 2;                               /* (inclusive, by a pixel) */
  int32_t sx = rdw(w->def, 16), sy = rdw(w->def, 20);
  if (s & 0x50000) {
    int32_t d = mouse_x - ((s & 0x10000) ? c.x0 : c.x1);
    d = (d * dt) >> 5;
    if (d >= 0) d += 2;                               /* (against the rounding down when the window is opened) */
    sx += d;
  }
  if (s & 0xA0000) {
    int32_t d = mouse_y - ((s & 0x20000) ? c.y0 : c.y1);
    d = (d * dt) >> 5;
    if (d >= 0) d += 2;
    sy += d;
  }
  wrw(b, 20, (uint32_t)sx); wrw(b, 24, (uint32_t)sy);
  return 2;
}

static uint32_t last_shown;                                  /* when what was drawn was last shown */

static err_t poll(int idle) {
  uint32_t mask = cpu.r[0], blk = cpu.r[1], until = cpu.r[2], pw = cpu.r[3];
  /* A poll word (mask bit 22, R3 its address): non-zero gives PollWord_NonZero, before the redraws with bit 23 set,
   * else after the other events and before a null one. */
  int scan_pw = (mask & (1u << 22)) && !(mask & (1u << 13)), pw_first = scan_pw && (mask & (1u << 23));
  if (nfilters[0]) call_filters(0);
  tasks_check_acks();
  shared_sync(0);                                           /* (what other tasks set and loaded, now and then) */
  for (int i = 0; i < nwins; i++) if (wins[i].held == 2) wins[i].held = 0;
  for (int guard = 0; guard < 100000; guard++) {
    uint32_t reason = 0xFFFFFFFFu; uint8_t b[256]; memset(b, 0, sizeof b);
    caret_hide();
    tasks_receive(0);
    serve_pump();                                           /* (archives this task serves to OSSys's Filer) */
    tasks_run_asked();                                      /* (a file another process asked this one to open) */
    tasks_run_queued();                                     /* (what *Filer_Run asked for) */
    auto_redraws();
    if (as_away != ((as.state & 3) != 0)) as_enter_leave();
    if (pw_first && mem_rd32(pw)) { reason = 13; wrw(b, 0, pw); wrw(b, 4, mem_rd32(pw)); }
    if (reason == 0xFFFFFFFFu && !(mask & 2)) for (int k = 0; k < nstack; k++) { int i = stack[k]; if (wins[i].ninval && !wins[i].held) { reason = 1; wrw(b, 0, wins[i].handle); break; } }
    /* Messages that keep coming (a task window's output) would hold back the screen and the keyboard, which are
     * otherwise looked at only when nothing waits: every 20 ms or so they are looked at before the next message. */
    if (reason == 0xFFFFFFFFu && nqueue && be != &wimp_record_backend && monotonic_cs() - last_shown >= 2) {
      last_shown = monotonic_cs();
      caret_show();
      if (be->flush) be->flush();
      BeEvent ev; memset(&ev, 0, sizeof ev);
      int got = 0;
      while (be->poll && got < 8 && wimp_queue_room() > 2 && be->poll(0, &ev)) { wimp_input(&ev); memset(&ev, 0, sizeof ev); got++; }
      caret_hide();
      if (got) continue;
    }
    if (reason == 0xFFFFFFFFu && nqueue) {
      reason = queue[0].reason; memcpy(b, queue[0].block, 256);
      memmove(queue, queue + 1, sizeof queue[0] * (size_t)--nqueue);
      if (reason == 17) tasks_dequeued(b);
      if (reason >= 17 && reason <= 18 && !all_msgs && rdw(b, 16) != 0) {
        int wanted = 0; for (int k = 0; k < nmsgs; k++) if (msgs[k] == (uint32_t)rdw(b, 16)) wanted = 1;
        if (!wanted) { wlog("  (message &%X not in the task's list: not delivered)", rdw(b, 16)); if (reason == 18) tasks_delivered(b, reason); continue; }
      }
    }
    if (reason == 0xFFFFFFFFu && (as.state & 3)) reason = as_poll(b);          /* (Wimp_AutoScroll) */
    if (reason == 0xFFFFFFFFu && scan_pw && mem_rd32(pw)) { reason = 13; wrw(b, 0, pw); wrw(b, 4, mem_rd32(pw)); }
    if (reason == 0xFFFFFFFFu) {
      if (script_active()) {
        BeEvent ev; memset(&ev, 0, sizeof ev);               /* what a line put through the back end comes first */
        if (be->poll && be->poll(0, &ev)) { wimp_input(&ev); continue; }
        if (script_step()) continue;
        if (!quit_sent) { quit_sent = 1; wlog("script ended: Message_Quit"); wimp_message(17, 0, 0, 0, 0); continue; }
        wlog("script ended: the task polled again after Message_Quit; ending it");
        cpu.r[1] = 0; swi_call(0x11);
      }
      /* Nothing waiting: show what was drawn, and wait for input, a message, or the idle time. */
      int want_null = !(mask & 1);
      int32_t left = idle ? (int32_t)(until - monotonic_cs()) : 0;
      if (want_null && left <= 0) {
        BeEvent ev; memset(&ev, 0, sizeof ev);                /* input waiting comes before a null event */
        if (be != &wimp_record_backend && be->poll && be->poll(0, &ev)) { wimp_input(&ev); continue; }
        /* What was drawn is shown before a null event too: a task on null events (Paint's pencil, following the
         * pointer while a button is held) would otherwise show nothing until it stopped asking for them. */
        if (be->flush) { caret_show(); be->flush(); }
        last_shown = monotonic_cs();
        reason = 0;
      }
      else {
        caret_show();
        if (be->flush) be->flush();
        last_shown = monotonic_cs();
        /* (20 ms at a time; less while sound is made, so that the next fill is not late.) */
        int wait = want_null ? (left > 2 ? 20 : left * 10) : 20;
        if (sound_live) { sound_pump(1); if (wait > sound_wait_ms()) wait = sound_wait_ms(); }
        BeEvent ev; memset(&ev, 0, sizeof ev);
        int got = be->poll ? be->poll(wait, &ev) : 0;
        caret_hide();
        if (got) wimp_input(&ev);
        else if (be == &wimp_record_backend && !tasks_receive(want_null ? 0 : 20) && !script_active()) {
          if (!quit_sent) { quit_sent = 1; wlog("no input: Message_Quit"); wimp_message(17, 0, 0, 0, 0); }
          else { cpu.r[1] = 0; swi_call(0x11); }
        }
        continue;
      }
    }
    if (reason < 32 && (mask & (1u << reason)) && reason != 17 && reason != 18 && reason != 19) {
      if (reason == 0) continue;
      wlog("  (%s masked out)", reason_name(reason));
      continue;
    }
    mem_write(blk, b, 256);
    if (reason == 2) { int i = wimp_by_handle((uint32_t)rdw(b, 0)); if (i >= 0 && wins[i].held) wins[i].held = 2; }
    if (reason == 17 || reason == 18) { tasks_delivered(b, reason); script_delivered((uint32_t)rdw(b, 16)); shared_sync(1); }
    if (reason == 17 || reason == 18 || reason == 19) {
      wlog("Wimp_%s -> %s action &%X", idle ? "PollIdle" : "Poll", reason_name(reason), rdw(b, 16));
      if (verbose) wlog("  (from &%X, my_ref &%X, your_ref &%X; &%X &%X &%X &%X &%X &%X)", rdw(b, 4), rdw(b, 8), rdw(b, 12), rdw(b, 20), rdw(b, 24), rdw(b, 28), rdw(b, 32), rdw(b, 36), rdw(b, 40));
    }
    else if (reason == 6) wlog("Wimp_%s -> Mouse_Click %d,%d buttons %d window &%X icon %d", idle ? "PollIdle" : "Poll", rdw(b, 0), rdw(b, 4), rdw(b, 8), rdw(b, 12), rdw(b, 16));
    else if (reason == 8) wlog("Wimp_%s -> Key_Pressed &%X", idle ? "PollIdle" : "Poll", rdw(b, 24));
    else if (reason == 9) { char s[128]; int o = 0; for (int k = 0; k < 16 && rdw(b, 4 * k) >= 0; k++) o += snprintf(s + o, sizeof s - (size_t)o, " %d", rdw(b, 4 * k)); s[o] = 0; wlog("Wimp_%s -> Menu_Selection%s", idle ? "PollIdle" : "Poll", s); }
    else if (reason == 7) wlog("Wimp_%s -> User_Drag_Box %d,%d,%d,%d", idle ? "PollIdle" : "Poll", rdw(b, 0), rdw(b, 4), rdw(b, 8), rdw(b, 12));
    else if (reason) wlog("Wimp_%s -> %s window &%X", idle ? "PollIdle" : "Poll", reason_name(reason), rdw(b, 0));
    else if (!idle || logf) { static int nulls; if (nulls++ < 4) wlog("Wimp_%s -> Null_Reason_Code", idle ? "PollIdle" : "Poll"); }
    cpu.r[0] = reason;
    if (nfilters[1]) {
      call_filters(1);
      if (cpu.r[0] == 0xFFFFFFFFu) { wlog("  (claimed by a post-filter)"); continue; }
    }
    cpu.r[1] = blk;
    return 0;
  }
  return mkerr(0x1E6, "Wimp_Poll: too many events refused");
}

/* ------------------------------------------------------------------------------------------------ the sprite pool */

static uint32_t new_area(uint32_t size) {
  uint32_t a = heap_alloc(RMA_BASE, size);
  if (a) { mem_wr32(a, size); mem_wr32(a + 4, 0); mem_wr32(a + 8, 16); mem_wr32(a + 12, 16); }
  return a;
}

static err_t merge_sprites(uint32_t area, const char *file) {
  uint32_t r[16]; memcpy(r, cpu.r, sizeof r);
  uint32_t nb = KBUF_BASE + 0x5100; mem_write(nb, file, (uint32_t)strlen(file) + 1);
  cpu.r[0] = 0x100 + 11; cpu.r[1] = area; cpu.r[2] = nb;
  err_t e = swi_call(0x2E);
  memcpy(cpu.r, r, sizeof r);
  return e;
}

static void ensure_pool(void) {
  if (pool) return;
  pool = new_area(512 * 1024);
  rompool = new_area(256 * 1024);
  /* RISC OS 5's own Wimp sprites (the ROM's, in ResourceFS), as the ROM pool. */
  if (rompool && merge_sprites(rompool, "Resources:$.Resources.Wimp.Sprites22") && merge_sprites(rompool, "Resources:$.Resources.Wimp.Sprites"))
    wlog("  (no Wimp sprites in ResourceFS)");
}

/* Whether the Wimp's pools (the tasks' and the ROM's) have a sprite of the name. */
int wimp_pool_has(const char *name) {
  ensure_pool();
  uint32_t w, h;
  return !sprite_size(name, &w, &h);
}

/* The files *IconSprites has merged, by their host paths (for wimp_pool_save's finer pictures). */
static char merged[16][1100]; static int nmerged;

/* *IconSprites: a sprite file into the pool, the high-resolution variant (name22) when there is one. */
err_t wimp_iconsprites(const char *file) {
  wimp_setup();
  ensure_pool();
  char f22[1100]; snprintf(f22, sizeof f22, "%s22", file);
  char host[2048];
  uint32_t type = 0;   /* (the higher-resolution file, if it is a file: a directory of that name is passed over) */
  const char *which = !fs_resolve(f22, host, sizeof host, &type, 1) && type != 0x1000 ? f22 : file;
  err_t e = merge_sprites(pool, which);
  wlog("*IconSprites %s%s%s", which, e ? ": " : "", e ? errmsg(e) : "");
  if (!e && nmerged < 16) {
    char f11[1100]; snprintf(f11, sizeof f11, "%s11", file); type = 0;
    if (!fs_resolve(f11, host, sizeof host, &type, 1) && type != 0x1000) snprintf(merged[nmerged++], sizeof merged[0], "%s", host);
  }
  return e;
}

/* What the pool holds as the program ends (the build's run of an application's !Boot, riscos -sprites <dir>): each sprite
 * as <dir>/riscos_<name>.png, with the pictures of a finer file (Sprites11) beside each file *IconSprites merged as their
 * companions, as `riscos --boot` gives them. However the sprites came there: *IconSprites, or a program's own
 * Wimp_SpriteOp (one that merges its sprites and renames them for the application's name). How many. */
int wimp_pool_save(const char *dir) {
  if (!pool || !mem_rd32(pool + 4)) return 0;
  uint32_t end = mem_rd32(pool + 12), size = mem_rd32(pool);
  if (end < 16 || end > size) return 0;
  uint8_t *b = malloc(end - 4);
  if (!b || !mem_read(b, pool + 4, end - 4)) { free(b); return 0; }
  int n = sprite_file_to_pngs(b, end - 4, dir, "riscos_");
  free(b);
  for (int k = 0; n > 0 && k < nmerged; k++) sprite_companions(merged[k], dir);
  if (n <= 0) rmdir(dir);
  return n;
}

/* ------------------------------------------------------------------------------------------------ messages */

/* A task handle cut to its low half, as RISC OS's Wimp takes one (the ColourPicker module keeps only that much of its
   client's): every task's low half is the same here, so it can name only the task asking, in whose process the module
   runs. */
static uint32_t whole_task(uint32_t h) {
  return h && !(h >> 16) && h == (task_handle & 0xFFFF) && wimp_by_handle(h) < 0 ? task_handle : h;
}

static uint32_t textop_fg, textop_bg = 0xFFFFFF00u;               /* Wimp_TextOp 0's text and background colours */

static err_t send_message(void) {
  uint32_t reason = cpu.r[0], b = cpu.r[1], to = cpu.r[2];
  int32_t icon = (int32_t)cpu.r[3];
  wlog("Wimp_SendMessage %s action &%X to &%X icon %d", reason_name(reason), reason >= 17 ? mem_rd32(b + 16) : 0, to, icon);
  to = whole_task(to);
  uint8_t m[256]; memset(m, 0, sizeof m);
  uint32_t size = reason >= 17 ? mem_rd32(b) : 256;
  if (size > 256) size = 256;
  if (size < 20 && reason >= 17) size = 20;
  mem_read(m, b, size);
  if (reason >= 17) {
    if (reason == 19) {                                            /* an acknowledgement: stops the bounce, delivers nothing */
      tasks_acked((uint32_t)rdw(m, 12));
      /* R2 comes back as the task that owns the window or icon (programs ask so, Paint whether a drag ended on one of
       * its own windows): another task's by its slot, a window no RISC OS task has (a back end's stand-in, slot &7FF)
       * as a task that is none of them, a window no one has as 0. */
      int slot = to == 0xFFFFFFFEu ? tasks_owner(0xFFFF0000u | (uint32_t)icon) : tasks_owner(to);
      if ((to >> 20) == 0x7FF && (to & 1)) cpu.r[2] = 0x7F010001u;
      else if (slot >= 0 && slot != tasks_slot() && slot < 0x7FF) cpu.r[2] = (uint32_t)slot << 24 | 0x10001u;
      else if (to == 0 || to == task_handle || wimp_by_handle(to) >= 0 || to == 0xFFFFFFFEu || to == 0xFFFFFFFFu) cpu.r[2] = task_handle;
      else cpu.r[2] = 0;
      return 0;
    }
    if (rdw(m, 12)) tasks_acked((uint32_t)rdw(m, 12));            /* a reply acknowledges what it answers */
    wrw(m, 4, task_handle); wrw(m, 8, next_ref++);
    mem_wr32(b + 4, task_handle); mem_wr32(b + 8, (uint32_t)rdw(m, 8));
  }
  /* For a window that is not a RISC OS task's (a directory viewer, another program): the back end answers. */
  if (be->deliver && be->deliver(reason, m, (int)size, to, icon)) { cpu.r[2] = to; return 0; }
  /* Whose: a task, a window, an icon on the icon bar (window -2, R3 the icon), or everyone (0). */
  if (to == 0) {
    if (reason == 18) { tasks_broadcast(reason, m, (int)size); cpu.r[2] = 0; return 0; }
    wimp_push(reason, m, (int)size);
    tasks_broadcast(reason, m, (int)size);
    cpu.r[2] = 0;
    return 0;
  }
  int slot = to == 0xFFFFFFFEu ? tasks_owner(0xFFFF0000u | (uint32_t)icon) : tasks_owner(to);
  if (slot < 0 || slot == tasks_slot()) {
    if (to == task_handle || wimp_by_handle(to) >= 0 || to == 0xFFFFFFFEu || to == 0xFFFFFFFFu) {
      wimp_push(reason, m, (int)size);
      cpu.r[2] = task_handle;
      return 0;
    }
    if (reason == 18) { wlog("  (no one to deliver to: it comes back to the sender)"); wimp_push(19, m, (int)size); }
    cpu.r[2] = 0;
    return 0;
  }
  if (tasks_send(slot, reason, m, (int)size, to, icon, 0, 0)) {
    if (reason == 18) { wlog("  (task gone: it comes back to the sender)"); wimp_push(19, m, (int)size); }
    cpu.r[2] = 0;
    return 0;
  }
  cpu.r[2] = (uint32_t)slot << 24 | 0x10001u;
  return 0;
}

/* ------------------------------------------------------------------------------------------------ the SWIs */

/* A task is in the desktop: keys come from the Wimp's events, never from the terminal. */
int wimp_task_active(void) { return wimp_inited && !taskwin_on; }   /* (a task window's program is no task itself) */

/* Wimp_Extend 11, the furniture's sizes, in the block RISC OS 5's Wimp fills (`extend_getborderinfo` in its
 * s/NewSWIs): +0 the window (0 for any), then the borders (left, bottom, right, top), the back, close, title-bar gap,
 * title, gap, iconise and toggle-size icons' widths and the toggle's height, the vertical bar's gap, up arrow, well,
 * down arrow and gap, the adjust-size icon's height and width, then the horizontal bar's gap, right arrow, well, left
 * arrow and gap. Programs size their own panes from it (an editor's status line from the adjust icon's height). */
static void extend_furniture(uint32_t blk) {
  enum { DX = 2, BAR = 40 };                         /* this Wimp's border, and its title and scroll bars' thickness */
  int i = wimp_by_handle(mem_rd32(blk));
  int32_t b[24]; memset(b, 0, sizeof b);
  b[0] = (int32_t)mem_rd32(blk);
  uint32_t f; int32_t x1, y1, x0; int child;
  if (i >= 0) {
    Box o = wimp_outline(i), v = win_visible(&wins[i]);
    b[1] = v.x0 - o.x0; b[2] = v.y0 - o.y0; b[3] = o.x1 - v.x1; b[4] = o.y1 - v.y1;
    x1 = x0 = o.x1 - o.x0; y1 = o.y1 - o.y0;
    f = win_flags(&wins[i]);
    if (!(f & 0x80000000u)) {                        /* old-style flags: a title bar has all its icons, as RISC OS has */
      uint32_t n = 0;
      if (f & 1) n |= 0x0F000000u;
      if (f & 4) n |= 0x30000000u;
      if (f & 8) n |= 0x60000000u;
      f = n;
    }
    child = wins[i].nest_in != 0;
  } else {
    b[1] = DX; b[2] = BAR + DX; b[3] = BAR + DX; b[4] = BAR + DX;
    x1 = y1 = x0 = 0x200; f = 0x7F000000u; child = 0;
  }
  b[5] = f & (1u << 24) ? BAR : 0; x1 -= b[5];
  b[6] = f & (1u << 25) ? BAR : 0; x1 -= b[6];
  b[10] = (f & (1u << 25)) && !child ? BAR : 0; x1 -= b[10];
  if (f & (1u << 27)) { b[11] = BAR; b[12] = BAR; x1 -= BAR; y1 -= BAR; }
  b[8] = f & (1u << 26) ? x1 : 0;
  int vs = (f & (1u << 28)) != 0, hs = (f & (1u << 30)) != 0;
  if ((vs && hs) || (f & (1u << 29))) { b[18] = BAR; b[19] = BAR; y1 -= BAR; x0 -= BAR; }
  if (vs) {
    int32_t dn = BAR, up = BAR;
    if (y1 <= 0) dn = up = 0;
    else if (y1 < up + dn) { dn = y1 / 2; up = y1 - dn; }
    b[14] = up; b[15] = y1 - up - dn; b[16] = dn;
  }
  if (hs) {
    int32_t l = BAR, r = BAR;
    if (x0 <= 0) l = r = 0;
    else if (x0 < l + r) { l = x0 / 2; r = x0 - l; }
    b[21] = r; b[22] = x0 - l - r; b[23] = l;
  }
  for (int k = 1; k < 24; k++) mem_wr32(blk + 4u * (uint32_t)k, (uint32_t)b[k]);
  wlog("Wimp_Extend 11 &%X -> %d,%d,%d,%d", (uint32_t)b[0], b[1], b[2], b[3], b[4]);
}

err_t swi_wimp(uint32_t n) {
  wimp_setup();
  uint32_t k = n & 63;
  const char *nm = names[k] ? names[k] : "?";
  char s1[256], s2[256];
  if (k != 7 && k != 33) caret_hide();
  switch (k) {
    case 0: {                                                     /* Initialise */
      uint32_t version = cpu.r[0];
      str_at(cpu.r[2], s1, sizeof s1);
      snprintf(task_name, sizeof task_name, "%s", s1);
      char ml[512] = ""; int o = 0;
      nmsgs = 0; all_msgs = version < 300;
      if (version >= 300 && cpu.r[3]) {
        if (!mem_rd32(cpu.r[3])) all_msgs = 1;
        for (uint32_t a = cpu.r[3]; nmsgs < 64; a += 4) { uint32_t m = mem_rd32(a); if (!m) break; msgs[nmsgs++] = m; o += snprintf(ml + o, sizeof ml - (size_t)o, " &%X", m); }
      } else all_msgs = 1;
      wlog("Wimp_Initialise version %u, \"%s\", messages:%s", version, s1, all_msgs ? " all" : ml);
      wimp_inited = 1;
      wimp_start();
      if (be == &wimp_ossys_backend) wimp_ossys_initialised();
      tasks_join();
      task_handle = tasks_slot() == 0xF ? 0x00010001u : ((uint32_t)tasks_slot() << 24) | 0x10001u;
      polled_since_start = 0;
      if (tasks_slot() != 0xF) next_ref = (uint32_t)tasks_slot() << 24 | 0x100;   /* references unique between tasks */
      vars_set("Wimp$State", "desktop", 0);
      ensure_pool();
      if (tasks_slot() != 0xF) {                                    /* Message_TaskInitialise to everyone */
        uint8_t m[256]; memset(m, 0, sizeof m);
        uint32_t len = (uint32_t)strlen(task_name) + 1;
        wrw(m, 0, (28 + len + 3) & ~3u); wrw(m, 4, task_handle); wrw(m, 8, next_ref++); wrw(m, 16, 0x400C2);
        wrw(m, 20, 0); wrw(m, 24, app_end - APP_BASE); memcpy(m + 28, task_name, len);
        tasks_broadcast(17, m, (int)((28 + len + 3) & ~3u));
      }
      cpu.r[0] = WIMP_VERSION; cpu.r[1] = task_handle;
      return 0;
    }
    case 1: {                                                     /* CreateWindow */
      int i = 0; while (i < nwins && wins[i].used) i++;
      if (i == MAXWIN) return mkerr(0x286, "No room for another window");
      if (i == nwins) nwins++;
      Win *w = &wins[i]; memset(w, 0, sizeof *w); w->used = 1; w->handle = wimp_handle_of(i);
      mem_read(w->def, cpu.r[1], 88);
      w->nicons = rdw(w->def, 84); if (w->nicons > MAXICON) w->nicons = MAXICON;
      for (int c = 0; c < w->nicons; c++) mem_read(w->icons[c], cpu.r[1] + 88 + 32u * (uint32_t)c, 32);
      uint8_t title[32]; memset(title, 0, sizeof title); wrw(title, 16, (uint32_t)rdw(w->def, 56)); memcpy(title + 20, w->def + 72, 12);
      icon_desc(title, s1, sizeof s1);
      wlog("Wimp_CreateWindow &%X: title %s, visible %d,%d,%d,%d, extent %d,%d,%d,%d, flags &%08X, colours %u/%u, %d icons", w->handle, s1,
           rdw(w->def, 0), rdw(w->def, 4), rdw(w->def, 8), rdw(w->def, 12), rdw(w->def, 40), rdw(w->def, 44), rdw(w->def, 48), rdw(w->def, 52),
           (uint32_t)rdw(w->def, 28), w->def[34], w->def[35], w->nicons);
      for (int c = 0; c < w->nicons; c++) { icon_desc(w->icons[c], s2, sizeof s2); wlog("  icon %d %d,%d,%d,%d flags &%08X %s", c, rdw(w->icons[c], 0), rdw(w->icons[c], 4), rdw(w->icons[c], 8), rdw(w->icons[c], 12), (uint32_t)rdw(w->icons[c], 16), s2); }
      cpu.r[0] = w->handle;
      return 0;
    }
    case 2: {                                                     /* CreateIcon */
      uint32_t h = mem_rd32(cpu.r[1]);
      uint8_t ic[32]; mem_read(ic, cpu.r[1] + 4, 32); icon_desc(ic, s1, sizeof s1);
      if (h == 0xFFFFFFFFu || h == 0xFFFFFFFEu || (int32_t)h <= -3) {
        int slot = 0; while (slot < nbaricons && rdw(baricons[slot], 0) != 0x7FFFFFFF) slot++;
        if (slot == MAXBAR) return mkerr(0x287, "No room for another icon");
        memcpy(baricons[slot], &h, 4); memcpy(baricons[slot] + 4, ic, 32);
        if (slot == nbaricons) nbaricons++;
        int handle = tasks_slot() == 0xF ? slot : tasks_slot() * MAXBAR + slot;
        wlog("Wimp_CreateIcon on the icon bar (%s, priority &%X): %d,%d,%d,%d flags &%08X %s -> %d", (int32_t)h == -1 ? "right" : (int32_t)h == -2 ? "left" : "by priority",
             cpu.r[0], rdw(ic, 0), rdw(ic, 4), rdw(ic, 8), rdw(ic, 12), (uint32_t)rdw(ic, 16), s1, handle);
        if (be->iconbar) be->iconbar(slot, 0);
        tasks_publish();
        cpu.r[0] = (uint32_t)handle;
        return 0;
      }
      int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      /* The first deleted icon's slot is used again, as the Wimp does (a program sizes its blocks by the count). */
      int slot = 0; while (slot < wins[i].nicons && !((uint32_t)rdw(wins[i].icons[slot], 16) & 0x800000)) slot++;
      if (slot == MAXICON) return mkerr(0x287, "No room for another icon");
      memcpy(wins[i].icons[slot], ic, 32);
      if (slot == wins[i].nicons) wins[i].nicons++;
      invalidate_icon(i, slot);
      wlog("Wimp_CreateIcon in &%X: %d,%d,%d,%d flags &%08X %s -> %d", h, rdw(ic, 0), rdw(ic, 4), rdw(ic, 8), rdw(ic, 12), (uint32_t)rdw(ic, 16), s1, slot);
      cpu.r[0] = (uint32_t)slot;
      return 0;
    }
    case 3: case 6: {                                             /* DeleteWindow, CloseWindow */
      uint32_t h = mem_rd32(cpu.r[1]); int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      wlog("Wimp_%s &%X", nm, h);
      close_win(i);
      wins[i].nest_hidden = 0;
      /* (Closed by its task, a nested window leaves its parent, as RISC OS's Wimp does: it does not come back with it,
         and a Wimp_OpenWindow without "TASK" opens it at the top level.) */
      wins[i].nest_in = 0; wins[i].nest_flags = 0;
      if (k == 3) {
        wins[i].used = 0;
        for (int j = 0; j < nwins; j++) if (wins[j].nest_in == i + 1) { wins[j].nest_in = 0; wins[j].nest_hidden = 0; }
      }
      tasks_publish();
      return 0;
    }
    case 4: {                                                     /* DeleteIcon */
      uint32_t h = mem_rd32(cpu.r[1]), ic = mem_rd32(cpu.r[1] + 4);
      wlog("Wimp_DeleteIcon &%X %d", h, ic);
      if ((int32_t)h == -1 || (int32_t)h == -2) {
        int slot = tasks_slot() == 0xF ? (int)ic : (int)ic - tasks_slot() * MAXBAR;
        if (slot >= 0 && slot < nbaricons) { wrw(baricons[slot], 0, 0x7FFFFFFF); if (be->iconbar) be->iconbar(slot, 2); }
        return 0;
      }
      int i = wimp_by_handle(h);
      if (i >= 0 && ic < (uint32_t)wins[i].nicons) {
        invalidate_icon(i, (int)ic);
        wrw(wins[i].icons[ic], 16, (uint32_t)rdw(wins[i].icons[ic], 16) | 0x800000);
        if ((int)ic == wins[i].nicons - 1) wins[i].nicons--;
      }
      return 0;
    }
    case 5: {                                                     /* OpenWindow */
      uint32_t h = mem_rd32(cpu.r[1]); int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      uint8_t nb[28]; mem_read(nb, cpu.r[1] + 4, 28);
      wlog("Wimp_OpenWindow &%X at %d,%d,%d,%d scroll %d,%d behind %d%s", h, rdw(nb, 0), rdw(nb, 4), rdw(nb, 8), rdw(nb, 12), rdw(nb, 16), rdw(nb, 20), rdw(nb, 24), wins[i].open ? "" : " (opening)");
      /* Nested (RISC OS 4's form): R3 the parent (-1 the top level), R4 how it follows the parent, bit 0 the flags at
         R1+32 taken as the window's. */
      if (cpu.r[2] == 0x4B534154u) {
        int p = (int32_t)cpu.r[3] == -1 ? -1 : wimp_by_handle(cpu.r[3]);
        for (int q = p, d = 0; q >= 0 && d < 16; q = wins[q].nest_in - 1, d++) if (q == i) p = -1;   /* (never its own) */
        wins[i].nest_in = p + 1; wins[i].nest_flags = p >= 0 ? cpu.r[4] : 0;
        if (cpu.r[4] & 1) wrw(wins[i].def, 28, (mem_rd32(cpu.r[1] + 32) & ~0xF0000u) | (win_flags(&wins[i]) & 0xF0000u));
        wlog("  (nested in &%X, linked &%X)", p >= 0 ? wins[p].handle : 0xFFFFFFFFu, cpu.r[4]);
      }
      /* A nested window whose parent is closed shows nothing (RISC OS draws no part of it) until the parent opens. */
      int p = wins[i].nest_in - 1;
      if (p >= 0 && wins[p].used && !wins[p].open) {
        close_win(i);
        memcpy(wins[i].def, nb, 24); wins[i].nest_hidden = 1; wins[i].held = 0; wins[i].nest_order = -++hidden_seq;
        wlog("  (its parent is closed: shown when it opens)");
        return 0;
      }
      wins[i].nest_hidden = 0;
      open_window(i, nb);
      wins[i].held = 0;
      return 0;
    }
    case 7: case 33:                                              /* Poll, PollIdle */
      /* Back from a screen of its own: the desktop's mode again, and every window drawn afresh. */
      if (screen_taken) { screen_give_back(); ensure_screen(); for (int i = 0; i < nwins; i++) if (wins[i].open) invalidate_all(i); }
      if (!polled_since_start) tasks_first_poll(task_handle);
      polled_since_start = 1; return poll(k == 33);
    case 8: {                                                     /* RedrawWindow */
      uint32_t h = mem_rd32(cpu.r[1]); int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      wlog("Wimp_RedrawWindow &%X", h);
      redraw_begin(i, wins[i].inval, wins[i].ninval, 1); wins[i].ninval = 0;
      cpu.r[0] = (uint32_t)redraw_next(cpu.r[1]);
      return 0;
    }
    case 9: {                                                     /* UpdateWindow */
      uint32_t h = mem_rd32(cpu.r[1]); int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      int32_t x0 = (int32_t)mem_rd32(cpu.r[1] + 4), y0 = (int32_t)mem_rd32(cpu.r[1] + 8), x1 = (int32_t)mem_rd32(cpu.r[1] + 12), y1 = (int32_t)mem_rd32(cpu.r[1] + 16);
      wlog("Wimp_UpdateWindow &%X work area %d,%d,%d,%d", h, x0, y0, x1, y1);
      Box b = { x0 + win_wx(&wins[i]), y0 + win_wy(&wins[i]), x1 + win_wx(&wins[i]), y1 + win_wy(&wins[i]) };
      redraw_begin(i, &b, 1, 0);
      cpu.r[0] = (uint32_t)redraw_next(cpu.r[1]);
      return 0;
    }
    case 10: {                                                    /* GetRectangle: one rectangle a redraw */
      uint32_t h = mem_rd32(cpu.r[1]); int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      cpu.r[0] = (uint32_t)redraw_next(cpu.r[1]);
      wlog("Wimp_GetRectangle &%X -> %s", h, cpu.r[0] ? "more" : "done");
      return 0;
    }
    case 11: {                                                    /* GetWindowState */
      uint32_t h = mem_rd32(cpu.r[1]); int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      state_block(i, cpu.r[1]);
      /* (One open within a closed parent is open, with that parent, as on RISC OS.) */
      if (wins[i].nest_hidden && wins[i].nest_in) mem_wr32(cpu.r[1] + 32, mem_rd32(cpu.r[1] + 32) | 0x10000u);
      if (cpu.r[2] == 0x4B534154u) {
        int p = wins[i].nest_hidden && wins[i].nest_in ? wins[i].nest_in - 1 : nest_parent(i);
        cpu.r[3] = p >= 0 ? wins[p].handle : 0xFFFFFFFFu; cpu.r[4] = p >= 0 ? wins[i].nest_flags : 0;
      }
      wlog("Wimp_GetWindowState &%X", h);
      return 0;
    }
    case 12: {                                                    /* GetWindowInfo (bit 0 of R1: without the icons) */
      uint32_t b = cpu.r[1] & ~1u; uint32_t h = mem_rd32(b); int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      mem_write(b + 4, wins[i].def, 88);
      if (!(cpu.r[1] & 1)) for (int c = 0; c < wins[i].nicons; c++) mem_write(b + 92 + 32u * (uint32_t)c, wins[i].icons[c], 32);
      mem_wr32(b + 88, (uint32_t)wins[i].nicons);
      wlog("Wimp_GetWindowInfo &%X%s", h, cpu.r[1] & 1 ? " (header only)" : "");
      return 0;
    }
    case 13: {                                                    /* SetIconState */
      uint32_t h = mem_rd32(cpu.r[1]), ic = mem_rd32(cpu.r[1] + 4), eor = mem_rd32(cpu.r[1] + 8), clr = mem_rd32(cpu.r[1] + 12);
      wlog("Wimp_SetIconState &%X %d eor &%X clear &%X", h, ic, eor, clr);
      if ((int32_t)h == -1 || (int32_t)h == -2) {
        int slot = tasks_slot() == 0xF ? (int)ic : (int)ic - tasks_slot() * MAXBAR;
        if (slot >= 0 && slot < nbaricons) { wrw(baricons[slot] + 4, 16, (((uint32_t)rdw(baricons[slot] + 4, 16)) & ~clr) ^ eor); if (be->iconbar) be->iconbar(slot, 1); }
        return 0;
      }
      int i = wimp_by_handle(h);
      if (i < 0) return bad_window(h);
      if (ic < (uint32_t)wins[i].nicons) {
        uint8_t *x = wins[i].icons[ic]; wrw(x, 16, (((uint32_t)rdw(x, 16)) & ~clr) ^ eor);
        invalidate_icon(i, (int)ic);
      }
      return 0;
    }
    case 14: {                                                    /* GetIconState */
      uint32_t h = mem_rd32(cpu.r[1]), ic = mem_rd32(cpu.r[1] + 4);
      int i = wimp_by_handle(h);
      int slot = tasks_slot() == 0xF ? (int)ic : (int)ic - tasks_slot() * MAXBAR;
      if (i >= 0 && ic < (uint32_t)wins[i].nicons) mem_write(cpu.r[1] + 8, wins[i].icons[ic], 32);
      else if (((int32_t)h == -1 || (int32_t)h == -2) && slot >= 0 && slot < nbaricons) mem_write(cpu.r[1] + 8, baricons[slot] + 4, 32);
      else if (i >= 0) {
        /* An icon the window does not have (-1 among them) is no error: the Wimp answers a deleted icon with a null
         * name in its first data word, the rest being what its registers held, the caller's R6 to R9, R3 and R4. */
        uint8_t b[32];
        for (int r = 0; r < 4; r++) wrw(b, 4 * r, cpu.r[6 + r]);
        wrw(b, 16, 0x800000); wrw(b, 20, 13); wrw(b, 24, cpu.r[3]); wrw(b, 28, cpu.r[4]);
        mem_write(cpu.r[1] + 8, b, 32);
      } else return bad_window(h);
      wlog("Wimp_GetIconState &%X %d", h, ic);
      return 0;
    }
    case 15: {                                                    /* GetPointerInfo */
      uint32_t b = cpu.r[1];
      PointerInfo p = { 640, 512, 0, 0xFFFFFFFFu, -1 };
      if (be->pointer) be->pointer(&p);
      mem_wr32(b, (uint32_t)p.x); mem_wr32(b + 4, (uint32_t)p.y); mem_wr32(b + 8, (uint32_t)p.buttons); mem_wr32(b + 12, p.window); mem_wr32(b + 16, (uint32_t)p.icon);
      wlog("Wimp_GetPointerInfo -> %d,%d, buttons %d, window &%X, icon %d", p.x, p.y, p.buttons, p.window, p.icon);
      return 0;
    }
    case 16: {                                                    /* DragBox */
      if ((int32_t)cpu.r[1] <= 0) { wlog("Wimp_DragBox cancel"); drag_unbound(); if (be->drag) be->drag(-1, 0, 0); return 0; }
      uint32_t b = cpu.r[1];
      int type = (int)mem_rd32(b + 4);
      Box box = { (int32_t)mem_rd32(b + 8), (int32_t)mem_rd32(b + 12), (int32_t)mem_rd32(b + 16), (int32_t)mem_rd32(b + 20) };
      Box bounds = { (int32_t)mem_rd32(b + 24), (int32_t)mem_rd32(b + 28), (int32_t)mem_rd32(b + 32), (int32_t)mem_rd32(b + 36) };
      wlog("Wimp_DragBox type %d window &%X box %d,%d,%d,%d", type, mem_rd32(b), box.x0, box.y0, box.x1, box.y1);
      drag_bound(type, box, bounds);
      if (be->drag) be->drag(type, &box, &bounds);
      return 0;
    }
    case 17: {                                                    /* ForceRedraw */
      uint32_t h = cpu.r[0];
      wlog("Wimp_ForceRedraw &%X %d,%d,%d,%d", h, (int32_t)cpu.r[1], (int32_t)cpu.r[2], (int32_t)cpu.r[3], (int32_t)cpu.r[4]);
      int i = wimp_by_handle(h);
      /* R1 "TASK": R2 an item of the window's furniture (3 its title bar) redrawn (RISC OS 4); the title is the desktop's. */
      if (i >= 0 && cpu.r[1] == 0x4B534154u) { if (cpu.r[2] == 3 && be->retitle) be->retitle(i); return 0; }
      if (i >= 0) wimp_invalidate(i, (Box){ (int32_t)cpu.r[1] + win_wx(&wins[i]), (int32_t)cpu.r[2] + win_wy(&wins[i]), (int32_t)cpu.r[3] + win_wx(&wins[i]), (int32_t)cpu.r[4] + win_wy(&wins[i]) });
      else if (h == 0xFFFFFFFFu) {
        Box b = { (int32_t)cpu.r[1], (int32_t)cpu.r[2], (int32_t)cpu.r[3], (int32_t)cpu.r[4] };
        /* Over a title bar: the title is read again from the window's block. */
        for (int j = 0; j < nstack; j++) {
          Box o = wimp_outline(stack[j]), v = win_visible(&wins[stack[j]]);
          Box t = box_and(b, (Box){ o.x0, v.y1, o.x1, o.y1 });
          if (!box_empty(&t) && be->retitle) be->retitle(stack[j]);
        }
        wimp_expose(b);
      }
      return 0;
    }
    case 18: {                                                    /* SetCaretPosition */
      int i = wimp_by_handle(cpu.r[0]);
      wlog("Wimp_SetCaretPosition &%X icon %d at %d,%d height &%X index %d", cpu.r[0], (int32_t)cpu.r[1], (int32_t)cpu.r[2], (int32_t)cpu.r[3], cpu.r[4], (int32_t)cpu.r[5]);
      caret_to(i, (int32_t)cpu.r[1], (int32_t)cpu.r[2], (int32_t)cpu.r[3], (int32_t)cpu.r[4], (int32_t)cpu.r[5], 1);
      return 0;
    }
    case 19: {                                                    /* GetCaretPosition */
      uint32_t b = cpu.r[1];
      mem_wr32(b, caret_win >= 0 ? wins[caret_win].handle : 0xFFFFFFFFu); mem_wr32(b + 4, (uint32_t)caret_icon);
      mem_wr32(b + 8, (uint32_t)caret_x); mem_wr32(b + 12, (uint32_t)caret_y); mem_wr32(b + 16, (uint32_t)caret_h); mem_wr32(b + 20, (uint32_t)caret_index);
      wlog("Wimp_GetCaretPosition");
      return 0;
    }
    case 20: case 40: {                                           /* CreateMenu, CreateSubMenu */
      /* A new menu tree, or none, closes the dialogue boxes the last one opened (the Wimp's transient windows). */
      if (cpu.r[1] == 0xFFFFFFFFu) { wlog("Wimp_%s close", nm); wimp_close_menus(); return 0; }
      wlog("Wimp_%s &%X at %d,%d:", nm, cpu.r[1], (int32_t)cpu.r[2], (int32_t)cpu.r[3]);
      log_menu(cpu.r[1], 0);
      int i = wimp_by_handle(cpu.r[1]);
      if (k == 20 && (i < 0 || cpu.r[1] != menu_tree)) {
        if (menu_win >= 0 && menu_win != i) wimp_close_menus_window_only();
      }
      if (i >= 0) {                                               /* a window as a menu: opened with its top left there */
        wimp_open_menu_window(i, (int32_t)cpu.r[2], (int32_t)cpu.r[3]);
        if (k == 20) { if (menu_tree && be->menu) be->menu(0, 0, 0); menu_tree = 0; }
        return 0;
      }
      if (k == 20) {
        if (cpu.r[1] >= 0x8000 && !(cpu.r[1] & 3)) { menu_tree = cpu.r[1]; if (be->menu) be->menu(menu_tree, (int32_t)cpu.r[2], (int32_t)cpu.r[3]); }
      } else if (be->submenu) be->submenu(cpu.r[1], (int32_t)cpu.r[2], (int32_t)cpu.r[3]);
      return 0;
    }
    case 21: {                                                    /* DecodeMenu: the entries' texts, joined by "." */
      uint32_t m = cpu.r[1], sel = cpu.r[2], out = cpu.r[3];
      char res[256]; int o = 0;
      for (int d = 0; d < 16 && m >= 0x8000 && !(m & 3); d++) {
        int32_t ix = (int32_t)mem_rd32(sel + 4u * (uint32_t)d); if (ix < 0) break;
        uint32_t e = m + 28 + 24u * (uint32_t)ix;
        uint8_t ic[32]; memset(ic, 0, sizeof ic); wrw(ic, 16, mem_rd32(e + 8)); mem_read(ic + 20, e + 12, 12);
        char t[160]; icon_desc(ic, t, sizeof t);
        char *q = t; if (*q == '"') { q++; char *z = strchr(q, '"'); if (z) *z = 0; }
        o += snprintf(res + o, sizeof res - (size_t)o, "%s%s", o ? "." : "", q);
        m = mem_rd32(e + 4);
      }
      mem_write(out, res, (uint32_t)strlen(res) + 1);
      wlog("Wimp_DecodeMenu -> \"%s\"", res);
      return 0;
    }
    case 22: {                                                    /* WhichIcon: the icons whose flags match */
      int i = wimp_by_handle(cpu.r[0]); if (i < 0) return bad_window(cpu.r[0]);
      uint32_t out = cpu.r[1], mask = cpu.r[2], want = cpu.r[3];
      for (int c = 0; c < wins[i].nicons; c++) if ((((uint32_t)rdw(wins[i].icons[c], 16)) & mask) == (want & mask)) { mem_wr32(out, (uint32_t)c); out += 4; }
      mem_wr32(out, 0xFFFFFFFFu);
      wlog("Wimp_WhichIcon &%X mask &%X", cpu.r[0], mask);
      return 0;
    }
    case 23: {                                                    /* SetExtent */
      int i = wimp_by_handle(cpu.r[0]); if (i < 0) return bad_window(cpu.r[0]);
      mem_read(wins[i].def + 40, cpu.r[1], 16);
      wlog("Wimp_SetExtent &%X %d,%d,%d,%d", cpu.r[0], rdw(wins[i].def, 40), rdw(wins[i].def, 44), rdw(wins[i].def, 48), rdw(wins[i].def, 52));
      if (wins[i].open && be->opened) be->opened(i, 0);
      return 0;
    }
    case 24: {                                          /* Wimp_SetPointerShape: RISC OS 2's, as OS_Word 21,0 */
      wlog("Wimp_SetPointerShape %u", cpu.r[0]);
      pointer_program(cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3], cpu.r[4], cpu.r[5]);
      pointer_select((int)cpu.r[0]);
      return 0;
    }
    case 25: return open_template(cpu.r[1]);
    case 26: wlog("Wimp_CloseTemplate"); free(tfile); tfile = 0; return 0;
    case 27: return load_template();
    case 28: wlog("Wimp_ProcessKey &%X (no other task takes it)", cpu.r[0]); return 0;
    case 29: {
      wlog("Wimp_CloseDown");
      if (tasks_slot() != 0xF) {
        uint8_t m[24]; memset(m, 0, sizeof m); wrw(m, 0, 20); wrw(m, 4, task_handle); wrw(m, 8, next_ref++); wrw(m, 16, 0x400C3);
        tasks_broadcast(17, m, 20);
      }
      tasks_leave();
      as.state = 0; as.scrolling = as.pausing = 0; as_pointer(0); as_away = 0;
      wimp_inited = 0; vars_set("Wimp$State", "commands", 0);
      return 0;
    }
    case 30: {
      str_at(cpu.r[0], s1, sizeof s1);
      if (cli_loads_module(s1)) {                                 /* (a module: this task's, so loaded here) */
        wlog("Wimp_StartTask \"%s\" (a module, here)", s1);
        /* A helper the user's PreDesk put in every process is this task's already. */
        extern int module_was_loaded, module_keep_loaded;
        module_was_loaded = 0; module_keep_loaded = 1;
        err_t e = cli_vectored(s1); cpu.r[0] = 0;
        module_keep_loaded = 0;
        return module_was_loaded ? 0 : e;
      }
      /* A module's task started as RISC OS's idiom has it: its command enters the module, whose start code, finding
       * itself no task yet, becomes one for a moment to start its command again as a new task, and ends. In the process
       * started for that command, the new task is this process: the command runs again here once the code has ended
       * (its workspace says so the second time), rather than in yet another process, which would start another. */
      extern int started_by_wimp;
      char w0[256]; int n0 = 0; const char *q = s1; while (*q == ' ' || *q == '*') q++;
      while (*q && *q != ' ' && n0 < 255) w0[n0++] = *q++;
      w0[n0] = 0;
      if (started_by_wimp && !task_rerun[0] && !strcasecmp(s1, start_command) && module_file_command(w0)) {
        wlog("Wimp_StartTask \"%s\": the module's own task, which this process becomes when the code now running ends", s1);
        snprintf(task_rerun, sizeof task_rerun, "%s", s1);
        cpu.r[0] = 0;
        return 0;
      }
      int started; uint32_t t = tasks_start(s1, &started);
      shared_sync(1);                                             /* (what it set and loaded meanwhile) */
      wlog("Wimp_StartTask \"%s\"%s -> &%X", s1, started ? "" : " (not started)", t);
      cpu.r[0] = t;
      return 0;
    }
    case 31: {                                                    /* ReportError */
      char t[256] = ""; if (cpu.r[2]) str_at(cpu.r[2], t, sizeof t);
      uint32_t flags = cpu.r[1];
      if (be->report) { cpu.r[1] = be->report(cpu.r[0], flags, t, flags & 0x100 ? cpu.r[5] : 0); wlog("Wimp_ReportError &%X \"%s\" flags &%X from \"%s\" -> %u", mem_rd32(cpu.r[0]), errmsg(cpu.r[0]), flags, t, cpu.r[1]); return 0; }
      wlog("Wimp_ReportError &%X \"%s\" flags &%X from \"%s\" -> OK", mem_rd32(cpu.r[0]), errmsg(cpu.r[0]), flags, t);
      fprintf(stderr, "%s: %s\n", *t ? t : "Error", errmsg(cpu.r[0]));
      cpu.r[1] = 1;
      return 0;
    }
    case 32: {                                                    /* GetWindowOutline */
      uint32_t h = mem_rd32(cpu.r[1]); int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      Box o = wimp_outline(i);
      mem_wr32(cpu.r[1] + 4, (uint32_t)o.x0); mem_wr32(cpu.r[1] + 8, (uint32_t)o.y0);
      mem_wr32(cpu.r[1] + 12, (uint32_t)o.x1); mem_wr32(cpu.r[1] + 16, (uint32_t)o.y1);
      wlog("Wimp_GetWindowOutline &%X", h);
      return 0;
    }
    case 34: {                                                    /* PlotIcon: inside a redraw, at the work area's origin */
      uint8_t ic[32]; mem_read(ic, cpu.r[1], 32); icon_desc(ic, s1, sizeof s1);
      wlog("Wimp_PlotIcon %s", s1);
      if (rwin >= 0 && rhave) { clip = rcur; draw_icon(&wins[rwin], -1, ic, win_wx(&wins[rwin]), win_wy(&wins[rwin])); }
      return 0;
    }
    case 35: wlog("Wimp_SetMode %d (the mode stays)", (int32_t)cpu.r[0]); return 0;
    case 36: wlog("Wimp_SetPalette (ignored)"); return 0;
    case 37: for (int c = 0; c < 16; c++) mem_wr32(cpu.r[1] + 4u * (uint32_t)c, wimp_palette[c] | (uint32_t)c);
      mem_wr32(cpu.r[1] + 64, 0); mem_wr32(cpu.r[1] + 68, 0x00FFFF00); mem_wr32(cpu.r[1] + 72, 0); mem_wr32(cpu.r[1] + 76, 0x0000FF00);
      wlog("Wimp_ReadPalette"); return 0;
    case 38: wlog("Wimp_SetColour %u", cpu.r[0]); ensure_screen(); return set_wimp_colour(cpu.r[0]);
    case 39: return send_message();
    case 41: {                                                    /* SpriteOp: on the pool */
      ensure_pool();
      str_at(cpu.r[2], s1, sizeof s1);
      uint32_t op = cpu.r[0] & 0xFF;
      uint32_t r1 = cpu.r[1];
      if (op == 36 && !(cpu.r[3] & 0x20)) {                       /* (the pointer's colours first the Wimp's own) */
        static const uint32_t wimp_ptr[3] = { 0xFFFF00u, 0x990000u, 0x0000FFu };
        for (int c = 1; c < 4; c++) pointer_palette(c, wimp_ptr[c - 1]);
      }
      cpu.r[0] = 0x100 | op; cpu.r[1] = pool;
      err_t e = swi_call(0x2E);
      if (e && rompool) { cpu.r[0] = 0x100 | op; cpu.r[1] = rompool; e = swi_call(0x2E); }
      cpu.r[1] = r1;
      if (op == 40 && !e) wlog("Wimp_SpriteOp 40 \"%s\" -> %u x %u, mode &%X", s1, cpu.r[3], cpu.r[4], cpu.r[6]);
      else wlog("Wimp_SpriteOp %u \"%s\"%s", op, s1, e ? " -> not found" : "");
      return e;
    }
    case 42: ensure_pool(); cpu.r[0] = rompool; cpu.r[1] = pool; wlog("Wimp_BaseOfSprites"); return 0;
    case 43: {                                                    /* BlockCopy: work area box R1-R4 to R5, R6 */
      int i = wimp_by_handle(cpu.r[0]); if (i < 0) return bad_window(cpu.r[0]);
      Win *w = &wins[i];
      int32_t dx = (int32_t)cpu.r[5] - (int32_t)cpu.r[1], dy = (int32_t)cpu.r[6] - (int32_t)cpu.r[2];
      Box src = { (int32_t)cpu.r[1] + win_wx(w), (int32_t)cpu.r[2] + win_wy(w), (int32_t)cpu.r[3] + win_wx(w), (int32_t)cpu.r[4] + win_wy(w) };
      Box dst = { src.x0 + dx, src.y0 + dy, src.x1 + dx, src.y1 + dy };
      wlog("Wimp_BlockCopy &%X %d,%d,%d,%d by %d,%d", cpu.r[0], src.x0, src.y0, src.x1, src.y1, dx, dy);
      if (!w->open) return 0;
      Box vis = win_visible(w);
      Box s = box_and(src, vis), d = box_and(dst, vis);
      Box sp[4], dp[4]; int ns = visible_pieces(i, &s, 1, sp, 4), nd = visible_pieces(i, &d, 1, dp, 4);
      Box moved = box_and((Box){ s.x0 + dx, s.y0 + dy, s.x1 + dx, s.y1 + dy }, d);
      if (!box_empty(&s) && ns == 1 && nd == 1 && !memcmp(&sp[0], &s, sizeof s) && !memcmp(&dp[0], &d, sizeof d) && !box_empty(&moved)) {
        ensure_screen();
        if (be->fetch) be->fetch(i);
        draw_copy((Box){ moved.x0 - dx, moved.y0 - dy, moved.x1 - dx, moved.y1 - dy }, dx, dy);
        if (be->present) be->present(i, &moved);
        Box rest[4]; int nr = box_minus(d, moved, rest);
        for (int j = 0; j < nr; j++) wimp_invalidate(i, rest[j]);
        /* What was waiting to be redrawn in the source moves with it. */
        int n0 = w->ninval;
        for (int j = 0; j < n0; j++) { Box x = box_and(w->inval[j], s); if (!box_empty(&x)) wimp_invalidate(i, (Box){ x.x0 + dx, x.y0 + dy, x.x1 + dx, x.y1 + dy }); }
      } else wimp_invalidate(i, d);
      return 0;
    }
    case 44: {                                                    /* SlotSize */
      wlog("Wimp_SlotSize current %d next %d", (int32_t)cpu.r[0], (int32_t)cpu.r[1]);
      if ((int32_t)cpu.r[0] >= 0) set_app_end(APP_BASE + cpu.r[0]);
      cpu.r[0] = app_end - APP_BASE; cpu.r[1] = 640 * 1024; cpu.r[2] = 16u << 20;
      return 0;
    }
    case 45: {
      wlog("Wimp_ReadPixTrans");
      /* A sprite by name in area 1 is the Wimp's: the pool, then the ROM's. */
      if ((cpu.r[0] & 0x300) != 0x100 || cpu.r[1] != 1) return wimp_read_pix_trans();
      ensure_pool();
      cpu.r[1] = pool; err_t e = wimp_read_pix_trans();
      if (e && rompool) { cpu.r[1] = rompool; e = wimp_read_pix_trans(); }
      cpu.r[1] = 1;
      return e;
    }
    case 46: wlog("Wimp_ClaimFreeMemory (refused)"); cpu.r[1] = 0; cpu.r[2] = 0; return 0;
    case 47: wlog("Wimp_CommandWindow %d", (int32_t)cpu.r[0]); return 0;
    case 48: {
      wlog("Wimp_TextColour %u", cpu.r[0]);
      uint32_t r[16]; memcpy(r, cpu.r, sizeof r);
      cpu.r[0] = wimp_palette[r[0] & 15]; cpu.r[3] = (r[0] & 128) ? 0x80 : 0; cpu.r[4] = 0;
      err_t e = swi_call(0x40761);                                /* ColourTrans_SetTextColour */
      memcpy(cpu.r, r, sizeof r);
      return e;
    }
    case 49: {                                                    /* TransferBlock: R0 from task, R1 buffer, R2 to task, R3 buffer, R4 length */
      uint32_t from = cpu.r[0], src = cpu.r[1], to = cpu.r[2], dst = cpu.r[3], len = cpu.r[4];
      wlog("Wimp_TransferBlock &%X &%X -> &%X &%X, %u bytes", from, src, to, dst, len);
      if (from != task_handle) return mkerr(0x288, "Wimp_TransferBlock: only from this task's memory");
      if (len > 16u << 20) return mkerr(0x288, "Wimp_TransferBlock: too long");
      uint8_t *data = malloc(len ? len : 1);
      if (!mem_read(data, src, len)) { free(data); return mkerr(0x288, "Wimp_TransferBlock: bad address"); }
      err_t e = 0;
      if (to == task_handle) mem_write(dst, data, len);
      else if (to == WIMP_BACKEND_TASK && be->transfer) { if (be->transfer(dst, data, len)) e = mkerr(0x288, "Wimp_TransferBlock: refused"); }
      else if (tasks_transfer(to, dst, data, len)) e = mkerr(0x288, "Wimp_TransferBlock: no such task");
      free(data);
      return e;
    }
    case 50: {                                                    /* ReadSysInfo */
      uint32_t r = cpu.r[0];
      switch (r) {
        /* (Tasks are active, and the desktop is the state, in a task, and in a program the desktop started that is not
         * one yet: the SharedCLibrary then grows a C program's slot by Wimp_SlotSize as it needs, as an editor's
         * configuration program, started in a slot of 256K from its !Run, expects.) */
        case 0: cpu.r[0] = wimp_inited || in_desktop ? 1 : 0; break;
        case 1: cpu.r[0] = 28; break;
        case 2: cpu.r[0] = 0; break;
        case 3: cpu.r[0] = wimp_inited || in_desktop ? 1 : 0; break;
        case 5: cpu.r[0] = wimp_inited ? task_handle : 0; cpu.r[1] = WIMP_VERSION; break;
        case 6: cpu.r[0] = 0; break;
        case 7: cpu.r[0] = WIMP_VERSION; break;
        /* The desktop font: the system font (0), or with Configure's Homerton.Medium its handle (no WIMPSymbol font). */
        case 8: cpu.r[0] = desktop_outline ? desktop_font_handle() : 0; cpu.r[1] = 0; break;
        case 9: cpu.r[0] = 0; cpu.r[1] = 0; break;                /* no tool sprites */
        case 16: cpu.r[0] = 0; break;
        default: cpu.r[0] = 0; break;
      }
      wlog("Wimp_ReadSysInfo %u -> %u", r, cpu.r[0]);
      return 0;
    }
    case 51: {                                                    /* SetFontColours */
      wlog("Wimp_SetFontColours %u on %u", cpu.r[2], cpu.r[1]);
      uint32_t r[16]; memcpy(r, cpu.r, sizeof r);
      cpu.r[0] = 0; cpu.r[1] = wimp_palette[r[1] & 15]; cpu.r[2] = wimp_palette[r[2] & 15]; cpu.r[3] = 14;
      err_t e = swi_call(0x4074F);                                /* ColourTrans_SetFontColours */
      memcpy(cpu.r, r, sizeof r);
      return e;
    }
    case 52: wlog("Wimp_GetMenuState"); mem_wr32(cpu.r[1], 0xFFFFFFFFu); return 0;
    case 53: {                                                    /* RegisterFilter */
      uint32_t type = cpu.r[0] & 7;
      wlog("Wimp_RegisterFilter type %u code &%X r12 &%X", type, cpu.r[1], cpu.r[2]);
      for (int f = 0; f < nfilters[type]; f++) if (filters[type][f].r12 == cpu.r[2]) { filters[type][f] = filters[type][--nfilters[type]]; break; }
      if (cpu.r[1] && nfilters[type] < 8) { filters[type][nfilters[type]].code = cpu.r[1]; filters[type][nfilters[type]].r12 = cpu.r[2]; nfilters[type]++; }
      return 0;
    }
    case 54: case 55: {                                           /* AddMessages, RemoveMessages */
      char ml[256] = ""; int o = 0;
      for (uint32_t a = cpu.r[0]; a; a += 4) {
        uint32_t m = mem_rd32(a); if (!m) break;
        o += snprintf(ml + o, sizeof ml - (size_t)o, " &%X", m);
        if (k == 54 && nmsgs < 64) msgs[nmsgs++] = m;
        if (k == 55) for (int j = 0; j < nmsgs; j++) if (msgs[j] == m) msgs[j] = msgs[--nmsgs];
      }
      wlog("Wimp_%s%s", nm, ml);
      return 0;
    }
    case 57: {                                                    /* TextOp */
      uint32_t r = cpu.r[0] & 0xFF;
      if (r == 1) {                                               /* the width of a string in the desktop font */
        char t[256]; mem_str(t, sizeof t, cpu.r[1], 0); int l = (int)strlen(t);
        if ((int32_t)cpu.r[2] > 0 && l > (int)cpu.r[2]) l = (int)cpu.r[2];
        cpu.r[0] = (uint32_t)text_width(t, l);
        wlog("Wimp_TextOp 1 \"%s\" -> %u", t, cpu.r[0]);
        return 0;
      }
      if (r == 2) {                                               /* paint: the system font at R4, R5 (the baseline) */
        char t[256]; mem_str(t, sizeof t, cpu.r[1], 0);
        wlog("Wimp_TextOp 2 \"%s\" at %d,%d", t, (int32_t)cpu.r[4], (int32_t)cpu.r[5]);
        /* In the colour TextOp 0 set; into a sprite, when output is switched to one (a task drawing its icon so). */
        int l = (int)strlen(t), right = (cpu.r[0] & 0x40000000u) != 0;
        if ((int32_t)cpu.r[2] > 0 && l > (int)cpu.r[2]) l = (int)cpu.r[2];
        int32_t x = (int32_t)cpu.r[4] - (right ? text_width(t, l) : 0);   /* (bit 30: R4 the right end) */
        if (!tgt.is_screen) { draw_text_sprite(x, (int32_t)cpu.r[5] - 8, t, l, textop_fg); return 0; }
        int32_t g0, g1, g2, g3; vdu_gwindow(&g0, &g1, &g2, &g3);
        ensure_screen();
        clip = (Box){ g0 << cur_mode.xeig, g1 << cur_mode.yeig, (g2 + 1) << cur_mode.xeig, (g3 + 1) << cur_mode.yeig };
        /* (In the desktop font its baseline at R5, as RISC OS's: the system font's cell from 8 below it.) */
        if (wimp_font()) draw_text_font(x, (int32_t)cpu.r[5] - 8, t, l, textop_fg, textop_bg);
        else draw_text(x, (int32_t)cpu.r[5] - 8, t, l, textop_fg);
        return 0;
      }
      if (r == 0) {                                               /* the colours: R1 the text's, R2 the background's (&BBGGRR00) */
        textop_fg = cpu.r[1] == 0xFFFFFFFFu ? 0 : cpu.r[1] & 0xFFFFFF00u;
        textop_bg = cpu.r[2] == 0xFFFFFFFFu ? 0xFFFFFF00u : cpu.r[2] & 0xFFFFFF00u;
      }
      wlog("Wimp_TextOp %u &%X &%X", r, cpu.r[1], cpu.r[2]);
      return 0;
    }
    case 59: {                                                    /* Extend */
      if (cpu.r[0] == 11) { extend_furniture(cpu.r[1]); return 0; }
      wlog("Wimp_Extend r0=&%X r1=&%X r2=&%X r3=&%X (not answered)", cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3]);
      return 0;
    }
    case 60: {                                                    /* ResizeIcon */
      /* The icon's bounding box made R2 to R5, nothing redrawn: the program forces the redraw it wants. */
      uint32_t h = cpu.r[0], ic = cpu.r[1];
      wlog("Wimp_ResizeIcon &%X %d to %d,%d,%d,%d", h, (int32_t)ic, cpu.r[2], cpu.r[3], cpu.r[4], cpu.r[5]);
      uint8_t *x = 0;
      if ((int32_t)h == -1 || (int32_t)h == -2) {
        int slot = tasks_slot() == 0xF ? (int)ic : (int)ic - tasks_slot() * MAXBAR;
        if (slot >= 0 && slot < nbaricons && rdw(baricons[slot], 0) != 0x7FFFFFFF) x = baricons[slot] + 4;
        if (!x) return mkerr(0x288, "Illegal icon handle");
        for (int r = 0; r < 4; r++) wrw(x, 4 * r, cpu.r[2 + r]);
        if (be->iconbar) be->iconbar(slot, 1);
        return 0;
      }
      int i = wimp_by_handle(h); if (i < 0) return bad_window(h);
      if (ic >= (uint32_t)wins[i].nicons) return mkerr(0x288, "Illegal icon handle");
      x = wins[i].icons[ic];
      for (int r = 0; r < 4; r++) wrw(x, 4 * r, cpu.r[2 + r]);
      return 0;
    }
    case 61: return autoscroll_swi();
    default:
      wlog("Wimp_%s r0=&%X r1=&%X r2=&%X r3=&%X (not answered)", nm, cpu.r[0], cpu.r[1], cpu.r[2], cpu.r[3]);
      return 0;
  }
}

/* The Hourglass's SWIs: the pointer shows that the task is busy (the back end's busy pointer), On and Start nesting. */
err_t swi_hourglass(uint32_t n) {
  static int depth;
  switch (n & 63) {
    case 0: case 3: if (!depth++ && be->busy) be->busy(1); break;          /* On, Start */
    case 1: if (depth > 0 && !--depth && be->busy) be->busy(0); break;     /* Off */
    case 2: if (depth && be->busy) be->busy(0); depth = 0; break;          /* Smash */
    default: break;                                                        /* Percentage, LEDs, Colours */
  }
  return 0;
}

/* TaskManager's SWIs (the TaskManager itself is OSSys's Tasks): the tasks the channel knows. A task is not among them
   to itself until it has polled once: RISC OS's TaskManager hears of a new task by the message its start broadcasts,
   which it reads only when the new task gives way, and programs count on that (WinEd looks for another WinEd so, just
   after its Wimp_Initialise, and would otherwise find itself). */
err_t swi_taskmanager(uint32_t n) {
  wimp_setup();
  switch (n & 63) {
    case 0: {                                                     /* TaskNameFromHandle */
      uint32_t hs[64]; char nm[64][32]; int c = tasks_list(hs, nm, 64);
      cpu.r[0] = whole_task(cpu.r[0]);
      for (int i = 0; i < c; i++) if (hs[i] == cpu.r[0]) { uint32_t a = KBUF_BASE + 0x5300; mem_write(a, nm[i], (uint32_t)strlen(nm[i]) + 1); cpu.r[0] = a; return 0; }
      return mkerr(0x288, "Task not known");
    }
    case 1: {                                                     /* EnumerateTasks: R0 the index, R1 the buffer, R2 its size */
      uint32_t hs[64]; char nm[64][32]; int c = tasks_list(hs, nm, 64);
      if (!polled_since_start) for (int k = 0; k < c; k++) if (hs[k] == task_handle) { memmove(hs + k, hs + k + 1, (size_t)(c - k - 1) * sizeof *hs); memmove(nm[k], nm[k + 1], (size_t)(c - k - 1) * sizeof nm[0]); c--; break; }
      int i = (int)cpu.r[0]; uint32_t b = cpu.r[1], left = cpu.r[2];
      for (; i < c && left >= 16; i++, b += 16, left -= 16) {
        uint32_t a = KBUF_BASE + 0x5400 + 32u * (uint32_t)(i & 31);
        mem_write(a, nm[i], (uint32_t)strlen(nm[i]) + 1);
        mem_wr32(b, hs[i]); mem_wr32(b + 4, a); mem_wr32(b + 8, 640 * 1024); mem_wr32(b + 12, 0);
      }
      cpu.r[0] = i < c ? (uint32_t)i : 0xFFFFFFFFu; cpu.r[1] = b; cpu.r[2] = left;
      return 0;
    }
    case 2: wimp_message(17, 8, 0, 0, 0); return 0;               /* Shutdown: Message_PreQuit to us */
    case 3: { char s[256]; int started; mem_str(s, sizeof s, cpu.r[0], 0); cpu.r[0] = tasks_start(s, &started); shared_sync(1); return 0; }
    default: return mkerr(0x1E6, "TaskManager SWI &%X not known", n);
  }
}
