/* What the tasks of one RISC OS session share. On RISC OS the system variables and the modules are the machine's; here
 * each task is a process with its own. So that what one task sets or loads is there for the others, as programs
 * expect (an application's applet loading modules and setting a variable in a task it starts, a module's own task), each
 * change is appended to a record beside the tasks' channel, <dir>/shared (RISCOS_TASKS_DIR, as wimp_tasks.c: empty is
 * a task alone, which shares nothing), and each process takes the others' changes from it:
 *
 *   - at its start, all of them (one failed open when the record is not there);
 *   - after a Wimp_StartTask, once the new task has polled or ended;
 *   - at a Wimp_Poll that gives the task a message, and at any other at most every 100 ms (one stat).
 *
 * A record is "<pid> <kind> <type> <length> <name>\n<length bytes>\n": V a variable set (its type as kept), U one
 * unset, M a module loaded from a file outside the system's (the bytes its line of a module index, so that it is
 * loaded here when first used, as the system's are), K a module killed. A process passes over its own records. A
 * variable set to the value it has is not recorded, and nor are those that are each process's own: Obey$Dir, the
 * return code, Wimp$State, the scrap and choices directories (the same everywhere) and the code variables.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static char path[600];         /* the record, or "" for a task alone */
static int wfd = -1;           /* appended to, once something is */
static off_t seen;             /* read up to here */
static int pid;
int shared_recording;          /* changes go to the record (after the start) */
static int applying;           /* (changes taken from it are not written back) */
static uint32_t last_look;

void shared_start(void) {
  const char *d = getenv("RISCOS_TASKS_DIR");
  if (!d) d = "/tmp/riscos-tasks";
  if (!*d) return;
  snprintf(path, sizeof path, "%s/shared", d);
  pid = (int)getpid();
  shared_sync(1);
  shared_recording = 1;
}

/* (A name kept per process: never recorded, never taken.) */
static int own_name(const char *n) {
  static const char *const own[] = { "Obey$Dir", "Sys$ReturnCode", "Sys$RCLimit", "Wimp$State", "Wimp$Scrap", "Wimp$ScrapDir",
    "Choices$Write", "Choices$Path", "RISCOS$Tmp$Path", 0 };
  for (int i = 0; own[i]; i++) if (!strcasecmp(n, own[i])) return 1;
  return 0;
}

static void put(char kind, int type, const char *name, const char *data, int len) {
  if (!path[0] || applying || !shared_recording) return;
  if (wfd < 0) {
    wfd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666);
    if (wfd < 0 && errno == ENOENT) { char dir[600]; snprintf(dir, sizeof dir, "%s", path); *strrchr(dir, '/') = 0; mkdir(dir, 0777); wfd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666); }
    if (wfd < 0) { path[0] = 0; return; }
  }
  /* One write a record, so that records written at once by two processes are not mixed. */
  char head[400]; int h = snprintf(head, sizeof head, "%d %c %d %d %s\n", pid, kind, type, len, name);
  if (h <= 0 || h >= (int)sizeof head) return;
  char *rec = malloc((size_t)h + (size_t)len + 1); if (!rec) return;
  memcpy(rec, head, (size_t)h); memcpy(rec + h, data, (size_t)len); rec[h + len] = '\n';
  ssize_t w = write(wfd, rec, (size_t)h + (size_t)len + 1);
  (void)w;
  free(rec);
}

void shared_var(const char *name, int type, const char *value, int len) { if (!own_name(name) && type != 16) put('V', type, name, value, len); }
void shared_unset(const char *name) { if (!own_name(name)) put('U', 0, name, "", 0); }
void shared_module(const char *title, const char *line) { put('M', 0, title, line, (int)strlen(line)); }
void shared_killed(const char *title) { put('K', 0, title, "", 0); }

/* Takes what the others have recorded since the last look: forced, or at most every 100 ms. */
void shared_sync(int force) {
  if (!path[0]) return;
  uint32_t now = monotonic_cs();
  if (!force && now - last_look < 10) return;
  last_look = now;
  struct stat st;
  if (stat(path, &st) || st.st_size <= seen) return;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  size_t n = (size_t)(st.st_size - seen);
  char *buf = malloc(n + 1);
  ssize_t got = buf ? pread(fd, buf, n, seen) : -1;
  close(fd);
  if (got <= 0) { free(buf); return; }
  buf[got] = 0;
  applying = 1;
  char *p = buf, *end = buf + got;
  while (p < end) {
    char *nl = memchr(p, '\n', (size_t)(end - p)); if (!nl) break;
    int who, type, len, at = 0; char kind;
    *nl = 0;
    if (sscanf(p, "%d %c %d %d %n", &who, &kind, &type, &len, &at) != 4 || len < 0 || at <= 0) { p = end; break; }
    char *name = p + at, *data = nl + 1;
    if (data + len + 1 > end) { *nl = '\n'; break; }   /* (not all of it written yet) */
    data[len] = 0;
    if (who != pid && *name) {
      if (kind == 'V' && !own_name(name)) vars_take(name, type, data, len);
      else if (kind == 'U' && !own_name(name)) vars_unset(name);
      else if (kind == 'M') modules_take(data);
      else if (kind == 'K') modules_forget(name);
    }
    p = data + len + 1;
  }
  seen += (off_t)(p - buf);
  applying = 0;
  free(buf);
}
