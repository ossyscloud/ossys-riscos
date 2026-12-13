/* The RISC OS add-on (RISC OS 5's modules and fonts): where it lives, and fetching it at the first start.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_ADDON_H
#define RISCOS_ADDON_H

#include <stddef.h>
#include <stdint.h>

/* RISC OS's system files in the image: the add-on's contents, laid out as it unpacks, in a directory of the group
 * riscos (absent to anyone outside it), used in place and never written. */
#define RISCOS_SYSTEM_DIR "/usr/systems/riscos"
/* ... and the half of it that is RISC OS 5's own files: System/Modules, Tools, LICENCE, Licences/ (the other half, riscos/, is OSSys's: the desktop's !Boot and the applications there). */
#define RISCOS_SYSTEM_FILES RISCOS_SYSTEM_DIR "/system"
/* Where the add-on is unpacked: RISCOS_ADDON_DIR, else /home/!Boot/Resources/emulators/RISCOS. */
const char *addon_dir(void);
/* Fetches the add-on when its modules are absent and an address is known (a build for a site that serves it), checks
 * its hash and unpacks it. With no address, fetches nothing and says that RISC OS's system files are not available
 * to this user. Says what it does on standard error. Returns its modules' directory (a static buffer), or null. */
const char *addon_fetch(void);

/* Exposed for the tests' sake. */
void sha256_buf(const void *data, size_t len, uint8_t out[32]);

#endif
