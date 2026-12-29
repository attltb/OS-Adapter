/*
 * The APIC bus — how an interrupt message from the I/O APIC reaches the local APIC(s) (DESIGN-P4-CLASS §6).
 *
 * One function, called by the I/O APIC with its own lock RELEASED (lock order: a local APIC may call
 * ioapic_eoi() back, so the two never nest).  The return value is «accepted»: a local APIC took it.
 *
 * A1: there is no local APIC yet (A2) — apic_bus.c answers «not accepted» and counts the messages.
 */
#ifndef GUEST_IRQ_APIC_BUS_H
#define GUEST_IRQ_APIC_BUS_H

#include <efi.h>

/* Delivery modes (redirection entry bits 10:8). */
#define APIC_DM_FIXED   0
#define APIC_DM_LOWPRI  1
#define APIC_DM_SMI     2
#define APIC_DM_NMI     4
#define APIC_DM_INIT    5
#define APIC_DM_EXTINT  7

/* `tick` = the message carries the guest's timer edge (the I/O APIC's IRQ0 pin) — for the timer-fidelity count
 * (A4 · lapic.h lapic_tick_fidelity); it changes nothing about the delivery. */
BOOLEAN apic_bus_deliver(UINT8 dest, BOOLEAN logical, UINT8 mode, UINT8 vector, BOOLEAN level, BOOLEAN tick);

/* ★§split-irqchip (kvm.c) — the local APIC is held by KVM's kernel model while the HV engine runs on a split-irqchip
 * VM, by lapic.c otherwise.  set_kernel moves the state across (KVM_GET/SET_LAPIC) under the bus lock, so a message
 * never lands in the side that is not holding it.  vCPU thread only.  forget = our copy was just replaced (snapshot
 * load): the kernel's is stale, the next HV entry pushes ours. */
BOOLEAN apic_bus_kernel(void);
void    apic_bus_set_kernel(BOOLEAN on);
void    apic_bus_kernel_forget(void);
/* Snapshot save while the kernel holds it: our copy refreshed from the kernel (the kernel keeps holding it). */
void    apic_bus_kernel_sync_out(void);

/* §vapic-hc — kvm.c before KVM_RUN while the kernel holds it: the ROM's IRQ poll in the hypercall form. */
void    apic_bus_hc_sync(void);

#endif /* GUEST_IRQ_APIC_BUS_H */
