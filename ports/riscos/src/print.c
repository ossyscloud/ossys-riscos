/* Printing: RISC OS 5's own printer drivers, PDriver and PDriverPS (from RISC OS Open's !Printers, in the add-on), run
 * as they are. When PDriver is first loaded, PDriverPS is started and made the current printer, set up as !Printers
 * sets up a PostScript printer (its prologue files and paper beside the modules), so a program prints without
 * !Printers. What it prints goes where programs send it, `printer:` (Draw$PrintFile and the like): here a file in /tmp
 * that, when it is closed, is handed to OSSys's lpr, which makes the PostScript a PDF (with Ghostscript) and gives it
 * to the browser's print dialog, as other programs' jobs go (print_job).
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

int printer_on;

/* A string in the system heap for a SWI's argument (kept: a printer's name is read again by the driver). */
static uint32_t arm_string(const char *s) {
  uint32_t n = (uint32_t)strlen(s) + 1, a = heap_alloc(SYSHEAP_BASE, n);
  if (a) mem_write(a, s, n);
  return a;
}

void print_driver_start(void) {
  if (getenv("RISCOS_PRINTER") && !strcmp(getenv("RISCOS_PRINTER"), "0")) return;
  uint32_t regs[16], psr = cpu.cpsr; memcpy(regs, cpu.r, sizeof regs);
  /* Its files, as !Printers names them (Printers:ps.PSfiles...), beside the modules (the add-on's System.Printers),
   * which PDriverPS reads as it starts and at each job. Set only where nothing has set them (a !Printers run, a user's
   * own boot): !Printers, run, sets them again for the printer it is given. */
  static const char *const vars[][2] = {
    { "Printers$Path", "System:Printers." },
    { "PDriver$PSprologue", "Printers:ps.PSFiles.PSprolog" },
    { "PDriver$PSprologue2", "Printers:ps.PSFiles.Level2.PSprolog2" },
    { "PDriver$PSPaper", "Printers:ps.Paper.a4" },
  };
  for (unsigned i = 0; i < sizeof vars / sizeof vars[0]; i++) if (!vars_get(vars[i][0], 0)) vars_set(vars[i][0], vars[i][1], 4);
  /* The modules whose vectors the driver claims while a job is drawn (DrawV, ColourV, the Font Manager's calls), started
   * first, as in a ROM: one started later would claim its vector over the driver's and draw on the screen. */
  module_ensure("Draw"); module_ensure("ColourTrans"); module_ensure("FontManager");
  err_t e = module_ensure("PDriverPS");
  /* PostScript's driver (number 0) chosen; the printer: 300 dots an inch, colour (features bit 0, and bit 25, which
   * !Printers gives every PostScript printer), named "PostScript"; Level 2 (SetDriver's bits 3 up, the level less 1). */
  if (!e) { cpu.r[0] = 0; e = swi_call(0x80158); }                         /* PDriver_SelectDriver */
  if (!e) {
    cpu.r[1] = 300; cpu.r[2] = 300; cpu.r[3] = 0x2000001u; cpu.r[4] = arm_string("PostScript"); cpu.r[5] = 0; cpu.r[6] = 0; cpu.r[7] = 0;
    e = swi_call(0x80141);                                                 /* PDriver_SetInfo */
  }
  if (!e) { cpu.r[0] = 8; e = swi_call(0x8015C); }                         /* PDriver_SetDriver */
  /* The fonts a PostScript printer has, as !Printers' definitions of one list them (its font_list), each given to the
   * driver as resident (PDriver_MiscOp 0, flags bit 0) under the name it matches, the font and its encoding as
   * Font_ReadDefn gives them: so text in RISC OS's own outline fonts prints in the printer's (Ghostscript's)
   * PostScript fonts. A font not listed prints in Courier, as PDriverPS does with a font it does not know. */
  static const char *const fonts[][2] = {
    { "Clare.Medium", "AvantGarde-Book" }, { "Clare.Medium.Oblique", "AvantGarde-BookOblique" }, { "Clare.Demi", "AvantGarde-Demi" },
    { "Clare.Demi.Oblique", "AvantGarde-DemiOblique" }, { "Robinson.Demi", "Bookman-Demi" }, { "Robinson.Demi.Italic", "Bookman-DemiItalic" },
    { "Robinson.Light", "Bookman-Light" }, { "Robinson.Light.Italic", "Bookman-LightItalic" }, { "Corpus.Medium", "Courier" },
    { "Corpus.Bold", "Courier-Bold" }, { "Corpus.Bold.Oblique", "Courier-BoldOblique" }, { "Corpus.Medium.Oblique", "Courier-Oblique" },
    { "Homerton.Medium", "Helvetica" }, { "Homerton.Bold", "Helvetica-Bold" }, { "Homerton.Bold.Oblique", "Helvetica-BoldOblique" },
    { "Homerton.Narrow", "Helvetica-Narrow" }, { "Homerton.Narrow.Bold", "Helvetica-Narrow-Bold" },
    { "Homerton.Narrow.Bold.Oblique", "Helvetica-Narrow-BoldOblique" }, { "Homerton.Narrow.Oblique", "Helvetica-Narrow-Oblique" },
    { "Homerton.Medium.Oblique", "Helvetica-Oblique" }, { "NewHall.Bold", "NewCenturySchlbk-Bold" },
    { "NewHall.Bold.Italic", "NewCenturySchlbk-BoldItalic" }, { "NewHall.Medium.Italic", "NewCenturySchlbk-Italic" },
    { "NewHall.Medium", "NewCenturySchlbk-Roman" }, { "Pembroke.Bold", "Palatino-Bold" }, { "Pembroke.Bold.Italic", "Palatino-BoldItalic" },
    { "Pembroke.Medium.Italic", "Palatino-Italic" }, { "Pembroke.Medium", "Palatino-Roman" }, { "Trinity.Bold", "Times-Bold" },
    { "Trinity.Bold.Italic", "Times-BoldItalic" }, { "Trinity.Medium.Italic", "Times-Italic" }, { "Trinity.Medium", "Times-Roman" },
    { "Churchill.Medium.Italic", "ZapfChancery-MediumItalic" }, { "Sidney", "Symbol" }, { "Selwyn", "ZapfDingbats" },
  };
  for (unsigned i = 0; !e && i < sizeof fonts / sizeof fonts[0]; i++) {
    char name[80]; int symbol = fonts[i][0][0] == 'S';
    snprintf(name, sizeof name, symbol ? "%s" : "%s\\ELatin1", fonts[i][0]);
    uint32_t a = arm_string(name), b = arm_string(fonts[i][1]);
    cpu.r[0] = 0; cpu.r[1] = a; cpu.r[2] = b; cpu.r[3] = 1;
    e = swi_call(0x8015A);                                                 /* PDriver_MiscOp 0: a font (copied) */
    heap_free(SYSHEAP_BASE, a); heap_free(SYSHEAP_BASE, b);
  }
  if (e && verbose) fprintf(stderr, "[riscos] PostScript's printer driver: %s\n", errmsg(e));
  memcpy(cpu.r, regs, sizeof regs); cpu.cpsr = psr;
}

/* The job's title, from its PostScript (%%Title:), else RISC OS's. Kept to what makes a file's name. */
static void job_title(const char *host, const char *given, char *out, size_t size) {
  snprintf(out, size, "%s", given && *given ? given : "RISC OS printout");
  FILE *f = fopen(host, "rb"); if (!f) return;
  char buf[2048]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
  char *t = strstr(buf, "\n%%Title: ");
  if (!t) return;
  t += 10;
  size_t k = 0;
  while (*t && *t != '\n' && *t != '\r' && k + 1 < size) { char c = *t++; out[k++] = (c == '/' || (unsigned char)c < 32) ? '_' : c; }
  while (k && out[k - 1] == ' ') k--;
  if (k) out[k] = 0;
}

/* A job written to printer: and closed: to lpr, waited for, and the file removed. RISCOS_PRINT_TO=<dir> keeps it in that
 * directory instead (the tests, natively). An empty job is dropped. lpr's complaint (no Ghostscript for PostScript, no
 * desktop to print from) comes back as the error of the close. */
err_t print_job(const char *host, const char *title) {
  struct stat st;
  if (stat(host, &st) || st.st_size == 0) { unlink(host); return 0; }
  char name[200]; job_title(host, title, name, sizeof name);
  const char *to = getenv("RISCOS_PRINT_TO");
  if (to && *to) {
    char dst[2048]; snprintf(dst, sizeof dst, "%s/%s", to, name);
    for (int i = 2; !access(dst, F_OK); i++) snprintf(dst, sizeof dst, "%s/%s (%d)", to, name, i);
    int ok = !rename(host, dst);
    if (!ok && errno == EXDEV) {                                /* (another filing system: copied) */
      FILE *a = fopen(host, "rb"), *b = a ? fopen(dst, "wb") : 0;
      char buf[8192]; size_t n; ok = a && b;
      while (ok && (n = fread(buf, 1, sizeof buf, a)) > 0) ok = fwrite(buf, 1, n, b) == n;
      if (a) fclose(a);
      if (b && fclose(b)) ok = 0;
    }
    if (!ok) { err_t e = mkerr(0xC1, "Can't keep the print job in %s: %s", to, strerror(errno)); unlink(host); return e; }
    unlink(host);
    return 0;
  }
  int fds[2]; if (pipe(fds)) { unlink(host); return mkerr(0xC1, "Can't print: %s", strerror(errno)); }
  posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
  posix_spawn_file_actions_addclose(&fa, fds[0]);
  char *argv[] = { "lpr", "-J", name, (char *)host, 0 };
  pid_t pid; int r = posix_spawnp(&pid, "lpr", &fa, 0, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(fds[1]);
  char msg[512] = ""; size_t got = 0;
  for (;;) { ssize_t n = read(fds[0], msg + got, sizeof msg - 1 - got); if (n > 0) { got += (size_t)n; if (got == sizeof msg - 1) break; continue; } if (n < 0 && errno == EINTR) continue; break; }
  close(fds[0]); msg[got] = 0;
  int status = -1;
  if (!r) { int w; while (waitpid(pid, &w, 0) < 0) if (errno != EINTR) break; status = WIFEXITED(w) ? WEXITSTATUS(w) : 128; }
  unlink(host);
  if (r) return mkerr(0xC1, "Can't print: lpr is not here (%s)", strerror(r));
  if (status) {
    /* lpr's first line, without its own name. */
    char *nl = strchr(msg, '\n'); if (nl) *nl = 0;
    const char *m = !strncmp(msg, "lpr: ", 5) ? msg + 5 : msg;
    return mkerr(0xC1, "Can't print: %s", *m ? m : "lpr failed");
  }
  return 0;
}
