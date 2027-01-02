#ifndef BOOT_H
#define BOOT_H

#include <efi.h>

/*
 * Bare-metal boot orchestration (TSC calibration, the Award upper layout,
 * PMM pool / guest-RAM allocation) was retired with the Linux+KVM pivot —
 * vmm_main.c sets up guest memory and the POST layout directly.  The one
 * survivor is the host-RAM capability query the Setup UI uses to bound the
 * Extended Memory popup (host/ui_screen_stubs.c).
 */

/* RAM this computer has free, MB.  0 = unknown. */
UINT64 host_free_ram_mb(void);
/* Largest guest ram_mb we can satisfy on this host.  0 = unknown. */
UINT32 host_ram_cap_mb(void);

#endif /* BOOT_H */
