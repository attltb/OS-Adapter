#ifndef TOOLS_DEBUG_TEST_SNAPSHOT_H
#define TOOLS_DEBUG_TEST_SNAPSHOT_H

#include <efi.h>
#include "config.h"

/*
 * test_snapshot — canonical state dump for L1 leak detection.
 *
 * Triggered by the guest writing 0x8AE1 to port 0x8A00 (the SNAPSHOT
 * sub-command of the iodebug hypercall range defined in
 * guest_debug_port.c).  The handler emits a parseable record to the
 * host serial log bracketed by [SNAP BEGIN] / [SNAP END]; a post-run
 * analyzer pairs consecutive records (before/after each test) and
 * applies per-test whitelists (see tp_allow_delta in test_port.h) to
 * flag unexpected state mutation.
 *
 * Record grammar (one per dump):
 *   [SNAP BEGIN]
 *   [SNAP mem cat=bda off=0x006C len=16 val=HH..HH]
 *   [SNAP mem cat=ivt off=0x0020 len=16 val=HH..HH]
 *   [SNAP dev=pit field=reload val=xxxx]
 *   ...
 *   [SNAP END]
 *
 * Devices register their state dumpers at init time; each dumper emits
 * one or more `[SNAP dev=<name> field=... val=...]` lines.
 */

typedef void (*test_snapshot_device_fn)(void);

#if DEBUG_MODE >= 1

void test_snapshot_register_device(const char *name,
                                   test_snapshot_device_fn fn);
void test_snapshot_dump(void);

#else

static inline void test_snapshot_register_device(const char *name,
                                                 test_snapshot_device_fn fn)
{ (void)name; (void)fn; }
static inline void test_snapshot_dump(void) {}

#endif

#endif /* TOOLS_DEBUG_TEST_SNAPSHOT_H */
