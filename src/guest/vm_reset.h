#ifndef GUEST_VM_RESET_H
#define GUEST_VM_RESET_H

#include "vm.h"   /* EFI_STATUS, vm_reset_kind_t */

/*
 * vm_reset.h — backend-neutral CPU reset + the reset-request latch.
 *
 * Extracted from vc.c (reset_cpu / vc_do_reset) and vm.c (the latch) so the
 * bare-metal path and the Linux/KVM VMM share one implementation.  reset_cpu
 * touches only the vcpu accessors + v->ops, so it is correct on every backend
 * (SVM / VMX / KVM); the latch is a single atomic word.
 *
 * vm_request_reset / vm_reset_pending / vm_consume_reset are declared in vm.h;
 * vc_do_reset in guest/vc.h.  This header adds reset_cpu for vc.c's direct
 * callers (boot CPU init + the UEFI warm/cold reset paths).
 */

/* Restore the processor to its RESET# (power-on) state (Intel SDM Vol.3
 * §9.1.1): segments / CR / DR / RFLAGS / GPRs to POR, CS:IP at the reset
 * vector F000:FFF0, pending events + IRQ window + interruptibility shadow
 * cleared.  Device state and memory are NOT touched (that is a chipset
 * reset, realized via host_reset_warm/cold). */
EFI_STATUS reset_cpu(void);

#endif /* GUEST_VM_RESET_H */
