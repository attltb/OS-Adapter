#ifndef PCI_IRQ_H
#define PCI_IRQ_H

#include <efi.h>

/*
 * PCI Interrupt Routing Layer
 *
 * Sits between PCI device INTx pins and the 8259 PIC.
 * PCI devices assert/deassert their INTx pin through this layer.
 * The layer maps (device_slot, pin) → PIRQ → ISA IRQ via the
 * PIIX3 config registers 0x60-0x63, then forwards to the PIC.
 *
 * ISA devices bypass this layer and drive their line through the GSI layer (guest/irq/gsi.h).  The
 * steering here stays a PIC path: the router's PIRQx_ROUT is the 8259 input (ICH2 290687 §9.1.16).
 *
 * References:
 *   Intel 82371SB (PIIX3) datasheet, Section 5.2.3 (PIRQ routing)
 *   Bochs iodev/pci2isa.cc (pci_set_irq, irq_level tracking)
 */

/* PCI interrupt pin constants */
#define PCI_INTA  1
#define PCI_INTB  2
#define PCI_INTC  3
#define PCI_INTD  4

/*
 * Assert a PCI device's INTx pin (level goes high).
 * The routing layer maps (dev_slot, pin) to a PIRQ, looks up the
 * target IRQ in PIIX3 config 0x60-0x63, and calls pic_raise_irq().
 *
 * dev_slot: PCI device number (0-31) · func: its function (0-7) — sharing is
 * tracked per FUNCTION (§irq-func: two functions of one device on one pin).
 * pin: PCI_INTA..PCI_INTD.
 */
void pci_irq_assert(UINT8 dev_slot, UINT8 func, UINT8 pin);

/*
 * Deassert a PCI device's INTx pin (level goes low).
 * If no other device is still asserting the same IRQ line,
 * calls pic_lower_irq().
 */
void pci_irq_deassert(UINT8 dev_slot, UINT8 func, UINT8 pin);

/*
 * Called when PIIX3 PIRQ routing registers (config 0x60-0x63) change.
 * Re-evaluates all active IRQ assertions under the new routing.
 */
void pci_irq_routing_changed(const UINT8 old_pirq[4], const UINT8 new_pirq[4]);
/* One PIRQ re-routed (PIRQ A-H, 0x80 bit = disabled) — the asserting functions follow it. */
void pci_irq_pirq_moved(UINT8 pirq, UINT8 old_irq, UINT8 new_irq);
/* §pci-bridge (P0) — by the function itself: a function behind a PCI-PCI bridge reaches the
 * board through its bridge's slot with the standard swizzle (PCI-to-PCI Bridge Architecture
 * 1.1 §9.1: primary pin = (pin − 1 + device) mod 4).  The other two take a bus-0 slot. */
struct pci_device;
void pci_irq_set_level(struct pci_device *d, UINT8 pin, BOOLEAN level);
/* The interrupt router's PIRQ → IRQ (0x80 = disabled).  Default = PIIX3 00:01.0 60-63h. */
/* P4 — machine i845: route by board_i845.inc instead of the 90s board's slots + swizzle. */
void pci_irq_use_i845_wiring(void);
void pci_irq_set_router(UINT8 (*pirq_to_irq)(UINT8 pirq));
#define PCI_PIRQ_N 8   /* PIRQ A-H (ICH2); a PIIX3 board uses A-D */

/* Initialize the PIRQ routing layer (zeroes all state). */
void pci_irq_init(void);

#endif /* PCI_IRQ_H */
