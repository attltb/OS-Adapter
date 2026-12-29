/*
 * The interrupt the CPU takes next — the one place the engines ask (DESIGN-P4-CLASS §6 A3).
 *
 * A machine without a local APIC (or with it globally disabled): exactly the 8259 calls these replace.  With
 * one: the 8259's vector when its INTR reaches the core (LINT0 ExtINT — lapic_takes_pic), else the highest
 * fixed vector in the local APIC's IRR above PPR.  The source of the vector last handed out is remembered, so
 * the deferred ACK (KVM userspace irqchip) and the JIT's unget reach the controller that gave it — an 8259
 * vector and an APIC vector can be the same number.
 *
 * Same contract as the pic_* functions they stand for (pic.h): get = peek + ACK · peek = read-only ·
 * ack = the deferred ACK of the peeked vector · unget = undo an ACK.
 */
#ifndef GUEST_IRQ_INTC_H
#define GUEST_IRQ_INTC_H

#include <efi.h>

BOOLEAN intc_has_pending(void);
BOOLEAN intc_has_pending_except(int vec);
int     intc_peek_pending_vector(void);
int     intc_get_pending_vector(void);
void    intc_ack_vector(int vec);
void    intc_unget_vector(int vec);

/* A6 — the snapshot module for the in-flight source (lapic_init registers it on APIC machines). */
void intc_snap_register(void);

#endif /* GUEST_IRQ_INTC_H */
