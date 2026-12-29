/****************************************************************/
/*                                                              */
/*                         test_port.h                          */
/*                                                              */
/*  OS Adapter guest test primitives — LOG + BREAK hypercalls     */
/*  on ports 0xE9 and 0x8A00, with a thin test-framework layer  */
/*  (tp_test_begin / tp_test_end / tp_assert) built on top.     */
/*                                                              */
/*  Port numbers and wire format match Bochs iodebug + e9-hack, */
/*  so the same test routine runs unchanged on Bochs.  Host-    */
/*  side port definitions live in                               */
/*    src/tools/debug/guest_debug_port.h                        */
/*  in the OS Adapter tree — keep names in sync when editing.     */
/*                                                              */
/*  This file is part of the OS Adapter test harness (added on    */
/*  top of the FreeDOS kernel).  Not upstream FreeDOS code.     */
/****************************************************************/

#ifndef TEST_PORT_H
#define TEST_PORT_H

/* --- Port primitives (direct hypercalls) ------------------ */
void  tp_log_char(unsigned char c);
void  tp_break(void);
/* SNAPSHOT: host emits canonical state dump to log, no halt.   */
void  tp_snapshot_now(void);

/* --- Logging helpers -------------------------------------- */
void  tp_log_str(const char *s);
void  tp_log_hex8(unsigned char v);
void  tp_log_hex16(unsigned int v);
void  tp_log_hex32(unsigned long v);
void  tp_log_dec(int v);

/* --- Test framework --------------------------------------- */
/* A "test" is a bracketed region delimited by tp_test_begin and
 * tp_test_end.  Assertions inside the region accumulate — one or
 * more failed tp_assert() flips the verdict to FAIL but does not
 * abort, so a single run reports every failure.
 *
 * tp_test_begin emits a BEFORE snapshot and resets the whitelist;
 * tp_test_end emits the AFTER snapshot only when the verdict is
 * PASS (FAIL skips AFTER — no point diffing against a broken run).
 * The host analyzer pairs consecutive BEFORE/AFTER records for the
 * same test name and applies the whitelist declared inside. */
void  tp_test_begin(const char *name);
void  tp_test_end(void);
void  tp_assert(int cond, const char *label);

/* Declare a mutation that the current test is ALLOWED to cause.
 * Categories (must match snapshot.c dump tags):
 *   "ivt"          — IVT entry, off in bytes (vector * 4)
 *   "bda"          — BDA offset (0x00-0xFF relative to segment 0x40)
 *   "dev:<name>"   — device internal state; off/len identify a field
 *                    index within the device's dump block (arbitrary
 *                    unit — host analyzer treats same off/len pairs
 *                    as equivalent).
 * Whitelist accumulates between begin/end; reset on next begin.    */
void  tp_allow_delta(const char *cat,
                     unsigned int off,
                     unsigned int len);

/* Paired ISR install / restore.  Records the previous IVT entry on
 * install and restores it on tp_restore_isr(vec).  tp_test_end()
 * reports any unrestored vectors as FAIL so "installed but forgot
 * to restore" never silently leaks into the AFTER snapshot.
 *
 * Caller passes seg:off explicitly — keeps the header free of far-
 * pointer types, which vary across toolchains.  Typical idiom:
 *
 *   void __far __interrupt my_isr(void) { ... }
 *   tp_install_isr(0x08, FP_SEG(my_isr), FP_OFF(my_isr));           */
void  tp_install_isr(unsigned int vec,
                     unsigned int handler_seg,
                     unsigned int handler_off);
void  tp_restore_isr(unsigned int vec);

/* Unconditional termination.  Log the reason, hit BREAK, then
 * spin — for when the harness state is unrecoverable.          */
void  tp_abort(const char *msg);

/* Named boot-phase marker (mirrors CHECKPOINT on the host).    */
void  tp_checkpoint(const char *name);

/* --- Test dispatcher entry (test_run.c) -------------------- */
/* Called from FreeDOSmain() after IVT setup, before signon.    */
/* Implemented in INIT_TEXT so the near call from main.c works. */
/* Does not return.                                             */
void  os_adapter_run_tests(void);

#endif /* TEST_PORT_H */
