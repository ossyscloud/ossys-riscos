/* The back end onto OSSys's own windows: each RISC OS window an OSSys canvas window with
 * OSSys's furniture in the current theme, its contents a pixel surface the size of the visible area; the task's menus
 * as OSSys menus, its icon-bar icons on OSSys's icon bar, its errors in OSSys's boxes, the hourglass as the busy
 * pointer, and drags out of a window as the desktop's drags.
 *
 * Drawing. The screen is the desktop's size (two OS units a pixel), and a window is drawn into the framebuffer at its
 * place on it, as everywhere in the personality (wimp.h); each window keeps its own picture, copied in before it is
 * drawn (fetch) and out after (present), and handed to its surface at Wimp_Poll (flush). A window is where OSSys shows
 * it: the RISC OS screen's top left is the top left of the room windows have.
 *
 * OSSys moves first and tells afterwards: a move or a resize by the user is taken at once (wimp_reopen) and the task
 * hears an Open_Window_Request; what it opens the window as, if different, is put back on the desktop (set-position,
 * set-size, set-scroll). A window with scroll bars has a work area on the desktop the size of its extent (set-extent on
 * a surface, desktop 0.28.0): the desktop draws the bars and scrolls with them and the wheel. A scroll is only asked
 * of the task, as RISC OS's Wimp asks (Scroll_Request or Open_Window_Request, scroll_asked): when the task opens the
 * window so, the Wimp copies what stays and asks for the new strips (scroll_by in wimp.c); the bars are put back where
 * the task left the window if it did not.
 *
 * The kinds of window: one with neither a title bar nor scroll bars (a pane, Draw's tools) is a popup placed where the
 * task puts it; any other has the furniture its flags give it, no more (a pane with a scroll bar and no title bar, as
 * Paint's brush sizes, has no title bar); a dialogue box opened as a menu is a transient window of the one the menu was
 * for; a window without scroll bars or a size icon is fixed in size. Every one asks before it closes, so that the task
 * decides (Close_Window_Request).
 *
 * Menus. The tree is walked and shown as one OSSys menu: ticks, greyed entries, separators, writable entries as fields
 * and submenus that are menus. An entry that warns (or leads to a dialogue box) acts when chosen and sends
 * Message_MenuWarning, its dialogue box or submenu opening where the menu was (an interim form). Ctrl
 * held keeps the menu up, and the task hears adjust.
 *
 * Drags. Wimp_DragBox of a fixed or user box bounded by more than the window (a save box's icon) is a drag out of the
 * canvas (start-drag): let go on a directory viewer, the task's DataSave is answered with the path there (DataSaveAck,
 * then its DataLoad with DataLoadAck); on another program's window, by RAM transfer into a pipe that program reads
 * where both take part (desktop 0.30.0), else with a file in /tmp that program is offered when the save
 * box closes; on one of its own windows, as a drag within the task. Anything else is a drag inside: it ends,
 * as User_Drag_Box, where the button is let go. A file dragged in from the Filer comes as Message_DataLoad.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "wimp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef __wasm__
#include <ossys.h>
#include <ossys/abi.h>
#include <ossys/surface.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

#define FOREIGN 0x7FF00001u               /* a window no RISC OS task has (a viewer, another program's) */
#define FOREIGN_TASK 0x7F010001u          /* and its task, as the sender of our answers */

typedef struct {
  ossys_handle h; uint32_t id;
  int32_t surf; int sw, sh;               /* the surface, pixels */
  uint32_t *px;                           /* its picture */
  int dx0, dy0, dx1, dy1;                 /* what is to be shown, pixels, inclusive; dx1 < 0 none */
  Box vis; int32_t sx, sy;                /* as the desktop has it */
  int32_t ew, eh;                         /* the work area told, pixels (0: none) */
  int popup, top;
  uint32_t pane;                          /* a pane: the OSSys window it is stacked with (0: none) */
  int above;                              /* the task's window just above it in its stack when last opened (-1: none) */
  uint32_t scrolled_at; int32_t told_x, told_y;   /* a scroll asked of the desktop: its own reports of older ones are stale */
  int scroll_asked;                       /* the user scrolled it and the task was asked: put back at Wimp_Poll if not opened so */
  int32_t moved_x[4], moved_y[4]; int nmoved;     /* places asked of the desktop, oldest first: its reports of them are echoes */
} OWin;

/* A place asked of the desktop for a window, noted so that its report of the move is not taken for the user's. */
static void asked_at(OWin *o, int32_t x, int32_t y) {
  if (o->nmoved == 4) { memmove(o->moved_x, o->moved_x + 1, 3 * sizeof *o->moved_x); memmove(o->moved_y, o->moved_y + 1, 3 * sizeof *o->moved_y); o->nmoved--; }
  o->moved_x[o->nmoved] = x; o->moved_y[o->nmoved++] = y;
}

/* Whether a move the desktop reports is the echo of one asked of it: that place and any asked before it are then done
   with. (A task that opens a window at two places in turn would otherwise have each echo sent back to it as the user's
   move, and the window go to and fro.) */
static int echo_of_asked(OWin *o, int32_t x, int32_t y) {
  for (int k = 0; k < o->nmoved; k++) {
    if (o->moved_x[k] != x || o->moved_y[k] != y) continue;
    memmove(o->moved_x, o->moved_x + k + 1, (size_t)(o->nmoved - k - 1) * sizeof *o->moved_x);
    memmove(o->moved_y, o->moved_y + k + 1, (size_t)(o->nmoved - k - 1) * sizeof *o->moved_y);
    o->nmoved -= k + 1;
    return 1;
  }
  return 0;
}
static OWin ow[MAXWIN];
static int fb_owner = -1;                 /* whose picture the framebuffer holds */
static ossys_handle desk;
static int roomw = 1024, roomh = 768;
static int started;

/* The pointer, as the last event put it; and what was pressed where. */
static struct { int32_t x, y; int buttons, win, bar; uint32_t mods; int32_t rx, ry; } ptr = { 0, 0, 0, -1, -1, 0, 0, 0 };
static int held;                          /* the buttons down on the desktop, as its last pointer event said: ptr.buttons is
                                             what Wimp_GetPointerInfo reports, which a menu choice or an icon-bar click sets
                                             for the task's next look, so presses and releases are found from this */
static int press_win = -1; static int32_t menu_x = 200, menu_y = 600;
static struct { int on, win; Box box; uint32_t window; int32_t x, y, icon; uint32_t at; int held; } after;   /* where a drag out ended */

static BeEvent out[64]; static int nout;
/* (A move after a move still waiting replaces it: a task following a stroke between polls takes input often, and only
   where the pointer is now matters to what a move does.) */
static void emit(const BeEvent *e) {
  if (e->kind == BE_MOVE && nout && out[nout - 1].kind == BE_MOVE && out[nout - 1].win == e->win) { out[nout - 1] = *e; return; }
  if (nout < 64) out[nout++] = *e;
}

/* RISC OS's alphabet (Latin-1) to OSSys's text (UTF-8), in place in a buffer of `size`; and back. */
static void to_utf8(char *s, int size) {
  char t[512]; int o = 0;
  for (const unsigned char *p = (const unsigned char *)s; *p && o < (int)sizeof t - 3; p++) {
    if (*p < 0x80) t[o++] = (char)*p;
    else if (*p >= 0xA0) { t[o++] = (char)(0xC0 | (*p >> 6)); t[o++] = (char)(0x80 | (*p & 0x3F)); }
    else t[o++] = '?';
  }
  t[o] = 0;
  snprintf(s, (size_t)size, "%s", t);
}
static void to_latin1(const char *in, char *out, int size) {
  int o = 0;
  for (const unsigned char *p = (const unsigned char *)in; *p && o < size - 1;) {
    unsigned c = *p++;
    if (c >= 0xC0 && c < 0xE0 && (*p & 0xC0) == 0x80) c = ((c & 0x1F) << 6) | (*p++ & 0x3F);
    else if (c >= 0x80) { while ((*p & 0xC0) == 0x80) p++; c = '?'; }
    out[o++] = (char)(c < 256 ? c : '?');
  }
  out[o] = 0;
}

static int win_of_id(uint32_t id) { if (!id) return -1; for (int i = 0; i < nwins; i++) if (ow[i].h && ow[i].id == id) return i; return -1; }

/* ------------------------------------------------------------------------------------------------ pictures */

static int H(void) { return cur_mode.yres; }
static int W(void) { return cur_mode.xres; }
static void origin(int i, int *x, int *y) { Box v = win_visible(&wins[i]); *x = v.x0 >> 1; *y = H() - 1 - ((v.y1 - 1) >> 1); }

static void damage(OWin *o, int x0, int y0, int x1, int y1) {
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= o->sw) x1 = o->sw - 1;
  if (y1 >= o->sh) y1 = o->sh - 1;
  if (x0 > x1 || y0 > y1) return;
  if (o->dx1 < 0) { o->dx0 = x0; o->dy0 = y0; o->dx1 = x1; o->dy1 = y1; return; }
  if (x0 < o->dx0) o->dx0 = x0;
  if (y0 < o->dy0) o->dy0 = y0;
  if (x1 > o->dx1) o->dx1 = x1;
  if (y1 > o->dy1) o->dy1 = y1;
}

static void be_fetch(int i) {
  if (fb_owner == i || !ow[i].px || !screen_on) return;
  OWin *o = &ow[i]; int ox, oy; origin(i, &ox, &oy);
  uint32_t *fb = (uint32_t *)(void *)mem_ptr(SCREEN_BASE);
  for (int y = 0; y < o->sh; y++) {
    int fy = oy + y; if (fy < 0 || fy >= H()) continue;
    int x0 = ox < 0 ? -ox : 0, x1 = ox + o->sw > W() ? W() - ox : o->sw;
    if (x0 < x1) memcpy(fb + (size_t)fy * (size_t)W() + ox + x0, o->px + (size_t)y * (size_t)o->sw + x0, (size_t)(x1 - x0) * 4);
  }
  fb_owner = i;
}

static void be_present(int i, const Box *b) {
  if (fb_owner != i || !ow[i].px) return;
  OWin *o = &ow[i]; int ox, oy; origin(i, &ox, &oy);
  int x0 = (b->x0 >> 1) - ox, x1 = ((b->x1 - 1) >> 1) - ox, y0 = H() - 1 - ((b->y1 - 1) >> 1) - oy, y1 = H() - 1 - (b->y0 >> 1) - oy;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= o->sw) x1 = o->sw - 1;
  if (y1 >= o->sh) y1 = o->sh - 1;
  if (ox + x0 < 0) x0 = -ox;
  if (ox + x1 >= W()) x1 = W() - 1 - ox;
  if (x0 > x1 || y0 > y1) return;
  uint32_t *fb = (uint32_t *)(void *)mem_ptr(SCREEN_BASE);
  for (int y = y0; y <= y1; y++) {
    int fy = oy + y; if (fy < 0 || fy >= H()) continue;
    const uint32_t *s = fb + (size_t)fy * (size_t)W() + ox;
    uint32_t *d = o->px + (size_t)y * (size_t)o->sw;
    for (int x = x0; x <= x1; x++) d[x] = s[x] | 0xFF000000u;
  }
  damage(o, x0, y0, x1, y1);
}

/* A drag the task started inside a window (Wimp_DragBox): on 1 inside, 2 out of the window (start-drag). Its box, when
 * the Wimp shows one (a fixed box, 5, or a rubber box, 6, and their user forms 8 and 9, drawn as the Wimp draws its
 * own), is laid over the window's picture when it is shown, never into it, so the task's redraws meanwhile are kept. */
static struct { int on, win; Box box, bounds; int32_t x0, y0; int type; Box shown; int drawn; } drag;
static uint32_t *comp; static size_t ncomp;

static int box_shows(int type) { return type == 5 || type == 6 || type == 8 || type == 9; }

/* Where the box is now: moved with the pointer (fixed), or its corner following it (rubber), kept within the bounds. */
static Box drag_now(void) {
  int32_t mx = ptr.x - drag.x0, my = ptr.y - drag.y0;
  Box b = drag.box, l = drag.bounds;
  if (drag.type == 6 || drag.type == 9) {
    b.x1 += mx; b.y1 += my;
    if (b.x1 < l.x0) b.x1 = l.x0;
    if (b.x1 > l.x1) b.x1 = l.x1;
    if (b.y1 < l.y0) b.y1 = l.y0;
    if (b.y1 > l.y1) b.y1 = l.y1;
    return b;
  }
  if (b.x0 + mx < l.x0) mx = l.x0 - b.x0;
  if (b.x1 + mx > l.x1) mx = l.x1 - b.x1;
  if (b.y0 + my < l.y0) my = l.y0 - b.y0;
  if (b.y1 + my > l.y1) my = l.y1 - b.y1;
  return (Box){ b.x0 + mx, b.y0 + my, b.x1 + mx, b.y1 + my };
}

/* A box in OS units on the screen as pixels of window i's surface, inclusive (corners in either order). */
static void box_px(int i, Box b, int *x0, int *y0, int *x1, int *y1) {
  Box v = win_visible(&wins[i]);
  int32_t lx = b.x0 < b.x1 ? b.x0 : b.x1, hx = b.x0 < b.x1 ? b.x1 : b.x0, ly = b.y0 < b.y1 ? b.y0 : b.y1, hy = b.y0 < b.y1 ? b.y1 : b.y0;
  *x0 = (lx - v.x0) >> 1; *x1 = (hx - 1 - v.x0) >> 1; *y0 = (v.y1 - hy) >> 1; *y1 = (v.y1 - 1 - ly) >> 1;
}

/* The box moved (or went): what it covered and what it covers now are to be shown again. */
static void drag_moved(int gone) {
  int i = drag.win;
  if (i < 0 || !ow[i].h || !box_shows(drag.type)) return;
  int x0, y0, x1, y1;
  if (drag.drawn) { box_px(i, drag.shown, &x0, &y0, &x1, &y1); damage(&ow[i], x0, y0, x1, y1); }
  drag.drawn = 0;
  if (gone) return;
  drag.shown = drag_now(); drag.drawn = 1;
  box_px(i, drag.shown, &x0, &y0, &x1, &y1); damage(&ow[i], x0, y0, x1, y1);
}

/* The window's picture with the drag box over it: a dotted line, the colours inverted, as RISC OS's Wimp draws it. */
static const uint32_t *with_box(int i) {
  OWin *o = &ow[i];
  size_t n = (size_t)o->sw * (size_t)o->sh;
  if (n > ncomp) { free(comp); comp = malloc(n * 4); ncomp = comp ? n : 0; }
  if (!comp) return o->px;
  memcpy(comp, o->px, n * 4);
  int x0, y0, x1, y1; box_px(i, drag.shown, &x0, &y0, &x1, &y1);
  int cx0 = x0 < 0 ? 0 : x0, cx1 = x1 >= o->sw ? o->sw - 1 : x1, cy0 = y0 < 0 ? 0 : y0, cy1 = y1 >= o->sh ? o->sh - 1 : y1;
  for (int x = cx0; x <= cx1; x++) for (int e = 0; e < 2; e++) {
    int y = e ? y1 : y0;
    if (x >= 0 && x < o->sw && y >= 0 && y < o->sh && !((x >> 2) & 1)) comp[(size_t)y * (size_t)o->sw + (size_t)x] ^= 0xFFFFFFu;
  }
  for (int y = cy0 > y0 ? cy0 : y0 + 1; y < y1 && y <= cy1; y++) for (int e = 0; e < 2; e++) {
    int x = e ? x1 : x0;
    if (x >= 0 && x < o->sw && y >= 0 && y < o->sh && !((y >> 2) & 1)) comp[(size_t)y * (size_t)o->sw + (size_t)x] ^= 0xFFFFFFu;
  }
  return comp;
}

static void geom(int i, Box v, int32_t sx, int32_t sy, int32_t g[7]);

/* The desktop's scroll bars put back where the Wimp has the window: a scroll the user made that the task did not take
 * (it opened the window elsewhere, or not at all, as an editor that scrolls its text itself keeps its window still). */
static void scroll_back(int i) {
  OWin *o = &ow[i]; Win *w = &wins[i];
  int32_t sx = rdw(w->def, 16), sy = rdw(w->def, 20);
  if (!o->h || !o->ew || (abs(sx - o->sx) <= 1 && abs(sy - o->sy) <= 1)) return;
  o->told_x = (sx - rdw(w->def, 40)) >> 1; o->told_y = (rdw(w->def, 52) - sy) >> 1; o->scrolled_at = monotonic_cs();
  ossys_desktop_window_set_scroll(o->h, o->told_x, o->told_y);
  o->sx = sx; o->sy = sy;
}

/* A scroll the step of an arrow (24 pixels) or a page (what is seen) one way: the Scroll_Request it is (1 or 2, signed);
 * 0 for none, 9 for some other amount (a drag of the slider, the wheel). */
static int scroll_step(int32_t d, int32_t page) {
  if (!d) return 0;
  int s = d < 0 ? -1 : 1; d = abs(d);
  return d == 48 ? s : abs(d - page) <= 2 ? 2 * s : 9;
}

/* The wheel's scroll as RISC OS 5's extended Scroll_Request: 4 a notch (the page's notch about 100 pixels), signed. */
static int wheel_ticks(int32_t d) {
  if (!d) return 0;
  int n = (abs(d) + 100) / 200; if (n < 1) n = 1;
  return (d < 0 ? -4 : 4) * n;
}

/* The user scrolled a window on the desktop: as on RISC OS, the Wimp moves nothing and asks the task. A window that
 * asks for Scroll_Request (flags bits 8 and 9) hears it for an arrow or a page, and for the wheel (the pointer is over
 * the window then, not over its scroll bars) as RISC OS 5's extended one; for the rest, Open_Window_Request with the
 * new scroll. What the task opens the window as is what the desktop then shows (scroll_back). */
static void scroll_asked(int i, int32_t sx, int32_t sy) {
  OWin *o = &ow[i]; Win *w = &wins[i];
  o->sx = sx; o->sy = sy; o->scroll_asked = 1;
  Box v = win_visible(w);
  BeEvent e; memset(&e, 0, sizeof e); e.win = i;
  int32_t g[7]; geom(i, v, rdw(w->def, 16), rdw(w->def, 20), g);
  if (win_flags(w) & 0x300) {
    int ux = scroll_step(sx - g[4], v.x1 - v.x0), uy = scroll_step(sy - g[5], v.y1 - v.y0);
    if (ptr.win == i) { ux = wheel_ticks(sx - g[4]); uy = wheel_ticks(sy - g[5]); }
    if (ux != 9 && uy != 9 && (ux || uy)) {
      e.kind = BE_SCROLL; memcpy(e.geom, g, sizeof g); e.x = ux; e.y = uy;
      wlog("  (the desktop scrolled &%X by %d,%d: Scroll_Request %d,%d)", w->handle, sx - g[4], sy - g[5], ux, uy);
      emit(&e);
      return;
    }
  }
  g[4] = sx; g[5] = sy;
  wlog("  (the desktop scrolled &%X to %d,%d: Open_Window_Request)", w->handle, sx, sy);
  e.kind = BE_OPEN; memcpy(e.geom, g, sizeof g);
  emit(&e);
}

static void be_flush(void) {
  for (int i = 0; i < nwins; i++) if (ow[i].scroll_asked) { ow[i].scroll_asked = 0; if (wins[i].used && wins[i].open) scroll_back(i); }
  for (int i = 0; i < nwins; i++) {
    OWin *o = &ow[i];
    if (!o->h || o->surf <= 0 || o->dx1 < 0) continue;
    ossys_rect_t r = { o->dx0, o->dy0, o->dx1 - o->dx0 + 1, o->dy1 - o->dy0 + 1 };
    ossys_surface_present(o->surf, drag.on == 1 && drag.drawn && drag.win == i ? with_box(i) : o->px, o->sw * 4, &r, 1);
    o->dx1 = -1;
  }
}

/* A new size: a new surface, what was shown kept at the top left (the work area's origin stays there). */
static void remake(int i, int sw, int sh) {
  OWin *o = &ow[i];
  if (sw < 1) sw = 1;
  if (sh < 1) sh = 1;
  if (o->px && sw == o->sw && sh == o->sh) return;
  uint32_t *px = calloc((size_t)sw * (size_t)sh, 4);
  if (!px) return;
  for (int y = 0; o->px && y < sh && y < o->sh; y++) memcpy(px + (size_t)y * (size_t)sw, o->px + (size_t)y * (size_t)o->sw, (size_t)(sw < o->sw ? sw : o->sw) * 4);
  free(o->px); o->px = px;
  int32_t old = o->surf;
  o->surf = ossys_surface_create(sw, sh, OSSYS_SURFACE_RGBX);
  if (o->surf > 0 && o->h) ossys_surface_attach(o->h, o->surf);
  if (old > 0) ossys_surface_free(old);
  o->sw = sw; o->sh = sh; o->dx1 = -1;
  damage(o, 0, 0, sw - 1, sh - 1);
  if (fb_owner == i) fb_owner = -1;
}

/* ------------------------------------------------------------------------------------------------ windows */

/* A window's furniture by its flags: in the new form (bit 31) each tool has its bit (24 back, 25 close, 26 title, 27
 * toggle size, 28 vertical scroll bar, 29 adjust size, 30 horizontal scroll bar); in the old form back and close go with
 * the title bar unless bit 7 leaves them out, toggle size with the title bar, and adjust size with either scroll bar. */
typedef struct { int title, back, close, toggle, vs, hs, resize; } Furn;
static Furn furniture(int i) {
  uint32_t f = win_flags(&wins[i]); Furn r;
  if (f & 0x80000000u) {
    r.back = (f >> 24) & 1; r.close = (f >> 25) & 1; r.title = (f >> 26) & 1; r.toggle = (f >> 27) & 1;
    r.vs = (f >> 28) & 1; r.resize = (f >> 29) & 1; r.hs = (f >> 30) & 1;
  } else {
    r.title = f & 1; r.back = r.close = r.title && !(f & 0x80); r.toggle = r.title;
    r.vs = (f >> 2) & 1; r.hs = (f >> 3) & 1; r.resize = r.vs || r.hs;
  }
  return r;
}

static void title_of(int i, char *t, int size) {
  uint8_t ic[32]; memset(ic, 0, sizeof ic);
  wrw(ic, 16, (uint32_t)rdw(wins[i].def, 56)); memcpy(ic + 20, wins[i].def + 72, 12);
  t[0] = 0;
  if ((uint32_t)rdw(ic, 16) & 1) icon_text_of(ic, t, size);
  to_utf8(t, size);
}

static int desk_x(Box v) { return v.x0 >> 1; }
static int desk_y(Box v) { return roomh - (v.y1 >> 1); }

/* A geometry block for the task: the visible area, the scroll offsets, and the window above it in the stack. */
static void geom(int i, Box v, int32_t sx, int32_t sy, int32_t g[7]) {
  g[0] = v.x0; g[1] = v.y0; g[2] = v.x1; g[3] = v.y1; g[4] = sx; g[5] = sy;
  int a = wimp_above(i); g[6] = a >= 0 ? (int32_t)wins[a].handle : -1;
}

static void tops(void) { int t = wimp_top(); for (int j = 0; j < nwins; j++) ow[j].top = t == j; }

/* A pane (a popup with RISC OS's pane flag, bit 5, as Draw's tools, or a nested window, as Paint's colour panel) is stacked on the desktop with the
 * window below it in the task's stack, directly above it, going up and down with it (set-pane-of, desktop 0.29.0),
 * as RISC OS keeps a pane just in front of its window. Worked out again after each open, since
 * a task opens a pane before its window. */
static void panes(void) {
  for (int k = 0; k < nstack; k++) {
    int p = stack[k]; OWin *o = &ow[p];
    if (!o->h || !o->popup || wins[p].as_menu) continue;
    uint32_t parent = 0;
    /* A nested window goes with its parent (the nearest of its ancestors with furniture), wherever that goes. */
    for (int q = wins[p].nest_in - 1, d = 0; q >= 0 && d < 16 && !parent; q = wins[q].nest_in - 1, d++)
      if (wins[q].used && wins[q].open && ow[q].h && !ow[q].popup) parent = ow[q].id;
    /* A pane by its flag goes with the first ordinary window below it; another window without furniture that lies in
     * the outline of an ordinary window below it goes with that one: as its task keeps them on RISC OS. */
    int pane = (win_flags(&wins[p]) & 0x20) != 0;
    Box v = win_visible(&wins[p]);
    for (int j = k + 1; j < nstack && !parent && !wins[p].nest_in; j++) {
      int q = stack[j];
      if (!ow[q].h || ow[q].popup || wins[q].as_menu) continue;
      Box out = wimp_outline(q);
      if (pane || (v.x0 >= out.x0 && v.y0 >= out.y0 && v.x1 <= out.x1 && v.y1 <= out.y1)) parent = ow[q].id;
    }
    if (parent == o->pane) continue;
    bool done = false;
    ossys_desktop_window_set_pane_of(o->h, parent, &done);
    o->pane = done ? parent : 0;
    wlog("  (the pane &%X stacked with OSSys window %u%s)", wins[p].handle, parent, done ? "" : ": refused");
  }
}

static void pointer_of(int i);
static int busy_on; static uint8_t *shape_rgba;
static void be_opened(int i, int first) {
  (void)first;
  Win *w = &wins[i]; OWin *o = &ow[i];
  Box v = win_visible(w);
  if (w->as_menu) {
    /* A dialogue box opened from a menu is kept on the screen with its title bar, as the Wimp keeps menus: one from
     * the icon bar's menu is placed by the task from a pointer the bar's click did not give. (Each time it is opened:
     * a task that opens it again where it first asked would otherwise move it to and fro with the desktop.) */
    int32_t dx = 0, dy = 0, rw = 2 * roomw, rh = 2 * roomh;
    if (v.x1 + 2 > rw) dx = rw - 2 - v.x1;
    if (v.x0 + dx < 2) dx = 2 - v.x0;
    if (v.y1 + 44 > rh) dy = rh - 44 - v.y1;
    if (v.y0 + dy < 2) dy = 2 - v.y0;
    if (dx || dy) {
      for (int k = 0; k < 4; k++) wrw(w->def, 4 * k, (uint32_t)(rdw(w->def, 4 * k) + (k & 1 ? dy : dx)));
      v = win_visible(w);
      w->ninval = 0; wimp_invalidate(i, (Box){ -0x7FFFFFF, -0x7FFFFFF, 0x7FFFFFF, 0x7FFFFFF });   /* (redrawn where it now is) */
    }
  }
  int sw = (v.x1 - v.x0) >> 1, sh = (v.y1 - v.y0) >> 1;
  if (sw > W()) sw = W();
  if (sh > H()) sh = H();
  Furn f = furniture(i);
  int32_t ex0 = rdw(w->def, 40), ey1 = rdw(w->def, 52);
  int32_t ew = (f.vs || f.hs) ? (rdw(w->def, 48) - ex0) >> 1 : 0, eh = (f.vs || f.hs) ? (ey1 - rdw(w->def, 44)) >> 1 : 0;
  int32_t sx = rdw(w->def, 16), sy = rdw(w->def, 20);
  int created = !o->h;
  if (!o->h) {
    char t[128]; title_of(i, t, sizeof t);
    if (!t[0]) snprintf(t, sizeof t, "%s", task_name);
    o->popup = !f.title && !f.vs && !f.hs;
    int parent = w->as_menu ? (press_win >= 0 && press_win != i && ow[press_win].h ? press_win : caret_win) : -1;
    ossys_desktop_canvas_options_t opt = { true, desk_x(v), desk_y(v), o->popup != 0, parent >= 0 && parent != i && ow[parent].h ? ow[parent].id : 0 };
    ossys_desktop_error_t err;
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    if (ossys_desktop_wimp_create_canvas_with(desk, t, (uint32_t)sw, (uint32_t)sh, opt, &o->h, &err) != 0) { o->h = 0; wlog("  (no window for &%X)", w->handle); return; }
    ossys_desktop_window_id(o->h, &o->id);
    ossys_desktop_window_set_input(o->h, true, true);
    if (busy_on || shape_rgba) pointer_of(i);
    /* A click in a RISC OS window raises nothing: the task opens it on top when it wants. */
    if (!o->popup) ossys_desktop_window_set_click_raise(o->h, false);
    o->sw = o->sh = 0; o->surf = 0; o->ew = o->eh = 0;
    remake(i, sw, sh);
    if (!o->popup) ossys_desktop_window_set_ask_close(o->h, true);
    if (!f.vs && !f.hs && !f.resize && !o->popup) ossys_desktop_window_set_fixed(o->h, true);
    /* Only the furniture the window's flags give it, as RISC OS draws it: a pane with a scroll bar and no title bar has
       none. (A popup has none at all.) */
    if (!o->popup) {
      ossys_desktop_furniture_t fu = { f.title != 0, f.title && f.back, f.title && f.close, f.title && f.toggle, f.vs != 0, f.hs != 0, f.resize != 0 };
      bool done = false;
      ossys_desktop_window_set_furniture(o->h, fu, &done);
    }
    o->vis = v; o->sx = sx; o->sy = sy;
    /* (The desktop reports where it made the window a frame later, and that may come after the task has moved it on, a
       menu's dialogue box to the menu's place: it is the echo of this place, not the user's move.) */
    asked_at(o, desk_x(v), desk_y(v));
    wlog("  (OSSys window %u for &%X: %dx%d at %d,%d%s%s)", o->id, w->handle, sw, sh, desk_x(v), desk_y(v), o->popup ? ", a popup" : "", w->as_menu ? ", a dialogue box" : "");
    if (w->as_menu) ossys_desktop_window_focus(o->h);
  } else {
    if (sw != o->sw || sh != o->sh) { remake(i, sw, sh); ossys_desktop_window_set_size(o->h, (uint32_t)sw, (uint32_t)sh); }
    if (abs(v.x0 - o->vis.x0) > 1 || abs(v.y1 - o->vis.y1) > 1) { ossys_desktop_window_set_position(o->h, desk_x(v), desk_y(v)); asked_at(o, desk_x(v), desk_y(v)); if (fb_owner == i) fb_owner = -1; }
    /* (A pane raised raises the window the desktop stacks it with: that window is worked out again first, since the
       task's stack has changed since. A tool bar opened on top just after its window was opened above it would
       otherwise raise the window it was last stacked with, another document.) */
    if (wimp_top() == i && !o->top) { if (o->popup) panes(); ossys_desktop_window_raise(o->h); }
  }
  if (ew != o->ew || eh != o->eh) {
    bool done = false;
    ossys_desktop_window_set_extent(o->h, (uint32_t)(ew > 0 ? ew : 0), (uint32_t)(eh > 0 ? eh : 0), &done);
    o->ew = ew; o->eh = eh; o->sx = sx + 2; /* (told again below) */
  }
  if (o->ew && (abs(sx - o->sx) > 1 || abs(sy - o->sy) > 1)) {
    o->told_x = (sx - ex0) >> 1; o->told_y = (ey1 - sy) >> 1; o->scrolled_at = monotonic_cs();
    ossys_desktop_window_set_scroll(o->h, o->told_x, o->told_y);
  }
  o->vis = v; o->sx = sx; o->sy = sy;
  /* The desktop follows the task's stack: a window opened behind others of the task's (a main window opened after the
     tool bars it keeps in front of it, as RISC OS tasks open their panes) comes under them, those above it raised again,
     nearest first. (A new window comes to the front of the desktop, and one moved down the stack stays where it was.) */
  int p = -1; for (int k = 0; k < nstack; k++) if (stack[k] == i) { p = k; break; }
  int above = wimp_above(i);
  if (p > 0 && (created || above != o->above))
    for (int k = p - 1; k >= 0; k--) { int q = stack[k]; if (ow[q].h && !ow[q].popup && !wins[q].as_menu) ossys_desktop_window_raise(ow[q].h); }
  o->above = above;
  tops();
  panes();
}

static void be_closed(int i) {
  OWin *o = &ow[i];
  if (o->h) { ossys_desktop_window_close(o->h); ossys_drop(o->h); }
  if (o->surf > 0) ossys_surface_free(o->surf);
  free(o->px);
  memset(o, 0, sizeof *o);
  if (fb_owner == i) fb_owner = -1;
  if (press_win == i) press_win = -1;
  if (ptr.win == i) ptr.win = -1;
  if (drag.win == i) { drag.on = 0; drag.drawn = 0; drag.win = -1; }
}

static void be_retitle(int i) {
  if (!ow[i].h) return;
  char t[128]; title_of(i, t, sizeof t);
  if (t[0]) ossys_desktop_window_set_title(ow[i].h, t);
}

static void be_focus(int i) { if (i >= 0 && ow[i].h && !ow[i].popup) ossys_desktop_window_focus(ow[i].h); }

/* The desktop moved, sized or scrolled a window: taken now, the task told. */
static void told(int i, Box v, int32_t sx, int32_t sy) {
  OWin *o = &ow[i];
  o->vis = v; o->sx = sx; o->sy = sy;
  if (fb_owner == i) fb_owner = -1;
  int32_t g[7]; geom(i, v, sx, sy, g);
  wimp_reopen(i, g);
}

/* ------------------------------------------------------------------------------------------------ menus */

#define MAXENT 256
static struct { int path[8], depth; uint32_t entry, sub; int warn, window; } ent[MAXENT];
static int nent, menu_prefix[16], nprefix;

static void entry_text(uint32_t e, char *t, int size) {
  uint32_t f = mem_rd32(e + 8);
  t[0] = 0;
  if (f & 0x100) mem_str(t, size, mem_rd32(e + 12), 0);
  else { int i = 0; for (; i < 12 && i < size - 1 && mem_rd8(e + 12 + (uint32_t)i) >= 32; i++) t[i] = (char)mem_rd8(e + 12 + (uint32_t)i); t[i] = 0; }
}
static void menu_title(uint32_t m, char *t, int size) {
  if (mem_rd32(m + 28) & 0x100) mem_str(t, size, mem_rd32(m), 0);
  else { int i = 0; for (; i < 12 && i < size - 1 && mem_rd8(m + (uint32_t)i) >= 32; i++) t[i] = (char)mem_rd8(m + (uint32_t)i); t[i] = 0; }
}
static int is_menu(uint32_t m) { return m >= 0x8000 && !(m & 3) && mem_mapped(m, 52) && wimp_by_handle(m) < 0; }

static ossys_desktop_menu_entry_t items[MAXENT];
static char texts[MAXENT][96], fields[MAXENT][128], keys[MAXENT][24];

static void walk(uint32_t m, int parent, const int *path, int depth) {
  if (depth >= 8) return;
  for (uint32_t e = m + 28, k = 0; k < 64 && nent < MAXENT; e += 24, k++) {
    uint32_t f = mem_rd32(e), sub = mem_rd32(e + 4), iflags = mem_rd32(e + 8);
    int n = nent++;
    memcpy(ent[n].path, path, sizeof(int) * (size_t)depth); ent[n].path[depth] = (int)k; ent[n].depth = depth + 1;
    ent[n].entry = e; ent[n].sub = sub;
    /* A warning, or a dialogue box: acts when chosen (the interim). */
    ent[n].warn = sub != 0xFFFFFFFFu && ((f & 8) || !is_menu(sub));
    /* A window as the submenu, with no warning asked for: the Wimp opens it itself and the task hears nothing. */
    ent[n].window = sub != 0xFFFFFFFFu && !(f & 8) && wimp_by_handle(sub) >= 0;
    entry_text(e, texts[n], sizeof texts[n]); to_utf8(texts[n], sizeof texts[n]);
    /* "Save   F3": the keys written after a gap go where OSSys's menus show keys. */
    char *gap = strstr(texts[n], "  "); keys[n][0] = 0;
    if (gap) { char *k = gap; while (*k == ' ') k++; if (*k && !strstr(k, "  ")) { snprintf(keys[n], sizeof keys[n], "%s", k); *gap = 0; } }
    ossys_desktop_menu_entry_t *it = &items[n]; memset(it, 0, sizeof *it);
    it->text = texts[n]; it->parent = parent; it->disabled = (iflags & 0x400000) != 0; it->ticked = (f & 1) != 0;
    it->keys = keys[n]; it->separator = (f & 2) != 0;
    if ((f & 4) && (iflags & 0x100)) { snprintf(fields[n], sizeof fields[n], "%s", texts[n]); it->field.some = true; it->field.value = fields[n]; }
    if (sub != 0xFFFFFFFFu && !ent[n].warn && !(iflags & 0x400000)) walk(sub, n, ent[n].path, depth + 1);
    if (f & 0x80) break;
  }
}

/* The menu where the task puts it (Wimp_CreateMenu's x, y: its top left; show-menu-at, desktop
 * 0.29.0); from the icon bar, where the desktop puts an icon's menu (above the bar, at the icon), since the task works
 * its place out from a pointer the icon-bar click did not give. */
static int menu_from_bar;
static void show(uint32_t m) {
  nent = 0;
  int none[1] = { 0 };
  walk(m, -1, none, 0);
  char title[96]; menu_title(m, title, 64); to_utf8(title, sizeof title);
  ossys_desktop_menu_entry_list_t list = { items, (uint32_t)nent };
  ossys_desktop_error_t err;
  int r = menu_from_bar ? ossys_desktop_wimp_show_menu(desk, title, list, &err)
                        : ossys_desktop_wimp_show_menu_at(desk, menu_x >> 1, roomh - (menu_y >> 1), title, list, &err);
  wlog("  (shown as an OSSys menu of %d entries%s%s%s)", nent, menu_from_bar ? " at the icon bar" : " where asked", r ? ": " : "", r ? ossys_error() : "");
}

static int menu_closing;
static void be_menu(uint32_t tree, int32_t x, int32_t y) {
  if (!tree || menu_closing) return;                              /* (the desktop closes its menus itself) */
  nprefix = 0;
  menu_from_bar = ptr.bar >= 0;
  menu_x = x; menu_y = y;                                         /* (a warning's dialogue box opens where the menu is) */
  show(tree);
}

static void be_submenu(uint32_t sub, int32_t x, int32_t y) {
  (void)x; (void)y;
  if (!is_menu(sub)) return;                                      /* a dialogue box: opened as a window (wimp.c) */
  show(sub);                                                      /* the prefix is the warned entry's path; where the menu was */
}

static void menu_choice(int index, const char *text, int keep) {
  if (index < 0 || index >= nent) return;
  uint32_t e = ent[index].entry;
  if (text && items[index].field.some) {                         /* a writable entry: what was typed into its buffer */
    uint32_t buf = mem_rd32(e + 12), len = mem_rd32(e + 20);
    char l1[256]; to_latin1(text, l1, sizeof l1); text = l1;
    size_t n = strlen(text); if (len && n >= len) n = len - 1;
    mem_write(buf, text, (uint32_t)n); mem_wr8(buf + (uint32_t)n, 13);
  }
  BeEvent ev; memset(&ev, 0, sizeof ev);
  for (int k = 0; k < nprefix && ev.npath < 15; k++) ev.path[ev.npath++] = menu_prefix[k];
  for (int k = 0; k < ent[index].depth && ev.npath < 15; k++) ev.path[ev.npath++] = ent[index].path[k];
  ptr.buttons = keep ? 1 : 4;
  if (ent[index].window) { wimp_open_menu_window(wimp_by_handle(ent[index].sub), menu_x, menu_y); return; }
  if (ent[index].warn) {
    ev.kind = BE_MENU_WARN; ev.sub = ent[index].sub; ev.x = menu_x; ev.y = menu_y;
    memcpy(menu_prefix, ev.path, sizeof(int) * (size_t)ev.npath); nprefix = ev.npath;
    emit(&ev);
    return;
  }
  if (!keep) { menu_closing = 1; wimp_close_menus(); menu_closing = 0; }
  ev.kind = BE_MENU;
  emit(&ev);
}

/* ------------------------------------------------------------------------------------------------ the icon bar */

static struct { ossys_handle h; uint32_t id; char sprite[40]; uint32_t area, sum; } bar[MAXBAR];
static ossys_handle modules;

/* A sprite of the Wimp's pools (area 0) or a task's area as RGBA: plotted into a corner of the framebuffer over a
 * colour no icon has. */
static uint8_t *sprite_rgba(const char *name, uint32_t area, int *w, int *h) {
  uint32_t ow_, oh_; if (sprite_size_in(name, area, &ow_, &oh_)) return 0;
  int pw = (int)ow_ >> 1, ph = (int)oh_ >> 1;
  if (pw < 1 || ph < 1 || pw > 256 || ph > 256) return 0;
  ensure_screen();
  /* (What the corner held is put back after, so a window's picture there stays.) */
  uint32_t *fb = (uint32_t *)(void *)mem_ptr(SCREEN_BASE);
  uint32_t *saved = malloc((size_t)pw * (size_t)ph * 4);
  uint8_t *rgba = malloc((size_t)pw * (size_t)ph * 4);
  if (!saved || !rgba) { free(saved); free(rgba); return 0; }
  for (int y = 0; y < ph; y++) memcpy(saved + (size_t)y * (size_t)pw, fb + (size_t)y * (size_t)W(), (size_t)pw * 4);
  Box keep = clip; clip = (Box){ 0, (H() - ph) * 2, pw * 2, H() * 2 };
  const uint32_t key = 0xFE01FD00u;                               /* &BBGGRR00 */
  draw_fill(clip, key);
  uint32_t kp = fb[0] & 0xFFFFFFu;
  uint32_t a, b; draw_sprite_in(name, area, 0, (H() - ph) * 2, &a, &b);
  clip = keep;
  for (int y = 0; y < ph; y++) for (int x = 0; x < pw; x++) {
    uint32_t p = fb[(size_t)y * (size_t)W() + (size_t)x] & 0xFFFFFFu; uint8_t *d = rgba + ((size_t)y * (size_t)pw + (size_t)x) * 4;
    d[0] = (uint8_t)p; d[1] = (uint8_t)(p >> 8); d[2] = (uint8_t)(p >> 16); d[3] = p == kp ? 0 : 255;
  }
  for (int y = 0; y < ph; y++) memcpy(fb + (size_t)y * (size_t)W(), saved + (size_t)y * (size_t)pw, (size_t)pw * 4);
  free(saved);
  *w = pw; *h = ph;
  return rgba;
}

static void sprite_of(const uint8_t *ic, char *name, int size) {
  uint32_t f = (uint32_t)rdw(ic, 16);
  name[0] = 0;
  if (!(f & 2)) return;
  if (!(f & 0x100)) { int i = 0; for (; i < 12 && i < size - 1 && ic[20 + i] >= 32; i++) name[i] = (char)ic[20 + i]; name[i] = 0; return; }
  if (f & 1) { char v[128]; icon_validation(ic, v, sizeof v); valid_command(v, 'S', name, size); char *c = strchr(name, ','); if (c) *c = 0; return; }
  mem_str(name, size, (uint32_t)rdw(ic, 20), 0);
}

/* The area an icon's sprite is in, when it is a task's own: an indirected sprite-only icon names its area (1 is the
 * Wimp's pools). */
static uint32_t sprite_area_of(const uint8_t *ic) {
  uint32_t f = (uint32_t)rdw(ic, 16), a = (uint32_t)rdw(ic, 24);
  return (f & 0x103) == 0x102 && a > 1 ? a : 0;
}

/* An icon-bar sprite into the desktop's pool as pool_name: a file in a directory of its own, loaded with *iconsprites.
 * Not again while its pixels stay as they were (sum). 0 if it went. */
static int pool_sprite(int slot, const char *sp, uint32_t area, const char *pool_name) {
  int w, h; uint8_t *rgba = sprite_rgba(sp, area, &w, &h);
  if (!rgba) return -1;
  uint32_t sum = 2166136261u;
  for (size_t i = 0; i < (size_t)w * (size_t)h * 4; i++) sum = (sum ^ rgba[i]) * 16777619u;
  if (bar[slot].sum == sum && bar[slot].sprite[0]) { free(rgba); return 0; }
  int r = -1;
  char dir[64], file[128];
  snprintf(dir, sizeof dir, "/tmp/riscos-sprites-%d", (int)getpid());
  mkdir(dir, 0700);
  snprintf(file, sizeof file, "%s/%s.png", dir, pool_name);
  if (!png_write(file, rgba, w, h)) {
    if (!modules) ossys_lookup(OSSYS_KERNEL_MODULES, &modules);
    int null = open("/dev/null", O_RDWR), nh = null < 0 ? -1 : ossys_fd_handle(null);
    char line[128]; snprintf(line, sizeof line, "iconsprites %s", dir);
    int32_t code = 0; ossys_kernel_error_t kerr;
    if (modules && ossys_kernel_modules_run_command(modules, line, nh < 0 ? 0 : (ossys_handle)nh, &code, &kerr) == 0 && !code) { r = 0; bar[slot].sum = sum; }
    if (null >= 0) close(null);
    unlink(file); rmdir(dir);
  }
  free(rgba);
  return r;
}

static void be_iconbar(int slot, int op) {
  if (slot < 0 || slot >= MAXBAR) return;
  if (op == 2) { if (bar[slot].h) { ossys_desktop_icon_remove(bar[slot].h); ossys_drop(bar[slot].h); } memset(&bar[slot], 0, sizeof bar[slot]); return; }
  const uint8_t *ic = baricons[slot] + 4;
  char text[96] = ""; if ((uint32_t)rdw(ic, 16) & 1) icon_text_of(ic, text, 64);
  if (!text[0]) snprintf(text, 64, "%s", task_name);
  to_utf8(text, sizeof text);
  char sp[40]; sprite_of(ic, sp, sizeof sp);
  if (op == 1 && bar[slot].h) {
    ossys_desktop_icon_set_name(bar[slot].h, text);
    /* A sprite in the task's own area that the task draws in (a clock), shown again as it now is. */
    if (sp[0] && bar[slot].area && bar[slot].area == sprite_area_of(ic)) pool_sprite(slot, sp, bar[slot].area, bar[slot].sprite);
    return;
  }
  if (bar[slot].h) return;
  /* Its sprite, converted, into the desktop's pool (a task's own sprite under the task's name too, as two tasks may
   * each have one of a name). */
  char pool_name[48] = "application";
  uint32_t area = sp[0] ? sprite_area_of(ic) : 0;
  if (sp[0]) {
    if (area) snprintf(pool_name, sizeof pool_name, "riscos_%.12s_%s", task_name, sp);
    else snprintf(pool_name, sizeof pool_name, "riscos_%s", sp);
    for (char *c = pool_name; *c; c++) { if (*c >= 'A' && *c <= 'Z') *c = (char)(*c + 32); if (*c == ' ' || *c == '.' || *c == '/') *c = '_'; }
    bar[slot].sum = 0; bar[slot].sprite[0] = 0;
    if (pool_sprite(slot, sp, area, pool_name)) { snprintf(pool_name, sizeof pool_name, "application"); area = 0; }
  }
  ossys_desktop_error_t err;
  int32_t side = rdw(baricons[slot], 0);
  if (ossys_desktop_wimp_create_icon(desk, text, pool_name, side == -2 ? OSSYS_DESKTOP_BAR_SIDE_LEFT : OSSYS_DESKTOP_BAR_SIDE_RIGHT, &bar[slot].h, &err) != 0) { bar[slot].h = 0; return; }
  ossys_desktop_icon_id(bar[slot].h, &bar[slot].id);
  snprintf(bar[slot].sprite, sizeof bar[slot].sprite, "%s", pool_name); bar[slot].area = area;
  wlog("  (OSSys icon %u for the icon-bar icon %d: \"%s\", sprite %s)", bar[slot].id, slot, text, pool_name);
}

static int bar_of_id(uint32_t id) { for (int k = 0; k < MAXBAR; k++) if (bar[k].h && bar[k].id == id) return k; return -1; }
static int bar_handle(int slot) { return tasks_slot() == 0xF ? slot : tasks_slot() * MAXBAR + slot; }

/* ------------------------------------------------------------------------------------------------ drags and files */

static struct { int on; char dir[1024], full[1024]; } sent;   /* where a drag out went: a directory, or a file to hand on */

/* A save into another OSSys program by RAM transfer (desktop 0.30.0). When the Wimp offers a transfer
 * with the drag's end (item-sent's index), the task's DataSave of at most XFER_MOST bytes is answered with RAMFetch
 * (recorded): its RAMTransmits fill a buffer here, by Wimp_TransferBlock to the back end's stand-in, and the bytes go
 * into the pipe the Wimp hands over (take-transfer), which the other program reads; nothing is made in /tmp. A task
 * that does not take RAMFetch (it comes back unacknowledged) is answered with DataSaveAck and the file in /tmp, as
 * before; so is a larger file, and one that turns out larger than it said is written to that file here. */
#define XFER_MOST 65536u                  /* what a pipe holds: the whole file is written at once, nobody waits */
static struct { uint32_t n, ref; uint8_t save[256]; uint8_t *data; uint32_t len, cap, asked; int on; } xfer;
static void xfer_end(void) { free(xfer.data); memset(&xfer, 0, sizeof xfer); }

static void be_drag(int type, const Box *box, const Box *bounds) {
  if (drag.on == 1) drag_moved(1);
  if (type < 0) { drag.on = 0; return; }
  int i = press_win;
  Box v = i >= 0 ? win_visible(&wins[i]) : (Box){ 0, 0, 0, 0 };
  int beyond = bounds->x0 < v.x0 - 8 || bounds->y0 < v.y0 - 8 || bounds->x1 > v.x1 + 8 || bounds->y1 > v.y1 + 8;
  drag.on = 1; drag.win = i; drag.box = *box; drag.bounds = *bounds; drag.x0 = ptr.x; drag.y0 = ptr.y; drag.type = type; drag.drawn = 0;
  if (i >= 0 && ow[i].h && (type == 5 || type == 7) && beyond && (held & 5)) {
    /* Out of the window: its picture (what is under the box in the window) follows the pointer. */
    OWin *o = &ow[i]; int ox, oy; origin(i, &ox, &oy);
    int x0 = (box->x0 >> 1) - ox, y0 = H() - (box->y1 >> 1) - oy, w = (box->x1 - box->x0) >> 1, h = (box->y1 - box->y0) >> 1;
    if (w > 128) w = 128;
    if (h > 128) h = 128;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    uint8_t *rgba = calloc((size_t)w * (size_t)h, 4);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
      int sx = x0 + x, sy = y0 + y; if (sx < 0 || sy < 0 || sx >= o->sw || sy >= o->sh) continue;
      uint32_t p = o->px[(size_t)sy * (size_t)o->sw + (size_t)sx]; uint8_t *d = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4;
      d[0] = (uint8_t)p; d[1] = (uint8_t)(p >> 8); d[2] = (uint8_t)(p >> 16); d[3] = 255;
    }
    ossys_desktop_pixels_t pic = { (uint32_t)w, (uint32_t)h, { rgba, (uint32_t)(w * h * 4) } };
    ossys_desktop_error_t err;
    int r = ossys_desktop_window_start_drag(o->h, pic, "", &err);
    free(rgba);
    if (r == 0) { drag.on = 2; wlog("  (a drag out of the window)"); return; }
  }
  if (!(held & 7)) {                                              /* already let go: it ends at once */
    BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_DRAG_END; e.box = *box; emit(&e); drag.on = 0;
    return;
  }
  if (box_shows(type)) { wlog("  (a drag box inside the window)"); drag_moved(0); }
}

/* The drag out ended (item-sent): where, for Wimp_GetPointerInfo, and User_Drag_Box. */
static void drag_sent(const ossys_desktop_event_t *ev) {
  if (drag.on != 2) return;
  int i = drag.win;
  memset(&after, 0, sizeof after); after.on = 1; after.at = monotonic_cs(); after.window = 0xFFFFFFFFu; after.icon = -1; after.x = ptr.x; after.y = ptr.y;
  sent.on = 0;
  xfer_end();
  const char *text = ev->text ? ev->text : "";
  if (*text) {
    size_t n = strlen(text);
    sent.on = 1;
    if (text[n - 1] == '/') { snprintf(sent.dir, sizeof sent.dir, "%.*s", (int)(n > 1 ? n - 1 : n), text); sent.full[0] = 0; }
    else { snprintf(sent.full, sizeof sent.full, "%s", text); sent.dir[0] = 0; xfer.n = ev->index > 0 ? (uint32_t)ev->index : 0; }
    after.window = FOREIGN;
    /* Over another program: if it is another RISC OS task's window (the tasks' published windows, in the screen's
     * coordinates, which all tasks share), the transfer is RISC OS's own, task to task (DataSave to its window, then
     * DataSaveAck or RAMFetch), and nothing goes through /tmp. */
    uint32_t w = sent.full[0] ? tasks_window_at(after.x, after.y) : 0;
    if (w) { sent.on = 0; xfer.n = 0; after.window = w; after.held = 1; wlog("  (the drag ended over another task's window &%X at %d,%d)", w, after.x, after.y); }
  } else {
    int j = win_of_id((uint32_t)ev->index);
    if (j >= 0) {
      Box v = win_visible(&wins[j]);
      after.window = wins[j].handle; after.x = v.x0 + 2 * ev->x; after.y = v.y1 - 1 - 2 * ev->y;
      after.icon = wimp_which_icon(j, after.x, after.y);
    } else if ((j = wimp_window_at(after.x, after.y)) >= 0 && wins[j].used && !wins[j].as_menu) {
      /* Dropped where the desktop names no window: one of the task's own under the pointer, which followed the drag
         (WinEd's icon picker, dragged to the window being edited). */
      after.window = wins[j].handle; after.icon = wimp_which_icon(j, after.x, after.y);
    }
    wlog("  (the drag ended: desktop window %d at %d,%d; for the task &%X icon %d at %d,%d)", (int)ev->index, ev->x, ev->y, after.window, after.icon, after.x, after.y);
  }
  int32_t mx = after.x - drag.x0, my = after.y - drag.y0;
  BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_DRAG_END;
  e.box = (Box){ drag.box.x0 + mx, drag.box.y0 + my, drag.box.x1 + mx, drag.box.y1 + my };
  emit(&e);
  drag.on = 0; (void)i;
  ptr.buttons = held = 0;
}

static void reply(const uint8_t *m, uint32_t action, const char *path, int32_t est) {
  uint8_t r[256]; memcpy(r, m, 44);
  wrw(r, 4, FOREIGN_TASK); wrw(r, 12, (uint32_t)rdw(m, 8)); wrw(r, 8, 0x7F000000u | (uint32_t)(rand() & 0xFFFFF)); wrw(r, 16, action);
  int size = 44;
  if (path) { wrw(r, 36, (uint32_t)est); size_t n = strlen(path); if (n > 210) n = 210; memcpy(r + 44, path, n); r[44 + n] = 0; size = (int)((44 + n + 4) & ~3u); }
  wrw(r, 0, (uint32_t)size);
  wimp_push(17, r, size);
}

/* ------------------------------------------------------------------------------------------------ the clipboard */

/* The clipboard both ways, as RISC OS's own protocol has it (Message_ClaimEntity, DataRequest, then the data
 * transfer), with the back end standing in for the desktop's clipboard, which holds text:
 *   - the task claims the clipboard (ClaimEntity, flag 4): asked at once for its text (a DataRequest for &FFF), which
 *     comes by the save protocol into a scrap file, and goes to the desktop's clipboard;
 *   - someone else sets the desktop's clipboard (clipboard-changed): the task hears ClaimEntity, so it lets its own go,
 *     and its DataRequest is answered with the desktop's text (DataSave, then RAMFetch and RAMTransmit, or a file).
 * Another RISC OS task's claim reaches the task by the tasks' sockets as before, and that task answers. Which it is, a
 * RISC OS task or another program, is told by a note of the last text a RISC OS task gave the desktop (the file
 * Clipboard in the scrap directory, which all tasks share). */
#define CLIP_MAX (1u << 20)
static struct { ossys_handle watch; int ours; uint32_t asked, acked, offered, request; char *text; uint32_t len, done; } cb;

static uint32_t new_ref(void) { return 0x7F000000u | (uint32_t)(rand() & 0xFFFFF); }
static const char *scrap_dir(void) { const char *d = getenv("RISCOS_SCRAP"); return d && *d ? d : "/tmp/riscos-scrap"; }

/* A whole message from the desktop's stand-in, `n` words after the header. */
static uint32_t send_as_desktop(uint32_t reason, uint32_t action, uint32_t your_ref, const uint32_t *words, int n, const char *tail) {
  uint8_t b[256]; memset(b, 0, sizeof b);
  uint32_t ref = new_ref();
  wrw(b, 4, FOREIGN_TASK); wrw(b, 8, ref); wrw(b, 12, your_ref); wrw(b, 16, action);
  for (int k = 0; k < n; k++) wrw(b, 20 + 4 * k, words[k]);
  int size = 20 + 4 * n;
  if (tail) { size_t l = strlen(tail); if (l > 200) l = 200; memcpy(b + size, tail, l); size = (int)((size + l + 4) & ~3u); }
  wrw(b, 0, (uint32_t)size);
  wimp_push(reason, b, size);
  return ref;
}

static char *read_file(const char *path, uint32_t *len) {
  FILE *f = fopen(path, "rb"); if (!f) return 0;
  char *d = malloc(CLIP_MAX + 1); size_t n = d ? fread(d, 1, CLIP_MAX, f) : 0;
  fclose(f);
  if (d) d[n] = 0;
  *len = (uint32_t)n;
  return d;
}

/* Whether the desktop's clipboard is another program's (so the back end answers for it), not a RISC OS task's. */
static int desktop_owns(void) {
  if (cb.ours) return 0;
  const char *now = 0; ossys_desktop_wimp_get_clipboard(desk, &now);
  if (!now || !*now) return 0;
  char note[600]; snprintf(note, sizeof note, "%s/Clipboard", scrap_dir());
  uint32_t n = 0; char *last = read_file(note, &n);
  int theirs = !last || strcmp(last, now) != 0;
  free(last);
  return theirs;
}

/* The task's text, come into the scrap file: the desktop's clipboard, and the note that a RISC OS task gave it. */
static void clip_taken(const char *host) {
  uint32_t n = 0; char *l1 = read_file(host, &n);
  unlink(host);
  if (!l1) return;
  char *u = malloc((size_t)n * 2 + 1); uint32_t o = 0;
  for (uint32_t k = 0; k < n; k++) {
    unsigned c = (unsigned char)l1[k];
    if (c < 0x80) u[o++] = (char)c; else if (c >= 0xA0) { u[o++] = (char)(0xC0 | (c >> 6)); u[o++] = (char)(0x80 | (c & 0x3F)); } else u[o++] = '?';
  }
  u[o] = 0;
  ossys_desktop_wimp_set_clipboard(desk, u);
  char note[600]; snprintf(note, sizeof note, "%s/Clipboard", scrap_dir());
  mkdir(scrap_dir(), 0777);
  FILE *f = fopen(note, "wb"); if (f) { fwrite(u, 1, o, f); fclose(f); }
  wlog("  (the task's clipboard, %u bytes, is the desktop's)", n);
  free(l1); free(u);
}

/* The desktop's text for the task, Latin-1, kept while it is fetched. */
static void clip_text(void) {
  free(cb.text); cb.text = 0; cb.len = cb.done = 0;
  const char *now = 0; ossys_desktop_wimp_get_clipboard(desk, &now);
  if (!now) now = "";
  size_t n = strlen(now); if (n > CLIP_MAX) n = CLIP_MAX;
  cb.text = malloc(n + 1);
  uint32_t o = 0;
  for (const unsigned char *p = (const unsigned char *)now, *e = p + n; p < e;) {
    unsigned c = *p++;
    if (c >= 0xC0 && c < 0xE0 && p < e && (*p & 0xC0) == 0x80) c = ((c & 0x1F) << 6) | (*p++ & 0x3F);
    else if (c >= 0x80) { while (p < e && (*p & 0xC0) == 0x80) p++; c = '?'; }
    cb.text[o++] = (char)(c < 256 ? c : '?');
  }
  cb.len = o;
}

/* The task's own messages that concern the clipboard (seen on their way out): 1 if the back end took one. */
static int clip_out(uint32_t reason, const uint8_t *m, uint32_t to) {
  uint32_t action = (uint32_t)rdw(m, 16);
  if (action == 15 && to == 0 && ((uint32_t)rdw(m, 20) & 4)) {   /* ClaimEntity of the clipboard: ask for its text */
    cb.ours = 1;
    uint32_t w[7] = { FOREIGN, 0, 0, 0, 4, 0xFFF, 0xFFFFFFFFu };
    cb.asked = send_as_desktop(17, 0x10, 0, w, 7, 0);
    wlog("  (the task claimed the clipboard: DataRequest for its text)");
    return 0;                                                       /* (other tasks hear the claim too) */
  }
  if (action == 0x10 && to == 0 && ((uint32_t)rdw(m, 36) & 4) && desktop_owns()) {   /* DataRequest: the desktop's text */
    clip_text();
    uint32_t w[6] = { (uint32_t)rdw(m, 20), (uint32_t)rdw(m, 24), (uint32_t)rdw(m, 28), (uint32_t)rdw(m, 32), cb.len, 0xFFF };
    tasks_acked((uint32_t)rdw(m, 8));
    cb.request = (uint32_t)rdw(m, 8);
    cb.offered = send_as_desktop(17, 1, cb.request, w, 6, "Clipboard");
    wlog("  (DataRequest for the clipboard: the desktop's %u bytes offered)", cb.len);
    (void)reason;
    return 1;
  }
  return 0;
}

/* Answers to the desktop's stand-in that concern the clipboard: 1 if taken. */
static int clip_in(const uint8_t *m) {
  uint32_t action = (uint32_t)rdw(m, 16), your = (uint32_t)rdw(m, 12);
  if (action == 1 && your && your == cb.asked) {                /* DataSave of the task's text: into a scrap file */
    char host[600], ro[700]; snprintf(host, sizeof host, "%s/Clip%d", scrap_dir(), (int)getpid());
    mkdir(scrap_dir(), 0777);
    fs_ro_name(host, ro, sizeof ro);
    uint32_t w[6]; memcpy(w, m + 20, 24); w[4] = 0xFFFFFFFFu;   /* (estimated size -1: a scrap file, not kept) */
    cb.acked = send_as_desktop(17, 2, (uint32_t)rdw(m, 8), w, 6, ro);
    return 1;
  }
  if (action == 3 && your && your == cb.acked) {                /* DataLoad: it is there */
    char ro[220]; snprintf(ro, sizeof ro, "%s", (const char *)m + 44);
    char host[1100]; uint32_t type;
    if (!fs_resolve(ro, host, sizeof host, &type, 1)) clip_taken(host);
    uint32_t w[6]; memcpy(w, m + 20, 24);
    send_as_desktop(17, 4, (uint32_t)rdw(m, 8), w, 6, ro);        /* DataLoadAck */
    cb.acked = 0;
    return 1;
  }
  if (action == 6 && your && (your == cb.offered || your == cb.request) && cb.text) {   /* RAMFetch: into its buffer */
    uint32_t buf = (uint32_t)rdw(m, 20), size = (uint32_t)rdw(m, 24), n = cb.len - cb.done;
    if (n > size) n = size;
    if (n) mem_write(buf, cb.text + cb.done, n);
    cb.done += n;
    uint32_t w[2] = { buf, n };
    cb.offered = send_as_desktop(17, 7, (uint32_t)rdw(m, 8), w, 2, 0);   /* RAMTransmit: a full buffer means more */
    wlog("  (RAMTransmit of %u bytes)", n);
    if (n < size) { free(cb.text); cb.text = 0; cb.offered = 0; }
    return 1;
  }
  if (action == 2 && your && your == cb.offered && cb.text) {  /* DataSaveAck: the text into the file it names */
    char ro[220]; snprintf(ro, sizeof ro, "%s", (const char *)m + 44);
    char host[1100]; uint32_t type;
    if (!fs_resolve(ro, host, sizeof host, &type, 0)) {
      FILE *f = fopen(host, "wb"); if (f) { fwrite(cb.text, 1, cb.len, f); fclose(f); }
      uint32_t w[6]; memcpy(w, m + 20, 24); w[4] = cb.len;
      send_as_desktop(17, 3, (uint32_t)rdw(m, 8), w, 6, ro);     /* DataLoad */
    }
    free(cb.text); cb.text = 0; cb.offered = 0;
    return 1;
  }
  return 0;
}

/* RAMFetch of the next `size` bytes, into the buffer here at its end (the address is XFER_AT and the offset: no
 * memory of the task's, only a number its Wimp_TransferBlock gives back to be_transfer). */
#define XFER_AT 0x10000000u
static void xfer_fetch(uint32_t your_ref, uint32_t size) {
  xfer.asked = size;
  uint32_t w[2] = { XFER_AT + xfer.len, size };
  xfer.ref = send_as_desktop(18, 6, your_ref, w, 2, 0);
}

/* Wimp_TransferBlock to the stand-in: the bytes of the RAMFetch under way. */
static int be_transfer(uint32_t dest, const uint8_t *data, uint32_t n) {
  dest -= XFER_AT;
  if (!xfer.on || dest < xfer.len || dest - xfer.len > xfer.asked || n > xfer.asked || dest + n > (16u << 20)) return -1;
  if (dest + n > xfer.cap) { xfer.cap = (dest + n) * 2; xfer.data = realloc(xfer.data, xfer.cap); }
  memcpy(xfer.data + dest, data, n);
  return 0;
}

/* RAMTransmit: a full buffer means more; otherwise the whole file is here, and goes into the pipe (or the file). */
static void xfer_transmitted(const uint8_t *m) {
  uint32_t n = (uint32_t)rdw(m, 24);
  if (n > xfer.asked) n = xfer.asked;
  xfer.len += n;
  if (n == xfer.asked) {
    if (xfer.len >= (16u << 20)) { wlog("  (RAM transfer past 16 MiB: abandoned)"); xfer_end(); return; }
    xfer_fetch((uint32_t)rdw(m, 8), XFER_MOST);
    return;
  }
  ossys_handle pipe = 0; ossys_desktop_error_t err;
  if (xfer.len <= XFER_MOST && ossys_desktop_wimp_take_transfer(desk, xfer.n, &pipe, &err) == 0) {
    uint32_t at = 0, wrote; ossys_fs_errno_t ferr;
    while (at < xfer.len && ossys_fs_descriptor_write(pipe, (ossys_bytes){ xfer.data + at, xfer.len - at }, &wrote, &ferr) == 0 && wrote) at += (uint32_t)wrote;
    ossys_drop(pipe);
    wlog("  (RAMTransmit: %u bytes through the transfer's pipe, nothing in /tmp)", at);
  } else {
    /* (Larger than a pipe holds, or the transfer gone: the file the Wimp offers when the save box closes.) */
    FILE *f = fopen(sent.full, "wb"); if (f) { fwrite(xfer.data ? xfer.data : (uint8_t *)"", 1, xfer.len, f); fclose(f); }
    wlog("  (RAMTransmit: %u bytes into %s)", xfer.len, sent.full);
  }
  xfer_end();
}

static int be_deliver(uint32_t reason, uint8_t *m, int size, uint32_t to, int32_t icon) {
  (void)size; (void)icon;
  if (reason >= 17 && reason != 19 && to != FOREIGN && to != FOREIGN_TASK) return clip_out(reason, m, to);
  if (to != FOREIGN && to != FOREIGN_TASK) return 0;
  if (reason == 19 && xfer.on && (uint32_t)rdw(m, 8) == xfer.ref && rdw(m, 16) == 6) {   /* RAMFetch not taken: the file, as before */
    wlog("  (the task does not take RAMFetch: DataSaveAck, the file in /tmp)");
    if (!xfer.len) { char path[1100]; fs_ro_name(sent.full, path, sizeof path); reply(xfer.save, 2, path, -1); }
    xfer_end();
    return 1;
  }
  if (reason < 17 || reason == 19) return 1;
  if (clip_in(m)) return 1;
  uint32_t action = (uint32_t)rdw(m, 16);
  if (action == 7 && xfer.on && (uint32_t)rdw(m, 12) == xfer.ref) { xfer_transmitted(m); return 1; }
  if (action == 1 && sent.on && sent.full[0] && xfer.n && rdw(m, 36) >= 0 && (uint32_t)rdw(m, 36) <= XFER_MOST) {
    /* DataSave to another program that takes a transfer: RAMFetch, recorded, so that a task without RAM transfer says so. */
    memcpy(xfer.save, m, 256); xfer.on = 1; xfer.len = 0;
    xfer_fetch((uint32_t)rdw(m, 8), XFER_MOST + 1);
    wlog("  (DataSave to another program: RAMFetch, transfer %u)", xfer.n);
    return 1;
  }
  if (action == 1 && sent.on) {                                   /* DataSave: where the file goes */
    char leaf[212]; snprintf(leaf, sizeof leaf, "%s", (const char *)m + 44);
    char path[1200];
    if (sent.dir[0]) { char d[1100]; fs_ro_name(sent.dir, d, sizeof d); snprintf(path, sizeof path, "%s.%s", d, leaf); }
    else fs_ro_name(sent.full, path, sizeof path);
    wlog("  (DataSave to %s: DataSaveAck %s)", sent.dir[0] ? "a directory" : "another program", path);
    reply(m, 2, path, sent.dir[0] ? rdw(m, 36) : -1);
    return 1;
  }
  if (action == 3) { reply(m, 4, 0, 0); return 1; }               /* DataLoad: the file is there; acknowledged */
  return 1;
}

/* Files dropped from the Filer: Message_DataLoad, to a window (and the icon under the pointer) or an icon-bar icon. */
static void data_load(uint32_t window, int32_t icon, int32_t x, int32_t y, const char *paths) {
  for (const char *p = paths; p && *p;) {
    size_t n = strcspn(p, "\n");
    char host[1024]; snprintf(host, sizeof host, "%.*s", (int)n, p);
    p += n; if (*p) p++;
    if (host[0] != '/') continue;
    uint32_t type = 0xFFD; struct stat st;
    if (!fs_type_of_host(host, &type)) continue;
    char ro[1100]; fs_ro_name(host, ro, sizeof ro);
    uint32_t w[60]; memset(w, 0, sizeof w);
    w[0] = window; w[1] = (uint32_t)icon; w[2] = (uint32_t)x; w[3] = (uint32_t)y;
    w[4] = stat(host, &st) ? 0 : (uint32_t)st.st_size; w[5] = type;
    size_t l = strlen(ro); if (l > 200) l = 200;
    memcpy(&w[6], ro, l);
    wlog("  (a file dropped: DataLoad %s, type &%03X)", ro, type);
    wimp_message(17, 3, w, 6 + (int)((l + 4) / 4), 0);
  }
}

/* A text file the desktop offers the task (the Filer's double-click, another program's open): Message_DataOpen of type
 * &FFF, as RISC OS's Filer broadcasts it, so that Edit opens it in a window of its own. */
static ossys_handle text_claim;                                   /* text files claimed (be_start), while the task is a text editor */
/* The tasks, by the names they give Wimp_Initialise, that are offered text files first while they run: RISC OS's
 * Edit, StrongED and Zap (each sent Message_DataOpen of type &FFF, which each opens). */
static const char *const TEXT_EDITORS[] = { "Edit", "StrongED", "Zap" };
static void data_open(const char *host) {
  char ro[1100]; fs_ro_name(host, ro, sizeof ro);
  uint32_t w[60]; memset(w, 0, sizeof w);
  w[5] = 0xFFF;
  size_t l = strlen(ro); if (l > 200) l = 200;
  memcpy(&w[6], ro, l);
  wlog("  (a text file opened: DataOpen %s)", ro);
  wimp_message(17, 5, w, 6 + (int)((l + 4) / 4), 0);
}

/* Another program's save handed over through a pipe (desktop 0.30.0): read whole, then offered to the task as another
 * task's save is, DataSave of its size, and given by RAMFetch or into the file its DataSaveAck names (clip_in). */
static void transfer_in(uint32_t n, const char *path, const uint32_t at[4]) {
  ossys_handle pipe; ossys_desktop_error_t err; ossys_fs_errno_t ferr; ossys_bytes got;
  if (ossys_desktop_wimp_take_transfer(desk, n, &pipe, &err) != 0) return;
  char *d = malloc(XFER_MOST + 1); uint32_t len = 0;
  while (len <= XFER_MOST && ossys_fs_descriptor_read(pipe, XFER_MOST + 1 - len, &got, &ferr) == 0 && got.len) { memcpy(d + len, got.data, got.len); len += got.len; }
  ossys_drop(pipe);
  if (len > XFER_MOST) { free(d); wlog("  (a transfer larger than a pipe holds: not taken)"); return; }
  const char *leaf = strrchr(path, '/'); leaf = leaf ? leaf + 1 : path;
  char ro[200]; snprintf(ro, sizeof ro, "%s", leaf);
  size_t l = strlen(ro);
  if (l > 4 && ro[l - 4] == ',') ro[l - 4] = 0;
  for (char *c = ro; *c; c++) if (*c == '.') *c = '/';
  free(cb.text); cb.text = d; cb.len = len; cb.done = 0;
  uint32_t w[6] = { at[0], at[1], at[2], at[3], len, fs_type_of_leaf(leaf) };
  cb.offered = send_as_desktop(17, 1, 0, w, 6, ro);
  wlog("  (a save handed over through a pipe: DataSave of %u bytes, %s)", len, ro);
}

/* ------------------------------------------------------------------------------------------------ errors, busy */

static int waiting_box; static uint32_t box_id; static int box_answer;
static void take(const ossys_desktop_input_event_t *e);

static uint32_t be_report(uint32_t error, uint32_t flags, const char *title, uint32_t extra) {
  char msg[400]; snprintf(msg, 260, "%s", errmsg(error)); to_utf8(msg, sizeof msg);
  char head[128];
  if (flags & 0x10) snprintf(head, sizeof head, "%s", title && *title ? title : task_name);
  else snprintf(head, sizeof head, "%s from %s", (flags & 0x100) && ((flags >> 9) & 7) == 1 ? "Message" : "Error", title && *title ? title : task_name);
  if (!(title && *title) && !task_name[0]) snprintf(head, sizeof head, "Error");   /* (a task not yet started with the Wimp has no name) */
  const char *names[8]; uint32_t codes[8]; int n = 0;
  if (flags & 1) { names[n] = "OK"; codes[n++] = 1; }
  if (flags & 2) { names[n] = "Cancel"; codes[n++] = 2; }
  static char more[256]; more[0] = 0;
  if (extra) mem_str(more, sizeof more, extra, 0);
  for (char *p = more, *c; *p && n < 8; p = c + 1) {
    c = strchr(p, ','); if (c) *c = 0;
    names[n] = p; codes[n] = (uint32_t)(n + 3 - ((flags & 1) != 0) - ((flags & 2) != 0)); n++;
    if (!c) break;
  }
  if (!n) { names[n] = "OK"; codes[n++] = 1; }
  ossys_string_list_t buttons = { names, (uint32_t)n };
  ossys_string_option_t none = { false, 0 };
  ossys_handle box; ossys_desktop_error_t err;
  /* A task may report an error before it has started with the Wimp (a missing resource, at its start): the desktop is
     looked up for the box then. Without one it is said on the task's output, so a start that fails never fails
     silently. */
  if (!desk && ossys_lookup(OSSYS_DESKTOP_WIMP, &desk) != 0) desk = 0;
  if (!desk || ossys_desktop_wimp_create_box(desk, head, msg, none, buttons, &box, &err) != 0) { fprintf(stderr, "%s: %s\n", head, msg); return codes[0]; }
  ossys_desktop_window_id(box, &box_id);
  waiting_box = 1; box_answer = 0;
  caret_hide();
  while (waiting_box) {
    ossys_desktop_input_event_list_t list;
    ossys_release();
    if (ossys_desktop_wimp_poll_input(desk, 200, 64, &list, &err) != 0) break;
    for (uint32_t k = 0; k < list.len; k++) take(&list.items[k]);
  }
  ossys_drop(box);
  return codes[box_answer >= 0 && box_answer < n ? box_answer : 0];
}

/* The pointer over the task's windows: the hourglass while it is busy, else the picture the Wimp set (its autoscroll
 * pointer), else OSSys's own. */
static int shape_w, shape_h, shape_hx, shape_hy;
static void pointer_of(int i) {
  if (!ow[i].h) return;
  if (busy_on || !shape_rgba) { ossys_desktop_window_set_pointer(ow[i].h, busy_on ? "wait" : ""); return; }
  ossys_desktop_pixels_t px = { (uint32_t)shape_w, (uint32_t)shape_h, { shape_rgba, (uint32_t)(shape_w * shape_h * 4) } };
  ossys_desktop_error_t err;
  ossys_desktop_window_set_pointer_image(ow[i].h, px, (uint32_t)shape_hx, (uint32_t)shape_hy, &err);
}
static void be_busy(int on) { busy_on = on; for (int i = 0; i < nwins; i++) pointer_of(i); }
static void be_shape(const uint8_t *rgba, int w, int h, int hx, int hy) {
  free(shape_rgba); shape_rgba = 0;
  if (rgba && (shape_rgba = malloc((size_t)(w * h * 4)))) { memcpy(shape_rgba, rgba, (size_t)(w * h * 4)); shape_w = w; shape_h = h; shape_hx = hx; shape_hy = hy; }
  for (int i = 0; i < nwins; i++) pointer_of(i);
}

/* ------------------------------------------------------------------------------------------------ input */

static void pointer_in(int i, int32_t cx, int32_t cy) {
  Box v = win_visible(&wins[i]);
  ptr.x = v.x0 + 2 * cx; ptr.y = v.y1 - 1 - 2 * cy; ptr.bar = -1;
  /* (Within the pointer's bounding box, where the task keeps it: the page's pointer itself goes on.) */
  ptr.rx = ptr.x; ptr.ry = ptr.y;
  { int x = ptr.x, y = ptr.y; mouse_clamp(&x, &y); ptr.x = x; ptr.y = y; }
  /* While a button is held the page gives the moves to the canvas the press was in, wherever the pointer goes: past its
     edge it is over whichever of the task's windows is there, or none, as Wimp_GetPointerInfo says on RISC OS (a task
     that follows a drag itself, from its null events, places what is dropped by the window it names). */
  if (ptr.x < v.x0 || ptr.x >= v.x1 || ptr.y < v.y0 || ptr.y >= v.y1) i = wimp_window_at(ptr.x, ptr.y);
  ptr.win = i;
  mouse_x = ptr.x; mouse_y = ptr.y; mouse_time = monotonic_cs();
}
/* The page's raw buttons (1 left, 2 middle, 4 right) as RISC OS's: Select the left (4), Menu the middle (2), Adjust the
 * right (1), or the left with Ctrl held, for a mouse with two buttons. */
static int buttons_of(uint32_t b, uint32_t mods) {
  int sel = (b & 1) != 0, menu = (b & 2) != 0, adjust = (b & 4) != 0, ctrl = (mods & 2) != 0;
  return (sel && !ctrl ? 4 : 0) | (menu ? 2 : 0) | (adjust || (sel && ctrl) ? 1 : 0);
}

static void close_transients(void) {
  if (menu_win < 0 && !menu_tree) return;
  BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_MENU_GONE; e.sub = menu_tree;
  menu_closing = 1; wimp_close_menus(); menu_closing = 0;
  emit(&e);
}

static void text_keys(const char *s) {
  for (const unsigned char *p = (const unsigned char *)s; p && *p;) {
    unsigned c = *p++;
    if (c >= 0xC0 && c < 0xE0 && (*p & 0xC0) == 0x80) c = ((c & 0x1F) << 6) | (*p++ & 0x3F);
    else if (c >= 0xE0) { while ((*p & 0xC0) == 0x80) p++; c = '?'; }
    if (c < 256) { BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_KEY; e.key = (int)c; emit(&e); }
  }
}

static uint32_t lost_icon_etc[6]; static int lost_win = -1;
/* The keyboard left the caret's window: the task loses the caret only if it went to none of the task's own windows
 * (on RISC OS a click in another of its windows leaves the caret where it is; Paint takes a click in a sprite window
 * as a stroke only when it has the caret, and the focus moves on the press, before the click is heard). */
static int lose_pending; static uint32_t lose_at;
static int focus_win = -1;   /* the task's window the desktop last gave the keyboard (its focus-out may come after the next's focus) */
static void lose_now(void) {
  lose_pending = 0;
  int i = caret_win;
  if (i < 0) return;
  lost_win = i; lost_icon_etc[0] = (uint32_t)caret_icon; lost_icon_etc[1] = (uint32_t)caret_x; lost_icon_etc[2] = (uint32_t)caret_y;
  lost_icon_etc[3] = (uint32_t)caret_h; lost_icon_etc[4] = (uint32_t)caret_index;
  wimp_set_caret(-1, -1, 0, 0, 0, -1);
}

/* A button already held as the pointer comes over a canvas is a drag from elsewhere, a file being dropped: the desktop
 * marks such a press with a click count of 0 (desktop 0.29.0). It is no click, and nor is its
 * release (`foreign`, until the buttons are let go). */
static int foreign;
static int left_win = -1;                 /* a window the page's pointer left while it was bounded to it */

/* The keyboard came to one of the task's windows: on the desktop that window was brought to the front with it, unless a
 * press in its contents brought the keyboard (such a press raises nothing). Which it was is known
 * when the press comes, at once after, or does not: the task's stack follows a twentieth of a second later. A window
 * that has the keyboard already and is raised by its furniture is told by the same event again (the page's
 * raisedWithKeyboard). */
static int raised_win = -1; static uint32_t raised_at;
static void raised_check(void) {
  if (raised_win < 0 || monotonic_cs() - raised_at < 5) return;
  if (wins[raised_win].used && wins[raised_win].open) {
    int i = raised_win, below = wimp_top() != i;
    wlog("  (&%X raised on the desktop: on top of the task's stack)", wins[i].handle); wimp_stack_top(i); tops();
    /* Brought up from under others of the task's: it is asked to open on top (Open_Window_Request, behind -1), as the
       Wimp asks when its title bar is clicked, so that a task that keeps tool bars in front of it opens them again. */
    if (below) {
      BeEvent e; memset(&e, 0, sizeof e); e.kind = BE_OPEN; e.win = i;
      for (int k = 0; k < 6; k++) e.geom[k] = rdw(wins[i].def, 4 * k);
      e.geom[6] = -1; emit(&e);
    }
  }
  raised_win = -1;
}

static void press_now(BeEvent *e, int now) {
  int i = e->win;
  if (menu_win >= 0 && i != menu_win) close_transients();
  else if (menu_tree && menu_win < 0) { BeEvent g; memset(&g, 0, sizeof g); g.kind = BE_MENU_GONE; g.sub = menu_tree; emit(&g); }
  press_win = i;
  if (now & 2) { menu_x = e->x; menu_y = e->y; }
  if (raised_win == i) raised_win = -1;                           /* (the stack stays: the task raises it if it wants) */
  emit(e);
}

static void take(const ossys_desktop_input_event_t *ie) {
  const ossys_desktop_event_t *ev = &ie->event;
  int i = win_of_id(ev->target);
  BeEvent e; memset(&e, 0, sizeof e);
  switch (ev->kind) {
    case OSSYS_DESKTOP_EVENT_KIND_POINTER_DOWN: case OSSYS_DESKTOP_EVENT_KIND_POINTER_UP: case OSSYS_DESKTOP_EVENT_KIND_POINTER_MOVE: {
      if (i < 0) return;
      /* (Where a drag out ended stands until the next press, or a second: the moves and the release that follow it on
       * the source's canvas are the desktop's own, and the task asks Wimp_GetPointerInfo after them to know where to
       * send DataSave, or which of its windows the drag ended in; Wimp_GetPointerInfo takes input itself.) */
      if (ev->kind == OSSYS_DESKTOP_EVENT_KIND_POINTER_DOWN || monotonic_cs() - after.at > 100) after.on = 0;
      pointer_in(i, ev->x, ev->y);
      /* (Kept by the pointer's bounding box in a window, it is that window's, whichever canvas the page gave it to.) */
      if ((ptr.x != ptr.rx || ptr.y != ptr.ry) && ptr.win >= 0) i = ptr.win;
      win_key_state(0, ie->modifiers, 1);
      int before = held, now = buttons_of(ie->buttons, ie->modifiers);
      held = now; ptr.buttons = now; ptr.mods = ie->modifiers; mouse_buttons = now;
      e.win = i; e.x = ptr.x; e.y = ptr.y;
      if (ev->kind == OSSYS_DESKTOP_EVENT_KIND_POINTER_DOWN && ev->index == 0 && (now & ~before)) { wlog("  (a button held as the pointer came over &%X: a drag from elsewhere, no click)", wins[i].handle); foreign = 1; }
      if (foreign) { if (!now) foreign = 0; e.kind = BE_MOVE; e.buttons = now; emit(&e); return; }
      if (now & ~before) {
        e.kind = BE_PRESS; e.buttons = now & ~before; press_now(&e, now);
      } else if (before & ~now) {
        if (drag.on == 1) {
          e.kind = BE_DRAG_END;
          e.box = drag_now();
          drag_moved(1); drag.on = 0; emit(&e);
        } else if (drag.on != 2) { e.kind = BE_RELEASE; e.buttons = before & ~now; emit(&e); }
      } else {
        if (drag.on == 1 && drag.drawn) drag_moved(0);
        e.kind = BE_MOVE; e.buttons = now; emit(&e);
      }
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_POINTER_ENTER: case OSSYS_DESKTOP_EVENT_KIND_POINTER_LEAVE: {
      if (i < 0) return;
      /* Leaving a window the pointer is bounded to: on RISC OS it cannot, so the task hears of it when the box is
         lifted, if the pointer is still out then (bounded_check). Coming back in before that, nothing is said. */
      if (ev->kind == OSSYS_DESKTOP_EVENT_KIND_POINTER_LEAVE && mouse_bounded() && ptr.win == i) { left_win = i; return; }
      if (ev->kind == OSSYS_DESKTOP_EVENT_KIND_POINTER_ENTER && left_win == i) { left_win = -1; return; }
      if (left_win >= 0 && mouse_bounded()) return;               /* (another of its windows, which it cannot reach) */
      if (wimp_autoscrolling()) { if (ev->kind == OSSYS_DESKTOP_EVENT_KIND_POINTER_LEAVE && ptr.win == i) ptr.win = -1; return; }
      uint8_t b[4]; wrw(b, 0, wins[i].handle);
      wimp_push(ev->kind == OSSYS_DESKTOP_EVENT_KIND_POINTER_ENTER ? 5 : 4, b, 4);
      if (ev->kind == OSSYS_DESKTOP_EVENT_KIND_POINTER_LEAVE && ptr.win == i) ptr.win = -1;
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_KEY_DOWN: {
      if (!ie->key || !ie->code) return;
      win_key_state(ie->code, ie->modifiers, 1);
      int c = win_key_code(ie->key, ie->modifiers);
      if (c < 0) return;
      if (c == 27 && menu_win >= 0 && (caret_win == menu_win || i == menu_win)) { close_transients(); return; }
      e.kind = BE_KEY; e.key = c; emit(&e);
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_KEY_UP: if (ie->code) win_key_state(ie->code, ie->modifiers, 0); return;
    case OSSYS_DESKTOP_EVENT_KIND_TEXT_INPUT: text_keys(ev->text); return;
    case OSSYS_DESKTOP_EVENT_KIND_WINDOW_FOCUS:
      if (i < 0) return;
      raised_win = i; raised_at = monotonic_cs();
      focus_win = i;
      lose_pending = 0;                                           /* (still the task's: the caret stays) */
      if (caret_win < 0 && lost_win == i && wins[i].used && wins[i].open)
        wimp_set_caret(i, (int)lost_icon_etc[0], (int32_t)lost_icon_etc[1], (int32_t)lost_icon_etc[2], (int32_t)lost_icon_etc[3], (int32_t)lost_icon_etc[4]);
      lost_win = -1;
      return;
    case OSSYS_DESKTOP_EVENT_KIND_FOCUS_OUT:
      win_key_state(0, 0, 0);
      if (i < 0 || drag.on == 2) return;
      if (i == menu_win) { close_transients(); return; }
      /* Lose_Caret, unless the keyboard comes back to one of the task's windows: from whichever of them had it, since
       * the caret may be in another. */
      if (i != focus_win) return;                                 /* (another of the task's windows has it already) */
      focus_win = -1;
      if (caret_win >= 0) { lose_pending = 1; lose_at = monotonic_cs(); }
      return;
    case OSSYS_DESKTOP_EVENT_KIND_CLOSE_REQUEST: if (i >= 0) { e.kind = BE_CLOSE; e.win = i; emit(&e); } return;
    case OSSYS_DESKTOP_EVENT_KIND_WINDOW_CLOSED:
      if (i < 0) return;
      ossys_drop(ow[i].h); ow[i].h = 0;                           /* gone from the desktop: the task closes it */
      if (i == menu_win) { close_transients(); return; }
      e.kind = BE_CLOSE; e.win = i; emit(&e);
      return;
    case OSSYS_DESKTOP_EVENT_KIND_WINDOW_MOVED: {
      if (i < 0) return;
      Box v = win_visible(&wins[i]); int32_t nx = 2 * ev->x, ny = 2 * (roomh - ev->y);
      if (echo_of_asked(&ow[i], ev->x, ev->y)) return;
      if (abs(nx - ow[i].vis.x0) <= 1 && abs(ny - ow[i].vis.y1) <= 1) return;
      Box nv = { nx, ny - (v.y1 - v.y0), nx + (v.x1 - v.x0), ny };
      told(i, nv, rdw(wins[i].def, 16), rdw(wins[i].def, 20));
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_WINDOW_RESIZED: {
      if (i < 0 || (ev->x == ow[i].sw && ev->y == ow[i].sh)) return;
      wlog("  (the desktop resized &%X to %dx%d)", wins[i].handle, ev->x, ev->y);
      Box v = win_visible(&wins[i]);
      Box nv = { v.x0, v.y1 - 2 * ev->y, v.x0 + 2 * ev->x, v.y1 };
      remake(i, ev->x, ev->y);
      told(i, nv, rdw(wins[i].def, 16), rdw(wins[i].def, 20));
      /* The new picture is blank, and a redraw under way when the size came (Paint's sprite file window opens so) went into the
       * old one: the whole window is asked for again. */
      wimp_invalidate(i, nv);
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_WINDOW_SCROLLED: {
      if (i < 0 || !ow[i].ew) return;
      /* (What the desktop says while a scroll asked of it is under way is about an older one.) */
      if (ow[i].scrolled_at && monotonic_cs() - ow[i].scrolled_at < 50) { if (ev->x == ow[i].told_x && ev->y == ow[i].told_y) ow[i].scrolled_at = 0; return; }
      ow[i].scrolled_at = 0;
      int32_t sx = rdw(wins[i].def, 40) + 2 * ev->x, sy = rdw(wins[i].def, 52) - 2 * ev->y;
      if (abs(sx - ow[i].sx) <= 1 && abs(sy - ow[i].sy) <= 1) return;
      scroll_asked(i, sx, sy);
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_ICON_CLICK: {
      int k = bar_of_id(ev->target); if (k < 0) return;
      int ctrl = ev->text && !strcmp(ev->text, "ctrl");
      e.kind = BE_ICONBAR; e.icon = bar_handle(k); e.buttons = ev->button == 2 ? 2 : ctrl ? 1 : 4;
      e.x = ptr.x; e.y = 40;
      ptr.win = -1; ptr.bar = k; ptr.buttons = e.buttons;
      if (e.buttons == 2) { menu_x = ptr.x; menu_y = 96; }
      emit(&e);
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_MENU_CHOICE: menu_choice(ev->index, ev->text, ev->x == 1); return;
    case OSSYS_DESKTOP_EVENT_KIND_ITEM_DROP: {
      int k = bar_of_id(ev->target);
      if (k >= 0) { data_load(0xFFFFFFFEu, bar_handle(k), ptr.x, 40, ev->text); return; }
      if (i < 0) return;
      Box v = win_visible(&wins[i]);
      int32_t x = v.x0 + 2 * ev->x, y = v.y1 - 1 - 2 * ev->y;
      data_load(wins[i].handle, wimp_which_icon(i, x, y), x, y, ev->text);
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_FILE_OFFERED: {
      if (!ev->text || !*ev->text) return;
      uint32_t w[4] = { 0xFFFFFFFEu, 0, 0, 40 }; int found = 0;
      for (int k = 0; k < nstack && !found; k++) if (ow[stack[k]].h && !wins[stack[k]].as_menu) { Box v = win_visible(&wins[stack[k]]); w[0] = wins[stack[k]].handle; w[1] = (uint32_t)-1; w[2] = (uint32_t)(v.x0 + 32); w[3] = (uint32_t)(v.y1 - 32); found = 1; }
      for (int k = 0; k < MAXBAR && !found; k++) if (bar[k].h) { w[1] = (uint32_t)bar_handle(k); found = 1; }
      if (!found) return;
      /* (Offered because the task claimed text files, below: anything but a save, which comes by /tmp, opens.) */
      if (ev->index <= 0 && text_claim && ev->text[0] == '/' && strncmp(ev->text, "/tmp/", 5)) { data_open(ev->text); return; }
      if (ev->index > 0) transfer_in((uint32_t)ev->index, ev->text, w);
      else data_load(w[0], (int32_t)w[1], (int32_t)w[2], (int32_t)w[3], ev->text);
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_ITEM_SENT: drag_sent(ev); return;
    case OSSYS_DESKTOP_EVENT_KIND_CLIPBOARD_CHANGED: {          /* someone else's now: the task lets its own go */
      cb.ours = 0;
      uint32_t w[1] = { 4 };
      send_as_desktop(17, 15, 0, w, 1, 0);
      wlog("  (the desktop's clipboard changed: ClaimEntity to the task)");
      return;
    }
    case OSSYS_DESKTOP_EVENT_KIND_BOX_CHOICE: if (waiting_box && ev->target == box_id) { box_answer = ev->index; waiting_box = 0; } return;
    case OSSYS_DESKTOP_EVENT_KIND_QUIT_REQUEST: ossys_desktop_wimp_answer_quit(desk, true); e.kind = BE_QUIT; emit(&e); return;
    default: return;
  }
}

/* OS_Mouse and the like, between polls (Paint follows a stroke so): the desktop's input is taken now, the pointer's
 * state follows it, and the events wait their turn in the queue. */
static void pump(void) {
  if (nout > 32) return;
  ossys_desktop_input_event_list_t list; ossys_desktop_error_t err;
  ossys_release();
  if (ossys_desktop_wimp_poll_input(desk, 0, 16, &list, &err) == 0)
    for (uint32_t k = 0; k < list.len; k++) take(&list.items[k]);
}

/* The pointer's bounding box lifted while the page's pointer is out of the window it was kept in: it is where the page
 * has it, and the task hears that it left the window. */
static void bounded_check(void) {
  if (left_win < 0 || mouse_bounded()) return;
  int i = left_win; left_win = -1;
  ptr.x = ptr.rx; ptr.y = ptr.ry; ptr.win = wimp_window_at(ptr.x, ptr.y);
  mouse_x = ptr.x; mouse_y = ptr.y;
  if (i < nwins && wins[i].used && ptr.win != i) {
    uint8_t b[4]; wrw(b, 0, wins[i].handle); wimp_push(4, b, 4);
    if (ptr.win >= 0 && wins[ptr.win].used) { wrw(b, 0, wins[ptr.win].handle); wimp_push(5, b, 4); }
  }
}

/* The keyboard gone from the task for a moment (a twentieth of a second) with none of its windows taking it: Lose_Caret. */
static void lose_check(void) { if (lose_pending && monotonic_cs() - lose_at >= 5 && !nout) lose_now(); }

static int be_poll(int timeout_ms, BeEvent *e) {
  lose_check();
  bounded_check();
  if ((lose_pending || raised_win >= 0) && timeout_ms > 50) timeout_ms = 50;
  if (!nout) {
    ossys_desktop_input_event_list_t list; ossys_desktop_error_t err;
    ossys_release();
    if (ossys_desktop_wimp_poll_input(desk, timeout_ms, 64, &list, &err) == 0 && list.len) {
      caret_hide();                                               /* (what the events do may move what is drawn) */
      for (uint32_t k = 0; k < list.len; k++) take(&list.items[k]);
    }
  }
  raised_check();                                                 /* (after what came: a press with the focus is in it) */
  if (!nout) return 0;
  *e = out[0]; memmove(out, out + 1, sizeof out[0] * (size_t)--nout);
  return 1;
}

static void be_pointer(PointerInfo *p) {
  /* A task that follows the pointer while a button is held (Paint's and Draw's strokes) asks again and again without
     polling: the desktop's input is taken here too, or the pointer would stand still until the next poll. */
  if (started) pump();
  p->x = ptr.x; p->y = ptr.y; p->buttons = ptr.buttons; p->window = 0xFFFFFFFFu; p->icon = -1;
  if (after.on) { p->x = after.x; p->y = after.y; p->window = after.window; p->icon = after.icon; return; }
  if (ptr.bar >= 0) { p->window = 0xFFFFFFFEu; p->icon = bar_handle(ptr.bar); return; }
  if (ptr.win >= 0 && wins[ptr.win].used) { p->window = wins[ptr.win].handle; p->icon = wimp_which_icon(ptr.win, ptr.x, ptr.y); }
}

/* ------------------------------------------------------------------------------------------------ the back end */

/* The task bar, the window switcher and the window list show the task by the application it runs: Wimp_Initialise's name,
 * and the application's sprite as the Filer gives it (riscos_ and its !name, cut to the 12 characters RISC OS looks up),
 * if the Wimp's pools have that sprite (the application's !Boot or !Run put it there, or it is the ROM's). The application
 * is the one -open or -run named, else Obey$Dir's when its leaf is an application's (an application run from a command
 * line, or by another task). A program that is no application's keeps the name and sprite of the program it is. */
static void name_task(void) {
  char app[1100] = "", leaf[16] = "", sprite[32] = "", name[96];
  const char *dir = start_app ? start_app : vars_get("Obey$Dir", 0);
  if (dir) snprintf(app, sizeof app, "%s", dir);
  size_t n = strlen(app);
  while (n > 0 && (app[n - 1] == '/' || app[n - 1] == '.')) app[--n] = 0;
  const char *l = app;
  for (const char *c = app; *c; c++) if (*c == '/' || *c == '.' || *c == ':') l = c + 1;
  if (l[0] == '!' && l[1]) {
    snprintf(leaf, sizeof leaf, "%.12s", l);
    if (wimp_pool_has(leaf)) {
      snprintf(sprite, sizeof sprite, "riscos_%s", leaf);
      for (char *c = sprite; *c; c++) if (*c >= 'A' && *c <= 'Z') *c = (char)(*c + 32);
    }
  }
  snprintf(name, sizeof name, "%s", task_name);
  to_utf8(name, sizeof name);
  if (!name[0] && !sprite[0]) return;
  ossys_desktop_error_t err;
  if (ossys_desktop_wimp_name_task(desk, name, sprite, &err) != 0) wlog("  (the task's name and sprite not given to the desktop)");
  else wlog("  (the task is \"%s\" in the task bar, sprite %s)", name, sprite[0] ? sprite : "as it was");
}

/* A RISC OS text editor running (TEXT_EDITORS: Edit, StrongED, Zap): text files opened on the desktop are offered to
 * it first, as RISC OS's Filer broadcasts Message_DataOpen before running a file (OSSys's Filer offers a file to
 * whoever claimed its type, before starting its own Edit for it). The claim goes with the process. Asked at each
 * Wimp_Initialise once the back end is started: an editor's !Run may start a module's task first (StrongED's
 * Desktop_KeyExtend), so the editor is not always the first task of its process. */
void wimp_ossys_initialised(void) {
  if (!started || text_claim) return;
  for (size_t i = 0; i < sizeof TEXT_EDITORS / sizeof *TEXT_EDITORS; i++) {
    if (strcasecmp(task_name, TEXT_EDITORS[i])) continue;
    static const char *types[] = { "txt" }; ossys_desktop_error_t err;
    if (ossys_desktop_wimp_claim_files(desk, (ossys_string_list_t){ types, 1 }, &text_claim, &err) != 0) text_claim = 0;
    wlog("  (text files: %s)", text_claim ? "offered to the task first" : "not claimed");
    break;
  }
}

static int be_start(void) {
  if (started) return 0;
  if (getenv("RISCOS_SCREEN") && !strcmp(getenv("RISCOS_SCREEN"), "none")) return -1;
  if (!desk && ossys_lookup(OSSYS_DESKTOP_WIMP, &desk) != 0) { desk = 0; return -1; }
  const char *s = 0;
  if (ossys_desktop_wimp_get_option(desk, "theme.desktop-width", &s) == 0 && s && atoi(s) > 0) roomw = atoi(s);
  if (ossys_desktop_wimp_get_option(desk, "theme.desktop-height", &s) == 0 && s && atoi(s) > 0) roomh = atoi(s);
  if (roomw > 2560) roomw = 2560;
  if (roomh > 1440) roomh = 1440;
  if (roomw < 320) roomw = 320;
  if (roomh < 240) roomh = 240;
  started = 1;
  { ossys_desktop_error_t err; if (ossys_desktop_wimp_watch_clipboard(desk, &cb.watch, &err) != 0) cb.watch = 0; }
  /* Saves to and from other programs through a pipe, not a file in /tmp, where both take part (desktop 0.30.0). */
  { static ossys_handle transfers; ossys_desktop_error_t err; if (ossys_desktop_wimp_use_transfers(desk, true, true, &transfers, &err) != 0) transfers = 0; }
  wimp_ossys_initialised();
  /* Tasks names the task (the process is riscos) by its first thread's name, given as prctl would give it. */
  ossys_handle pr;
  if (task_name[0] && ossys_lookup(OSSYS_KERNEL_PROCESS, &pr) == 0) { ossys_kernel_error_t kerr; ossys_kernel_process_name_thread(pr, (uint32_t)getpid(), task_name, &kerr); ossys_drop(pr); }
  name_task();
  if (screen_on) wlog("  (the screen was on already, %dx%d at %d bits: the Wimp's mode is selected)", cur_mode.xres, cur_mode.yres, 1 << cur_mode.log2bpp);
  win_close();                                                    /* (the screen's own window, if a program drew before) */
  win_suppressed = 1; win_wimp_mode = 1; win_poll_hook = pump;
  wimp_scr_w = roomw; wimp_scr_h = roomh;
  ensure_screen();
  wlog("  (OSSys's windows: a screen of %dx%d, %s)", cur_mode.xres, cur_mode.yres, screen_on ? "on" : "no screen");
  if (!screen_on || cur_mode.log2bpp != 5) { win_suppressed = 0; win_poll_hook = 0; return -1; }
  return 0;
}

const WimpBackend wimp_ossys_backend = {
  .name = "ossys", .shared_screen = 0, .start = be_start, .opened = be_opened, .closed = be_closed, .retitle = be_retitle,
  .fetch = be_fetch, .present = be_present, .flush = be_flush, .poll = be_poll, .menu = be_menu, .submenu = be_submenu,
  .iconbar = be_iconbar, .pointer = be_pointer, .drag = be_drag, .focus = be_focus, .deliver = be_deliver,
  .report = be_report, .busy = be_busy, .shape = be_shape, .transfer = be_transfer,
};

#else

static int be_start(void) { return -1; }
const WimpBackend wimp_ossys_backend = { .name = "ossys", .start = be_start };
void wimp_ossys_initialised(void) {}

#endif
