#ifndef GUEST_VC_H
#define GUEST_VC_H

#include <efi.h>
#include "vm.h"

/*
 * Apply a pending SOFT reset (CPU INIT).  Restores CPU registers to
 * POR; device state and memory are preserved.  Real-HW equivalent:
 * 0x92 fast CPU reset, 0xCF9 RCPU=0, 8042 KBC P2 pulse.
 *
 * Called by vcpu_session between VMRUN cycles when vm_consume_reset()
 * returned VM_RESET_SOFT.  Returns to the run loop; the caller
 * re-enters vcpu_run() to resume execution from the reset vector.
 *
 * Chipset RESET# semantics (full device POR, INI reloads, BIOS
 * re-init) goes through host_reset_warm() / host_reset_cold() which
 * re-exec the VMM and never return.
 */
void vc_do_reset(void);

#endif /* GUEST_VC_H */
