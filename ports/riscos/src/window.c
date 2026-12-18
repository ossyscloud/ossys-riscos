/* The task's screen as one OSSys window: a canvas with a pixel surface the framebuffer is shown in, with raw
 * input for the keyboard (keys as RISC OS gives them, and the state of each key for INKEY's scans) and the mouse
 * (select, menu, and adjust as Ctrl with select). Built natively (for the tests) there is no window: the screen
 * is kept in memory only, and *ScreenSave shows it.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "screen.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

int mouse_x, mouse_y, mouse_buttons;
uint32_t mouse_time;
int win_closed;

/* The pointer's bounding box (OS_Word 21,1, and Wimp_DragBox while a drag is on), OS units on the screen, inclusive. The
 * page's pointer cannot be held in it, so where the pointer is said to be is: as on RISC OS, a task that bounds it to a
 * window (Draw's selection, a drag box kept within its parent) then never sees it beyond. One covering the screen is
 * none. */
static int bounded, bx0, by0, bx1, by1;
void mouse_bound(int x0, int y0, int x1, int y1) {
  int sw = cur_mode.xres << cur_mode.xeig, sh = cur_mode.yres << cur_mode.yeig;
  if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
  if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
  /* (The screen's own box ends at its last pixel's corner, (xres - 1) << xeig: within a pixel of the edge is to it.) */
  int px = 1 << cur_mode.xeig, py = 1 << cur_mode.yeig;
  bounded = !(x0 < px && y0 < py && x1 >= sw - 2 * px && y1 >= sh - 2 * py);
  bx0 = x0; by0 = y0; bx1 = x1; by1 = y1;
  if (bounded) mouse_clamp(&mouse_x, &mouse_y);
}
void mouse_unbound(void) { bounded = 0; }
int mouse_bounded(void) { return bounded; }
int mouse_clamp(int *x, int *y) {
  if (!bounded) return 0;
  int was_x = *x, was_y = *y;
  if (*x < bx0) *x = bx0;
  if (*x > bx1) *x = bx1;
  if (*y < by0) *y = by0;
  if (*y > by1) *y = by1;
  return *x != was_x || *y != was_y;
}

static int keys[256], nkeys;          /* the buffer of keys typed, as OS_ReadC gives them */
int win_wimp_mode;                    /* a Wimp task's screen: keys and the pointer go to the ring below instead */
static WinInput ring[128]; static int nring;

static void ring_put(int kind, int x, int y, int buttons, int key) {
  if (kind == 3 && nring && ring[nring - 1].kind == 3) { ring[nring - 1] = (WinInput){ kind, x, y, buttons, key }; return; }
  if (nring == 128) return;
  ring[nring++] = (WinInput){ kind, x, y, buttons, key };
}
int win_input(WinInput *e) {
  if (!nring) return 0;
  *e = ring[0]; memmove(ring, ring + 1, sizeof ring[0] * (size_t)--nring);
  return 1;
}
static uint8_t held[128];             /* internal key numbers held down */

/* Each key's going down and coming up, as internal key numbers (bit 7 down), kept for the key transition event while a
 * program has it enabled. */
int key_transitions_wanted;
static uint8_t trans[64];
static int ntrans;
static void held_set(int k, int down) {
  if (k < 0 || k >= 128) return;
  if (key_transitions_wanted && held[k] != (uint8_t)down && ntrans < 64) trans[ntrans++] = (uint8_t)(k | (down ? 0x80 : 0));
  held[k] = (uint8_t)down;
}
static void held_clear(void) { for (int k = 3; k < 128; k++) held_set(k, 0); memset(held, 0, sizeof held); }
int key_transition_take(void) {
  if (!ntrans) return -1;
  int t = trans[0]; memmove(trans, trans + 1, (size_t)--ntrans);
  return t;
}

static void key_put(int c) { if (win_wimp_mode) { ring_put(4, mouse_x, mouse_y, mouse_buttons, c); return; } if (nkeys < 256) keys[nkeys++] = c; }
int key_take(void) {
  if (!nkeys) return -1;
  int c = keys[0]; memmove(keys, keys + 1, sizeof(int) * (size_t)--nkeys);
  return c;
}
int key_held(int k) { return k >= 0 && k < 128 && held[k]; }

#ifdef __wasm__
#include <ossys/surface.h>
#include <ossys/wimp.h>

static ossys_handle win, wimp;
static int32_t surface;
static uint32_t win_id;
static int cw, ch;
static int32_t last_present;

/* The DOM's KeyboardEvent.code to RISC OS's internal key numbers (INKEY -(n+1)). */
static const struct { const char *code; uint8_t k; } keymap[] = {
  { "ShiftLeft", 3 }, { "ShiftRight", 6 }, { "ControlLeft", 4 }, { "ControlRight", 7 }, { "AltLeft", 5 }, { "AltRight", 8 },
  { "KeyQ", 16 }, { "Digit3", 17 }, { "Digit4", 18 }, { "Digit5", 19 }, { "F4", 20 }, { "Digit8", 21 }, { "F7", 22 },
  { "Minus", 23 }, { "Equal", 93 }, { "ArrowLeft", 25 }, { "Numpad6", 26 }, { "Numpad7", 27 }, { "F11", 28 }, { "F12", 29 },
  { "F10", 30 }, { "ScrollLock", 31 }, { "PrintScreen", 32 }, { "KeyW", 33 }, { "KeyE", 34 }, { "KeyT", 35 }, { "Digit7", 36 },
  { "KeyI", 37 }, { "Digit9", 38 }, { "Digit0", 39 }, { "ArrowDown", 41 }, { "Numpad8", 42 }, { "Numpad9", 43 }, { "Pause", 44 },
  { "Backquote", 45 }, { "Backspace", 47 }, { "Digit1", 48 }, { "Digit2", 49 }, { "KeyD", 50 }, { "KeyR", 51 }, { "Digit6", 52 },
  { "KeyU", 53 }, { "KeyO", 54 }, { "KeyP", 55 }, { "BracketLeft", 56 }, { "ArrowUp", 57 }, { "NumpadAdd", 58 },
  { "NumpadSubtract", 59 }, { "NumpadEnter", 60 }, { "Insert", 61 }, { "Home", 62 }, { "PageUp", 63 }, { "CapsLock", 64 },
  { "KeyA", 65 }, { "KeyX", 66 }, { "KeyF", 67 }, { "KeyY", 68 }, { "KeyJ", 69 }, { "KeyK", 70 }, { "Semicolon", 87 },
  { "Enter", 73 }, { "NumpadDivide", 74 }, { "NumpadDecimal", 76 }, { "NumLock", 77 }, { "PageDown", 78 }, { "Quote", 79 },
  { "KeyS", 81 }, { "KeyC", 82 }, { "KeyG", 83 }, { "KeyH", 84 }, { "KeyN", 85 }, { "KeyL", 86 }, { "BracketRight", 88 },
  { "Delete", 89 }, { "NumpadMultiply", 91 }, { "Tab", 96 }, { "KeyZ", 97 }, { "Space", 98 }, { "KeyV", 99 }, { "KeyB", 100 },
  { "KeyM", 101 }, { "Comma", 102 }, { "Period", 103 }, { "Slash", 104 }, { "End", 105 }, { "Numpad0", 106 }, { "Numpad1", 107 },
  { "Numpad3", 108 }, { "Escape", 112 }, { "F1", 113 }, { "F2", 114 }, { "F3", 115 }, { "F5", 116 }, { "F6", 117 }, { "F8", 118 },
  { "F9", 119 }, { "Backslash", 120 }, { "IntlBackslash", 120 }, { "ArrowRight", 121 }, { "Numpad4", 122 }, { "Numpad5", 123 },
  { "Numpad2", 124 }, { 0, 0 } };

static int internal_of(const char *code) {
  for (int i = 0; keymap[i].code; i++) if (!strcmp(keymap[i].code, code)) return keymap[i].k;
  return -1;
}

/* A key that types something RISC OS gives as a code of its own (the text keys come as text-input). For the Wimp
 * (wimp set) the function keys, the cursor keys, Copy, Insert and the page keys are &100 more, as the Wimp gives them
 * from the keyboard buffer's 0 and code, and Tab is one of them (&18A); in the buffer Tab is 9. */
static int special_key(const char *key, uint32_t mods, int wimp) {
  int shift = mods & 1, ctrl = (mods & 2) != 0, add = (shift ? 0x10 : 0) | (ctrl ? 0x20 : 0);
  static const struct { const char *k; int c, mod; } t[] = {
    { "Enter", 13, 0 }, { "Backspace", 8, 0 }, { "Tab", 9, 0 }, { "Escape", 27, 0 }, { "Delete", 127, 0 },
    { "Home", 30, 0 }, { "End", 0x8B, 1 }, { "Insert", 0xCD, 1 }, { "PageUp", 0x9F, 1 }, { "PageDown", 0x9E, 1 },
    { "ArrowLeft", 0x8C, 1 }, { "ArrowRight", 0x8D, 1 }, { "ArrowDown", 0x8E, 1 }, { "ArrowUp", 0x8F, 1 },
    { "F1", 0x81, 1 }, { "F2", 0x82, 1 }, { "F3", 0x83, 1 }, { "F4", 0x84, 1 }, { "F5", 0x85, 1 }, { "F6", 0x86, 1 },
    { "F7", 0x87, 1 }, { "F8", 0x88, 1 }, { "F9", 0x89, 1 }, { "F10", 0xCA, 1 }, { "F11", 0xCB, 1 }, { 0, 0, 0 } };
  if (wimp && !strcmp(key, "Tab")) return 0x18A + add;
  for (int i = 0; t[i].k; i++) if (!strcmp(t[i].k, key)) return t[i].mod ? (wimp ? 0x100 : 0) + t[i].c + add : t[i].c;
  /* Ctrl with a letter types a control code, and gives no text. */
  if (ctrl && !(mods & 4) && key[0] && !key[1] && ((key[0] >= 'a' && key[0] <= 'z') || (key[0] >= 'A' && key[0] <= 'Z') || key[0] == '@' || key[0] == '[' || key[0] == '\\' || key[0] == ']'))
    return key[0] & 31;
  return -1;
}

static void text_in(const char *s) {
  /* UTF-8 to Latin-1, as RISC OS's alphabet. */
  for (const unsigned char *p = (const unsigned char *)s; *p;) {
    unsigned c = *p++;
    if (c >= 0xC0 && c < 0xE0 && (*p & 0xC0) == 0x80) { c = ((c & 0x1F) << 6) | (*p++ & 0x3F); }
    else if (c >= 0xE0) { while ((*p & 0xC0) == 0x80) p++; c = '?'; }
    if (c < 256) key_put((int)c);
  }
}

static void pointer_at(int x, int y) {
  /* Canvas pixels from the top left to OS units from the screen's bottom left. */
  int ow = (cur_mode.xres << cur_mode.xeig), oh = (cur_mode.yres << cur_mode.yeig);
  mouse_x = cw ? (int)((int64_t)x * ow / cw) : 0;
  mouse_y = ch ? oh - 1 - (int)((int64_t)y * oh / ch) : 0;
  mouse_clamp(&mouse_x, &mouse_y);
}

static void buttons_from(uint32_t b, uint32_t mods) {
  /* (The page's 1 left, 2 middle, 4 right: Select, Menu and Adjust, as on RISC OS; Ctrl with the left is Adjust too.) */
  int sel = (b & 1) != 0, menu = (b & 2) != 0, adjust = (b & 4) != 0;
  int ctrl = (mods & 2) != 0;
  mouse_buttons = (sel && !ctrl ? 4 : 0) | (menu ? 2 : 0) | (adjust || (sel && ctrl) ? 1 : 0);
  held_set(9, (mouse_buttons & 4) != 0); held_set(10, (mouse_buttons & 2) != 0); held_set(11, (mouse_buttons & 1) != 0);
}

int win_suppressed;
void (*win_poll_hook)(void);

/* For a back end of its own (wimp_ossys.c): a key's RISC OS code (or -1), and the keys held, as here. */
int win_key_code(const char *key, uint32_t mods) { return special_key(key, mods, 1); }
void win_key_state(const char *code, uint32_t mods, int down) {
  int k = code ? internal_of(code) : -1;
  if (k >= 0) held_set(k, down);
  held[0] = (mods & 1) != 0; held[1] = (mods & 2) != 0; held[2] = (mods & 4) != 0;
  if (!code && !down) held_clear();
}

int win_open(int w, int h, const char *title) {
  if (win_suppressed) return -1;
  if (getenv("RISCOS_SCREEN") && !strcmp(getenv("RISCOS_SCREEN"), "none")) return -1;
  if (!wimp && ossys_lookup(OSSYS_DESKTOP_WIMP, &wimp) != 0) { wimp = 0; return -1; }
  ossys_desktop_error_t error;
  if (ossys_desktop_wimp_create_canvas(wimp, title, (uint32_t)w, (uint32_t)h, &win, &error) != 0) { win = 0; return -1; }
  ossys_desktop_window_id(win, &win_id);
  ossys_desktop_window_set_input(win, true, true);
  { bool fitted; ossys_desktop_window_set_fit(win, true, &fitted); }  /* the picture scales to the window */
  surface = ossys_surface_create(w, h, OSSYS_SURFACE_RGBX);
  if (surface <= 0 || ossys_surface_attach(win, surface) != 0) { ossys_desktop_window_close(win); win = 0; return -1; }
  cw = w; ch = h;
  ossys_desktop_window_focus(win);
  return 0;
}

int win_is_open(void) { return win != 0; }

void win_resize(int w, int h) {
  if (!win || (w == cw && h == ch)) return;
  int32_t old = surface;
  ossys_desktop_window_set_size(win, (uint32_t)w, (uint32_t)h);
  surface = ossys_surface_create(w, h, OSSYS_SURFACE_RGBX);
  if (surface > 0) ossys_surface_attach(win, surface);
  if (old > 0) ossys_surface_free(old);
  cw = w; ch = h;
}

void win_present(const uint32_t *rgbx, int stride, int x, int y, int w, int h) {
  if (!win || surface <= 0) return;
  ossys_rect_t r = { x, y, w, h };
  last_present = ossys_surface_present(surface, rgbx, stride, &r, 1);
}

int win_wait_frame(int ms) { return win && last_present > 0 ? ossys_surface_wait(surface, last_present, ms) : 1; }

void win_set_title(const char *title) { if (win) ossys_desktop_window_set_title(win, title); }

void win_close(void) { if (win) { ossys_desktop_window_close(win); win = 0; } }

void win_poll(int timeout_ms) {
  if (!win) { if (win_poll_hook) win_poll_hook(); return; }
  ossys_desktop_input_event_list_t list;
  ossys_desktop_error_t error;
  ossys_release();
  if (ossys_desktop_wimp_poll_input(wimp, timeout_ms, 64, &list, &error) != 0) return;
  for (uint32_t i = 0; i < list.len; i++) {
    const ossys_desktop_input_event_t *e = &list.items[i];
    const ossys_desktop_event_t *ev = &e->event;
    if (ev->target != win_id) continue;
    switch (ev->kind) {
      case OSSYS_DESKTOP_EVENT_KIND_KEY_DOWN: {
        int k = internal_of(e->code);
        if (k >= 0) held_set(k, 1);
        if (e->modifiers & 1) held[0] = 1;
        if (e->modifiers & 2) held[1] = 1;
        if (e->modifiers & 4) held[2] = 1;
        int c = special_key(e->key, e->modifiers, win_wimp_mode);
        if (c == 27 && escape_enabled && !win_wimp_mode) { escape_pending = 1; break; }
        if (c >= 0) key_put(c);
        break;
      }
      case OSSYS_DESKTOP_EVENT_KIND_KEY_UP: {
        int k = internal_of(e->code);
        if (k >= 0) held_set(k, 0);
        held[0] = (e->modifiers & 1) != 0; held[1] = (e->modifiers & 2) != 0; held[2] = (e->modifiers & 4) != 0;
        break;
      }
      case OSSYS_DESKTOP_EVENT_KIND_TEXT_INPUT: text_in(ev->text); break;
      case OSSYS_DESKTOP_EVENT_KIND_POINTER_MOVE: case OSSYS_DESKTOP_EVENT_KIND_POINTER_DOWN: case OSSYS_DESKTOP_EVENT_KIND_POINTER_UP:
      {
        int before = mouse_buttons;
        pointer_at(ev->x, ev->y); buttons_from(e->buttons, e->modifiers); mouse_time = monotonic_cs();
        if (win_wimp_mode) {
          if (mouse_buttons & ~before) ring_put(1, mouse_x, mouse_y, mouse_buttons & ~before, 0);
          else if (before & ~mouse_buttons) ring_put(2, mouse_x, mouse_y, before & ~mouse_buttons, 0);
          else ring_put(3, mouse_x, mouse_y, mouse_buttons, 0);
        }
        break;
      }
      case OSSYS_DESKTOP_EVENT_KIND_WINDOW_CLOSED:
        win = 0; win_closed = 1;
        /* Closing the screen ends the task, as switching a single-tasking machine off would. */
        vdu_end();
        exit(0);
      case OSSYS_DESKTOP_EVENT_KIND_FOCUS_OUT: held_clear(); break;
      default: break;
    }
  }
}

#else

int win_suppressed;
void (*win_poll_hook)(void);
int win_key_code(const char *key, uint32_t mods) { (void)key; (void)mods; return -1; }
void win_key_state(const char *code, uint32_t mods, int down) { (void)code; (void)mods; (void)down; }
int win_open(int w, int h, const char *title) { (void)w; (void)h; (void)title; return -1; }
int win_is_open(void) { return 0; }
void win_resize(int w, int h) { (void)w; (void)h; }
void win_present(const uint32_t *rgbx, int stride, int x, int y, int w, int h) { (void)rgbx; (void)stride; (void)x; (void)y; (void)w; (void)h; }
int win_wait_frame(int ms) { (void)ms; return 1; }
void win_set_title(const char *title) { (void)title; }
void win_close(void) {}
void win_poll(int timeout_ms) { (void)timeout_ms; (void)key_put; (void)ring_put; (void)held_clear; }

#endif
