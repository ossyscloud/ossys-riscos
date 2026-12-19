/* The channel between RISC OS tasks. The rule is one OSSys process a task, so the Wimp's messages between
 * tasks (the data transfer protocol: DataSave, DataSaveAck, DataLoad, DataLoadAck, DataOpen, RAMFetch, RAMTransmit;
 * PreQuit and Quit; TaskInitialise and TaskCloseDown; messages to the owner of a window or an icon) go between
 * processes through what OSSys gives every program: named AF_UNIX stream sockets.
 *
 * Every task is a peer; there is no broker. At Wimp_Initialise a task takes the first free slot n (1 to 127) by
 * binding <dir>/<n>.sock (RISCOS_TASKS_DIR, /tmp/riscos-tasks by default; a socket nobody answers is a task that
 * died, and its slot is taken over), and writes <dir>/<n>.info: its name and its open windows. Handles say whose they
 * are: a task is (n << 24) | &10001, a window (n << 20) | (i << 8) | 1, an icon-bar icon n * 64 + i. A message goes
 * straight to the owner's socket; a broadcast to each. Why peers: a broker taken by the first task would end with
 * that task (the next would have to take over its state), and every message would cross two sockets instead of one;
 * a peer needs only the directory, and a task's crash costs nothing but its own slot.
 *
 * Recorded messages (Wimp_SendMessage 18): the receiving side remembers each one it gives to its task; at the
 * task's next Wimp_Poll, one not acknowledged goes on to the next task of a broadcast's route, or comes back to the
 * sender as User_Message_Acknowledge (19), as RISC OS does. Wimp_TransferBlock sends the bytes ahead of the message
 * that follows it on the same socket, so they are in the receiver's memory when the receiver hears of them.
 * With RISCOS_TASKS_DIR set empty the task is alone (slot &F), and talks only to itself.
 *
 * A file opened from OSSys's Filer by a RISC OS application (riscos -open) is offered to the running tasks first, as
 * RISC OS's Filer offers a double-clicked file: Message_DataOpen, recorded, to each task in turn; a task that
 * acknowledges it (or answers it) has the file. The process offering it is no task: it listens on <dir>/o<pid>.sock
 * for the message coming back (nobody took it) or a task's word that it did (F_TAKEN). A task that has been given it
 * says so (F_GIVEN), and is then waited for as long as it is there, as RISC OS's Filer waits: it may answer only once it
 * has loaded the file, after a box of its own has waited for the user. If nobody takes it, each task
 * is asked in turn whether the file's run action, as it is set in that task's process, is a command of a module the
 * process loaded from a file (F_RUN): RISC OS would run the action wherever the file is double-clicked, as its modules
 * are everyone's, and here they are the process's that loaded them (SparkFS's SparkFSFiler_OpenDir is one: SparkFS
 * does not answer DataOpen). Such a task runs it at its next Wimp_Poll. Only if none does is the application started.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "wimp.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define MAXSLOT 127
#define MAGIC 0x4B535452u                       /* "RTSK" */
enum { F_MSG = 1, F_BOUNCE = 2, F_XFER = 3, F_TAKEN = 4, F_RUN = 5, F_RECEIPT_MSG = 6, F_RECEIPT = 7, F_GIVEN = 8 };
/* A sender that is no task, a process offering a file: OUTSIDE + its pid. */
#define OUTSIDE 0x10000

static char dir[512];
static int slot = 0xF, lfd = -1;
static int outfd[MAXSLOT + 1];
typedef struct { int fd; uint8_t *buf; size_t len, cap; } Conn;
static Conn conns[64]; static int nconns;

/* Recorded messages given to the task and not yet acknowledged, with the rest of a broadcast's route. */
typedef struct { uint32_t ref; int sender; int route[MAXSLOT]; int nroute; uint8_t block[256]; int size; int given; } Pending;
static Pending pend[32]; static int npend;
/* Routes of recorded messages waiting in the queue, by their my_ref. */
static struct { uint32_t ref; int sender; int route[MAXSLOT]; int nroute; } routes[32]; static int nroutes;

int tasks_slot(void) { return slot; }

static void sock_path(int n, char *out, size_t size) {
  if (n >= OUTSIDE) snprintf(out, size, "%s/o%d.sock", dir, n - OUTSIDE);
  else snprintf(out, size, "%s/%d.sock", dir, n);
}

int tasks_owner(uint32_t h) {
  if (slot == 0xF) return -1;
  if ((h & 0xFFFF0000u) == 0xFFFF0000u) return (int)((h & 0xFFFF) / MAXBAR);       /* an icon-bar icon */
  if ((h & 0x80000000u) || !(h & 1)) return -1;
  if (h & 0x10000u) return (int)(h >> 24);                                          /* a task */
  return (int)((h >> 20) & 0x7FF);                                                  /* a window */
}

static uint32_t handle_of_slot(int n) { return n == 0xF ? 0x00010001u : ((uint32_t)n << 24) | 0x10001u; }

int tasks_join(void) {
  const char *d = getenv("RISCOS_TASKS_DIR");
  if (!d) d = "/tmp/riscos-tasks";
  if (!*d) return 0;
  snprintf(dir, sizeof dir, "%s", d);
  mkdir(dir, 0777);
  for (int n = 1; n <= MAXSLOT; n++) {
    struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX;
    sock_path(n, a.sun_path, sizeof a.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);       /* (none of a task's sockets inherited by the tasks it starts) */
    if (fd < 0) return 0;
    if (bind(fd, (struct sockaddr *)&a, sizeof a) == 0 && listen(fd, 16) == 0) {
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
      lfd = fd; slot = n;
      memset(outfd, -1, sizeof outfd);
      wlog("  (task slot %d, %s)", n, a.sun_path);
      tasks_publish();
      return 1;
    }
    close(fd);
    /* Taken: by a live task, or left by one that died. */
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (c >= 0 && connect(c, (struct sockaddr *)&a, sizeof a) != 0 && (errno == ECONNREFUSED || errno == ENOENT)) {
      close(c); unlink(a.sun_path);
      char info[600]; snprintf(info, sizeof info, "%s/%d.info", dir, n); unlink(info);
      n--;
      continue;
    }
    if (c >= 0) close(c);
  }
  return 0;
}

void tasks_leave(void) {
  if (slot == 0xF) return;
  char p[600];
  sock_path(slot, p, sizeof p); unlink(p);
  snprintf(p, sizeof p, "%s/%d.info", dir, slot); unlink(p);
  if (lfd >= 0) close(lfd);
  for (int k = 0; k <= MAXSLOT; k++) if (outfd[k] >= 0) { close(outfd[k]); outfd[k] = -1; }
  for (int k = 0; k < nconns; k++) { close(conns[k].fd); free(conns[k].buf); }
  nconns = 0; lfd = -1; slot = 0xF;
}

/* ------------------------------------------------------------------------------------------------ sending */

/* (MSG_NOSIGNAL: a peer that has just ended, a task window's child gone before its receipt, is an error here, not
 * SIGPIPE ending this task.) */
static int write_all(int fd, const void *p, size_t n) {
  const uint8_t *b = p;
  while (n) { ssize_t w = send(fd, b, n, MSG_NOSIGNAL); if (w < 0) { if (errno == EINTR || errno == EAGAIN) continue; return -1; } b += w; n -= (size_t)w; }
  return 0;
}

static int peer(int n) {
  if (n < 1 || (n > MAXSLOT && n < OUTSIDE)) return -1;
  if (n <= MAXSLOT && outfd[n] >= 0) return outfd[n];
  struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX;
  sock_path(n, a.sun_path, sizeof a.sun_path);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
  return n <= MAXSLOT ? (outfd[n] = fd) : fd;               /* (a process offering a file: once, not kept) */
}

/* Whether the task in a slot is still there: its connection not closed, or a new one made. */
int tasks_alive(int n) {
  if (n < 1 || n > MAXSLOT) return 0;
  if (outfd[n] >= 0) {
    struct pollfd pf = { outfd[n], POLLIN, 0 };
    if (poll(&pf, 1, 0) <= 0 || !pf.revents) return 1;          /* (it never writes to this end: anything is its end) */
    close(outfd[n]); outfd[n] = -1;
  }
  return peer(n) >= 0;
}

static int send_frame(int n, uint32_t kind, const uint32_t *head, int nhead, const uint8_t *data, uint32_t len) {
  int fd = peer(n);
  if (fd < 0) return -1;
  uint32_t h[3] = { MAGIC, kind, 4u * (uint32_t)nhead + len };
  int bad = write_all(fd, h, sizeof h) || write_all(fd, head, 4u * (size_t)nhead) || (len && write_all(fd, data, len));
  if (n > MAXSLOT) close(fd);
  else if (bad) { close(fd); outfd[n] = -1; }
  return bad ? -1 : 0;
}

static int send_msg(int n, uint32_t kind, uint32_t reason, uint32_t to, int32_t icon, int sender, const int *route, int nroute, const uint8_t *block, int size) {
  uint32_t head[6 + MAXSLOT];
  head[0] = reason; head[1] = to; head[2] = (uint32_t)icon; head[3] = (uint32_t)sender; head[4] = (uint32_t)nroute;
  for (int k = 0; k < nroute; k++) head[5 + k] = (uint32_t)route[k];
  head[5 + nroute] = (uint32_t)size;
  return send_frame(n, kind, head, 6 + nroute, block, (uint32_t)size);
}

/* A recorded message is remembered with its route when it is queued for the task; given, then not acknowledged by the
 * next poll, it goes on. */
static void note_route(uint32_t ref, int sender, const int *route, int nroute) {
  if (nroutes == 32) memmove(routes, routes + 1, sizeof routes[0] * (size_t)--nroutes);
  routes[nroutes].ref = ref; routes[nroutes].sender = sender; routes[nroutes].nroute = nroute;
  memcpy(routes[nroutes].route, route, sizeof(int) * (size_t)nroute);
  nroutes++;
}

static void deliver_here(uint32_t reason, const uint8_t *block, int size, int sender, const int *route, int nroute) {
  if (reason == 18) note_route((uint32_t)rdw(block, 8), sender, route, nroute);
  wimp_push(reason, block, size);
}

/* Receipts: a message sent with one wanted (tasks_want_receipt) is answered by an F_RECEIPT when the task it went to
 * takes it from its queue, so that a sender of many (a task window's output) can wait for its reader rather than run
 * ahead of it. The receiver keeps the my_ref and sender of each until then; the sender counts those not yet answered. */
int tasks_want_receipt;
static struct { uint32_t ref; int sender; } receipts[64]; static int nreceipts;
static int unanswered;

int tasks_unanswered(void) { return unanswered; }

void tasks_dequeued(const uint8_t *block) {
  uint32_t ref = (uint32_t)rdw(block, 8);
  for (int k = 0; k < nreceipts; k++) if (receipts[k].ref == ref) {
    uint32_t r = ref; int to = receipts[k].sender;
    receipts[k] = receipts[--nreceipts];
    send_frame(to, F_RECEIPT, &r, 1, 0, 0);
    return;
  }
}

int tasks_send(int n, uint32_t reason, const uint8_t *block, int size, uint32_t to, int32_t icon, const int *route, int nroute) {
  if (n == slot) { deliver_here(reason, block, size, slot, route, nroute); return 0; }
  int receipt = tasks_want_receipt && reason == 17;
  int e = send_msg(n, receipt ? F_RECEIPT_MSG : F_MSG, reason, to, icon, slot, route, nroute, block, size);
  if (!e && receipt) unanswered++;
  return e;
}

static int list_slots(int *out) {
  int c = 0;
  DIR *d = opendir(dir); if (!d) return 0;
  struct dirent *e;
  while ((e = readdir(d)) && c < MAXSLOT) {
    int n; char tail[16];
    if (sscanf(e->d_name, "%d.%15s", &n, tail) == 2 && !strcmp(tail, "info") && n >= 1 && n <= MAXSLOT) out[c++] = n;
  }
  closedir(d);
  for (int i = 1; i < c; i++) for (int j = i; j > 0 && out[j] < out[j - 1]; j--) { int t = out[j]; out[j] = out[j - 1]; out[j - 1] = t; }
  return c;
}
static int live_slots(int *out) { return slot == 0xF ? 0 : list_slots(out); }

int tasks_broadcast(uint32_t reason, const uint8_t *block, int size) {
  int all[MAXSLOT]; int c = live_slots(all);
  if (reason == 18) {
    /* To each in turn until one acknowledges: this task first, then the others in slot order. */
    int route[MAXSLOT + 1]; int nr = 0;
    for (int k = 0; k < c; k++) if (all[k] != slot) route[nr++] = all[k];
    deliver_here(18, block, size, slot, route, nr);
    return 0;
  }
  for (int k = 0; k < c; k++) if (all[k] != slot) send_msg(all[k], F_MSG, reason, 0, -1, slot, 0, 0, block, size);
  return 0;
}

int tasks_transfer(uint32_t to_task, uint32_t dest, const uint8_t *data, uint32_t n) {
  int s = tasks_owner(to_task);
  if (s < 0) return -1;
  uint32_t head[2] = { dest, n };
  return send_frame(s, F_XFER, head, 2, data, n);
}

/* ------------------------------------------------------------------------------------------------ receiving */

static void run_asked_by(int from, const char *name);

static void frame(const uint8_t *p, uint32_t kind, uint32_t len) {
  const uint32_t *w = (const uint32_t *)(const void *)p;
  if (kind == F_RUN) {
    if (len < 5 || len > 1024) return;
    char name[1024]; memcpy(name, p + 4, len - 4); name[len - 4] = 0;
    run_asked_by((int)w[0], name);
    return;
  }
  if (kind == F_XFER) {
    if (len < 8) return;
    uint32_t dest = w[0], n = w[1];
    if (n > len - 8) return;
    mem_write(dest, p + 8, n);
    wlog("  (Wimp_TransferBlock from another task: %u bytes to &%X)", n, dest);
    return;
  }
  if (kind == F_RECEIPT) { if (unanswered > 0) unanswered--; return; }
  if (len < 24) return;
  uint32_t reason = w[0]; int sender = (int)w[3]; int nroute = (int)w[4];
  if (nroute < 0 || nroute > MAXSLOT || 24u + 4u * (uint32_t)nroute > len) return;
  int route[MAXSLOT]; for (int k = 0; k < nroute; k++) route[k] = (int)w[5 + k];
  uint32_t size = w[5 + nroute];
  const uint8_t *block = p + 24 + 4 * nroute;
  if (size > 256 || 24u + 4u * (uint32_t)nroute + size > len) return;
  if (kind == F_BOUNCE) { wlog("  (a recorded message came back: no one acknowledged it)"); wimp_push(19, block, (int)size); return; }
  if (kind == F_RECEIPT_MSG && nreceipts < 64) { receipts[nreceipts].ref = (uint32_t)rdw(block, 8); receipts[nreceipts].sender = sender; nreceipts++; }
  deliver_here(reason, block, (int)size, sender, route, nroute);
}

static int has_frame(const Conn *c) {
  if (c->len < 12) return 0;
  uint32_t h[3]; memcpy(h, c->buf, 12);
  return h[0] != MAGIC || c->len >= 12 + (size_t)h[2];
}

static int take_frames(void) {
  int taken = 0;
  for (int k = 0; k < nconns; k++) {
    Conn *c = &conns[k];
    if (c->fd < 0) continue;
    while (c->len >= 12 && wimp_queue_room() >= 2) {
      uint32_t h[3]; memcpy(h, c->buf, 12);
      if (h[0] != MAGIC) { c->len = 0; break; }
      if (c->len < 12 + (size_t)h[2]) break;
      frame(c->buf + 12, h[1], h[2]);
      taken++;
      memmove(c->buf, c->buf + 12 + h[2], c->len - 12 - h[2]); c->len -= 12 + h[2];
    }
  }
  return taken;
}

int tasks_receive(int timeout_ms) {
  if (slot == 0xF || lfd < 0) {
    if (timeout_ms > 0) { struct timespec t = { 0, (long)timeout_ms * 1000000L }; nanosleep(&t, 0); }
    return 0;
  }
  /* Frames are taken into the queue only while it has room; the rest wait, read or unread, so that a task that sends
   * much (a task window's output) is held back by its socket rather than having its messages lost. */
  int taken = take_frames();
  if (wimp_queue_room() < 4) return taken;
  struct pollfd pf[65]; int np = 0;
  pf[np].fd = lfd; pf[np].events = POLLIN; np++;
  for (int k = 0; k < nconns; k++) { pf[np].fd = conns[k].fd; pf[np].events = has_frame(&conns[k]) ? 0 : POLLIN; np++; }
  if (poll(pf, (nfds_t)np, taken ? 0 : timeout_ms) <= 0) return taken;
  if (pf[0].revents & POLLIN) for (;;) {
    int c = accept(lfd, 0, 0);
    if (c < 0) break;
    fcntl(c, F_SETFD, FD_CLOEXEC);
    if (nconns == 64) { close(c); continue; }
    conns[nconns++] = (Conn){ c, 0, 0, 0 };
  }
  for (int k = 1; k < np; k++) {
    if (!pf[k].revents) continue;
    Conn *c = &conns[k - 1];
    uint8_t tmp[16384];
    ssize_t r = read(c->fd, tmp, sizeof tmp);
    if (r <= 0) { if (!has_frame(c)) { close(c->fd); free(c->buf); c->fd = -1; } continue; }
    if (c->len + (size_t)r > c->cap) { c->cap = (c->len + (size_t)r) * 2; c->buf = realloc(c->buf, c->cap); }
    memcpy(c->buf + c->len, tmp, (size_t)r); c->len += (size_t)r;
  }
  taken += take_frames();
  int j = 0; for (int k = 0; k < nconns; k++) if (conns[k].fd >= 0) conns[j++] = conns[k];
  nconns = j;
  return taken;
}

/* ------------------------------------------------------------------------------------------------ acknowledgement */

void tasks_delivered(const uint8_t *block, uint32_t reason) {
  if (reason != 18) return;
  uint32_t ref = (uint32_t)rdw(block, 8);
  if (npend == 32) memmove(pend, pend + 1, sizeof pend[0] * (size_t)--npend);
  Pending *p = &pend[npend++]; memset(p, 0, sizeof *p);
  p->ref = ref; p->sender = tasks_owner((uint32_t)rdw(block, 4)); if (p->sender < 0) p->sender = slot;
  if ((uint32_t)rdw(block, 4) == WIMP_BACKEND_TASK) p->sender = -2;   /* the back end's stand-in: it hears the bounce */
  p->size = rdw(block, 0); if (p->size > 256 || p->size < 20) p->size = 256;
  memcpy(p->block, block, (size_t)p->size);
  for (int k = 0; k < nroutes; k++) if (routes[k].ref == ref) {
    if (routes[k].sender >= OUTSIDE) p->sender = routes[k].sender;   /* (a process offering a file hears what comes of it) */
    p->nroute = routes[k].nroute; memcpy(p->route, routes[k].route, sizeof(int) * (size_t)routes[k].nroute);
    memmove(routes + k, routes + k + 1, sizeof routes[0] * (size_t)(nroutes - k - 1)); nroutes--;
    break;
  }
  p->given = 1;
  /* (A process offering a file hears that a task has it, and waits for its answer however long it takes.) */
  if (p->sender >= OUTSIDE) { uint32_t me = (uint32_t)slot; send_frame(p->sender, F_GIVEN, &me, 1, 0, 0); }
}

void tasks_acked(uint32_t your_ref) {
  for (int k = 0; k < npend; k++) if (pend[k].ref == your_ref) {
    if (pend[k].sender >= OUTSIDE) send_frame(pend[k].sender, F_TAKEN, &your_ref, 1, 0, 0);
    memmove(pend + k, pend + k + 1, sizeof pend[0] * (size_t)(npend - k - 1)); npend--; return; }
}

void tasks_check_acks(void) {
  Pending todo[32]; int n = npend; memcpy(todo, pend, sizeof pend[0] * (size_t)n); npend = 0;
  for (int k = 0; k < n; k++) {
    Pending *p = &todo[k];
    int sent = 0;
    while (p->nroute && !sent) {                       /* on to the next task of the route */
      int next = p->route[0];
      memmove(p->route, p->route + 1, sizeof(int) * (size_t)--p->nroute);
      if (!send_msg(next, F_MSG, 18, 0, -1, p->sender, p->route, p->nroute, p->block, p->size)) sent = 1;
    }
    if (sent) continue;
    if (p->sender == -2) { wlog("  (no one acknowledged &%X: it comes back to the back end)", rdw(p->block, 16)); if (be->deliver) be->deliver(19, p->block, p->size, WIMP_BACKEND_TASK, -1); continue; }
    if (p->sender == slot || p->sender < 0) { wlog("  (no one acknowledged &%X: it comes back)", rdw(p->block, 16)); wimp_push(19, p->block, p->size); }
    else send_msg(p->sender, F_BOUNCE, 19, 0, -1, slot, 0, 0, p->block, p->size);
  }
}

/* ------------------------------------------------------------------------------------------------ the task list */

void tasks_publish(void) {
  if (slot == 0xF) return;
  char p[600], t[620]; snprintf(p, sizeof p, "%s/%d.info", dir, slot); snprintf(t, sizeof t, "%s.new", p);
  FILE *f = fopen(t, "w"); if (!f) return;
  fprintf(f, "%s\n", task_name[0] ? task_name : "RISC OS task");
  for (int k = 0; k < nstack; k++) {
    Win *w = &wins[stack[k]];
    fprintf(f, "%u %d %d %d %d %d\n", w->handle, rdw(w->def, 0), rdw(w->def, 4), rdw(w->def, 8), rdw(w->def, 12), w->as_menu);
  }
  fclose(f);
  rename(t, p);
}

int tasks_find_window(int n, int nth, uint32_t *handle, Box *visible) {
  if (n == slot || slot == 0xF) {
    for (int k = 0, c = 0; k < nstack; k++) {
      Win *w = &wins[stack[k]];
      if (w->as_menu) continue;
      if (c++ == nth) { *handle = w->handle; *visible = win_visible(w); return 0; }
    }
    return -1;
  }
  char p[600]; snprintf(p, sizeof p, "%s/%d.info", dir, n);
  FILE *f = fopen(p, "r"); if (!f) return -1;
  char line[256]; int c = 0, found = -1;
  if (fgets(line, sizeof line, f)) while (fgets(line, sizeof line, f)) {
    unsigned h; int x0, y0, x1, y1, m;
    if (sscanf(line, "%u %d %d %d %d %d", &h, &x0, &y0, &x1, &y1, &m) != 6 || m) continue;
    if (c++ == nth) { *handle = h; *visible = (Box){ x0, y0, x1, y1 }; found = 0; break; }
  }
  fclose(f);
  return found;
}

/* Another task's open window under a point on the screen (each task's windows as it published them, the top first),
 * or 0: where a drag out of a window ended, when OSSys says only that it was over another program. */
uint32_t tasks_window_at(int32_t x, int32_t y) {
  if (slot == 0xF) return 0;
  int all[MAXSLOT]; int c = live_slots(all);
  for (int k = 0; k < c; k++) {
    if (all[k] == slot) continue;
    char p[600]; snprintf(p, sizeof p, "%s/%d.info", dir, all[k]);
    FILE *f = fopen(p, "r"); if (!f) continue;
    char line[256]; uint32_t found = 0;
    if (fgets(line, sizeof line, f)) while (!found && fgets(line, sizeof line, f)) {
      unsigned h; int x0, y0, x1, y1, m;
      if (sscanf(line, "%u %d %d %d %d %d", &h, &x0, &y0, &x1, &y1, &m) == 6 && x >= x0 && x < x1 && y >= y0 && y < y1) found = h;
    }
    fclose(f);
    if (found) return found;
  }
  return 0;
}

int tasks_list(uint32_t *handles, char names[][32], int max) {
  if (slot == 0xF) { if (max < 1) return 0; handles[0] = task_handle; snprintf(names[0], 32, "%s", task_name); return 1; }
  int all[MAXSLOT]; int c = live_slots(all), out = 0;
  for (int k = 0; k < c && out < max; k++) {
    char p[600]; snprintf(p, sizeof p, "%s/%d.info", dir, all[k]);
    FILE *f = fopen(p, "r"); if (!f) continue;
    char line[64] = ""; if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    line[strcspn(line, "\n")] = 0;
    handles[out] = handle_of_slot(all[k]); snprintf(names[out], 32, "%s", line); out++;
  }
  return out;
}

/* Wimp_StartTask: another riscos process, a task of its own (one process a task), with the same modules and root.
 * As on RISC OS, the starter waits until the new task has polled (its handle is the answer) or has ended (0): a task
 * in the channel names a file the new one writes its handle into at its first Wimp_Poll (tasks_first_poll). */
/* *Filer_Run in the desktop: RISC OS's Filer runs the file once the caller has gone back to the Wimp, so here a task
 * that asks it goes on at once, and the file is started at its next Wimp_Poll, which then waits as Wimp_StartTask does
 * (until the new task has polled, or has ended: a program that never polls has the machine until it ends, as it would
 * on RISC OS). A caller that is no task yet starts it now. */
static char *later[8]; static int nlater;
int tasks_run_later(const char *command) {
  if (!wimp_task_active() || nlater == (int)(sizeof later / sizeof *later)) { int started; tasks_start(command, &started); return started; }
  later[nlater++] = strdup(command);
  return 1;
}
void tasks_run_queued(void) {
  while (nlater) {
    char *c = later[0];
    memmove(later, later + 1, sizeof *later * (size_t)--nlater);
    uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
    int started; tasks_start(c, &started);
    memcpy(cpu.r, regs, sizeof regs);
    wlog("  (*Filer_Run: %s%s)", c, started ? "" : ", not started");
    free(c);
  }
}

uint32_t tasks_start(const char *command, int *started) {
  *started = 0;
  char cmd[1024]; snprintf(cmd, sizeof cmd, "%s", command);
  char *argv[64]; int argc = 0;
  const char *self = access("/proc/self/exe", X_OK) == 0 ? "/proc/self/exe" : "/usr/bin/riscos";
  argv[argc++] = (char *)"riscos";
  if (modules_dir[0]) { argv[argc++] = (char *)"-modules"; argv[argc++] = modules_dir; }
  argv[argc++] = (char *)"-root"; argv[argc++] = fs_root;
  /* The command line whole, as RISC OS's Wimp_StartTask hands it to OS_CLI (not split at spaces and joined again). */
  argv[argc++] = (char *)"-command"; argv[argc++] = cmd;
  argv[argc] = 0;
  /* The new task has this one's variables, as they are now. */
  static unsigned seq;
  char vf[96], ve[110]; snprintf(vf, sizeof vf, "/tmp/riscos-vars-%d-%u", (int)getpid(), seq++);
  snprintf(ve, sizeof ve, "RISCOS_VARS=%s", vf);
  int ne = 0; while (environ[ne]) ne++;
  char **env = malloc(sizeof *env * (size_t)(ne + 4));
  if (!env) return 0;
  char nf[96], nv[120]; snprintf(nf, sizeof nf, "/tmp/riscos-started-%d-%u", (int)getpid(), seq - 1);
  snprintf(nv, sizeof nv, "RISCOS_START_NOTE=%s", nf);
  /* A log in a file: the new task's beside it, as <log>.<n>, rather than over it. */
  char lv[700] = ""; const char *log = getenv("RISCOS_WIMP_LOG");
  if (log && *log && strcmp(log, "-")) snprintf(lv, sizeof lv, "RISCOS_WIMP_LOG=%s.%u", log, seq - 1);
  int k = 0;
  for (int e = 0; e < ne; e++)
    if (strncmp(environ[e], "RISCOS_VARS=", 12) && strncmp(environ[e], "RISCOS_START_NOTE=", 18) && (!lv[0] || strncmp(environ[e], "RISCOS_WIMP_LOG=", 16))) env[k++] = environ[e];
  if (lv[0]) env[k++] = lv;
  if (!vars_save(vf)) env[k++] = ve;
  if (slot != 0xF) { unlink(nf); env[k++] = nv; }
  env[k] = 0;
  pid_t pid;
  int r = posix_spawn(&pid, self, 0, 0, argv, env);
  free(env);
  if (r != 0) { unlink(vf); return 0; }
  *started = 1;
  if (slot == 0xF) return 0;
  /* (At most 20 s: a program that never becomes a task and goes on running is left to run.) */
  for (int t = 0; t < 2000; t++) {
    FILE *f = fopen(nf, "r");
    if (f) {
      unsigned h = 0; int ok = fscanf(f, "%x", &h) == 1;
      fclose(f); unlink(nf);
      if (ok) return h;
    }
    int st; if (waitpid(pid, &st, WNOHANG) == pid) { unlink(nf); return 0; }
    usleep(10000);
  }
  return 0;
}

/* ------------------------------------------------------------------------------------------------ opening a file */

/* Run actions other processes asked of this one, run at its next Wimp_Poll. */
static char *asked[8]; static int nasked;

/* Whether this process runs the file's run action (its first word a command of a module loaded here from a file):
 * then it says so, and runs it at its next poll; else it says no (F_BOUNCE). */
static void run_asked_by(int from, const char *name) {
  int ours = 0;
  if (slot != 0xF && nasked < (int)(sizeof asked / sizeof *asked)) {
    uint32_t type; int res;
    if (!fs_type(name, &type, &res) && type != 0x1000) {
      char var[40]; snprintf(var, sizeof var, "Alias$@RunType_%03X", type & 0xFFF);
      const char *a = vars_get(var, 0);
      if (!a && (type & 0xFFF) == 0xA91) a = vars_get("Alias$@RunType_DDC", 0);
      char word[64]; int n = 0;
      if (a) { while (*a == ' ' || *a == '*') a++; while (*a && *a != ' ' && n < (int)sizeof word - 1) word[n++] = *a++; }
      word[n] = 0;
      ours = n && module_file_command(word);
    }
  }
  uint32_t ref = 0;
  if (from >= OUTSIDE) send_frame(from, ours ? F_TAKEN : F_BOUNCE, &ref, 1, 0, 0);
  if (!ours) return;
  wlog("  (another process asks this task to run %s: its run action is a command of a module here)", name);
  asked[nasked++] = strdup(name);
}

void tasks_run_asked(void) {
  while (nasked) {
    char *name = asked[0];
    memmove(asked, asked + 1, sizeof *asked * (size_t)--nasked);
    uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
    uint32_t flags = cpu.cpsr & 0xF0000000u;
    err_t e = cli_run_file(name, "");
    memcpy(cpu.r, regs, sizeof regs);
    arm_set_flags(&cpu, flags);
    if (e) { wlog("  (%s: %s)", name, errmsg(e)); fprintf(stderr, "riscos: %s: %s\n", name, errmsg(e)); }
    free(name);
  }
}

/* The kind of the next frame that comes to a listening socket within `ms`, or 0; its first word in *word. */
static uint32_t next_kind(int l, int ms, uint32_t *word) {
  struct pollfd pf = { l, POLLIN, 0 };
  if (poll(&pf, 1, ms) <= 0) return 0;
  int c = accept(l, 0, 0); if (c < 0) return 0;
  uint32_t h[4] = { 0, 0, 0, 0 }; size_t got = 0;
  for (struct pollfd q = { c, POLLIN, 0 }; got < sizeof h && poll(&q, 1, ms) > 0;) {
    ssize_t r = read(c, (uint8_t *)h + got, sizeof h - got);
    if (r <= 0) break;
    got += (size_t)r;
  }
  close(c);
  if (word) *word = h[3];
  return got >= 3 * sizeof h[0] && h[0] == MAGIC ? h[1] : 0;
}

int tasks_offer_open(const char *host) {
  const char *d = getenv("RISCOS_TASKS_DIR");
  if (!d) d = "/tmp/riscos-tasks";
  if (!*d) return 0;
  snprintf(dir, sizeof dir, "%s", d);
  int all[MAXSLOT]; int c = list_slots(all);
  if (!c) return 0;
  memset(outfd, -1, sizeof outfd);
  uint32_t type; char name[1024];
  if (fs_type_of_host(host, &type) != 1) return 0;
  fs_ro_name(host, name, sizeof name);
  size_t nl = strlen(name);
  if (44 + nl + 1 > 256) return 0;
  /* Where what comes of it is heard. */
  int me = OUTSIDE + (int)getpid();
  struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX;
  sock_path(me, a.sun_path, sizeof a.sun_path);
  unlink(a.sun_path);
  int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (l < 0) return 0;
  if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 16)) { close(l); return 0; }
  /* Message_DataOpen, as the Filer sends it: from no task (a handle no task has), no window, the file's size, type
   * and name. */
  uint8_t m[256]; memset(m, 0, sizeof m);
  struct stat st; uint32_t size = stat(host, &st) ? 0 : (uint32_t)st.st_size;
  wrw(m, 0, (int32_t)((44 + nl + 1 + 3) & ~3u)); wrw(m, 4, (int32_t)0xFE010001u); wrw(m, 8, (int32_t)(0xFE000000u | ((uint32_t)getpid() & 0xFFFFFF)));
  wrw(m, 16, 5); wrw(m, 20, 0); wrw(m, 24, -1); wrw(m, 36, (int32_t)size); wrw(m, 40, (int32_t)(type & 0xFFF));
  memcpy(m + 44, name, nl + 1);
  int taken = 0, sent = 0;
  for (int k = 0; k < c && !sent; k++) sent = !send_msg(all[k], F_MSG, 18, 0, -1, me, all + k + 1, c - k - 1, m, rdw(m, 0));
  /* Each task has it at its next poll and passes it on at the one after. A task busy for long before it polls is not
   * waited for; one that has been given it is, while it is there (a task that ends with it does not answer). */
  for (int holder = 0; sent;) {
    uint32_t word = 0, kind = next_kind(l, 4000, &word);
    if (kind == F_TAKEN) { taken = 1; break; }
    if (kind == F_BOUNCE) break;
    if (kind == F_GIVEN) holder = (int)word;
    else if (!kind && (!holder || !tasks_alive(holder))) break;
  }
  if (verbose) fprintf(stderr, "[riscos] Message_DataOpen for %s to %d tasks: %s\n", name, c, !sent ? "none reached" : taken ? "taken" : "not taken");
  /* Nobody took it: a task whose run action for it is its module's. */
  for (int k = 0; k < c && !taken; k++) {
    uint32_t head[1] = { (uint32_t)me };
    if (send_frame(all[k], F_RUN, head, 1, (const uint8_t *)name, (uint32_t)nl)) continue;
    taken = next_kind(l, 2000, 0) == F_TAKEN;
  }
  close(l); unlink(a.sun_path);
  for (int k = 0; k <= MAXSLOT; k++) if (outfd[k] >= 0) { close(outfd[k]); outfd[k] = -1; }
  return taken;
}

/* The first Wimp_Poll of a task another started: its handle, for the starter's Wimp_StartTask. */
void tasks_first_poll(uint32_t handle) {
  const char *n = getenv("RISCOS_START_NOTE");
  if (!n || !*n) return;
  char t[140]; snprintf(t, sizeof t, "%s.new", n);
  FILE *f = fopen(t, "w");
  if (f) { fprintf(f, "%x\n", handle); if (!fclose(f)) rename(t, n); }
  unsetenv("RISCOS_START_NOTE");
}
