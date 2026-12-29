/*
 * pm/s4.c — ACPI S4 (Hibernate, Suspend-to-Disk) entry.
 *
 * See pm/s4.h for the larger flow.  This file implements only the
 * entry side; the resume side lives in the VMM startup path, which checks
 * the hibernate slot at every boot and dispatches to snapshot_load.
 */

#include "guest/pm/s4.h"
#include "driver/acpi_pm.h"   /* host_power_off */
#include "tools/snapshot.h"
#include "tools/serial.h"

EFI_STATUS pm_s4_enter(void)
{
    serial_print("[S4] enter — saving snapshot to hibernate slot\n");

    EFI_STATUS s = snapshot_save(SNAPSHOT_HIBERNATE_SLOT);
    if (EFI_ERROR(s)) {
        serial_printf("[S4] snapshot save failed (%lx) — staying awake\n",
                      (UINT64)s);
        return s;
    }

    serial_print("[S4] snapshot saved, powering off (resume at next boot)\n");
    host_power_off();   /* does not return */

    /* Unreachable — but if it ever did return we'd want to surface it
     * rather than silently lose the hibernate. */
    serial_print("[S4] host_power_off returned!?\n");
    return EFI_DEVICE_ERROR;
}
