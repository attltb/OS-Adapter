/*
 * I/O APIC — the ICH2's internal 82093AA-class controller (DESIGN-P4-CLASS §6 A1).
 *
 * Register facts: 82801BA ICH2 290687 §9.5 (direct registers FEC0_0000 index · 0010 data · 0020 IRQ pin
 * assertion · 0040 EOI; indirect ID 00h · VER 01h = 00170002h (+PRQ bit 15 with XAPIC_EN) · ARBID 02h ·
 * BOOT_CONFIG 03h · redirection table 10h-3Fh) and §5.8.2 (inputs: 0 = 8259 #1 INTR · 2 = 8254 counter 0 ·
 * 1, 3-15 = the ISA lines · 16-23 = PIRQ A-H).  Decode = LPC GEN_CNTL D0h bit 8 (APIC_EN).
 *
 * Delivery semantics follow the datasheet (remote IRR set on acceptance of a level interrupt, cleared by a
 * matching EOI — from a local APIC or the EOI register — after which a still-asserted line is sent again;
 * an edge on a masked pin is dropped, a level on a masked pin is held pending) in QEMU's ioapic.c shape.
 * Pin polarity is not applied: callers drive the LOGICAL «asserted» level (QEMU does the same).
 */
#ifndef GUEST_IRQ_IOAPIC_H
#define GUEST_IRQ_IOAPIC_H

#include <efi.h>

#define IOAPIC_PINS  24
#define IOAPIC_PIN_IRQ0  2   /* the 8254 counter 0 (290687 table 5-18 · the MADT IRQ0 → GSI2 override) */

/* Bring the controller up (power-on state, decode off).  Only on a board that has one (i845 · ICH2). */
void    ioapic_init(void);
BOOLEAN ioapic_present(void);

/* LPC GEN_CNTL: bit 8 APIC_EN (address decode at FEC0_0000) · bit 7 XAPIC_EN (PRQ in VER). */
void    ioapic_set_decode(BOOLEAN apic_en, BOOLEAN xapic_en);

/* An input pin's logical level. */
void    ioapic_set_level(UINT8 pin, BOOLEAN level);
/* One edge on a pin that is otherwise low (a no-op if the line is already held high). */
void    ioapic_edge(UINT8 pin);

/* EOI broadcast for `vector` (a local APIC's EOI of a level interrupt, or the EOI register). */
void    ioapic_eoi(UINT8 vector);

BOOLEAN ioapic_extint_routed(void);   /* A4 — an unmasked ExtINT entry (the 8259 reaches the CPU through here) */

#endif /* GUEST_IRQ_IOAPIC_H */
