/* riscos: runs RISC OS programs and modules on OSSys, one task a process.
 *   riscos                      the supervisor's * prompt
 *   riscos BASIC                BBC BASIC V
 *   riscos -quit prog,ffb       a BASIC program (any *command works: the arguments are one command line)
 *   riscos unzip,ff8 -l a.zip   an application
 *   riscos -run /x/prog,ffb a   a file *Run by its host path, with its arguments: how the personalities' table starts
 *                               a BASIC, Obey, Absolute or Utility file, or an application's !Run,feb
 *   riscos -open /x/!App /y/f   a file opened by the application that runs its type: the application's !Boot, then
 *                               *Run on the file (the Filer's run action for a type a RISC OS application's !Boot claims)
 *   riscos --boot, --sprites    what the Filer reads of an application, without the machine (icons.c)
 *   riscos --lazy-filter <file> the #lazy line for !Boot/Variables: which names a file of variables taken when first
 *                               asked for may hold (vars.c)
 * Options before the command: -26 or -32 (force the mode of a program that does not say), -v (trace),
 * -modules <dir>, -root <dir> (what $ is: /home by default). Without modules the add-on is fetched (addon.c).
 * For the build: -vars <file> (variables read from the file, if it is there, before the command, and written back to
 * it after), -loaded <file> (the modules then loaded from outside the system's, appended to it as an index) and
 * -sprites <dir> (what the Wimp's sprite pool holds at the end, as PNG files there: an application's !Boot run for the
 * sprites the Filer shows it with).
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include "screen.h"
#include "addon.h"
#include "wimp.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __wasm__
#include <ossys.h>
#include <ossys/abi.h>

/* RISC OS turned off in Configure ▸ System: why, or 0. A new task is refused however it is started (the
 * personalities' table already refuses the files it recognises; this is for `riscos` named, and an application's run
 * action). Without the Personalities module, never. */
static const char *turned_off(void) {
  ossys_handle p; ossys_string_option_t why = { 0 };
  if (ossys_lookup(OSSYS_SYSTEM_PERSONALITIES, &p) != 0) return 0;
  int r = ossys_system_personalities_refused(p, "riscos", &why);
  ossys_drop(p);
  return r == 0 && why.some ? why.value : 0;
}

/* Configure ▸ RISC OS's choices, those not given for this run: "Give programs all their memory at start" (the option
 * personalities.riscos.map-all, "on") and "Desktop font" (personalities.riscos.desktop-font, "Homerton.Medium", or
 * unset for the system font), and "Translate ARM code as it runs" (personalities.riscos.translate, "off" to leave
 * everything to the interpreter). */
static void configure_chosen(int *map_all, int *desktop_font, int *translate) {
  ossys_handle w; const char *v;
  if (ossys_lookup(OSSYS_DESKTOP_WIMP, &w) != 0) return;
  v = 0; if (map_all) *map_all = ossys_desktop_wimp_get_option(w, "personalities.riscos.map-all", &v) == 0 && v && !strcmp(v, "on");
  v = 0; if (desktop_font) *desktop_font = ossys_desktop_wimp_get_option(w, "personalities.riscos.desktop-font", &v) == 0 && v && !strcmp(v, "Homerton.Medium");
  v = 0; if (translate) *translate = !(ossys_desktop_wimp_get_option(w, "personalities.riscos.translate", &v) == 0 && v && !strcmp(v, "off"));
  ossys_drop(w);
}
#endif

static void stats_at_exit(void) { mem_report(stderr); }

static int is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }

/* -open: an Obey file in /tmp that runs the application's !Boot (so its Obey$Dir is the application's, which ResFind
 * and the like read), then *Run of each file named after it by its host path. */
static char obey[64];
static int open_with(const char *app, char **files, int n, char *command, size_t size) {
  char ro[2100], boot[2100];
  snprintf(boot, sizeof boot, "%s/!Boot,feb", app);
  snprintf(obey, sizeof obey, "/tmp/riscos-open-%d,feb", (int)getpid());
  FILE *out = fopen(obey, "w"); if (!out) return -1;
  /* (A ROM application, "Resources:$.Apps.!Draw", has its !Boot in ResourceFS, named so as its own !Run does.) */
  int rom = !strncasecmp(app, "Resources:", 10);
  if (rom) fprintf(out, "Run %s.!Boot\n", app);
  else if (!access(boot, R_OK)) { fs_ro_name(app, ro, sizeof ro); fprintf(out, "Run %s.!Boot\n", ro); }
  for (int k = 0; k < n; k++) { fs_ro_name(files[k], ro, sizeof ro); fprintf(out, "\nRun %s\n", ro); }
  if (fclose(out)) return -1;
  fs_ro_name(obey, ro, sizeof ro);
  snprintf(command, size, "Obey %s", ro);
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && (!strcmp(argv[1], "--boot") || !strcmp(argv[1], "--sprites"))) return icons_main(argc, argv);
  if (argc == 3 && !strcmp(argv[1], "--lazy-filter")) return vars_lazy_filter(argv[2], stdout) ? 1 : 0;
#ifdef __wasm__
  const char *off = turned_off();
  if (off) { fprintf(stderr, "riscos: %s\n", off); return 126; }
#endif
  const char *mods = getenv("RISCOS_MODULES"), *root = getenv("RISCOS_ROOT"), *open_app = 0, *run_file = 0, *vars_file = 0, *loaded_file = 0, *sprites_dir = 0, *given_command = 0;
  if (mods && !*mods) mods = 0;
  if (getenv("RISCOS_TRACE")) verbose = atoi(getenv("RISCOS_TRACE")) ? atoi(getenv("RISCOS_TRACE")) : 1;
  int i = 1;
  for (; i < argc && argv[i][0] == '-'; i++) {
    if (!strcmp(argv[i], "-v")) verbose++;
    else if (!strcmp(argv[i], "-26")) setenv("RISCOS_26BIT", "1", 1);
    else if (!strcmp(argv[i], "-32")) setenv("RISCOS_32BIT", "1", 1);
    else if (!strcmp(argv[i], "-modules") && i + 1 < argc) mods = argv[++i];
    else if (!strcmp(argv[i], "-root") && i + 1 < argc) root = argv[++i];
    else if (!strcmp(argv[i], "-vars") && i + 1 < argc) vars_file = argv[++i];
    else if (!strcmp(argv[i], "-loaded") && i + 1 < argc) loaded_file = argv[++i];
    else if (!strcmp(argv[i], "-sprites") && i + 1 < argc) sprites_dir = argv[++i];
    else if (!strcmp(argv[i], "-open") && i + 1 < argc) open_app = argv[++i];
    else if (!strcmp(argv[i], "-run") && i + 1 < argc) { run_file = argv[++i]; i++; break; }   /* what follows is the file's */
    else if (!strcmp(argv[i], "-command") && i + 1 < argc) { given_command = argv[++i]; i++; break; }   /* a command line as it is */
    else if (!strcmp(argv[i], "-quit")) continue;   /* BASIC's own option: keep it for the command */
    else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      printf("usage: riscos [-26|-32] [-v] [-modules dir] [-root dir] [command ...]\n"
             "       riscos -run <file> [arguments]           (*Run of a file by its host path)\n"
             "       riscos -command <line>                   (the line given whole, as Wimp_StartTask gives it)\n"
             "       riscos -open <application> <file> ...    (the application's !Boot, then *Run of each file)\n");
      return 0;
    } else break;
  }
  /* -quit belongs to BASIC: "riscos -quit prog" means "BASIC -quit prog". */
  int quit = !run_file && i > 1 && !strcmp(argv[i - 1], "-quit");
  /* The modules: -modules, else RISCOS_MODULES, else the image's /usr/systems/riscos/system, the group riscos's, used in
   * place (absent to one outside the group, or not readable: as if the image had none), else an add-on already
   * unpacked into /home/!Boot/Resources/emulators/RISCOS (left alone when the image's is there); none of them, the
   * add-on is fetched where this riscos names an address for it. */
  if (!mods) {
    static char addon[2100];
    snprintf(addon, sizeof addon, "%s/System/Modules", addon_dir());
    const char *dirs[] = { RISCOS_SYSTEM_FILES "/System/Modules", addon, 0 };
    for (int k = 0; dirs[k]; k++) if (is_dir(dirs[k]) && !access(dirs[k], R_OK | X_OK)) { mods = dirs[k]; break; }
    if (!mods) mods = addon_fetch();
  }
  if (!root) root = is_dir("/home") ? "/home" : "/";
  snprintf(fs_root, sizeof fs_root, "%s", root);
  char cwd[1024];
  if (getcwd(cwd, sizeof cwd) && !strncmp(cwd, fs_root, strlen(fs_root))) snprintf(fs_csd, sizeof fs_csd, "%s", cwd);
  else snprintf(fs_csd, sizeof fs_csd, "%s", fs_root);

  /* -open: a running task may open each file itself, as on RISC OS (wimp_tasks.c); the application opens the rest. */
  if (open_app) {
    int left = i;
    for (int k = i; k < argc; k++) {
      char abs[2100];
      if (argv[k][0] == '/' || !getcwd(cwd, sizeof cwd)) snprintf(abs, sizeof abs, "%s", argv[k]); else snprintf(abs, sizeof abs, "%s/%s", cwd, argv[k]);
      if (!tasks_offer_open(abs)) argv[left++] = argv[k];
    }
    if (left == i) return 0;
    argc = left;
  }

  char command[1024] = ""; size_t l = 0;
  if (open_app) {
    in_desktop = 1;
    if (open_with(open_app, argv + i, argc - i, command, sizeof command)) { perror("riscos: /tmp"); return 1; }
    i = argc;
    l = strlen(command);
  }
  if (run_file) {
    /* (The kernel and the POSIX personality give the file's whole path; a relative one is the current directory's.) */
    static char host[2100]; char ro[2100];
    if (run_file[0] == '/' || !getcwd(cwd, sizeof cwd)) snprintf(host, sizeof host, "%s", run_file);
    else snprintf(host, sizeof host, "%s/%s", cwd, run_file);
    fs_ro_name(host, ro, sizeof ro);
    l = (size_t)snprintf(command, sizeof command, "Run %s", ro);
    /* An application's !Run, alone: its !Boot first, as the Filer of RISC OS had run it when it first saw the
     * application (its variables set, its sprites in the Wimp's pool, which its icon on the icon bar is drawn from). */
    static char whole[2100];
    char *leaf = strrchr(host, '/'), boot[2200];
    if (i >= argc && leaf && !strcasecmp(leaf + 1, "!Run,feb")) {
      in_desktop = 1;
      snprintf(whole, sizeof whole, "%s", host);
      *leaf = 0;
      snprintf(boot, sizeof boot, "%s/!Boot,feb", host);
      char *files[1] = { whole };
      if (!access(boot, R_OK) && !open_with(host, files, 1, command, sizeof command)) { open_app = host; l = strlen(command); }
      else *leaf = '/';
    }
  }
  /* -command: a line given whole (Wimp_StartTask's), its spaces and quotes as they were written. */
  if (given_command) l = (size_t)snprintf(command, sizeof command, "%s", given_command);
  if (quit) l += (size_t)snprintf(command, sizeof command, "BASIC -quit");
  const char *program = quit && i < argc ? argv[i] : 0;
  for (; i < argc && l < sizeof command - 2; i++) {
    int sp = strchr(argv[i], ' ') != 0;
    l += (size_t)snprintf(command + l, sizeof command - l, "%s%s%s%s", l ? " " : "", sp ? "\"" : "", argv[i], sp ? "\"" : "");
  }
  if (program) cli_run_note(strrchr(program, '/') ? strrchr(program, '/') + 1 : program, command);   /* (a file's run: titled by it) */

  /* Every region's memory mapped at the start, as before memory was given as used: RISCOS_MAP_ALL (1 or 0) for one
   * run, else Configure's choice. The desktop font: RISCOS_DESKTOP_FONT (1 Homerton.Medium, 0 the system font) for
   * one run, else Configure's. */
  const char *all = getenv("RISCOS_MAP_ALL"), *df = getenv("RISCOS_DESKTOP_FONT");
  if (all && *all) mem_all = atoi(all) != 0;
  if (df && *df) desktop_outline = atoi(df) != 0;
#ifdef __wasm__
  /* (The translator: RISCOS_JIT for one run, else Configure's choice, passed on as jit.c reads it.) */
  const char *jt = getenv("RISCOS_JIT"); int translate = 1;
  if (!(all && *all) || !(df && *df) || !(jt && *jt)) configure_chosen(all && *all ? 0 : &mem_all, df && *df ? 0 : &desktop_outline, jt && *jt ? 0 : &translate);
  if (!translate) setenv("RISCOS_JIT", "0", 1);
#endif
  vdu_init();
  kernel_init();
  screen_init(mods);                 /* the system font lies beside the modules */
  vars_init();
  if (mods) {
    modules_init(mods);
    /* System:Modules.X finds them when the directory is called Modules (the add-on's layout). */
    char p[1100]; snprintf(p, sizeof p, "Unix:%s", mods);
    size_t pl = strlen(p); while (pl > 6 && p[pl - 1] == '/') p[--pl] = 0;    /* (named with a slash at its end) */
    char *slash = strrchr(p, '/');
    if (slash && !strcasecmp(slash + 1, "Modules")) { slash[1] = 0; vars_set("System$Path", p, 4); }
    /* Messages first: the ROM's text and resources, in ResourceFS, which MessageTrans and the rest read. */
    extern int modules_no_lazy;
    modules_no_lazy = 1;
    static const char *core[] = { "Messages", "MessageTrans", "TerritoryManager", "UK", 0 };
    for (int k = 0; core[k]; k++) { err_t e = module_ensure(core[k]); if (e && verbose) fprintf(stderr, "[riscos] %s: %s\n", core[k], errmsg(e)); }
    modules_no_lazy = 0;
    cli_predesk();
  } else if (verbose) fprintf(stderr, "[riscos] no RISC OS modules found: set RISCOS_MODULES\n");
  /* What the resource applications' boot files set (System$Path, Font$Path, aliases, file types...), worked out when the
   * image was built (riscos -vars), and the modules they loaded, known to be loaded when first used: as RISC OS's boot
   * sequence had left them, without running those files at every start. Its System$Path follows the system's. */
  if (mods) {
    char sys[1100]; snprintf(sys, sizeof sys, "%s", vars_get("System$Path", 0) ? vars_get("System$Path", 0) : "");
    vars_load_text(RISCOS_SYSTEM_DIR "/riscos/!Boot/Variables");
    const char *now = vars_get("System$Path", 0);
    if (*sys && now && strncmp(now, sys, strlen(sys))) { char both[2200]; snprintf(both, sizeof both, "%s,%s", sys, now); vars_set("System$Path", both, 4); }
    modules_index(RISCOS_SYSTEM_DIR "/riscos/!Boot/Modules");
    /* And what the applications' own !Boot files set (each run when the image was built, as the Filer runs one when it
     * first sees the application), taken when first asked for. RISCOS_APPVARS names another file (the tests). */
    const char *av = getenv("RISCOS_APPVARS");
    vars_lazy(av ? av : RISCOS_SYSTEM_DIR "/riscos/!Boot/AppVariables");
  }
  if (vars_file) vars_load_text(vars_file);
  const char *given = getenv("RISCOS_VARS");          /* a starting task's variables (Wimp_StartTask) */
  extern int started_by_wimp;
  if (given && *given) { started_by_wimp = 1; vars_load(given); unsetenv("RISCOS_VARS"); }
  /* What the session's other tasks have set and loaded (not for the build's runs, whose variables are their own). */
  if (!vars_file && !loaded_file && !sprites_dir) shared_start();
  /* An application's !Run, a file opened by an application and a task another started are the desktop's. */
  if (started_by_wimp) in_desktop = 1;
  /* So is an application run by name (riscos Run <dir>.!App, as a shell starts one): its !Run is written for the
   * desktop. Outside it the SharedCLibrary does not grow a program's slot by Wimp_SlotSize, and Zap's configuration
   * program, given 256K by its !Run, runs out of memory there ("Out of memory", then no Messages for Zap's module). */
  if (!run_file && !open_app && !given_command && !in_desktop && !strncasecmp(command, "Run ", 4)) {
    char name[1024], host[2100]; const char *n = command + 4;
    while (*n == ' ') n++;
    size_t nl = strlen(n);
    if (*n == '"' && nl > 1 && n[nl - 1] == '"') { n++; nl -= 2; }
    if (nl < sizeof name && !memchr(n, ' ', nl)) {
      memcpy(name, n, nl); name[nl] = 0;
      uint32_t type;
      const char *leaf = name;
      for (const char *c = name; *c; c++) if (*c == '.' || *c == ':' || *c == '/') leaf = c + 1;
      if (leaf[0] == '!' && !fs_resolve(name, host, sizeof host - 12, &type, 1) && is_dir(host)) {
        strcat(host, "/!Run,feb");
        if (!access(host, R_OK)) in_desktop = 1;
      }
    }
  }
  snprintf(start_command, sizeof start_command, "%s", command);
  start_app = open_app;
  if (getenv("RISCOS_STATS")) atexit(stats_at_exit);
  struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
  int status = kernel_main(*command ? command : 0);
  if (vars_file && vars_save_text(vars_file)) perror(vars_file);
  if (loaded_file && modules_save_loaded(loaded_file)) perror(loaded_file);
  if (sprites_dir) wimp_pool_save(sprites_dir);
  sound_finish();
  if (open_app) unlink(obey);
  screen_end();
  vdu_end();
  if (getenv("RISCOS_STATS")) {
    clock_gettime(CLOCK_MONOTONIC, &t1);
    extern double vdu_waited;
    double s = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9 - vdu_waited;
    fprintf(stderr, "[riscos] %llu instructions in %.3f s: %.1f million a second\n", (unsigned long long)cpu.count, s, (double)cpu.count / s / 1e6);
    jit_report(stderr);
  }
  return status;
}
