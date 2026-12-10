/* The recording back end: nothing is shown (what is drawn stays in the framebuffer, which *ScreenSave or
 * RISCOS_SCREENSAVE keeps), and input comes from a script, for the tests. The script (RISCOS_WIMP_SCRIPT), one event
 * a line, works with either back end:
 *   null | open [w] | redraw [w] | close [w]
 *   click dx dy buttons [w]          a Mouse_Click as given (buttons as the task gets them: 4, 2, 1, 64 a drag, ...)
 *   iconbar buttons [icon]
 *   key code | text "string"         keys to the caret's owner (writable icons are edited by the Wimp)
 *   menu i j ... | warn i j ...       a choice from the open menu; a menu warning for an entry
 *   message action [word|"text" ...] | quit
 *   settext w icon "s"                an indirected icon's text set directly
 *   raw x y buttons                   a press and release at a place on the screen, through the back end (furniture,
 *                                     menus, the icon bar, button types)
 *   down x y b | move x y b | up x y b   the same apart, the button held between (a stroke; the single screen only)
 *   dragend slot dx dy                a drag the task started ends over the newest open window of the task in that
 *                                     slot (wimp_tasks.c), dx, dy from its visible top left; Wimp_GetPointerInfo says so
 *   waittask slot [s]                 waits until the task in that slot has a window open
 *   wait action [s]                   waits (delivering what arrives) until a message of that action has been given
 *   sleep cs                          waits, delivering what arrives
 * A window w is the n-th created (1 the first) or, left out, the newest open one; dx, dy are OS units from the
 * window's visible top left, x right and y down.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "wimp.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static FILE *script; static int script_opened, script_done;
static PointerInfo ptr = { 640, 512, 0, 0xFFFFFFFFu, -1 };
static struct { int kind; uint32_t action, until; int slot; } waiting;   /* kind 1 a message, 2 a task, 3 a time */
static uint32_t delivered[16]; static int ndelivered;

int script_active(void) {
  if (!script_opened) {
    script_opened = 1;
    const char *s = getenv("RISCOS_WIMP_SCRIPT");
    if (s && *s) script = fopen(s, "r");
  }
  return script && !script_done;
}

void script_delivered(uint32_t action) {
  if (ndelivered == 16) memmove(delivered, delivered + 1, sizeof delivered[0] * (size_t)--ndelivered);
  delivered[ndelivered++] = action;
}

static int newest_open(void) {
  for (int k = 0; k < nstack; k++) if (wins[stack[k]].used && !wins[stack[k]].as_menu) return stack[k];
  for (int i = nwins - 1; i >= 0; i--) if (wins[i].used && wins[i].open) return i;
  for (int i = nwins - 1; i >= 0; i--) if (wins[i].used) return i;
  return -1;
}

static int win_arg(char **p) {
  while (**p == ' ') (*p)++;
  if (!isdigit((unsigned char)**p)) return newest_open();
  int n = (int)strtol(*p, p, 10);
  int k = 0;
  for (int i = 0; i < nwins; i++) if (wins[i].used && ++k == n) return i;
  return -1;
}

/* The submenu (or window) at a path of indices in the open menu, and the entry's flags. */
static uint32_t menu_entry(const int *path, int n, uint32_t *flags) {
  uint32_t m = menu_tree;
  for (int k = 0; k < n && m; k++) {
    uint32_t e = m + 28 + 24u * (uint32_t)path[k];
    *flags = mem_rd32(e);
    uint32_t sub = mem_rd32(e + 4);
    if (k == n - 1) return sub;
    m = sub != 0xFFFFFFFFu && sub >= 0x8000 && !(sub & 3) ? sub : 0;
  }
  return 0xFFFFFFFFu;
}

void screen_inject(int32_t x, int32_t y, int buttons);

/* Waiting: 1 while it goes on (messages that arrive are queued meanwhile). */
static int still_waiting(void) {
  if (!waiting.kind) return 0;
  if ((int32_t)(monotonic_cs() - waiting.until) > 0) { wlog("  (wait: timed out)"); waiting.kind = 0; return 0; }
  if (waiting.kind == 1) for (int k = 0; k < ndelivered; k++) if (delivered[k] == waiting.action) {   /* each delivery answers one wait */
    memmove(delivered + k, delivered + k + 1, sizeof delivered[0] * (size_t)(ndelivered - k - 1)); ndelivered--;
    waiting.kind = 0; return 0;
  }
  if (waiting.kind == 2) { uint32_t h; Box v; if (!tasks_find_window(waiting.slot, 0, &h, &v)) { waiting.kind = 0; return 0; } }
  tasks_receive(20);
  return 1;
}

int script_step(void) {
  char line[512];
  if (!script_active()) return 0;
  if (still_waiting()) return 1;
  for (;;) {
    if (!fgets(line, sizeof line, script)) { script_done = 1; return 0; }
    line[strcspn(line, "\r\n")] = 0;
    char *p = line; while (*p == ' ') p++;
    if (*p && *p != '#') break;
  }
  char *p = line; while (*p == ' ') p++;
  char word[32]; int n = 0; while (*p && *p != ' ' && n < 31) word[n++] = *p++; word[n] = 0;
  wlog("script: %s", line + (size_t)(strspn(line, " ")));
  uint8_t b[64]; memset(b, 0, sizeof b);
  BeEvent e; memset(&e, 0, sizeof e);
  if (!strcmp(word, "null")) { wimp_push(0, b, 0); return 1; }
  if (!strcmp(word, "open") || !strcmp(word, "close") || !strcmp(word, "redraw")) {
    int i = win_arg(&p); if (i < 0) { wlog("  (no window)"); return 1; }
    if (word[0] == 'r') { int open = wins[i].open; wins[i].open = 1; wimp_invalidate(i, (Box){ -0x7FFFFFF, -0x7FFFFFF, 0x7FFFFFF, 0x7FFFFFF }); wins[i].open = open; return 1; }
    wrw(b, 0, wins[i].handle); memcpy(b + 4, wins[i].def, 28);
    wimp_push(word[0] == 'o' ? 2 : 3, b, word[0] == 'o' ? 32 : 4);
    return 1;
  }
  if (!strcmp(word, "click")) {
    int32_t dx = (int32_t)strtol(p, &p, 10), dy = (int32_t)strtol(p, &p, 10), btn = (int32_t)strtol(p, &p, 10);
    int i = win_arg(&p); if (i < 0) { wlog("  (no window)"); return 1; }
    int32_t x = rdw(wins[i].def, 0) + dx, y = rdw(wins[i].def, 12) - dy;
    ptr.x = x; ptr.y = y; ptr.window = wins[i].handle; ptr.icon = wimp_which_icon(i, x, y); ptr.buttons = 0;
    wrw(b, 0, (uint32_t)x); wrw(b, 4, (uint32_t)y); wrw(b, 8, (uint32_t)btn); wrw(b, 12, wins[i].handle); wrw(b, 16, (uint32_t)ptr.icon);
    wimp_push(6, b, 20);
    return 1;
  }
  if (!strcmp(word, "iconbar")) {
    int32_t btn = (int32_t)strtol(p, &p, 10); while (*p == ' ') p++;
    int32_t icon = *p ? (int32_t)strtol(p, &p, 10) : (tasks_slot() == 0xF ? 0 : tasks_slot() * MAXBAR);
    wrw(b, 0, 200); wrw(b, 4, 50); wrw(b, 8, (uint32_t)btn); wrw(b, 12, 0xFFFFFFFEu); wrw(b, 16, (uint32_t)icon);
    wimp_push(6, b, 20);
    return 1;
  }
  if (!strcmp(word, "key")) { wimp_key((int)strtol(p, 0, 0)); return 1; }
  if (!strcmp(word, "text")) {
    char *q = strchr(p, '"'); if (!q) return 1;
    for (q++; *q && *q != '"'; q++) wimp_key((unsigned char)*q);
    return 1;
  }
  if (!strcmp(word, "settext")) {
    int i = win_arg(&p); int icon = (int)strtol(p, &p, 10);
    char *q = strchr(p, '"'), *z = q ? strchr(q + 1, '"') : 0;
    if (i < 0 || !q || !z || icon < 0 || icon >= wins[i].nicons) return 1;
    *z = 0; uint8_t *ic = wins[i].icons[icon];
    if ((uint32_t)rdw(ic, 16) & 0x100) {
      uint32_t len = (uint32_t)rdw(ic, 28), m = (uint32_t)strlen(q + 1);
      if (m + 1 > len) { wlog("  (the icon's buffer holds %u bytes: \"%s\" does not fit)", len, q + 1); return 1; }
      mem_write((uint32_t)rdw(ic, 20), q + 1, m + 1);
    }
    return 1;
  }
  if (!strcmp(word, "menu") || !strcmp(word, "warn")) {
    int path[16], k = 0;
    while (k < 15) { while (*p == ' ') p++; if (!*p) break; path[k++] = (int)strtol(p, &p, 10); }
    if (word[0] == 'w') {
      uint32_t flags = 0, sub = menu_entry(path, k, &flags);
      if (!(flags & 8)) { wlog("  (the entry has no warning flag: the Wimp would open its submenu &%X itself)", sub); return 1; }
      e.kind = BE_MENU_WARN; e.sub = sub; e.x = 600; e.y = 600;
    } else e.kind = BE_MENU;
    memcpy(e.path, path, sizeof path); e.npath = k;
    wimp_input(&e);
    return 1;
  }
  if (!strcmp(word, "message")) {
    uint32_t w[48]; int k = 0; uint32_t action = (uint32_t)strtoul(p, &p, 0);
    while (k < 48) { while (*p == ' ') p++; if (!*p) break; if (*p == '"') { char *z = strchr(p + 1, '"'); if (!z) break; *z = 0; size_t l = strlen(p + 1) + 1; memcpy(&w[k], p + 1, l); k += (int)((l + 3) / 4); p = z + 1; } else w[k++] = (uint32_t)strtoul(p, &p, 0); }
    wimp_message(17, action, w, k, 0);
    return 1;
  }
  if (!strcmp(word, "quit")) { wimp_message(17, 0, 0, 0, 0); return 1; }
  if (!strcmp(word, "raw")) {
    int32_t x = (int32_t)strtol(p, &p, 10), y = (int32_t)strtol(p, &p, 10); int btn = (int)strtol(p, &p, 10);
    if (be == &wimp_screen_backend) { screen_inject(x, y, btn); return 1; }
    e.win = wimp_window_at(x, y); e.x = x; e.y = y; e.buttons = btn;
    e.kind = BE_PRESS; wimp_input(&e); e.kind = BE_RELEASE; wimp_input(&e);
    return 1;
  }
  if (!strcmp(word, "down") || !strcmp(word, "move") || !strcmp(word, "up")) {   /* a stroke: the single screen only */
    int32_t x = (int32_t)strtol(p, &p, 10), y = (int32_t)strtol(p, &p, 10); int btn = (int)strtol(p, &p, 10);
    if (be == &wimp_screen_backend) screen_inject_one(word[0] == 'd' ? 1 : word[0] == 'u' ? 2 : 3, x, y, btn);
    else wlog("  (only on the single screen)");
    return 1;
  }
  if (!strcmp(word, "dragend")) {
    int slot = (int)strtol(p, &p, 10); int32_t dx = (int32_t)strtol(p, &p, 10), dy = (int32_t)strtol(p, &p, 10);
    uint32_t h; Box v;
    if (tasks_find_window(slot, 0, &h, &v)) { wlog("  (no window of the task in slot %d)", slot); return 1; }
    ptr.x = v.x0 + dx; ptr.y = v.y1 - dy; ptr.window = h; ptr.icon = -1; ptr.buttons = 0;
    e.kind = BE_DRAG_END; e.box = (Box){ ptr.x - 34, ptr.y - 34, ptr.x + 34, ptr.y + 34 };
    wlog("  (the drag ends over &%X at %d,%d)", h, ptr.x, ptr.y);
    wimp_input(&e);
    return 1;
  }
  if (!strcmp(word, "wait") || !strcmp(word, "waittask") || !strcmp(word, "sleep")) {
    uint32_t a = (uint32_t)strtoul(p, &p, 0); while (*p == ' ') p++;
    int secs = *p ? atoi(p) : 20;
    if (word[4] == 't') { waiting.kind = 2; waiting.slot = (int)a; }
    else if (word[0] == 's') { waiting.kind = 3; secs = 0; waiting.until = monotonic_cs() + a; return 1; }
    else { waiting.kind = 1; waiting.action = a; }
    waiting.until = monotonic_cs() + 100u * (uint32_t)secs;
    return 1;
  }
  wlog("  (not understood)");
  return 1;
}

/* ------------------------------------------------------------------------------------------------ the back end */

static int rec_start(void) { return 0; }
static void rec_pointer(PointerInfo *p) { *p = ptr; }
static void rec_drag(int type, const Box *box, const Box *bounds) { (void)type; (void)box; (void)bounds; }
static int rec_poll(int timeout_cs, BeEvent *e) { (void)timeout_cs; (void)e; return 0; }

const WimpBackend wimp_record_backend = {
  .name = "record", .shared_screen = 0, .start = rec_start, .poll = rec_poll, .pointer = rec_pointer, .drag = rec_drag,
};
