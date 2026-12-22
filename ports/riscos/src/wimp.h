/* The Wimp of the personality, inside: the Wimp proper (wimp.c), kept by the personality whatever shows its windows;
 * the drawing it does into a window's pixels (wimp_draw.c: icons, validation strings, borders, the caret); the back
 * ends that show windows and bring input (wimp_record.c: none, a log and a script, for tests; wimp_screen.c: every
 * window of the task in one OSSys window, with a frame and an icon bar of our own; wimp_ossys.c: each window an OSSys
 * window, OSSys's menus and icon bar); and the channel between tasks, each its own process (wimp_tasks.c).
 *
 * Drawing. Every window of a task is drawn, as RISC OS draws it, into one framebuffer at the window's place on the
 * "screen" (the R2 screen, a 16-million-colour mode the size of the desktop), so the VDU, FontManager, Draw and
 * SpriteExtend run unchanged. A back end that shows each window on its own (wimp_ossys.c: an OSSys canvas a window) copies
 * the window's visible area out of the framebuffer at present() and puts it back in at fetch() before the window is
 * drawn again, so other windows drawn at the same place in between do not matter.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_WIMP_H
#define RISCOS_WIMP_H

#include "kernel.h"
#include "screen.h"

#define MAXWIN 64
#define MAXICON 256
#define MAXBAR 64
#define MAXINVAL 24

typedef struct { int32_t x0, y0, x1, y1; } Box;   /* OS units on the screen, x1 and y1 exclusive */

typedef struct {
  int used, open;
  uint32_t handle;
  uint8_t def[88];                   /* the window block: visible, scroll, behind, flags, colours, extent, ... */
  uint8_t icons[MAXICON][32];
  int nicons;
  Box inval[MAXINVAL]; int ninval;   /* what is to be redrawn, screen OS units */
  int as_menu;                       /* opened by Wimp_CreateMenu or CreateSubMenu: closes with the menu tree */
  int held;                          /* moved by the desktop: redrawn once the task has had the Open_Window_Request
                                        (1), and a poll since (2), as RISC OS's order is: open, then redraw */
  int32_t desk[4];                   /* the visible area the desktop last gave it (moved or sized by the user there) */
  int nest_in;                       /* a nested window: its parent's index + 1 (0: none) */
  uint32_t nest_flags;               /* and how its edges and scroll offsets follow the parent's (Wimp_OpenWindow's R4) */
  int nest_hidden;                   /* open within a parent that is closed: not shown, until the parent opens */
  int nest_order;                    /* such a window's place among its parent's children (the lower, the nearer the top) */
} Win;

extern Win wins[MAXWIN];
extern int nwins;
extern int stack[MAXWIN], nstack;    /* open windows, the top first */

/* Window block fields. */
static inline int32_t rdw(const uint8_t *b, int o) { int32_t v; __builtin_memcpy(&v, b + o, 4); return v; }
static inline void wrw(uint8_t *b, int o, uint32_t v) { __builtin_memcpy(b + o, &v, 4); }
static inline Box win_visible(const Win *w) { return (Box){ rdw(w->def, 0), rdw(w->def, 4), rdw(w->def, 8), rdw(w->def, 12) }; }
static inline int32_t win_wx(const Win *w) { return rdw(w->def, 0) - rdw(w->def, 16); }   /* work area x 0 on the screen */
static inline int32_t win_wy(const Win *w) { return rdw(w->def, 12) - rdw(w->def, 20); }  /* work area y 0 on the screen */
static inline uint32_t win_flags(const Win *w) { return (uint32_t)rdw(w->def, 28); }

/* Boxes. */
static inline int box_empty(const Box *b) { return b->x0 >= b->x1 || b->y0 >= b->y1; }
static inline Box box_and(Box a, Box b) {
  Box r = { a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1 };
  return r;
}
int box_minus(Box a, Box b, Box out[4]);           /* a less b: up to four pieces */

/* Input and requests from a back end, in screen OS units. */
enum {
  BE_NONE, BE_PRESS, BE_RELEASE, BE_MOVE, BE_KEY, BE_OPEN, BE_CLOSE, BE_MENU, BE_MENU_WARN, BE_MENU_GONE,
  BE_DRAG_END, BE_ICONBAR, BE_SCROLL, BE_FOCUS_OUT, BE_QUIT,
};
typedef struct {
  int kind;
  int win;                 /* a window's index, -1 none */
  int32_t x, y;            /* the pointer */
  int buttons;             /* 4 select, 2 menu, 1 adjust (Ctrl with select) */
  int icon;                /* an icon-bar icon (BE_ICONBAR) */
  int key;                 /* a RISC OS key code (BE_KEY) */
  int32_t geom[7];         /* BE_OPEN: visible x0, y0, x1, y1, scroll x, y, behind; BE_SCROLL: + x, y step */
  Box box;                 /* BE_DRAG_END: where the box ended */
  int path[16]; int npath; /* BE_MENU, BE_MENU_WARN: the indices of the entries */
  uint32_t sub;            /* BE_MENU_WARN: the submenu or window */
} BeEvent;

/* What the pointer is over, for Wimp_GetPointerInfo. */
typedef struct { int32_t x, y; int buttons; uint32_t window; int32_t icon; } PointerInfo;

/* A back end. The real one (wimp_ossys.c) maps these onto ossys:desktop:
 *   opened     the window's visible area, scroll offsets, extent, flags (its furniture) and place in the stack,
 *              as Wimp_OpenWindow gives them: create-canvas, set-position, set-size, set-scroll-area (1), the
 *              furniture and limits (2), lower and behind (8); first is set the first time
 *   closed     close
 *   retitle    set-title
 *   fetch      before drawing into a window: the framebuffer under its visible area holds its picture
 *   present    what was drawn into a box of a window is to be shown (the surface's present)
 *   flush      at Wimp_Poll: show what is waiting
 *   poll       input in, waiting up to timeout_ms (raw pointer and keys, furniture's requests: moved, resized, scrolled (1, 2), closed;
 *              menu choices and warnings (3); icon-bar clicks with Ctrl as adjust (9)); 0 when none
 *   menu       a RISC OS menu tree shown at a place (3), or closed (tree 0)
 *   submenu    the answer to a menu warning: a submenu or a window, shown where the warning was (3, 4)
 *   iconbar    an icon-bar icon added, changed or taken away
 *   pointer    where the pointer is and whose window is under it (5)
 *   drag       a drag of a box or a sprite started by the task (Wimp_DragBox, DragASprite), ending as BE_DRAG_END;
 *              a drag out of the window is addition 6
 *   focus      the task asks for the keyboard (Wimp_SetCaretPosition), granted as OSSys's rule says
 * Messages between tasks (addition 7) are not the back end's: they go through the channel (wimp_tasks.c). */
typedef struct {
  const char *name;
  int shared_screen;      /* windows share one screen and hide each other: redraws are clipped to what shows */
  int (*start)(void);
  void (*opened)(int w, int first);
  void (*closed)(int w);
  void (*retitle)(int w);
  void (*fetch)(int w);
  void (*present)(int w, const Box *b);
  void (*flush)(void);
  int (*poll)(int timeout_ms, BeEvent *e);
  void (*menu)(uint32_t tree, int32_t x, int32_t y);
  void (*submenu)(uint32_t sub, int32_t x, int32_t y);
  void (*iconbar)(int icon, int op);
  void (*pointer)(PointerInfo *p);
  void (*drag)(int type, const Box *box, const Box *bounds);
  void (*focus)(int w);
  int (*overlays)(Box *out, int max);   /* boxes nothing of a window may be drawn over (menus, the icon bar) */
  /* A message for a window that is no RISC OS task's (deliver: 1 if taken), Wimp_ReportError (the button chosen: 1 OK,
   * 2 Cancel, 3 on the extra ones), and the hourglass (busy). */
  int (*deliver)(uint32_t reason, uint8_t *msg, int size, uint32_t to, int32_t icon);
  uint32_t (*report)(uint32_t error, uint32_t flags, const char *title, uint32_t extra);
  void (*busy)(int on);
  /* The pointer as a picture (red, green, blue, alpha; its hot spot at hx, hy), or the task's own again (rgba 0). */
  void (*shape)(const uint8_t *rgba, int w, int h, int hx, int hy);
  /* Wimp_TransferBlock to the back end's stand-in task (a RAM transfer into another OSSys program): 0 if taken. */
  int (*transfer)(uint32_t dest, const uint8_t *data, uint32_t n);
} WimpBackend;
#define WIMP_BACKEND_TASK 0x7F010001u   /* the task handle the back end's stand-in answers as */

extern const WimpBackend wimp_record_backend, wimp_screen_backend, wimp_ossys_backend;
/* OSSys's windows: a task has given Wimp_Initialise its name (wimp_ossys.c: a text editor claims text files). */
void wimp_ossys_initialised(void);
extern const WimpBackend *be;

/* The core, for the back ends and the channel (wimp.c). */
extern int wimp_inited;
extern uint32_t task_handle;
extern char task_name[64];
extern uint8_t baricons[MAXBAR][36];  /* the position word, then the icon block */
extern int nbaricons;
extern uint32_t menu_tree;            /* the menu shown, or 0 */
int wimp_autoscrolling(void);         /* Wimp_AutoScroll is on: the pointer is over no window for Pointer_Entering/Leaving */
extern int menu_win;                  /* a dialogue box opened as a menu */
extern uint32_t pool, rompool;        /* the Wimp's sprite pool, and RISC OS 5's own sprites */
extern const uint32_t wimp_palette[16];
void wlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint32_t wimp_handle_of(int i);
int wimp_by_handle(uint32_t h);
void wimp_invalidate(int i, Box b);   /* a window's part to redraw, screen OS units */
void wimp_expose(Box b);              /* a part of the screen uncovered: what lies under it is redrawn */
void wimp_push(uint32_t reason, const void *block, int n);
int wimp_take_message(uint32_t *reason, uint8_t block[256]);  /* the first message waiting taken off the queue; 0 if none */
int wimp_queue_room(void);            /* events the queue can still take */
void wimp_key(int code);              /* a key to the caret's owner (writable icons edited here) */
void wimp_message(uint32_t reason, uint32_t action, const uint32_t *words, int n, uint32_t sender);
void wimp_input(const BeEvent *e);    /* raw input from a back end turned into the Wimp's events */
int wimp_which_icon(int i, int32_t x, int32_t y);
int wimp_window_at(int32_t x, int32_t y);  /* the top open window whose outline holds the point, or -1 */
Box wimp_outline(int i);
int wimp_pieces(int i, const Box *from, int nfrom, Box *out, int max);  /* what shows of boxes of a window */              /* the visible area with the furniture the window's flags ask for */
void wimp_close_menus(void);
void wimp_close_menus_window_only(void);           /* the dialogue box a menu opened, the tree kept */
void wimp_open_menu_window(int i, int32_t x, int32_t y);  /* a dialogue box as a menu */
void ensure_screen(void);
extern int wimp_scr_w, wimp_scr_h;     /* the screen's pixels, before ensure_screen opens it */
void wimp_reopen(int i, const int32_t g[7]);  /* moved, sized or scrolled by the back end: taken, then told the task */
void wimp_stack_top(int i);           /* brought to the front by the user */
int wimp_top(void);                   /* the window at the top of the stack, its nested windows aside (-1: none) */
int wimp_above(int i);                /* the window just above i among its parent's (or the top level's), -1 none */
void wimp_set_caret(int i, int icon, int32_t x, int32_t y, int32_t h, int32_t index);  /* with Lose_ and Gain_Caret */

/* Drawing into the framebuffer (wimp_draw.c), clipped to a box. */
extern Box clip;
void draw_fill(Box b, uint32_t rgb);                 /* rgb as &BBGGRR00 */
void draw_frame(Box b, uint32_t rgb, int width);
void draw_slab(Box b, int in, uint32_t face);        /* a 3D border, raised or sunk */
void draw_text(int32_t x, int32_t y, const char *s, int n, uint32_t rgb);  /* the system font, 16 by 32, x, y its bottom left */
int icon_shown_text(const uint8_t *ic, char *buf, int size);      /* (wimp_draw.c) the text as shown, D hiding it */
int32_t icon_text_left(const uint8_t *ic, int32_t x0, int32_t x1, int32_t tw);   /* where a line tw wide starts */
uint32_t wimp_font(void);                                         /* the desktop font's handle, 0 for the system font */
int32_t text_width(const char *s, int n);                         /* OS units, in the desktop font */
int text_index_at(const char *s, int n, int32_t dx);              /* the boundary nearest dx from the start */
void draw_text_font(int32_t x, int32_t y, const char *s, int n, uint32_t rgb, uint32_t bg);  /* in the desktop font, as draw_text */
void draw_text_sprite(int32_t x, int32_t y, const char *s, int n, uint32_t rgb);  /* the same into the sprite output goes to */
int draw_sprite(const char *name, int32_t x, int32_t y, int half, uint32_t *w, uint32_t *h);  /* from the pools; 0 if found */
int sprite_size(const char *name, uint32_t *w, uint32_t *h);   /* OS units; 0 if found */
uint32_t sprite_address(const char *name);                    /* a sprite of the pools, its header; 0 if none */
int wimp_pool_has(const char *name);                            /* the Wimp's pools have the sprite (wimp.c) */
int sprite_size_in(const char *name, uint32_t area, uint32_t *w, uint32_t *h);   /* in an area of the task's (0: the pools) */
int draw_sprite_in(const char *name, uint32_t area, int32_t x, int32_t y, uint32_t *w, uint32_t *h);
void draw_icon(const Win *win, int k, const uint8_t *ic, int32_t ox, int32_t oy);  /* at work area origin ox, oy */
void draw_copy(Box src, int32_t dx, int32_t dy);   /* moves pixels within the framebuffer */
void draw_damage(Box b);                          /* what was drawn directly is to be shown */
void draw_gwindow(Box b);                         /* the VDU's graphics window set to a box (origin 0) */
uint32_t wimp_rgb(int colour);                    /* a Wimp colour, &BBGGRR00 */
void draw_caret(void);               /* the caret by EOR: on when off, off when on */
extern int caret_shown;
void caret_hide(void);
void caret_show(void);
extern int caret_win, caret_icon, caret_x, caret_y, caret_h, caret_index;
const char *icon_validation(const uint8_t *ic, char *buf, int size);  /* "" when none */
int icon_text_of(const uint8_t *ic, char *buf, int size);               /* the text, without its terminator */
int valid_command(const char *v, char cmd, char *out, int size);         /* a command's argument from a validation string */

/* The recording back end's script (wimp_record.c). */
int script_active(void);
int script_step(void);               /* the next line into the queue; 0 when the script has ended */
void script_delivered(uint32_t action);  /* a message given to the task (for the script's wait) */
void screen_inject(int32_t x, int32_t y, int buttons);  /* a press and release through the single-screen back end */
void screen_inject_one(int kind, int32_t x, int32_t y, int buttons);  /* 1 a press, 2 a release, 3 a move (buttons held) */

/* The channel between tasks (wimp_tasks.c). */
int tasks_join(void);                 /* at Wimp_Initialise: 1 if other tasks can be reached */
void tasks_leave(void);
int tasks_slot(void);                 /* this task's slot, 0xF when alone */
int tasks_owner(uint32_t window_or_task); /* the slot a handle belongs to, or -1 */
int tasks_send(int slot, uint32_t reason, const uint8_t *block, int size, uint32_t to, int32_t icon, const int *route, int nroute);
int tasks_broadcast(uint32_t reason, const uint8_t *block, int size);
int tasks_alive(int slot);
extern int tasks_want_receipt;          /* set while sending a message whose receipt is wanted */
int tasks_unanswered(void);             /* those messages not yet taken by the task they went to */
void tasks_dequeued(const uint8_t *block); /* a message taken from the queue: its receipt, if one is wanted */             /* whether the task in a slot is still there */
int tasks_receive(int timeout_ms);    /* frames waiting into the queue; the number taken */
void tasks_check_acks(void);          /* recorded messages not acknowledged since the last poll: passed on or bounced */
void tasks_delivered(const uint8_t *block, uint32_t reason);  /* a message given to the task */
void tasks_acked(uint32_t your_ref);
int tasks_transfer(uint32_t to_task, uint32_t dest, const uint8_t *data, uint32_t n);  /* Wimp_TransferBlock to another task */
void tasks_publish(void);             /* this task's open windows, for others' pointer (a recording back end's drag) */
int tasks_find_window(int slot, int nth, uint32_t *handle, Box *visible);  /* another task's open windows */
int tasks_list(uint32_t *handles, char names[][32], int max);
uint32_t tasks_window_at(int32_t x, int32_t y);  /* another task's open window under a point, or 0 */
uint32_t tasks_start(const char *command, int *started);  /* Wimp_StartTask: another riscos process; its task handle once it has polled */
void tasks_first_poll(uint32_t handle);
int tasks_offer_open(const char *host);      /* riscos -open: a running task opens the file (DataOpen, or its run action); 1 if one did */
void tasks_run_queued(void);                 /* in Wimp_Poll: what *Filer_Run asked for */
void tasks_run_asked(void);                  /* in Wimp_Poll: a run action another process asked of this one */

#endif
