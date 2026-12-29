#ifndef ACPI_PM_H
#define ACPI_PM_H

#include <efi.h>

/*
 * Host power-management seam.
 *
 * The bare-metal ACPI-PM driver (acpi_pm.c: FADT parse + SCI ISR + raw
 * PM1a_CNT writes) was retired with the Linux+KVM pivot.  These reset /
 * power / suspend entry points survive as the seam the guest power-
 * management code (piix4_acpi, pm/s3, pm/s4) calls; on the pivot they are
 * implemented by src/host/reset.c over the kernel (process re-exec for
 * reset, reboot()/_exit for power-off, /sys/power/state for S3).
 */

/*
 * Reset / power-off the platform.
 *
 * host_reset_warm  — fast reset path (guest-initiated chipset resets:
 *                    0xCF9 RCPU=1, triple fault).  Pivot: re-exec the VMM.
 * host_reset_cold  — full power-cycle equivalent (user-deliberate: Setup
 *                    Save & Reset, front-panel RESET).  Pivot: re-exec.
 * host_power_off   — ACPI S5 soft-off.  Pivot: VMM process exit / reboot.
 *
 * None return on success.
 */
void host_reset_warm(void);
void host_reset_cold(void);
void host_power_off(void);

/*
 * Enter host S3 (Suspend-to-RAM).  Pivot: writes "mem" to
 * /sys/power/state (gated by OS_ADAPTER_REAL_HOST_SLEEP so a dev box is not
 * actually slept); returns once the host wakes, then the caller
 * (pm_s3_enter) performs the vCPU Firmware-Waking-Vector redirect.
 */
void host_enter_s3(void);

#endif /* ACPI_PM_H */
