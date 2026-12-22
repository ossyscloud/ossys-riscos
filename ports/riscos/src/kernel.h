/* The thin RISC OS kernel of ours: what the interpreter's SWIs reach, and the parts shared between its files.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_KERNEL_H
#define RISCOS_KERNEL_H

#include "arm.h"
#include "jit.h"
#include <stdio.h>

/* The memory map, RISC OS 5's: application space from &8000 (its soft limit &20000000, as OS_DynamicArea 26 and
 * OS_ReadDynamicArea give it; this kernel holds a slot to APP_MAX), the RMA at &20000000, the system heap at
 * &30000000, dynamic areas from &40000000, the ROM's modules at &FC000000. So the space between the application
 * slot and 64 MiB is free, as a module that keeps a 26-bit world there expects. The kernel's own page of
 * trampolines is in zero page, where RISC OS keeps its workspace on this machine, so that 26-bit code reaches it. */
#define APP_BASE      0x00008000u
#define APP_END       0x01000000u   /* the default application space: 16 MiB less 32 KiB */
#define APP_MAX       0x01C00000u
/* 26-bit modules' code: a heap of its own in the application space's top 2 MiB below APP_MAX, made only when the
 * first one loads (mod26_area), when the slot may no longer reach it. It lies below the space from APP_MAX up that an
 * emulator of 26-bit RISC OS keeps its world in, so both can be present. */
#define MOD26_SIZE    0x00200000u
#define MOD26_BASE    (APP_MAX - MOD26_SIZE)
/* and 32 KiB below the heap, mapped with it: a module made by the old stubs relocates a null weak reference (its
 * root stack size) to its base less &8000 and reads it, which on RISC OS lands in the RMA. */
#define MOD26_BELOW   0x8000u
#define APP_LIMIT     0x20000000u   /* AplWorkMaxSize: the hard limit of application space */
#define RMA_BASE      0x20000000u
#define RMA_SIZE      0x00C00000u
#define SYSHEAP_BASE  0x30000000u
#define SYSHEAP_SIZE  0x00100000u
#define KBUF_BASE     0x30100000u   /* the kernel's buffers in guest memory */
#define KWORDS        (KBUF_BASE + 0x8000)  /* kernel words OS_ReadSysInfo 6 hands out */
/* The privileged modes' stacks, where RISC OS 5 has them: each at the start of a megabyte of its own (C code finds
 * its stack limit as sp AND NOT &FFFFF), above 2 GiB. */
#define IRQ_STACK_BASE 0xFA100000u
#define IRQ_STACK_TOP  0xFA102000u
#define SVC_STACK_BASE 0xFA200000u
#define SVC_STACK_TOP  0xFA208000u
#define ABT_STACK_BASE 0xFA300000u
#define ABT_STACK_TOP  0xFA302000u
#define UND_STACK_BASE 0xFA400000u
#define UND_STACK_TOP  0xFA402000u
/* The sound system's workspace at its fixed place, as RISC OS 5's kernel keeps it: SoundDMA's and SoundChannels'
 * words from SOUND_WS, the two DMA buffers above them. Both modules address it directly. */
#define SOUND_WS      0xFAFF4000u
#define SOUND_WS_SIZE 0x00004000u
#define DA_BASE       0x40000000u   /* dynamic areas, from here up */
/* The system's numbered areas of their own (the screen is at SCREEN_BASE): 3 the system sprites, 5 the RAM disc,
 * each mapped as it grows; 6 the free pool, which is never mapped (its base is only what it reports). */
#define SPRITE_DA_BASE  0x32000000u
#define SPRITE_DA_MAX   0x01000000u
#define RAMDISC_DA_BASE 0x38000000u
#define RAMDISC_DA_MAX  0x08000000u
#define FREEPOOL_BASE   0xE0000000u
#define PAGE4K          0x1000u
#define RAM_TOTAL       0x04000000u   /* 16,384 pages of 4 KiB, as OS_ReadMemMapInfo says */
#define KPAGE         0x00007000u   /* the kernel's trampolines (stop traps, default handlers, the HAL): 4 KiB */
/* SWI OS_Exit: the return address a program is entered with, so that one ending with MOV pc, lr exits. */
#define KEXIT         (KPAGE + 0x720u)

/* Addresses in the trampoline page: each holds SWI (OS_Private + n). */
#define TRAP_SWI_BASE 0xDFF00u      /* our private SWI numbers (X bit clear): never a real one */
enum { TRAP_RETURN, TRAP_ERROR, TRAP_EXIT, TRAP_ESCAPE, TRAP_EVENT, TRAP_UPCALL, TRAP_UNDEF, TRAP_PABORT,
       TRAP_DABORT, TRAP_ADDREX, TRAP_CALLBACK, TRAP_UNUSEDSWI, TRAP_BREAK, TRAP_VENEER_RET, TRAP_HLINE, TRAP_VEC_PASS, TRAP_VEC_CLAIM,
       /* the processor vectors' own routines (the kernel's handling of each exception), by vector number */
       TRAP_PV_BRANCH0, TRAP_PV_UNDEF, TRAP_PV_SWI, TRAP_PV_PABORT, TRAP_PV_DABORT, TRAP_PV_ADDREX, TRAP_PV_IRQ, TRAP_COUNT };
#define PROCVECS 7
#define TRAP_ADDR(n) (KPAGE + 4u * (n))
/* The HAL's routines (hal.c): two instructions each in the trampoline page, the first a SWI of ours. */
#define HAL_SWI_BASE 0xDFFC0u
#define HAL_ADDR(n) (KPAGE + 0x800u + 8u * (n))
void hal_init(void);
void hal_call(uint32_t n);


/* Error blocks: a word of number and a message. Native code makes them in a ring of buffers in guest memory. */
typedef uint32_t err_t;             /* 0 for none, else the guest address of an error block */
err_t mkerr(uint32_t number, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
const char *errmsg(err_t e);        /* the message of an error, as a host string (a static buffer) */

/* The 26-bit shim (shim26.c): the veneers into the 32-bit SharedCLibrary are SWIs of ours, &DE000 to &DEFFF. */
#define VENEER_SWI_BASE 0xDE000u
int shim26_is_veneer(uint32_t num);
void shim26_call(uint32_t num);
void shim26_return(void);
err_t shim26_lib_init(int module);  /* SharedCLibrary_LibInitAPCS_R, or (module) LibInitModule */
void shim26_reset(void);
int own26(void);                    /* the personality runs 26-bit programs itself (RISCOS$26Bit not Off) */
/* Whether an address is 26-bit modules' code: in their area once it exists (svc26_lo, svc26_hi; see mod26_area). */
err_t mod26_area(void);             /* makes the 26-bit modules' area when the first one loads */

/* The environment handlers of OS_ChangeEnvironment. */
enum { ENV_MEMLIMIT, ENV_UNDEF, ENV_PABORT, ENV_DABORT, ENV_ADDREX, ENV_OTHER, ENV_ERROR, ENV_CALLBACK, ENV_BREAK,
       ENV_ESCAPE, ENV_EVENT, ENV_EXIT, ENV_UNUSEDSWI, ENV_EXCDUMP, ENV_APPSPACE, ENV_CAO, ENV_UPCALL, ENV_COUNT };
typedef struct { uint32_t handler, r12, buffer; } EnvHandler;
extern EnvHandler env[ENV_COUNT];
void env_defaults(void);

extern Arm cpu;
/* Whether an address is 26-bit modules' code: in their area once it exists (svc26_lo, svc26_hi). */
static inline int is_mod26(uint32_t a) { return a - cpu.svc26_lo < cpu.svc26_hi - cpu.svc26_lo; }
extern uint32_t app_end;            /* the application space's end (OS_GetEnv's R1) */
extern char env_cmdline[1024];      /* the current command line (OS_GetEnv's R0) */
extern int verbose;                 /* RISCOS_TRACE: report SWIs and module loads on stderr */

/* Calls ARM code at addr in the given mode, returning when it returns to the stop trap. The registers going in
 * and coming back are cpu.r[]; the caller's PC, mode and R13/R14 are kept. Returns the callee's PSR. */
uint32_t call_arm(uint32_t addr, uint32_t mode);
extern int arm_depth;               /* call_arm's nesting: 0 when the program runs at its own top level */

/* Starts a program afresh at the top level (never returns): an application's entry, a handler. */
__attribute__((noreturn)) void enter_user(uint32_t pc, uint32_t mode);
/* Raises an error as a non-X SWI does: to the error handler (never returns). */
__attribute__((noreturn)) void raise_error(err_t e, uint32_t pc);

/* SWI dispatch. */
err_t swi_call(uint32_t number);    /* as a SWI from the current state (registers in cpu.r) */
int swi_number(const char *name);   /* -1 when unknown */
const char *swi_name(uint32_t number, char *buf, int size);

/* Pieces in other files. */
err_t os_cli(const char *line);                                   /* cli.c */
err_t cli_vectored(const char *cmd);              /* through CliV first, when it has a claimant and the command is for it */
err_t cli_default(void *line);                    /* CliV's default routine: the command interpreter */
int cli_offer(const char *line);                  /* whether a command is offered to a claimant of CliV */
extern int cli_claimant_depth;                    /* inside a *command of a module that has claimed CliV */
void cli_predesk(void);                           /* the modules of Choices:Boot.PreDesk, at a process's start */
err_t cli_run_file(const char *name, const char *tail);
void cli_run_note(const char *name, const char *command);   /* the file a command runs, which titles its windows */
void cli_title(char *out, size_t size);              /* the name a program's own windows are titled by */
int cli_loads_module(const char *line);
void cli_supervisor(void);
err_t vars_set(const char *name, const char *value, int type);   /* vars.c: type 0 string, 1 number, 2 macro, 4 literal */
const char *vars_get(const char *name, int expand);              /* null when unset; a static buffer */
err_t gstrans(const char *in, char *out, int size, int flags, int *len);
err_t swi_vars(uint32_t n);
err_t swi_files(uint32_t n);                                       /* files.c */
err_t swi_vdu(uint32_t n);                                         /* vdu.c */
err_t swi_modules(uint32_t n);                                     /* modules.c */
err_t swi_heap(void);                                              /* heap.c */
err_t swi_hardware(void);                                          /* hal.c */
void obey_abandon(int base);                     /* cli.c: Obey files in progress */
int obey_pending(void);
err_t obey_continue(void);
err_t swi_wimp(uint32_t n);
err_t swi_taskmanager(uint32_t n);
err_t swi_hourglass(uint32_t n);
err_t swi_sound0(uint32_t n);                                       /* sound.c: SoundDMA's SWIs */
err_t swi_socket(uint32_t n);                                       /* internet.c: the Internet module's sockets */
err_t swi_resolver(uint32_t n);                                     /* internet.c: the Resolver's */
err_t sound_command(const char *name, const char *tail);
extern int sound_live;                    /* sound is being made: sound_pump is to be called at safe points */
void sound_pump(int at_wait);             /* the sound interrupt, if due: from the poll (at_wait 0) or a wait of ours (1) */
int sound_wait_ms(void);                  /* how long a wait may sleep before the next fill is due (1 to 20 ms) */
void sound_touch(void);                   /* a sound SWI: the sound system wakes if it has gone quiet */
void sound_finish(void);                  /* the program's end: what sounds plays out */
int wimp_task_active(void);                                        /* wimp.c */
/* taskwin.c: *TaskWindow, a program run as a task whose output and keys go by messages to the task showing it. */
extern int taskwin_on;
err_t taskwin_command(const char *tail);
void taskwin_out(uint8_t c);                   /* every byte OS_WriteC is given, while on */
int taskwin_in(int timeout_cs);                /* a key: -1 when the time ran out, -2 Escape */
void taskwin_poll(void);                       /* now and then while the program runs */
void taskwin_error(const char *msg);
void taskwin_finished(void);                   /* the command has ended: the prompt, or the task ends */
int tasks_run_later(const char *command);                          /* wimp_tasks.c: a new task, at the next Wimp_Poll */
err_t wimp_iconsprites(const char *file);
int wimp_pool_save(const char *dir);                                /* the pool as PNG files (the build's !Boot runs) */
uint32_t heap_alloc(uint32_t heap, uint32_t size);
int heap_free(uint32_t heap, uint32_t block);
void heap_init(uint32_t heap, uint32_t size);
uint32_t heap_used(uint32_t heap);
void modules_report(FILE *f, uint32_t *rom, uint32_t *own);
void mem_report(FILE *f);
extern int desktop_outline;         /* Homerton.Medium as the desktop font (RISCOS_DESKTOP_FONT, Configure's choice) */
uint32_t desktop_font_handle(void);  /* kernel.c: RISC OS 5's desktop font in this process's Font Manager, or 0 */
extern int mem_all;                 /* every region mapped whole at the start (RISCOS_MAP_ALL, Configure's choice) */
err_t eval_expression(const char *expr, int *is_string, int32_t *value, char *str, int size); /* vars.c */

/* Files (files.c). */
err_t fs_resolve(const char *roname, char *host, int size, uint32_t *type, int must_exist);
int fs_type_of_host(const char *host, uint32_t *type);
uint32_t fs_type_of_leaf(const char *leaf);              /* a host leaf's type, by its ,xxx suffix or extension */
void fs_ro_name(const char *host, char *out, int size);   /* a host path as a RISC OS name: $. under the root, else Unix: */
err_t fs_load(const char *roname, uint32_t addr, uint32_t *size, uint32_t *type);
err_t fs_read_all(const char *roname, uint8_t **data, uint32_t *len);
err_t fs_type(const char *roname, uint32_t *type, int *is_res);
err_t fs_load_exec(const char *roname, uint32_t *load, uint32_t *exec);   /* an untyped file's addresses */
err_t fs_canonical(const char *name, char *out, int size);   /* as OS_FSControl 37 gives it */
int fs_wild(const char *pat, const char *s);              /* * and #, without regard to case */
void fs_close_all(void);
void fs_set_areas(const char *choices, const char *scrap);  /* host directories made on first write */
void resfs_register(uint32_t block);
void resfs_deregister(uint32_t block);
extern char fs_root[1024];          /* the host directory that is $ */
extern char fs_csd[1024];           /* the currently selected directory, a host path */

/* Modules (modules.c). */
void modules_init(const char *dir);
void modules_index(const char *path);       /* more modules, by an index of whole paths */
int modules_save_loaded(const char *path);  /* the modules loaded from outside the system's, appended as such an index */
err_t module_load_file(const char *host, const char *tail, uint32_t *base);
int module_find_command(const char *name, err_t *e, const char *tail);   /* runs a module's *command; 0 if none */
err_t module_swi(uint32_t number, int *found);
uint32_t module_swi_number(const char *name);                    /* ~0u when none */
const char *module_swi_name(uint32_t number, char *buf, int size);
int vector_has_claimants(uint32_t vec);
int vector_claimed_in(uint32_t vec, uint32_t lo, uint32_t hi);
int call_vector(uint32_t vec);                                   /* through its claimants, with cpu.r[]: 1 if one claimed it */
int call_vector_through(uint32_t vec, err_t (*dflt)(void *), void *arg);   /* the same, with the default routine */
void service_call(uint32_t service);                              /* to every module, with cpu.r[] */
/* A printer driver is on (Service_Print, R2 non-zero, until it says off): while it is, what draws goes through the
 * vectors it claims, WrchV (OS_WriteC and the rest, OS_Plot as VDU 25) and SpriteV (OS_SpriteOp), as on RISC OS. */
/* The pointer's shapes (wimp.c): one programmed (1 to 4; idx its pixels' colours, 0 to 3, w by h; each pixel sx by sy
 * of the page's; name the sprite's, "ptr_default" being the desktop's own pointer), the pointer's colours 1 to 3
 * (&BBGGRR), and the one chosen (OS_Byte 106: 0 none; the old one is returned). pointer_program takes RISC OS's form
 * of two bits a pixel at an address, a row width bytes (OS_Word 21,0, Wimp_SetPointerShape); data 0 or -1 changes
 * nothing. */
void pointer_define(int n, const uint8_t *idx, int w, int h, int hx, int hy, int sx, int sy, const char *name);
void pointer_palette(int c, uint32_t bbggrr);
int pointer_select(int n);
void pointer_program(uint32_t n, uint32_t data, uint32_t width, uint32_t height, uint32_t hx, uint32_t hy);
extern int printer_on;
err_t print_job(const char *host, const char *title);             /* a printer: job closed, handed to OSSys (print.c) */
void print_driver_start(void);                                     /* PDriver loaded: its PostScript driver chosen (print.c) */
err_t module_ensure(const char *title);
int module_help(const char *topic);
int module_loaded_command(const char *name);
int module_file_command(const char *name);             /* of a module loaded from a file */
int module_has_command(const char *name);              /* loaded or not */
int module_running(const char *title);                 /* loaded and started (not just known) */
int module_extent(const char *title, uint32_t *base, uint32_t *len);   /* a loaded module's code; 0 if not loaded */
int module_file_is26(const char *host);
extern char modules_dir[1024];

/* The terminal (vdu.c). */
void vdu_init(void);
void vdu_end(void);
void vdu_wrch(uint8_t c);
uint32_t vdu_queue_byte(uint32_t x, uint32_t y);       /* OS_Byte 218 */
int vdu_rdch(int timeout_cs);       /* -1 on timeout; 27 for Escape */
void vdu_flush(void);
extern volatile int escape_pending;
extern int escape_enabled;
int vdu_cols(void), vdu_rows(void);
void vdu_pos(int *x, int *y);

/* Time. */
uint32_t monotonic_cs(void);
void time_5byte(uint8_t out[5]);     /* now, in centiseconds since 1900 */

void kernel_init(void);
int kernel_main(const char *command);  /* runs a command (or the supervisor when null); returns the exit code */
err_t kernel_mode_variable(uint32_t var, uint32_t *out);
void kernel_note_escape(void);
void set_app_end(uint32_t end);
uint32_t free_pool(void);           /* the free pool's size (dynamic area 6) */
err_t swi_heap_sort(uint32_t n);
void vars_init(void);
void vars_show(const char *pat, void (*out)(const char *));
void vars_unset(const char *name);
int vars_save(const char *path);      /* the variables for a task this one starts, and that task reading them (and removing the file) */
void vars_load(const char *path);
int vars_save_text(const char *path); /* variables as text lines (riscos -vars, the resources' prepared variables) */
void vars_load_text(const char *path);
void vars_lazy(const char *path);
void vars_take(const char *name, int type, const char *value, int len);   /* one another task of the session set */
/* shared.c: what the tasks of one session share (variables, modules loaded from files) */
extern int shared_recording;
extern int in_desktop;                      /* started by the desktop or a task (main.c): Wimp_ReadSysInfo 0 says so */
extern int modules_starting;                /* module initialisations under way (modules.c) */
extern char start_command[1024];            /* the command the process was started with (main.c) */
extern const char *start_app;               /* the application -open or -run !Run,feb named (a host path, or a RISC OS name), or 0 (main.c) */
extern char task_rerun[1024];               /* run in this process once the program now running ends (kernel.c) */
void shared_start(void);
void shared_sync(int force);
void shared_var(const char *name, int type, const char *value, int len);
void shared_unset(const char *name);
void shared_module(const char *title, const char *line);
void shared_killed(const char *title);
void modules_take(const char *line);        /* a module another task loaded: known, loaded here when first used */
void modules_forget(const char *title);     /* one another task killed */
int vars_lazy_filter(const char *path, FILE *out);   /* the #lazy line of a file of variables (the build) */                 /* variables taken from a file when first asked for */
err_t substitute_args(const char *args, const char *tmpl, char *out, int size);
err_t substitute_obey(const char *args, const char *tmpl, char *out, int size);   /* the same, and %% as % */
void printf_vdu(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void modules_list(void (*line)(const char *));
void fs_catalogue(const char *dir, void (*line)(const char *));
/* serve.c */
err_t serve_open_dir(const char *name);              /* *Filer_OpenDir: a viewer of OSSys's Filer on a directory or in an archive */
void serve_pump(void);                               /* answers what ServedFS asks of the archives served, from Wimp_Poll */
extern int task_is26, oneshot;
/* Whether code is 26-bit: a 26-bit module's, or a 26-bit task's own in its application space (a handler it gave: a
 * vector's claimant, a linear sound handler, a sort's comparison; a C program's under the 26-bit shim, enter26_lo to
 * enter26_hi), entered in the 26-bit privileged modes as RISC OS 3 entered it, so that its MOVS pc, lr and LDM ^ keep
 * the mode as they did there. */
static inline int is_code26(uint32_t a) {
  return is_mod26(a) || a - cpu.enter26_lo < cpu.enter26_hi - cpu.enter26_lo || (task_is26 && a - APP_BASE < app_end - APP_BASE);
}

#endif
