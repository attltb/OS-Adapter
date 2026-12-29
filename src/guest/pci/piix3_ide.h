#ifndef PIIX3_IDE_H
#define PIIX3_IDE_H

#include <efi.h>

/*
 * Intel 82371SB (PIIX3) PCI IDE Controller — Device 0:1.1
 *
 * The PIIX3 IDE operates in ISA-compatibility mode only (prog_if 0x80).
 * ATA command/control ports remain at fixed ISA addresses (0x1F0, 0x170, etc.)
 * and are registered by ata_dev_ioport_init() as ISA handlers.
 *
 * This module manages:
 *   - PCI config space for device 0:1.1
 *   - IDE timing registers (config 0x40-0x44) with channel decode enable
 *   - Bus Master DMA (BMDMA) via PCI I/O BAR4
 *
 * References:
 *   Intel 82371SB (PIIX3) datasheet, Section 4.2 (IDE Controller)
 *   Bochs iodev/pci_ide.cc
 */

/*
 * Initialize and register the PIIX3 IDE controller as PCI device 0:1.1.
 * Must be called after pci_emu_init() and ata_dev_ioport_init().
 */
void piix3_ide_init(void);
void ich2_ide_init(void);   /* P2 — 00:1F.1 244Bh */

/*
 * Set the BMDMA status IRQ bit (BMDMA_STAT_IRQ) for a channel.
 * Called by ata.c whenever the ATA controller raises an IRQ — the
 * BMDMA status bit is propagated regardless of whether the transfer
 * was BMDMA or PIO (matches Bochs DEV_ide_bmdma_set_irq).
 */
void piix3_ide_set_bmdma_irq(UINT8 channel);

/* §disk-async — 걸린 BM DMA 전송을 끝까지 (스냅샷 저장 앞). */
void piix3_ide_settle(void);

/* §atapi-dma — the drive has a DMA PACKET's data ready (ready_to_send_atapi): move it if the bus master is started. */
void piix3_ide_atapi_kick(UINT8 channel);

#endif /* PIIX3_IDE_H */
