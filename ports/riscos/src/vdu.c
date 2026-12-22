/* The text VDU onto OSSys's terminal (the screen proper is screen.c), and the keyboard from it: OS_WriteC and
 * its relatives with the VDU queue, OS_ReadC, OS_ReadLine, Escape.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "screen.h"
#include <time.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static char obuf[4096]; static int olen;
static int is_tty_in, is_tty_out, raw;
static struct termios saved;
static int col;                     /* the text cursor's column, as far as we know it */
static int last;                    /* the last byte sent */
static int disabled;                /* VDU 21 */
static uint8_t queue[16]; static int qwant, qhave;

/* OS_Byte 218: the bytes the VDU queue still wants, as RISC OS keeps them, negated in a byte (0 when it is empty); a
 * program that passes on VDU output (a task window's) reads it to tell a control code from a parameter. Written 0, the
 * queue is emptied. */
uint32_t vdu_queue_byte(uint32_t x, uint32_t y) {
  uint32_t old = qwant ? (uint32_t)(-(qwant - qhave)) & 0xFF : 0, now = ((old & y) ^ x) & 0xFF;
  if (now == 0) qwant = 0;
  else if (now != old) { qwant = 256 - (int)now; qhave = 0; if (qwant > 15) qwant = 15; }
  return old;
}

static void out_bytes(const char *s, int n) {
  for (int i = 0; i < n; i++) { if (olen == sizeof obuf) vdu_flush(); obuf[olen++] = s[i]; }
}
static void out_str(const char *s) { out_bytes(s, (int)strlen(s)); }

void vdu_flush(void) {
  int o = 0;
  while (o < olen) { ssize_t n = write(1, obuf + o, (size_t)(olen - o)); if (n <= 0) { if (errno == EINTR) continue; break; } o += (int)n; }
  olen = 0;
}

static void on_sigint(int sig) { (void)sig; escape_pending = 1; }

void vdu_init(void) {
  is_tty_in = isatty(0); is_tty_out = isatty(1);
  if (is_tty_in) {
    struct termios t;
    if (!tcgetattr(0, &saved)) {
      t = saved; t.c_lflag &= ~(tcflag_t)(ICANON | ECHO); t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
      if (!tcsetattr(0, TCSANOW, &t)) raw = 1;
    }
  }
  struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_sigint; sigaction(SIGINT, &sa, 0);
}
void vdu_end(void) {
  vdu_flush();
  if (raw) tcsetattr(0, TCSANOW, &saved);
}

int vdu_cols(void) { struct winsize w; if (is_tty_out && !ioctl(1, TIOCGWINSZ, &w) && w.ws_col) return w.ws_col; return 80; }
int vdu_rows(void) { struct winsize w; if (is_tty_out && !ioctl(1, TIOCGWINSZ, &w) && w.ws_row) return w.ws_row; return 32; }
void vdu_pos(int *x, int *y) { *x = col; *y = 0; }


static const int ansi[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };   /* RISC OS's first eight colours are ANSI's order */

static void control(uint8_t c) {
  char b[32];
  switch (c) {
    case 8: if (col > 0) col--; out_str("\b"); break;
    case 9: col++; out_str("\x1b[C"); break;
    case 10: out_str("\n"); break;
    case 11: out_str("\x1b[A"); break;
    case 12: case 16: out_str("\x1b[2J\x1b[H"); col = 0; break;
    case 13: if (last != '\n') out_str("\r"); col = 0; break;
    case 17: {
      int n = queue[0];
      if (n & 0x80) snprintf(b, sizeof b, "\x1b[%dm", 40 + ansi[n & 7]);
      else snprintf(b, sizeof b, "\x1b[%dm", (n & 8 ? 90 : 30) + ansi[n & 7]);
      out_str(b); break;
    }
    case 20: out_str("\x1b[0m"); break;
    case 21: disabled = 1; break;
    case 22: out_str("\x1b[0m\x1b[2J\x1b[H"); col = 0; break;
    case 23: if (queue[0] == 1) out_str(queue[1] ? "\x1b[?25h" : "\x1b[?25l"); break;
    case 26: break;
    case 30: out_str("\x1b[H"); col = 0; break;
    case 31: snprintf(b, sizeof b, "\x1b[%d;%dH", queue[1] + 1, queue[0] + 1); out_str(b); col = queue[0]; break;
    case 127: if (col > 0) col--; out_str("\b \b"); break;
    default: break;
  }
  last = c == 10 ? '\n' : c;
}

static const uint8_t qlen[32] = { 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 5, 0, 0, 1, 9, 8, 5, 0, 0, 4, 4, 0, 2 };

/* A control code goes to the screen's state always, and to the terminal unless a window shows the screen. */
/* VDU 7: the bell, as RISC OS's kernel makes it: SOUND on the bell's channel (1), amplitude -13, pitch 100, for six
 * twentieths of a second, through the sound system; where there is none (no modules), the terminal's bell. */
static void bell(void) {
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs); uint32_t flags = cpu.cpsr & 0xF0000000u;
  cpu.r[0] = 0xFFF30001u; cpu.r[1] = 0x00060064u;
  err_t e = modules_dir[0] ? swi_call(0x60186u) : 1;              /* XSound_ControlPacked */
  memcpy(cpu.r, regs, sizeof regs); arm_set_flags(&cpu, flags);
  if (e && !(screen_on && (win_is_open() || win_wimp_mode)) && tgt.is_screen) out_str("\a");
}

static void dispatch(uint8_t code) {
  if (code == 7) { bell(); return; }
  screen_control(code, queue);
  if (!(screen_on && (win_is_open() || win_wimp_mode)) && tgt.is_screen) control(code);
}

static void wrch_own(uint8_t c);

/* While a printer driver is on and claims WrchV, each character goes through the vector to it (OS_WriteC's default,
 * the VDU below, at the chain's end), as RISC OS sends it whenever WrchV is claimed; the caller's registers are kept.
 * A character a claimant writes itself goes to the VDU. An error a claimant gives back is kept for OS_WriteC's caller. */
static int in_wrchv;
err_t wrchv_err;
static err_t wrch_default(void *a) { (void)a; wrch_own((uint8_t)cpu.r[0]); return 0; }
void vdu_wrch(uint8_t c) {
  if (printer_on && !in_wrchv && vector_has_claimants(3)) {
    uint32_t r[13], v = cpu.cpsr & PSR_V; memcpy(r, cpu.r, sizeof r);
    cpu.r[0] = c; in_wrchv = 1;
    call_vector_through(3, wrch_default, 0);
    in_wrchv = 0;
    if ((cpu.cpsr & PSR_V) && !wrchv_err) wrchv_err = cpu.r[0];
    memcpy(cpu.r, r, sizeof r); cpu.cpsr = (cpu.cpsr & ~PSR_V) | v;
    return;
  }
  wrch_own(c);
}

static void wrch_own(uint8_t c) {
  if (taskwin_on) { taskwin_out(c); return; }   /* (a task window's: to the task showing it) */
  if (qwant) {
    queue[qhave++] = c;
    if (qhave == qwant) { uint8_t code = queue[15]; qwant = 0; if (!disabled) dispatch(code); }
    return;
  }
  if (disabled) { if (c == 6) disabled = 0; else if (c < 32 && qlen[c]) { qwant = qlen[c]; qhave = 0; queue[15] = c; } return; }
  if (c < 32 || c == 127) {
    if (c < 32 && qlen[c]) { qwant = qlen[c]; qhave = 0; queue[15] = c; return; }
    dispatch(c); return;
  }
  if (screen_on || !tgt.is_screen) { screen_char(c); if (win_is_open() || win_wimp_mode || !tgt.is_screen) return; }
  /* Latin-1 to UTF-8 for the terminal. */
  if (c >= 0x80) { char u[2] = { (char)(0xC0 | (c >> 6)), (char)(0x80 | (c & 0x3F)) }; out_bytes(u, 2); }
  else { char ch = (char)c; out_bytes(&ch, 1); }
  col++; last = c;
}

/* ------------------------------------------------------------------------------------------------ input */

static int pending_in[8], npending;

double vdu_waited;            /* seconds spent waiting for input (RISCOS_STATS leaves it out) */

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

static int read_byte_wait(int timeout_cs);
static int read_byte(int timeout_cs) {
  double t0 = now_s();
  int c = read_byte_wait(timeout_cs);
  vdu_waited += now_s() - t0;
  return c;
}

static int from_window;          /* the last key came from the screen's window, already as RISC OS gives it */
/* Whether what is typed is echoed by the reader: at a terminal's prompt, and in a task window (whose task shows only
 * what the program writes). */
static int vdu_echoes(void) { return is_tty_in || taskwin_on; }

static int read_byte_wait(int timeout_cs) {
  from_window = 0;
  if (npending) { int c = pending_in[0]; memmove(pending_in, pending_in + 1, sizeof(int) * (size_t)--npending); return c; }
  if (taskwin_on) return taskwin_in(timeout_cs);
  vdu_flush();
  if (win_is_open()) {
    /* The window's keys, and the terminal's too: whichever comes first. */
    double end = timeout_cs == INT_MAX ? 0 : now_s() + timeout_cs / 100.0;
    for (;;) {
      if (escape_pending) return -2;
      int k = key_take();
      if (k >= 0) { from_window = 1; return k; }
      screen_present(1);
      if (sound_live) sound_pump(1);
      win_poll(sound_live ? sound_wait_ms() : 20);
      k = key_take();
      if (k >= 0) { from_window = 1; return k; }
      if (escape_pending) return -2;
      struct pollfd p = { 0, POLLIN, 0 };
      if (poll(&p, 1, 0) > 0) break;
      if (timeout_cs != INT_MAX && now_s() >= end) return -1;
      if (!win_is_open()) break;
    }
  }
  double end = timeout_cs == INT_MAX ? 0 : now_s() + timeout_cs / 100.0;
  for (;;) {
    if (escape_pending) return -2;
    struct pollfd p = { 0, POLLIN, 0 };
    /* (While sound is made, no longer than until the next fill is due.) */
    if (sound_live) sound_pump(1);
    int ms = timeout_cs == INT_MAX ? 200 : (int)((end - now_s()) * 1000);
    if (ms < 0) ms = 0;
    if (sound_live && ms > sound_wait_ms()) ms = sound_wait_ms();
    int r = poll(&p, 1, ms);
    if (r < 0) { if (errno == EINTR) continue; return -3; }
    if (r == 0) { if (timeout_cs == INT_MAX || now_s() < end) continue; return -1; }
    unsigned char c; ssize_t n = read(0, &c, 1);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -3;
    return c;
  }
}

/* One key, as RISC OS gives it: Latin-1, the cursor keys as &8C to &8F, Escape as 27 (escape pending). */
int vdu_rdch(int timeout_cs) {
  int c = read_byte(timeout_cs);
  if (c == -2) { escape_pending = 0; return 27; }
  if (c == -3) {
    /* End of input: nothing more will come, so end as the program would on its exit. */
    vdu_end();
    const char *rc = vars_get("Sys$ReturnCode", 0);
    exit(rc ? atoi(rc) : 0);
  }
  if (c < 0) return c;
  if (from_window) return c;
  if (c == 27 && is_tty_in) {
    int d = read_byte(2);
    if (d == '[' || d == 'O') {
      int e = read_byte(2);
      switch (e) { case 'A': return 0x8F; case 'B': return 0x8E; case 'C': return 0x8D; case 'D': return 0x8C; case 'H': return 0x1E; case 'F': return 0x8B; }
      if (e >= '0' && e <= '9') { int f = read_byte(2); if (e == '3' && f == '~') return 0x7F; return 0; }
      return 0;
    }
    if (d >= 0) pending_in[npending++] = d;
    return 27;
  }
  if (c >= 0xC0 && c < 0xE0) { int d = read_byte(10); if (d >= 0x80) { int v = ((c & 0x1F) << 6) | (d & 0x3F); if (v < 256) return v; return '?'; } }
  if (c == '\n' && !is_tty_in) return 13;
  return c;
}

static err_t read_line(uint32_t buf, uint32_t max, uint32_t lo, uint32_t hi, uint32_t flags, uint32_t echo_char) {
  uint32_t len = 0;
  int is_tty_in = vdu_echoes();
  for (;;) {
    int c = vdu_rdch(INT_MAX);
    if (c == 27 && escape_enabled) {
      cpu.r[1] = len; cpu.cpsr |= PSR_C;
      kernel_note_escape();
      return 0;
    }
    if (c == 13 || c == 10) {
      mem_wr8(buf + len, 13);
      if (is_tty_in) { vdu_wrch(10); vdu_wrch(13); }
      cpu.r[1] = len; cpu.cpsr &= ~PSR_C;
      return 0;
    }
    if (c == 8 || c == 127) { if (len) { len--; if (is_tty_in) { vdu_wrch(127); } } continue; }
    if (c == 21) { while (len) { len--; if (is_tty_in) vdu_wrch(127); } continue; }
    if (c < 32 && c != 9) continue;
    if (len >= max) { if (is_tty_in) vdu_wrch(7); continue; }
    mem_wr8(buf + len++, (uint8_t)c);
    if (is_tty_in && (uint32_t)c >= lo && (uint32_t)c <= hi) vdu_wrch((flags & 0x40000000u) ? (uint8_t)echo_char : (uint8_t)c);
  }
}

static err_t swi_vdu_out(uint32_t n);
err_t swi_vdu(uint32_t n) {
  if (printer_on) {                                          /* (what a printer driver's WrchV gave back, if anything) */
    wrchv_err = 0;
    err_t e = swi_vdu_out(n);
    if (wrchv_err && (n <= 0x03 || n == 0x46 || n == 0x45)) return wrchv_err;
    return e;
  }
  return swi_vdu_out(n);
}

static err_t swi_vdu_out(uint32_t n) {
  switch (n) {
    case 0x00: vdu_wrch((uint8_t)cpu.r[0]); return 0;
    case 0x01: {                                               /* OS_WriteS: the string after the SWI */
      uint32_t a = cpu.r[15];
      for (;; a++) { uint8_t c = mem_rd8(a); if (!c) break; vdu_wrch(c); }
      cpu.r[15] = (a + 4) & ~3u;
      return 0;
    }
    case 0x02: { uint32_t a = cpu.r[0]; for (;; a++) { uint8_t c = mem_rd8(a); if (!c) break; vdu_wrch(c); } cpu.r[0] = a + 1; return 0; }
    case 0x03: vdu_wrch(10); vdu_wrch(13); return 0;
    case 0x04: {
      int c = vdu_rdch(INT_MAX);
      cpu.r[0] = (uint32_t)c;
      if (c == 27 && escape_enabled) { cpu.cpsr |= PSR_C; kernel_note_escape(); } else cpu.cpsr &= ~PSR_C;
      return 0;
    }
    case 0x0E: {
      uint32_t b = cpu.r[0];
      return read_line(b & 0x3FFFFFFF, cpu.r[1], cpu.r[2] & 0xFF, cpu.r[3] & 0xFF, b & 0xC0000000u, cpu.r[4]);
    }
    case 0x7D: return read_line(cpu.r[0], cpu.r[1], cpu.r[2] & 0xFF, cpu.r[3] & 0xFF, cpu.r[4] & 0xC0000000u, cpu.r[4] & 0xFF);
    case 0x46: for (uint32_t i = 0; i < cpu.r[1]; i++) vdu_wrch(mem_rd8(cpu.r[0] + i)); return 0;
    case 0x44: {                                               /* OS_PrettyPrint: dictionary tokens dropped */
      for (uint32_t a = cpu.r[0];; a++) {
        uint8_t c = mem_rd8(a); if (!c) break;
        if (c == 27) { a++; continue; }
        if (c == 31) c = ' ';
        if (c == 13) { vdu_wrch(10); vdu_wrch(13); continue; }
        vdu_wrch(c);
      }
      return 0;
    }
    case 0x45:
      if (taskwin_on || (printer_on && vector_has_claimants(3))) {   /* OS_Plot with the output redirected: as VDU 25 */
        vdu_wrch(25); vdu_wrch((uint8_t)cpu.r[0]);
        vdu_wrch((uint8_t)cpu.r[1]); vdu_wrch((uint8_t)(cpu.r[1] >> 8)); vdu_wrch((uint8_t)cpu.r[2]); vdu_wrch((uint8_t)(cpu.r[2] >> 8));
        return 0;
      }
      return swi_screen(n);
    case 0x31: case 0x36: case 0x37: case 0x56: case 0x5A: case 0x61: case 0x64: case 0x1C: case 0x3F:
    case 0x2F: case 0x32: case 0x65: case 0x2E:
      return swi_screen(n);
    case 0x5D: return 0;
  }
  return mkerr(0x1E6, "SWI &%X not known", n);
}
