#ifndef DISK_BACKEND_SELFTEST_H
#define DISK_BACKEND_SELFTEST_H

/*
 * Disk backend self-test (Phase 2 framework).
 *
 * DEBUG_MODE >= 1 build: runs a battery of contract checks at the end
 * of disk_detect_all() against (a) a synthetic RAM-backed backend used
 * to validate the harness itself, and (b) every live emu_disk's bound
 * backend in read-only mode.  Per-backend round-trip cases against
 * dedicated scratch areas (image / virtual / host fixtures) are Phase 3
 * work — see docs/device/DESIGN-DISK-BACKEND.md.
 *
 * Production build (DEBUG_MODE == 0): compiles to a no-op stub.  No
 * runtime cost, no allocation.
 *
 * Output: COM1 log lines tagged `[BE-SELFTEST]` plus a summary count.
 * Failures emit a single line per case carrying the case name + a short
 * reason string; parseable by future host-side harnesses without
 * disturbing the human-readable shape.
 */

#include "tools/debug/config.h"

#if DEBUG_MODE >= 1

void disk_backend_selftest(void);

#else

static inline void disk_backend_selftest(void) {}

#endif

#endif /* DISK_BACKEND_SELFTEST_H */
