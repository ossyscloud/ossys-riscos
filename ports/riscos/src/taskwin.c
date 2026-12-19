/* *TaskWindow: a program that is no Wimp task run as one, its VDU output and its keys carried by messages to and from
 * the task that shows it, as RISC OS's TaskWindow module carries them. The program is one process, the task showing it
 * another (Wimp_StartTask "TaskWindow ..."), so nothing is pre-empted: the program runs, and its output goes out as it
 * is made.
 *
 *   *TaskWindow ["command"] [-wimpslot <n>[K]] [-name <name>] [-ctrl] [-display] [-quit] [-task <h>] [-txt <h>]
 *
 * With -task (the parent's task handle) and -txt (a handle of the parent's own), the process becomes a task (Wimp_
 * Initialise, as the module's task), tells the parent with Message_TaskWindow_Ego (the -txt handle), runs the command,
 * then, unless -quit, gives a * prompt for the next; when that ends it sends Message_TaskWindow_Morio and closes down.
 * Its output (every byte through OS_WriteC, OS_Plot as VDU 25) goes to the parent as Message_TaskWindow_Output, whose
 * control codes are left out with their parameters unless -ctrl; Message_TaskWindow_Input brings keys (Escape as the
 * escape condition), Message_TaskWindow_Morite ends it, Message_TaskWindow_Suspend and _Resume stop and restart it.
 * Without -task (no task to show it: a command line) the command is run as it is.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "wimp.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { TW_INPUT = 0x808C0, TW_OUTPUT = 0x808C1, TW_EGO = 0x808C2, TW_MORIO = 0x808C3, TW_MORITE = 0x808C4,
       TW_SUSPEND = 0x808C6, TW_RESUME = 0x808C7 };
#define BLOCK (KBUF_BASE + 0x5800)        /* a message on its way out */
#define NAME  (KBUF_BASE + 0x5900)
#define OUTMAX 232                        /* the bytes one Output message holds (256 less its header and count) */

int taskwin_on;
static int ctrl, quit, suspended;
static uint32_t parent, txt;
static uint8_t out[OUTMAX]; static int nout;
static uint32_t last_flush;
static uint8_t in[1024]; static int nin;
static int skip;                          /* the parameter bytes still to leave out of a control code (without -ctrl) */
static const uint8_t qlen[32] = { 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 5, 0, 0, 1, 9, 8, 5, 0, 0, 4, 4, 0, 2 };

static void gone(void);

static void send(uint32_t action, const uint8_t *data, int n) {
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs); uint32_t psr = cpu.cpsr;
  uint32_t size = (uint32_t)(20 + n + 3) & ~3u;
  mem_wr32(BLOCK, size); mem_wr32(BLOCK + 12, 0); mem_wr32(BLOCK + 16, action);
  if (n) mem_write(BLOCK + 20, data, (uint32_t)n);
  cpu.r[0] = 17; cpu.r[1] = BLOCK; cpu.r[2] = parent;
  swi_call(0x400E7);                                               /* Wimp_SendMessage */
  uint32_t to = cpu.r[2];
  memcpy(cpu.r, regs, sizeof regs); cpu.cpsr = psr;
  if (!to) gone();                                                 /* (no one to send to: the task showing it is gone) */
}

/* The task showing the program is gone (killed, its process ended): nothing can be shown or typed, so it ends. */
static void gone(void) {
  taskwin_on = 0;
  swi_call(0x400DD);                                               /* Wimp_CloseDown */
  vdu_end();
  exit(0);
}

/* Now and then while waiting: whether the task showing it is still there. */
static void check_parent(void) {
  static uint32_t last;
  uint32_t now = monotonic_cs();
  if (now - last < 100) return;
  last = now;
  if (!tasks_alive(tasks_owner(parent))) gone();
}

/* Output goes out with a receipt wanted, and no more than AHEAD messages wait unread by the task showing it: the
 * program waits for it (taking keys, Escape and orders meanwhile) rather than run ahead of what is shown, as RISC
 * OS's TaskWindow module holds a task until its output has been passed on. */
#define AHEAD 4
static void receive(int ms);
static void check_parent(void);
static int ending;                        /* (ending: what is left goes out without waiting) */

static void flush(void) {
  if (!nout) return;
  while (!ending && tasks_unanswered() >= AHEAD) { check_parent(); receive(20); }
  uint8_t b[4 + OUTMAX]; uint32_t n = (uint32_t)nout; memcpy(b, &n, 4); memcpy(b + 4, out, (size_t)nout);
  nout = 0;
  tasks_want_receipt = 1;
  send(TW_OUTPUT, b, 4 + (int)n);
  tasks_want_receipt = 0;
  last_flush = monotonic_cs();
}

void taskwin_out(uint8_t c) {
  if (!ctrl) {
    if (skip) { skip--; return; }
    if (c < 32 && c != 7 && c != 8 && c != 10 && c != 13) { skip = qlen[c]; return; }
  }
  out[nout++] = c;
  if (nout == OUTMAX) flush();
}

static void end_task(void) {
  ending = 1;
  flush();
  send(TW_MORIO, 0, 0);
  swi_call(0x400DD);                                               /* Wimp_CloseDown */
  taskwin_on = 0;
  vdu_end();
  exit(0);
}

/* The messages waiting: keys in, and the parent's orders. */
static void take(void) {
  uint32_t reason; uint8_t b[256];
  while (wimp_take_message(&reason, b)) {
    uint32_t action = (uint32_t)rdw(b, 16);
    if (action != TW_INPUT) wlog("  (*TaskWindow: message &%X)", action);
    if (action == TW_INPUT) {
      uint32_t n = (uint32_t)rdw(b, 20); if (n > 232) n = 232;
      for (uint32_t i = 0; i < n; i++) {
        uint8_t c = b[24 + i];
        if (c == 27 && escape_enabled) { escape_pending = 1; nin = 0; continue; }
        if (nin < (int)sizeof in) in[nin++] = c;
      }
    }
    else if (action == TW_MORITE || action == 0) end_task();       /* (Message_Quit too) */
    else if (action == TW_SUSPEND) suspended = 1;
    else if (action == TW_RESUME) suspended = 0;
  }
}

static void receive(int ms) {
  tasks_receive(ms);
  take();
  while (suspended) { tasks_receive(200); take(); }
}

/* Now and then while the program runs (kernel_poll): what it wrote goes out, and what came in is taken. */
void taskwin_poll(void) {
  uint32_t now = monotonic_cs();
  if (now - last_flush < 2) return;
  flush();
  last_flush = now;
  receive(0);
}

/* A key for OS_ReadC and its relatives: the byte, -1 when the time ran out, -2 for Escape. */
int taskwin_in(int timeout_cs) {
  uint32_t end = monotonic_cs() + (uint32_t)(timeout_cs == INT_MAX ? 0 : timeout_cs);
  for (;;) {
    if (escape_pending) return -2;
    if (nin) { int c = in[0]; memmove(in, in + 1, (size_t)--nin); return c; }
    flush();
    check_parent();
    int32_t left = timeout_cs == INT_MAX ? 200 : (int32_t)(end - monotonic_cs()) * 10;
    if (left <= 0 && timeout_cs != INT_MAX) { receive(0); if (nin || escape_pending) continue; return -1; }
    receive(left > 200 ? 200 : left);
  }
}

/* An error the program ended with, shown where its output goes. */
void taskwin_error(const char *msg) {
  for (const char *p = msg; *p; p++) taskwin_out((uint8_t)*p);
  taskwin_out(10); taskwin_out(13);
}

/* The command has ended (kernel_main): the * prompt for the next, unless -quit; then the task ends. */
void taskwin_finished(void) {
  if (!quit) cli_supervisor();
  end_task();
}

/* A word of the command line: quoted ("" inside for a quote) or up to a space; a quoted word may run into the next. */
static const char *word(const char *p, char *w, int size) {
  while (*p == ' ') p++;
  int n = 0;
  if (*p == '"') {
    for (p++; *p; p++) {
      if (*p == '"') { if (p[1] == '"') { p++; } else { p++; break; } }
      if (n < size - 1) w[n++] = *p;
    }
  } else while (*p && *p != ' ') { if (n < size - 1) w[n++] = *p; p++; }
  w[n] = 0;
  return p;
}

err_t taskwin_command(const char *tail) {
  char command[1024] = "", name[64] = "Task Window", w[1024];
  uint32_t slot = 0, task = 0, handle = 0; int have_task = 0, c = 0, q = 0;
  for (const char *p = tail;;) {
    while (*p == ' ') p++;
    if (!*p) break;
    int quoted = *p == '"';
    p = word(p, w, sizeof w);
    if (!quoted && w[0] == '-') {
      const char *o = w + 1;
      if (!strcasecmp(o, "ctrl")) c = 1;
      else if (!strcasecmp(o, "quit")) q = 1;
      else if (!strcasecmp(o, "display")) {}
      else if (!strcasecmp(o, "wimpslot")) { p = word(p, w, sizeof w); char *e; slot = (uint32_t)strtoul(w, &e, 10); if (*e == 'K' || *e == 'k') slot *= 1024; }
      else if (!strcasecmp(o, "name")) { p = word(p, w, sizeof w); snprintf(name, sizeof name, "%s", w); }
      else if (!strcasecmp(o, "task")) { p = word(p, w, sizeof w); task = (uint32_t)strtoul(w[0] == '&' ? w + 1 : w, 0, 16); have_task = 1; }
      else if (!strcasecmp(o, "txt")) { p = word(p, w, sizeof w); handle = (uint32_t)strtoul(w[0] == '&' ? w + 1 : w, 0, 16); }
      else if (!strcasecmp(o, "nice")) p = word(p, w, sizeof w);
      else return mkerr(0xDC, "Syntax: *TaskWindow [<command>] [-wimpslot <n>K] [-name <name>] [-ctrl] [-display] [-quit]");
      continue;
    }
    if (!command[0]) snprintf(command, sizeof command, "%s", w);
  }
  if (!have_task) return command[0] ? os_cli(command) : 0;
  /* A task asking: the program goes in a task of its own, as the module starts one. */
  if (wimp_task_active()) {
    char line[1100]; snprintf(line, sizeof line, "TaskWindow %s", tail);
    uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
    mem_write(BLOCK, line, (uint32_t)strlen(line) + 1);
    cpu.r[0] = BLOCK; err_t e = swi_call(0x400DE);                 /* Wimp_StartTask */
    memcpy(cpu.r, regs, sizeof regs);
    return e;
  }
  if (slot && APP_BASE + slot > app_end) set_app_end(APP_BASE + slot);
  ctrl = c; quit = q; parent = task; txt = handle;
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
  mem_write(NAME, name, (uint32_t)strlen(name) + 1);
  cpu.r[0] = 310; cpu.r[1] = 0x4B534154u; cpu.r[2] = NAME; cpu.r[3] = 0;
  err_t e = swi_call(0x400C0);                                     /* Wimp_Initialise */
  memcpy(cpu.r, regs, sizeof regs);
  if (e) return e;
  taskwin_on = 1;
  wlog("*TaskWindow: \"%s\" for &%X (text &%X)%s%s", command, parent, txt, ctrl ? ", control codes" : "", quit ? ", ending with it" : "");
  send(TW_EGO, (const uint8_t *)&txt, 4);
  tasks_first_poll(task_handle);                                   /* (the parent's Wimp_StartTask returns) */
  last_flush = monotonic_cs();
  if (command[0]) {
    snprintf(env_cmdline, sizeof env_cmdline, "%s", command);
    err_t ce = os_cli(command);
    if (ce) taskwin_error(errmsg(ce));
  }
  taskwin_finished();
  return 0;
}
