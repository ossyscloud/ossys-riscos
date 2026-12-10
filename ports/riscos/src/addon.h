/* The RISC OS add-on (RISC OS 5's modules and fonts): where it lives, and fetching it at the first start.
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#ifndef RISCOS_ADDON_H
#define RISCOS_ADDON_H

#include <stddef.h>
#include <stdint.h>

/* Where the add-on is unpacked: RISCOS_ADDON_DIR, else /home/!Boot/Resources/emulators/RISCOS. */
const char *addon_dir(void);
/* Fetches the add-on when its modules are absent and an address is known, checks its hash and unpacks it. Says
 * what it needs and where from on standard error. Returns its modules' directory (a static buffer), or null. */
const char *addon_fetch(void);

/* Exposed for the tests' sake. */
void sha256_buf(const void *data, size_t len, uint8_t out[32]);

#endif
