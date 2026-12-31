#ifndef PIIX4_ACPI_H
#define PIIX4_ACPI_H

#include <efi.h>

/*
 * Intel 82371AB (PIIX4) ACPI Controller — Device 0:1.3
 *
 * Handles:
 *   - PCI config space (vendor 0x8086, device 0x7113)
 *   - PM I/O base (config 0x40-0x43): 64-byte range
 *     - PM1a_STS (offset 0x00): status, W1C
 *     - PM1a_EN  (offset 0x02): enable mask
 *     - PM1a_CNT (offset 0x04): control (SCI_EN, SUS_EN, SLP_TYP)
 *     - PM_TMR   (offset 0x08): 24-bit 3.579545 MHz timer (read-only)
 *   - SMBus I/O base (config 0x90-0x93): 16-byte range
 *     - Minimal stub for OS probing
 *   - SCI interrupt via PCI INTA#
 *   - ACPI enable/disable via APM port (0xB2) values 0xF1/0xF0
 *
 * PM/SM bases are NOT standard PCI BARs — they are vendor-specific
 * config registers.  I/O handlers are registered via ioport_register_range()
 * and re-registered on config write if the base changes.
 *
 * References:
 *   Intel 82371AB (PIIX4) datasheet, Section 7.2 (ACPI)
 *   Bochs iodev/acpi.cc
 */

/*
 * Initialize and register the PIIX4 ACPI controller as PCI device 0:1.3.
 * Registers config write callback and PM/SMBus I/O port handlers.
 * Must be called after pci_emu_init() and pci_irq_init().
 */
/*
 * The IRQ the SCI is delivered on.
 *
 * ★NOT a PCI interrupt.  The PM function has an INTA# pin like any other, but
 * on a PIIX4 the SCI does not travel it -- it is steered by the chip's own SCI
 * IRQ Select and lands on a fixed ISA line, which every party here agrees is 9:
 * our FADT declares sci_int = 9 (acpi_build.c) and SeaBIOS writes 9 into this
 * function's INTERRUPT_LINE (pciinit.c "acpi sci is hardwired to 9").
 *
 * We used to raise it with pci_irq_assert(1, INTA), which the board wiring
 * routes to PIRQ A = IRQ 10.  So the guest armed its ACPI driver on 9 while the
 * machine rang 10, and every SCI (power button, PM timer overflow, RTC alarm)
 * went to a line nobody was listening on.  Found 2026-08-09 by putting the
 * firmware-assigned line next to our own routing in the Setup PCI page.
 *
 * Defined here because the device owns the fact; acpi_build.c includes this
 * header for the FADT field rather than keeping a second 9.
 */
#define PIIX4_SCI_IRQ  9

void piix4_acpi_init(void);

/*
 * Called from PIIX3 APM handler (port 0xB2) to process ACPI enable/disable.
 * value 0xF1 = ACPI enable (set SCI_EN), 0xF0 = ACPI disable (clear SCI_EN).
 * Other values are ignored by this function.
 */
void piix4_acpi_generate_smi(UINT8 value);

/* DEVACTB bit 25 (APMC_EN) — the SMI gate a QEMU-targeted SeaBIOS arms.
 * piix3.c ORs this with the PIIX3 SMICNTL/SMIEN pair. */
BOOLEAN piix4_acpi_apmc_smi_enabled(void);

/*
 * Simulate a power button press: set PWRBTN_STS and update SCI.
 * Called from the host SCI ISR when the physical power button is pressed.
 */
void piix4_acpi_pwrbtn_press(void);
BOOLEAN piix4_acpi_button_known(void);

/* These ports belong to an ISA card even if the PM block lands on them (§pm-awe).  Before POST. */
void piix4_acpi_leave_ports(UINT16 first, UINT16 count);
/* P2 — the ICH2 flavour: no 00:01.3 function; the PM block's base / enable / SCI come from the LPC bridge
 * (PMBASE 40h · ACPI_CNTL 44h — call after either changes), SMI_EN / SMI_STS at PMBASE+30h/34h gate the APM
 * SMI, and the SMBus is its own function 00:1F.3 (2443h · I/O BAR 20h). */
void piix4_acpi_init_ich2(void);
void piix4_acpi_ich2_lpc_changed(void);

/* §s3-carry — a fresh image that is an S3 wake: PM1_STS as the resume well kept it (WAK_STS ·
 * PWRBTN_STS: no — see piix4_acpi.c). */
UINT16 piix4_acpi_pm1_en(void);            /* §s3-carry — PM1_EN as the OS left it (the carry keeps its resume-well bits) */
void piix4_acpi_s3_woke(UINT16 en_before);

#endif /* PIIX4_ACPI_H */
