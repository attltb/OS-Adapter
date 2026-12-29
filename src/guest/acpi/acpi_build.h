#ifndef GUEST_ACPI_BUILD_H
#define GUEST_ACPI_BUILD_H

/*
 * ACPI table builder — publishes RSDP / RSDT / FADT / FACS / MADT /
 * DSDT-stub and a romfile-loader script via fw_cfg, the same surface
 * QEMU exposes to SeaBIOS.  See docs/device/DESIGN-POWER-MANAGEMENT.md "트랙 B" for
 * the larger picture.
 *
 * Init order: must run before fw_cfg_init so the latter can publish
 * the three files (etc/acpi/rsdp, etc/acpi/tables, etc/table-loader)
 * built here.
 */

#include <efi.h>

void acpi_build_init(void);

/* Accessors used by fw_cfg to wire the file entries.  Pointers are to
 * static module storage; valid for the VMM session lifetime. */
const UINT8 *acpi_build_rsdp(UINT32 *out_len);
const UINT8 *acpi_build_tables(UINT32 *out_len);
const UINT8 *acpi_build_loader(UINT32 *out_len);
const UINT8 *acpi_build_dsdt(UINT32 *out_len);

#endif /* GUEST_ACPI_BUILD_H */
