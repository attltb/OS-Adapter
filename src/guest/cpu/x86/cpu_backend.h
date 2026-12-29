#ifndef GUEST_CPU_X86_CPU_BACKEND_H
#define GUEST_CPU_X86_CPU_BACKEND_H

#include "vm.h"                       /* vm_exit_result_t, vcpu_t */
#include "guest/cpu/x86/cpu_mode.h"   /* cpu_mode_t — the binding is keyed by mode */

/* CPU execution backend — one of the two guest engines behind a uniform vtable
 * (DESIGN-CPU-BACKEND.md).  A backend runs the guest in WINDOWS: step() advances
 * by exactly one window and returns its exit; enter()/leave() bracket a residency
 * to pull authoritative state in / publish it out and discharge the boundary
 * obligations of the transition.
 *
 * Step 2 of the unification ("the backend roster"): VM and JIT are formalized as
 * cpu_backend instances and the existing vcpu_run leaf calls route through this
 * vtable — behavior-identical, NO control-flow change (that is step 3, where an
 * agnostic driver reads the mode binding and consumes a unified exit).  Today the
 * JIT window's exit is not consumed by the loop, so its step wrapper returns a
 * zeroed result; the unified cpu_exit_t lands with the driver.
 *
 * enter/leave may be NULL (the backend needs no bracket at that edge). */
typedef struct cpu_backend {
    const char       *name;
    vm_exit_result_t (*step )(vcpu_t *v);   /* run exactly one window, return its exit */
    void             (*enter)(vcpu_t *v);   /* pull state in + establish run environment (may be NULL) */
    void             (*leave)(vcpu_t *v);   /* publish state out + discharge boundary obligations (may be NULL) */
    /* TRUE if this backend can execute ANY instruction — the coverage-escape
     * target a JIT gap single-steps on (consumed by the step-3 leaf logic).
     * VM (hardware decode) = TRUE; JIT (emit/handler coverage) = FALSE. */
    BOOLEAN           full_coverage;
} cpu_backend_t;

extern cpu_backend_t g_vm_backend;    /* native VM window  — defined in vm/vcpu.c (vm_backup_step) */
extern cpu_backend_t g_jit_backend;   /* JIT window  — defined in jit/run.c  (jit_run)    */

/* The {primary, backup} role binding a mode runs under.  primary is the engine
 * the mode drives in steady state; backup is the coverage-escape leaf the run
 * loop single-steps a primary gap on (NULL => the mode has no backup, e.g. a
 * pure-VM mode).  vcpu_run resolves this per iteration (the mode can flip at
 * runtime — perm-HV / budget drop JIT_THEN_PERMHV to VM_ONLY mid-run).  This is
 * the data the run driver dispatches on, replacing the scattered flag reads. */
typedef struct cpu_binding {
    cpu_backend_t *primary;
    cpu_backend_t *backup;   /* coverage-escape leaf; NULL => none */
} cpu_binding_t;

cpu_binding_t cpu_mode_binding(cpu_mode_t mode);

#endif /* GUEST_CPU_X86_CPU_BACKEND_H */
