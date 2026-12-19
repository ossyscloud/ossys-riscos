/* OS_CLI: aliases, the kernel's own *commands, commands in modules, and *Run by file type (Absolute, AIF,
 * Utility, Module, Obey, BASIC through Alias$@RunType_xxx); Obey files; the supervisor's * prompt.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "shadow.h"
#include "addon.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

void printf_vdu(const char *fmt, ...) {
  char b[2048]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
  for (const char *p = b; *p; p++) { if (*p == '\n') { vdu_wrch(10); vdu_wrch(13); } else vdu_wrch((uint8_t)*p); }
}
static void line_out(const char *s) { printf_vdu("%s\n", s); }

/* The first word and the rest of a command line. */
static const char *split(const char *s, char *word, int size) {
  while (*s == ' ') s++;
  int o = 0;
  if (*s == '"') { s++; while (*s && *s != '"' && o < size - 1) word[o++] = *s++; if (*s) s++; }
  else while ((unsigned char)*s > ' ' && o < size - 1) word[o++] = *s++;
  word[o] = 0;
  while (*s == ' ') s++;
  return s;
}

/* ------------------------------------------------------------------------------------------------ running files */

/* The name a program's own windows (the screen it draws on without the Wimp) are titled by: the leaf of the file the
 * command runs when it is a file's run (*Run, a file type's run action, an Absolute or Utility file), as a task window is
 * named, else the leaf of the command's first word. A run is known by the command it gave (a run action's expansion,
 * which the program it starts takes as its command line) or by the command line staying as it was (Obey, a Utility). A
 * file in an application (!Run, !RunImage) gives the application's name. */
static char run_leaf[64], run_cmd[2048], run_env[1024];

static int same_command(const char *a, const char *b) {
  while (*a == ' ' || *a == '*') a++;
  while (*b == ' ' || *b == '*') b++;
  for (;;) {
    int sa = 0, sb = 0;
    while (*a == ' ' || *a == '\t') { a++; sa = 1; }
    while (*b == ' ' || *b == '\t') { b++; sb = 1; }
    if (!*a || !*b) return !*a && !*b;
    if (sa != sb || tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    a++; b++;
  }
}

static const char *leaf_of(const char *s, const char *end) {
  const char *l = s;
  for (const char *c = s; c < end; c++) if (*c == '.' || *c == ':' || *c == '/') l = c + 1;
  return l;
}

void cli_run_note(const char *name, const char *command) {
  if (!name) { run_leaf[0] = 0; return; }
  const char *end = name + strlen(name);
  const char *l = leaf_of(name, end);
  if (l[0] == '!' && l > name + 1) {
    /* (A file in an application: the application, without its "!") */
    const char *d = leaf_of(name, l - 1);
    if (d[0] == '!' && d + 1 < l - 1) { snprintf(run_leaf, sizeof run_leaf, "%.*s", (int)(l - 1 - d - 1), d + 1); goto noted; }
  }
  snprintf(run_leaf, sizeof run_leaf, "%s", l);
  { char *comma = strrchr(run_leaf, ','); if (comma && strlen(comma) == 4) *comma = 0; }   /* (a host name's ,xxx) */
noted:
  snprintf(run_cmd, sizeof run_cmd, "%s", command ? command : "");
  snprintf(run_env, sizeof run_env, "%s", env_cmdline);
}

void cli_title(char *out, size_t size) {
  if (run_leaf[0] && (same_command(env_cmdline, run_env) || (run_cmd[0] && same_command(env_cmdline, run_cmd)))) {
    snprintf(out, size, "%s", run_leaf); return;
  }
  char w[1024]; split(env_cmdline, w, sizeof w);
  const char *l = leaf_of(w, w + strlen(w));
  snprintf(out, size, "%s", *l ? l : "RISC OS");
}

static uint32_t parse_size(const char *s) {
  char *end; unsigned long v = strtoul(s, &end, 10);
  if (*end == 'K' || *end == 'k') v *= 1024; else if (*end == 'M' || *end == 'm') v *= 1024 * 1024;
  return (uint32_t)v;
}

/* A name given in the host's form, a host path (/a/b/!App) or a host directory's name with slashes (Unix:/a/b/!App),
 * as the canonical RISC OS name of the object, as OS_FSControl 37 gives it ($ under the root, else Unix:/a.b.!App):
 * components with a '.' before the leaf, so that ".!Run" after it names a file inside and a program finds the leaf
 * after the last '.'. 0 (out untouched) for any other name, or one that is not there. */
static int host_form_canonical(const char *name, char *out, int size) {
  if (name[0] != '/' && strncasecmp(name, "Unix:", 5)) return 0;
  char host[2048], ro[1100];
  if (fs_resolve(name, host, sizeof host, 0, 1)) return 0;
  fs_ro_name(host, ro, sizeof ro);
  return !fs_canonical(ro, out, size);
}

err_t cli_run_file(const char *name, const char *tail) {
  char full[1024]; snprintf(full, sizeof full, "%s", name);
  char host[2048]; uint32_t type;
  /* Run$Path for a plain name, as RISC OS does. */
  err_t e;
  if (!strchr(name, ':') && !strchr(name, '$') && name[0] != '@' && name[0] != '^' && name[0] != '/') {
    char rp[1100]; snprintf(rp, sizeof rp, "Run:%s", name);
    e = fs_resolve(rp, host, sizeof host, &type, 1);
    if (e) e = fs_resolve(name, host, sizeof host, &type, 1);
  } else e = fs_resolve(name, host, sizeof host, &type, 1);
  /* In ResourceFS (the ROM's applications, Obey files and resources): run by name, not by a host path. */
  int is_res = 0;
  if (e && !fs_type(name, &type, &is_res) && is_res) { e = 0; snprintf(host, sizeof host, "%s", name); }
  if (e) {
    if (!modules_dir[0]) return mkerr(0xFE, "File '%s' not found (and RISC OS's system files are not available: %s, for the group riscos)", name, RISCOS_SYSTEM_DIR);
    return mkerr(0xFE, "File '%s' not found", name);
  }
  if (type == 0x1000) {
    /* An application directory runs its !Run. */
    /* (A host path, /a/b/!App, is canonicalised first, so that ".!Run" after it names the file inside.) */
    char r[1100], canon[1024];
    if (host_form_canonical(name, canon, sizeof canon)) name = canon;
    snprintf(r, sizeof r, "%s.!Run", name);
    const char *leaf = strrchr(host, is_res ? '.' : '/');
    if (leaf && leaf[1] == '!') return cli_run_file(r, tail);
    return mkerr(0xB5, "'%s' is a directory", name);
  }
  /* An untyped file is loaded at its load address and entered at its execution address. */
  if (type == 0xFFFFFFFFu) {
    uint32_t load, exec, size;
    e = fs_load_exec(name, &load, &exec); if (e) return e;
    e = fs_load(name, 0xFFFFFFFFu, &size, 0); if (e) return e;
    if (load < APP_BASE || load + size > app_end || exec < load || exec >= load + size) return mkerr(0x1E5, "No writeable memory at this address");
    e = fs_load(name, load, 0, 0); if (e) return e;
    task_is26 = own26() && !getenv("RISCOS_32BIT");
    snprintf(env_cmdline, sizeof env_cmdline, "%s%s%s", name, *tail ? " " : "", tail);
    cli_run_note(name, env_cmdline);
    if (verbose) fprintf(stderr, "[riscos] running %s at &%X (%s-bit)\n", host, exec, task_is26 ? "26" : "32");
    env_defaults(); shim26_reset();
    enter_user(exec, task_is26 ? MODE_USR26 : MODE_USR);
  }
  char cmdline[2048]; snprintf(cmdline, sizeof cmdline, "%s%s%s", name, *tail ? " " : "", tail);
  switch (type) {
    case 0xFF8: {
      uint32_t size;
      e = fs_load(name, 0xFFFFFFFFu, &size, 0); if (e) return e;
      if (APP_BASE + size > app_end) return mkerr(0x1E5, "No writeable memory at this address");
      e = fs_load(name, APP_BASE, 0, 0); if (e) return e;   /* (by its RISC OS name: the host path is no RISC OS name outside $) */
      /* A program that starts with neither BLNV 0 nor MOV r0, r0 may be packed by a compressor of its own: FileSwitch
       * offers it to the modules (Service_UKCompression, R0 0) for one to unpack in place, where it is entered at R4,
       * then tells them it is ready (R0 1), as RISC OS does. */
      uint32_t entry = APP_BASE;
      uint32_t first = mem_rd32(APP_BASE);
      if (first != 0xFB000000u && first != 0xE1A00000u) {
        cpu.r[0] = 0; cpu.r[1] = 0xB7; cpu.r[2] = APP_BASE; cpu.r[3] = size; cpu.r[4] = APP_BASE;
        service_call(0xB7);
        if (!cpu.r[1] && cpu.r[4] >= APP_BASE && cpu.r[4] < app_end) entry = cpu.r[4];
        uint32_t now = cpu.r[3];
        cpu.r[0] = 1; cpu.r[1] = 0xB7; cpu.r[2] = APP_BASE; cpu.r[3] = now;
        service_call(0xB7);
      }
      /* AIF: SWI OS_Exit at +16; its address mode word says 26 or 32 bits. */
      int is26 = 0;
      if (mem_rd32(APP_BASE + 16) == 0xEF000011u) {
        uint32_t mode = mem_rd32(APP_BASE + 0x30) & 0xFF;
        is26 = mode != 32;
        uint32_t need = mem_rd32(APP_BASE + 0x14) + mem_rd32(APP_BASE + 0x18) + mem_rd32(APP_BASE + 0x20);
        if (APP_BASE + need > app_end) return mkerr(0x1E5, "Application needs %uK, only %uK available", need / 1024, (app_end - APP_BASE) / 1024);
      } else is26 = getenv("RISCOS_26BIT") != 0;
      if (getenv("RISCOS_26BIT")) is26 = 1;
      if (getenv("RISCOS_32BIT") || !own26()) is26 = 0;
      task_is26 = is26;
      snprintf(env_cmdline, sizeof env_cmdline, "%s", cmdline);
      cli_run_note(name, env_cmdline);
      if (verbose) fprintf(stderr, "[riscos] running %s (%s-bit)\n", host, is26 ? "26" : "32");
      env_defaults(); shim26_reset();
      enter_user(entry, is26 ? MODE_USR26 : MODE_USR);
    }
    case 0xFFC: {                                  /* Utility: a transient in the RMA, called with the tail */
      uint32_t size; e = fs_load(name, 0xFFFFFFFFu, &size, 0); if (e) return e;
      /* (Its workspace, 1024 bytes at R12, follows the code at the next word, as RISC OS gives it: a utility of a
       * length not a multiple of 4 keeps its words there, which an unaligned R12 would have turned into rotated loads.) */
      uint32_t ws = (size + 3) & ~3u;
      uint32_t b = heap_alloc(RMA_BASE, ws + 1024); if (!b) return mkerr(0x184, "Not enough memory for the utility");
      e = fs_load(name, b, 0, 0); if (e) { heap_free(RMA_BASE, b); return e; }   /* (by its RISC OS name, as its size was) */
      /* (R0 is the whole command, R1 its tail: a self-extracting archive finds where it is from R0.) */
      uint32_t cl = (uint32_t)strlen(cmdline), at = (uint32_t)(strlen(cmdline) - strlen(tail));
      uint32_t t = heap_alloc(SYSHEAP_BASE, cl + 2); mem_write(t, cmdline, cl); mem_wr8(t + cl, 13);
      uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
      cpu.r[0] = t; cpu.r[1] = t + at; cpu.r[12] = b + ws;
      cli_run_note(name, 0);   /* (kept after it returns: what it drew is shown afterwards) */
      uint32_t psr = call_arm(b, MODE_SVC);
      e = (psr & PSR_V) ? cpu.r[0] : 0;
      memcpy(cpu.r, regs, sizeof regs);
      heap_free(RMA_BASE, b); heap_free(SYSHEAP_BASE, t);
      return e;
    }
    default: {
      char var[40]; snprintf(var, sizeof var, "Alias$@RunType_%03X", type & 0xFFF);
      const char *tmpl = vars_get(var, 0);
      /* A zip file (Zip, &A91) runs as an Archive (&DDC) where only that has a run action, as an archiver of before
       * RISC OS 5 sets (SparkFS). */
      if (!tmpl && (type & 0xFFF) == 0xA91) tmpl = vars_get("Alias$@RunType_DDC", 0);
      if (!tmpl) return mkerr(0xDE, "No run action is defined for type &%03X ('%s')", type & 0xFFF, name);
      char t[1024]; snprintf(t, sizeof t, "%s", tmpl);
      char args[2048]; snprintf(args, sizeof args, "%s%s%s", name, *tail ? " " : "", tail);
      char out[2048]; e = substitute_args(args, t, out, sizeof out); if (e) return e;
      cli_run_note(name, out);
      return os_cli(out);
    }
  }
}

/* The user's PreDesk, as RISC OS's !Boot.Choices.Boot.PreDesk: the modules in Choices:Boot.PreDesk are loaded and its
 * Obey files run, in the order of their names, when a riscos process starts (each task is one), before its first
 * command, so that a module such as an emulator, or an archiver's modules with the settings they need, are in every
 * task. One that fails is reported and the rest still run. Without the directory this is one lookup of a name. */
void cli_predesk(void) {
  char host[2048]; uint32_t type;
  if (fs_resolve("Choices:Boot.PreDesk", host, sizeof host, &type, 1)) return;
  DIR *d = opendir(host); if (!d) return;
  char **names = 0; int n = 0; struct dirent *de;
  while ((de = readdir(d))) {
    char p[4200]; snprintf(p, sizeof p, "%s/%s", host, de->d_name);
    if (de->d_name[0] == '.' || !fs_type_of_host(p, &type) || (type != 0xFFA && type != 0xFEB)) continue;
    names = realloc(names, sizeof *names * (size_t)(n + 1)); names[n++] = strdup(p);
  }
  closedir(d);
  for (int i = 1; i < n; i++) for (int j = i; j > 0 && strcasecmp(names[j - 1], names[j]) > 0; j--) { char *t = names[j]; names[j] = names[j - 1]; names[j - 1] = t; }
  for (int i = 0; i < n; i++) {
    char ro[2100], cmd[2200]; fs_ro_name(names[i], ro, sizeof ro);
    uint32_t t = 0; fs_type_of_host(names[i], &t);
    snprintf(cmd, sizeof cmd, "%s %s", t == 0xFEB ? "Obey" : "RMLoad", ro);
    err_t e = cli_vectored(cmd);
    if (e) fprintf(stderr, "riscos: PreDesk: %s: %s\n", ro, errmsg(e));
    free(names[i]);
  }
  free(names);
}

/* Obey files in progress. A command in one may start an application, which leaves the C stack behind (enter_user); when
 * it ends by OS_Exit the kernel comes back here to go on with the next line, as RISC OS's Obey module does with an exit
 * handler of its own (an !Run's "Run Edit:Export", a BASIC program, before "Desktop_Edit"). An error ends them all. */
static int is_builtin(const char *word);

typedef struct { uint8_t *text; uint32_t len, at; int verbose; char dir[1024], args[2048]; } ObeyFrame;
static ObeyFrame obey_stack[16]; static int obey_depth;

void obey_abandon(int base) { while (obey_depth > base) free(obey_stack[--obey_depth].text); }
int obey_pending(void) { return obey_depth > 0; }

/* Programs for an emulator of 26-bit RISC OS that a module may have claimed CliV for. The personality
 * runs 26-bit programs itself, and a command that runs one is not offered to the claimant unless the user has listed
 * the program in Choices:Emulated: a text file, a name a line (with * and # as wildcards; | starts a comment), matched
 * against the program's canonical name and each directory it lies in, so that *.!App names an application wherever it
 * is. Asked only when CliV has a claimant, and read only when the command runs a 26-bit program. */
static int listed_for_emulator(const char *host) {
  uint8_t *d; uint32_t len;
  if (fs_read_all("Choices:Emulated", &d, &len)) return 0;
  char ro[2100], canon[2100];
  fs_ro_name(host, ro, sizeof ro);
  int found = 0;
  if (!fs_canonical(ro, canon, sizeof canon))
    for (uint32_t i = 0; i < len && !found;) {
      uint32_t e = i; while (e < len && d[e] != '\n' && d[e] != '\r') e++;
      char pat[1024]; uint32_t n = e - i < sizeof pat - 1 ? e - i : sizeof pat - 1; memcpy(pat, d + i, n); pat[n] = 0;
      i = e + 1;
      char *p = pat; while (*p == ' ' || *p == '\t') p++;
      size_t pl = strlen(p); while (pl && (p[pl - 1] == ' ' || p[pl - 1] == '\t')) p[--pl] = 0;
      if (!*p || *p == '|') continue;
      char cp[2100];
      if (!strpbrk(p, "*#") && !fs_canonical(p, cp, sizeof cp)) p = cp;     /* a name of an object that is there */
      char c[2100]; snprintf(c, sizeof c, "%s", canon);
      for (;;) {                                  /* the program, then each directory it is in */
        if (fs_wild(p, c)) { found = 1; break; }
        char *dot = strrchr(c, '.'); if (!dot || dot[-1] == '$' || dot[-1] == ':') break;
        *dot = 0;
      }
    }
  free(d);
  return found;
}

/* Whether a host file is a 26-bit program that the personality would run itself: an AIF image whose header says 26
 * bits (as *Run reads it), or a module that does not say it is 32-bit. */
static int own26_file(const char *host, uint32_t type) {
  if (type == 0xFFA) return module_file_is26(host);
  if (type != 0xFF8 || getenv("RISCOS_32BIT")) return 0;
  if (getenv("RISCOS_26BIT")) return 1;
  int fd = sh_open(host, O_RDONLY, 0); if (fd < 0) return 0;
  uint8_t h[0x34]; ssize_t n = read(fd, h, sizeof h); close(fd);
  if (n < (ssize_t)sizeof h) return 0;
  uint32_t swi = (uint32_t)h[16] | (uint32_t)h[17] << 8 | (uint32_t)h[18] << 16 | (uint32_t)h[19] << 24;
  return swi == 0xEF000011u && h[0x30] != 32;
}

/* Whether a command is offered to a claimant of CliV: not when it runs (by *Run, *Filer_Run, *RMLoad, *RMRun,
 * *RMEnsure's command or a file's name) a 26-bit program that the personality runs itself and the user has not listed
 * for the emulator. Everything else is, as RISC OS offers it, and so is all that a *command of the claimant's own runs
 * (AemuExecute's command is an explicit request for the emulator). */
int cli_claimant_depth;

int cli_offer(const char *line) {
  if (!own26() || cli_claimant_depth) return 1;   /* (RISCOS$26Bit Off, or within the emulator's own command) */
  char w[1024]; const char *r = line;
  for (int depth = 0; depth < 4; depth++) {
    while (*r == ' ' || *r == '*') r++;
    if (*r == '%') r++;
    if (*r == '/') r++;
    else {
      r = split(r, w, sizeof w);
      if (!strcasecmp(w, "RMEnsure")) { r = split(r, w, sizeof w); r = split(r, w, sizeof w); continue; }
      int named = !strcasecmp(w, "Run") || !strcasecmp(w, "Filer_Run") || !strcasecmp(w, "RMLoad") || !strcasecmp(w, "RMRun");
      if (!named) {
        char av[300]; snprintf(av, sizeof av, "Alias$%s", w);
        if (!*w || vars_get(av, 0) || module_has_command(w)) return 1;
        if (is_builtin(w)) return 1;
        r = line; while (*r == ' ' || *r == '*') r++;   /* the command is a file's name */
      }
    }
    split(r, w, sizeof w);
    char x[1024]; int l;
    if (strchr(w, '<') && !gstrans(w, x, sizeof x - 1, 0x80000000, &l)) { x[l] = 0; snprintf(w, sizeof w, "%s", x); }
    char host[2048], rp[1100]; uint32_t type;
    snprintf(rp, sizeof rp, "Run:%s", w);
    if ((strchr(w, ':') || fs_resolve(rp, host, sizeof host, &type, 1)) && fs_resolve(w, host, sizeof host, &type, 1)) return 1;
    return !own26_file(host, type) || listed_for_emulator(host);
  }
  return 1;
}

/* CliV's default routine, the command interpreter, keeping the registers of the vector's caller but for the results. */
err_t cli_default(void *line) {
  uint32_t regs[13]; memcpy(regs, cpu.r, sizeof regs);
  err_t e = os_cli((const char *)line);
  memcpy(cpu.r, regs, sizeof regs);
  return e;
}

/* A command as RISC OS's OS_CLI takes it: through CliV when a module has claimed it (an emulator that takes the
 * programs it runs), else to the command interpreter. Obey files' lines, the command a process starts with and a
 * task started in this process go so. */
err_t cli_vectored(const char *cmd) {
  if (!vector_has_claimants(5) || !cli_offer(cmd)) return os_cli(cmd);
  uint32_t n = (uint32_t)strlen(cmd) + 1, b = heap_alloc(SYSHEAP_BASE, n);
  if (!b) return os_cli(cmd);
  mem_write(b, cmd, n);
  uint32_t regs[13]; memcpy(regs, cpu.r, sizeof regs);
  cpu.r[0] = b;
  err_t e;
  if (call_vector_through(5, cli_default, (void *)cmd)) e = (cpu.cpsr & PSR_V) ? cpu.r[0] : 0;
  else e = os_cli(cmd);
  memcpy(cpu.r, regs, sizeof regs);
  heap_free(SYSHEAP_BASE, b);
  return e;
}

static err_t obey_run(int base) {
  while (obey_depth > base) {
    ObeyFrame *f = &obey_stack[obey_depth - 1];
    if (f->at >= f->len) { free(f->text); obey_depth--; continue; }
    uint32_t start = f->at;
    char line[1024]; uint32_t n = 0;
    while (f->at < f->len && f->text[f->at] != '\n' && f->text[f->at] != '\r') { if (n < sizeof line - 1) line[n++] = (char)f->text[f->at]; f->at++; }
    line[n] = 0;
    while (f->at < f->len && (f->text[f->at] == '\n' || f->text[f->at] == '\r')) f->at++;
    /* Obey$Dir: set when the file starts, and again when it goes on after another it ran, not before every line (a
     * file may set it itself for its next lines: Set Obey$Dir <dir>, then Obey <Obey$Dir>.!Setup). */
    static ObeyFrame *dir_of; static uint32_t dir_at;
    if (dir_of != f || dir_at != start) vars_set("Obey$Dir", f->dir, 4);
    char cmd[2048];
    /* substitute_args appends the unused arguments; an Obey line takes only what it names. */
    if (!strchr(line, '%') || substitute_obey(f->args, line, cmd, sizeof cmd)) snprintf(cmd, sizeof cmd, "%s", line);
    if (f->verbose) printf_vdu("%s\n", cmd);
    dir_of = f; dir_at = f->at;   /* (the next line of this file, if nothing else runs between, keeps Obey$Dir) */
    err_t e = cli_vectored(cmd);
    if (e) { obey_abandon(base); return e; }
  }
  return 0;
}

err_t obey_continue(void) { return obey_run(0); }

static err_t obey(const char *tail) {
  char name[1024]; const char *rest = split(tail, name, sizeof name);
  int verbose_obey = 0;
  if (!strcasecmp(name, "-v")) { verbose_obey = 1; rest = split(rest, name, sizeof name); }
  if (!strcasecmp(name, "-c")) rest = split(rest, name, sizeof name);
  /* With no file, the Obey file it is in ends there (If "<App$Dir>">"" Then Obey: already booted). */
  if (!*name) { if (obey_depth) obey_stack[obey_depth - 1].at = obey_stack[obey_depth - 1].len; return 0; }
  /* Named with variables (Obey <Obey$Dir>.!Boot): expanded, so that the new Obey$Dir is a directory's name */
  if (strchr(name, '<')) { char x[1024]; int l; err_t e = gstrans(name, x, sizeof x - 1, 0x80000000, &l); if (e) return e; x[l] = 0; snprintf(name, sizeof name, "%s", x); }
  if (obey_depth == (int)(sizeof obey_stack / sizeof obey_stack[0])) return mkerr(0x1E6, "Obey files nested too deeply");
  uint8_t *text; uint32_t len; err_t e = fs_read_all(name, &text, &len); if (e) return e;
  ObeyFrame *f = &obey_stack[obey_depth];
  f->text = text; f->len = len; f->at = 0; f->verbose = verbose_obey;
  /* Obey$Dir: the file's directory, as a RISC OS name (one given in the host's form canonicalised first, as RISC OS's
   * Obey$Dir always is: an application's !Run sets its <App>$Dir from it). */
  char canon[1024];
  if (host_form_canonical(name, canon, sizeof canon)) snprintf(name, sizeof name, "%s", canon);
  snprintf(f->dir, sizeof f->dir, "%s", name);
  char *dot = strrchr(f->dir, '.'); if (dot) *dot = 0; else snprintf(f->dir, sizeof f->dir, "@");
  snprintf(f->args, sizeof f->args, "%s", rest);   /* %0 is the first parameter after the file's name */
  return obey_run(obey_depth++);
}

/* ------------------------------------------------------------------------------------------------ commands */

typedef err_t (*Cmd)(const char *tail);

static err_t c_echo(const char *t) { char o[1024]; int l; err_t e = gstrans(t, o, sizeof o, 0x80000000, &l); if (e) return e; for (int i = 0; i < l; i++) vdu_wrch((uint8_t)o[i]); vdu_wrch(10); vdu_wrch(13); return 0; }
static err_t c_set(const char *t) { char n[256]; const char *v = split(t, n, sizeof n); if (!*n) return mkerr(0xDC, "Syntax: *Set <varname> <value>"); return vars_set(n, v, 0); }
static err_t c_setmacro(const char *t) { char n[256]; const char *v = split(t, n, sizeof n); return vars_set(n, v, 2); }
static err_t c_seteval(const char *t) {
  char n[256]; const char *v = split(t, n, sizeof n);
  int is_str; int32_t val; char s[256];
  err_t e = eval_expression(v, &is_str, &val, s, sizeof s); if (e) return e;
  if (is_str) return vars_set(n, s, 4);
  char num[16]; snprintf(num, sizeof num, "%d", val); return vars_set(n, num, 1);
}
static err_t c_unset(const char *t) { char n[256]; split(t, n, sizeof n); vars_unset(n); return 0; }
static err_t c_show(const char *t) { char n[256]; split(t, n, sizeof n); vars_show(n, line_out); return 0; }
/* A file to run, named with system variables (<Obey$Dir>.!Boot): expanded first, as RISC OS's Run and "/" do. */
static err_t run_named(const char *t) {
  char n[1024]; const char *r = split(t, n, sizeof n);
  if (strchr(n, '<')) { char x[1024]; int l; err_t e = gstrans(n, x, sizeof x - 1, 0x80000000, &l); if (e) return e; x[l] = 0; return cli_run_file(x, r); }
  return cli_run_file(n, r);
}
static err_t c_run(const char *t) { return run_named(t); }
/* *Filer_Run: in the desktop, the Filer runs the file as a new task once the caller has gone back to the Wimp; the
 * caller goes on at once. Here that task is a process of its own, started at the caller's next Wimp_Poll
 * (tasks_run_later). Outside the desktop, *Run. */
static err_t c_filer_run(const char *t) {
  if (!wimp_task_active() && !in_desktop) return run_named(t);
  char n[1024], x[1024], canon[1100], line[2300]; const char *r = split(t, n, sizeof n);
  int l; err_t e = gstrans(n, x, sizeof x - 1, 0x80000000, &l); if (e) return e;
  x[l] = 0;
  if (!host_form_canonical(x, canon, sizeof canon)) { e = fs_canonical(x, canon, sizeof canon); if (e) return e; }
  snprintf(line, sizeof line, "Run %s %s", canon, r);
  if (!tasks_run_later(line)) return mkerr(0x1E6, "%s could not be started", canon);
  return 0;
}
static err_t c_obey(const char *t) { return obey(t); }
static err_t c_modules(const char *t) { (void)t; modules_list(line_out); return 0; }
static err_t c_rmload(const char *t) { char n[1024]; const char *r = split(t, n, sizeof n); char h[2048]; err_t e = fs_resolve(n, h, sizeof h, 0, 1); if (e) return e; return module_load_file(h, r, 0); }
static err_t c_rmrun(const char *t) {
  char n[1024]; const char *r = split(t, n, sizeof n); char h[2048]; err_t e = fs_resolve(n, h, sizeof h, 0, 1); if (e) return e;
  uint32_t base; e = module_load_file(h, r, &base); if (e) return e;
  char title[64]; mem_str(title, sizeof title, base + mem_rd32(base + 16), 1);
  uint32_t nb = heap_alloc(SYSHEAP_BASE, 64); mem_write(nb, title, (uint32_t)strlen(title) + 1);
  uint32_t pb = heap_alloc(SYSHEAP_BASE, (uint32_t)strlen(r) + 1); mem_write(pb, r, (uint32_t)strlen(r) + 1);
  cpu.r[0] = 2; cpu.r[1] = nb; cpu.r[2] = pb;
  return swi_modules(0x1E);
}
/* A module's version from its help string, as RISC OS's kernel reads it for *RMEnsure: the text from column 16 (a tab
 * moving to the next multiple of 8), past spaces, so a title of 15 characters and a space reaches it as well as one
 * padded with tabs. A help string that is not laid out so but has a tab after its title gives what follows the tab. */
static double help_version(const char *help) {
  const char *p = help; int col = 0;
  while (*p && col < 16) { col = *p == '\t' ? (col + 8) & ~7 : col + 1; p++; }
  while (*p == ' ' || *p == '\t') p++;
  if (isdigit((unsigned char)*p)) return atof(p);
  const char *tab = strchr(help, '\t');
  if (!tab) return 0;
  while (*tab == '\t') tab++;
  return atof(tab);
}
/* What this kernel does itself, in place of RISC OS's modules of these names. GameModes, which old games load to have
 * the low-resolution numbered modes (13, 49 and their kin) on a monitor that lacked them: the screen here gives every
 * numbered mode, so the module's work is done and its 26-bit code is not needed. */
static const struct { const char *name; double version; } builtin[] = {
  { "UtilityModule", 5.30 }, { "CallASWI", 0.08 }, { "FileSwitch", 2.87 }, { "ResourceFS", 0.30 }, { "FPEmulator", 4.40 },
  { "WindowManager", 5.85 }, { "SoundDMA", 1.72 }, { "ADFS", 3.56 }, { "GameModes", 1.15 }, { 0, 0 } };
static err_t c_rmensure(const char *t) {
  char n[256], v[64]; const char *r = split(t, n, sizeof n); r = split(r, v, sizeof v);
  for (int i = 0; builtin[i].name; i++)
    if (!strcasecmp(n, builtin[i].name)) { if (builtin[i].version + 1e-9 >= atof(v)) return 0; return *r ? os_cli(r) : mkerr(0x101, "Module %s is too old", n); }
  err_t e = module_ensure(n);
  if (!e) {
    /* Compare versions from the help string: "Title\tx.yz (date)". */
    cpu.r[0] = 18; uint32_t nb = KBUF_BASE + 0x1F00; mem_write(nb, n, (uint32_t)strlen(n) + 1); cpu.r[1] = nb;
    if (!swi_modules(0x1E)) {
      uint32_t base = cpu.r[3]; char help[256]; mem_str(help, sizeof help, base + mem_rd32(base + 20), 1);
      if (help_version(help) + 1e-9 >= atof(v)) return 0;
    }
  }
  if (!*r) return mkerr(0x102, "Module %s not found", n);
  return os_cli(r);
}
static err_t c_rmkill(const char *t) {
  char n[256]; split(t, n, sizeof n); uint32_t nb = KBUF_BASE + 0x1F00; mem_write(nb, n, (uint32_t)strlen(n) + 1); cpu.r[0] = 4; cpu.r[1] = nb;
  err_t e = swi_modules(0x1E);
  /* (A module the kernel stands in for, and none of that name loaded: what is asked is done, its work staying.) */
  if (e && mem_rd32(e) == 0x102) for (int i = 0; builtin[i].name; i++) if (!strcasecmp(n, builtin[i].name)) return 0;
  return e;
}
static err_t c_dir(const char *t) { char n[1024]; split(t, n, sizeof n); uint32_t nb = KBUF_BASE + 0x1F00; mem_write(nb, n, (uint32_t)strlen(n) + 1); cpu.r[0] = 0; cpu.r[1] = *n ? nb : 0; return swi_files(0x29); }
static err_t c_cat(const char *t) { char n[1024]; split(t, n, sizeof n); fs_catalogue(n, line_out); return 0; }
static err_t c_type(const char *t) {
  char n[1024]; split(t, n, sizeof n);
  uint8_t *d; uint32_t len; err_t e = fs_read_all(n, &d, &len); if (e) return e;   /* (by name: also inside an image) */
  int prev = 0;
  for (uint32_t i = 0; i < len; i++) { int c = d[i]; if (c == '\n') { vdu_wrch(10); vdu_wrch(13); } else if (c == '\r') { if (prev != '\n') { vdu_wrch(10); vdu_wrch(13); } } else if (c == '\t' || c >= 32) vdu_wrch((uint8_t)c); prev = c; }
  free(d); return 0;
}
static err_t file_op(int reason, const char *t) {
  char n[1024]; split(t, n, sizeof n); uint32_t nb = KBUF_BASE + 0x1F00; mem_write(nb, n, (uint32_t)strlen(n) + 1);
  cpu.r[0] = (uint32_t)reason; cpu.r[1] = nb; cpu.r[4] = 0;
  err_t e = swi_files(0x08);
  if (!e && reason == 6 && cpu.r[0] == 0) return mkerr(0xD6, "File '%s' not found", n);
  return e;
}
static err_t c_delete(const char *t) { return file_op(6, t); }
static err_t c_remove(const char *t) { char n[1024]; split(t, n, sizeof n); uint32_t nb = KBUF_BASE + 0x1F00; mem_write(nb, n, (uint32_t)strlen(n) + 1); cpu.r[0] = 6; cpu.r[1] = nb; return swi_files(0x08); }
static err_t c_cdir(const char *t) { return file_op(8, t); }
static err_t c_settype(const char *t) {
  char n[1024], ty[64]; const char *r = split(t, n, sizeof n); split(r, ty, sizeof ty);
  uint32_t nb = KBUF_BASE + 0x1F00, tb = KBUF_BASE + 0x1E80; mem_write(nb, n, (uint32_t)strlen(n) + 1); mem_write(tb, ty, (uint32_t)strlen(ty) + 1);
  cpu.r[0] = 31; cpu.r[1] = tb; err_t e = swi_files(0x29); if (e) return e;
  uint32_t type = cpu.r[2];
  cpu.r[0] = 18; cpu.r[1] = nb; cpu.r[2] = type; return swi_files(0x08);
}
static err_t c_rename(const char *t) {
  char a[1024], b[1024]; const char *r = split(t, a, sizeof a); split(r, b, sizeof b);
  uint32_t ab = KBUF_BASE + 0x1F00, bb = KBUF_BASE + 0x1E00; mem_write(ab, a, (uint32_t)strlen(a) + 1); mem_write(bb, b, (uint32_t)strlen(b) + 1);
  cpu.r[0] = 25; cpu.r[1] = ab; cpu.r[2] = bb; return swi_files(0x29);
}
static err_t c_copy(const char *t) {
  char a[1024], b[1024], o[256]; const char *r = split(t, a, sizeof a); r = split(r, b, sizeof b);
  /* The options (Copy$Options, then the command's own): only R, recursing into directories, is acted on. */
  const char *dflt = vars_get("Copy$Options", 0);
  uint32_t flags = 0;
  for (int pass = 0; pass < 2; pass++) {
    snprintf(o, sizeof o, "%s", pass ? r : dflt ? dflt : "");
    for (const char *p = o; *p; p++) {
      int neg = *p == '~'; if (neg && p[1]) p++;
      if (toupper((unsigned char)*p) == 'R') flags = neg ? flags & ~1u : flags | 1u;
    }
  }
  uint32_t ab = KBUF_BASE + 0x1F00, bb = KBUF_BASE + 0x1E00; mem_write(ab, a, (uint32_t)strlen(a) + 1); mem_write(bb, b, (uint32_t)strlen(b) + 1);
  cpu.r[0] = 26; cpu.r[1] = ab; cpu.r[2] = bb; cpu.r[3] = flags; return swi_files(0x29);
}
#define SCRATCH_INFO (KBUF_BASE + 0x2000)   /* the kernel's scratch space: an entry of OS_GBPB 10 */
static err_t c_info(const char *t) {
  char n[1024]; split(t, n, sizeof n); uint32_t nb = KBUF_BASE + 0x1F00;
  /* A wildcarded leaf: each object that matches, by its leaf name (OS_GBPB 10 over the directory). */
  char *dot = strrchr(n, '.'), *leaf = dot ? dot + 1 : n;
  if (strpbrk(leaf, "*#")) {
    char dir[1024]; snprintf(dir, sizeof dir, "%.*s", dot ? (int)(dot - n) : 1, dot ? n : "@");
    uint32_t db = KBUF_BASE + 0x1E00, pb = KBUF_BASE + 0x1D00, buf = SCRATCH_INFO;
    mem_write(db, dir, (uint32_t)strlen(dir) + 1); mem_write(pb, leaf, (uint32_t)strlen(leaf) + 1);
    int found = 0;
    for (uint32_t at = 0; at != 0xFFFFFFFFu;) {
      cpu.r[0] = 10; cpu.r[1] = db; cpu.r[2] = buf; cpu.r[3] = 1; cpu.r[4] = at; cpu.r[5] = 256; cpu.r[6] = pb;
      err_t e = swi_files(0x0C); if (e) return e;
      at = cpu.r[4];
      if (!cpu.r[3]) continue;
      char nm[256]; mem_str(nm, sizeof nm, buf + 20, 0);
      printf_vdu("%-20s WR/R %03X %08X %08X %08X\n", nm, (mem_rd32(buf) >> 8) & 0xFFF, mem_rd32(buf), mem_rd32(buf + 4), mem_rd32(buf + 8));
      found = 1;
    }
    if (!found) return mkerr(0xD6, "File '%s' not found", n);
    return 0;
  }
  mem_write(nb, n, (uint32_t)strlen(n) + 1);
  cpu.r[0] = 23; cpu.r[1] = nb; err_t e = swi_files(0x08); if (e) return e;
  if (!cpu.r[0]) return mkerr(0xD6, "File '%s' not found", n);
  printf_vdu("%-20s WR/R %03X %08X %08X %08X\n", n, cpu.r[6] & 0xFFF, cpu.r[2], cpu.r[3], cpu.r[4]);
  return 0;
}
static err_t c_help(const char *t) {
  char n[256]; split(t, n, sizeof n);
  if (!*n) { printf_vdu("RISC OS 5 modules on OSSys's kernel (the riscos program).\nTry *Help Commands, or *Help <module or command>.\n"); return 0; }
  if (!strcasecmp(n, "Commands")) {
    printf_vdu("Kernel commands:\n  Echo Set SetEval SetMacro Unset Show Run Obey Help Modules RMLoad RMRun RMEnsure RMKill\n  Dir Cat Type Delete Remove CDir SetType Rename Copy Info If Error FX Time WimpSlot Go Quit\n");
    return 0;
  }
  if (!module_help(n)) printf_vdu("No help found on %s\n", n);
  return 0;
}
static err_t c_if(const char *t) {
  const char *then = 0;
  for (const char *p = t; *p; p++) if (!strncasecmp(p, " THEN ", 6)) { then = p; break; }
  if (!then) return mkerr(0xDC, "Syntax: *If <expression> Then <command> [Else <command>]");
  char ex[1024]; size_t n = (size_t)(then - t); if (n > 1023) n = 1023; memcpy(ex, t, n); ex[n] = 0;
  const char *rest = then + 6, *els = 0;
  /* (from the space after Then: "Then Else <command>" has an empty Then part) */
  for (const char *p = rest - 1; *p; p++) if (!strncasecmp(p, " ELSE ", 6)) { els = p; break; }
  char cmd[1024];
  int is_str; int32_t v; char s[256];
  err_t e = eval_expression(ex, &is_str, &v, s, sizeof s); if (e) return e;
  if (v) { size_t k = els ? (els > rest ? (size_t)(els - rest) : 0) : strlen(rest); if (k > 1023) k = 1023; memcpy(cmd, rest, k); cmd[k] = 0; return os_cli(cmd); }
  if (els) return os_cli(els + 6);
  return 0;
}
static err_t c_error(const char *t) {
  char n[64]; const char *r = split(t, n, sizeof n);
  uint32_t num = 0; if (isdigit((unsigned char)n[0]) || n[0] == '&') num = (uint32_t)strtoul(n[0] == '&' ? n + 1 : n, 0, n[0] == '&' ? 16 : 10); else r = t;
  char msg[256]; int l; gstrans(r, msg, sizeof msg, 0x80000000, &l);
  return mkerr(num, "%s", msg);
}
static err_t c_fx(const char *t) {
  uint32_t v[3] = { 0, 0, 0 }; int k = 0;
  for (const char *p = t; *p && k < 3;) { while (*p == ' ' || *p == ',') p++; if (!*p) break; char *e; v[k++] = (uint32_t)strtoul(p, &e, 0); p = e; }
  cpu.r[0] = v[0]; cpu.r[1] = v[1]; cpu.r[2] = k > 2 ? v[2] : 0;
  return swi_call(0x06);
}
static err_t c_time(const char *t) { (void)t; const char *d = vars_get("Sys$Date", 0); char dd[64]; snprintf(dd, sizeof dd, "%s", d ? d : ""); printf_vdu("%s %s.%s\n", dd, vars_get("Sys$Year", 0), vars_get("Sys$Time", 0)); return 0; }
/* *WimpSlot [-min] <min> [-max] <max> [-next] <next>: a slot smaller than min grows to it. One larger than max is
 * left (the ROM's Edit, a module task, shrinks its slot to 12K so, then grows it by what it needs and finds too little
 * here). */
static err_t c_wimpslot(const char *t) {
  uint32_t v[3] = { 0, 0, 0 }; int given[3] = { 0, 0, 0 }, pos = 0;
  char w[64];
  for (const char *p = split(t, w, sizeof w);; p = split(p, w, sizeof w)) {
    if (!*w) break;
    int k = !strcasecmp(w, "-min") ? 0 : !strcasecmp(w, "-max") ? 1 : !strcasecmp(w, "-next") ? 2 : -1;
    if (k >= 0) { p = split(p, w, sizeof w); pos = k; }
    if (pos < 3) { v[pos] = parse_size(w); given[pos] = 1; pos++; }
    if (!*p) break;
  }
  if (given[0] && v[0] && APP_BASE + v[0] > app_end) set_app_end(APP_BASE + v[0]);
  return 0;
}
static err_t c_go(const char *t) {
  uint32_t addr = APP_BASE; char w[64]; const char *r = split(t, w, sizeof w);
  if (*w && *w != ';') addr = (uint32_t)strtoul(w, 0, 16); else r = t;
  if (*r == ';') r++;
  snprintf(env_cmdline, sizeof env_cmdline, "Go %s", r);
  env_defaults(); shim26_reset();
  enter_user(addr, task_is26 ? MODE_USR26 : MODE_USR);
}
static err_t c_load(const char *t) {
  char n[1024], a[64]; const char *r = split(t, n, sizeof n); split(r, a, sizeof a);
  uint32_t nb = KBUF_BASE + 0x1F00; mem_write(nb, n, (uint32_t)strlen(n) + 1);
  cpu.r[0] = 255; cpu.r[1] = nb; cpu.r[2] = *a ? (uint32_t)strtoul(a, 0, 16) : 0; cpu.r[3] = *a ? 0 : 1;
  return swi_files(0x08);
}
static err_t c_quit(const char *t) {
  (void)t;
  if (!oneshot && (cpu.cpsr & 0x1F) != MODE_USR && (cpu.cpsr & 0x1F) != MODE_USR26) { vdu_end(); exit(0); }
  cpu.r[1] = 0; return swi_call(0x11);
}
static err_t c_ignore(const char *t) { (void)t; return 0; }
static err_t c_audio(const char *t) { return sound_command("Audio", t); }
static err_t c_speaker(const char *t) { return sound_command("Speaker", t); }
static err_t c_stereo(const char *t) { return sound_command("Stereo", t); }
static err_t c_iconsprites(const char *t) { char n[1024]; split(t, n, sizeof n); return wimp_iconsprites(n); }
/* Whether a command only loads a module (*RMLoad, *RMEnsure, *Run of a module file) or sets one up (an Obey file of
 * nothing but commands of modules loaded here): a Wimp_StartTask of one is done in this process, since a module is the
 * task's that loads it (one process a task), as an application's !RunImage loads its helpers by *WimpTask. */
int cli_loads_module(const char *line) {
  char w[1024]; const char *r = split(line, w, sizeof w);
  const char *n = w; while (*n == '*') n++;
  if (!strcasecmp(n, "RMLoad") || !strcasecmp(n, "RMRun") || !strcasecmp(n, "RMEnsure")) return 1;
  if (!strcasecmp(n, "Run")) split(r, w, sizeof w);              /* (else the command is the file's name) */
  else if (n != w) memmove(w, n, strlen(n) + 1);
  char x[1024]; int l;
  if (strchr(w, '<') && !gstrans(w, x, sizeof x - 1, 0x80000000, &l)) { x[l] = 0; snprintf(w, sizeof w, "%s", x); }
  uint32_t type; int is_res;
  if (fs_type(w, &type, &is_res)) return 0;
  if (type == 0xFFA) return 1;
  if (type != 0xFEB) return 0;
  /* An Obey file of nothing but commands of modules loaded here (an application's settings for its helpers). */
  uint8_t *d; uint32_t len; if (fs_read_all(w, &d, &len)) return 0;
  int ok = 1, any = 0;
  for (uint32_t i = 0; i < len && ok;) {
    uint32_t e = i; while (e < len && d[e] != '\n' && d[e] != '\r') e++;
    char ln[256]; uint32_t n = e - i < sizeof ln - 1 ? e - i : sizeof ln - 1; memcpy(ln, d + i, n); ln[n] = 0;
    char c[256]; split(ln, c, sizeof c);
    const char *cn = c; while (*cn == '*') cn++;
    if (*cn && *cn != '|') { any = 1; ok = module_loaded_command(cn); }
    i = e + 1;
  }
  free(d);
  return ok && any;
}
static err_t c_wimptask(const char *t) {
  while (*t == ' ') t++;
  uint32_t nb = KBUF_BASE + 0x1F00; mem_write(nb, t, (uint32_t)strlen(t) + 1);
  uint32_t regs[16]; memcpy(regs, cpu.r, sizeof regs);
  cpu.r[0] = nb; err_t e = swi_call(0x400DE);                     /* Wimp_StartTask */
  memcpy(cpu.r, regs, sizeof regs);
  return e;
}
/* *Filer_Boot: what the Filer does with an application it sees: its !Boot run, else its !Sprites loaded; nothing for an
 * application that is not there (as the Filer, which only boots what it finds). */
static int object_type(const char *name) {
  uint32_t nb = KBUF_BASE + 0x1F00, regs[16]; memcpy(regs, cpu.r, sizeof regs);
  mem_write(nb, name, (uint32_t)strlen(name) + 1);
  cpu.r[0] = 23; cpu.r[1] = nb;
  int type = swi_files(0x08) ? 0 : (int)cpu.r[0];
  memcpy(cpu.r, regs, sizeof regs);
  return type;
}
static err_t c_filer_boot(const char *t) {
  char n[1024], p[1100]; split(t, n, sizeof n);
  if (!*n) return mkerr(0xDC, "Syntax: *Filer_Boot <application>");
  snprintf(p, sizeof p, "%s.!Boot", n);
  if (object_type(p) == 1) return run_named(p);
  snprintf(p, sizeof p, "%s.!Sprites", n);
  if (object_type(p) == 1) return c_iconsprites(p);
  return 0;
}
/* *Filer_OpenDir: a viewer of OSSys's Filer, on a directory or inside an archive (serve.c). */
static err_t c_filer_opendir(const char *t) { char n[1024]; split(t, n, sizeof n); return serve_open_dir(n); }
/* *ADFS: old programs select "the disc" so. The personality's files are the one disc there is, already the current
 * filing system, and RISC OS 5's ADFS (which looks for a disc controller and finds none) is never started. */
static err_t c_disc_fs(const char *t) { (void)t; return 0; }
/* *Desktop: outside the desktop, refused (the desktop is OSSys's own). In it, as RISC OS's *Desktop once the Wimp is
 * running, a task that only starts what is not running yet and ends: here there is nothing to start (an application
 * that loaded a module with a task of its own starts "Desktop" so, to wake that task). */
static err_t c_desktop(const char *t) {
  (void)t;
  if (in_desktop || wimp_task_active()) return 0;
  return mkerr(0x1E5, "The desktop is OSSys's own: RISC OS applications in windows come in a later stage");
}

static const struct { const char *name; Cmd fn; } commands[] = {
  { "Echo", c_echo }, { "Set", c_set }, { "SetMacro", c_setmacro }, { "SetEval", c_seteval }, { "Unset", c_unset },
  { "Show", c_show }, { "Run", c_run }, { "Obey", c_obey }, { "Help", c_help }, { "Modules", c_modules },
  { "RMLoad", c_rmload }, { "RMRun", c_rmrun }, { "RMEnsure", c_rmensure }, { "RMKill", c_rmkill },
  { "Dir", c_dir }, { "Cat", c_cat }, { "Ex", c_cat }, { "LCat", c_cat }, { "Type", c_type }, { "List", c_type },
  { "Delete", c_delete }, { "Remove", c_remove }, { "Wipe", c_delete }, { "CDir", c_cdir }, { "SetType", c_settype },
  { "Rename", c_rename }, { "Copy", c_copy }, { "Info", c_info }, { "FileInfo", c_info }, { "If", c_if },
  { "Error", c_error }, { "FX", c_fx }, { "Time", c_time }, { "WimpSlot", c_wimpslot }, { "Go", c_go },
  { "Load", c_load }, { "Quit", c_quit }, { "Key", c_ignore }, { "Configure", c_ignore }, { "Status", c_ignore },
  { "Access", c_ignore }, { "Stamp", c_ignore }, { "Opt", c_ignore }, { "Shut", c_ignore }, { "Spool", c_ignore },
  { "SpoolOn", c_ignore }, { "IconSprites", c_iconsprites }, { "Pointer", c_ignore }, { "Desktop", c_desktop },
  { "Unplug", c_ignore }, { "RMReInit", c_ignore }, { "RMTidy", c_ignore }, { "Filer_Run", c_filer_run },
  { "WimpTask", c_wimptask }, { "Audio", c_audio }, { "Speaker", c_speaker }, { "Stereo", c_stereo }, { "SoundGain", c_ignore },
  { "TaskWindow", taskwin_command }, { "Filer_OpenDir", c_filer_opendir }, { "Filer_CloseDir", c_ignore }, { "Filer_Boot", c_filer_boot }, { "ADFS", c_disc_fs },
  { 0, 0 },
};

static int is_builtin(const char *word) {
  for (int i = 0; commands[i].name; i++) if (!strcasecmp(commands[i].name, word)) return 1;
  return 0;
}

err_t os_cli(const char *line) {
  char buf[1024]; snprintf(buf, sizeof buf, "%s", line);
  buf[strcspn(buf, "\r\n")] = 0;
  char *p = buf;
  while (*p == ' ' || *p == '*') p++;
  if (!*p || *p == '|') return 0;
  int no_alias = 0;
  if (*p == '%') { no_alias = 1; p++; }
  if (*p == '/') return run_named(p + 1);
  char word[256]; const char *tail = split(p, word, sizeof word);
  if (verbose) fprintf(stderr, "[riscos] *%s\n", p);
  /* An abbreviation: "Cat." for Cat, "." alone for Cat. */
  size_t wl = strlen(word);
  if (!no_alias) {
    char av[300]; snprintf(av, sizeof av, "Alias$%s", word);
    const char *alias = vars_get(av, 0);
    if (alias) {
      char tmpl[1024]; snprintf(tmpl, sizeof tmpl, "%s", alias);
      char out[2048]; err_t e = substitute_args(tail, tmpl, out, sizeof out); if (e) return e;
      return os_cli(out);
    }
  }
  if (wl > 1 && word[wl - 1] == '.') {
    word[--wl] = 0;
    for (int i = 0; commands[i].name; i++) if (!strncasecmp(commands[i].name, word, wl)) return commands[i].fn(tail);
  }
  for (int i = 0; commands[i].name; i++) if (!strcasecmp(commands[i].name, word)) return commands[i].fn(tail);
  err_t e;
  if (module_find_command(word, &e, tail)) return e;
  /* A command's name run into what follows, as "FX200,1" or "RUN<App$Dir>.Main": the letters are the command when
   * what comes after them is not a letter (nor the full stop of an abbreviation, nor the underscore names have), the
   * rest its first argument. */
  size_t nl = 0;
  while (isalpha((unsigned char)word[nl])) nl++;
  if (nl && word[nl] && word[nl] != '.' && word[nl] != '_') {
    char rest[1100]; snprintf(rest, sizeof rest, "%s%s%s", word + nl, *tail ? " " : "", tail);
    word[nl] = 0;
    for (int i = 0; commands[i].name; i++) if (!strcasecmp(commands[i].name, word)) return commands[i].fn(rest);
    if (module_find_command(word, &e, rest)) return e;
    word[nl] = rest[0];
  }
  return cli_run_file(word, tail);
}

/* The supervisor: the * prompt, running each line. */
void cli_supervisor(void) {
  uint32_t buf = KBUF_BASE + 0x3000;
  for (;;) {
    vdu_wrch('*');
    cpu.r[0] = buf; cpu.r[1] = 255; cpu.r[2] = 32; cpu.r[3] = 255;
    swi_call(0x0E);
    if (cpu.cpsr & PSR_C) { cpu.r[0] = 126; swi_call(0x06); printf_vdu("\nEscape\n"); continue; }
    char line[260]; uint32_t n = cpu.r[1]; if (n > 255) n = 255;
    mem_read(line, buf, n); line[n] = 0;
    cli_run_note(0, 0);
    err_t e = os_cli(line);
    if (e) printf_vdu("%s\n", errmsg(e));
  }
}
