/* Changes to the read-only tree: what a program creates, writes or renames below the system's RISC OS tree (read-only in
 * the image) is kept instead in a shadow tree in the user's own storage, <choices>/Changes/<the path below the tree>,
 * and reads, listings and file information of those paths see the shadow first. A file is copied up whole when first
 * opened for writing (unless it is being truncated). Deleting or renaming a file of the image itself is refused, as the
 * read-only tree refuses it; one of the shadow's may be deleted (the image's own, if there was one, shows again).
 *
 * What is shadowed is a set of the tree's paths in memory, read from the shadow directory at the first call that names
 * a path in the tree (none if the directory is not there); a path outside the tree never consults it. Another program
 * started later reads the set afresh; one running at the same time sees this one's changes within a second: each
 * change touches the shadow directory's time, which is looked at once a second at most (and only while the tree is
 * being used), and the set is read again when it has moved.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "shadow.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static char tree[1024], root[1100];
static size_t tree_len;

void shadow_init(const char *the_tree, const char *choices) {
  tree_len = 0;
  if (!the_tree || !*the_tree || !choices || !*choices) return;
  snprintf(tree, sizeof tree, "%s", the_tree);
  tree_len = strlen(tree);
  while (tree_len > 1 && tree[tree_len - 1] == '/') tree[--tree_len] = 0;
  snprintf(root, sizeof root, "%s/Changes", choices);
}

static int in_tree(const char *p) { return tree_len && !strncmp(p, tree, tree_len) && (p[tree_len] == 0 || p[tree_len] == '/'); }

/* ------------------------------------------------------------------------------------------------ the set */

static char **set; static size_t cap, count;
static int loaded; static time_t looked; static struct timespec seen;

static size_t hash(const char *s) { size_t h = 5381; while (*s) h = h * 33 + (unsigned char)*s++; return h; }
static int has(const char *p) {
  if (!count) return 0;
  for (size_t i = hash(p) & (cap - 1); set[i]; i = (i + 1) & (cap - 1)) if (!strcmp(set[i], p)) return 1;
  return 0;
}
static void add(const char *p) {
  if (has(p)) return;
  if ((count + 1) * 2 > cap) {
    size_t old = cap; char **was = set;
    cap = cap ? cap * 2 : 64; set = calloc(cap, sizeof *set); count = 0;
    for (size_t i = 0; i < old; i++) if (was[i]) { size_t j = hash(was[i]) & (cap - 1); while (set[j]) j = (j + 1) & (cap - 1); set[j] = was[i]; count++; }
    free(was);
  }
  size_t j = hash(p) & (cap - 1); while (set[j]) j = (j + 1) & (cap - 1);
  set[j] = strdup(p); count++;
}
static void clear(void) {
  for (size_t i = 0; i < cap; i++) { free(set[i]); set[i] = 0; }
  count = 0;
}
/* Removing one entry from open addressing: the rest of its run put back. */
static void drop(const char *p) {
  if (!count) return;
  size_t i = hash(p) & (cap - 1);
  while (set[i] && strcmp(set[i], p)) i = (i + 1) & (cap - 1);
  if (!set[i]) return;
  free(set[i]); set[i] = 0; count--;
  for (size_t j = (i + 1) & (cap - 1); set[j]; j = (j + 1) & (cap - 1)) { char *s = set[j]; set[j] = 0; count--; size_t k = hash(s) & (cap - 1); while (set[k]) k = (k + 1) & (cap - 1); set[k] = s; count++; }
}

static void walk(const char *shadow, const char *logical) {
  DIR *d = opendir(shadow); if (!d) return;
  struct dirent *e;
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    char s[2048], l[2048];
    snprintf(s, sizeof s, "%s/%s", shadow, e->d_name); snprintf(l, sizeof l, "%s/%s", logical, e->d_name);
    add(l);
    struct stat st; if (!stat(s, &st) && S_ISDIR(st.st_mode)) walk(s, l);
  }
  closedir(d);
}

static void reload(void) {
  struct stat st;
  clear();
  if (stat(root, &st)) { seen.tv_sec = 0; seen.tv_nsec = 0; return; }
  seen = st.st_mtim;
  walk(root, tree);
}

/* Once a second at most: the shadow directory's time, and the set read again if it has moved. */
static void refresh(void) {
  time_t now = time(0);
  if (loaded && now == looked) return;
  looked = now;
  struct stat st;
  int there = !stat(root, &st);
  if (!loaded || (there ? st.st_mtim.tv_sec != seen.tv_sec || st.st_mtim.tv_nsec != seen.tv_nsec : count != 0)) reload();
  loaded = 1;
}

static void touched(void) {
  utimensat(AT_FDCWD, root, 0, 0);
  struct stat st; if (!stat(root, &st)) seen = st.st_mtim;
}

static void shadow_of(const char *p, char *out, size_t size) { snprintf(out, size, "%s%s", root, p + tree_len); }

/* ------------------------------------------------------------------------------------------------ names */

const char *shadow_read(const char *p, char *buf, size_t size) {
  if (!in_tree(p)) return p;
  refresh();
  if (has(p)) { shadow_of(p, buf, size); return buf; }
  return p;
}

static void make_parents(const char *p) {
  char l[2048], s[2200];
  snprintf(l, sizeof l, "%s", p);
  for (char *c = l + tree_len + 1; *c; c++) if (*c == '/') {
    *c = 0;
    if (!has(l)) { shadow_of(l, s, sizeof s); add(l); }
    *c = '/';
  }
  shadow_of(p, s, sizeof s);
  for (char *c = s + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(s, 0777); *c = '/'; }
}

/* Where a change to p goes: its shadow, made ready (its directories, and the image's file copied up when asked). */
static const char *for_writing(const char *p, char *buf, size_t size, int copy_up) {
  refresh();
  make_parents(p);
  shadow_of(p, buf, size);
  struct stat st;
  if (copy_up && !has(p) && lstat(buf, &st)) {          /* (one another program has just made is kept) */
    int in = open(p, O_RDONLY);
    if (in >= 0) {
      int out = open(buf, O_WRONLY | O_CREAT | O_TRUNC, 0666);
      char b[16384]; ssize_t n;
      while (out >= 0 && (n = read(in, b, sizeof b)) > 0) if (write(out, b, (size_t)n) != n) break;
      if (out >= 0) close(out);
      close(in);
    }
  }
  add(p);
  return buf;
}

/* ------------------------------------------------------------------------------------------------ the calls */

int sh_stat(const char *p, struct stat *st);
/* Whether the directory a new name goes in is there, in the image or the shadow (as creating needs it). */
static int parent_there(const char *p) {
  char d[2048]; snprintf(d, sizeof d, "%s", p);
  char *s = strrchr(d, '/'); if (!s || s == d) return 1;
  *s = 0;
  struct stat st;
  if (sh_stat(d, &st)) return 0;
  if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return 0; }
  return 1;
}

int sh_open(const char *p, int flags, int mode) {
  char b[2200];
  if (!in_tree(p)) return open(p, flags, mode);
  int writing = (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC));
  if (!writing) {
    return open(shadow_read(p, b, sizeof b), flags, mode);
  }
  struct stat st;
  if (!(flags & O_CREAT) ? sh_stat(p, &st) : !parent_there(p)) return -1;
  int fd = open(for_writing(p, b, sizeof b, !(flags & O_TRUNC)), flags, mode);
  touched();
  return fd;
}

int sh_stat(const char *p, struct stat *st) {
  char b[2200];
  if (!in_tree(p)) return stat(p, st);
  return stat(shadow_read(p, b, sizeof b), st);
}
int sh_lstat(const char *p, struct stat *st) {
  char b[2200];
  if (!in_tree(p)) return lstat(p, st);
  return lstat(shadow_read(p, b, sizeof b), st);
}
int sh_access(const char *p, int mode) { struct stat st; if (!in_tree(p)) return access(p, mode); return sh_stat(p, &st); }

int sh_mkdir(const char *p, int mode) {
  char b[2200]; struct stat st;
  if (!in_tree(p)) return mkdir(p, mode);
  if (!sh_stat(p, &st)) { errno = EEXIST; return -1; }
  if (!parent_there(p)) return -1;
  int e = mkdir(for_writing(p, b, sizeof b, 0), mode);
  touched();
  return e;
}

/* Removing: only what the shadow holds; a name of the image itself is read-only. */
static int removing(const char *p, int dir) {
  char b[2200];
  refresh();
  if (!has(p)) { errno = EROFS; return -1; }
  shadow_of(p, b, sizeof b);
  int e = dir ? rmdir(b) : unlink(b);
  if (!e) { drop(p); touched(); }
  return e;
}
int sh_unlink(const char *p) { return in_tree(p) ? removing(p, 0) : unlink(p); }
int sh_rmdir(const char *p) { return in_tree(p) ? removing(p, 1) : rmdir(p); }

static void drop_below(const char *p) {
  size_t n = strlen(p), k = 0;
  char **gone = malloc(sizeof *gone * (count + 1));
  for (size_t i = 0; i < cap; i++) if (set[i] && !strncmp(set[i], p, n) && (set[i][n] == 0 || set[i][n] == '/')) gone[k++] = strdup(set[i]);
  for (size_t i = 0; i < k; i++) { drop(gone[i]); free(gone[i]); }
  free(gone);
}
static void add_below(const char *shadow, const char *logical) { add(logical); struct stat st; if (!stat(shadow, &st) && S_ISDIR(st.st_mode)) walk(shadow, logical); }

int sh_rename(const char *a, const char *b) {
  int ta = in_tree(a), tb = in_tree(b);
  if (!ta && !tb) return rename(a, b);
  char sa[2200], sb[2200];
  if (ta) { refresh(); if (!has(a)) { errno = EROFS; return -1; } shadow_of(a, sa, sizeof sa); }
  else snprintf(sa, sizeof sa, "%s", a);
  const char *to = tb ? for_writing(b, sb, sizeof sb, 0) : b;
  if (tb) drop(b);                       /* (added by for_writing: the name is the renamed object's below) */
  int e = rename(sa, to);
  if (!e) { if (ta) drop_below(a); if (tb) add_below(to, b); touched(); }
  else if (tb) { struct stat st; if (!lstat(to, &st)) add(b); }
  return e;
}

/* A directory of the tree: the shadow's names first, then the image's not among them. */
struct ShDir { DIR *d[2]; int i; char **names; int n; };
ShDir *sh_opendir(const char *p) {
  ShDir *s = calloc(1, sizeof *s);
  if (in_tree(p)) {
    refresh();
    if (has(p) || (count && !p[tree_len])) { char b[2200]; shadow_of(p, b, sizeof b); s->d[0] = opendir(b); }
  }
  s->d[1] = opendir(p);
  if (!s->d[0] && !s->d[1]) { free(s); return 0; }
  return s;
}
struct dirent *sh_readdir(ShDir *s) {
  struct dirent *e;
  for (; s->i < 2; s->i++) {
    if (!s->d[s->i]) continue;
    while ((e = readdir(s->d[s->i]))) {
      if (s->i == 0) { s->names = realloc(s->names, sizeof *s->names * (size_t)(s->n + 1)); s->names[s->n++] = strdup(e->d_name); return e; }
      int dup = 0; for (int k = 0; k < s->n && !dup; k++) dup = !strcmp(s->names[k], e->d_name);
      if (!dup) return e;
    }
  }
  return 0;
}
void sh_closedir(ShDir *s) {
  for (int k = 0; k < 2; k++) if (s->d[k]) closedir(s->d[k]);
  for (int k = 0; k < s->n; k++) free(s->names[k]);
  free(s->names); free(s);
}
