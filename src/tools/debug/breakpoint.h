/*
 * tools/debug/breakpoint.h -- One-shot breakpoints via x86 debug registers (DR0-DR3)
 *
 * Up to 4 simultaneous breakpoints on guest linear addresses.
 * In real mode (our guest), linear == physical, so GPA works directly.
 *
 * Mechanism:
 *   - bp_set() stores the address in a slot and marks it active.
 *   - bp_load_dr() is called before VMRUN to load DR0-DR3 and DR7.
 *   - Guest hits a debug condition -> #DB VMEXIT -> bp_handle_db() fires
 *     the checkpoint, auto-removes the breakpoint, and clears DR7.
 *
 * Types:
 *   BP_EXEC  -- break on execution (DR7 condition 00)
 *   BP_WRITE -- break on data write (DR7 condition 01)
 *   BP_RW    -- break on data read or write (DR7 condition 11)
 *
 * DEBUG_MODE == 0: all bp_* calls compile to no-ops.
 */

#ifndef TOOLS_DEBUG_BREAKPOINT_H
#define TOOLS_DEBUG_BREAKPOINT_H

#include <efi.h>
#include "config.h"
#include "vm.h"

/* Breakpoint access types */
#define BP_EXEC     (1U << 0)   /* break on execution */
#define BP_WRITE    (1U << 1)   /* break on data write */
#define BP_RW       (1U << 2)   /* break on data read or write */

#define BP_MAX_SLOTS 4  /* DR0-DR3 */

#if DEBUG_MODE >= 1

/*
 * Set a one-shot breakpoint.
 *   gpa  -- guest physical (= linear in real mode) address
 *   type -- BP_EXEC, BP_WRITE, or BP_RW
 *   name -- checkpoint label (must outlive the breakpoint; use literals
 *           or the persistent name buffer in checkpoint.c)
 */
void bp_set(UINT64 gpa, unsigned type, const char *name);

/* Convenience wrappers */
static inline void bp_break_write(UINT64 gpa, const char *name)
{ bp_set(gpa, BP_WRITE, name); }

static inline void bp_break_exec(UINT64 gpa, const char *name)
{ bp_set(gpa, BP_EXEC, name); }

/* Remove a specific breakpoint. */
void bp_clear(UINT64 gpa);

/* Remove all breakpoints. */
void bp_clear_all(void);

/*
 * Load DR0-DR3 and DR7 before VMRUN.
 * Called from svm_vmrun_once() / vmx_vmrun_once() when DEBUG_MODE >= 1.
 */
void bp_load_dr(void);

/*
 * Save host DR0-DR3 and restore after VMEXIT.
 * Called from svm_vmrun_once() / vmx_vmrun_once() when DEBUG_MODE >= 1.
 */
void bp_unload_dr(void);

/*
 * #DB handler -- called from vcpu.c when exception vector == 1.
 * Reads DR6 to identify which DR fired, fires checkpoint, auto-removes.
 * Returns TRUE if a breakpoint was responsible (caller should not
 * treat it as an unhandled exception).
 */
BOOLEAN bp_handle_db(void);

#else /* DEBUG_MODE == 0 */

static inline void bp_set(UINT64 g, unsigned t, const char *n)
{ (void)g; (void)t; (void)n; }
static inline void bp_break_write(UINT64 g, const char *n) { (void)g; (void)n; }
static inline void bp_break_exec(UINT64 g, const char *n) { (void)g; (void)n; }
static inline void bp_clear(UINT64 g) { (void)g; }
static inline void bp_clear_all(void) {}
static inline void bp_load_dr(void) {}
static inline void bp_unload_dr(void) {}
static inline BOOLEAN bp_handle_db(void) { return FALSE; }

#endif /* DEBUG_MODE */

#endif /* TOOLS_DEBUG_BREAKPOINT_H */
