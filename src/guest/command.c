/*
 * command.c — Guest CPU instruction wrappers (sti/cli/try_irq_dispatch)
 *
 * Host-callable equivalents of x86 CLI/STI operating on guest
 * RFLAGS.IF.  Virtual devices call try_irq_dispatch() after
 * pic_raise_irq() to let the raised IRQ fire immediately.
 *
 * Design: the guest's view of interrupt enablement must match real
 * BIOS — sti dispatches pending IRQs immediately; cli gates future
 * dispatches until the next sti.
 */

#include "guest/command.h"
#include "guest/irq/kirq.h"   /* §kirq */
#include "guest/pic/pic.h"
#include "guest/irq/intc.h"   /* §intc (A3) — the 8259 or the local APIC */
#include "guest/kbd/i8042.h"   /* i8042_note_irq_inject — inject-race diagnostic */
#include "guest/cpu/x86/vm/vcpu.h"
#include "guest/cpu/x86/cpu_mode.h"   /* cpu_mode_current — only the primary engine delivers */
#include "guest/cpu/x86/jit/jit_engine.h"
#include "lock.h"
#include "tools/serial.h"
#if DEBUG_MODE >= 1 && DEBUG_ASSERT_BSP_DISPATCH
#include "tools/serial.h"
#endif


/* Gate: TRUE only while vcpu_session is executing.  Before that
 * (host init phase) dispatch is suppressed so pit_tick and friends
 * don't arm IRQ injection against an uninitialized guest. */
static BOOLEAN guest_runnable = FALSE;

void guest_cpu_mark_runnable(BOOLEAN runnable)
{
    guest_runnable = runnable;
}

/* TEMP causal test: when set, suppress all guest IRQ injection (the pending
 * vector stays latched in the PIC IRR).  If a free sustained-JIT run then
 * completes deterministically, the flaky corruption is triggered by IRQ
 * injection/delivery interleaving with JIT execution. */
BOOLEAN g_suppress_irq_inj = FALSE;
void dbg_set_suppress_irq_inj(BOOLEAN on) { g_suppress_irq_inj = on; }

/* Injection body — caller guarantees it is running on the BSP (the VMCB
 * is BSP-bound, so get_event/inject_event are only valid there). */
static void irq_dispatch_inner(void)
{
    if (g_suppress_irq_inj) return;
    /* §kirq — on the HV engine the KVM kernel's 8259 delivers (no KVM_INTERRUPT · no window). */
    if (kvm_backend_kirq() && (kirq_kernel() || vcpu_cpu() == VCPU_CPU_HV_ONLY)) return;
    /* Don't re-prime injection if we already armed an event for the
     * upcoming VMRUN — EVENTINJ is consumed once per entry, and a
     * second intc_get_pending_vector() here would silently drop an IRQ
     * if the first injection hasn't been delivered yet. */
    lock_t lk;
    lock_acquire(&lk);
    {
        vm_event_t evt;
        vcpu->ops->get_event(vcpu, &evt);
        if (evt.valid) {
            lock_release(&lk);
            return;
        }
    }

    /* QEMU kvm_arch_pre_run (userspace-irqchip) parity.  ACK the PIC (IRR->ISR)
     * ONLY when the guest can ACTUALLY take the interrupt at the next entry:
     * gated on irq_injectable() (KVM's ready_for_interrupt_injection — which
     * also covers the STI/MOV-SS interrupt shadow and an in-flight pending
     * interrupt) AND RFLAGS.IF.  Gating on IF alone moved an IRQ to in-service
     * that KVM then did not deliver, so the guest never ran/EOI'd it and the PIC
     * line stuck (the permanent keyboard wedge).  Then, mirroring QEMU: if a
     * grantable IRQ is still pending, request an interrupt-window exit to retry
     * the moment the guest becomes ready; otherwise cancel the request. */
    /* ★only the PRIMARY engine delivers (the run loop's rule — vcpu.c «GATED on VM-primary»).  With the JIT primary, an
     *   IRQ queued in the HV backend from a leaf step's window exit (vcpu_handle_exit) or the HLT path stays there unseen
     *   (WHPX keeps an ExtInt in its pending slot, which get_event does not report — snapshots rely on that), the JIT
     *   delivers the same IRQ from the PIC, and the stale one went in at the next JIT → HV switch with IF=0: the hypervisor
     *   refused the registers and the VM died (11-27 Hybrid · Super Tetris). */
    if (cpu_mode_current() != CPU_MODE_VM_ONLY) {
        static UINT32 said;
        if (intc_has_pending() && said < 4) {
            said++;
            serial_printf("[irq] JIT primary: an HV-side injection not armed (an exit of a leaf step / HLT path) — the JIT delivers\n");
        }
        vcpu->ops->clear_irq_window(vcpu);
        lock_release(&lk);
        return;
    }
    BOOLEAN injectable = vcpu->ops->irq_injectable
                       ? vcpu->ops->irq_injectable(vcpu) : TRUE;   /* backends w/o the op: IF-gate only */
    int injected = -1;
    if (injectable && (vcpu_rflags(vcpu) & (1ULL << 9))) {
        /* Async-delivery backends (KVM userspace irqchip) must PEEK only — the
         * guest takes the IRQ at a later VM entry, so the ACK (IRR→ISR) is
         * deferred to the backend's delivery confirmation (pic_ack_vector), to
         * avoid a phantom ISR bit a guest non-specific EOI could mis-clear and
         * permanently strand a lower-priority line (keyboard IRQ1 wedge).
         * Synchronous backends (VMX/SVM EVENTINJ) ACK atomically via the get
         * variant — their injection is taken at the very next entry. */
        int vec = vcpu->ops->defers_irq_ack ? intc_peek_pending_vector()
                                            : intc_get_pending_vector();
        if (vec >= 0) {
            i8042_note_irq_inject((UINT8)vec);   /* DIAG: mouse IRQ12 inject-race capture */
            /* Type 0 = external interrupt — guest CPU dispatches via the
             * real-mode IVT (or protected-mode IDT), exactly as if a
             * physical IRQ line had asserted.  SeaBIOS's hwirq trampolines
             * (entry_hwpic1 etc.) are wired to handle it. */
            vcpu->ops->inject_event(vcpu, (UINT8)vec, 0, 0, FALSE);
            injected = vec;
        }
    }

    /* ★§inj-nowin — a deferred-ACK backend still has the injected vector in IRR: it is in flight, not waiting.  Only
     *   ANOTHER grantable IRQ needs the window (before: one extra window exit per IRQ). */
    if ((injected >= 0 && vcpu->ops->defers_irq_ack) ? intc_has_pending_except(injected) : intc_has_pending())
        vcpu->ops->request_irq_window(vcpu);
    else
        vcpu->ops->clear_irq_window(vcpu);
    lock_release(&lk);
}

/* Called from AP-side device callbacks and the BSP alike.  VMCS/VMCB is
 * bound to the BSP (vmptrld'd there); vmread/vmwrite from an AP either
 * faults or returns stale data, so AP callers must bail — they just leave
 * the PIC IRR set and the BSP injects before its next VMRUN.  The BSP
 * test costs a host LAPIC read, so the hot vcpu_run loop uses the _bsp
 * variant below instead. */
void try_irq_dispatch(void)
{
    if (!guest_runnable) return;
    if (!apic_is_bsp())  return;
    irq_dispatch_inner();
}

/* BSP-only fast path for the vcpu_run hot loop.  The run loop only ever
 * executes on the BSP (VMRUN is BSP-bound), so apic_is_bsp() is always
 * true here — and it is not free: under nested virtualization the host
 * LAPIC read traps to L0 (~3.6µs measured on every VMEXIT during a VGA
 * write storm).  Skipping it removes that per-exit cost entirely. */
void try_irq_dispatch_bsp(void)
{
    if (!guest_runnable) return;
#if DEBUG_MODE >= 1 && DEBUG_ASSERT_BSP_DISPATCH
    /* Opt-in invariant guard (default off — costs a host-LAPIC read per
     * VMEXIT, see tools/debug/config.h).  irq_dispatch_inner() touches the
     * BSP-bound VMCB; running it on an AP would fault or corrupt state. */
    if (!apic_is_bsp()) {
        serial_print("[ASSERT] try_irq_dispatch_bsp on non-BSP — "
                     "vcpu_run BSP invariant broken\n");
        for (;;) __asm__ volatile("cli; hlt");
    }
#endif
    irq_dispatch_inner();
}

void sti(void)
{
    UINT64 rf = vcpu_rflags(vcpu);
    vcpu_set_rflags(vcpu, rf | (1ULL << 9));
    try_irq_dispatch();
}

void cli(void)
{
    UINT64 rf = vcpu_rflags(vcpu);
    vcpu_set_rflags(vcpu, rf & ~(1ULL << 9));
}
