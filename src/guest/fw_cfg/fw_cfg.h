#ifndef GUEST_FW_CFG_H
#define GUEST_FW_CFG_H

/*
 * fw_cfg — QEMU firmware configuration paravirt device.
 *
 * Two ISA-mapped I/O ports (0x510 selector, 0x511 data) through which
 * a guest BIOS (SeaBIOS in our case) reads machine configuration that
 * is not derivable from device probing alone — CPU count, file table,
 * ACPI/SMBIOS blobs, e820 reservations, etc.
 *
 * OS Adapter implements its own fw_cfg (rather than letting the guest
 * fall through to QEMU's PC machine fw_cfg) because the values that
 * fw_cfg advertises must describe THIS emulator's machine, not the
 * outer QEMU's.  Allowing leakage would cause SeaBIOS to build BIOS
 * data structures from the wrong topology.
 *
 * v1 surface (this file):
 *   - Classic protocol only (no DMA).  ID's bit 1 (DMA-capable) is
 *     unset, so SeaBIOS uses port-by-port byte reads.
 *   - Keys present: SIGNATURE, ID, NB_CPUS, MAX_CPUS, NUMA (count=0),
 *     BOOT_MENU (=0), FILE_DIR (count=0), ACPI_TABLES (count=0),
 *     SMBIOS_ENTRIES (count=0), IRQ0_OVERRIDE (=0), E820_TABLE (count=0).
 *   - Anything else: data port returns 0xFF and the selector is logged
 *     so missing entries surface during bring-up.
 *
 * Future:
 *   - DMA interface (PORT_FW_CFG_DMA at 0x514/0x518/0x51C)
 *   - Real e820 entries for our 128 MB RAM map
 *   - User-selectable boot order populated from the installation
 */

void fw_cfg_init(void);

/* Re-read /BOOT.INI and rebuild the bootorder file (and its FILE_DIR
 * entry size).  Static fw_cfg state (sig/ID/cpus/IO ports) is left
 * untouched.  Used by fw_cfg_init at startup; chipset-reset paths
 * now re-exec the VMM (host_reset_warm/cold) so the boot order is
 * rebuilt by a fresh fw_cfg_init at restart.
 * Owns its own boot_cfg dependency: callers do not invoke
 * boot_cfg_init separately. */
void fw_cfg_reload(void);

/* Publish the System Configurations page (0 = none painted this boot). */
void fw_cfg_sysconfig_publish(UINT32 len);

/* ISA video ROM for SeaBIOS on a no-PCI board ("vgaroms/vgabios-isa.bin"). */
void fw_cfg_set_isa_vgarom(const UINT8 *rom, UINT32 len);

#endif /* GUEST_FW_CFG_H */
