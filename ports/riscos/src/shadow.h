/* Changes to the read-only tree, kept in a shadow in the user's own storage (shadow.c).
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#pragma once
#include <dirent.h>
#include <stddef.h>
#include <sys/stat.h>

void shadow_init(const char *tree, const char *choices);
const char *shadow_read(const char *path, char *buf, size_t size);   /* the file to read for a path: its shadow, or itself */
int sh_open(const char *path, int flags, int mode);
int sh_stat(const char *path, struct stat *st);
int sh_lstat(const char *path, struct stat *st);
int sh_access(const char *path, int mode);
int sh_mkdir(const char *path, int mode);
int sh_unlink(const char *path);
int sh_rmdir(const char *path);
int sh_rename(const char *from, const char *to);
typedef struct ShDir ShDir;
ShDir *sh_opendir(const char *path);
struct dirent *sh_readdir(ShDir *d);
void sh_closedir(ShDir *d);
