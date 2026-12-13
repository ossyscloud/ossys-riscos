/* Filing systems in modules (imagefs.c), and what they need of FileSwitch (files.c).
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_IMAGEFS_H
#define RISCOS_IMAGEFS_H

#include "kernel.h"

typedef struct { uint32_t kind, load, exec, len, attr; } ImgCat;
typedef struct { char name[256]; ImgCat c; } ImgEntry;

int imagefs_any(void);                               /* how many image filing systems there are */
int imagefs_for_type(uint32_t type);                 /* the one for a file type, or -1 */
int imagefs_of_plain(const char *name);              /* the one the module of the filing system Name registered: -1 none, -2 no such */
err_t imagefs_fscontrol(uint32_t reason);            /* OS_FSControl 12, 16, 35, 36 */
const char *imagefs_plain_name(uint32_t number);
/* What is inside an image file (host) at a path within it ("" its root). */
err_t imagefs_info(int fs, const char *host, const char *inner, ImgCat *c);
err_t imagefs_list(int fs, const char *host, const char *inner, const char *pat, ImgEntry **out, int *count);
err_t imagefs_read(int fs, const char *host, const char *inner, uint8_t **data, uint32_t *len);
/* Changing what is inside: a file saved from memory (guest addresses; create_only: of its length, contents not
 * given), or from a host buffer; deleted; a directory made; catalogue information set; renamed within the image. */
err_t imagefs_save(int fs, const char *host, const char *inner, uint32_t load, uint32_t exec, uint32_t start, uint32_t end, int create_only);
err_t imagefs_save_data(int fs, const char *host, const char *inner, uint32_t load, uint32_t exec, const uint8_t *data, uint32_t len);
err_t imagefs_delete(int fs, const char *host, const char *inner);
err_t imagefs_mkdir(int fs, const char *host, const char *inner, uint32_t load, uint32_t exec);
err_t imagefs_set_cat(int fs, const char *host, const char *inner, uint32_t load, uint32_t exec, uint32_t attr);
err_t imagefs_rename(int fs, const char *host, const char *from, const char *to);

/* files.c */
err_t fs_open_host(const char *host, uint32_t *handle);  /* a FileSwitch handle on a host file, for reading */
err_t fs_handle_writable(uint32_t handle);               /* the same, now open for writing too (once) */
err_t fs_close_handle(uint32_t handle);                  /* (an image file held in memory is written back) */
int fs_wild(const char *pat, const char *s);
/* Where a name leads, for a directory viewer: an image file or a place inside one (its image filing system, the image
 * file, the path inside: "" its root), or a host directory (fs -1, its path). */
err_t fs_place(const char *name, int *fs, char *host, int hsize, char *inner, int isize);
void fs_host_leaf(const char *ro, uint32_t type, char *out, int size);   /* a leaf inside an image as a host name */
void fs_ro_leaf(const char *host, char *out, int size);                 /* a host leaf as RISC OS names it */

#endif
