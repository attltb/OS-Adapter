/*
 * guest/vm_reset.c — backend-neutral CPU reset + the reset-request latch.
 *
 * Extracted verbatim from vc.c (reset_cpu / vc_do_reset) and vm.c (the latch).
 * reset_cpu uses only the vcpu accessors + v->ops, so it links + runs on every
 * backend — SVM and VMX (via vc.c on bare metal) and KVM (via vcpu_session on
 * the Linux VMM, where vc.c itself does not compile).  Keeping the reset state
 * in one TU stops the bare-metal and pivot copies from drifting.
 */

#include "vm.h"
#include "guest/cpu/x86/vm/vcpu.h"
#include "guest/vc.h"          /* vc_do_reset declaration */
#include "guest/vm_reset.h"    /* reset_cpu declaration */
#include "tools/serial.h"
#include <stdlib.h>              /* getenv — RESET_FREEZE */
#include "lock.h"
#include "guest/cpuid/cpuid.h"   /* cpuid_reset_edx */

/* guest/glidept/glidept.c — not in every build (the bare-metal copy) */
__attribute__((weak)) void glidept_soft_reset(void) { }

/* ================================================================== */
/* Guest entry point reset                                             */
/* ================================================================== */

EFI_STATUS reset_cpu(void)
{
    /* Restore the processor state mandated at RESET# (Intel SDM Vol.3
     * §9.1.1 "Processor State After Reset").  Mirrors the values the
     * backend writes during svm_setup_vmcb / vmx_setup_vmcs so that a
     * soft reboot returns the guest to a state indistinguishable from
     * cold boot — guest may have left CR0.PE, EFER, DR, GDTR etc. in
     * arbitrary state before triggering the reset. */
    vcpu_t *v = vcpu;

    /* Segments.  Real-mode attrib encoding matches both backends'
     * REAL_MODE_{CODE,DATA}_ATTRIB macros. */
    const UINT16 DATA_ATTR = 0x93;  /* P | S | RW | A           */
    const UINT16 CODE_ATTR = 0x9B;  /* P | S | CODE | RW | A    */
    const UINT16 TR_ATTR   = 0x83;  /* P | busy TSS16           */

    vm_seg_t s;
    s = (vm_seg_t){ .selector = 0x0000, .attrib = DATA_ATTR, .limit = 0xFFFF, .base = 0 };
    vcpu_set_seg(v, VM_SEG_ES, s);
    vcpu_set_seg(v, VM_SEG_SS, s);
    vcpu_set_seg(v, VM_SEG_DS, s);
    vcpu_set_seg(v, VM_SEG_FS, s);
    vcpu_set_seg(v, VM_SEG_GS, s);

    s = (vm_seg_t){ .selector = 0xF000, .attrib = CODE_ATTR, .limit = 0xFFFF, .base = 0xF0000 };
    vcpu_set_seg(v, VM_SEG_CS, s);

    s = (vm_seg_t){ .selector = 0, .attrib = 0, .limit = 0xFFFF, .base = 0 };
    vcpu_set_seg(v, VM_SEG_GDTR, s);

    s = (vm_seg_t){ .selector = 0, .attrib = 0, .limit = 0x03FF, .base = 0 };
    vcpu_set_seg(v, VM_SEG_IDTR, s);

    s = (vm_seg_t){ .selector = 0, .attrib = 0, .limit = 0, .base = 0 };
    vcpu_set_seg(v, VM_SEG_LDTR, s);

    s = (vm_seg_t){ .selector = 0, .attrib = TR_ATTR, .limit = 0xFFFF, .base = 0 };
    vcpu_set_seg(v, VM_SEG_TR, s);

    /* Control registers.  POR clears PE/PG/paging, leaving only the
     * SVM-required ET(bit4) and NE(bit5) bits on AMD; on Intel the
     * equivalent bits are enforced by VMCS entry controls.  Writing
     * the same minimal value here works for both (the backends
     * normalize additional mandatory bits on VMRUN entry). */
    vcpu_set_cr0(v, (1ULL << 4) | (1ULL << 5));
    vcpu_set_cr3(v, 0);
    vcpu_set_cr4(v, 0);

    /* Debug registers: SDM POR values.  DR0-3 (the backend-neutral guest
     * shadow the JIT's MOV DR uses) POR to 0. */
    v->dr[0] = v->dr[1] = v->dr[2] = v->dr[3] = 0;
    vcpu_set_dr6(v, 0xFFFF0FF0);
    vcpu_set_dr7(v, 0x00000400);

    /* RFLAGS bit 1 is always set on reset. */
    vcpu_set_rflags(v, 0x2);

    /* Execution point at the reset vector — final step so any
     * preceding write that touched RIP (e.g., attrib normalization)
     * does not override it. */
    vcpu_set_rip(v, 0xFFF0);

    /* GPRs (RBX..R15, RAX, RSP).  Real-mode POR leaves all general
     * registers at 0 (EAX may carry a BIST result on Intel, but we
     * model the no-BIST path).  reset_cpu must zero them too —
     * otherwise the guest sees whatever the previous vmrun left
     * behind, which is a fidelity gap that may surface in code that
     * inspects GPRs early in POST. */
    {
        /* Raw container write — deliberate: this is CPU reset, which
         * (re)initializes the backing store itself before any backend
         * executes; no live JIT window can exist here.  All
         * RUNTIME consumers go through the v->ops accessors (§2.7 (B)
         * audit, 2026-06-07). */
        guest_gprs_t z = {0};
        v->gprs = z;
    }
    v->ops->set_rax(v, 0);
    v->ops->set_rsp(v, 0);
    /* EDX = the part's signature at RESET# (SDM Vol.3 §9.1.4) — what a BIOS
     * reads to identify a CPU that has no CPUID (486).  Was left 0 here. */
    vcpu_set_gpr(v, VM_GPR_RDX, cpuid_reset_edx());

    /* Pending event injection / virtual IRQ window: RESET# implies no
     * in-flight CPU events.  A HW IRQ that was injected (EVENTINJ.V=1)
     * but not yet consumed by VMRUN — e.g., the IRQ1 raised by the
     * user's last keystroke before triggering Save & Reboot — would
     * otherwise be re-injected at the post-reset reset vector.  Real
     * mode IDT[vec] then dispatches SeaBIOS's IRQ stub from a previous
     * boot's IVT setup, but BSS (StackPos etc.) has not been reset by
     * POST yet, so the stub takes a #GP that loops forever.  Equivalent
     * V_IRQ residue would request an immediate IRQ window VMEXIT.       */
    {
        vm_event_t evt = { .valid = FALSE };
        v->ops->set_event(v, &evt);
    }
    v->ops->clear_irq_window(v);

    /* Interruptibility shadow (STI/MOV-SS/SMI/NMI blocking) — POR
     * clears every shadow.  SVM has no separate field; VMX clears
     * VMCS_GUEST_INTERRUPTIBILITY + VMCS_GUEST_ACTIVITY. */
    v->ops->clear_intr_state(v);

    return EFI_SUCCESS;
}

void vc_do_reset(void)
{
    /* SOFT (CPU INIT) — registers back to POR.  Device state and
     * memory are preserved.  Real-HW equivalent: 0x92 fast CPU reset,
     * 0xCF9 with RCPU=0, 8042 KBC P2 pulse (commands 0xF0..0xFE with
     * bit 0 in low nibble cleared, or 0xD1 outport bit 0 = 0).
     *
     * Chipset RESET# semantics (full device POR + firmware re-init) is
     * realized by re-exec'ing the VMM in host_reset_warm() /
     * host_reset_cold() — those callers do not return here. */
    glidept_soft_reset();        /* the OpenGL pass-through's owner word (SPEC-GLIDE-PT §8) */
    reset_cpu();
}

/* ================================================================== */
/* Reset request latch                                                 */
/* ================================================================== */

/*
 * A single aligned latch.  vm_request_reset (producer) and
 * vm_consume_reset (read-and-clear) keep the lock so the consume pair is
 * atomic against a concurrent request, but the steady-state poll
 * vm_reset_pending() is LOCK-FREE: the run loop calls it twice per VMEXIT,
 * and taking the global lock there means a host-LAPIC read (apic_get_id)
 * per call under nested virt (~1µs each) just to read one word.  A plain
 * atomic load is correct because pending_reset is a single aligned value
 * (no torn read) and reset latency is not µs-critical — worst case a
 * request set concurrently is seen one VMEXIT later.  All accesses go
 * through __atomic_* so the lock-free reader is not a data race against
 * the locked writer/consumer.
 */
static vm_reset_kind_t pending_reset = VM_RESET_NONE;

void vm_request_reset(vm_reset_kind_t kind)
{
    if (kind == VM_RESET_NONE)
        return;
    {   /* RESET_FREEZE=1 — 디버그: 게스트가 요청한 리셋을 버린다 (블루스크린·패닉 화면을 남겨 읽는다). */
        static int fz = -1;
        if (fz < 0) { const char *e = getenv("RESET_FREEZE"); fz = (e && *e == '1') ? 1 : 0; }
        if (fz && kind == VM_RESET_SOFT) { serial_printf("[reset] RESET_FREEZE — guest reset request %d dropped\n", (INT64)kind); return; }
    }
    lock_t lk;
    lock_acquire(&lk);
    __atomic_store_n(&pending_reset, kind, __ATOMIC_RELAXED);
    lock_release(&lk);
    vcpu_request_loop_top();     /* §attention — the loop top observes it, so make it come */
}

vm_reset_kind_t vm_reset_pending(void)
{
    /* Lock-free hot-path poll — see the comment above. */
    return __atomic_load_n(&pending_reset, __ATOMIC_RELAXED);
}

vm_reset_kind_t vm_consume_reset(void)
{
    lock_t lk;
    lock_acquire(&lk);
    vm_reset_kind_t k = __atomic_load_n(&pending_reset, __ATOMIC_RELAXED);
    __atomic_store_n(&pending_reset, VM_RESET_NONE, __ATOMIC_RELAXED);
    lock_release(&lk);
    return k;
}
