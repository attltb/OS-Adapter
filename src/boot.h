#ifndef BOOT_H
#define BOOT_H

#include <efi.h>

/*
 * Bare-metal boot orchestration (TSC calibration, the Award upper layout,
 * PMM pool / guest-RAM allocation) was retired with the Linux+KVM pivot —
 * vmm_main.c sets up guest memory and the POST layout directly.  The one
 * survivor is the host-RAM capability query the Setup UI uses to bound the
 * Extended Memory popup; on the pivot it reports the configured guest RAM.
 */

/* Largest guest ram_mb we can satisfy on this host. */
UINT32 host_ram_cap_mb(void);

#endif /* BOOT_H */
