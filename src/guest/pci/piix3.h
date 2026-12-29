#ifndef PIIX3_H
#define PIIX3_H

#include <efi.h>

/*
 * Intel 82371SB (PIIX3) PCI-ISA Bridge — Device 0:1.0
 *
 * Handles:
 *   - PIRQ routing registers (config 0x60-0x63)
 *   - ELCR ports (0x4D0-0x4D1)
 *   - APM/SMI ports (0xB2-0xB3) — stub
 *   - PCI reset port (0xCF9) — stub
 *   - ISA chip select decode control (config 0x80-0x82)
 *
 * References:
 *   Intel 82371SB (PIIX3) datasheet
 *   Bochs iodev/pci2isa.cc
 */

/*
 * Initialize and register the PIIX3 ISA bridge as PCI device 0:1.0.
 * Registers config write callback and I/O port handlers.
 * Must be called after pci_emu_init() and pci_irq_init().
 */
void piix3_init(void);
/* P2 (DESIGN-P4-CLASS §7) — the ICH2 LPC bridge 00:1F.0 (82801BA 2440h) in place of the PIIX3: the same
 * ELCR · APM (B2/B3) · CF9 · port 92 · ISA PIC, with PIRQ A-H (60-63h · 68-6Bh) as the board's router
 * and PMBASE 40h / ACPI_CNTL 44h feeding the ACPI block (piix4_acpi.c, ICH2 flavour). */
void ich2_lpc_init(void);
struct pci_device;
struct pci_device *ich2_lpc(void);

/*
 * ISA IRQ line an IDE channel's interrupt reaches, or -1 if it reaches none.
 * Primary = IRQ14 always.  Secondary follows MBIRQ0 (config 0x70): bit 5 set =
 * legacy IRQ15; clear = through MIRQ0, i.e. bits 3:0 when routing is enabled
 * (bit 7 clear) and nowhere when it is not — the chip's reset value 0x80.
 * Read from config space at every edge, so a snapshot load needs no fix-up.
 * Without a PIIX3 (no PCI south bridge) the ISA wiring 14/15 applies.
 */
int piix3_ide_irq(UINT8 channel);

#endif /* PIIX3_H */
