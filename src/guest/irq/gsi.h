/*
 * GSI layer — where a device's interrupt line goes (DESIGN-P4-CLASS §6 A0).
 *
 * A device drives its LINE; this layer fans the line out to the interrupt controllers that listen to it.
 * The 8259 pair always (every verb is first exactly the pic_* call it names); the IOAPIC (A1) is a second
 * listener on the same lines where the board has one (QEMU's gsi_handler shape: ISA IRQ n reaches PIC input n
 * and IOAPIC pin n — the IOAPIC itself moves IRQ0 to pin 2, the MADT interrupt source override).
 *
 * The argument is the GSI: 0-15 = the ISA IRQ lines (identity).  The five verbs are the 8259 model's five
 * ways of driving a line, kept 1:1 so moving a device here changes nothing:
 *   gsi_raise / gsi_lower      a level held high / dropped             (pic_raise_irq / pic_lower_irq)
 *   gsi_spark                  one edge, latched unconditionally        (pic_spark_irq)
 *   gsi_spark_coalesce         one edge from a periodic source         (pic_spark_irq_coalesce)
 *   gsi_spark_restore          re-latch a held condition after a load  (pic_spark_irq_restore)
 *   gsi_revoke                 the device deasserted: drop a pending   (pic_clear_pending_irq)
 *
 * NOT here: the PCI steering (pci_irq.c).  ICH2 PIRQx_ROUT is the 8259 path by definition («1 = the PIRQ is
 * not routed to the 8259», 290687 §9.1.16) and the IOAPIC sees PIRQ A-H on its own pins 16-23 — the separate
 * connection gsi_pirq_level below.  Nor the debug injectors (trap.c irq<N>, the debug port), which target the PIC.
 */
#ifndef GUEST_IRQ_GSI_H
#define GUEST_IRQ_GSI_H

#include <efi.h>

void gsi_raise(UINT8 gsi);
void gsi_lower(UINT8 gsi);
void gsi_spark(UINT8 gsi);
void gsi_spark_coalesce(UINT8 gsi);
void gsi_spark_restore(UINT8 gsi);
void gsi_revoke(UINT8 gsi);

/* PIRQ A-H (0-7) as a line of its own — the I/O APIC's pins 16-23 (ICH2 §2 PIRQ[H:A]#: «in APIC mode connected
 * to IRQ16-23»), independent of the 8259 steering in pci_irq.c.  Level, the wired-OR of the functions on it. */
void gsi_pirq_level(UINT8 pirq, BOOLEAN level);

#endif /* GUEST_IRQ_GSI_H */
