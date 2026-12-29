#ifndef I440FX_H
#define I440FX_H

#include <efi.h>

/*
 * Intel 82441FX (i440FX) PCI/Memory Controller — Device 0:0.0
 *
 * Handles:
 *   - PAM registers (config 0x59-0x5F): shadow RAM read/write control
 *   - SMRAM control (config 0x72): stub (full SMM in docs/cpu/DESIGN-SMM.md)
 *   - TOM (config 0x69): top of memory / DRAM-PCI boundary
 *   - DRBA (config 0x60-0x67): DRAM row boundary addresses
 *
 * References:
 *   Intel 82441FX (i440FX PMC) datasheet
 *   Bochs iodev/pci.cc
 */

/*
 * Initialize and register the i440FX host bridge as PCI device 0:0.0.
 * Must be called after pci_emu_init().
 */
void i440fx_init(void);

/* The PAM engine (shadow RAM routing) lives in guest/chipset/shadow.h. */

#endif /* I440FX_H */
