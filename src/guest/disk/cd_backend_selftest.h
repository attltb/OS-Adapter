#ifndef CD_BACKEND_SELFTEST_H
#define CD_BACKEND_SELFTEST_H

/*
 * CD backend self-test (ATAPI Phase 1 framework).
 *
 * DEBUG_MODE >= 1 build: runs an opaque contract battery against
 * (a) a synthetic RAM-backed cd_backend used to validate the harness
 * itself, and (b) every live cd_backend instance attached to an
 * emu_disk slot.  Per-backend kind-targeted cases (Phase 2) and the
 * ATAPI device-emul selftest that rides on top of this (Phase 3)
 * land in separate modules.
 *
 * Production build (DEBUG_MODE == 0): compiles to a no-op stub.
 *
 * Output: COM1 log lines tagged `[CD-SELFTEST]` plus a summary count.
 * Mirrors the shape of disk_backend_selftest.h so the host-side
 * diff can grep both with the same machinery.
 */

#include "tools/debug/config.h"

#if DEBUG_MODE >= 1

void cd_backend_selftest(void);

#else

static inline void cd_backend_selftest(void) {}

#endif

#endif /* CD_BACKEND_SELFTEST_H */
