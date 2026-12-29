#ifndef GUEST_VCPU_H
#define GUEST_VCPU_H

#include <efi.h>

/*
 * Guest CPU execution — VMEXIT handling and run loop.
 *
 * Requires vm.h types (vcpu_t, vm_exit_result_t).
 * Included at the end of vm.h so all types are already visible.
 */

/* Handle one VMEXIT and return the result. */
vm_exit_result_t vcpu_handle_exit(vcpu_t *v);

/* Run the virtual CPU — loop VMRUN + vcpu_handle_exit until a fatal
 * VMEXIT is hit. */
vm_exit_result_t vcpu_run(vcpu_t *v);

/* Full vCPU session: runnable-gate setup, run until fatal halt, log
 * halt context, tear down.  The top-level entry point called once
 * from vc.c to drive the VM for its entire lifetime. */
EFI_STATUS vcpu_session(void);

#endif /* GUEST_VCPU_H */
