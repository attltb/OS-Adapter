/*
 * tools/debug/codepatch_bp.h -- Code-patch breakpoints via OUT 0xE9,AL
 *
 * Stops the *hypervisor* at a chosen guest instruction WITHOUT debug registers
 * or RFLAGS.TF, so it survives a guest that uses DR0-7 or single-steps itself
 * with TF (e.g. JemmEx monitoring V86 code).  Mechanism:
 *
 *   cpbp_arm(lin)  saves the 2 original bytes at guest-linear `lin` and writes
 *                  E6 E9  ( OUT 0xE9, AL )  over them.  Port 0xE9 is the existing
 *                  debug port; every I/O port is intercepted (IOPM all-ones), so
 *                  reaching `lin` forces an IOIO VMEXIT.  OUT imm8,AL needs no
 *                  register set-up and writes no register — zero state pollution.
 *
 *   cpbp_try_hit() runs from the port-0xE9 IOIO handler BEFORE RIP is advanced.
 *                  If the current guest RIP is a registered patch it restores the
 *                  original bytes, runs the hit action, leaves RIP at the patch
 *                  (so the original instruction re-executes on resume) and returns
 *                  TRUE.  Returns FALSE for genuine 0xE9 debug-port output.
 *
 * Limitation: breaks on self-modifying / self-reading code — the patched bytes
 * are visible to the guest until disarmed.  For a single-instruction step this
 * window is one instruction, so SMC cannot interfere; for run-to-far-RIP it can.
 *
 * DEBUG_MODE == 0: all calls compile to no-ops.
 */
#ifndef TOOLS_DEBUG_CODEPATCH_BP_H
#define TOOLS_DEBUG_CODEPATCH_BP_H

#include <efi.h>
#include "config.h"
#include "vm.h"

#if DEBUG_MODE >= 1

BOOLEAN cpbp_arm(vcpu_t *v, UINT32 lin, const char *name);
void    cpbp_disarm(vcpu_t *v, UINT32 lin);
void    cpbp_disarm_all(vcpu_t *v);
BOOLEAN cpbp_armed_any(void);

/* From the port-0xE9 IOIO VMEXIT path, before RIP advance. */
BOOLEAN cpbp_try_hit(vcpu_t *v);

/* Hit policy: TRUE (default) = checkpoint_break() on hit (manual stop);
 * FALSE = log only + auto-disarm (one-shot; run continues). */
void    cpbp_set_stop_on_hit(BOOLEAN stop);

#else
static inline BOOLEAN cpbp_arm(vcpu_t *v, UINT32 lin, const char *name)
{ (void)v; (void)lin; (void)name; return FALSE; }
static inline void    cpbp_disarm(vcpu_t *v, UINT32 lin) { (void)v; (void)lin; }
static inline void    cpbp_disarm_all(vcpu_t *v) { (void)v; }
static inline BOOLEAN cpbp_armed_any(void) { return FALSE; }
static inline BOOLEAN cpbp_try_hit(vcpu_t *v) { (void)v; return FALSE; }
static inline void    cpbp_set_stop_on_hit(BOOLEAN stop) { (void)stop; }
#endif

#endif /* TOOLS_DEBUG_CODEPATCH_BP_H */
