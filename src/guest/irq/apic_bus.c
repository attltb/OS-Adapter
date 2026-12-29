/*
 * The APIC bus — see apic_bus.h.  One processor: a message is for our local APIC when its destination names it
 * (lapic_matches); acceptance is lapic_accept.  A machine without a local APIC answers «not accepted» (the I/O
 * APIC then keeps Delivery Status) — the first such message is logged.
 *
 * §split-irqchip: while the kernel holds the local APIC (HV engine on a split-irqchip VM) a message goes to it as an
 * MSI (kvm_backend_msi).  The bus lock orders a delivery against the hand-over (apic_bus_set_kernel); lock order:
 * bus → lapic.c's own (a local APIC never takes the bus lock — its EOI reaches the I/O APIC, which delivers with its
 * own lock released).
 */
#include <pthread.h>
#include "guest/irq/apic_bus.h"
#include "guest/irq/lapic.h"
#include "tools/serial.h"
#include <string.h>

extern BOOLEAN kvm_backend_split(void);
extern BOOLEAN kvm_backend_lapic_get(UINT8 *regs);
extern BOOLEAN kvm_backend_lapic_set(const UINT8 *regs);
extern BOOLEAN kvm_backend_msi(UINT8 dest, BOOLEAN logical, UINT8 mode, UINT8 vector, BOOLEAN level);
extern void    kvm_backend_vapic_addr(UINT32 gpa);
extern void    kvm_backend_apic_hw(BOOLEAN en);
extern void    kvm_backend_mp_wake(void);
extern BOOLEAN vapic_hypercall_mode(BOOLEAN kernel);
static BOOLEAN g_hc_kernel;                            /* §vapic-hc — the ROM's poll is the hypercall form now */
static void hc_set(BOOLEAN kernel) { if (g_hc_kernel != kernel && vapic_hypercall_mode(kernel)) g_hc_kernel = kernel; }

static pthread_mutex_t g_bus = PTHREAD_MUTEX_INITIALIZER;
static volatile BOOLEAN g_kern;
static UINT64 g_handovers[2];

BOOLEAN apic_bus_kernel(void) { return g_kern; }

BOOLEAN apic_bus_deliver(UINT8 dest, BOOLEAN logical, UINT8 mode, UINT8 vector, BOOLEAN level, BOOLEAN tick)
{
    if (lapic_present()) {
        pthread_mutex_lock(&g_bus);
        BOOLEAN ok;
        if (g_kern) { ok = kvm_backend_msi(dest, logical, mode, vector, level); if (ok && tick) lapic_note_kernel_tick(); }
        else ok = lapic_matches(dest, logical) && lapic_accept(mode, vector, level, tick);
        pthread_mutex_unlock(&g_bus);
        return ok;
    }
    static BOOLEAN said;
    if (!said) {
        said = TRUE;
        serial_printf("[apic-bus] first message (dest %x %a · mode %d · vector %x · %a) — no local APIC to accept it\n",
                      (UINT64)dest, logical ? "logical" : "physical", (UINT64)mode, (UINT64)vector,
                      level ? "level" : "edge");
    }
    return FALSE;
}

/* kvm.c, before KVM_RUN while the kernel holds the APIC (vCPU thread) — the hypercall form (again after a snapshot save). */
void apic_bus_hc_sync(void) { if (g_kern && !g_hc_kernel) hc_set(TRUE); }
void apic_bus_set_kernel(BOOLEAN on)
{
    if (!lapic_present() || !kvm_backend_split()) return;
    UINT8 regs[1024];
    pthread_mutex_lock(&g_bus);
    if (on && !g_kern) {
        lapic_kvm_export(regs);                        /* ours → page (our timer stops) */
        kvm_backend_apic_hw(TRUE);                     /* hardware-enable first (enabling rewrites the ID only) */
        if (kvm_backend_lapic_set(regs)) { g_kern = TRUE; g_handovers[0]++; kvm_backend_vapic_addr(lapic_vapic_gpa()); }
        else { lapic_kvm_import(regs, TRUE); kvm_backend_apic_hw(FALSE); }   /* failed: keep ours running */
    } else if (!on && g_kern) {
        kvm_backend_mp_wake();                         /* the kernel's HLT does not travel (vcpu.c's park is ours) */
        if (kvm_backend_lapic_get(regs)) lapic_kvm_import(regs, TRUE);
        /* The kernel's copy goes quiet: the JIT engine still takes single-instruction HV steps (leaf), and a live kernel
         * APIC would deliver there what the JIT already delivers (and its timer keeps counting).  Software-disabled ·
         * timer stopped · no TPR record (its exit write-back would overwrite the record's ISR/IRR bytes). */
        UINT32 svr; memcpy(&svr, regs + 0x0F0, 4); svr &= ~0x100u; memcpy(regs + 0x0F0, &svr, 4);
        memset(regs + 0x380, 0, 4); memset(regs + 0x390, 0, 4);
        memset(regs + 0x200, 0, 0x80);                 /* IRR */
        kvm_backend_lapic_set(regs);
        kvm_backend_vapic_addr(0);
        kvm_backend_apic_hw(FALSE);                    /* its FEE00000 window exits to lapic.c again (leaf steps) */
        hc_set(FALSE);                                 /* the ROM's poll exits to lapic.c (port 7Eh) again */
        g_kern = FALSE; g_handovers[1]++;
    }
    pthread_mutex_unlock(&g_bus);
    if (g_handovers[0] + g_handovers[1] <= 4)
        serial_printf("[split-irqchip] 로컬 APIC → %a (커널로 %lu · 우리로 %lu)\n", on ? "커널" : "우리 lapic.c", g_handovers[0], g_handovers[1]);
}

void apic_bus_kernel_forget(void)
{
    pthread_mutex_lock(&g_bus);
    g_kern = FALSE;
    pthread_mutex_unlock(&g_bus);
    g_hc_kernel = FALSE;                               /* the loaded RAM holds the port form (saved through sync_out) */
}

void apic_bus_kernel_sync_out(void)
{
    UINT8 regs[1024];
    pthread_mutex_lock(&g_bus);
    if (g_kern && kvm_backend_lapic_get(regs)) lapic_kvm_import(regs, FALSE);
    pthread_mutex_unlock(&g_bus);
    if (g_kern) hc_set(FALSE);                         /* §vapic-hc — the snapshot's RAM gets the port form (apic_bus_hc_sync restores) */
}
