/*
 * §kirq — the 8259 pair and the 8254 held by the KVM kernel (12-11 · 사용자 결정 «커널 irqchip 으로 옮기는 쪽으로»).
 *
 * Why: under the host kernel's VMSCAPE mitigation («IBPB before exit to userspace» — the default on AMD Zen 1-5 and
 *   many Intel parts) every exit that reaches user space costs an IBPB (≈2 µs) and leaves the guest with cold branch
 *   predictors.  A Win98 window open does ≈1 000 such exits; ≈400 are the PIT (40h/43h) and more the PIC — QEMU-KVM
 *   keeps both in the kernel, which is the whole 4 ms of the 13.4 ↔ 9.4 ms notepad gap (BENCH-COMPARISON «Win98 창 열기»).
 *
 * Shape (same as §split-irqchip's LAPIC): the OWNER follows the engine.  HV = the kernel (KVM_CREATE_IRQCHIP +
 *   KVM_CREATE_PIT2: ports 20h/21h/A0h/A1h/4D0h/4D1h/40h-43h and HLT stay in the kernel), JIT = our pic.c / pit.c.
 *   The handoff and the snapshot both travel through our own snapshot payloads (pic 28 B · pit_snap_v3_t) — this file
 *   is only the neutral mirror of the kernel's two state blocks, so guest code never includes <linux/kvm.h>.
 *   Only machines without a local APIC (the 8259 is the interrupt controller) — the i845 class keeps §split-irqchip.
 *   Knob KERNEL_IRQCHIP=0 = the old path (all ours).
 *
 * What the kernel model does differently from ours (QEMU-KVM has the same): an edge-mode line that drops before INTA
 *   keeps its IRR bit (ours drops it — pic_lower_irq); counter phase restarts at every KVM_SET_PIT2 (so a JIT → HV
 *   handoff starts counter 0 on a fresh period); counter 2's GATE reaches the kernel only on rising edges of modes
 *   1/2/5 (see pit.c §kirq-gate).
 */
#ifndef GUEST_IRQ_KIRQ_H
#define GUEST_IRQ_KIRQ_H

#include <efi.h>

/* = struct kvm_pic_state (16 bytes, same order). */
typedef struct {
    UINT8 last_irr, irr, imr, isr, priority_add, irq_base, read_reg_select, poll;
    UINT8 special_mask, init_state, auto_eoi, rotate_on_auto_eoi, special_fully_nested_mode, init4, elcr, elcr_mask;
} kirq_pic_t;

/* = struct kvm_pit_channel_state. */
typedef struct {
    UINT32 count;            /* initial count, 0x10000 for 0 */
    UINT16 latched_count;
    UINT8  count_latched, status_latched, status, read_state, write_state, write_latch, rw_mode, mode, bcd, gate;
    INT64  count_load_time;  /* CLOCK_MONOTONIC ns */
} kirq_pit_ch_t;
typedef struct { kirq_pit_ch_t ch[3]; UINT32 flags; } kirq_pit_t;

/* Backend (kvm.c · stubs elsewhere). */
BOOLEAN kvm_backend_kirq(void);
BOOLEAN kvm_backend_kpit(void);
BOOLEAN kvm_backend_kosa(void);                    /* §kirq-pit — the bundled kernel's PIT: GATE · phase */
BOOLEAN kvm_backend_kpit_gate2(UINT8 gate);                          /* the VM has the kernel irqchip + PIT */
void    kvm_backend_irq_line(UINT8 irq, BOOLEAN level);   /* KVM_IRQ_LINE — ISA line 0-15 */
BOOLEAN kvm_backend_kpic_get(int slave, kirq_pic_t *s);
BOOLEAN kvm_backend_kpic_set(int slave, const kirq_pic_t *s);
BOOLEAN kvm_backend_kpit_get(kirq_pit_t *s);
BOOLEAN kvm_backend_kpit_set(const kirq_pit_t *s);
UINT64  kvm_backend_kpit_floor_ns(void);                               /* §kpit-floor — the shortest period KVM's timer runs (0 = unknown) */
BOOLEAN pit_kirq_rate(UINT64 *asked_ns, UINT64 *run_ns);               /* §kpit-floor — counter 0 in the kernel: the guest's period · the one KVM runs */
INT64   kvm_backend_kclock_ns(void);                     /* the clock count_load_time is on */

/* Owner switch — vcpu.c (vcpu_cpu_set) and kvm.c (first HV entry).  TRUE = hand pic.c + pit.c state to the kernel. */
void    kirq_set_kernel(BOOLEAN on);
BOOLEAN kirq_kernel(void);                               /* the kernel holds them now (cheap) */

/* pic.c / pit.c halves of the switch (kirq.c calls them). */
void pic_kirq_export(void);      /* ours → kernel */
void pic_kirq_import(void);      /* kernel → ours */
void pit_kirq_export(void);
void pit_kirq_import(void);
BOOLEAN pit_kirq_handoff_ready(void);   /* §kirq-align — JIT → HV waits for counter 0's cycle start */
void pit_kirq_ch2_pull(void);    /* counter 2 kernel → pcspk (port 61h · audio) */

#endif /* GUEST_IRQ_KIRQ_H */
