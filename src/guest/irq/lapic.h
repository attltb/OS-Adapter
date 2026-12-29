/*
 * Local APIC — the Pentium 4's on-die xAPIC (DESIGN-P4-CLASS §6 A2).
 *
 * The register file at the APIC base (IA32_APIC_BASE · MSR 1Bh, reset FEE00900h = base FEE00000 · BSP · enabled),
 * the timer (the bus clock through TDCR, on the G clock), and acceptance of interrupt messages into IRR — from
 * the I/O APIC (apic_bus.c), the LVT timer, and self-directed IPIs.  Values: Intel SDM vol 3 ch. 10 for the P4
 * family (VER 00050014h · six LVT entries · SVR vector bits 7:0 all writable).
 *
 * A3: the engines take interrupts through guest/irq/intc.c — the 8259 through LINT0 (ExtINT) and the fixed
 * vectors above PPR.  NMI (LINT1 / NMI messages) is recorded but not yet delivered.
 *
 * Present only on a machine with `has_lapic` (i845).  Elsewhere MSR 1Bh reads FEE00100h (BSP · global enable
 * clear) as the hardware back end used to answer, and nothing decodes FEE00000.
 */
#ifndef GUEST_IRQ_LAPIC_H
#define GUEST_IRQ_LAPIC_H

#include <efi.h>

void    lapic_init(void);
BOOLEAN lapic_present(void);

/* IA32_APIC_BASE (MSR 1Bh).  write: FALSE = a reserved bit set (→ #GP). */
UINT64  lapic_base_msr(void);
BOOLEAN lapic_write_base_msr(UINT64 v);
/* Global enable (MSR 1Bh bit 11) — CPUID.1:EDX bit 9 follows it on silicon. */
BOOLEAN lapic_enabled(void);

/* The APIC bus's delivery into this local APIC (apic_bus.c).  TRUE = accepted.  tick: apic_bus.h. */
BOOLEAN lapic_accept(UINT8 mode, UINT8 vector, BOOLEAN level, BOOLEAN tick);
/* Does a message for (dest, logical) address this local APIC?  (0xFF = broadcast.) */
BOOLEAN lapic_matches(UINT8 dest, BOOLEAN logical);

/* A3 — what the CPU may take (guest/irq/intc.c picks between this and the 8259). */
BOOLEAN lapic_active(void);                  /* present and globally enabled */
BOOLEAN lapic_takes_pic(void);               /* the 8259's INTR reaches the core (LINT0 ExtINT / APIC off) */
int     lapic_peek_fixed(int except);        /* highest deliverable IRR vector (≠ except), -1 = none */
BOOLEAN lapic_irr_has(UINT8 vec);
void    lapic_ack_fixed(UINT8 vec);          /* IRR → ISR */
void    lapic_unget_fixed(UINT8 vec);        /* ISR → IRR */
void    lapic_irqlog(char code, int a, int b);   /* LAPIC_STATS stall diagnostics (lapic.c §irqlog) */
void    lapic_irqlog_dump(void);
int     lapic_stall_vec(void);                    /* §stall-watch */
void    lapic_extint_taken(void);

/* A4 — the guest timer's edges on the APIC path (DESIGN-P4-CLASS §6 A4 · the 8259's pic_irq0_fidelity /
 * pic_irq0_merged, for a guest that masked the 8259): the I/O APIC's IRQ0 pin and the LVT timer, counted at
 * acceptance into IRR.  raised · merged (IRR still held the previous one — §irq-keepup) · lost (merged and not
 * kept by §irq-relatch / §pit-reinject — §time-fidelity).  Running totals. */
void    lapic_tick_fidelity(UINT64 *raised, UINT64 *merged, UINT64 *lost);
/* Does the 8259 reach the CPU at all?  FALSE on an APIC-mode guest (LINT0 masked · no ExtINT route): the 8259's
 * own counters then describe nothing the guest sees. */
BOOLEAN lapic_pic_path_live(void);

/* §vapic (vapic.c) — the kvmvapic TPR record in guest RAM: gpa 0 = off.  sync = write it from this chip now. */
void    lapic_vapic_set(UINT32 gpa, BOOLEAN sync);
void    lapic_vapic_poll(void);                  /* the ROM's poll hypercall (port 7Eh, 32-bit) */

/* ★§split-irqchip (apic_bus.c) — the state to and from KVM's 1 KB register page (struct kvm_lapic_state).
 * export: ours → regs (TMCCT = the current count) and our timer stops (the kernel counts from here).
 * import: regs → ours; arm = start our timer from its TMCCT (FALSE = a snapshot copy while the kernel keeps it). */
void    lapic_kvm_export(UINT8 *regs);
void    lapic_kvm_import(const UINT8 *regs, BOOLEAN arm);
UINT32  lapic_vapic_gpa(void);                   /* §vapic — the TPR record (0 = off) */
void    lapic_note_kernel_tick(void);            /* A4 — a timer edge the kernel's APIC accepted (merges unseen) */
#endif /* GUEST_IRQ_LAPIC_H */
