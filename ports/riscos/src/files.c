/* FileSwitch over OSSys's files: RISC OS names (. and / swapped, $, @, ^, path variables) onto host paths, file
 * types as the ,xxx suffix (or from the extension), and ResourceFS in memory. OS_File, OS_Find, OS_GBPB, OS_Args,
 * OS_BGet, OS_BPut, OS_FSControl. A name that runs into an image file of a type an image filing system in a module
 * takes (imagefs.c) goes on inside the image: what lies there, and changing it, is the image filing system's.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "imagefs.h"
#include "shadow.h"
#include "addon.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

char fs_root[1024] = "/home";
char fs_csd[1024] = "/home";
static char fs_psd[1024];
/* A current directory inside an image (*Dir into an archive): its image filing system + 1 (0: the current directory is
 * fs_csd, a host directory), the image file and the path inside it. */
static int csd_img; static char csd_img_host[2048], csd_img_inner[512];

/* The areas made on first write (by design): the emulated system's choices,
 * /home/!Boot/Choices/emulators/RISCOS (Choices$Write), and the scrap directory, /tmp/riscos-scrap (Wimp$ScrapDir).
 * Nothing is made at start: a name below either may pass through directories that are not there yet, and whatever
 * creates a file or a directory there makes the missing ones first. */
static char auto_dir[2][1024];

static int under(const char *p, const char *d) { size_t n = strlen(d); return n && !strncmp(p, d, n) && (p[n] == 0 || p[n] == '/'); }
static int in_auto(const char *p) {
  for (int i = 0; i < 2; i++) if (*auto_dir[i] && (under(p, auto_dir[i]) || under(auto_dir[i], p))) return 1;
  return 0;
}
static void make_parents(const char *host) {
  int any = 0;
  for (int i = 0; i < 2; i++) if (*auto_dir[i] && under(host, auto_dir[i])) any = 1;
  if (!any) return;
  char d[2048]; snprintf(d, sizeof d, "%s", host);
  for (char *s = d + 1; *s; s++) if (*s == '/') { *s = 0; sh_mkdir(d, 0777); *s = '/'; }
}

void fs_set_areas(const char *choices, const char *scrap) {
  snprintf(auto_dir[0], sizeof auto_dir[0], "%s", choices ? choices : "");
  snprintf(auto_dir[1], sizeof auto_dir[1], "%s", scrap ? scrap : "");
  /* The system's tree is read-only: what a program changes in it is kept beside the choices (shadow.c).
   * RISCOS_SHADOW_TREE names another tree (the image's build, the tests), and set empty, none. */
  const char *tree = getenv("RISCOS_SHADOW_TREE");
  shadow_init(tree ? tree : RISCOS_SYSTEM_DIR, choices);
}

#define FS_HOST 0x99                 /* the filing system number we report (HostFS's) */
#define FS_RES 0x2E                  /* ResourceFS's */
#define TYPE_DIR 0x1000u
#define TYPE_UNTYPED 0xFFFFFFFFu

/* ------------------------------------------------------------------------------------------------ types */

static const struct { const char *ext; uint32_t type; } ext_types[] = {
  { "txt", 0xFFF }, { "text", 0xFFF }, { "c", 0xFFF }, { "h", 0xFFF }, { "md", 0xFFF }, { "json", 0xFFF }, { "csv", 0xDFE },
  { "py", 0xFFF }, { "sh", 0xFFF }, { "ts", 0xFFF }, { "js", 0xFFF }, { "xml", 0xF80 }, { "css", 0xF79 }, { "log", 0xFFF },
  { "html", 0xFAF }, { "htm", 0xFAF }, { "png", 0xB60 }, { "jpg", 0xC85 }, { "jpeg", 0xC85 }, { "gif", 0x695 },
  { "pdf", 0xADF }, { "zip", 0xA91 }, { "svg", 0xAAD }, { "ps", 0xFF5 }, { "bmp", 0x69C }, { "wav", 0xFB1 },
  { "mp3", 0x1AD }, { "tar", 0xC46 }, { "gz", 0xF89 }, { 0, 0 },
};

/* A file of RISC OS's with load and execution addresses rather than a type, kept on the computer's disc as
 * RPCEmu's HostFS keeps one: name,llllllll-eeeeeeee. The suffix's length (18), with the addresses, or 0. */
static int untyped_suffix(const char *leaf, size_t n, uint32_t *load, uint32_t *exec) {
  if (n <= 18 || leaf[n - 18] != ',' || leaf[n - 9] != '-') return 0;
  for (size_t i = n - 17; i < n; i++) if (i != n - 9 && !isxdigit((unsigned char)leaf[i])) return 0;
  if (load) *load = (uint32_t)strtoul(leaf + n - 17, 0, 16);
  if (exec) *exec = (uint32_t)strtoul(leaf + n - 8, 0, 16);
  return 18;
}

/* The type a host name carries: its ,xxx suffix, else its extension's, else data; untyped with the suffix above.
 * *suffixed is the length of the suffix, or 0. */
static uint32_t type_of_name(const char *leaf, int *suffixed) {
  size_t n = strlen(leaf);
  if (suffixed) *suffixed = 0;
  { int k = untyped_suffix(leaf, n, 0, 0); if (k) { if (suffixed) *suffixed = k; return TYPE_UNTYPED; } }
  if (n > 4 && leaf[n - 4] == ',' && isxdigit((unsigned char)leaf[n - 3]) && isxdigit((unsigned char)leaf[n - 2]) && isxdigit((unsigned char)leaf[n - 1])) {
    if (suffixed) *suffixed = 4;
    return (uint32_t)strtoul(leaf + n - 3, 0, 16);
  }
  const char *dot = strrchr(leaf, '.');
  if (dot && dot != leaf) for (int i = 0; ext_types[i].ext; i++) if (!strcasecmp(dot + 1, ext_types[i].ext)) return ext_types[i].type;
  return 0xFFD;
}

int fs_type_of_host(const char *host, uint32_t *type) {
  struct stat st;
  if (sh_stat(host, &st)) return 0;
  const char *leaf = strrchr(host, '/'); leaf = leaf ? leaf + 1 : host;
  if (S_ISDIR(st.st_mode)) { *type = TYPE_DIR; return 2; }
  *type = type_of_name(leaf, 0);
  return 1;
}

uint32_t fs_type_of_leaf(const char *leaf) { return type_of_name(leaf, 0); }

/* A host leaf as RISC OS shows it: the suffix gone, dots as slashes. */
static void ro_leaf(const char *host, char *out, int size) {
  int suff; type_of_name(host, &suff);
  size_t n = strlen(host); n -= (size_t)suff;
  int o = 0;
  for (size_t i = 0; i < n && o < size - 1; i++) out[o++] = host[i] == '.' ? '/' : host[i] == ' ' ? '\xA0' : host[i];
  out[o] = 0;
}

/* A host path as a RISC OS name, as the Wimp's messages carry one: under the root "$." and its components (their
 * suffixes gone, dots as slashes); elsewhere "Unix:/" and the components likewise (Unix:/usr.share.Leaf), so that the
 * directory of any name (up to its last '.', where a program finds its Obey$Dir's leaf) is a RISC OS name too. When
 * the first component has a dot itself, "Unix:" and the host directory, then the leaf. */
void fs_ro_name(const char *host, char *out, int size) {
  size_t rl = strlen(fs_root);
  while (rl > 1 && fs_root[rl - 1] == '/') rl--;
  int under = !strcmp(fs_root, "/") ? host[0] == '/' : !strncmp(host, fs_root, rl) && (host[rl] == '/' || !host[rl]);
  char leaf[256];
  if (under) {
    const char *p = !strcmp(fs_root, "/") ? host : host + rl;
    int o = snprintf(out, (size_t)size, "$");
    while (*p == '/') p++;
    while (*p && o < size - 1) {
      size_t n = strcspn(p, "/"); char comp[256]; if (n >= sizeof comp) n = sizeof comp - 1;
      memcpy(comp, p, n); comp[n] = 0;
      ro_leaf(comp, leaf, sizeof leaf);
      o += snprintf(out + o, (size_t)(size - o), ".%s", leaf);
      p += n; while (*p == '/') p++;
    }
    return;
  }
  const char *s = strrchr(host, '/');
  if (!s) { snprintf(out, (size_t)size, "%s", host); return; }
  const char *p = host; while (*p == '/') p++;
  if (host[0] == '/' && *p && !memchr(p, '.', strcspn(p, "/"))) {
    int o = snprintf(out, (size_t)size, "Unix:/");
    for (int first = 1; *p && o < size - 1; first = 0) {
      size_t n = strcspn(p, "/"); char comp[256]; if (n >= sizeof comp) n = sizeof comp - 1;
      memcpy(comp, p, n); comp[n] = 0;
      ro_leaf(comp, leaf, sizeof leaf);
      o += snprintf(out + o, (size_t)(size - o), "%s%s", first ? "" : ".", leaf);
      p += n; while (*p == '/') p++;
    }
    return;
  }
  ro_leaf(s + 1, leaf, sizeof leaf);
  /* "Unix:" takes the host directory up to the last '/' before the first '.': a directory with a dot in its name
   * (/tmp/served/a.zip) goes after it as RISC OS names, from the one before it (Unix:/tmp/served.a/zip.leaf). */
  const char *dotted = memchr(host, '.', (size_t)(s - host));
  const char *from = 0;
  if (dotted) for (const char *q = host; q < dotted; q++) if (*q == '/') from = q;   /* the '/' before the dotted name */
  if (from && from > host) {
    const char *prev = from - 1; while (prev > host && *prev != '/') prev--;
    int o = snprintf(out, (size_t)size, "Unix:%.*s", (int)(prev - host + 1), host);
    for (const char *p = prev + 1; p < s && o < size - 1;) {
      size_t n = strcspn(p, "/"); if (p + n > s) n = (size_t)(s - p);
      char comp[256], rl[256]; if (n >= sizeof comp) n = sizeof comp - 1;
      memcpy(comp, p, n); comp[n] = 0; ro_leaf(comp, rl, sizeof rl);
      o += snprintf(out + o, (size_t)(size - o), "%s%s", p == prev + 1 ? "" : ".", rl);
      p += n; while (p < s && *p == '/') p++;
    }
    if (o < size - 1) snprintf(out + o, (size_t)(size - o), ".%s", leaf);
    return;
  }
  snprintf(out, (size_t)size, "Unix:%.*s.%s", (int)(s - host), host, leaf);
}

/* A RISC OS leaf as a host name: slashes as dots (a hard space as a space). */
static void host_leaf(const char *ro, char *out, int size) {
  int o = 0;
  for (const char *p = ro; *p && o < size - 1; p++) out[o++] = *p == '/' ? '.' : (unsigned char)*p == 0xA0 ? ' ' : *p;
  out[o] = 0;
}

/* RISC OS wildcards in a leaf: * and #, case-insensitive. */
static int wild(const char *pat, const char *s) {
  if (!*pat) return !*s;
  if (*pat == '*') { for (;; s++) { if (wild(pat + 1, s)) return 1; if (!*s) return 0; } }
  if (!*s) return 0;
  if (*pat != '#' && tolower((unsigned char)*pat) != tolower((unsigned char)*s)) return 0;
  return wild(pat + 1, s + 1);
}
int fs_wild(const char *pat, const char *s) { return wild(pat, s); }

/* Finds a RISC OS leaf in a host directory: the name itself, else a case-insensitive match with or without a
 * suffix. Writes the host leaf. */
static int find_leaf(const char *dir, const char *roleaf, char *found, int size) {
  char want[512]; host_leaf(roleaf, want, sizeof want);
  char path[2048]; struct stat st;
  snprintf(path, sizeof path, "%s/%s", dir, want);
  int has_wild = strchr(roleaf, '*') || strchr(roleaf, '#');
  if (!has_wild && !sh_lstat(path, &st)) { snprintf(found, (size_t)size, "%s", want); return 1; }
  ShDir *d = sh_opendir(dir); if (!d) return 0;
  struct dirent *e; int ok = 0;
  while ((e = sh_readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    char r[512]; ro_leaf(e->d_name, r, sizeof r);
    if (has_wild ? wild(roleaf, r) : (!strcasecmp(r, roleaf) || !strcasecmp(e->d_name, want))) { snprintf(found, (size_t)size, "%s", e->d_name); ok = 1; break; }
  }
  sh_closedir(d);
  return ok;
}

/* ------------------------------------------------------------------------------------------------ ResourceFS */

static uint32_t res_blocks[64]; static int nres;

void resfs_register(uint32_t block) { if (nres < 64) res_blocks[nres++] = block; }
void resfs_deregister(uint32_t block) {
  for (int i = 0; i < nres; i++) if (res_blocks[i] == block) { res_blocks[i] = res_blocks[--nres]; return; }
}

/* Finds a file (or, when dir is set, a directory as a prefix) in ResourceFS. path is below $, dot-separated. */
static int res_find(const char *path, uint32_t *entry, int *isdir) {
  size_t pl = strlen(path);
  for (int b = nres - 1; b >= 0; b--) {
    for (uint32_t e = res_blocks[b];;) {
      uint32_t next = mem_rd32(e); if (!next) break;
      char name[256]; mem_str(name, sizeof name, e + 20, 1);
      if (!strcasecmp(name, path)) { *entry = e; *isdir = 0; return 1; }
      if (pl == 0 || (strlen(name) > pl && !strncasecmp(name, path, pl) && name[pl] == '.')) { *entry = e; *isdir = 1; return 1; }
      e += next;
    }
  }
  return 0;
}
static uint32_t res_data(uint32_t e) { char name[256]; int n = mem_str(name, sizeof name, e + 20, 1); return e + 20 + (((uint32_t)n + 4) & ~3u) + 4; }
static uint32_t res_len(uint32_t e) { return mem_rd32(e + 12); }

/* ------------------------------------------------------------------------------------------------ names */

/* An object: in ResourceFS (res), a host file or directory (host), or inside an image file (img, the image filing
 * system's number + 1; host the image file and inner the path within it, "" for the image itself). */
typedef struct { int res, img; char host[2048]; char respath[512]; uint32_t entry; char inner[512]; } Obj;

/* The image filing system a host file is an image for, + 1; 0 if none (or no file). */
static int image_of(const char *host) {
  struct stat st;
  if (sh_stat(host, &st) || !S_ISREG(st.st_mode)) return 0;
  const char *leaf = strrchr(host, '/');
  return imagefs_for_type(type_of_name(leaf ? leaf + 1 : host, 0)) + 1;
}

/* Splits off a filing system or path variable prefix ("Name:"). Returns the rest. */
static err_t resolve(const char *name, Obj *o, int must_exist, int depth);
static err_t resolve_in(const char *base_host, const char *rest, Obj *o, int must_exist);

/* A place inside an image: `rest` (dot-separated) below `base` within it. "^" climbs, and above the image's root goes
 * on in the host directory that holds the image file. */
static err_t resolve_in_image(int img, const char *image, const char *base, const char *rest, Obj *o, int must_exist) {
  char inner[512]; snprintf(inner, sizeof inner, "%s", base);
  for (const char *p = rest; *p;) {
    const char *dot = strchr(p, '.');
    size_t n = dot ? (size_t)(dot - p) : strlen(p);
    char comp[256]; if (n >= sizeof comp) n = sizeof comp - 1;
    memcpy(comp, p, n); comp[n] = 0;
    if (!strcmp(comp, "^")) {
      char *s = strrchr(inner, '.');
      if (s) *s = 0;
      else if (*inner) *inner = 0;
      else {
        char dir[2048]; snprintf(dir, sizeof dir, "%s", image);
        char *sl = strrchr(dir, '/'); if (sl && sl != dir) *sl = 0;
        return resolve_in(dir, dot ? dot + 1 : "", o, must_exist);
      }
    } else if (*comp && strcmp(comp, "@")) {
      size_t l = strlen(inner); snprintf(inner + l, sizeof inner - l, "%s%s", l ? "." : "", comp);
    }
    if (!dot) break;
    p = dot + 1;
  }
  memset(o, 0, sizeof *o); o->img = img;
  snprintf(o->host, sizeof o->host, "%s", image); snprintf(o->inner, sizeof o->inner, "%s", inner);
  return 0;
}

/* Set while a name is only canonicalised (OS_FSControl 37): as on RISC OS, the directories it names need not exist. */
static int names_only;

static err_t resolve_in(const char *base_host, const char *rest, Obj *o, int must_exist) {
  /* rest: dot-separated RISC OS components below base_host. */
  char cur[2048]; snprintf(cur, sizeof cur, "%s", base_host);
  const char *p = rest;
  while (*p) {
    const char *dot = strchr(p, '.');
    size_t n = dot ? (size_t)(dot - p) : strlen(p);
    char comp[512]; if (n >= sizeof comp) n = sizeof comp - 1;
    memcpy(comp, p, n); comp[n] = 0;
    if (!strcmp(comp, "^")) { char *s = strrchr(cur, '/'); if (s && s != cur && strlen(cur) > strlen(fs_root)) *s = 0; }
    else if (!strcmp(comp, "@")) snprintf(cur, sizeof cur, "%s", fs_csd);
    else if (!strcmp(comp, "$") || !strcmp(comp, "&")) snprintf(cur, sizeof cur, "%s", fs_root);
    else if (!strcmp(comp, "%")) { char lib[2048]; snprintf(lib, sizeof lib, "%s/Library", fs_root); snprintf(cur, sizeof cur, "%s", lib); }
    else if (!strcmp(comp, "\\")) snprintf(cur, sizeof cur, "%s", fs_psd[0] ? fs_psd : fs_csd);
    else if (*comp) {
      char leaf[512];
      if (find_leaf(cur, comp, leaf, sizeof leaf)) {
        size_t l = strlen(cur); snprintf(cur + l, sizeof cur - l, "%s%s", l && cur[l - 1] == '/' ? "" : "/", leaf);   /* (with $ at /, one slash) */
        /* An image file with more of the name after it: the rest is inside the image. */
        int img;
        if (dot && imagefs_any() && (img = image_of(cur))) return resolve_in_image(img, cur, "", dot + 1, o, must_exist);
      }
      else {
        char h[512]; host_leaf(comp, h, sizeof h);
        size_t l = strlen(cur); snprintf(cur + l, sizeof cur - l, "%s%s", l && cur[l - 1] == '/' ? "" : "/", h);
        if (must_exist || (dot && !in_auto(cur) && !names_only)) return mkerr(0xD6, "File '%s' not found", comp);
      }
    }
    if (!dot) break;
    p = dot + 1;
  }
  o->res = 0; snprintf(o->host, sizeof o->host, "%s", cur);
  o->img = imagefs_any() ? image_of(cur) : 0;
  return 0;
}

/* Whether an object is inside an image (not the image file itself): what changes it is the image filing system's. */
static int in_img(const Obj *o) { return o->img && o->inner[0]; }

static int is_fs_name(const char *s) {
  static const char *names[] = { "HostFS", "ADFS", "SCSI", "SCSIFS", "SDFS", "RAM", "RAMFS", "IDEFS", "Net", "NetFS", "ShareFS", "DOSFS", "CDFS", "RISCOS", 0 };
  for (int i = 0; names[i]; i++) if (!strcasecmp(names[i], s)) return 1;
  return 0;
}

static err_t resolve(const char *name, Obj *o, int must_exist, int depth) {
  while (*name == ' ') name++;
  memset(o, 0, sizeof *o);
  /* A name in quotes, as BASIC's run action passes it ("BASIC -quit "%0""): FileSwitch takes it without them. Spaces
   * after a name end it (an Obey line's "Run <App$Dir>.!RunImage %*0" with no parameters leaves one, and an emulator
   * looks the file up by the line's text): a RISC OS name has none (a host's space is a hard space in it). */
  char unq[1024];
  size_t nl = strlen(name);
  if (*name != '"' && *name != '/' && strncasecmp(name, "Unix:", 5) && strchr(name, ' ')) {
    /* FileSwitch ends a name at a space, so what follows it on a command line is left alone: a utility that hands
     * OS_File its whole tail ("IfExists <dir> Then ...") asks about the name alone. (A host path, from '/', keeps
     * its spaces, as does a Unix: name, whose directory is the host's.) */
    snprintf(unq, sizeof unq, "%s", name);
    *strchr(unq, ' ') = 0;
    name = unq;
  } else if (nl && name[nl - 1] == ' ' && *name != '"') {
    snprintf(unq, sizeof unq, "%s", name);
    while (nl && unq[nl - 1] == ' ') unq[--nl] = 0;
    name = unq;
  } else if (*name == '"') {
    snprintf(unq, sizeof unq, "%s", name + 1);
    char *q = strchr(unq, '"'); if (q) *q = 0;
    name = unq;
  }
  if (!*name) return mkerr(0xCC, "Bad name");
  /* System variables in the name, as FileSwitch expands them (<Wimp$Scrap>, <Choices$Write>.App.Choices). */
  char ex[1024];
  if (strchr(name, '<') && depth < 8) {
    int l; if (!gstrans(name, ex, sizeof ex - 1, 0x80000000, &l)) { ex[l] = 0; if (strcmp(ex, name)) return resolve(ex, o, must_exist, depth + 1); }
  }
  /* A host path given as one (a Terminal user's): absolute and under the root, or relative with a slash. */
  /* A filing system's special field, "Name#special:$.path", as SparkFS and ArcFS name what is inside an archive
   * (SparkFS#$.Downloads.a/zip:$.dir): when Name is a filing system a module registered that also registered an image
   * filing system, it is the same place as the archive's own name with the path after it. The special field may hold
   * colons itself (Unix:/...): the path starts after the last ":$", else the last colon. */
  const char *hash = strchr(name, '#'), *colon1 = strchr(name, ':');
  if (hash && colon1 && hash < colon1 && imagefs_any()) {
    char fsname[64]; size_t n = (size_t)(hash - name);
    if (n < sizeof fsname) {
      memcpy(fsname, name, n); fsname[n] = 0;
      int by = imagefs_of_plain(fsname);
      if (by != -2) {
        const char *end = 0; for (const char *q = hash; (q = strstr(q, ":$")); q++) end = q;
        if (!end) end = strrchr(name, ':');
        char special[1024]; n = (size_t)(end - hash - 1); if (n >= sizeof special) n = sizeof special - 1;
        memcpy(special, hash + 1, n); special[n] = 0;
        Obj t; err_t e = resolve(special, &t, 1, depth + 1); if (e) return e;
        if (t.res || (t.img && t.inner[0])) return mkerr(0xD6, "'%s' is not an archive this can open", special);
        int img = t.img ? t.img : by + 1;
        if (!img) return mkerr(0xD6, "'%s' is not an archive %s can open", special, fsname);
        const char *rest = end + 1; if (*rest == '$') rest++; if (*rest == '.') rest++;
        return resolve_in_image(img, t.host, "", rest, o, must_exist);
      }
    }
  }
  /* A prefix "Name:" or "Name::disc." */
  const char *colon = strchr(name, ':');
  if (colon && colon > name) {
    char pre[64]; size_t n = (size_t)(colon - name); if (n >= sizeof pre) n = sizeof pre - 1;
    memcpy(pre, name, n); pre[n] = 0;
    const char *rest = colon + 1;
    if (!strcasecmp(pre, "Resources") || !strcasecmp(pre, "ResourceFS")) {
      if (*rest == ':') { rest++; const char *d = strchr(rest, '.'); rest = d ? d + 1 : rest + strlen(rest); }
      if (*rest == '$') rest++;
      if (*rest == '.') rest++;
      int isdir;
      /* The ROM's applications (Apps.!Edit, !Draw, ...) are modules of the same names that put their files into
       * ResourceFS when they start; in a ROM they all start at power-on, here when their directory is first named. */
      if (!strncasecmp(rest, "Apps.!", 6)) {
        char app[64]; size_t n = strcspn(rest + 5, "."); if (n >= sizeof app) n = sizeof app - 1;
        memcpy(app, rest + 5, n); app[n] = 0;
        if (module_ensure(app) && verbose) fprintf(stderr, "[riscos] no module %s for Resources:$.Apps\n", app);
      }
      o->res = 1; snprintf(o->respath, sizeof o->respath, "%s", rest);
      if (!res_find(rest, &o->entry, &isdir)) { if (must_exist) return mkerr(0xD6, "File '%s' not found", name); o->entry = 0; return 0; }
      if (isdir) o->entry = 0xFFFFFFFFu;
      return 0;
    }
    if (!strcasecmp(pre, "Unix")) {                /* a host directory, then RISC OS components: Unix:/a/b/Rest.Of */
      /* The host part ends at the last '/' before the first '.', so the RISC OS part may hold names with '/'. A '.'
       * just after a '/' starts a host name (/workspace/.cache), never a RISC OS one, which is never empty. */
      const char *dot = strchr(rest, '.'), *s = 0;
      while (dot && dot > rest && dot[-1] == '/') dot = strchr(dot + 1, '.');
      for (const char *q = rest; *q && (!dot || q < dot); q++) if (*q == '/') s = q;
      if (!s) return resolve_in(fs_csd, rest, o, must_exist);
      char base[1024]; size_t n = (size_t)(s - rest); if (n >= sizeof base) n = sizeof base - 1;
      memcpy(base, rest, n); base[n] = 0;
      return resolve_in(*base ? base : "/", s + 1, o, must_exist);
    }
    /* FileSwitch's null: device, whatever follows it: what is written there is thrown away, and reading it finds its
     * end at once (a C program's "> null:Log" on its command line). */
    if (!strcasecmp(pre, "null")) { o->res = 0; snprintf(o->host, sizeof o->host, "/dev/null"); return 0; }
    /* SystemDevices' printer: (and printer#<stream>:): what is written there is a print job, kept in a file of /tmp
     * and handed to OSSys's lpr when it is closed (print.c). */
    if (!strcasecmp(pre, "printer") || !strncasecmp(pre, "printer#", 8)) { o->res = 0; snprintf(o->host, sizeof o->host, "printer:"); return 0; }
    if (is_fs_name(pre)) {
      if (*rest == ':') { rest++; const char *d = strchr(rest, '.'); rest = d ? d + 1 : rest + strlen(rest); if (*rest == '$') rest++; if (*rest == '.') rest++; return resolve_in(fs_root, rest, o, must_exist); }
      return resolve_in(fs_csd, rest, o, must_exist);
    }
    /* A path variable: try each element. */
    char var[80]; snprintf(var, sizeof var, "%s$Path", pre);
    const char *path = vars_get(var, 1);
    if (!path) return mkerr(0xD6, "Path variable %s not found", var);
    if (depth > 8) return mkerr(0xD6, "Path too deeply nested");
    char copy[1024]; snprintf(copy, sizeof copy, "%s", path);
    err_t last = 0;
    for (char *el = copy; el;) {
      char *comma = strchr(el, ','); if (comma) *comma = 0;
      char full[2048]; snprintf(full, sizeof full, "%s%s", el, rest);
      Obj t;
      err_t e = resolve(*full ? full : "@", &t, 1, depth + 1);
      if (!e && (t.res ? t.entry != 0 : sh_access(t.host, F_OK) == 0)) { *o = t; return 0; }
      last = e;
      el = comma ? comma + 1 : 0;
    }
    if (must_exist) return last ? last : mkerr(0xD6, "File '%s' not found", name);
    char first[1024]; snprintf(first, sizeof first, "%s", path); char *c = strchr(first, ','); if (c) *c = 0;
    char full[2048]; snprintf(full, sizeof full, "%s%s", first, rest);
    return resolve(full, o, 0, depth + 1);
  }
  if (name[0] == '$' && (name[1] == '.' || !name[1])) return resolve_in(fs_root, name[1] ? name + 2 : "", o, must_exist);
  if (csd_img && name[0] != '/') return resolve_in_image(csd_img, csd_img_host, csd_img_inner, name, o, must_exist);
  err_t e = resolve_in(fs_csd, name, o, must_exist);
  if (e || (must_exist && sh_access(o->host, F_OK))) {
    /* Not a RISC OS name that exists: a host path under the root, as typed at a Unix prompt. */
    char h[2048];
    if (name[0] == '/') snprintf(h, sizeof h, "%s", name); else snprintf(h, sizeof h, "%s/%s", fs_csd, name);
    if (!sh_access(h, F_OK) && !strncmp(h, fs_root, strlen(fs_root))) { o->res = 0; snprintf(o->host, sizeof o->host, "%s", h); return 0; }
  }
  return e;
}

err_t fs_resolve(const char *roname, char *host, int size, uint32_t *type, int must_exist) {
  Obj o; err_t e = resolve(roname, &o, must_exist, 0);
  if (e) return e;
  if (o.res) return mkerr(0xD6, "'%s' is in ResourceFS", roname);
  if (o.img && o.inner[0]) return mkerr(0xD6, "'%s' is inside an image", roname);
  snprintf(host, (size_t)size, "%s", o.host);
  if (type && !fs_type_of_host(host, type)) *type = 0xFFD;
  return 0;
}

/* The host name a new file of a type should have: its suffix added unless the extension says as much. */
static void typed_name(const char *host, uint32_t type, char *out, int size) {
  char base[2048]; snprintf(base, sizeof base, "%s", host);
  char *leaf = strrchr(base, '/'); leaf = leaf ? leaf + 1 : base;
  int suff; type_of_name(leaf, &suff);
  if (suff) leaf[strlen(leaf) - (size_t)suff] = 0;
  uint32_t implied = type_of_name(leaf, 0);
  /* A zip file is typed Archive (&DDC) by RISC OS's zip and Zip (&A91) by others: ".zip" stands for either. */
  if (type == TYPE_UNTYPED || implied == type || (implied == 0xA91 && type == 0xDDC)) snprintf(out, (size_t)size, "%s", base);
  else snprintf(out, (size_t)size, "%s,%03x", base, type & 0xFFF);
}

/* Load and execution addresses of a host file: typed and stamped with its modification time. */
static void stamp(const struct stat *st, uint32_t type, uint32_t *load, uint32_t *exec) {
  uint64_t cs = ((uint64_t)st->st_mtime + 2208988800ull) * 100;
  *load = 0xFFF00000u | ((type & 0xFFF) << 8) | (uint32_t)((cs >> 32) & 0xFF);
  *exec = (uint32_t)cs;
}
static uint32_t attrs(const struct stat *st) {
  uint32_t a = 0;
  if (st->st_mode & S_IRUSR) a |= 1;
  if (st->st_mode & S_IWUSR) a |= 2;
  if (st->st_mode & S_IROTH) a |= 0x10;
  if (st->st_mode & S_IWOTH) a |= 0x20;
  return a;
}

/* Catalogue information: the object type (0 none, 1 file, 2 directory), load, exec, length, attributes, type. */
typedef struct { uint32_t kind, load, exec, len, attr, type; } Cat;
static void catinfo(const Obj *o, Cat *c) {
  memset(c, 0, sizeof *c);
  if (o->res) {
    if (!o->entry) return;
    if (o->entry == 0xFFFFFFFFu) { c->kind = 2; c->type = TYPE_DIR; c->attr = 0x11; return; }
    c->kind = 1; c->load = mem_rd32(o->entry + 4); c->exec = mem_rd32(o->entry + 8); c->len = res_len(o->entry);
    c->attr = mem_rd32(o->entry + 16); c->type = (c->load >> 20) == 0xFFF ? (c->load >> 8) & 0xFFF : TYPE_UNTYPED;
    return;
  }
  if (o->img && o->inner[0]) {
    ImgCat ic; if (imagefs_info(o->img - 1, o->host, o->inner, &ic) || !ic.kind) return;
    c->kind = ic.kind; c->load = ic.load; c->exec = ic.exec; c->len = ic.len; c->attr = ic.attr;
    c->type = ic.kind == 2 ? TYPE_DIR : (ic.load >> 20) == 0xFFF ? (ic.load >> 8) & 0xFFF : TYPE_UNTYPED;
    return;
  }
  struct stat st;
  if (sh_stat(o->host, &st)) return;
  const char *leaf = strrchr(o->host, '/'); leaf = leaf ? leaf + 1 : o->host;
  if (S_ISDIR(st.st_mode)) {
    c->kind = 2; c->type = TYPE_DIR; c->attr = attrs(&st) & ~2u;
    stamp(&st, 0xFFD, &c->load, &c->exec); c->load &= ~0x000FFF00u; c->load |= 0x000FFD00u;
    return;
  }
  c->kind = o->img ? 3 : 1;                         /* (3: an image file, both a file and a directory) */
  c->type = type_of_name(leaf, 0); c->len = (uint32_t)st.st_size; c->attr = attrs(&st);
  if (c->type == TYPE_UNTYPED) untyped_suffix(leaf, strlen(leaf), &c->load, &c->exec);
  else stamp(&st, c->type, &c->load, &c->exec);
}

/* ------------------------------------------------------------------------------------------------ open files */

/* owned: data is an RMA block of ours. held: an image file's, which the image filing system holds (not closed by a
 * close of all files). img: a file inside an image open for writing, its image filing system + 1, the image file and
 * the path inside: written whole into the image when it is closed (data, ext; cap the block's size). */
/* nul: FileSwitch's null: device, with no file behind it. */
/* mem: an image file being written whose filing system cannot read a file open for writing (a connected host folder):
 * held here whole while it is open (memlen, memcap), and written back whole when it is closed, if it changed. */
/* OS_BGet's read-ahead: a host file read a byte at a time is read RB_SIZE bytes at a time into its handle's buffer
 * (bytes rbat to rbat + rblen of the file). Anything that may change a host file (a write or an extent set through any
 * handle, OS_File, OS_FSControl, an open) counts up files_gen, and a buffer read before is not used again. */
#define RB_SIZE 65536u
static uint32_t files_gen = 1;
#define FILES_CHANGED() (files_gen++)

typedef struct { int used, fd, res; uint32_t data, ext, ptr; int write, owned, held, img; uint32_t cap; char *img_host, *img_inner; uint8_t *mem; uint32_t memlen, memcap; int memdirty; int nul, print; uint8_t *rb; uint32_t rbat, rblen, rbgen; char name[2048]; } Handle;
static Handle handles[256];

static err_t hclosed(void) { return mkerr(0xDE, "Channel not open"); }
static Handle *hget(uint32_t h) { return h > 0 && h < 256 && handles[h].used ? &handles[h] : 0; }

static err_t hclose(Handle *h) {
  err_t e = 0;
  free(h->rb); h->rb = 0; h->rblen = 0;
  if (h->img) {
    /* (Typed and stamped now, keeping the type it had.) */
    uint32_t load = 0xFFF00000u | (0xFFDu << 8), exec = 0; ImgCat c;
    if (!imagefs_info(h->img - 1, h->img_host, h->img_inner, &c) && c.kind == 1 && (c.load >> 20) == 0xFFF) load = c.load;
    uint64_t cs = ((uint64_t)time(0) + 2208988800ull) * 100;
    load = (load & 0xFFFFFF00u) | (uint32_t)((cs >> 32) & 0xFF); exec = (uint32_t)cs;
    e = imagefs_save(h->img - 1, h->img_host, h->img_inner, load, exec, h->data, h->data + h->ext, 0);
    free(h->img_host); free(h->img_inner);
  }
  if (h->mem) {
    if (h->memdirty) FILES_CHANGED();
    int fd = h->memdirty ? sh_open(h->name, O_WRONLY | O_TRUNC, 0) : -1;
    if (fd >= 0) {
      for (uint32_t at = 0; at < h->memlen;) { ssize_t w = write(fd, h->mem + at, h->memlen - at); if (w <= 0) { if (!e) e = mkerr(0xC6, "The archive '%s' could not be written back", h->name); break; } at += (uint32_t)w; }
      close(fd);
    } else if (h->memdirty && !e) e = mkerr(0xC1, "Can't write '%s': %s", h->name, strerror(errno));
    free(h->mem); h->mem = 0;
  }
  if (!h->res) close(h->fd);
  if (h->owned) heap_free(RMA_BASE, h->data);
  h->used = 0;
  if (h->print) { h->print = 0; err_t pe = print_job(h->name, 0); if (!e) e = pe; }
  return e;
}

/* A host file's bytes, read, written, its length set or read: in memory for one held so (mem), else the file's. */
static ssize_t hpread(Handle *h, void *to, size_t n, uint32_t at) {
  if (h->nul) return 0;
  if (!h->mem) return pread(h->fd, to, n, at);
  if (at >= h->memlen) return 0;
  if (n > h->memlen - at) n = h->memlen - at;
  memcpy(to, h->mem + at, n);
  return (ssize_t)n;
}
static int htrunc(Handle *h, uint32_t n) {
  FILES_CHANGED();
  if (h->nul) return 0;
  if (!h->mem) return ftruncate(h->fd, n);
  if (n > h->memcap) { uint32_t cap = n + n / 2 + 4096; uint8_t *m = realloc(h->mem, cap); if (!m) return -1; h->mem = m; h->memcap = cap; }
  if (n > h->memlen) memset(h->mem + h->memlen, 0, n - h->memlen);
  h->memlen = n; h->memdirty = 1;
  return 0;
}
static ssize_t hpwrite(Handle *h, const void *from, size_t n, uint32_t at) {
  FILES_CHANGED();
  if (h->nul) return (ssize_t)n;
  if (!h->mem) return pwrite(h->fd, from, n, at);
  if (at + n > h->memlen && htrunc(h, at + (uint32_t)n)) return -1;
  memcpy(h->mem + at, from, n); h->memdirty = 1;
  return (ssize_t)n;
}

void fs_close_all(void) {
  for (int i = 1; i < 256; i++) if (handles[i].used && !handles[i].held) hclose(&handles[i]);
}

static int new_slot(void) { for (int i = 255; i >= 1; i--) if (!handles[i].used) return i; return 0; }

err_t fs_open_host(const char *host, uint32_t *handle) {
  int slot = new_slot(); if (!slot) return mkerr(0xC0, "Too many open files");
  int fd = sh_open(host, O_RDONLY, 0); if (fd < 0) return mkerr(0xD6, "File '%s' not found", host);
  Handle *h = &handles[slot]; memset(h, 0, sizeof *h);
  h->used = 1; h->held = 1; h->fd = fd; snprintf(h->name, sizeof h->name, "%s", host);
  *handle = (uint32_t)slot;
  return 0;
}

err_t fs_handle_writable(uint32_t handle) {
  Handle *h = hget(handle); if (!h || h->res) return hclosed();
  if (h->write) return 0;
  int fd = sh_open(h->name, O_RDWR, 0);
  if (fd < 0) return errno == EACCES || errno == EROFS || errno == EPERM ? mkerr(0xC1, "The archive '%s' cannot be written", h->name) : mkerr(0xC1, "Can't write '%s': %s", h->name, strerror(errno));
  uint8_t b;
  if (pread(fd, &b, 1, 0) >= 0) { close(h->fd); h->fd = fd; h->write = 1; return 0; }
  /* Its filing system cannot read it open for writing: held in memory, read through the handle for reading. */
  close(fd);
  struct stat st; if (fstat(h->fd, &st)) return mkerr(0xC1, "Can't read '%s'", h->name);
  uint32_t n = (uint32_t)st.st_size;
  uint8_t *m = malloc(n + 4096); if (!m) return mkerr(0x184, "Not enough memory to write '%s'", h->name);
  for (uint32_t at = 0; at < n;) { ssize_t r = pread(h->fd, m + at, n - at, at); if (r <= 0) { free(m); return mkerr(0xC1, "Can't read '%s'", h->name); } at += (uint32_t)r; }
  h->mem = m; h->memlen = n; h->memcap = n + 4096; h->memdirty = 0; h->write = 1;
  return 0;
}

err_t fs_close_handle(uint32_t handle) { Handle *h = handle > 0 && handle < 256 && handles[handle].used ? &handles[handle] : 0; return h ? hclose(h) : 0; }


static uint32_t hextent(Handle *h) {
  if (h->res) return h->ext;
  if (h->mem) return h->memlen;
  struct stat st; if (fstat(h->fd, &st)) return 0;
  return (uint32_t)st.st_size;
}

/* A path variable's name (Run$Path) as the prefix that uses it (Run), in place. */
static const char *path_var(char *v) {
  size_t l = strlen(v);
  if (l > 5 && !strcasecmp(v + l - 5, "$Path")) v[l - 5] = 0;
  return v;
}

static err_t os_find(void) {
  uint32_t op = cpu.r[0] & 0xFF;
  if (op & 0x80) FILES_CHANGED();             /* (an open for output or update may make or truncate a file) */
  if ((op & 0xC0) == 0) {
    uint32_t h = cpu.r[1];
    if (h == 0) { fs_close_all(); return 0; }
    Handle *x = hget(h); if (!x) return hclosed();
    return hclose(x);
  }
  char name[1024]; mem_str(name, sizeof name, cpu.r[1], 0);
  int path_kind = (int)(op & 3);
  char full[1024];
  if (path_kind == 1 || path_kind == 2) {
    char pv[256]; mem_str(pv, sizeof pv, cpu.r[2], 0);
    /* A path string (1) or the name of a path variable (2): make a temporary path variable. */
    if (path_kind == 1) { vars_set("RISCOS$Tmp$Path", pv, 4); snprintf(full, sizeof full, "RISCOS$Tmp:%s", name); }
    else snprintf(full, sizeof full, "%s:%s", path_var(pv), name);
  } else snprintf(full, sizeof full, "%s", name);
  int in = (op & 0xC0) == 0x40, out = (op & 0xC0) == 0x80;
  Obj o; err_t e = resolve(full, &o, !out, 0);
  if (e) { if (!out && !(op & 8)) { cpu.r[0] = 0; return 0; } return e; }
  int slot = new_slot();
  if (!slot) return mkerr(0xC0, "Too many open files");
  Handle *h = &handles[slot]; memset(h, 0, sizeof *h);
  if (o.img && o.inner[0]) {
    /* A file inside an image: read whole into the RMA, and served from there; one open for writing is written into
     * the image whole when it is closed. */
    ImgCat ic; e = imagefs_info(o.img - 1, o.host, o.inner, &ic); if (e) return e;
    if (ic.kind == 2) { if (op & 4) return mkerr(0xB5, "'%s' is a directory", name); cpu.r[0] = 0; return 0; }
    if (ic.kind != 1 && !out) { if (op & 8) return mkerr(0xD6, "File '%s' not found", name); cpu.r[0] = 0; return 0; }
    uint8_t *d = 0; uint32_t len = 0;
    if (!out && (e = imagefs_read(o.img - 1, o.host, o.inner, &d, &len))) return e;
    uint32_t cap = len > 4096 ? len : 4096;
    uint32_t b = heap_alloc(RMA_BASE, in ? (len ? len : 4) : cap); if (!b) { free(d); return mkerr(0x184, "Not enough memory in the RMA"); }
    if (len) mem_write(b, d, len);
    free(d);
    /* (A slot taken now: opening the image may have taken the one found before.) */
    if (!(slot = new_slot())) { heap_free(RMA_BASE, b); return mkerr(0xC0, "Too many open files"); }
    h = &handles[slot]; memset(h, 0, sizeof *h);
    h->used = 1; h->res = 1; h->owned = 1; h->data = b; h->ext = len;
    if (!in) { h->write = 1; h->img = o.img; h->cap = cap; h->img_host = strdup(o.host); h->img_inner = strdup(o.inner); }
    snprintf(h->name, sizeof h->name, "%s", name);
    cpu.r[0] = (uint32_t)slot; return 0;
  }
  if (o.res) {
    if (!o.entry || o.entry == 0xFFFFFFFFu) { if (op & 8) return mkerr(0xD6, "File '%s' not found", name); cpu.r[0] = 0; return 0; }
    if (!in) return mkerr(0xC1, "ResourceFS is read-only");
    h->used = 1; h->res = 1; h->data = res_data(o.entry); h->ext = res_len(o.entry);
    snprintf(h->name, sizeof h->name, "Resources:$.%s", o.respath);
    cpu.r[0] = (uint32_t)slot; return 0;
  }
  if (!strcmp(o.host, "printer:")) {
    if (in || !out) return mkerr(0xC0, "printer: can only be written to");
    char tmp[] = "/tmp/riscos-print-XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return mkerr(0xC1, "Can't open printer: %s", strerror(errno));
    h->used = 1; h->fd = fd; h->write = 1; h->print = 1; snprintf(h->name, sizeof h->name, "%s", tmp);
    cpu.r[0] = (uint32_t)slot; return 0;
  }
  if (!strcmp(o.host, "/dev/null")) {
    h->used = 1; h->nul = 1; h->fd = -1; h->write = !in; snprintf(h->name, sizeof h->name, "%s", o.host);
    cpu.r[0] = (uint32_t)slot; return 0;
  }
  struct stat st;
  if (!sh_stat(o.host, &st) && S_ISDIR(st.st_mode)) {
    if (op & 4) return mkerr(0xB5, "'%s' is a directory", name);
    cpu.r[0] = 0; return 0;
  }
  int flags = in ? O_RDONLY : out ? (O_RDWR | O_CREAT | O_TRUNC) : O_RDWR;
  char path[2048]; snprintf(path, sizeof path, "%s", o.host);
  /* A new file is plain: its type is its extension's, or data. */
  if (out) make_parents(path);
  int fd = sh_open(path, flags, 0666);
  if (fd < 0) {
    if (errno == ENOENT && !(op & 8) && !out) { cpu.r[0] = 0; return 0; }
    if (errno == ENOENT) return mkerr(0xD6, "File '%s' not found", name);
    if (errno == EACCES) return mkerr(0xBD, "Access violation");
    return mkerr(0xC1, "Can't open '%s': %s", name, strerror(errno));
  }
  h->used = 1; h->fd = fd; h->write = !in; snprintf(h->name, sizeof h->name, "%s", path);
  cpu.r[0] = (uint32_t)slot;
  return 0;
}

static int hread(Handle *h, uint32_t dst, uint32_t n, uint32_t at) {
  if (h->res) {
    if (at >= h->ext) return 0;
    if (n > h->ext - at) n = h->ext - at;
    uint8_t *tmp = malloc(n ? n : 1); mem_read(tmp, h->data + at, n); mem_write(dst, tmp, n); free(tmp);
    return (int)n;
  }
  uint8_t *tmp = malloc(n ? n : 1);
  ssize_t r = hpread(h, tmp, n, at);
  if (r > 0) mem_write(dst, tmp, (uint32_t)r);
  free(tmp);
  return r < 0 ? 0 : (int)r;
}
/* A file inside an image open for writing: its block made at least `n` long (its extent is the caller's to set). */
static err_t hgrow(Handle *h, uint32_t n) {
  if (n <= h->cap) return 0;
  uint32_t cap = n + n / 2, b = heap_alloc(RMA_BASE, cap);
  if (!b) return mkerr(0xC6, "Not enough memory in the RMA for '%s'", h->name);
  uint8_t *t = malloc(h->ext ? h->ext : 1); mem_read(t, h->data, h->ext); mem_write(b, t, h->ext); free(t);
  heap_free(RMA_BASE, h->data); h->data = b; h->cap = cap;
  return 0;
}
static err_t hsetext(Handle *h, uint32_t n) {
  err_t e = hgrow(h, n); if (e) return e;
  if (n > h->ext) { uint8_t *z = calloc(1, n - h->ext); mem_write(h->data + h->ext, z, n - h->ext); free(z); }
  h->ext = n;
  return 0;
}
static err_t hwrite(Handle *h, uint32_t src, uint32_t n, uint32_t at) {
  if (h->img) {
    err_t e = at + n > h->ext ? hsetext(h, at + n) : 0; if (e) return e;
    uint8_t *tmp = malloc(n ? n : 1); mem_read(tmp, src, n); mem_write(h->data + at, tmp, n); free(tmp);
    return 0;
  }
  if (h->res || !h->write) return mkerr(0xC1, "File not open for writing");
  uint8_t *tmp = malloc(n ? n : 1); mem_read(tmp, src, n);
  ssize_t r = hpwrite(h, tmp, n, at);
  free(tmp);
  if (r < 0 || (uint32_t)r != n) return mkerr(0xC6, "Disc full");
  return 0;
}

static err_t os_bget(void) {
  Handle *h = hget(cpu.r[1]); if (!h) return hclosed();
  uint8_t c = 0;
  int n = 0;
  if (h->res) { n = h->ptr < h->ext; if (n) c = mem_rd8(h->data + h->ptr); }
  else if (h->mem || h->nul) n = (int)hpread(h, &c, 1, h->ptr);
  else {
    /* (A file's own bytes, read ahead; the pointer past the buffer, or the buffer older than a change, reads again.) */
    if (!h->rb || h->rbgen != files_gen || h->ptr - h->rbat >= h->rblen) {
      if (!h->rb && !(h->rb = malloc(RB_SIZE))) n = (int)hpread(h, &c, 1, h->ptr);
      h->rblen = 0;
      if (h->rb) {
        ssize_t r = hpread(h, h->rb, RB_SIZE, h->ptr);
        if (r > 0) { h->rbat = h->ptr; h->rblen = (uint32_t)r; h->rbgen = files_gen; }
      }
    }
    if (h->rb) { n = h->rblen && h->ptr - h->rbat < h->rblen; if (n) c = h->rb[h->ptr - h->rbat]; }
  }
  if (n <= 0) { cpu.r[0] = 0xFFFFFFFFu; cpu.cpsr |= PSR_C; return 0; }
  h->ptr++; cpu.r[0] = c; cpu.cpsr &= ~PSR_C;
  return 0;
}
static err_t os_bput(void) {
  Handle *h = hget(cpu.r[1]); if (!h) return hclosed();
  if (h->img) { uint8_t b = (uint8_t)cpu.r[0]; uint32_t at = h->ptr; err_t e = at + 1 > h->ext ? hsetext(h, at + 1) : 0; if (e) return e; mem_wr8(h->data + at, b); h->ptr++; return 0; }
  if (h->res || !h->write) return mkerr(0xC1, "File not open for writing");
  uint8_t c = (uint8_t)cpu.r[0];
  if (hpwrite(h, &c, 1, h->ptr) != 1) return mkerr(0xC6, "Disc full");
  h->ptr++;
  return 0;
}

static err_t os_args(void) {
  uint32_t r = cpu.r[0];
  if (cpu.r[1] == 0) {
    if (r == 0) { cpu.r[0] = FS_HOST; return 0; }
    if (r == 255) return 0;
    if (r == 1) { cpu.r[1] = 0; return 0; }
    return 0;
  }
  Handle *h = hget(cpu.r[1]); if (!h) return hclosed();
  if (h->img) switch (r) {                       /* a file inside an image open for writing */
    case 1: h->ptr = cpu.r[2]; return h->ptr > h->ext ? hsetext(h, h->ptr) : 0;
    case 3: { err_t e = hsetext(h, cpu.r[2]); if (h->ptr > h->ext) h->ptr = h->ext; return e; }
    case 6: { err_t e = cpu.r[2] > h->ext ? hsetext(h, cpu.r[2]) : 0; cpu.r[2] = h->ext; return e; }
    case 4: cpu.r[2] = h->cap; return 0;
    case 255: return 0;
  }
  switch (r) {
    case 0: cpu.r[2] = h->ptr; return 0;
    case 1: h->ptr = cpu.r[2]; if (!h->res && h->ptr > hextent(h) && h->write) { if (htrunc(h, h->ptr)) {} } return 0;
    case 2: case 4: cpu.r[2] = hextent(h); return 0;
    case 3: if (h->res || !h->write) return mkerr(0xC1, "File not open for writing"); if (htrunc(h, cpu.r[2])) return mkerr(0xC6, "Disc full"); if (h->ptr > cpu.r[2]) h->ptr = cpu.r[2]; return 0;
    case 5: if (h->ptr >= hextent(h)) cpu.r[2] = 1, cpu.cpsr |= PSR_C; else cpu.r[2] = 0, cpu.cpsr &= ~PSR_C; return 0;
    case 6: if (!h->res && h->write && cpu.r[2] > hextent(h)) { if (htrunc(h, cpu.r[2])) {} } cpu.r[2] = hextent(h); return 0;
    case 7: {                                    /* the canonical name */
      char name[2048];
      if (h->res) snprintf(name, sizeof name, "%s", h->name);
      else if (h->nul) snprintf(name, sizeof name, "null:");
      else if (h->print) snprintf(name, sizeof name, "printer:");
      else {
        const char *p = h->name + strlen(fs_root);
        snprintf(name, sizeof name, "HostFS::Home.$");
        size_t l = strlen(name);
        for (const char *q = p; *q && l < sizeof name - 2;) {
          if (*q == '/') { name[l++] = '.'; q++; continue; }
          const char *e = strchr(q, '/'); size_t n = e ? (size_t)(e - q) : strlen(q);
          char comp[512], ro[512]; memcpy(comp, q, n < 511 ? n : 511); comp[n < 511 ? n : 511] = 0;
          ro_leaf(comp, ro, sizeof ro);
          l += (size_t)snprintf(name + l, sizeof name - l, "%s", ro);
          q += n;
        }
        name[l] = 0;
      }
      uint32_t len = (uint32_t)strlen(name);
      /* R5: the spare bytes, the terminator's counted among them (so the buffer's size less R5 is the name's length,
       * and 1 - R5 what a buffer for it needs when it was 0), as for OS_FSControl 37. */
      if (cpu.r[2] && cpu.r[5] > len) mem_write(cpu.r[2], name, len + 1);
      cpu.r[5] = cpu.r[5] - len;
      return 0;
    }
    case 254: cpu.r[0] = h->write ? 0xC0 : 0x40; cpu.r[2] = h->res ? FS_RES : FS_HOST; return 0;
    case 255: if (!h->res && !h->mem) fsync(h->fd); return 0;
    default: return 0;
  }
}

static err_t os_gbpb(void) {
  uint32_t r = cpu.r[0];
  if (r >= 1 && r <= 4) {
    Handle *h = hget(cpu.r[1]); if (!h) return hclosed();
    uint32_t at = (r == 1 || r == 3) ? cpu.r[4] : h->ptr, n = cpu.r[3];
    if (r <= 2) {
      err_t e = hwrite(h, cpu.r[2], n, at); if (e) return e;
      cpu.r[2] += n; cpu.r[3] = 0; h->ptr = at + n; cpu.r[4] = h->ptr; cpu.cpsr &= ~PSR_C;
    } else {
      int got = hread(h, cpu.r[2], n, at);
      cpu.r[2] += (uint32_t)got; cpu.r[3] = n - (uint32_t)got; h->ptr = at + (uint32_t)got; cpu.r[4] = h->ptr;
      if (cpu.r[3]) cpu.cpsr |= PSR_C; else cpu.cpsr &= ~PSR_C;
    }
    return 0;
  }
  if (r == 5 || r == 6 || r == 7) {
    const char *s = r == 5 ? "Home" : r == 6 ? "@" : "%";
    mem_wr8(cpu.r[2], 0); mem_wr8(cpu.r[2] + 1, (uint8_t)strlen(s)); mem_write(cpu.r[2] + 2, s, (uint32_t)strlen(s));
    if (r != 5) { mem_wr8(cpu.r[2], 0); }
    return 0;
  }
  if (r >= 8 && r <= 12) {
    char dname[1024]; mem_str(dname, sizeof dname, cpu.r[1], 0);
    char pat[256] = "*"; if (r >= 9 && cpu.r[6]) mem_str(pat, sizeof pat, cpu.r[6], 0);
    Obj o; err_t e = resolve(*dname ? dname : "@", &o, 1, 0); if (e) return e;
    uint32_t buf = cpu.r[2], want = cpu.r[3], off = cpu.r[4], size = r >= 9 ? cpu.r[5] : 0xFFFFFFFFu;
    /* Collect the names, sorted. */
    char **names = 0; int nn = 0;
    ImgEntry *inside = 0;
    if (o.img) {
      e = imagefs_list(o.img - 1, o.host, o.inner, pat, &inside, &nn); if (e) return e;
    } else if (o.res) {
      size_t pl = strlen(o.respath);
      for (int b = 0; b < nres; b++) for (uint32_t en = res_blocks[b];;) {
        uint32_t next = mem_rd32(en); if (!next) break;
        char name[256]; mem_str(name, sizeof name, en + 20, 1);
        if (pl == 0 || (!strncasecmp(name, o.respath, pl) && name[pl] == '.')) {
          char *leaf = name + (pl ? pl + 1 : 0); char *d = strchr(leaf, '.'); if (d) *d = 0;
          int dup = 0; for (int i = 0; i < nn; i++) if (!strcasecmp(names[i], leaf)) dup = 1;
          if (!dup && wild(pat, leaf)) { names = realloc(names, sizeof *names * (size_t)(nn + 1)); names[nn++] = strdup(leaf); }
        }
        en += next;
      }
    } else {
      ShDir *d = sh_opendir(o.host);
      if (!d) return mkerr(0xD6, "Directory '%s' not found", dname);
      struct dirent *de;
      while ((de = sh_readdir(d))) {
        if (de->d_name[0] == '.' && (!de->d_name[1] || (de->d_name[1] == '.' && !de->d_name[2]))) continue;
        char ro[512]; ro_leaf(de->d_name, ro, sizeof ro);
        if (!wild(pat, ro)) continue;
        names = realloc(names, sizeof *names * (size_t)(nn + 1)); names[nn++] = strdup(de->d_name);
      }
      sh_closedir(d);
      for (int i = 1; i < nn; i++) for (int j = i; j > 0 && strcasecmp(names[j - 1], names[j]) > 0; j--) { char *t = names[j]; names[j] = names[j - 1]; names[j - 1] = t; }
    }
    uint32_t count = 0, at = buf, i = off;
    for (; i < (uint32_t)nn && count < want; i++) {
      char ro[512];
      Obj child; memset(&child, 0, sizeof child);
      Cat c;
      if (inside) {
        snprintf(ro, sizeof ro, "%s", inside[i].name);
        ImgCat *ic = &inside[i].c;
        c.kind = ic->kind; c.load = ic->load; c.exec = ic->exec; c.len = ic->len; c.attr = ic->attr;
        c.type = ic->kind == 2 ? TYPE_DIR : (ic->load >> 20) == 0xFFF ? (ic->load >> 8) & 0xFFF : TYPE_UNTYPED;
      } else if (o.res) { snprintf(ro, sizeof ro, "%s", names[i]); child.res = 1; snprintf(child.respath, sizeof child.respath, "%s%s%s", o.respath, *o.respath ? "." : "", ro); int isdir; if (res_find(child.respath, &child.entry, &isdir) && isdir) child.entry = 0xFFFFFFFFu; }
      else { ro_leaf(names[i], ro, sizeof ro); snprintf(child.host, sizeof child.host, "%s/%s", o.host, names[i]); }
      uint32_t nl = (uint32_t)strlen(ro);
      uint32_t rec;
      if (r == 8) rec = nl + 1;
      else if (r == 9) rec = nl + 1;
      else if (r == 10) rec = (20 + nl + 1 + 3) & ~3u;
      else if (r == 12) rec = (24 + nl + 1 + 3) & ~3u;
      else rec = (29 + nl + 1 + 3) & ~3u;
      if (at + rec > buf + size) break;
      if (!inside) catinfo(&child, &c);
      if (r == 8) { mem_wr8(at, (uint8_t)nl); mem_write(at + 1, ro, nl); rec = nl + 1; }
      else if (r == 9) mem_write(at, ro, nl + 1);
      else if (r == 10) { mem_wr32(at, c.load); mem_wr32(at + 4, c.exec); mem_wr32(at + 8, c.len); mem_wr32(at + 12, c.attr); mem_wr32(at + 16, c.kind); mem_write(at + 20, ro, nl + 1); }
      else {
        mem_wr32(at, c.load); mem_wr32(at + 4, c.exec); mem_wr32(at + 8, c.len); mem_wr32(at + 12, c.attr); mem_wr32(at + 16, c.kind);
        /* 12: the file type, then the name; 11: the system internal name, the five-byte date stamp, then the name. */
        if (r == 12) { mem_wr32(at + 20, c.type == TYPE_DIR ? 0x1000 : c.type); mem_write(at + 24, ro, nl + 1); }
        else { mem_wr32(at + 20, 0); mem_wr32(at + 24, c.exec); mem_wr8(at + 28, (uint8_t)(c.load & 0xFF)); mem_write(at + 29, ro, nl + 1); }
      }
      at += rec; count++;
    }
    if (!inside) for (int k = 0; k < nn; k++) free(names[k]);
    free(names); free(inside);
    cpu.r[3] = count; cpu.r[4] = i >= (uint32_t)nn ? 0xFFFFFFFFu : i;
    return 0;
  }
  return mkerr(0x1E6, "OS_GBPB %u not supported", r);
}

/* A directory copied whole, host to host: names keep their type suffixes, so types go with them. */
static err_t copy_tree(const char *from, const char *to) {
  if (sh_mkdir(to, 0777) && errno != EEXIST) return mkerr(0xC1, "Can't create '%s': %s", to, strerror(errno));
  ShDir *d = sh_opendir(from); if (!d) return mkerr(0xD6, "Can't read '%s'", from);
  struct dirent *de; err_t e = 0;
  while (!e && (de = sh_readdir(d))) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    char s[2048], t[2048]; struct stat st;
    snprintf(s, sizeof s, "%s/%s", from, de->d_name); snprintf(t, sizeof t, "%s/%s", to, de->d_name);
    if (sh_stat(s, &st)) continue;
    if (S_ISDIR(st.st_mode)) { e = copy_tree(s, t); continue; }
    int in = sh_open(s, O_RDONLY, 0), out = in < 0 ? -1 : sh_open(t, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    char buf[65536]; ssize_t n = 0;
    while (out >= 0 && (n = read(in, buf, sizeof buf)) > 0) if (write(out, buf, (size_t)n) != n) { n = -1; break; }
    if (in < 0 || out < 0 || n < 0) e = mkerr(0xC1, "Can't copy '%s'", s);
    if (in >= 0) close(in);
    if (out >= 0) close(out);
  }
  sh_closedir(d);
  return e;
}

/* ------------------------------------------------------------------------------------------------ OS_File */

err_t fs_load(const char *roname, uint32_t addr, uint32_t *size, uint32_t *type) {
  Obj o; err_t e = resolve(roname, &o, 1, 0); if (e) return e;
  Cat c; catinfo(&o, &c);
  if (c.kind != 1 && c.kind != 3) return c.kind == 2 ? mkerr(0xB5, "'%s' is a directory", roname) : mkerr(0xD6, "File '%s' not found", roname);
  if (type) *type = c.type;
  if (size) *size = c.len;
  if (addr == 0xFFFFFFFFu) return 0;
  if (!mem_mapped(addr, c.len ? c.len : 1)) return mkerr(0x1E5, "No room to load '%s'", roname);
  if (o.img && o.inner[0]) {
    uint8_t *d; uint32_t len; e = imagefs_read(o.img - 1, o.host, o.inner, &d, &len); if (e) return e;
    mem_write(addr, d, len < c.len ? len : c.len); free(d);
    return 0;
  }
  if (o.res) { uint8_t *tmp = malloc(c.len ? c.len : 1); mem_read(tmp, res_data(o.entry), c.len); mem_write(addr, tmp, c.len); free(tmp); return 0; }
  int fd = sh_open(o.host, O_RDONLY, 0); if (fd < 0) return mkerr(0xD6, "File '%s' not found", roname);
  uint8_t *tmp = malloc(c.len ? c.len : 1);
  ssize_t n = read(fd, tmp, c.len);
  close(fd);
  if (n >= 0) mem_write(addr, tmp, (uint32_t)n);
  free(tmp);
  return 0;
}

/* An object's type (&1000 a directory), in $ or in ResourceFS; is_res says which. */
err_t fs_load_exec(const char *roname, uint32_t *load, uint32_t *exec) {
  Obj o; err_t e = resolve(roname, &o, 1, 0); if (e) return e;
  Cat c; catinfo(&o, &c);
  if (c.kind != 1 && c.kind != 3) return mkerr(0xD6, "File '%s' not found", roname);
  *load = c.load; *exec = c.exec;
  return 0;
}

err_t fs_type(const char *roname, uint32_t *type, int *is_res) {
  Obj o; err_t e = resolve(roname, &o, 1, 0); if (e) return e;
  Cat c; catinfo(&o, &c);
  if (!c.kind) return mkerr(0xD6, "File '%s' not found", roname);
  *type = c.kind == 2 ? TYPE_DIR : c.type;
  if (is_res) *is_res = o.res || (o.img && o.inner[0]);   /* (not a host file: used by its name) */
  return 0;
}

/* A whole file into a host buffer (the caller frees it): files of $ and of ResourceFS alike. */
err_t fs_read_all(const char *roname, uint8_t **data, uint32_t *len) {
  Obj o; err_t e = resolve(roname, &o, 1, 0); if (e) return e;
  Cat c; catinfo(&o, &c);
  if (c.kind != 1 && c.kind != 3) return mkerr(0xD6, "File '%s' not found", roname);
  if (o.img && o.inner[0]) return imagefs_read(o.img - 1, o.host, o.inner, data, len);
  uint8_t *d = malloc(c.len ? c.len : 1);
  if (o.res) mem_read(d, res_data(o.entry), c.len);
  else {
    int fd = sh_open(o.host, O_RDONLY, 0); if (fd < 0) { free(d); return mkerr(0xD6, "File '%s' not found", roname); }
    ssize_t n = read(fd, d, c.len); close(fd);
    if (n != (ssize_t)c.len) { free(d); return mkerr(0xD6, "File '%s' can't be read", roname); }
  }
  *data = d; *len = c.len;
  return 0;
}

/* A date stamp for now, with a type. */
static void stamp_now(uint32_t type, uint32_t *load, uint32_t *exec) {
  struct stat st; memset(&st, 0, sizeof st); st.st_mtime = time(0);
  stamp(&st, type, load, exec);
}

/* `le`: the load and execution addresses to give the file, for one saved inside an image (else typed and stamped now). */
static err_t save_block_as(const char *name, uint32_t type, uint32_t start, uint32_t end, int create_only, const uint32_t *le) {
  Obj o; err_t e = resolve(name, &o, 0, 0); if (e) return e;
  if (o.res) return mkerr(0xC1, "ResourceFS is read-only");
  if (in_img(&o)) {
    uint32_t load, exec;
    if (le) load = le[0], exec = le[1]; else stamp_now(type == TYPE_UNTYPED ? 0xFFD : type, &load, &exec);
    return imagefs_save(o.img - 1, o.host, o.inner, load, exec, start, end > start ? end : start, create_only);
  }
  struct stat st;
  if (!sh_stat(o.host, &st) && S_ISDIR(st.st_mode)) return mkerr(0xB5, "'%s' is a directory", name);
  char path[2048]; typed_name(o.host, type, path, sizeof path);
  if (strcmp(path, o.host) && !sh_access(o.host, F_OK)) sh_unlink(o.host);   /* the same file under its old type */
  make_parents(path);
  int fd = sh_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) return errno == EACCES ? mkerr(0xBD, "Access violation") : mkerr(0xC1, "Can't save '%s': %s", name, strerror(errno));
  uint32_t n = end > start ? end - start : 0;
  if (create_only) { if (ftruncate(fd, n)) {} }
  else if (n) {
    uint8_t *tmp = malloc(n); mem_read(tmp, start, n);
    ssize_t w = write(fd, tmp, n); free(tmp);
    if (w < 0 || (uint32_t)w != n) { close(fd); return mkerr(0xC6, "Disc full"); }
  }
  close(fd);
  return 0;
}
static err_t save_block(const char *name, uint32_t type, uint32_t start, uint32_t end, int create_only) { return save_block_as(name, type, start, end, create_only, 0); }

/* Catalogue information written inside an image (OS_File 1 to 4, 9, 18): `which` 1 all, 2 load, 3 exec, 4 attributes,
 * 9 stamped now, 18 the type. */
static err_t set_cat_in_image(const Obj *o, const char *name, int which) {
  Cat c; catinfo(o, &c);
  if (!c.kind) return mkerr(0xD6, "File '%s' not found", name);
  uint32_t load = c.load, exec = c.exec, attr = c.attr;
  if (which == 1 || which == 2) load = cpu.r[2];
  if (which == 1 || which == 3) exec = cpu.r[3];
  if (which == 1 || which == 4) attr = cpu.r[5];
  if (which == 9 || which == 18) {
    uint32_t type = which == 18 ? cpu.r[2] & 0xFFF : (load >> 20) == 0xFFF ? (load >> 8) & 0xFFF : 0xFFD;
    if (which == 18 && (load >> 20) == 0xFFF) load = (load & 0xFFF000FFu) | (type << 8);
    else stamp_now(type, &load, &exec);
  }
  return imagefs_set_cat(o->img - 1, o->host, o->inner, load, exec, attr);
}

static err_t set_type(const char *name, uint32_t type) {
  Obj o; err_t e = resolve(name, &o, 1, 0); if (e) return e;
  if (o.res) return mkerr(0xC1, "ResourceFS is read-only");
  if (in_img(&o)) { cpu.r[2] = type; return set_cat_in_image(&o, name, 18); }
  char path[2048]; typed_name(o.host, type, path, sizeof path);
  if (strcmp(path, o.host) && sh_rename(o.host, path)) return mkerr(0xC1, "Can't set the type of '%s'", name);
  return 0;
}

static void put_cat(const Cat *c, int with_type) {
  cpu.r[0] = c->kind; cpu.r[2] = c->load; cpu.r[3] = c->exec; cpu.r[4] = c->len; cpu.r[5] = c->attr;
  if (with_type) cpu.r[6] = c->kind == 2 ? TYPE_DIR : c->kind ? c->type : 0;
}

static err_t os_file(void) {
  uint32_t r = cpu.r[0] & 0xFF;
  /* (Everything but reading a catalogue entry or loading may change a file.) */
  if (!(r == 5 || r == 13 || r == 15 || r == 17 || r == 20 || r == 21 || r == 22 || r == 23 || r == 12 || r == 14 || r == 16 || r == 255)) FILES_CHANGED();
  char name[1024]; mem_str(name, sizeof name, cpu.r[1], 0);
  switch (r) {
    case 0: { uint32_t le[2] = { cpu.r[2], cpu.r[3] }; uint32_t type = (le[0] >> 20) == 0xFFF ? (le[0] >> 8) & 0xFFF : 0xFFD; return save_block_as(name, type, cpu.r[4], cpu.r[5], 0, le); }
    case 10: return save_block(name, cpu.r[2] & 0xFFF, cpu.r[4], cpu.r[5], 0);
    case 7: { uint32_t le[2] = { cpu.r[2], cpu.r[3] }; uint32_t type = (le[0] >> 20) == 0xFFF ? (le[0] >> 8) & 0xFFF : 0xFFD; return save_block_as(name, type, cpu.r[4], cpu.r[5], 1, le); }
    case 11: return save_block(name, cpu.r[2] & 0xFFF, cpu.r[4], cpu.r[5], 1);
    case 1: case 2: case 3: case 4: case 9: {
      Obj o; err_t e;
      /* (Inside an image the image filing system keeps all of it; a host file keeps its type and its own time.) */
      if (imagefs_any()) { if ((e = resolve(name, &o, 1, 0))) return e; if (in_img(&o)) return set_cat_in_image(&o, name, (int)r); }
      if (r <= 2) { uint32_t load = cpu.r[2]; if ((load >> 20) == 0xFFF) return set_type(name, (load >> 8) & 0xFFF); }
      return 0;
    }
    case 18: return set_type(name, cpu.r[2] & 0xFFF);
    case 8: {
      Obj o; err_t e = resolve(name, &o, 0, 0); if (e) return e;
      if (o.res) return mkerr(0xC1, "ResourceFS is read-only");
      if (in_img(&o)) { uint32_t load, exec; stamp_now(0xFFD, &load, &exec); return imagefs_mkdir(o.img - 1, o.host, o.inner, load, exec); }
      make_parents(o.host);
      if (sh_mkdir(o.host, 0777) && errno != EEXIST) return mkerr(0xC1, "Can't create '%s': %s", name, strerror(errno));
      return 0;
    }
    case 6: {
      Obj o; err_t e = resolve(name, &o, 0, 0); if (e) return e;
      Cat c; catinfo(&o, &c); put_cat(&c, 0);
      if (!c.kind) return 0;
      if (o.res) return mkerr(0xC1, "ResourceFS is read-only");
      if (in_img(&o)) return imagefs_delete(o.img - 1, o.host, o.inner);
      if ((c.kind == 2 ? sh_rmdir(o.host) : sh_unlink(o.host))) return mkerr(errno == ENOTEMPTY ? 0xB4 : 0xBD, errno == ENOTEMPTY ? "Directory not empty" : "Access violation");
      return 0;
    }
    case 5: case 13: case 15: case 17: case 20: case 21: case 22: case 23: {
      char full[1024];
      if (r == 13 || r == 21) { char p[256]; mem_str(p, sizeof p, cpu.r[4], 0); vars_set("RISCOS$Tmp$Path", p, 4); snprintf(full, sizeof full, "RISCOS$Tmp:%s", name); }
      else if (r == 15 || r == 22) { char p[256]; mem_str(p, sizeof p, cpu.r[4], 0); snprintf(full, sizeof full, "%s:%s", path_var(p), name); }
      else snprintf(full, sizeof full, "%s", name);
      Obj o; err_t e = resolve(full, &o, 1, 0);
      if (e) { Cat z; memset(&z, 0, sizeof z); put_cat(&z, r >= 20); return 0; }
      Cat c; catinfo(&o, &c); put_cat(&c, r >= 20);
      return 0;
    }
    case 12: case 14: case 16: case 255: {
      char full[1024];
      if (r == 12) { char p[256]; mem_str(p, sizeof p, cpu.r[4], 0); vars_set("RISCOS$Tmp$Path", p, 4); snprintf(full, sizeof full, "RISCOS$Tmp:%s", name); }
      else if (r == 14) { char p[256]; mem_str(p, sizeof p, cpu.r[4], 0); snprintf(full, sizeof full, "%s:%s", path_var(p), name); }
      else snprintf(full, sizeof full, "%s", name);
      Obj o; err_t e = resolve(full, &o, 1, 0); if (e) return e;
      Cat c; catinfo(&o, &c);
      if (c.kind == 2) return mkerr(0xB5, "'%s' is a directory", name);
      if (c.kind == 0) return mkerr(0xD6, "File '%s' not found", name);
      uint32_t addr = (cpu.r[3] & 0xFF) == 0 ? cpu.r[2] : ((c.load >> 20) == 0xFFF ? 0x8000 : c.load);
      e = fs_load(full, addr, 0, 0); if (e) return e;
      put_cat(&c, 0); cpu.r[0] = c.kind;
      return 0;
    }
    case 19: { char *sp = strchr(name, ' '); if (sp) *sp = 0; return mkerr(0xD6, "File '%s' not found", name); }   /* (the name ends at a space, as resolve's does) */
    case 24: cpu.r[2] = 1024; return 0;
    default: return mkerr(0x1E6, "OS_File %u not supported", r);
  }
}

err_t save_block_typed(const char *name, uint32_t type, uint32_t start, uint32_t end) { return save_block(name, type, start, end, 0); }

/* ------------------------------------------------------------------------------------------------ OS_FSControl */

static err_t canonical(const char *name, char *out, int size) {
  names_only = 1;
  Obj o; err_t e = resolve(name, &o, 0, 0);
  names_only = 0;
  if (e) return e;
  if (o.res) { snprintf(out, (size_t)size, "Resources:$%s%s", *o.respath ? "." : "", o.respath); return 0; }
  size_t rl = strlen(fs_root);
  if (strcmp(fs_root, "/") && (strncmp(o.host, fs_root, rl) || (o.host[rl] && o.host[rl] != '/'))) {
    fs_ro_name(o.host, out, size);              /* outside $: a host directory's name */
    return 0;
  }
  const char *p = o.host + rl;
  int l = snprintf(out, (size_t)size, "HostFS::Home.$");
  for (const char *q = p; *q && l < size - 2;) {
    if (*q == '/') { out[l++] = '.'; q++; continue; }
    const char *x = strchr(q, '/'); size_t n = x ? (size_t)(x - q) : strlen(q);
    char comp[512], ro[512]; size_t m = n < 511 ? n : 511; memcpy(comp, q, m); comp[m] = 0;
    ro_leaf(comp, ro, sizeof ro);
    l += snprintf(out + l, (size_t)(size - l), "%s", ro);
    q += n;
  }
  out[l < size ? l : size - 1] = 0;
  return 0;
}
err_t fs_canonical(const char *name, char *out, int size) { return canonical(name, out, size); }

err_t fs_place(const char *name, int *fs, char *host, int hsize, char *inner, int isize) {
  Obj o; err_t e = resolve(name, &o, 1, 0); if (e) return e;
  struct stat st;
  if (o.res || (!o.img && (sh_stat(o.host, &st) || !S_ISDIR(st.st_mode)))) return mkerr(0xD6, "Directory '%s' not found", name);
  snprintf(host, (size_t)hsize, "%s", o.host);
  snprintf(inner, (size_t)isize, "%s", o.img ? o.inner : "");
  *fs = o.img - 1;
  return 0;
}
void fs_host_leaf(const char *ro, uint32_t type, char *out, int size) { char h[512]; host_leaf(ro, h, sizeof h); typed_name(h, type, out, size); }
void fs_ro_leaf(const char *host, char *out, int size) { ro_leaf(host, out, size); }

static uint32_t type_from_string(const char *s, int *ok) {
  *ok = 1;
  while (*s == ' ') s++;
  if (*s == '&') return (uint32_t)strtoul(s + 1, 0, 16) & 0xFFF;
  char var[64]; snprintf(var, sizeof var, "File$Type_%s", s);
  for (uint32_t t = 0; t < 0x1000; t++) {
    char v[32]; snprintf(v, sizeof v, "File$Type_%03X", t);
    const char *n = vars_get(v, 0);
    if (n && !strcasecmp(n, s)) return t;
  }
  char *end; unsigned long v = strtoul(s, &end, 16);
  if (*s && !*end) return (uint32_t)v & 0xFFF;
  *ok = 0; return 0;
}

/* Counts the objects under a directory (itself included, as makegen expects: it takes one off) and their bytes. */
static void count_tree(const char *host, int recurse, uint32_t *files, uint32_t *bytes) {
  struct stat st; if (sh_stat(host, &st)) return;
  (*files)++;
  if (!S_ISDIR(st.st_mode)) { *bytes += (uint32_t)st.st_size; return; }
  ShDir *d = sh_opendir(host); if (!d) return;
  struct dirent *e;
  while ((e = sh_readdir(d))) {
    if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
    char p[2048]; snprintf(p, sizeof p, "%s/%s", host, e->d_name);
    struct stat s2; if (sh_stat(p, &s2)) continue;
    if (S_ISDIR(s2.st_mode) && !recurse) { (*files)++; continue; }
    count_tree(p, recurse, files, bytes);
  }
  sh_closedir(d);
}

static err_t os_fscontrol(void) {
  uint32_t r = cpu.r[0];
  FILES_CHANGED();
  char name[1024] = ""; if (r != 18 && r != 21 && r != 33 && r != 38) mem_str(name, sizeof name, cpu.r[1], 0);
  switch (r) {
    case 0: {
      if (!cpu.r[1] || !*name) { snprintf(fs_psd, sizeof fs_psd, "%s", fs_csd); snprintf(fs_csd, sizeof fs_csd, "%s", fs_root); csd_img = 0; return 0; }
      Obj o; err_t e = resolve(name, &o, 1, 0); if (e) return e;
      if (o.img) {
        /* Into an image: its root, or a directory inside it. (The previous directory stays a host one.) */
        ImgCat c;
        if (o.inner[0] && (imagefs_info(o.img - 1, o.host, o.inner, &c) || c.kind != 2)) return mkerr(0xD6, "Directory '%s' not found", name);
        if (!csd_img) snprintf(fs_psd, sizeof fs_psd, "%s", fs_csd);
        csd_img = o.img; snprintf(csd_img_host, sizeof csd_img_host, "%s", o.host); snprintf(csd_img_inner, sizeof csd_img_inner, "%s", o.inner);
        return 0;
      }
      struct stat st; if (o.res || sh_stat(o.host, &st) || !S_ISDIR(st.st_mode)) return mkerr(0xD6, "Directory '%s' not found", name);
      if (!csd_img) snprintf(fs_psd, sizeof fs_psd, "%s", fs_csd);
      snprintf(fs_csd, sizeof fs_csd, "%s", o.host); csd_img = 0;
      return 0;
    }
    case 1: case 10: case 14: case 15: case 19: case 22: case 23: return 0;
    case 2: return 0;                              /* starting an application: nothing to tell */
    case 4: return cli_run_file(name, "");
    case 11: {                                     /* a temporary filing system from a name's prefix ("fs:" or "-fs-") */
      /* R1 out past the prefix and R2 the filing system to restore afterwards, or R1 kept and R2 -1 if none. */
      const char *p = name; int dash = *p == '-'; if (dash) p++;
      size_t l = 0; while (isalnum((unsigned char)p[l]) || p[l] == '_') l++;
      char term = p[l];
      int known = l && (term == (dash ? '-' : ':')) && ((l == 6 && !strncasecmp(p, "HostFS", 6)) || (l == 9 && !strncasecmp(p, "Resources", 9)));
      cpu.r[3] = 0;
      if (!known) { cpu.r[2] = 0xFFFFFFFFu; return 0; }
      cpu.r[1] += (uint32_t)(dash + l + 1); cpu.r[2] = FS_HOST; return 0;
    }
    case 13: cpu.r[1] = FS_HOST; return 0;
    case 20: {                                     /* the current filing system's module: R1 its base, R2 its R12 */
      extern uint32_t hostfs_base, hostfs_pw;
      cpu.r[1] = hostfs_base; cpu.r[2] = mem_rd32(hostfs_pw); return 0;
    }
    case 18: {                                     /* a file type's name: R2, R3 its eight characters, padded with spaces */
      uint32_t t = cpu.r[2] & 0xFFF; char var[32], txt[9]; snprintf(var, sizeof var, "File$Type_%03X", t);
      const char *n = vars_get(var, 1);
      if (!n || !*n) {
        /* As RISC OS's FileSwitch: Service_LookupFileType first, then "&xyz" and four spaces. */
        cpu.r[1] = 0x42; cpu.r[2] = t; service_call(0x42);
        if (cpu.r[1] == 0) return 0;
        snprintf(txt, sizeof txt, "&%03X    ", t);
      } else { int i = 0; for (; i < 8 && n[i]; i++) txt[i] = n[i]; for (; i < 8; i++) txt[i] = ' '; }
      cpu.r[2] = (uint32_t)(uint8_t)txt[0] | (uint32_t)(uint8_t)txt[1] << 8 | (uint32_t)(uint8_t)txt[2] << 16 | (uint32_t)(uint8_t)txt[3] << 24;
      cpu.r[3] = (uint32_t)(uint8_t)txt[4] | (uint32_t)(uint8_t)txt[5] << 8 | (uint32_t)(uint8_t)txt[6] << 16 | (uint32_t)(uint8_t)txt[7] << 24;
      return 0;
    }
    case 31: { int ok; uint32_t t = type_from_string(name, &ok); if (!ok) return mkerr(0x1E5, "Unknown file type"); cpu.r[2] = t; return 0; }
    case 21: {
      Handle *h = hget(cpu.r[1]); if (!h) return hclosed();
      if (h->res) { cpu.r[1] = h->data; cpu.r[2] = FS_RES; } else { cpu.r[1] = (uint32_t)h->fd; cpu.r[2] = FS_HOST; }
      return 0;
    }
    case 25: {
      char to[1024]; mem_str(to, sizeof to, cpu.r[2], 0);
      Obj a, b; err_t e = resolve(name, &a, 1, 0); if (e) return e;
      e = resolve(to, &b, 0, 0); if (e) return e;
      if (a.res || b.res) return mkerr(0xC1, "ResourceFS is read-only");
      if (in_img(&a) || in_img(&b)) {
        /* Within one image, by its filing system; from one place to another, not (as RISC OS says). */
        if (!in_img(&a) || !in_img(&b) || a.img != b.img || strcmp(a.host, b.host)) return mkerr(0xB0, "Bad rename");
        return imagefs_rename(a.img - 1, a.host, a.inner, b.inner);
      }
      /* Keep the type: carry the suffix to the new name. */
      char dest[2048]; uint32_t t; fs_type_of_host(a.host, &t);
      if (t == TYPE_DIR) snprintf(dest, sizeof dest, "%s", b.host); else typed_name(b.host, t, dest, sizeof dest);
      if (sh_rename(a.host, dest)) return mkerr(0xB0, "Bad rename");
      return 0;
    }
    case 26: {                                     /* copy: a file to a file, or (recursing, R3 bit 0) a directory */
      char to[1024]; mem_str(to, sizeof to, cpu.r[2], 0);
      uint32_t size, type; Obj a; err_t e = resolve(name, &a, 1, 0); if (e) return e;
      Cat c; catinfo(&a, &c);
      if (c.kind == 2 && (cpu.r[3] & 1)) {
        Obj b; e = resolve(to, &b, 0, 0); if (e) return e;
        if (a.res || in_img(&a) || b.res || in_img(&b)) return mkerr(0x1E5, "Directories are copied only between the computer's own folders");
        return copy_tree(a.host, b.host);
      }
      if (c.kind != 1 && c.kind != 3) return mkerr(0x1E5, "Only files can be copied");
      size = c.len; type = c.type;
      uint32_t tmp = heap_alloc(RMA_BASE, size + 1); if (!tmp) return mkerr(0x184, "Not enough memory");
      e = fs_load(name, tmp, 0, 0);
      if (!e) e = save_block(to, type == TYPE_UNTYPED ? 0xFFD : type, tmp, tmp + size, 0);
      heap_free(RMA_BASE, tmp);
      return e;
    }
    case 27: {
      Obj o; err_t e = resolve(name, &o, 1, 0); if (e) return e;
      if (o.res) return mkerr(0xC1, "ResourceFS is read-only");
      if (in_img(&o)) return imagefs_delete(o.img - 1, o.host, o.inner);
      if (sh_unlink(o.host) && sh_rmdir(o.host)) return mkerr(0xBD, "Can't wipe '%s'", name);
      return 0;
    }
    case 33: {
      const char *n = cpu.r[1] == FS_RES ? "Resources" : imagefs_plain_name(cpu.r[1]) ? imagefs_plain_name(cpu.r[1]) : "HostFS";
      uint32_t l = (uint32_t)strlen(n); if (l + 1 > cpu.r[3]) return mkerr(0x1E4, "Buffer overflow");
      mem_write(cpu.r[2], n, l + 1); return 0;
    }
    case 37: {
      char full[1024];
      /* R3 names the path variable itself (Run$Path); R4 is the path to use when it is unset. */
      char pv[256] = ""; if (cpu.r[3]) mem_str(pv, sizeof pv, cpu.r[3], 0);
      if (*pv && vars_get(pv, 0)) snprintf(full, sizeof full, "%s:%s", path_var(pv), name);
      else if (cpu.r[4]) { char p[256]; mem_str(p, sizeof p, cpu.r[4], 0); vars_set("RISCOS$Tmp$Path", p, 4); snprintf(full, sizeof full, "RISCOS$Tmp:%s", name); }
      else snprintf(full, sizeof full, "%s", name);
      char out[2048]; err_t e = canonical(full, out, sizeof out); if (e) return e;
      uint32_t len = (uint32_t)strlen(out);
      /* R5: the spare bytes, the terminator's counted among them, as RISC OS gives it: a program puts its own
       * terminator at the buffer's size less R5 (on the null), and sizes a buffer as 1 - R5 from a first call with 0. */
      if (cpu.r[2] && cpu.r[5] > len) mem_write(cpu.r[2], out, len + 1);
      cpu.r[5] = cpu.r[5] - len;
      return 0;
    }
    case 38: { uint32_t load = cpu.r[2]; cpu.r[2] = (load >> 20) == 0xFFF ? (load >> 8) & 0xFFF : TYPE_UNTYPED; return 0; }
    case 39: { uint32_t l = 1; mem_write(cpu.r[2], "$", 2); (void)l; return 0; }
    case 28: {                                     /* count */
      Obj o; err_t e = resolve(name, &o, 1, 0); if (e) return e;
      if (o.res) return mkerr(0x1E6, "Can't count in ResourceFS");
      uint32_t files = 0, bytes = 0; count_tree(o.host, cpu.r[3] & 1, &files, &bytes);
      cpu.r[2] = bytes; cpu.r[3] = files; return 0;
    }
    case 5: case 6: case 7: case 8: case 9: case 24: case 32:
      return os_cli(r == 5 ? "Cat" : r == 9 ? "Info" : "Cat");
    case 12: case 16: case 35: case 36: return imagefs_fscontrol(r);   /* filing systems in modules */
    default: return mkerr(0x1E6, "OS_FSControl %u not supported", r);
  }
}

err_t swi_files(uint32_t n) {
  switch (n) {
    case 0x08: return os_file();
    case 0x09: return os_args();
    case 0x0A: return os_bget();
    case 0x0B: return os_bput();
    case 0x0C: return os_gbpb();
    case 0x0D: return os_find();
    case 0x29: return os_fscontrol();
  }
  return mkerr(0x1E6, "SWI &%X not known", n);
}

/* For *Cat and *Info in cli.c: list a directory as RISC OS names with types. */
void fs_catalogue(const char *dir, void (*line)(const char *)) {
  Obj o; if (resolve(*dir ? dir : "@", &o, 1, 0) || o.res) { line("Not found"); return; }
  if (o.img) {
    ImgEntry *list; int n;
    err_t e = imagefs_list(o.img - 1, o.host, o.inner, 0, &list, &n);
    if (e) { line(errmsg(e)); return; }
    for (int i = 0; i < n; i++) {
      char out[700], tn[16], var[32]; uint32_t t = list[i].c.load;
      const char *nm = 0;
      if (list[i].c.kind == 2) nm = "Directory";
      else if ((t >> 20) == 0xFFF) { snprintf(tn, sizeof tn, "%03X", (t >> 8) & 0xFFF); snprintf(var, sizeof var, "File$Type_%03X", (t >> 8) & 0xFFF); nm = vars_get(var, 0); if (!nm) nm = tn; }
      else { snprintf(tn, sizeof tn, "%08X", t); nm = tn; }
      snprintf(out, sizeof out, "%-24s %-10s %u", list[i].name, nm, list[i].c.len);
      line(out);
    }
    free(list);
    return;
  }
  ShDir *d = sh_opendir(o.host); if (!d) { line("Not a directory"); return; }
  struct dirent *e; char **names = 0; int nn = 0;
  while ((e = sh_readdir(d))) { if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue; names = realloc(names, sizeof *names * (size_t)(nn + 1)); names[nn++] = strdup(e->d_name); }
  sh_closedir(d);
  for (int i = 1; i < nn; i++) for (int j = i; j > 0 && strcasecmp(names[j - 1], names[j]) > 0; j--) { char *t = names[j]; names[j] = names[j - 1]; names[j - 1] = t; }
  for (int i = 0; i < nn; i++) {
    char ro[512], path[2048], out[700]; ro_leaf(names[i], ro, sizeof ro);
    snprintf(path, sizeof path, "%s/%s", o.host, names[i]);
    uint32_t t; int k = fs_type_of_host(path, &t);
    char tn[16]; snprintf(tn, sizeof tn, "%03X", t & 0xFFF);
    char var[32]; snprintf(var, sizeof var, "File$Type_%03X", t & 0xFFF);
    const char *nm = vars_get(var, 0);
    snprintf(out, sizeof out, "%-24s %s", ro, k == 2 ? "Directory" : nm ? nm : tn);
    line(out);
    free(names[i]);
  }
  free(names);
}
