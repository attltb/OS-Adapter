#ifndef ATAPI_SELFTEST_H
#define ATAPI_SELFTEST_H

/*
 * ATAPI device-emul self-test (ATAPI Phase 3).
 *
 * Drives src/guest/disk/ata.c's static atapi_exec_packet() dispatcher
 * directly from C, against a synthetic ata_channel_t / ata_drive_state_t
 * pair we construct locally inside ata.c (where the struct layouts and
 * the dispatcher itself are file-static).  No VM entry, no guest I/O —
 * verifies that PACKET commands produce spec-conformant responses
 * regardless of which CD backend is wired up.
 *
 * Why inside ata.c rather than this file: the dispatcher is `static`,
 * the response buffer `atapi_buf` is file-scope, and the drive/channel
 * struct layouts are private to ata.c.  Exposing all three to keep
 * the selftest in a separate translation unit would leak production
 * internals farther than the framework is worth.  This header just
 * declares the entry point so the framework caller (cd_backend_selftest)
 * can fire it after its own contract battery.
 *
 * DEBUG_MODE == 0: no-op stub.
 */

#include "tools/debug/config.h"

#if DEBUG_MODE >= 1

void atapi_selftest(void);
/* CHS task-file advance vs CHS decode — forward/inverse cross-check.
 * Runs off the back of atapi_selftest(); see ata.c for why it must exist
 * (no guest we can drive addresses the disk in CHS mode). */
void ata_chs_selftest(void);
/* MODE SENSE / MODE SELECT against the reference's page tables (§mode-pages). */
void ata_ms_selftest(void);

#else

static inline void atapi_selftest(void) {}
static inline void ata_chs_selftest(void) {}
static inline void ata_ms_selftest(void) {}

#endif

#endif /* ATAPI_SELFTEST_H */
