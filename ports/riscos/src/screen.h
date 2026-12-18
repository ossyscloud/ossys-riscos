/* The screen: modes, the VDU's graphics, sprites, and the window the screen is shown in.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_SCREEN_H
#define RISCOS_SCREEN_H

#include "kernel.h"

/* Screen memory: one contiguous host block mapped at this guest address (below 64 MiB, for 26-bit code). */
#define SCREEN_BASE  0x31000000u
#define SCREEN_MAX   0x00F00000u   /* 15 MiB: 2560 by 1440 at 32 bits a pixel */
/* The kernel's own routines in guest memory that modules call (the horizontal line routine). */
#define VDU_ENTRY    (KPAGE + 0x400)

/* A mode: what OS_ReadModeVariable describes. */
typedef struct {
  int number;          /* the mode number, or -1 for one made from a selector */
  int xres, yres;      /* pixels */
  int log2bpp, xeig, yeig;
  uint32_t ncolour;    /* 1, 3, 15, 63 (the old 256-colour modes), 255, 65535, 0xFFFFFFFF */
  uint32_t flags;      /* ModeFlags */
} Mode;

/* Where drawing goes: the screen, or a sprite (or its mask) after OS_SpriteOp 60/61. */
typedef struct {
  uint32_t base;       /* guest address of the top row's first byte */
  int w, h;            /* pixels */
  int log2bpp, xeig, yeig;
  uint32_t linelen;    /* bytes a row */
  uint32_t ncolour;
  int is_screen;
  int is_mask;         /* a 1 bpp mask (new sprites): only 0 and 1 */
  uint32_t palette;    /* a sprite's palette (guest address, pairs of words) or 0 */
} Target;

extern Mode cur_mode;
extern Target tgt;
extern int screen_on;       /* the framebuffer exists (a MODE or graphics was used) */
extern int screen_direct;   /* the program has asked where screen memory is: present it all */

/* screen.c */
void screen_init(const char *resources);
void screen_activate(void);
int screen_wants(uint8_t code);                       /* this VDU code needs the screen */
void screen_control(uint8_t code, const uint8_t *q);  /* a VDU control code with its queued bytes */
void screen_char(uint8_t c);                          /* a printable character */
err_t swi_screen(uint32_t n);                         /* the OS_ SWIs of the screen */
err_t screen_osbyte(uint32_t a, uint32_t x, uint32_t y, int *handled);
err_t screen_osword(uint32_t a, uint32_t b, int *handled);
err_t mode_from_spec(uint32_t spec, Mode *m);         /* a mode number, or a selector's address */
err_t mode_variable(uint32_t spec, uint32_t var, uint32_t *out);
void screen_damage(int x0, int y0, int x1, int y1);   /* screen pixels, inclusive, from the top row */
void screen_present(int force);
uint32_t screen_area_size(void);                      /* the screen's dynamic area (2): its size */
uint32_t screen_area_min(void);                       /* the least it may shrink to: one bank of the mode */
void screen_area_set(uint32_t size);
int screen_place(uint32_t a);                         /* an address of the screen's: 0 none yet, 1 in its area, 2 past it */
uint8_t *screen_reach(uint32_t a);                    /* its memory grown to hold a: a's page */
uint32_t palette_rgb(uint32_t pixel);                 /* the screen's colour of a pixel value, as &BBGGRR00 */
uint32_t default_palette_rgb(int log2bpp, uint32_t pixel);
/* icons.c: RGBA pixels as a PNG file (0, or -1); the --sprites and --boot modes, outside the machine. */
int png_write(const char *path, const uint8_t *rgba, int w, int h);
int icons_main(int argc, char **argv);
/* A sprite file's bytes as <dir>/<prefix><name>.png, each sprite (how many); a finer file's (Sprites11) pictures kept
 * beside those there as their @2x companions. */
int sprite_file_to_pngs(const uint8_t *b, size_t n, const char *dir, const char *prefix);
void sprite_companions(const char *file, const char *dir);
uint32_t rgb_to_pixel(const Target *t, uint32_t bbggrr00);  /* nearest pixel value for a colour */
uint32_t pget(const Target *t, int x, int row);
void pset(const Target *t, int x, int row, uint32_t v);
void target_screen(void);                             /* drawing goes to the screen again */
void screen_set_target(const Target *t, uint32_t save); /* drawing goes to a sprite: its state from a save area, or the defaults */
void vdu_save_to(uint32_t save);                      /* a sprite's state into its save area, as output leaves it */
void plot(int code, int x, int y);                    /* OS_Plot, OS units */
void screen_end(void);                                /* at exit: keep the picture up until the user closes it */
void screen_text_flush(void);
const uint8_t *screen_glyph(uint8_t c);              /* the system font's eight rows of a character */

void vdu_cursor(int *x, int *y);                      /* the graphics cursor, OS units, the origin applied */
void vdu_origin(int *x, int *y);
void vdu_last_two(int *x0, int *y0, int *x1, int *y1); /* the two points before the newest... the newest two */
void vdu_gwindow(int *x0, int *y0, int *x1, int *y1);  /* the graphics window, pixels */
void vdu_changed(int x0, int y0, int x1, int y1);      /* plotted there (pixels, y up): OS_ChangedBox's box grows */
void vdu_set_gwindow(int x0, int y0, int x1, int y1, int ox, int oy);  /* it and the origin set again as read */
uint32_t vdu_fg(void);                                 /* the graphics foreground's pixel value */
void screen_entry(void);
#define VIDC20_BASE 0x03400000u                         /* where a Risc PC's VIDC20 is (OS_Memory 9), 1 MiB */
void vidc20_write(uint32_t v);                        /* a word stored there: the palette's registers */
err_t save_block_typed(const char *name, uint32_t type, uint32_t start, uint32_t end);
err_t wimp_read_pix_trans(void);

/* sprites.c */
err_t swi_spriteop(void);
uint32_t sprite_area_size(void);                      /* the system sprite area, dynamic area 3 */
uint32_t sprite_area_used(void);
void sprite_area_set(uint32_t size);
void sprites_init(void);
uint32_t sprite_selected(void);
err_t sprite_plot_at(uint32_t area, uint32_t sprite, int x, int y, int action, uint32_t trans, uint32_t factors, int masked_only);
err_t sprite_save_screen(const char *name);
err_t sprite_load_screen(const char *name);
void sprite_table_made(uint32_t table, uint32_t dest_mode);   /* ColourTrans made a table of bytes for that mode (-1 the current output) */

/* window.c: the OSSys window and its input. */
int win_open(int w, int h, const char *title);         /* 0, or -1 when there is no desktop */
int win_is_open(void);
void win_resize(int w, int h);
void win_present(const uint32_t *rgbx, int stride, int x, int y, int w, int h);
int win_wait_frame(int ms);
void win_poll(int timeout_ms);                          /* takes input events into the buffers below */
void win_set_title(const char *title);
void win_close(void);
typedef struct { int kind, x, y, buttons, key; } WinInput;   /* 1 press, 2 release, 3 move, 4 key */
extern int win_wimp_mode;
extern int win_suppressed;                               /* no window of its own: a back end shows the screen */
extern int screen_taken;                                 /* a Wimp task has the screen to itself, in a window of its own */
extern int screen_wimp_selecting;                        /* the Wimp is selecting its own mode */
void screen_give_back(void);                             /* the screen the Wimp's again, if a task had taken it */
extern void (*win_poll_hook)(void);                      /* then win_poll (OS_Mouse, INKEY) asks the back end for input */
int win_key_code(const char *key, uint32_t mods);       /* a key as the Wimp codes it (&18C for Left), or -1 (text comes as text) */
void win_key_state(const char *code, uint32_t mods, int down);  /* keys held (code null and up: none) */
int win_input(WinInput *e);                              /* raw input for a Wimp task's screen, or 0 */
int key_take(void);                                     /* a key from the window's buffer, or -1 */
int key_held(int internal);                             /* an internal key number (INKEY -n is n-1) */
extern int key_transitions_wanted;                      /* keep each key's going down and up, */
int key_transition_take(void);                          /* given here, oldest first: an internal number, bit 7 down; or -1 */
extern int mouse_x, mouse_y, mouse_buttons;             /* OS units from the screen's bottom left; 4 select, 2 menu, 1 adjust */
extern uint32_t mouse_time;
void mouse_bound(int x0, int y0, int x1, int y1);       /* the pointer kept within a box (OS units, inclusive; the */
void mouse_unbound(void);                               /* screen's is none) */
int mouse_bounded(void);
int mouse_clamp(int *x, int *y);                        /* a position brought into the box: whether it moved */
extern int win_closed;

#endif
