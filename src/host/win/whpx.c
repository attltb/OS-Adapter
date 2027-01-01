/*
 * host/win/whpx.c — the HV axis on Windows: Windows Hypervisor Platform (WHPX) behind the kvm.h entry points
 * (DESIGN-WINDOWS-PORT.md §WHPX 4a).  kvm.c's peer: the same vm_ops contract, the same names (kvm_backend_*), so
 * vmm_main · vcpu.c · cpuid.c call it exactly as they call KVM on Linux.
 *
 * ★The run loop was written against KVM's semantics and this file reproduces them instead of teaching the loop a
 *   fourth model:
 *   - an IO / MMIO exit leaves RIP AT the instruction and the access is «completed» on the next entry (KVM's deferred
 *     completion) — run_pending_completion / flush_pending_io work the same;
 *   - IN data goes back through complete_io_read, OUT data comes through prime_io_write; a REP INS/OUTS is a batch in
 *     io_str_buf (count > 1) that this file moves to/from guest memory on completion (KVM's kernel does that part);
 *   - MMIO is one access per exit with width and value decoded (get_mmio_info) — the decode is WinHvEmulation's,
 *     run as a replay: each run replays the accesses already served and stops at the first new one; a REP string op
 *     runs one iteration per emulation (RCX shown as 1), as KVM's emulator does;
 *   - IRQs: one pending ExtInt in WHvRegisterPendingInterruption, ACKed in the PIC only once the CPU took it
 *     (defers_irq_ack · irq_delivered_vector) — the keyboard-wedge rule of kvm.c;
 *   - preemption: bsp_kick → WHvCancelRunVirtualProcessor (osa_syscall_SYS_tgkill · host/win/include/sys/syscall.h)
 *     → a Canceled exit = KVM's -EINTR.  A 100 ms safety-net thread does what kvm's 10 Hz timer does.
 *
 * When: whenever the PC has it — as Linux always opens KVM, whatever engine the machine starts on, so the engine can be
 * switched while it runs (JIT ↔ Host CPU ↔ Hybrid).  The default ENGINE stays the JIT; what DESIGN-WINDOWS-PORT
 * decision 2 says is that the feature is not REQUIRED: no WHPX (the «Windows Hypervisor Platform» feature off) →
 * global_init fails → §soft, the JIT alone.  OSA_WHPX=0 = not set up (a comparison axis).
 * (Until 11-27 it was set up only when the machine STARTED on Host CPU / Hybrid — a reading of decision 2 that was mine,
 * not the user's: a JIT start could never switch, in the box runner too.)
 *
 * Not yet (DESIGN-WINDOWS-PORT §WHPX «그 뒤»): coalesced writes · native SMM (raise_smi → software smm.c;
 * its RSM comes back as a #UD exit — §whpx-rsm) · debug watches.  JIT gap leaves: §whpx-leaf.  §hyb-meter: ported 11-27 (guest time = VP 0's counters · the HV-trap bitmap from phys_ptr).
 */
#include <efi.h>
#include <windows.h>
#include <winhvplatform.h>
#include <winhvemulation.h>

/* ★§whpx-dyn — the WHPX DLLs are loaded at run time, not linked.  WinHvPlatform.dll / WinHvEmulation.dll come with the
 *   «Windows Hypervisor Platform» optional feature: linked, the VMM would not even start on a PC that has it off — the
 *   default — instead of running the JIT and saying how to turn it on (whpx_probe · ui_post_boot_notice). */
#define WHV_PLAT_FNS(X) X(WHvGetCapability) X(WHvCreatePartition) X(WHvSetupPartition) X(WHvSetPartitionProperty) \
    X(WHvMapGpaRange) X(WHvUnmapGpaRange) X(WHvTranslateGva) X(WHvCreateVirtualProcessor) X(WHvRunVirtualProcessor)   \
    X(WHvCancelRunVirtualProcessor) X(WHvGetVirtualProcessorRegisters) X(WHvSetVirtualProcessorRegisters)
#define WHV_EMU_FNS(X) X(WHvEmulatorCreateEmulator) X(WHvEmulatorTryMmioEmulation)
#define WHV_DECL(n) static __typeof__(n) *p_##n;
WHV_PLAT_FNS(WHV_DECL)
WHV_EMU_FNS(WHV_DECL)
#undef WHV_DECL
static HRESULT (WINAPI *p_ctr)(WHV_PARTITION_HANDLE, UINT32, WHV_PROCESSOR_COUNTER_SET, VOID *, UINT32, UINT32 *);
static HRESULT (WINAPI *p_delp)(WHV_PARTITION_HANDLE);   /* §whpx-umsr — a partition setup refused, made again */
static HRESULT (WINAPI *p_qdb)(WHV_PARTITION_HANDLE, WHV_GUEST_PHYSICAL_ADDRESS, UINT64, UINT64 *, UINT32);   /* §hyb-dirty */
/* §whpx-split — the hypervisor's local APIC (optional · 1903+) */
static HRESULT (WINAPI *p_gics2)(WHV_PARTITION_HANDLE, UINT32, VOID *, UINT32, UINT32 *);
static HRESULT (WINAPI *p_sics2)(WHV_PARTITION_HANDLE, UINT32, const VOID *, UINT32);
static HRESULT (WINAPI *p_reqint)(WHV_PARTITION_HANDLE, const WHV_INTERRUPT_CONTROL *, UINT32);
static void whpx_hook_all(void);   /* §r0-hostcall (below) */
/* TRUE = both DLLs and every function are there.  Once. */
static BOOLEAN whpx_load(void)
{
    static int st = -1;
    if (st >= 0) return st;
    st = 0;
    HMODULE hp = LoadLibraryExW(L"WinHvPlatform.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE he = hp ? LoadLibraryExW(L"WinHvEmulation.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32) : NULL;
    if (!hp || !he) return FALSE;
#define WHV_GET(m, n) if (!(p_##n = (__typeof__(p_##n))(void *)GetProcAddress(m, #n))) return FALSE;
#define WHV_GETP(n) WHV_GET(hp, n)
#define WHV_GETE(n) WHV_GET(he, n)
    WHV_PLAT_FNS(WHV_GETP)
    WHV_EMU_FNS(WHV_GETE)
#undef WHV_GETP
#undef WHV_GETE
#undef WHV_GET
    st = 1;
    p_ctr = (__typeof__(p_ctr))(void *)GetProcAddress(hp, "WHvGetVirtualProcessorCounters");   /* optional (1809+) — §hyb-meter */
    p_delp = (__typeof__(p_delp))(void *)GetProcAddress(hp, "WHvDeletePartition");
    p_qdb = (__typeof__(p_qdb))(void *)GetProcAddress(hp, "WHvQueryGpaRangeDirtyBitmap");     /* optional (1903+) — §hyb-dirty */
    p_gics2 = (__typeof__(p_gics2))(void *)GetProcAddress(hp, "WHvGetVirtualProcessorInterruptControllerState2");   /* §whpx-split */
    p_sics2 = (__typeof__(p_sics2))(void *)GetProcAddress(hp, "WHvSetVirtualProcessorInterruptControllerState2");
    p_reqint = (__typeof__(p_reqint))(void *)GetProcAddress(hp, "WHvRequestInterrupt");
    whpx_hook_all();
    return TRUE;
}
/* ★§r0-hostcall (12-21) — a WHv call from JIT code inside the ring-0 VM goes out to the host (26H2's WinHvPlatform
 *   makes some as a user-mode hypercall that only works outside · host/win/ring0_win.c).  Every pointer above becomes a
 *   wrapper: outside the VM it is the call it was (one CS read more). */
extern int r0_win_inside(void);
extern uint64_t r0_hostcall(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
typedef uint64_t (*whv_any6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
#define WHV_WRAP(n) static uint64_t r_##n; \
    static uint64_t w_##n(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) \
    { return r0_win_inside() ? r0_hostcall(r_##n, a, b, c, d, e, f) : ((whv_any6)(uintptr_t)r_##n)(a, b, c, d, e, f); }
#define WHV_HOOK(n) if (p_##n) { r_##n = (uint64_t)(uintptr_t)(void *)p_##n; p_##n = (__typeof__(p_##n))(void *)w_##n; }
#define WHV_WRAP_PLAT(n) WHV_WRAP(n)
WHV_PLAT_FNS(WHV_WRAP_PLAT)
WHV_WRAP(ctr) WHV_WRAP(qdb) WHV_WRAP(gics2) WHV_WRAP(sics2) WHV_WRAP(reqint) WHV_WRAP(delp)
static void whpx_hook_all(void)
{
    WHV_PLAT_FNS(WHV_HOOK)
    WHV_HOOK(ctr) WHV_HOOK(qdb) WHV_HOOK(gics2) WHV_HOOK(sics2) WHV_HOOK(reqint) WHV_HOOK(delp)
}
/* every call below goes through the loaded pointers (after whpx_load, which needs the real names above) */
#define WHvGetCapability                 p_WHvGetCapability
#define WHvCreatePartition               p_WHvCreatePartition
#define WHvSetupPartition                p_WHvSetupPartition
#define WHvSetPartitionProperty          p_WHvSetPartitionProperty
#define WHvMapGpaRange                   p_WHvMapGpaRange
#define WHvUnmapGpaRange                 p_WHvUnmapGpaRange
#define WHvTranslateGva                  p_WHvTranslateGva
#define WHvCreateVirtualProcessor        p_WHvCreateVirtualProcessor
#define WHvRunVirtualProcessor           p_WHvRunVirtualProcessor
#define WHvCancelRunVirtualProcessor     p_WHvCancelRunVirtualProcessor
#define WHvGetVirtualProcessorRegisters  p_WHvGetVirtualProcessorRegisters
#define WHvSetVirtualProcessorRegisters  p_WHvSetVirtualProcessorRegisters
#define WHvEmulatorCreateEmulator        p_WHvEmulatorCreateEmulator
#define WHvEmulatorTryMmioEmulation      p_WHvEmulatorTryMmioEmulation
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cpuid.h>
#include "guest/irq/lapic.h"   /* A2 — CPUID.1:EDX.APIC follows the base MSR */

#include "vm.h"
#include "kvm.h"
#include "guest/a20.h"
#include "guest/command.h"
#include "guest/mmio.h"
#include "guest/smm.h"
#include "guest/cpu/x86/msr_emu.h"
#include "guest/cpu/x86/simd_mmio.h"   /* §simd-mmio (kvm.c's peer) */
#include "guest/cpu/x86/cpu_clock.h"
#include "guest/cpu/x86/cpu_mode.h"
#include "tools/serial.h"
#include "tools/tsc.h"
#include "tools/hyb_meter.h"           /* §hyb-meter */
#include "guest/machine.h"              /* §whpx-split — has_lapic */
#include "guest/irq/apic_bus.h"         /* §whpx-split — who holds the local APIC */
#include "guest/irq/ioapic.h"           /* §whpx-split — ioapic_eoi from the ApicEoi exit */
#include "config/setup_cfg.h"           /* §whpx-split — Setup ▶ Engine ▶ Hypervisor APIC (hv_apic) */
#include "guest/ioport.h"               /* §whpx-fuse — ioport_dispatch */
#include "guest/cpu/x86/cpu_mode.h"     /* §whpx-split — vcpu_cpu */

/* kvm.o's variables the rest of the VMM reads (vcpu.c · run.c) */
UINT64 g_kvm_tlb_cross;
volatile int g_preempt_consumed;
UINT64 g_vm_step_n;
UINT64 g_vm_step_unbounded_n;

static WHV_PARTITION_HANDLE g_part;
static BOOLEAN g_r0_slot;              /* §r0-share — VP 1 of g_part is the ring-0 runtime's */
/* §r0-share — the partition the ring-0 runtime VM (host/win/ring0_win.c) uses as VP *vp, or NULL (no guest partition /
 * JIT_RING0=0): then it stands up a partition of its own. */
WHV_PARTITION_HANDLE whpx_r0_partition(UINT32 *vp)
{
    if (!g_part || !g_r0_slot) return NULL;
    *vp = 1;
    return g_part;
}
static WHV_EMULATOR_HANDLE  g_emu;
static volatile LONG        g_in_run;        /* the vCPU is inside WHvRunVirtualProcessor */
static volatile LONG        g_kick;          /* a kick arrived — the next entry returns Canceled (KVM: signal pending) */
static BOOLEAN              g_dead;

static void whpx_fail(const char *what, HRESULT hr)
{
    if (g_dead) return;
    fprintf(stderr, "[whpx] %s failed: hr=0x%08lx\n", what, (unsigned long)hr);
    serial_printf("[whpx] %a failed: hr=%x\n", (UINT64)(UINTN)what, (UINT64)(UINT32)hr);
}

/* ================================================================== */
/* Register cache — one WHvGet after every exit, one WHvSet before an entry that follows a change */
/* ================================================================== */
enum {
    R_RAX, R_RCX, R_RDX, R_RBX, R_RSP, R_RBP, R_RSI, R_RDI,
    R_RIP, R_RFL,
    R_ES, R_CS, R_SS, R_DS, R_FS, R_GS, R_LDTR, R_TR, R_IDTR, R_GDTR,
    R_CR0, R_CR2, R_CR3, R_CR4, R_EFER,
    R_DR0, R_DR1, R_DR2, R_DR3, R_DR6, R_DR7,
    R_ISTATE, R_PEND, R_DELIV,
    R_N
};
static const WHV_REGISTER_NAME g_rn[R_N] = {
    WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
    WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
    WHvX64RegisterRip, WHvX64RegisterRflags,
    WHvX64RegisterEs, WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs, WHvX64RegisterFs, WHvX64RegisterGs,
    WHvX64RegisterLdtr, WHvX64RegisterTr, WHvX64RegisterIdtr, WHvX64RegisterGdtr,
    WHvX64RegisterCr0, WHvX64RegisterCr2, WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer,
    WHvX64RegisterDr0, WHvX64RegisterDr1, WHvX64RegisterDr2, WHvX64RegisterDr3, WHvX64RegisterDr6, WHvX64RegisterDr7,
    WHvRegisterInterruptState, WHvRegisterPendingInterruption, WHvX64RegisterDeliverabilityNotifications,
};

/* pending completion (KVM's «finish this exit on the next KVM_RUN») */
enum { WXC_NONE = 0, WXC_IO, WXC_MMIO };
#define IOBUF 4096u
typedef struct { UINT64 gpa; UINT8 size, wr; UINT64 val; } mmacc_t;

typedef struct {
    WHV_REGISTER_VALUE r[R_N];
    WHV_REGISTER_VALUE snap[R_N];    /* §whpx-regs — what the hypervisor holds (last fetched / sent) */
    UINT64   valid;                  /* bit per R_*: r[] holds the current value */
    BOOLEAN  dirty;
    vcpu_t  *pub;
    UINT64   dr_seen[4];
    WHV_RUN_VP_EXIT_CONTEXT ex;      /* the last exit */
    vm_exit_t reason;                /* what we surface for it */
    UINT8 __attribute__((aligned(16))) fxsave[512];
    vm_event_t pend_event;
    vm_vintr_t pend_vintr;
    /* completion */
    int      pc;
    UINT16   io_port; BOOLEAN io_in, io_str, io_rep; UINT8 io_size, io_len, io_asz; int io_seg; UINT32 io_count;
    UINT8    io_buf[IOBUF];
    WHV_VP_EXIT_CONTEXT       mm_vp;  /* the MMIO instruction, kept for the replay */
    WHV_MEMORY_ACCESS_CONTEXT mm_ctx;
    mmacc_t  mm_done[8]; UINT32 mm_ndone;
    mmacc_t  mm_pend;   BOOLEAN mm_has_pend;
    WHV_REGISTER_VALUE mm_pend0, mm_deliv0;   /* PendingInterruption · notifications as at the exit (the emulator sees these) */
    /* MSR exit */
    UINT32   msr_idx; BOOLEAN msr_wr; UINT64 msr_val; UINT8 msr_len;
} wv_t;
static inline wv_t *WV(vcpu_t *v) { return (wv_t *)v->backend; }
#define RV(k, i) ((k)->r[i].Reg64)

/* ★§whpx-regs — measured 2026-11-26 (WHPX_REGBENCH): most registers cost ~0.05 µs to get/set (WHPX keeps a user-mode
 *   copy), but LDTR · TR · IDTR · GDTR · CR2 · DR0-3 · DR6 · DeliverabilityNotifications cost ~5 µs EACH (a hypercall) —
 *   the whole 34 were ~12 µs a call, and every exit did a get and a set: half of all exit time in DOOM2 (WHPX_PROF).
 *   So an exit fetches the cheap set only; the slow set is fetched when something touches it (ensure_slow — one call
 *   for all of them), and a push sends only the registers that differ from what was last fetched / sent (snap).
 *   DeliverabilityNotifications is ours (only we write it; the hypervisor clears the interrupt request on its window
 *   exit, which classify mirrors) — fetched once at creation, never again. */
#define SLOW_MASK ((1ull << R_LDTR) | (1ull << R_TR) | (1ull << R_IDTR) | (1ull << R_GDTR) | (1ull << R_CR2) | \
                   (1ull << R_DR0) | (1ull << R_DR1) | (1ull << R_DR2) | (1ull << R_DR3) | (1ull << R_DR6))
#define OURS_MASK (1ull << R_DELIV)
static WHV_REGISTER_NAME g_fast_n[R_N], g_slow_n[R_N];
static int g_fast_i[R_N], g_slow_i[R_N], g_nfast, g_nslow;
static void regsets_init(void)
{
    g_nfast = g_nslow = 0;
    for (int i = 0; i < R_N; i++) {
        if ((1ull << i) & OURS_MASK) continue;
        if ((1ull << i) & SLOW_MASK) { g_slow_n[g_nslow] = g_rn[i]; g_slow_i[g_nslow++] = i; }
        else                          { g_fast_n[g_nfast] = g_rn[i]; g_fast_i[g_nfast++] = i; }
    }
}
/* DR0-3 ↔ the vcpu_t.dr[] shadow (the JIT's MOV DRn): whoever changed since the last sync wins (kvm_dbg_fresh's rule) */
static void dr_merge(wv_t *k)
{
    for (int i = 0; i < 4; i++) {
        if (k->pub->dr[i] != k->dr_seen[i]) RV(k, R_DR0 + i) = k->pub->dr[i];
        else k->pub->dr[i] = RV(k, R_DR0 + i);
        k->dr_seen[i] = k->pub->dr[i];
    }
}
static void ensure_slow(wv_t *k)
{
    if (g_dead || (k->valid & SLOW_MASK) == SLOW_MASK) return;
    WHV_REGISTER_VALUE x[R_N];
    HRESULT hr = WHvGetVirtualProcessorRegisters(g_part, 0, g_slow_n, (UINT32)g_nslow, x);
    if (FAILED(hr)) { whpx_fail("WHvGetVirtualProcessorRegisters(slow)", hr); g_dead = TRUE; return; }
    for (int j = 0; j < g_nslow; j++) { k->r[g_slow_i[j]] = x[j]; k->snap[g_slow_i[j]] = x[j]; }
    k->valid |= SLOW_MASK;
    dr_merge(k);
}
static void wv_pull(wv_t *k)
{
    if (g_dead) return;
    WHV_REGISTER_VALUE x[R_N];
    HRESULT hr = WHvGetVirtualProcessorRegisters(g_part, 0, g_fast_n, (UINT32)g_nfast, x);
    if (FAILED(hr)) { whpx_fail("WHvGetVirtualProcessorRegisters", hr); g_dead = TRUE; return; }
    for (int j = 0; j < g_nfast; j++) { k->r[g_fast_i[j]] = x[j]; k->snap[g_fast_i[j]] = x[j]; }
    k->valid = (k->valid & OURS_MASK) | ~(SLOW_MASK | OURS_MASK);   /* the guest ran: the slow ones may have moved */
    {   /* WHPX_CRLOG=1 — CR0/CR3/CR4/EFER as the guest left them, when they change (diagnosis) */
        static int on = -1; static UINT64 c0, c3, c4, ef; static UINT32 n;
        if (on < 0) { const char *e = getenv("WHPX_CRLOG"); on = e && e[0] == '1'; }
        if (on && (RV(k, R_CR0) != c0 || RV(k, R_CR3) != c3 || RV(k, R_CR4) != c4 || RV(k, R_EFER) != ef) && ((RV(k, R_CR0) | c0) & 0x80010000ull) && n++ < 4000)
            serial_printf("[crlog] pull %x:%lx cr0 %lx cr3 %lx cr4 %lx efer %lx\n", (UINT64)k->r[R_CS].Segment.Selector, RV(k, R_RIP),
                          RV(k, R_CR0), RV(k, R_CR3), RV(k, R_CR4), RV(k, R_EFER));
        c0 = RV(k, R_CR0); c3 = RV(k, R_CR3); c4 = RV(k, R_CR4); ef = RV(k, R_EFER);
    }
    k->dirty = FALSE;
}
static int g_pf_regs_on; static UINT64 g_pf_reg[R_N], g_pf_sets;   /* WHPX_PROF=1 — which registers each entry writes */
static int g_deliver_track_vec;   /* below (Interrupts) */
static void wv_push(wv_t *k)
{
    if (g_dead) return;
    /* ★an ExtInt pending while IF=0 is a state the hypervisor refuses (HV_STATUS_INVALID_VP_STATE 0xC0350015 — the VM died
     *   at a Hybrid JIT → HV switch, 11-27: a stale IRQ left queued by a JIT-stint leaf step, RIP at the guest's INT 8 entry
     *   with IF=0 after the JIT had delivered it itself).  It is not lost by dropping it: the deferred ACK keeps it in the
     *   PIC's IRR until delivery is confirmed (or the JIT already delivered it) — ask for the window instead. */
    {   WHV_X64_PENDING_INTERRUPTION_REGISTER *p = &k->r[R_PEND].PendingInterruption;
        if (p->InterruptionPending && p->InterruptionType == WHvX64PendingInterrupt && !(RV(k, R_RFL) & 0x200)) {
            static UINT32 said;
            if (said++ < 8)
                serial_printf("[whpx] ExtInt %x pending with IF=0 at %x:%lx — dropped (the PIC still has it) · window asked\n",
                              (UINT64)p->InterruptionVector, (UINT64)k->r[R_CS].Segment.Selector, (UINT64)RV(k, R_RIP));
            p->AsUINT64 = 0;
            g_deliver_track_vec = -1;
            k->r[R_DELIV].DeliverabilityNotifications.InterruptNotification = 1;
        }
    }
    for (int i = 0; i < 4; i++)                          /* the JIT wrote a DR0-3 shadow: it goes in */
        if (k->pub->dr[i] != k->dr_seen[i]) { ensure_slow(k); break; }
    WHV_REGISTER_NAME n[R_N]; WHV_REGISTER_VALUE x[R_N]; UINT32 c = 0;
    for (int i = 0; i < R_N; i++) {
        if (!(k->valid & (1ull << i))) continue;
        /* ★the interrupt-window request goes in on EVERY entry while we want it: the hypervisor drops it by itself, so
         *   «same as last sent» does not mean «still set there» — with the diff alone the window exit never came and the
         *   guest stopped taking IRQs (DOS under EMM386 stalled, 2026-11-26).  Costs one slow register only while an
         *   IRQ waits for the guest to become interruptible. */
        BOOLEAN must = (i == R_DELIV && k->r[i].DeliverabilityNotifications.InterruptNotification);
        if (!must && !memcmp(&k->r[i], &k->snap[i], sizeof k->r[i])) continue;
        n[c] = g_rn[i]; x[c] = k->r[i]; c++;
        if (i == R_CR0 || i == R_CR3 || i == R_CR4 || i == R_EFER) {   /* WHPX_CRLOG — we write a control register */
            const char *e = getenv("WHPX_CRLOG");
            if (e && e[0] == '1' && ((RV(k, i) | k->snap[i].Reg64) & 0x80010000ull)) serial_printf("[crlog] ★push reg %d = %lx (was %lx) at rip %lx\n", (INT64)i, RV(k, i), k->snap[i].Reg64, RV(k, R_RIP));
        }
        k->snap[i] = k->r[i];
    }
    k->dirty = FALSE;
    if (g_pf_regs_on) { g_pf_sets += c ? 1 : 0; for (UINT32 j = 0; j < c; j++) for (int i = 0; i < R_N; i++) if (g_rn[i] == n[j]) g_pf_reg[i]++; }
    if (!c) return;
    HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, 0, n, c, x);
    if (FAILED(hr)) {
        whpx_fail("WHvSetVirtualProcessorRegisters", hr);
        for (UINT32 j = 0; j < c; j++)                       /* what was refused — the next one is diagnosable from the log */
            serial_printf("[whpx]   set reg %x = %lx %lx\n", (UINT64)n[j], x[j].Reg128.Low64, x[j].Reg128.High64);
        g_dead = TRUE; return;
    }
}
/* the creation-time full fetch: everything, the slow and our own included */
static void wv_pull_all(wv_t *k)
{
    HRESULT hr = WHvGetVirtualProcessorRegisters(g_part, 0, g_rn, R_N, k->r);
    if (FAILED(hr)) { whpx_fail("WHvGetVirtualProcessorRegisters(all)", hr); g_dead = TRUE; return; }
    memcpy(k->snap, k->r, sizeof k->r);
    k->valid = ~0ull;
    for (int i = 0; i < 4; i++) k->dr_seen[i] = k->pub->dr[i] = RV(k, R_DR0 + i);
}
static void set_one(WHV_REGISTER_NAME n, UINT64 val)
{
    WHV_REGISTER_VALUE x; memset(&x, 0, sizeof x); x.Reg64 = val;
    HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, 0, &n, 1, &x);
    if (FAILED(hr)) whpx_fail("WHvSetVirtualProcessorRegisters(1)", hr);
}
static BOOLEAN get_one(WHV_REGISTER_NAME n, UINT64 *val)
{
    WHV_REGISTER_VALUE x; memset(&x, 0, sizeof x);
    if (FAILED(WHvGetVirtualProcessorRegisters(g_part, 0, &n, 1, &x))) return FALSE;
    *val = x.Reg64;
    return TRUE;
}

/* ── segments: WHV attributes = VMX access-rights layout (AVL 12 · L 13 · D 14 · G 15); ours = VMCB-compressed (8–11) ── */
static UINT16 attr_from_whv(UINT16 a) { return (UINT16)((a & 0xFFu) | ((a >> 4) & 0xF00u)); }
static UINT16 attr_to_whv(UINT16 a)   { return (UINT16)((a & 0xFFu) | ((a & 0xF00u) << 4)); }
static int seg_reg(int which)
{
    switch (which) {
    case VM_SEG_ES: return R_ES; case VM_SEG_CS: return R_CS; case VM_SEG_SS: return R_SS;
    case VM_SEG_DS: return R_DS; case VM_SEG_FS: return R_FS; case VM_SEG_GS: return R_GS;
    case VM_SEG_LDTR: return R_LDTR; case VM_SEG_TR: return R_TR;
    case VM_SEG_GDTR: return R_GDTR; case VM_SEG_IDTR: return R_IDTR;
    default: return -1;
    }
}

static UINT64 w_get_rax(vcpu_t *v)            { return RV(WV(v), R_RAX); }
static void   w_set_rax(vcpu_t *v, UINT64 x)  { RV(WV(v), R_RAX) = x; WV(v)->dirty = TRUE; }
static UINT64 w_get_rsp(vcpu_t *v)            { return RV(WV(v), R_RSP); }
static void   w_set_rsp(vcpu_t *v, UINT64 x)  { RV(WV(v), R_RSP) = x; WV(v)->dirty = TRUE; }
static UINT64 w_get_rip(vcpu_t *v)            { return RV(WV(v), R_RIP); }
static void   w_set_rip(vcpu_t *v, UINT64 x)  { RV(WV(v), R_RIP) = x; WV(v)->dirty = TRUE; }
static UINT64 w_get_rflags(vcpu_t *v)         { return RV(WV(v), R_RFL); }
static void   w_set_rflags(vcpu_t *v, UINT64 x) { RV(WV(v), R_RFL) = x; WV(v)->dirty = TRUE; }
static const int g_gpr_map[6] = { R_RBX, R_RCX, R_RDX, R_RSI, R_RDI, R_RBP };   /* VM_GPR_* order */
static UINT64 w_get_gpr(vcpu_t *v, int i)     { return (i >= 0 && i < 6) ? RV(WV(v), g_gpr_map[i]) : 0; }
static void   w_set_gpr(vcpu_t *v, int i, UINT64 x) { if (i >= 0 && i < 6) { RV(WV(v), g_gpr_map[i]) = x; WV(v)->dirty = TRUE; } }
static UINT64 w_get_cr0(vcpu_t *v)            { return RV(WV(v), R_CR0); }
static void   w_set_cr0(vcpu_t *v, UINT64 x)  { RV(WV(v), R_CR0) = x; WV(v)->dirty = TRUE; }
static UINT64 w_get_cr2(vcpu_t *v)            { ensure_slow(WV(v)); return RV(WV(v), R_CR2); }
static void   w_set_cr2(vcpu_t *v, UINT64 x)  { ensure_slow(WV(v)); RV(WV(v), R_CR2) = x; WV(v)->dirty = TRUE; }
static UINT64 w_get_cr3(vcpu_t *v)            { return RV(WV(v), R_CR3); }
static void   w_set_cr3(vcpu_t *v, UINT64 x)  { RV(WV(v), R_CR3) = x; WV(v)->dirty = TRUE; }
static UINT64 w_get_cr4(vcpu_t *v)            { return RV(WV(v), R_CR4); }
static void   w_set_cr4(vcpu_t *v, UINT64 x)  { RV(WV(v), R_CR4) = x; WV(v)->dirty = TRUE; }
static UINT64 w_get_fault_addr(vcpu_t *v)     { ensure_slow(WV(v)); return RV(WV(v), R_CR2); }
static UINT64 w_get_dr6(vcpu_t *v)            { ensure_slow(WV(v)); return RV(WV(v), R_DR6); }
static void   w_set_dr6(vcpu_t *v, UINT64 x)  { ensure_slow(WV(v)); RV(WV(v), R_DR6) = x; WV(v)->dirty = TRUE; }
static UINT64 w_get_dr7(vcpu_t *v)            { return RV(WV(v), R_DR7); }
static void   w_set_dr7(vcpu_t *v, UINT64 x)  { RV(WV(v), R_DR7) = x; WV(v)->dirty = TRUE; }
static void   w_sync_dr(vcpu_t *v)            { ensure_slow(WV(v)); dr_merge(WV(v)); }   /* §whpx-regs — DR0-3 are slow: on demand */

static vm_seg_t w_get_seg(vcpu_t *v, int which)
{
    wv_t *k = WV(v); vm_seg_t o = {0};
    int r = seg_reg(which);
    if (r < 0) return o;
    if ((1ull << r) & SLOW_MASK) ensure_slow(k);
    if (r == R_GDTR || r == R_IDTR) { o.base = k->r[r].Table.Base; o.limit = k->r[r].Table.Limit; return o; }
    const WHV_X64_SEGMENT_REGISTER *s = &k->r[r].Segment;
    o.selector = s->Selector; o.base = s->Base; o.limit = s->Limit;
    o.attrib = s->Present ? attr_from_whv(s->Attributes) : 0;   /* KVM's unusable → 0 */
    return o;
}
static void w_set_seg(vcpu_t *v, int which, vm_seg_t seg)
{
    wv_t *k = WV(v);
    int r = seg_reg(which);
    if (r < 0) return;
    if ((1ull << r) & SLOW_MASK) ensure_slow(k);
    if (r == R_GDTR || r == R_IDTR) {
        memset(&k->r[r], 0, sizeof k->r[r]);
        k->r[r].Table.Base = seg.base; k->r[r].Table.Limit = (UINT16)seg.limit;
    } else {
        WHV_X64_SEGMENT_REGISTER *s = &k->r[r].Segment;
        s->Selector = seg.selector; s->Base = seg.base; s->Limit = seg.limit;
        s->Attributes = attr_to_whv(seg.attrib);
    }
    k->dirty = TRUE;
}
static UINT8 w_get_cpl(vcpu_t *v) { return (UINT8)WV(v)->r[R_SS].Segment.DescriptorPrivilegeLevel; }
static void  w_set_cpl(vcpu_t *v, UINT8 cpl)
{
    wv_t *k = WV(v);
    k->r[R_CS].Segment.DescriptorPrivilegeLevel = cpl & 3;
    k->r[R_SS].Segment.DescriptorPrivilegeLevel = cpl & 3;
    k->dirty = TRUE;
}
static BOOLEAN w_get_int_shadow(vcpu_t *v) { return WV(v)->r[R_ISTATE].InterruptState.InterruptShadow != 0; }
static void    w_set_int_shadow(vcpu_t *v, BOOLEAN on) { WV(v)->r[R_ISTATE].InterruptState.InterruptShadow = on ? 1 : 0; WV(v)->dirty = TRUE; }
static void    w_clear_intr_state(vcpu_t *v) { w_set_int_shadow(v, FALSE); }

/* ================================================================== */
/* Guest physical memory = WHvMapGpaRange (kvm.c's page model, rebuilt as a diff before an entry)        */
/* ================================================================== */
enum { PG_TRAP = 0, PG_RO = 1, PG_RAM = 2 };
typedef struct { void *hva; UINT8 kind; } pg_t;
static pg_t   *g_pm;                  /* [0 .. g_managed) */
static UINT64  g_managed;
typedef struct { UINT64 gpa; void *hva; UINT8 kind; } hipg_t;
static hipg_t  g_hi[128];
static UINT32  g_hi_n;
static BOOLEAN g_map_dirty;
static UINT32  g_map_a20 = A20_MASK_OPEN;
#define PGSZ 0x1000ull
#define HMA_LO (0x100000ull / PGSZ)
#define HMA_HI (0x110000ull / PGSZ)

#define NREG VM_MAP_REGIONS
#define NHOLE 2u
/* ★Holes are page RANGES [lo, hi) (kvm.c §region-hole since 11-28 · Voodoo3 V3): the Voodoo3 driver puts its CMDFIFO —
 * 16 pages — inside the linear window, and stores there must reach the engine (hole-counting FIFO).  Single-page
 * holes (two) left the rest mapped: XP's driver waited forever on a busy status (black screen · HV_ONLY · 12-01). */
typedef struct { UINT64 lo, hi; } hole_t;            /* lo == hi = free entry */
typedef struct { BOOLEAN on; UINT64 gpa, size; void *hva; hole_t hole[NHOLE]; } region_t;
static region_t g_reg[NREG];
static UINT64 g_ro_gpa; static void *g_ro_hva;   /* §vd-status-ram (Voodoo) */

typedef struct { UINT64 gpa, size; void *hva; UINT32 flags; UINT8 vram; } map_t;   /* vram = a piece of an LFB region (§vbe-dirty) */
#define MAXMAP 256u
static map_t  g_have[MAXMAP]; static UINT32 g_have_n;

static UINT8 perm_kind(BOOLEAN r, BOOLEAN w) { return !r ? PG_TRAP : !w ? PG_RO : PG_RAM; }
static UINT8 perm_bits(BOOLEAN r, BOOLEAN w, BOOLEAN x)
{ return (UINT8)((r ? GUEST_PERM_R : 0) | (w ? GUEST_PERM_W : 0) | (x ? GUEST_PERM_X : 0)); }
static hipg_t *hi_entry(UINT64 gpa)
{
    for (UINT32 i = 0; i < g_hi_n; i++) if (g_hi[i].gpa == gpa) return &g_hi[i];
    if (g_hi_n >= sizeof g_hi / sizeof g_hi[0]) return NULL;
    g_hi[g_hi_n] = (hipg_t){ .gpa = gpa, .hva = NULL, .kind = PG_TRAP };
    return &g_hi[g_hi_n++];
}
static inline const pg_t *pg_eff(UINT64 pn, BOOLEAN a20_off)
{
    if (a20_off && pn >= HMA_LO && pn < HMA_HI) return &g_pm[pn - HMA_LO];
    return &g_pm[pn];
}
static void region_hole_note(UINT64 page, BOOLEAN present)   /* kvm.c kvm_region_hole_note_impl, the same rules */
{
    for (UINT32 r = 0; r < NREG; r++) {
        hole_t *h = g_reg[r].hole;
        for (UINT32 i = 0; i < NHOLE; i++) {
            if (h[i].lo == h[i].hi || page < h[i].lo || page >= h[i].hi) continue;
            if (!present) return;                              /* already a hole */
            g_map_dirty = TRUE;
            if (page == h[i].lo) h[i].lo += PGSZ;
            else if (page + PGSZ == h[i].hi) h[i].hi -= PGSZ;
            else {                                             /* a middle page: split */
                for (UINT32 j = 0; j < NHOLE; j++)
                    if (h[j].lo == h[j].hi) { h[j].lo = page + PGSZ; h[j].hi = h[i].hi; h[i].hi = page; return; }
                fprintf(stderr, "[whpx] ★region hole table full — page %llx stays a hole\n", (unsigned long long)page);
                return;
            }
            if (h[i].lo == h[i].hi) h[i].lo = h[i].hi = 0;
            return;
        }
    }
    if (present) return;
    /* Only pages of a region itself (mapped or not yet — kvm.c does not ask «on» either) */
    for (UINT32 r = 0; r < NREG; r++) {
        region_t *w = &g_reg[r];
        if (page < w->gpa || page >= w->gpa + w->size) continue;
        for (UINT32 i = 0; i < NHOLE; i++)                     /* next to a hole: grow it */
            if (w->hole[i].lo != w->hole[i].hi && (page == w->hole[i].hi || page + PGSZ == w->hole[i].lo)) {
                if (page == w->hole[i].hi) w->hole[i].hi += PGSZ; else w->hole[i].lo = page;
                g_map_dirty = TRUE;
                return;
            }
        for (UINT32 i = 0; i < NHOLE; i++)
            if (w->hole[i].lo == w->hole[i].hi) { w->hole[i].lo = page; w->hole[i].hi = page + PGSZ; g_map_dirty = TRUE; return; }
        fprintf(stderr, "[whpx] ★region hole table full — page %llx stays mapped\n", (unsigned long long)page);
        return;
    }
}

/* §hyb-hvt on WHPX (kvm.c's peer) — «would this access exit on the HV engine» per page, for the Hybrid decision: kept up to date
 * where the map changes, only while the meter runs (g_hyb_meter).  WHPX has no coalesced writes: g_hyb_hvc stays empty. */
static UINT8 *phys_ptr(UINT64 gpa, BOOLEAN wr);
static BOOLEAN whpx_hv_would_trap(UINT64 gpa, BOOLEAN wr) { return phys_ptr(gpa, wr) == NULL; }
static void w_hvt_page(UINT64 page)
{
    if (!g_hyb_meter) return;
    UINT64 pn = page / PGSZ;
    if (pn >= HYB_HVT_PAGES) return;
    for (int rw = 0; rw < 2; rw++) {
        UINT32 *w = &g_hyb_hvt[rw][pn >> 5], m = 1u << (pn & 31u);
        if (whpx_hv_would_trap(page, rw == 1)) *w |= m; else *w &= ~m;
    }
}
static void w_hvt_range(UINT64 gpa, UINT64 size)
{
    if (!g_hyb_meter || !size) return;
    for (UINT64 p = gpa & ~(PGSZ - 1); p < gpa + size; p += PGSZ) w_hvt_page(p);
}
static void w_hvt_rebuild(void)
{
    memset(g_hyb_hvt, 0xFF, sizeof g_hyb_hvt);
    memset(g_hyb_hvc, 0, sizeof g_hyb_hvc);
    UINT64 lo = g_managed < HYB_HVT_PAGES ? g_managed : HYB_HVT_PAGES;
    for (UINT64 pn = 0; pn < lo; pn++) w_hvt_page(pn * PGSZ);
    for (UINT32 r = 0; r < NREG; r++) if (g_reg[r].on) w_hvt_range(g_reg[r].gpa, g_reg[r].size);
    for (UINT32 i = 0; i < g_hi_n; i++) w_hvt_page(g_hi[i].gpa);
    serial_printf("[hyb-hvt] HV 트랩 비트맵 다시 만듦 (WHPX · RAM 창 %lu 페이지)\n", lo);
}
BOOLEAN kvm_coalesced_pio_port(UINT16 p) { (void)p; return FALSE; }
BOOLEAN kvm_coalesced_pending(void) { return FALSE; }   /* §vd-coalesce */
BOOLEAN kvm_coalesced_ide(void) { return FALSE; }   /* §ide-coalesce — no ring here (rep OUTSW is §whpx-strio-batch) */
UINT64  kvm_coalesced_count(void) { return 0; }   /* §cexit-meas — no coalesced ring on WHPX */   /* §hv-coalesce: WHPX has none */
/* §hyb-meter — the guest's own time on VP 0 (100 ns): run time − hypervisor time.  FALSE = no counters (pre-1809). */
BOOLEAN whpx_guest_time(UINT64 *guest_100ns)
{
    /* ★never from inside the ring-0 runtime VM (VP 1 · §r0-share): a WHPX call made there never came back (11-27 — the
     *   Hybrid tick is a BSP timer, run by the JIT inside the VM; VP 1 spun at one RIP in WinHvPlatform.dll, the boot froze
     *   in SeaBIOS's PCI init).  On the JIT the guest VP does not run anyway: nothing to read. */
    extern volatile int g_r0_in;
    if (g_r0_in) return FALSE;
    WHV_PROCESSOR_RUNTIME_COUNTERS rc; UINT32 w;
    if (!p_ctr || !g_part || FAILED(p_ctr(g_part, 0, WHvProcessorCounterSetRuntime, &rc, sizeof rc, &w))) return FALSE;
    *guest_100ns = rc.TotalRuntime100ns > rc.HypervisorRuntime100ns ? rc.TotalRuntime100ns - rc.HypervisorRuntime100ns : 0;
    return TRUE;
}

static void w_set_page_perm(vcpu_t *v, UINT64 gpa, BOOLEAN rd, BOOLEAN wr, BOOLEAN ex)
{
    (void)v;
    UINT8 kind = perm_kind(rd, wr);
    UINT64 pg = gpa & ~(PGSZ - 1), pn = gpa / PGSZ;
    if (pn < g_guest_num_pages && guest_pages_perm) guest_pages_perm[pn] = perm_bits(rd, wr, ex);
    if (pn >= g_managed) {
        region_hole_note(pg, rd || wr);
        hipg_t *e = hi_entry(pg);
        if (e && e->hva && e->kind != kind) { e->kind = kind; g_map_dirty = TRUE; }
        guest_himap_note_perm(gpa, rd, wr, ex);
        w_hvt_page(pg);
        return;
    }
    if (g_pm[pn].kind != kind) { g_pm[pn].kind = kind; g_map_dirty = TRUE; }
    w_hvt_page(pg);
}
static void w_remap_page(vcpu_t *v, UINT64 gpa, UINT64 hpa, BOOLEAN rd, BOOLEAN wr, BOOLEAN ex)
{
    (void)v;
    UINT8 kind = perm_kind(rd, wr);
    void *hva = (void *)(UINTN)hpa;
    UINT64 pn = gpa / PGSZ;
    if (pn < g_guest_num_pages) {
        if (guest_pages)      guest_pages[pn] = (UINT8 *)(UINTN)(hpa & ~0xFFFull);
        if (guest_pages_perm) guest_pages_perm[pn] = perm_bits(rd, wr, ex);
    }
    if (pn >= g_managed) {
        hipg_t *e = hi_entry(gpa & ~(PGSZ - 1));
        if (e && (e->kind != kind || e->hva != hva)) { e->kind = kind; e->hva = hva; g_map_dirty = TRUE; }
        guest_himap_note(gpa, hpa, perm_bits(rd, wr, ex));
        guest_himap_note_perm(gpa, rd, wr, ex);
        w_hvt_page(gpa & ~(PGSZ - 1));
        return;
    }
    if (g_pm[pn].kind != kind || g_pm[pn].hva != hva) { g_pm[pn].kind = kind; g_pm[pn].hva = hva; g_map_dirty = TRUE; }
    w_hvt_page(gpa & ~(PGSZ - 1));
}
static void w_map_region(vcpu_t *v, UINT32 idx, UINT64 gpa, UINT64 hva, UINT64 size, BOOLEAN en)
{
    (void)v;
    if (idx >= NREG) return;
    region_t *w = &g_reg[idx];
    const UINT64 og = w->gpa, os = w->on ? w->size : 0;
    if (en) { w->on = TRUE; w->gpa = gpa; w->size = size; w->hva = (void *)(UINTN)hva; }
    else w->on = FALSE;
    g_map_dirty = TRUE;
    w_hvt_range(og, os);                               /* §hyb-hvt — the old place and the new */
    if (en) w_hvt_range(gpa, size);
}
void kvm_backend_coalesce_zone(UINT64 gpa, UINT32 size, BOOLEAN on) { (void)gpa; (void)size; (void)on; }   /* no ring here */
BOOLEAN kvm_backend_ioeventfd(UINT64 gpa, UINT32 val, int fd, BOOLEAN on) { (void)gpa; (void)val; (void)fd; (void)on; return FALSE; }   /* §bell-ioev: KVM only */
/* §whpx-ramfifo — no ring here, so the Voodoo3 CMDFIFO stays RAM (OSA_RAMFIFO=0 = the carve: an exit per store) */
BOOLEAN kvm_backend_ram_cmdfifo(void)
{
    const char *e = getenv("OSA_RAMFIFO");
    return g_part != NULL && !(e && e[0] == '0');
}
void kvm_backend_ro_page(UINT64 gpa, void *hva)
{
    __atomic_store_n(&g_ro_hva, hva, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ro_gpa, hva ? gpa : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_map_dirty, TRUE, __ATOMIC_RELEASE);
}

/* ══ §hyb-dirty on WHPX (kvm.c's peer) — RAM mapped with TrackDirtyPages; WHvQueryGpaRangeDirtyBitmap = KVM_GET_DIRTY_LOG
 *   (measured 11-27: the guest's writes only · the query clears).  A page is told by its backing — the offset in guest RAM,
 *   so the A20 view (the HMA mapped onto low pages) comes out as the page really written. ══ */
extern UINT8 *guest_mem_base;
static BOOLEAN g_dl_on;
static volatile BOOLEAN g_dl_ran;                              /* the guest VP ran since the last stage (kvm_backend_dirty_stage) */
static UINT64 *g_dl_pend; static UINT64 g_dl_pend_pages;      /* harvested from ranges being unmapped */
static UINT64 *g_dl_bm;   static UINT64 g_dl_cap;
static UINT64 *g_dl_hi; static UINT32 g_dl_hi_n, g_dl_hi_cap;   /* pending pages above the managed range (by GPA) */
static UINT64 g_dl_qcalls, g_dl_qpages;                       /* §dl-split — WHvQueryGpaRangeDirtyBitmap calls · pages covered */
/* ★§dl-gapstat — DL_GAP_STATS=1 (계측 · 동작은 안 바꿈): ① WHvQueryGpaRangeDirtyBitmap 한 번의 시간을 범위 크기별로 (이 호스트의
 *   비용 모형) ② 준비마다 관심 쪽을 다른 묶음 간격 (GS_GAP) 으로 묶었다면의 호출 수 · 조회 범위 (§dl-interest 의 DL_GAP_PAGES 를 고를 재료).
 *   10 s 마다 [dl-gap] 줄. */
static int g_gs = -1;
static inline BOOLEAN gs_on(void) { if (g_gs < 0) { const char *e = getenv("DL_GAP_STATS"); g_gs = e && *e == '1'; } return g_gs == 1; }
#define GS_NB 7
static const UINT64 GS_CALL_EDGE[GS_NB - 1] = { 1, 8, 64, 512, 4096, 32768 };   /* 쪽 ≤ edge */
static UINT64 g_gs_cn[GS_NB], g_gs_ct[GS_NB], g_gs_cp[GS_NB];
#define GS_NG 9
static const UINT32 GS_GAP[GS_NG] = { 0, 4, 16, 32, 64, 128, 256, 1024, 8192 };
static UINT64 g_gs_gc[GS_NG], g_gs_gp[GS_NG], g_gs_int, g_gs_st, g_gs_t0;
static UINT32 *g_gs_idx; static UINT64 g_gs_cap, g_gs_n;
static void gs_call(UINT64 np, UINT64 tsc)
{
    int b = 0; while (b < GS_NB - 1 && np > GS_CALL_EDGE[b]) b++;
    g_gs_cn[b]++; g_gs_ct[b] += tsc; g_gs_cp[b] += np;
}
static void gs_report(void)
{
    UINT64 now = tsc_rdtsc();
    if (!g_gs_t0) g_gs_t0 = now;
    if (tsc_to_us(now - g_gs_t0) < 10000000u || !g_gs_st) return;
    g_gs_t0 = now;
    char b1[512], b2[512]; int o = 0; b1[0] = b2[0] = 0;
    for (int i = 0; i < GS_NB; i++) if (g_gs_cn[i])
        o += snprintf(b1 + o, sizeof b1 - (size_t)o, " · %s%llu쪽 %llu번 %lluns/번 %llu쪽/번", i < GS_NB - 1 ? "≤" : ">",
                      (unsigned long long)GS_CALL_EDGE[i < GS_NB - 1 ? i : GS_NB - 2],
                      (unsigned long long)g_gs_cn[i], (unsigned long long)(tsc_to_us(g_gs_ct[i] * 1000u) / g_gs_cn[i]) , (unsigned long long)(g_gs_cp[i] / g_gs_cn[i]));
    o = 0;
    for (int i = 0; i < GS_NG; i++)
        o += snprintf(b2 + o, sizeof b2 - (size_t)o, " · 간격%u: %llu호출 %llu쪽", GS_GAP[i],
                      (unsigned long long)(g_gs_gc[i] / g_gs_st), (unsigned long long)(g_gs_gp[i] / g_gs_st));
    serial_printf("[dl-gap] 준비 %lu 번 · 관심 쪽 %lu/번 | WHPX 조회 한 번 (범위 크기별)%a\n", g_gs_st, g_gs_int / g_gs_st, b1);
    serial_printf("[dl-gap]   묶음 간격별 (준비 한 번당)%a\n", b2);
    memset(g_gs_cn, 0, sizeof g_gs_cn); memset(g_gs_ct, 0, sizeof g_gs_ct); memset(g_gs_cp, 0, sizeof g_gs_cp);
    memset(g_gs_gc, 0, sizeof g_gs_gc); memset(g_gs_gp, 0, sizeof g_gs_gp); g_gs_int = 0; g_gs_st = 0;
}
static void gs_sim(const UINT32 *idx, UINT64 n)
{
    g_gs_int += n;
    for (int g = 0; g < GS_NG; g++) {
        UINT64 calls = 0, pages = 0, lo = 0, hi = 0; BOOLEAN have = FALSE;
        for (UINT64 k = 0; k < n; k++) {
            const UINT64 i = idx[k];
            if (have && i <= hi + GS_GAP[g]) hi = i + 1;
            else { if (have) { calls++; pages += hi - lo; } lo = i; hi = i + 1; have = TRUE; }
        }
        if (have) { calls++; pages += hi - lo; }
        g_gs_gc[g] += calls; g_gs_gp[g] += pages;
    }
}
static void dl_page(UINT64 rp, void (*cb)(UINT64, void *), void *arg)
{
    if (rp >= g_managed) {                                     /* a high GPA (§dl-backing) — kept by address, not in the bitmap */
        if (rp >= (1ull << 32) / PGSZ) return;
        if (cb) { cb(rp * PGSZ, arg); return; }
        if (g_dl_hi_n == g_dl_hi_cap) {
            UINT32 nc = g_dl_hi_cap ? g_dl_hi_cap * 2 : 64; UINT64 *nb = (UINT64 *)realloc(g_dl_hi, nc * 8);
            if (!nb) return; g_dl_hi = nb; g_dl_hi_cap = nc;
        }
        g_dl_hi[g_dl_hi_n++] = rp;
        return;
    }
    if (cb) { cb(rp * PGSZ, arg); return; }
    if (!g_dl_pend) { g_dl_pend_pages = g_managed; g_dl_pend = (UINT64 *)calloc((g_dl_pend_pages + 63) / 64, 8); if (!g_dl_pend) return; }
    if (rp < g_dl_pend_pages) g_dl_pend[rp / 64] |= 1ull << (rp % 64);
}
/* pages [p0, p0 + np) of mapping m (the whole of it: dl_harvest) */
static UINT64 dl_harvest_part(const map_t *m, UINT64 p0, UINT64 np, void (*cb)(UINT64, void *), void *arg)
{
    if (!p_qdb || !(m->flags & WHvMapGpaRangeFlagTrackDirtyPages) || !guest_mem_base || !np) return 0;
    UINT64 words = (np + 63) / 64;
    if (words > g_dl_cap) { UINT64 *nb = (UINT64 *)realloc(g_dl_bm, words * 8); if (!nb) return 0; g_dl_bm = nb; g_dl_cap = words; }
    memset(g_dl_bm, 0, words * 8);
    g_dl_qcalls++; g_dl_qpages += np;                         /* §dl-split */
    const UINT64 qt0_ = gs_on() ? tsc_rdtsc() : 0;
    if (FAILED(p_qdb(g_part, m->gpa + p0 * PGSZ, np * PGSZ, g_dl_bm, (UINT32)(words * 8)))) return 0;
    if (qt0_) gs_call(np, tsc_rdtsc() - qt0_);
    UINT64 n = 0;
    for (UINT64 i = 0; i < words; i++)
        for (UINT64 b = g_dl_bm[i]; b; b &= b - 1) {
            UINT64 idx = p0 + i * 64 + (UINT64)__builtin_ctzll(b);
            INT64 off = (INT64)((UINT8 *)m->hva - guest_mem_base) + (INT64)(idx * PGSZ);
            /* ★§dl-backing — a page backed OUTSIDE guest RAM (the chipset's shadow DRAM at C0000–FFFFF · a ROM BAR · a VRAM
             *   bank · a high page) has no RAM offset: it is told by the GPA it is mapped at.  Before (11-27), such pages were
             *   dropped — an HV write to shadow BIOS / option ROM RAM never reached the JIT's code cache. */
            if (off >= 0 && (UINT64)off < g_managed * PGSZ) dl_page((UINT64)off / PGSZ, cb, arg);
            else {
                static UINT32 said;
                if (said < 4) { said++; fprintf(stderr, "[hyb-dirty] §dl-backing: page outside guest RAM written by HV — GPA %llx (told by GPA)\n",
                                                (unsigned long long)(m->gpa + idx * PGSZ)); }
                dl_page((m->gpa + idx * PGSZ) / PGSZ, cb, arg);
            }
            n++;
        }
    return n;
}
static UINT64 dl_harvest(const map_t *m, void (*cb)(UINT64, void *), void *arg)
{ return dl_harvest_part(m, 0, m->size / PGSZ, cb, arg); }

/* ★§dl-interest — the query's cost follows the range, not what it finds: ~12 µs per MB + ~5 µs a call (XP · 512 MB of RAM
 *   in one mapping = 6–11 ms a switch · 30–50 % of HYBRID's wall time on the 12-01 measure).  The JIT only acts on a dirty
 *   page that holds blocks (§smc-guard) or a watched PD/PT (§ptw) or PTE frame (§pte-watch) — `dc_note_write`'s three
 *   bitmaps — so a big mapping is queried over those pages' runs only.  The rest keep their dirty bits (a query clears
 *   only what it covers), so a page that gains blocks later still reports an HV write made before — at worst one
 *   invalidation too many (and §smc-guard keeps a block whose bytes did not change).  Unmapping still harvests whole
 *   (apply_maps), and before the §smc-guard ledger exists everything is read (the note is then a full flush). */
extern UINT8 g_sg_rec; extern UINT8 *g_sg_protbits; extern UINT32 g_sg_prot_npg;
extern UINT8 *g_ptw_bits; extern UINT8 *g_pte_framebits; extern UINT32 g_dc_maxline;
static inline BOOLEAN dl_interest(UINT64 rp)
{
    const UINT64 nf = g_dc_maxline >> 5;
    if (g_sg_protbits && rp < g_sg_prot_npg && ((g_sg_protbits[rp >> 3] >> (rp & 7)) & 1u)) return TRUE;
    if (rp < nf && g_ptw_bits && ((g_ptw_bits[rp >> 3] >> (rp & 7)) & 1u)) return TRUE;
    if (rp < nf && g_pte_framebits && ((g_pte_framebits[rp >> 3] >> (rp & 7)) & 1u)) return TRUE;
    return FALSE;
}
#define DL_SMALL_PAGES 256u      /* ≤ 1 MB: whole (a few µs) */
#define DL_GAP_PAGES   128u      /* closer runs are one call: 128 pages ≈ the call's own ~5 µs */
static UINT64 dl_stage_map(const map_t *m)
{
    const UINT64 np = m->size / PGSZ;
    const INT64 off = (INT64)((UINT8 *)m->hva - guest_mem_base);
    if (np <= DL_SMALL_PAGES || !g_sg_rec || !g_sg_protbits || off < 0 || (UINT64)off % PGSZ ||
        (UINT64)off / PGSZ + np > g_managed)
        return dl_harvest(m, NULL, NULL);
    const UINT64 rp0 = (UINT64)off / PGSZ;
    g_gs_n = 0;
    UINT64 n = 0, run_lo = 0, run_hi = 0;                     /* [run_lo, run_hi) pages of m · run_hi == 0 = none yet */
    BOOLEAN have = FALSE;
    for (UINT64 i = 0; i < np; ) {
        const UINT64 rp = rp0 + i;
        if (!(rp & 7) && i + 8 <= np) {                        /* 8 pages at once when all three bytes are clear */
            const UINT64 b = rp >> 3, nf = g_dc_maxline >> 5;
            UINT8 x = 0;
            if (g_sg_protbits && rp < g_sg_prot_npg) x |= g_sg_protbits[b];
            if (rp < nf && g_ptw_bits) x |= g_ptw_bits[b];
            if (rp < nf && g_pte_framebits) x |= g_pte_framebits[b];
            if (!x) { i += 8; continue; }
        }
        if (dl_interest(rp)) {
            if (gs_on()) {
                if (g_gs_n == g_gs_cap) { UINT64 nc = g_gs_cap ? g_gs_cap * 2 : 4096; UINT32 *nb = (UINT32 *)realloc(g_gs_idx, nc * 4); if (nb) { g_gs_idx = nb; g_gs_cap = nc; } }
                if (g_gs_n < g_gs_cap) g_gs_idx[g_gs_n++] = (UINT32)i;
            }
            if (have && i <= run_hi + DL_GAP_PAGES) run_hi = i + 1;
            else { if (have) n += dl_harvest_part(m, run_lo, run_hi - run_lo, NULL, NULL); run_lo = i; run_hi = i + 1; have = TRUE; }
        }
        i++;
    }
    if (have) n += dl_harvest_part(m, run_lo, run_hi - run_lo, NULL, NULL);
    if (gs_on()) gs_sim(g_gs_idx, g_gs_n);
    return n;
}

static UINT32 g_want_n;
static map_t  g_want[MAXMAP];
/* ★§vbe-dirty on WHPX (kvm.c's peer · 12-15) — the LFB region pieces are mapped with TrackDirtyPages while the log is live, and
 *   the render thread reads them with WHvQueryGpaRangeDirtyBitmap (kvm_backend_vram_dirty — the query clears, like KVM_GET_DIRTY_LOG).
 *   Turning the log on/off = mapping the pieces again (no in-place flag change on this API) at the next entry; until then the
 *   query says «unknown» (full redraw), and the remap bumps g_vram_ugen so the frame after it is full too.  VBE_DIRTY=0 = off. */
extern volatile UINT64 g_vram_ugen;                          /* guest/mmio.c */
static int g_vram_dl = -1;
static volatile BOOLEAN g_vram_live = TRUE;
static SRWLOCK g_maps_lk = SRWLOCK_INIT;                       /* g_have: the vCPU thread rewrites it · the render thread reads it */
static BOOLEAN vram_dl_on(void) { if (g_vram_dl < 0) { const char *e = getenv("VBE_DIRTY"); g_vram_dl = (e && *e == '0') ? 0 : (p_qdb != NULL); } return g_vram_dl == 1; }
static void want_fl(UINT64 gpa, UINT64 size, void *hva, UINT8 kind, BOOLEAN vram)
{
    if (!size || !hva) return;
    if (g_want_n >= MAXMAP) { fprintf(stderr, "[whpx] ★more than %u GPA ranges wanted — the rest dropped\n", MAXMAP); return; }
    UINT32 fl = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagExecute | (kind == PG_RAM ? WHvMapGpaRangeFlagWrite : 0);
    if (g_dl_on && kind == PG_RAM) fl |= WHvMapGpaRangeFlagTrackDirtyPages;     /* §hyb-dirty */
    if (vram && kind == PG_RAM && vram_dl_on() && g_vram_live) fl |= WHvMapGpaRangeFlagTrackDirtyPages;   /* §vbe-dirty */
    g_want[g_want_n++] = (map_t){ gpa, size, hva, fl, (UINT8)(vram ? 1 : 0) };
}
static void want(UINT64 gpa, UINT64 size, void *hva, UINT8 kind) { want_fl(gpa, size, hva, kind, FALSE); }
/* the desired set, ascending by gpa: RAM window (A20 view) · high pages · LFB regions minus holes · the RO page */
static void build_wanted(void)
{
    g_want_n = 0;
    const BOOLEAN a20_off = (g_a20_mask != A20_MASK_OPEN);
    UINT64 rog = __atomic_load_n(&g_ro_gpa, __ATOMIC_ACQUIRE);
    void  *roh = __atomic_load_n(&g_ro_hva, __ATOMIC_RELAXED);
    for (UINT64 i = 0; i < g_managed; ) {
        const pg_t *p = pg_eff(i, a20_off);
        if (p->kind == PG_TRAP || !p->hva || (rog && i == rog / PGSZ)) { i++; continue; }
        UINT64 stop = g_managed;
        if (i < HMA_LO) { if (stop > HMA_LO) stop = HMA_LO; } else if (i < HMA_HI) { if (stop > HMA_HI) stop = HMA_HI; }
        UINT64 j = i + 1;
        while (j < stop && pg_eff(j, a20_off)->kind == p->kind &&
               pg_eff(j, a20_off)->hva == (UINT8 *)pg_eff(j - 1, a20_off)->hva + PGSZ && !(rog && j == rog / PGSZ)) j++;
        want(i * PGSZ, (j - i) * PGSZ, p->hva, p->kind);
        i = j;
    }
    for (UINT32 a = 0; a + 1 < g_hi_n; a++)              /* sort the high pages */
        for (UINT32 b = a + 1; b < g_hi_n; b++)
            if (g_hi[b].gpa < g_hi[a].gpa) { hipg_t t = g_hi[a]; g_hi[a] = g_hi[b]; g_hi[b] = t; }
    for (UINT32 i = 0; i < g_hi_n; ) {
        hipg_t *h = &g_hi[i];
        BOOLEAN in_reg = FALSE;
        for (UINT32 r = 0; r < NREG; r++) if (g_reg[r].on && h->gpa >= g_reg[r].gpa && h->gpa < g_reg[r].gpa + g_reg[r].size) in_reg = TRUE;
        if (h->kind == PG_TRAP || !h->hva || in_reg || h->gpa == rog) { i++; continue; }
        UINT32 j = i + 1;
        while (j < g_hi_n && g_hi[j].gpa == g_hi[j - 1].gpa + PGSZ && g_hi[j].kind == h->kind &&
               g_hi[j].hva == (UINT8 *)g_hi[j - 1].hva + PGSZ && g_hi[j].gpa != rog) j++;
        want(h->gpa, (UINT64)(j - i) * PGSZ, h->hva, h->kind);
        i = j;
    }
    for (UINT32 r = 0; r < NREG; r++) {
        const region_t *w = &g_reg[r];
        if (!w->on) continue;
        hole_t in[NHOLE]; UINT32 n = 0;
        const UINT64 rend = w->gpa + w->size;
        for (UINT32 i = 0; i < NHOLE; i++) {                   /* clipped to the region as it stands */
            UINT64 lo = w->hole[i].lo < w->gpa ? w->gpa : w->hole[i].lo, hi = w->hole[i].hi > rend ? rend : w->hole[i].hi;
            if (lo < hi) in[n++] = (hole_t){ lo, hi };
        }
        if (n == 2 && in[0].lo > in[1].lo) { hole_t x = in[0]; in[0] = in[1]; in[1] = x; }
        UINT64 at = w->gpa;
        for (UINT32 i = 0; i <= n; i++) {
            UINT64 end = (i < n) ? in[i].lo : rend;
            if (end > at) want_fl(at, end - at, (UINT8 *)w->hva + (at - w->gpa), PG_RAM, TRUE);
            if (i < n && in[i].hi > at) at = in[i].hi;
        }
    }
    if (rog && roh) want(rog, PGSZ, roh, PG_RO);
}
static BOOLEAN map_same(const map_t *a, const map_t *b)
{ return a->gpa == b->gpa && a->size == b->size && a->hva == b->hva && a->flags == b->flags && a->vram == b->vram; }
static void apply_maps(void)
{
    const UINT64 am_t0 = tsc_rdtsc();   /* §boot-gap — 한 번이 50 ms 를 넘으면 찍는다 (처음 4 번) */
    __atomic_store_n(&g_map_dirty, FALSE, __ATOMIC_RELAXED);
    g_map_a20 = g_a20_mask;
    build_wanted();
    BOOLEAN keep[MAXMAP] = {0};
    BOOLEAN vram_moved = FALSE;                                /* §vbe-dirty — an LFB piece went or came: its log restarts */
    AcquireSRWLockExclusive(&g_maps_lk);
    for (UINT32 h = 0; h < g_have_n; h++) {
        UINT32 m = 0;
        for (; m < g_want_n; m++) if (!keep[m] && map_same(&g_want[m], &g_have[h])) break;
        if (m < g_want_n) { keep[m] = TRUE; continue; }
        if (g_have[h].vram) vram_moved = TRUE;
        if (g_have[h].flags & WHvMapGpaRangeFlagTrackDirtyPages) (void)dl_harvest(&g_have[h], NULL, NULL);   /* unmapping drops the bits */
        HRESULT hr = WHvUnmapGpaRange(g_part, g_have[h].gpa, g_have[h].size);
        if (FAILED(hr)) whpx_fail("WHvUnmapGpaRange", hr);
    }
    for (UINT32 m = 0; m < g_want_n; m++) {
        if (keep[m]) continue;
        if (g_want[m].vram) vram_moved = TRUE;
        HRESULT hr = WHvMapGpaRange(g_part, g_want[m].hva, g_want[m].gpa, g_want[m].size, (WHV_MAP_GPA_RANGE_FLAGS)g_want[m].flags);
        if (FAILED(hr)) {
            fprintf(stderr, "[whpx] WHvMapGpaRange gpa=%llx size=%llx hva=%p fl=%x: hr=0x%08lx\n",
                    (unsigned long long)g_want[m].gpa, (unsigned long long)g_want[m].size, g_want[m].hva,
                    g_want[m].flags, (unsigned long)hr);
        }
    }
    memcpy(g_have, g_want, g_want_n * sizeof g_want[0]);
    g_have_n = g_want_n;
    ReleaseSRWLockExclusive(&g_maps_lk);
    if (vram_moved) g_vram_ugen++;
    { static UINT32 said; const UINT64 ms_ = tsc_to_us(tsc_rdtsc() - am_t0) / 1000u;
      if (ms_ >= 50 && said < 4) { said++; serial_printf("[whpx] §boot-gap: GPA 사상 다시 짜기 %lu ms (범위 %u · 더티 추적 %a)\n", ms_, (UINT64)g_want_n, g_dl_on ? "켬" : "끔"); } }
}
void kvm_backend_flush_slots(void) { if (g_map_dirty || g_map_a20 != g_a20_mask) apply_maps(); }

/* §vbe-dirty — [base, base+len) of host VRAM: the pages the HV wrote since the last call, OR'd into bits (page = (hva − base) / 4 KB).
 *   FALSE = unknown (log off · no tracked piece of this VRAM · a piece not yet remapped with the flag · the query failed).
 *   The render thread calls it (never inside the ring-0 VM — §r0-share). */
BOOLEAN kvm_backend_vram_dirty(const UINT8 *base, UINT64 len, UINT8 *bits)
{
    if (!vram_dl_on() || !g_part || g_dead || !g_vram_live) return FALSE;
    static UINT64 bm[(64u << 20) / 4096u / 64u];               /* one piece up to 64 MB */
    BOOLEAN any = FALSE, ok = TRUE;
    AcquireSRWLockShared(&g_maps_lk);
    for (UINT32 h = 0; ok && h < g_have_n; h++) {
        const map_t *m = &g_have[h];
        if (!m->vram) continue;
        const UINT8 *hva = (const UINT8 *)m->hva;
        if (hva + m->size <= base || hva >= base + len) continue;   /* another card's VRAM */
        if (!(m->flags & WHvMapGpaRangeFlagTrackDirtyPages)) { ok = FALSE; break; }
        const UINT64 np = m->size / PGSZ, words = (np + 63) / 64;
        if (np > sizeof bm * 8u) { ok = FALSE; break; }
        memset(bm, 0, words * 8);
        if (FAILED(p_qdb(g_part, m->gpa, m->size, bm, (UINT32)(words * 8)))) { ok = FALSE; break; }
        for (UINT64 wi = 0; wi < words; wi++)
            for (UINT64 b = bm[wi]; b; b &= b - 1) {
                const UINT8 *pg = hva + (wi * 64 + (UINT64)__builtin_ctzll(b)) * PGSZ;
                if (pg < base || pg >= base + len) continue;
                const UINT64 k = (UINT64)(pg - base) / PGSZ;
                bits[k >> 3] |= (UINT8)(1u << (k & 7));
            }
        any = TRUE;
    }
    ReleaseSRWLockShared(&g_maps_lk);
    return ok && any;
}
/* §vbe-dirty — the log on/off (§vd-burst adapts it): the pieces are mapped again at the next entry (apply_maps). */
void kvm_backend_vram_log(BOOLEAN on)
{
    if (!vram_dl_on()) return;
    if (g_vram_live != on) { g_vram_live = on; __atomic_store_n(&g_map_dirty, TRUE, __ATOMIC_RELEASE); }
}

/* host pointer for a guest-physical byte as the CPU sees it now (A20 · RAM/RO/regions), NULL = it is MMIO for `wr` */
static UINT8 *phys_ptr(UINT64 gpa, BOOLEAN wr)
{
    const BOOLEAN a20_off = (g_a20_mask != A20_MASK_OPEN);
    UINT64 pn = gpa / PGSZ, off = gpa & (PGSZ - 1);
    UINT64 rog = g_ro_gpa;
    if (rog && pn == rog / PGSZ) return (!wr && g_ro_hva) ? (UINT8 *)g_ro_hva + off : NULL;
    if (pn < g_managed) {
        const pg_t *p = pg_eff(pn, a20_off);
        if (!p->hva || p->kind == PG_TRAP || (wr && p->kind != PG_RAM)) return NULL;
        return (UINT8 *)p->hva + off;
    }
    for (UINT32 r = 0; r < NREG; r++) {
        const region_t *w = &g_reg[r];
        if (!w->on || gpa < w->gpa || gpa >= w->gpa + w->size) continue;
        for (UINT32 i = 0; i < NHOLE; i++) if (gpa >= w->hole[i].lo && gpa < w->hole[i].hi) return NULL;
        return (UINT8 *)w->hva + (gpa - w->gpa);
    }
    for (UINT32 i = 0; i < g_hi_n; i++)
        if (g_hi[i].gpa == (gpa & ~(PGSZ - 1))) {
            if (!g_hi[i].hva || g_hi[i].kind == PG_TRAP || (wr && g_hi[i].kind != PG_RAM)) return NULL;
            return (UINT8 *)g_hi[i].hva + off;
        }
    return NULL;
}
static BOOLEAN gva_to_gpa(UINT64 gva, BOOLEAN wr, UINT64 *gpa)
{
    WHV_TRANSLATE_GVA_RESULT res; WHV_GUEST_PHYSICAL_ADDRESS g = 0;
    HRESULT hr = WHvTranslateGva(g_part, 0, gva, wr ? WHvTranslateGvaFlagValidateWrite : WHvTranslateGvaFlagValidateRead, &res, &g);
    if (FAILED(hr) || res.ResultCode != WHvTranslateGvaResultSuccess) return FALSE;
    *gpa = g;
    return TRUE;
}

/* ================================================================== */
/* Interrupts / events (kvm.c's userspace-irqchip model)               */
/* ================================================================== */
static int g_deliver_track_vec = -1;   /* queued in PendingInterruption, delivery not yet seen (declared above wv_push) */
static int g_delivered_vec = -1;       /* seen delivered — the run loop ACKs the PIC */
BOOLEAN kvm_backend_extint_in_flight(void) { return g_deliver_track_vec >= 0; }
static BOOLEAN wsplit_halted(void);
static void    wsplit_unhalt(void);
static int     g_ext_ev;
/* §whpx-split — while the hypervisor holds the APIC: not while it holds the VP halted (the JIT would run past the HLT and the
 *   hypervisor would still sleep it on return · kvm.c's XP HYBRID hang) nor while an ExtInt event waits in its register. */
BOOLEAN kvm_backend_switch_blocked(void) { return g_deliver_track_vec >= 0 || g_ext_ev >= 0 || wsplit_halted(); }
void    kvm_backend_mp_wake(void) { if (g_part && !g_dead) wsplit_unhalt(); }
int     kvm_backend_extint_in_flight_vec(void) { return g_deliver_track_vec; }   /* §irq-relatch (pic.c) */
/* §smm-switch (vcpu.c) — WHPX has no native SMM: smm.c's software SMM serves both engines, so SMBASE has one home and
 * «in SMM» is smm_is_active().  Nothing to carry across a switch. */
BOOLEAN kvm_backend_in_smm(void) { return FALSE; }
/* §tsc-mono — the guest TSC the VP gives now (kvm.c reads MSR 10h): the JIT continues from it on HV → JIT */
BOOLEAN kvm_backend_guest_tsc(UINT64 *v) { return g_part && !g_dead && get_one(WHvX64RegisterTsc, v); }
BOOLEAN kvm_backend_smbase(UINT32 *get, const UINT32 *set) { (void)get; (void)set; return FALSE; }
/* C5 (kvm.c: the MSR filter bitmap follows the CPU part) — here every MSR exits and w_exit asks msr_emu_owns() at the
 * exit (X64MsrAccess), so ownership already follows the part: nothing to refresh. */
void kvm_backend_msr_filter_refresh(void) { }
/* ★§whpx-split (12-15 · 기본 켬 · Setup hv_apic — kvm.c §split-irqchip's peer) — on a machine with a local APIC (i845) the partition is made with
 *   the hypervisor's xAPIC emulation (WHvPartitionPropertyCodeLocalApicEmulationMode = XApic — our P4 CPUID has no x2APIC), and
 *   apic_bus.c hands the local APIC to it while the HV engine runs (lapic.c holds it on the JIT, as on Linux).  The guest's EOI ·
 *   TPR · ICR · timer accesses then end inside the hypervisor instead of a user-mode exit (~10 µs each on this API).
 *   · state across = WHvGet/SetVirtualProcessorInterruptControllerState2 (the xAPIC page — the first 1 KB is KVM_GET_LAPIC's layout)
 *   · IOAPIC message → WHvRequestInterrupt · a level vector's EOI → the ApicEoi exit → ioapic_eoi (no routing table needed)
 *   · 8259 → WHvRegisterPendingEvent ExtInt (QEMU's whpx path) — delivery seen when the event left the register (deferred PIC ACK)
 *   · HLT stays inside the hypervisor (no X64Halt exit) — an ExtInt injection clears HaltSuspend · switch_blocked waits while halted
 *   · APIC base: writes exit (ApicBaseMsrWrite) to msr_emu → lapic.c, mirrored into the hypervisor's register while it holds it;
 *     while lapic.c holds it the hypervisor's APIC is hardware-disabled (its FEE00000 window exits to us — leaf steps)
 *   · §vapic is off (VAPIC=0): the hypervisor's APIC knows no TPR record (KVM's KVM_SET_VAPIC_ADDR has no peer here)
 *   · timer: the hypervisor's APIC timer runs at its own interrupt clock (logged at start) — lapic.c's is cpu_clock's bus
 *   WHPX_SPLIT=0 = the old way (lapic.c on both engines). */
static BOOLEAN g_wsplit;
static int     g_ext_ev = -1;          /* §whpx-split — an ExtInt queued in WHvRegisterPendingEvent, delivery not yet seen */
BOOLEAN kvm_backend_split(void) { return g_wsplit; }
void    kvm_backend_apic_hw(BOOLEAN en)
{
    if (!g_wsplit || !g_part || g_dead) return;
    UINT64 b = lapic_base_msr();
    if (!en) b &= ~0x800ull;
    WHV_REGISTER_NAME n = WHvX64RegisterApicBase; WHV_REGISTER_VALUE x; memset(&x, 0, sizeof x); x.Reg64 = b;
    HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, 0, &n, 1, &x);
    if (FAILED(hr)) serial_printf("[whpx-split] ★ApicBase %lx refused (%x)\n", b, (UINT64)(UINT32)hr);
}
static UINT8 g_xapic_page[4096] __attribute__((aligned(16)));
BOOLEAN kvm_backend_lapic_get(UINT8 *regs)
{
    if (!g_wsplit || !g_part || g_dead) return FALSE;
    UINT32 w = 0;
    HRESULT hr = p_gics2(g_part, 0, g_xapic_page, sizeof g_xapic_page, &w);
    if (FAILED(hr)) { serial_printf("[whpx-split] ★GetInterruptControllerState2 %x\n", (UINT64)(UINT32)hr); return FALSE; }
    memcpy(regs, g_xapic_page, 1024);
    return TRUE;
}
BOOLEAN kvm_backend_lapic_set(const UINT8 *regs)
{
    if (!g_wsplit || !g_part || g_dead) return FALSE;
    UINT32 w = 0;
    if (FAILED(p_gics2(g_part, 0, g_xapic_page, sizeof g_xapic_page, &w))) memset(g_xapic_page, 0, sizeof g_xapic_page);
    memcpy(g_xapic_page, regs, 1024);
    HRESULT hr = p_sics2(g_part, 0, g_xapic_page, sizeof g_xapic_page);
    if (FAILED(hr)) { serial_printf("[whpx-split] ★SetInterruptControllerState2 %x\n", (UINT64)(UINT32)hr); return FALSE; }
    return TRUE;
}
/* an IOAPIC message → the hypervisor's APIC (any thread · it wakes a halted VP).  TRUE = sent. */
BOOLEAN kvm_backend_msi(UINT8 dest, BOOLEAN logical, UINT8 mode, UINT8 vector, BOOLEAN level)
{
    if (!g_wsplit || !g_part || g_dead) return FALSE;
    WHV_INTERRUPT_CONTROL ic; memset(&ic, 0, sizeof ic);
    switch (mode) {
    case 0: ic.Type = WHvX64InterruptTypeFixed; break;
    case 1: ic.Type = WHvX64InterruptTypeLowestPriority; break;
    case 4: ic.Type = WHvX64InterruptTypeNmi; break;
    case 5: ic.Type = WHvX64InterruptTypeInit; break;
    default: { static UINT32 said; if (said++ < 4) serial_printf("[whpx-split] ★IOAPIC 메시지 모드 %u (벡터 %x) — 못 보냄\n", (UINT64)mode, (UINT64)vector); }
             return FALSE;
    }
    ic.DestinationMode = logical ? WHvX64InterruptDestinationModeLogical : WHvX64InterruptDestinationModePhysical;
    ic.TriggerMode = level ? WHvX64InterruptTriggerModeLevel : WHvX64InterruptTriggerModeEdge;
    ic.Destination = dest; ic.Vector = vector;
    HRESULT hr = p_reqint(g_part, &ic, sizeof ic);
    if (FAILED(hr)) { static UINT32 said; if (said++ < 4) serial_printf("[whpx-split] ★WHvRequestInterrupt %x\n", (UINT64)(UINT32)hr); return FALSE; }
    return TRUE;
}
void    kvm_backend_ioapic_routes(const UINT32 *lo, const UINT32 *hi, UINT32 n) { (void)lo; (void)hi; (void)n; }   /* the level EOI exit needs no table here */
void    kvm_backend_vapic_addr(UINT32 gpa) { (void)gpa; }   /* §whpx-split — no TPR record on this axis (VAPIC off) */
static int g_hm_dbg;                                          /* WHPX_STAT=1 - the split meter's gap by entry length */
static UINT64 g_hm_n[5], g_hm_wall[5], g_hm_gap[5];
static UINT64 g_halt_ns;                                     /* §whpx-split — HLT time inside the hypervisor (the meter's «쉼») */
UINT64  kvm_backend_halt_ns(void) { return g_halt_ns; }
static BOOLEAN wsplit_halted(void)
{
    WHV_REGISTER_VALUE x;
    return g_wsplit && apic_bus_kernel() && get_one(WHvRegisterInternalActivityState, &x.Reg64) && x.InternalActivity.HaltSuspend;
}
static void wsplit_unhalt(void)
{
    WHV_REGISTER_NAME n = WHvRegisterInternalActivityState; WHV_REGISTER_VALUE x; memset(&x, 0, sizeof x);
    if (FAILED(WHvGetVirtualProcessorRegisters(g_part, 0, &n, 1, &x)) || !x.InternalActivity.HaltSuspend) return;
    x.InternalActivity.HaltSuspend = 0;
    (void)WHvSetVirtualProcessorRegisters(g_part, 0, &n, 1, &x);
}

static void w_inject_event(vcpu_t *v, UINT8 vec, UINT8 type, UINT32 err, BOOLEAN has_err)
{
    wv_t *k = WV(v);
    WHV_X64_PENDING_INTERRUPTION_REGISTER *p = &k->r[R_PEND].PendingInterruption;
    if (type == VM_EVENT_KIND_EXTINT && g_wsplit && apic_bus_kernel()) {   /* §whpx-split — through the hypervisor's APIC (LINT0) */
        if (p->InterruptionPending || g_ext_ev >= 0) { k->r[R_DELIV].DeliverabilityNotifications.InterruptNotification = 1; k->dirty = TRUE; return; }
        WHV_REGISTER_NAME n = WHvRegisterPendingEvent; WHV_REGISTER_VALUE x; memset(&x, 0, sizeof x);
        x.ExtIntEvent.EventPending = 1; x.ExtIntEvent.EventType = WHvX64PendingEventExtInt; x.ExtIntEvent.Vector = vec;
        if (FAILED(WHvSetVirtualProcessorRegisters(g_part, 0, &n, 1, &x))) {
            k->r[R_DELIV].DeliverabilityNotifications.InterruptNotification = 1; k->dirty = TRUE; return; }
        wsplit_unhalt();                                       /* a PendingEvent does not end HaltSuspend by itself (QEMU) */
        g_ext_ev = vec;
        return;
    }
    if (type == VM_EVENT_KIND_EXTINT) {
        if (p->InterruptionPending) { k->r[R_DELIV].DeliverabilityNotifications.InterruptNotification = 1; k->dirty = TRUE; return; }
        p->AsUINT64 = 0;
        p->InterruptionPending = 1; p->InterruptionType = WHvX64PendingInterrupt; p->InterruptionVector = vec;
        g_deliver_track_vec = vec;
        k->dirty = TRUE;
        return;
    }
    /* an exception wins the one slot; a queued ExtInt was never ACKed (deferred) — the PIC keeps it pending */
    if (p->InterruptionPending && p->InterruptionType == WHvX64PendingInterrupt) g_deliver_track_vec = -1;
    p->AsUINT64 = 0;
    p->InterruptionPending = 1;
    p->InterruptionType = (type == VM_EVENT_KIND_NMI) ? WHvX64PendingNmi : WHvX64PendingException;
    p->DeliverErrorCode = has_err ? 1 : 0;
    p->ErrorCode = err;
    p->InterruptionVector = vec;
    k->dirty = TRUE;
}
static void w_get_event(vcpu_t *v, vm_event_t *o)
{
    wv_t *k = WV(v);
    const WHV_X64_PENDING_INTERRUPTION_REGISTER *p = &k->r[R_PEND].PendingInterruption;
    if (p->InterruptionPending && p->InterruptionType == WHvX64PendingException) {   /* kvm_get_event: the exception only */
        o->valid = TRUE; o->vector = (UINT8)p->InterruptionVector; o->kind = VM_EVENT_KIND_HWEXC;
        o->error_code_valid = p->DeliverErrorCode ? TRUE : FALSE; o->error_code = p->ErrorCode;
        return;
    }
    *o = k->pend_event;
}
static void w_set_event(vcpu_t *v, const vm_event_t *e)            { WV(v)->pend_event = *e; }
static void w_get_pending_vintr(vcpu_t *v, vm_vintr_t *o)          { *o = WV(v)->pend_vintr; }
static void w_set_pending_vintr(vcpu_t *v, const vm_vintr_t *vi)   { WV(v)->pend_vintr = *vi; }
static void w_request_irq_window(vcpu_t *v)
{ WV(v)->r[R_DELIV].DeliverabilityNotifications.InterruptNotification = 1; WV(v)->dirty = TRUE; }
static void w_clear_irq_window(vcpu_t *v)
{
    if (WV(v)->r[R_DELIV].DeliverabilityNotifications.InterruptNotification) {
        WV(v)->r[R_DELIV].DeliverabilityNotifications.InterruptNotification = 0; WV(v)->dirty = TRUE;
    }
}
static BOOLEAN w_irq_injectable(vcpu_t *v)
{
    wv_t *k = WV(v);
    return (RV(k, R_RFL) & 0x200) && !k->r[R_ISTATE].InterruptState.InterruptShadow &&
           !k->r[R_PEND].PendingInterruption.InterruptionPending && g_deliver_track_vec < 0 && g_ext_ev < 0;
}
static int w_irq_delivered_vector(vcpu_t *v) { (void)v; int x = g_delivered_vec; g_delivered_vec = -1; return x; }
static BOOLEAN w_raise_smi(vcpu_t *v) { (void)v; return FALSE; }   /* → software SMM (see the header) */
/* exception exits: only #UD is intercepted (ExceptionExitBitmap) — for RSM, see classify */
static UINT32 w_get_exit_excp_err_code(vcpu_t *v) { return WV(v)->ex.VpException.ErrorCode; }
static UINT8  w_get_exit_excp_vec(vcpu_t *v)      { return WV(v)->ex.VpException.ExceptionType; }
static void   w_host_intr(vcpu_t *v) { (void)v; }
static UINT8  w_get_intr_vector(vcpu_t *v) { (void)v; return 0; }
static const UINT8 *w_ctrl_area(vcpu_t *v, UINTN *len) { (void)v; if (len) *len = 0; return NULL; }

/* ================================================================== */
/* MSRs — msr_emu's indices reach the run loop (VM_EXIT_MSR); the rest are the CPU's (WHPX registers) or,     */
/* when Hyper-V does not model them, a plain table (vcpu_soft.c's set, KVM's values at reset)                 */
/* ================================================================== */
typedef struct { UINT32 idx; UINT64 val; } msrv_t;
static msrv_t g_msrtab[] = {
    { 0x20, 0 }, { 0x33, 0 }, { 0x88, 0 }, { 0x89, 0 }, { 0x8A, 0 }, { 0xC1, 0 }, { 0xC2, 0 },
    { 0x116, 0 }, { 0x118, 0 }, { 0x119, 0 }, { 0x11A, 0 }, { 0x11B, 0 }, { 0x11E, 0 },
    { 0x17B, 0 }, { 0x186, 0 }, { 0x187, 0 }, { 0x1D9, 0 }, { 0x1E0, 0 },
};
static WHV_REGISTER_NAME msr_reg(UINT32 idx)
{
    switch (idx) {
    case 0x1B:  return WHvX64RegisterApicBase;
    case 0x174: return WHvX64RegisterSysenterCs;
    case 0x175: return WHvX64RegisterSysenterEsp;
    case 0x176: return WHvX64RegisterSysenterEip;
    case 0x277: return WHvX64RegisterPat;
    case 0xFE:  return WHvX64RegisterMsrMtrrCap;
    case 0x2FF: return WHvX64RegisterMsrMtrrDefType;
    case 0x250: return WHvX64RegisterMsrMtrrFix64k00000;
    case 0x258: return WHvX64RegisterMsrMtrrFix16k80000;
    case 0x259: return WHvX64RegisterMsrMtrrFix16kA0000;
    }
    if (idx >= 0x200 && idx <= 0x20F)
        return (WHV_REGISTER_NAME)((idx & 1) ? WHvX64RegisterMsrMtrrPhysMask0 + ((idx - 0x200) >> 1)
                                             : WHvX64RegisterMsrMtrrPhysBase0 + ((idx - 0x200) >> 1));
    if (idx >= 0x268 && idx <= 0x26F) return (WHV_REGISTER_NAME)(WHvX64RegisterMsrMtrrFix4kC0000 + (idx - 0x268));
    return (WHV_REGISTER_NAME)0;
}
/* ★§whpx-apicbase (12-19) — IA32_APIC_BASE is lapic.c's (msr_emu.c owns 1Bh «so both engines read the one value»).  On
 *   KVM the MSR filter sends the HV engine's reads there; WHPX has no read exit for it — Hyper-V answers from its own
 *   ApicBase register.  That register used to have the enable bit forced clear whenever the hypervisor APIC is not in use
 *   («no LAPIC»), but lapic.c IS the machine's local APIC then: the HV engine told the guest «APIC disabled» while the JIT
 *   said enabled.  XP (p4/xb-xp · hv_apic = off): processr.sys / intelppm.sys failed their APIC check (rdmsr 1Bh · bit
 *   11), unloaded with their PowerState callback still registered → STOP 0xCE at the desktop · HV_ONLY / HYBRID boot
 *   loop.  Now (not split) the register mirrors lapic_base_msr() — enable included, base as lapic.c has it (a machine
 *   without a local APIC: lapic.c answers with the enable clear, as before) — and the guest's writes exit to us
 *   (ApicBaseMsrWrite) so lapic.c sees them.  Before every entry, a value the JIT wrote meanwhile is carried over. */
static UINT64  g_ab_mirror = ~0ull;
static void apicbase_mirror(BOOLEAN force)
{
    if (g_wsplit || !g_part || g_dead) return;
    const UINT64 b = lapic_base_msr();
    if (!force && b == g_ab_mirror) return;
    WHV_REGISTER_NAME n = WHvX64RegisterApicBase; WHV_REGISTER_VALUE x; memset(&x, 0, sizeof x); x.Reg64 = b;
    HRESULT hr = WHvSetVirtualProcessorRegisters(g_part, 0, &n, 1, &x);
    if (FAILED(hr)) { serial_printf("[whpx] ★ApicBase %lx refused (%x) — the HV engine reads another APIC_BASE than lapic.c\n",
                                    b, (UINT64)(UINT32)hr); g_ab_mirror = b; return; }
    if (g_ab_mirror == ~0ull) serial_printf("[whpx] §apicbase: ApicBase = %lx (lapic.c 의 값 · HV 엔진의 읽기)\n", b);
    g_ab_mirror = b;
}
/* ★§whpx-msr-learn (12-19) — MSRs Hyper-V answers ITSELF (no exit, no WHV register name): the HV engine's guest reads
 *   them natively, so the JIT must give the very same value — there is no other source for it.  The first read takes the
 *   coverage leaf (the CPU runs that `rdmsr`); the leaf's EDX:EAX is kept here and later reads answer from it in the JIT.
 *   Only read-only constants belong in this list.  MCG_CAP measured 0 (no banks) on the AMD dev PC; the value is not
 *   assumed — it is whatever this host's hypervisor says.  XP's HAL read it twice per boot through the leaf. */
static struct { UINT32 idx; BOOLEAN known; UINT64 val; } g_msr_learn[] = {
    { 0x179, FALSE, 0 },   /* IA32_MCG_CAP */
};
static BOOLEAN lin_copy(UINT64 lin, void *buf, UINT32 n, BOOLEAN wr);
static void msr_learn_from_leaf(wv_t *k, UINT64 rip_pre)
{
    UINT8 b[2] = {0};
    if (!lin_copy(k->r[R_CS].Segment.Base + rip_pre, b, 2, FALSE) || b[0] != 0x0F || b[1] != 0x32) return;
    const UINT32 idx = (UINT32)RV(k, R_RCX);
    for (UINT32 i = 0; i < sizeof g_msr_learn / sizeof g_msr_learn[0]; i++)
        if (g_msr_learn[i].idx == idx && !g_msr_learn[i].known) {
            g_msr_learn[i].val = ((UINT64)(UINT32)RV(k, R_RDX) << 32) | (UINT32)RV(k, R_RAX);
            g_msr_learn[i].known = TRUE;
            serial_printf("[whpx] §msr-learn: MSR %x = %lx (하이퍼바이저 값 · 이제 JIT 이 답한다)\n",
                          (UINT64)idx, g_msr_learn[i].val);
        }
}
/* TRUE = this backend answered (ok says whether the guest gets the value or #GP) */
static BOOLEAN hw_msr(vcpu_t *v, UINT32 idx, BOOLEAN wr, UINT64 *val, BOOLEAN *ok)
{
    wv_t *k = WV(v);
    *ok = TRUE;
    if (!wr)
        for (UINT32 i = 0; i < sizeof g_msr_learn / sizeof g_msr_learn[0]; i++)
            if (g_msr_learn[i].idx == idx) {
                if (!g_msr_learn[i].known) return FALSE;
                static BOOLEAN said;
                if (!said) { said = TRUE; serial_printf("[whpx] §msr-learn: MSR %x 를 배운 값으로 답한다 (첫 번)\n", (UINT64)idx); }
                *val = g_msr_learn[i].val; return TRUE;
            }
    if (idx == 0xC0000080u) { if (wr) { RV(k, R_EFER) = *val; k->dirty = TRUE; } else *val = RV(k, R_EFER); return TRUE; }
    WHV_REGISTER_NAME n = msr_reg(idx);
    if (n) {
        if (wr) {
            if (idx == 0xFE) { *ok = FALSE; return TRUE; }        /* MTRRcap is read-only */
            UINT64 x = *val;
            if (idx == 0x1B) { if (g_wsplit) x &= ~0x800ull; else x = lapic_base_msr(); }   /* §whpx-apicbase — lapic.c's value */
            set_one(n, x);
        } else if (!get_one(n, val)) *ok = FALSE;
        return TRUE;
    }
    for (UINT32 i = 0; i < sizeof g_msrtab / sizeof g_msrtab[0]; i++)
        if (g_msrtab[i].idx == idx) { if (wr) g_msrtab[i].val = *val; else *val = g_msrtab[i].val; return TRUE; }
    /* §whpx-mce — the MC banks (MCi_CTL/STATUS/ADDR/MISC, 400h + 4i) are the backend's (msr_emu.c: «MCG/MC banks stay
     * KVM's»).  KVM emulates 32 in-kernel: they read 0 until written, CTL takes only 0 or all-ones, a guest STATUS write
     * only 0 (set_msr_mce, Intel).  Hyper-V answers MCG_CAP itself (0 banks here · §whpx-msr-learn) but sends the bank MSRs as unhandled,
     * and the #GP they got was XP's STOP 0x7E at boot (halmacpi reads MC0_CTL right after MCG_CAP · i845 · 12-01). */
    if (idx >= 0x400 && idx < 0x400 + 4 * 32) {
        static UINT64 mce[4 * 32];
        UINT32 o = idx - 0x400;
        if (!wr) { *val = mce[o]; return TRUE; }
        if ((o & 3) == 0 && *val != 0 && (*val | (1ull << 10) | 1) != ~0ull) { *ok = FALSE; return TRUE; }
        if ((o & 3) == 1 && *val != 0) { *ok = FALSE; return TRUE; }
        mce[o] = *val;
        return TRUE;
    }
    return FALSE;
}
static BOOLEAN w_read_msr(vcpu_t *v, UINT32 idx, UINT64 *val)  { BOOLEAN ok; return hw_msr(v, idx, FALSE, val, &ok) && ok; }
static BOOLEAN w_write_msr(vcpu_t *v, UINT32 idx, UINT64 val)  { BOOLEAN ok; return hw_msr(v, idx, TRUE, &val, &ok) && ok; }
static UINT32 w_msrs_get(vcpu_t *v, const UINT32 *idx, UINT64 *val, UINT32 n)
{ UINT32 i = 0; for (; i < n; i++) if (!w_read_msr(v, idx[i], &val[i])) break; return i; }
static UINT32 w_msrs_set(vcpu_t *v, const UINT32 *idx, const UINT64 *val, UINT32 n)
{ UINT32 i = 0; for (; i < n; i++) if (!w_write_msr(v, idx[i], val[i])) break; return i; }

static vm_msr_info_t w_get_msr_info(vcpu_t *v)
{ vm_msr_info_t m = { .index = WV(v)->msr_idx, .is_write = WV(v)->msr_wr, .value = WV(v)->msr_val }; return m; }
static void inject_gp0(wv_t *k)
{
    WHV_X64_PENDING_INTERRUPTION_REGISTER *p = &k->r[R_PEND].PendingInterruption;
    if (p->InterruptionPending && p->InterruptionType == WHvX64PendingInterrupt) g_deliver_track_vec = -1;
    p->AsUINT64 = 0; p->InterruptionPending = 1; p->InterruptionType = WHvX64PendingException;
    p->DeliverErrorCode = 1; p->ErrorCode = 0; p->InterruptionVector = 13;
    k->dirty = TRUE;
}
static void w_complete_msr(vcpu_t *v, BOOLEAN ok, UINT64 val)
{
    wv_t *k = WV(v);
    if (!ok) { inject_gp0(k); return; }
    if (!k->msr_wr) { RV(k, R_RAX) = (UINT32)val; RV(k, R_RDX) = (UINT32)(val >> 32); }
    RV(k, R_RIP) += k->msr_len;
    k->dirty = TRUE;
    if (k->msr_wr && k->msr_idx == 0x1B && g_wsplit && apic_bus_kernel()) kvm_backend_apic_hw(TRUE);   /* §whpx-split — lapic.c took it · the hypervisor's follows */
    if (k->msr_wr && k->msr_idx == 0x1B && !g_wsplit) apicbase_mirror(FALSE);                     /* §whpx-apicbase */
}

/* ================================================================== */
/* CPUID — answered here from the guest's table (kvm_backend_set_cpuid) on a CPUID exit                       */
/* ================================================================== */
static kvm_cpuid_spec_t g_cpuid[64];
static UINT32 g_cpuid_n;
void kvm_backend_set_cpuid(vcpu_t *v, const kvm_cpuid_spec_t *table, UINT32 count)
{
    (void)v;
    if (count > 64) count = 64;
    memcpy(g_cpuid, table, count * sizeof *table);
    g_cpuid_n = count;
    if (g_wsplit) {                                             /* §whpx-split — enable off until the HV engine takes it */
        UINT64 ab;
        if (get_one(WHvX64RegisterApicBase, &ab)) set_one(WHvX64RegisterApicBase, ab & ~0x800ull);
    } else
        apicbase_mirror(TRUE);                                  /* §whpx-apicbase */
}
static const kvm_cpuid_spec_t *cpuid_find(UINT32 fn, UINT32 idx)
{
    for (UINT32 i = 0; i < g_cpuid_n; i++)
        if (g_cpuid[i].function == fn && (!(g_cpuid[i].flags & 1) || g_cpuid[i].index == idx)) return &g_cpuid[i];
    return NULL;
}
/* KVM's rule for a leaf not in the table: an Intel-vendor guest gets the highest basic leaf past the class
 * maximum (get_out_of_range_cpuid_entry) · anything else zeros. */
static void cpuid_answer(UINT32 fn, UINT32 idx, UINT32 out[4])
{
    const kvm_cpuid_spec_t *e = cpuid_find(fn, idx);
    if (!e) {
        const kvm_cpuid_spec_t *b0 = cpuid_find(0, 0);
        BOOLEAN intel = b0 && b0->ebx == 0x756e6547u && b0->edx == 0x49656e69u && b0->ecx == 0x6c65746eu;
        if (intel) {
            const kvm_cpuid_spec_t *cls = cpuid_find(fn & 0x80000000u, 0);
            if (!cls || fn > cls->eax) e = cpuid_find(b0->eax, idx);
        }
    }
    if (e) { out[0] = e->eax; out[1] = e->ebx; out[2] = e->ecx; out[3] = e->edx; }
    else out[0] = out[1] = out[2] = out[3] = 0;
    /* A2 — CPUID.1:EDX.APIC (9) is not in the table: it follows IA32_APIC_BASE's global enable at run time (the JIT's
     * cpuid_compute · KVM derives it from the apic_base kvm.c hands it).  Missing here, every HV guest on Windows saw
     * no APIC (SeaBIOS «No apic» · Linux in XT-PIC mode — 12-06 TinyCore virtio-rng). */
    if (e && e->function == 1 && lapic_present()) out[3] = lapic_enabled() ? (out[3] | 0x200u) : (out[3] & ~0x200u);
}

/* ================================================================== */
/* PIO — KVM's shape: rip at the instruction, the data in a buffer, completion on the next entry              */
/* ================================================================== */
static UINT64 seg_base(wv_t *k, int vmseg) { int r = seg_reg(vmseg); return r < 0 ? 0 : k->r[r].Segment.Base; }
/* prefixes of a string I/O instruction: address size (CS.D xor 0x67) and the OUTS source segment */
static void str_prefixes(wv_t *k, const UINT8 *b, UINT32 n, UINT8 *asz, int *seg)
{
    BOOLEAN a32 = k->r[R_CS].Segment.Default != 0;
    *seg = VM_SEG_DS;
    for (UINT32 i = 0; i < n; i++) {
        switch (b[i]) {
        case 0x67: a32 = !a32; continue;
        case 0x26: *seg = VM_SEG_ES; continue; case 0x2E: *seg = VM_SEG_CS; continue;
        case 0x36: *seg = VM_SEG_SS; continue; case 0x3E: *seg = VM_SEG_DS; continue;
        case 0x64: *seg = VM_SEG_FS; continue; case 0x65: *seg = VM_SEG_GS; continue;
        case 0x66: case 0xF2: case 0xF3: case 0xF0: continue;
        }
        break;
    }
    *asz = a32 ? 4 : 2;
}
static BOOLEAN lin_copy(UINT64 lin, void *buf, UINT32 n, BOOLEAN wr)
{
    UINT8 *b = (UINT8 *)buf;
    while (n) {
        UINT32 chunk = (UINT32)(PGSZ - (lin & (PGSZ - 1)));
        if (chunk > n) chunk = n;
        UINT64 gpa;
        static UINT32 said_x, said_p;
        if (!gva_to_gpa(lin, wr, &gpa)) {
            if (said_x < 8) { said_x++; fprintf(stderr, "[whpx-strio] lin %llx (wr %d) did not translate — %u B dropped\n",
                                                (unsigned long long)lin, wr, n); }
            return FALSE;
        }
        {   UINT8 *p0 = phys_ptr(gpa, wr);                    /* §whpx-strio-batch — a RAM page: one memcpy (chunk stays in it) */
            if (p0 && phys_ptr(gpa + chunk - 1, wr) == p0 + chunk - 1) { if (wr) memcpy(p0, b, chunk); else memcpy(b, p0, chunk); b += chunk; lin += chunk; n -= chunk; continue; } }
        for (UINT32 i = 0; i < chunk; i++) {
            UINT8 *p = phys_ptr(gpa + i, wr);
            if (!p && said_p < 8) { said_p++; fprintf(stderr, "[whpx-strio] gpa %llx (wr %d) not RAM-backed — byte dropped/FF\n",
                                                      (unsigned long long)(gpa + i), wr); }
            if (p) { if (wr) *p = b[i]; else b[i] = *p; }
            else if (!wr) b[i] = 0xFF;                        /* (an INS/OUTS on an MMIO page: not modelled) */
        }
        b += chunk; lin += chunk; n -= chunk;
    }
    return TRUE;
}
static UINT64 g_st_io_single, g_st_io_str, g_st_io_str_elems;   /* WHPX_STAT — string I/O batching (diagnosis) */
/* the exit → a PIO completion record.  FALSE = nothing to report (a REP with CX=0: retired here) */
static BOOLEAN io_begin(wv_t *k)
{
    const WHV_X64_IO_PORT_ACCESS_CONTEXT *c = &k->ex.IoPortAccess;
    k->io_port = c->PortNumber; k->io_in = !c->AccessInfo.IsWrite; k->io_size = (UINT8)c->AccessInfo.AccessSize;
    k->io_str = c->AccessInfo.StringOp; k->io_rep = c->AccessInfo.RepPrefix;
    k->io_len = k->ex.VpContext.InstructionLength;
    if (!k->io_size) k->io_size = 1;
    if (!k->io_str) {
        /* ★§whpx-io-eager — a single IN/OUT retires NOW (RIP past it), not on the next entry: the port handler may change
         *   the CPU state itself (OUT 0xB2 → SMI → smm.c saves RIP and enters SMM) and must see what real silicon shows —
         *   the instruction done.  Deferring it (KVM's shape) saved RIP at the OUT and re-ran it after RSM: an endless SMI
         *   loop in SeaBIOS's smm_relocate (measured 2026-11-26).  IN data needs no completion either: the handler writes
         *   RAX through set_rax, and the cache IS the register here (SVM/VMX's model). */
        k->io_count = 1;
        g_st_io_single++;
        for (UINT32 b = 0; b < k->io_size; b++) k->io_buf[b] = (UINT8)(RV(k, R_RAX) >> (b * 8));
        RV(k, R_RIP) += k->io_len;
        k->dirty = TRUE;
        k->pc = WXC_NONE;
        return TRUE;
    }
    str_prefixes(k, c->InstructionBytes, c->InstructionByteCount, &k->io_asz, &k->io_seg);
    UINT64 am = k->io_asz == 4 ? 0xFFFFFFFFull : 0xFFFFull;
    UINT64 cx = k->io_rep ? (RV(k, R_RCX) & am) : 1;
    if (!cx) { RV(k, R_RIP) += k->io_len; k->dirty = TRUE; return FALSE; }
    BOOLEAN down = (RV(k, R_RFL) & 0x400) != 0;
    UINT64 off = (k->io_in ? RV(k, R_RDI) : RV(k, R_RSI)) & am;
    UINT64 lin = (k->io_in ? seg_base(k, VM_SEG_ES) : seg_base(k, k->io_seg)) + off;
    UINT64 n = cx;
    if (n > IOBUF / k->io_size) n = IOBUF / k->io_size;
    /* stay inside one page (KVM batches per page too) */
    UINT64 room = down ? ((lin & (PGSZ - 1)) / k->io_size + 1) : ((PGSZ - (lin & (PGSZ - 1))) / k->io_size);
    if (!room) room = 1;
    if (n > room) n = room;
    k->io_count = (UINT32)n;
    g_st_io_str++; g_st_io_str_elems += n;
    if (!k->io_in && !down) {                                 /* OUTS: the operands now — §whpx-strio-batch: one range */
        if (!lin_copy(lin, k->io_buf, k->io_count * k->io_size, FALSE)) memset(k->io_buf, 0xFF, (size_t)k->io_count * k->io_size);
    } else if (!k->io_in) {                                   /* DF=1: element by element (rare) */
        for (UINT32 i = 0; i < k->io_count; i++) {
            UINT64 a = down ? lin - (UINT64)i * k->io_size : lin + (UINT64)i * k->io_size;
            if (!lin_copy(a, k->io_buf + i * k->io_size, k->io_size, FALSE)) memset(k->io_buf + i * k->io_size, 0xFF, k->io_size);
        }
    }
    k->pc = WXC_IO;
    return TRUE;
}
static void io_finish(wv_t *k)
{
    k->pc = WXC_NONE;
    if (!k->io_str) {
        if (k->io_in) {
            UINT64 m = k->io_size >= 4 ? 0xFFFFFFFFull : ((1ull << (k->io_size * 8)) - 1), x = 0;
            for (UINT32 b = 0; b < k->io_size; b++) x |= (UINT64)k->io_buf[b] << (b * 8);
            RV(k, R_RAX) = (RV(k, R_RAX) & ~m) | x;
        }
        RV(k, R_RIP) += k->io_len;
        k->dirty = TRUE;
        return;
    }
    UINT64 am = k->io_asz == 4 ? 0xFFFFFFFFull : 0xFFFFull;
    BOOLEAN down = (RV(k, R_RFL) & 0x400) != 0;
    UINT64 step = (UINT64)k->io_count * k->io_size;
    int ri = k->io_in ? R_RDI : R_RSI;
    UINT64 off = RV(k, ri) & am;
    if (k->io_in && !down) {
        /* ★§whpx-strio-batch — the batch is one page (io_begin), so ONE copy: one GVA translation instead of one per
         *   element.  Per element it was WHvTranslateGva (a hypercall, µs) per 2 bytes — XP's PIO CD read moved ~0.4 MB/s
         *   (12-07: 27 ns in the ATA handler, ~5 µs per word here). */
        lin_copy(seg_base(k, VM_SEG_ES) + off, k->io_buf, k->io_count * k->io_size, TRUE);
    } else if (k->io_in) {
        UINT64 lin = seg_base(k, VM_SEG_ES) + off;
        for (UINT32 i = 0; i < k->io_count; i++) {
            UINT64 a = down ? lin - (UINT64)i * k->io_size : lin + (UINT64)i * k->io_size;
            lin_copy(a, k->io_buf + i * k->io_size, k->io_size, TRUE);
        }
    }
    UINT64 noff = (down ? off - step : off + step) & am;
    RV(k, ri) = (RV(k, ri) & ~am) | noff;
    BOOLEAN done = TRUE;
    if (k->io_rep) {
        UINT64 cx = ((RV(k, R_RCX) & am) - k->io_count) & am;
        RV(k, R_RCX) = (RV(k, R_RCX) & ~am) | cx;
        done = (cx == 0);
    }
    if (done) RV(k, R_RIP) += k->io_len;                      /* else: the next entry re-runs it (another exit) */
    k->dirty = TRUE;
}
/* ★§whpx-fuse (12-15 · 할 일 A3 — kvm.c §pit-fuse's peer) — after a single IN/OUT exit to one of the fused ports, the simple
 *   instructions that follow run here too, so «latch · read · read» (Win98's counter-0 read) · «out 70h · in 71h» (XP's RTC) ·
 *   «out 80h» delay loops cost one exit instead of one per IN/OUT.  WHPX has no coalesced ports and no kernel 8254/8259, so this
 *   is the one of Linux's three ways that carries over.  Ports: 8254 (40–43h) · RTC (70–71h) · POST/delay (80h).  Instructions:
 *   jmp $+2 · nop · mov ah,al · mov al,ah · xchg ah,al · mov al,ib · mov ax,iw · pushfw+popfw (XP HAL's RTC delay) · in al,ib / out ib,al
 *   (those ports) · loop rel8 back into the run.  Stops at anything
 *   else · ≤ 64 IN/OUT.  The exit has already retired the first one (§whpx-io-eager: RIP past it · an IN's AL set).  Conditions:
 *   CPL ≤ IOPL (§fuse-iopl) or real mode · not V86 · TF off · no guest DR7 breakpoints · no leaf BP armed · not long mode.  An interrupt due between
 *   them comes a few instructions late (ns).  The bytes = the exit's own 16 (no translation) — the run stops where they end.
 *   WHPX_IO_FUSE=0 = off. */
static BOOLEAN g_leaf_armed;
static UINT64 g_fuse_io, g_fuse_exits, g_fc_exits;   /* g_fc_exits: §fuse-call reached another IN/OUT */
/* E1h — Award's ISA delay port (POST «mov cx,5000h · out e1,al ×3 · loop» · SiS 471 scratch) · KVM coalesces it (kvm_coalesced_pio_port) */
/* + §fuse-dac (12-19) — the DAC's write index · data (3C8 · 3C9): registers only (no maps · no wakes) — DOS Quake's palette loop
 *   («out 3c8 · 768 × out 3c9» from ring 3) was half its timedemo on WHPX (KVM coalesces them: kvm_coalesced_pio_port). */
static inline BOOLEAN fuse_port(UINT16 p) { return (p >= 0x40 && p <= 0x43) || p == 0x70 || p == 0x71 || p == 0x80 || p == 0xE1 || p == 0x3C8 || p == 0x3C9; }
/* The exit's own IN may also be a KBC read (60h · 64h — Award's poll «in al,64 · out e1,al · test al,1 · jnz · loop»): the run
 * after it goes on to the E1h delay and stops at the next KBC read — one exit per poll, as on KVM (E1h coalesced), never faster. */
static inline BOOLEAN fuse_start_port(UINT16 p, BOOLEAN in) { return fuse_port(p) || (in && (p == 0x60 || p == 0x64)); }
/* 8-bit flag results (AF: logic ops leave it — undefined on the CPU) */
#define FL_CSZPO_ ((1ull << 0) | (1ull << 2) | (1ull << 6) | (1ull << 7) | (1ull << 11))
static inline UINT64 fl_szp8(UINT64 f, UINT8 r)
{
    f &= ~((1ull << 2) | (1ull << 6) | (1ull << 7));
    if (!(__builtin_popcount(r) & 1)) f |= 1ull << 2;
    if (!r) f |= 1ull << 6;
    if (r & 0x80) f |= 1ull << 7;
    return f;
}
static inline UINT64 fl_logic8(UINT64 f, UINT8 r) { return fl_szp8(f & ~((1ull << 0) | (1ull << 11)), r); }
static inline UINT64 fl_sub8(UINT64 f, UINT8 a, UINT8 b, BOOLEAN keep_cf)
{
    const UINT8 r = (UINT8)(a - b);
    f &= ~((keep_cf ? 0 : 1ull << 0) | (1ull << 4) | (1ull << 11));
    if (!keep_cf && a < b) f |= 1ull << 0;
    if ((a ^ b ^ r) & 0x10) f |= 1ull << 4;
    if ((a ^ b) & (a ^ r) & 0x80) f |= 1ull << 11;
    return fl_szp8(f, r);
}
/* ★§fuse-call (12-19) — the run goes on through `ret` · `call` · `push`: DJGPP's libc reads the 8254 with out-of-line functions
 *   (uclock: «push 0 · push 43h · call outportb · push 40h · call inportb · mov ebx,eax · push 40h · call inportb» ·
 *   outportb = «mov dx,[esp+4] · mov al,[esp+8] · out dx,al · ret» · inportb = «mov dx,[esp+4] · in al,dx · and eax,0FFh · ret»)
 *   — DOS Quake (ring 3 · IOPL 3) does it ~55 000 times/s: three exits each (Trio64 HV demo1 476 fps · Linux 1006 with the 8254 in
 *   its kernel) — and its palette loop «movzx eax,byte [edi+esi] · mov ecx,ebx · sar eax,cl · mov edx,3c9h · out dx,al · inc edi ·
 *   cmp edi,2ffh · jle» (§fuse-dac · 768 exits a palette · half the timedemo).  Only: protected mode · 32-bit code and stack (CS.D ·
 *   SS.B) · A20 open · expand-up SS · CPL ≤ IOPL.  Code · stack · data through §fuse-walk at the CPU's own privilege (a page it would
 *   fault on, or a segment limit: stop there — the CPU takes it) · RAM pages only · writes (stack slots only) by mem_write32 (the
 *   JIT's write notes).  Instructions: nop · ret · push ib/id · call rel32 · jmp/jcc rel8 · mov r32,r32 · mov r32,id ·
 *   mov r8/r16/r32,[esp+d8] · movzx r32,r/m8 (32-bit ModRM · DS/SS) · inc/dec r32 · add/sub/cmp r32,imm · xor r32,r32 · and eax,id ·
 *   shl/shr/sar r32,cl · in al,dx / out dx,al / in al,ib / out ib,al (the fused ports) — flags as the CPU's (an undefined one is
 *   left).  Stops at anything else · ≤ 8192 instructions · ≤ 1024 IN/OUT (an interrupt waits ≤ ~0.2 ms).  WHPX_FUSE_CALL=0 = off.
 *   12-19 · Trio64 DOS Quake HV demo1 476 → 1085–1139 fps (Linux 1006). */
/* §fuse-walk — the guest's 2-level page walk here (WHvTranslateGva is a hypercall: ~30 of them made a §fuse-call exit cost ~100 µs,
 *   12-19 · Trio64 Quake 476 → 461 fps).  Only the plain case: no PAE · A20 open · present entries with A already set (and D for a
 *   write) — it sets no bits, so anything else goes to the hypervisor's walk.  Rights as the CPU: U/S at CPL 3 · R/W for a write
 *   at CPL 3 or with CR0.WP. */
static BOOLEAN fuse_walk(wv_t *k, UINT64 lin, BOOLEAN wr, UINT64 *gpa)
{
    const UINT64 cr0 = RV(k, R_CR0), cr4 = RV(k, R_CR4);
    if ((cr4 & (1ull << 5)) || g_a20_mask != A20_MASK_OPEN) return gva_to_gpa(lin, wr, gpa);
    const UINT32 l = (UINT32)lin, pdea = ((UINT32)RV(k, R_CR3) & ~0xFFFu) + (l >> 22) * 4;
    if (!gpa_in_ram(pdea, 4)) return gva_to_gpa(lin, wr, gpa);
    const UINT32 pde = mem_read32(pdea);
    UINT32 rw, us;
    if (!(pde & 1) || !(pde & 0x20)) return gva_to_gpa(lin, wr, gpa);
    if ((pde & 0x80) && (cr4 & (1ull << 4))) {                         /* 4 MB page */
        if ((pde & 0x003FE000u) || (wr && !(pde & 0x40))) return gva_to_gpa(lin, wr, gpa);
        rw = pde & 2; us = pde & 4; *gpa = (pde & 0xFFC00000u) | (l & 0x3FFFFFu);
    } else {
        const UINT32 ptea = (pde & ~0xFFFu) + ((l >> 12) & 0x3FF) * 4;
        if (!gpa_in_ram(ptea, 4)) return gva_to_gpa(lin, wr, gpa);
        const UINT32 pte = mem_read32(ptea);
        if (!(pte & 1) || !(pte & 0x20) || (wr && !(pte & 0x40))) return gva_to_gpa(lin, wr, gpa);
        rw = pde & pte & 2; us = pde & pte & 4; *gpa = (pte & ~0xFFFu) | (l & 0xFFFu);
    }
    const BOOLEAN user = k->r[R_SS].Segment.DescriptorPrivilegeLevel == 3;
    if (user && !us) return FALSE;
    if (wr && !rw && (user || (cr0 & (1ull << 16)))) return FALSE;
    return TRUE;
}
/* the pages one fused run has walked (read · write: 4 each) — the run writes nothing but stack slots, never a page table */
static struct { UINT64 lpg, gpg; } g_fc_tc[2][4];
static UINT32 g_fc_tc_n[2];
static BOOLEAN fc_lin(wv_t *k, UINT64 lin, BOOLEAN wr, UINT32 n, UINT8 **p)
{
    UINT64 gpa;
    if ((lin & (PGSZ - 1)) + n > PGSZ) return FALSE;                 /* (a straddling access: leave it to the CPU) */
    if (RV(k, R_CR0) >> 31) {
        const UINT64 lpg = lin & ~(PGSZ - 1); const int w = wr ? 1 : 0; UINT32 i, m = g_fc_tc_n[w] < 4 ? g_fc_tc_n[w] : 4;
        for (i = 0; i < m && g_fc_tc[w][i].lpg != lpg; i++) {}
        if (i < m) gpa = g_fc_tc[w][i].gpg | (lin & (PGSZ - 1));
        else {
            if (!fuse_walk(k, lin, wr, &gpa)) return FALSE;
            g_fc_tc[w][g_fc_tc_n[w]++ & 3].lpg = lpg; g_fc_tc[w][(g_fc_tc_n[w] - 1) & 3].gpg = gpa & ~(PGSZ - 1);
        }
    } else gpa = lin & 0xFFFFFFFFull;
    if (gpa >> 32 || !gpa_in_ram((UINT32)gpa, n)) return FALSE;
    UINT8 *q = phys_ptr(gpa, wr);
    if (!q || phys_ptr(gpa + n - 1, wr) != q + n - 1) return FALSE;
    *p = wr ? (UINT8 *)(UINTN)gpa : q;                                /* a write: hand back the gpa (mem_write32 does it) */
    return TRUE;
}
static BOOLEAN fc_stack(wv_t *k, UINT32 esp, BOOLEAN wr, UINT32 *val)
{
    const WHV_X64_SEGMENT_REGISTER *ss = &k->r[R_SS].Segment;
    if ((UINT64)esp + 3 > ss->Limit) return FALSE;
    UINT8 *p;
    if (!fc_lin(k, ss->Base + esp, wr, 4, &p)) return FALSE;
    if (wr) mem_write32((UINT32)(UINTN)p, *val); else memcpy(val, p, 4);
    return TRUE;
}
/* 32-bit flags (AF from bit 3's carry · PF from the low byte) */
#define FL_C 0x1ull
#define FL_P 0x4ull
#define FL_A 0x10ull
#define FL_Z 0x40ull
#define FL_S 0x80ull
#define FL_O 0x800ull
static inline UINT64 fl_szp32(UINT64 f, UINT32 r)
{
    f &= ~(FL_P | FL_Z | FL_S);
    if (!(__builtin_popcount(r & 0xFF) & 1)) f |= FL_P;
    if (!r) f |= FL_Z;
    if (r & 0x80000000u) f |= FL_S;
    return f;
}
static inline UINT64 fl_add32(UINT64 f, UINT32 a, UINT32 b, UINT32 r, BOOLEAN keep_cf)
{
    f &= ~((keep_cf ? 0 : FL_C) | FL_A | FL_O);
    if (!keep_cf && r < a) f |= FL_C;
    if ((a ^ b ^ r) & 0x10) f |= FL_A;
    if (~(a ^ b) & (a ^ r) & 0x80000000u) f |= FL_O;
    return fl_szp32(f, r);
}
static inline UINT64 fl_sub32(UINT64 f, UINT32 a, UINT32 b, UINT32 r, BOOLEAN keep_cf)
{
    f &= ~((keep_cf ? 0 : FL_C) | FL_A | FL_O);
    if (!keep_cf && a < b) f |= FL_C;
    if ((a ^ b ^ r) & 0x10) f |= FL_A;
    if ((a ^ b) & (a ^ r) & 0x80000000u) f |= FL_O;
    return fl_szp32(f, r);
}
static inline BOOLEAN fl_cc(UINT64 f, int cc)
{
    const BOOLEAN c = f & FL_C, z = (f & FL_Z) != 0, s = (f & FL_S) != 0, o = (f & FL_O) != 0, p = (f & FL_P) != 0;
    BOOLEAN r;
    switch (cc >> 1) {
    case 0: r = o; break;  case 1: r = c; break;  case 2: r = z; break;  case 3: r = c || z; break;
    case 4: r = s; break;  case 5: r = p; break;  case 6: r = s != o; break; default: r = z || (s != o); break;
    }
    return (cc & 1) ? !r : r;
}
/* a 32-bit ModRM memory operand (no prefixes) → segment-checked linear address · its length (ModRM + SIB + disp) */
static BOOLEAN fc_ea(wv_t *k, const UINT64 *g, const UINT8 *b, UINT32 nb, UINT32 size, UINT64 *lin, UINT32 *len)
{
    const UINT8 mr = b[0], mod = mr >> 6; UINT32 l = 1, off = 0; int base = mr & 7, idx = -1, sc = 0;
    if (mod == 3) return FALSE;
    if (base == 4) {
        if (nb < 2) return FALSE;
        const UINT8 sib = b[1]; l = 2; sc = sib >> 6; idx = (sib >> 3) & 7; if (idx == 4) idx = -1; base = sib & 7;
        if (base == 5 && mod == 0) base = -1;
    } else if (base == 5 && mod == 0) base = -1;
    if (base < 0 || mod == 2) { if (nb < l + 4) return FALSE; off = (UINT32)b[l] | (UINT32)b[l + 1] << 8 | (UINT32)b[l + 2] << 16 | (UINT32)b[l + 3] << 24; l += 4; }
    else if (mod == 1) { if (nb < l + 1) return FALSE; off = (UINT32)(INT32)(INT8)b[l]; l += 1; }
    if (base >= 0) off += (UINT32)g[base];
    if (idx >= 0) off += (UINT32)g[idx] << sc;
    const WHV_X64_SEGMENT_REGISTER *sg = &k->r[(base == 4 || base == 5) ? R_SS : R_DS].Segment;
    if (!sg->Present) return FALSE;                                     /* (a null · unusable selector: the CPU faults) */
    if ((sg->SegmentType & 0x8) == 0 && (sg->SegmentType & 0x4)) return FALSE;   /* expand-down data: leave it to the CPU */
    if ((UINT64)off + size - 1 > sg->Limit) return FALSE;
    *lin = sg->Base + off; *len = l;
    return TRUE;
}
static int fc_run(wv_t *k, UINT64 *g, UINT32 *eip, UINT64 *rfl, UINT32 *nio)
{
    const WHV_X64_SEGMENT_REGISTER *cs = &k->r[R_CS].Segment;
    int ninsn = 0;
    for (int step = 0; step < 8192 && *nio < 1024; step++) {     /* (Quake's 768-byte palette loop: ~6 k instructions · ~0.1 ms) */
        UINT8 b[16], *p; UINT32 nb = 0;
        while (nb < sizeof b && (UINT64)*eip + nb <= cs->Limit) {     /* up to the page end, then the next page */
            const UINT64 lin = cs->Base + *eip + nb;
            UINT32 c = (UINT32)(PGSZ - (lin & (PGSZ - 1))); if (c > sizeof b - nb) c = sizeof b - nb;
            if ((UINT64)*eip + nb + c - 1 > cs->Limit) c = (UINT32)(cs->Limit - *eip - nb + 1);
            if (!fc_lin(k, lin, FALSE, c, &p)) break;
            memcpy(b + nb, p, c); nb += c;
        }
        if (nb < 1) break;
        UINT32 esp = (UINT32)g[R_RSP], v32, len;
        const UINT8 o = b[0];
        if (o == 0x90) len = 1;
        else if (o == 0xC3) {                                                                         /* ret */
            if (!fc_stack(k, esp, FALSE, &v32)) break;
            g[R_RSP] = (g[R_RSP] & ~0xFFFFFFFFull) | (UINT32)(esp + 4); *eip = v32; ninsn++; continue; }
        else if ((o == 0x6A && nb >= 2) || (o == 0x68 && nb >= 5)) {                                 /* push ib · push id */
            v32 = o == 0x6A ? (UINT32)(INT32)(INT8)b[1] : (UINT32)b[1] | (UINT32)b[2] << 8 | (UINT32)b[3] << 16 | (UINT32)b[4] << 24;
            if (!fc_stack(k, esp - 4, TRUE, &v32)) break;
            g[R_RSP] = (g[R_RSP] & ~0xFFFFFFFFull) | (UINT32)(esp - 4); len = o == 0x6A ? 2 : 5; }
        else if (o == 0xE8 && nb >= 5) {                                                              /* call rel32 */
            const UINT32 rel = (UINT32)b[1] | (UINT32)b[2] << 8 | (UINT32)b[3] << 16 | (UINT32)b[4] << 24;
            v32 = *eip + 5;
            if (!fc_stack(k, esp - 4, TRUE, &v32)) break;
            g[R_RSP] = (g[R_RSP] & ~0xFFFFFFFFull) | (UINT32)(esp - 4); *eip = v32 + rel; ninsn++; continue; }
        else if ((o == 0x89 || o == 0x8B) && nb >= 2 && (b[1] >> 6) == 3) {                          /* mov r32,r32 */
            const int r = (b[1] >> 3) & 7, m = b[1] & 7, dst = o == 0x89 ? m : r, src = o == 0x89 ? r : m;
            g[dst] = (UINT32)g[src]; len = 2; }                       /* (a 32-bit write zero-extends — not long mode) */
        else if (((o == 0x66 && nb >= 6 && b[1] == 0x8B) || ((o == 0x8B || o == 0x8A) && nb >= 4))) {   /* mov r,[esp+d8] */
            const UINT32 q = o == 0x66 ? 1 : 0; const UINT8 op = b[q], mr = b[q + 1];
            if ((mr >> 6) != 1 || (mr & 7) != 4 || b[q + 2] != 0x24) break;
            if (!fc_stack(k, esp + (UINT32)(INT32)(INT8)b[q + 3], FALSE, &v32)) break;
            const int r = (mr >> 3) & 7;
            if (op == 0x8A) {
                if (r < 4) g[r] = (g[r] & ~0xFFull) | (v32 & 0xFF);
                else g[r - 4] = (g[r - 4] & ~0xFF00ull) | (UINT64)(v32 & 0xFF) << 8;
            } else if (q) g[r] = (g[r] & ~0xFFFFull) | (v32 & 0xFFFF);
            else g[r] = v32;
            len = q + 4; }
        else if (o == 0xEC || o == 0xEE || ((o == 0xE4 || o == 0xE6) && nb >= 2)) {                  /* in/out al (fused ports) */
            const UINT16 pt = (o == 0xEC || o == 0xEE) ? (UINT16)g[R_RDX] : b[1];
            if (!fuse_port(pt)) break;
            ioport_io_t io = { .port = pt, .is_in = (o == 0xEC || o == 0xE4), .size = 1 };
            RV(k, R_RAX) = g[R_RAX];
            ioport_dispatch(&io);
            g[R_RAX] = RV(k, R_RAX); (*nio)++; len = (o == 0xEC || o == 0xEE) ? 1 : 2; }
        else if (o >= 0x40 && o <= 0x4F) {                                                            /* inc · dec r32 */
            const int r = o & 7; const UINT32 a = (UINT32)g[r], x = o < 0x48 ? a + 1 : a - 1;
            *rfl = o < 0x48 ? fl_add32(*rfl, a, 1, x, TRUE) : fl_sub32(*rfl, a, 1, x, TRUE);
            g[r] = x; len = 1; }
        else if (o >= 0xB8 && o <= 0xBF && nb >= 5) {                                                 /* mov r32,id */
            g[o & 7] = (UINT32)b[1] | (UINT32)b[2] << 8 | (UINT32)b[3] << 16 | (UINT32)b[4] << 24; len = 5; }
        else if (o >= 0x70 && o <= 0x7F && nb >= 2) {                                                 /* jcc rel8 */
            *eip += 2; if (fl_cc(*rfl, o & 0xF)) *eip += (UINT32)(INT32)(INT8)b[1]; ninsn++; continue; }
        else if (o == 0xEB && nb >= 2) { *eip += 2 + (UINT32)(INT32)(INT8)b[1]; ninsn++; continue; }   /* jmp rel8 */
        else if ((o == 0x31 || o == 0x33) && nb >= 2 && (b[1] >> 6) == 3) {                          /* xor r32,r32 */
            const int r = (b[1] >> 3) & 7, m = b[1] & 7, dst = o == 0x31 ? m : r;
            const UINT32 x = (UINT32)g[r] ^ (UINT32)g[m];
            g[dst] = x; *rfl = fl_szp32(*rfl & ~(FL_C | FL_O), x); len = 2; }                      /* (AF: undefined — left) */
        else if ((o == 0x81 || o == 0x83) && nb >= (o == 0x81 ? 6u : 3u) && (b[1] >> 6) == 3 &&
                 (((b[1] >> 3) & 7) == 0 || ((b[1] >> 3) & 7) == 5 || ((b[1] >> 3) & 7) == 7)) {   /* add · sub · cmp r32,imm */
            const int r = b[1] & 7, op = (b[1] >> 3) & 7; const UINT32 a = (UINT32)g[r];
            const UINT32 im = o == 0x81 ? (UINT32)b[2] | (UINT32)b[3] << 8 | (UINT32)b[4] << 16 | (UINT32)b[5] << 24 : (UINT32)(INT32)(INT8)b[2];
            const UINT32 x = op == 0 ? a + im : a - im;
            *rfl = op == 0 ? fl_add32(*rfl, a, im, x, FALSE) : fl_sub32(*rfl, a, im, x, FALSE);
            if (op != 7) g[r] = x;
            len = o == 0x81 ? 6 : 3; }
        else if (o == 0x0F && nb >= 3 && b[1] == 0xB6) {                                             /* movzx r32,r/m8 */
            const int r = (b[2] >> 3) & 7; UINT32 l2; UINT8 v8;
            if ((b[2] >> 6) == 3) { const int m = b[2] & 7; v8 = m < 4 ? (UINT8)g[m] : (UINT8)(g[m - 4] >> 8); l2 = 1; }
            else { UINT64 lin; UINT8 *q; if (!fc_ea(k, g, b + 2, nb - 2, 1, &lin, &l2) || !fc_lin(k, lin, FALSE, 1, &q)) break; v8 = *q; }
            g[r] = v8; len = 2 + l2; }
        else if (o == 0xD3 && nb >= 2 && (b[1] >> 6) == 3 &&
                 (((b[1] >> 3) & 7) == 4 || ((b[1] >> 3) & 7) == 5 || ((b[1] >> 3) & 7) == 7)) {   /* shl · shr · sar r32,cl */
            const int r = b[1] & 7, op = (b[1] >> 3) & 7; const UINT32 a = (UINT32)g[r], c = (UINT32)g[R_RCX] & 31;
            if (c) {
                UINT32 x; BOOLEAN cf;
                if (op == 4) { x = a << c; cf = (a >> (32 - c)) & 1; }
                else if (op == 5) { x = a >> c; cf = (a >> (c - 1)) & 1; }
                else { x = (UINT32)((INT32)a >> c); cf = ((UINT32)((INT32)a >> (c - 1))) & 1; }
                UINT64 f = fl_szp32(*rfl & ~FL_C, x) | (cf ? FL_C : 0);
                if (c == 1) {                                            /* OF: defined for a 1-bit shift (else left) */
                    f &= ~FL_O;
                    if ((op == 4 && (((x >> 31) & 1) != (UINT32)cf)) || (op == 5 && (a >> 31))) f |= FL_O;
                }
                *rfl = f; g[r] = x;
            }
            len = 2; }
        else if (o == 0x25 && nb >= 5) {                                                              /* and eax,id */
            const UINT32 r = (UINT32)g[R_RAX] & ((UINT32)b[1] | (UINT32)b[2] << 8 | (UINT32)b[3] << 16 | (UINT32)b[4] << 24);
            g[R_RAX] = r;
            UINT64 f = *rfl & ~((1ull << 0) | (1ull << 11));
            f = fl_szp8(f, (UINT8)r) & ~((1ull << 6) | (1ull << 7));
            if (!r) f |= 1ull << 6;
            if (r & 0x80000000u) f |= 1ull << 7;
            *rfl = f; len = 5; }
        else break;
        *eip += len; ninsn++;
    }
    return ninsn;
}
static int w_io_fuse(vcpu_t *v, UINT16 port, BOOLEAN is_in)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("WHPX_IO_FUSE"); on = !(e && e[0] == '0'); }
    if (!on || !fuse_start_port(port, is_in)) return 0;
    wv_t *k = WV(v);
    static int dbg_port = -2;                                  /* WHPX_FUSE_DBG=p:<hex> — that port only */
    if (dbg_port == -2) { const char *e = getenv("WHPX_FUSE_DBG"); dbg_port = e && e[0] == 'p' && e[1] == ':' ? (int)strtol(e + 2, NULL, 16) : -1; }
    {   static int dbg = -1; static UINT32 said;                /* WHPX_FUSE_DBG=1 — the first 12 candidates, why or why not */
        if (dbg < 0) { const char *e = getenv("WHPX_FUSE_DBG"); dbg = e && (e[0] == '1' || e[0] == 'p'); }
        if (dbg && said < 12 && (dbg_port < 0 || port == dbg_port)) { said++;
            serial_printf("[whpx-fuse] port %x str %d leaf %d rfl %lx dr7 %lx efer %lx cr0 %lx ssdpl %d rip %lx\n", (UINT64)port,
                          (INT64)k->io_str, (INT64)g_leaf_armed, RV(k, R_RFL), RV(k, R_DR7), RV(k, R_EFER), RV(k, R_CR0),
                          (INT64)k->r[R_SS].Segment.DescriptorPrivilegeLevel, RV(k, R_RIP)); } }
    if (k->io_str || g_leaf_armed) return 0;
    const UINT64 rfl0 = RV(k, R_RFL);
    if ((rfl0 & ((1ull << 8) | (1ull << 17))) || (RV(k, R_DR7) & 0xFFu) || (RV(k, R_EFER) & (1ull << 10))) return 0;
    /* ★§fuse-iopl (12-19) — protected mode: CPL ≤ IOPL, as the CPU's own IN/OUT check (the TSS I/O bitmap is read only when CPL > IOPL).
     *   It was CPL 0 only — DOS Quake (DJGPP · ring 3 under DPMI · IOPL 3) reads the 8254 from ring 3. */
    if ((RV(k, R_CR0) & 1) && k->r[R_SS].Segment.DescriptorPrivilegeLevel > ((rfl0 >> 12) & 3)) return 0;
    const BOOLEAN d32 = k->r[R_CS].Segment.Default;
    /* the bytes at RIP (past the IN/OUT already) — WHPX gives none with an I/O exit (InstructionByteCount 0, measured 12-15):
     *   read them, RAM pages only (a page that is not plain RAM: no fusing).  Paging on = one WHvTranslateGva per page. */
    /* + up to 16 bytes BEFORE RIP: a delay loop jumps back to the IN/OUT that exited (Award POST «out e1,al · loop $-2»). */
    UINT8 fb[48]; const UINT8 *b = fb; UINT32 n = 0, pre = 0;
    {   const UINT64 ip = d32 ? (UINT32)RV(k, R_RIP) : (UINT16)RV(k, R_RIP);
        const BOOLEAN pg = (RV(k, R_CR0) >> 31) & 1;
        for (int tries = 0; tries < 2; tries++) {
            pre = tries ? 0 : (ip < 16 ? (UINT32)ip : 16u);
            const UINT64 lin0 = k->r[R_CS].Segment.Base + ip - pre;
            n = 0;
            while (n < sizeof fb) {
                const UINT64 lin = lin0 + n;
                UINT32 chunk = (UINT32)(PGSZ - (lin & (PGSZ - 1))); if (chunk > sizeof fb - n) chunk = sizeof fb - n;
                UINT64 gpa = lin & 0xFFFFFFFFull;
                if (pg && !fuse_walk(k, lin, FALSE, &gpa)) break;   /* §fuse-walk */
                const UINT8 *p0 = phys_ptr(gpa, FALSE);
                if (!p0 || phys_ptr(gpa + chunk - 1, FALSE) != p0 + chunk - 1) break;
                memcpy(fb + n, p0, chunk); n += chunk;
            }
            if (n >= pre + 2) break;                           /* (the page before RIP not RAM: try without the bytes before) */
        }
        if (n < pre + 2) return 0;
    }
    {   static int dbg = -1; static UINT32 said;                /* WHPX_FUSE_DBG=1 — the bytes after (first 24 of the RTC/8254 ports) */
        if (dbg < 0) { const char *e = getenv("WHPX_FUSE_DBG"); dbg = e && (e[0] == '1' || e[0] == 'p'); }
        if (dbg && said < 24 && port != 0x80 && (dbg_port < 0 || port == dbg_port)
            && (getenv("WHPX_FUSE_DBG")[1] != 'k' || RV(k, R_RIP) >= 0x80000000ull)) { said++;   /* =1k: kernel RIPs only */ char hx[40]; int o = 0; hx[0] = 0;
            for (UINT32 i = pre; i < n && i < pre + 12; i++) o += snprintf(hx + o, sizeof hx - o, "%02x", fb[i]);
            serial_printf("[whpx-fuse] port %x in %d rip %lx d32 %d next %a\n", (UINT64)port, (INT64)is_in, RV(k, R_RIP), (INT64)d32, (UINT64)(UINTN)hx); } }
    UINT64 rax = RV(k, R_RAX), rcx = RV(k, R_RCX), rfl = rfl0;
    UINT64 rbx = RV(k, R_RBX);
    UINT32 off = pre, nio = 0, ninsn = 0;
    for (int step = 0; step < 256 && nio < 64; step++) {
        if (off >= n) break;
        const UINT8 o = b[off], o1 = off + 1 < n ? b[off + 1] : 0;
        const BOOLEAN two = off + 1 < n;
        if (o == 0x90) { off += 1; }
        else if (!two) break;
        else if ((o == 0xEB || o == 0xE3) && o1 == 0x00) off += 2;                                    /* jmp $+2 · jcxz $+2 (Award) */
        else if (o == 0x87 && o1 == 0xDB) off += 2;                                                   /* xchg bx,bx */
        else if (o == 0x8A && o1 == 0xC3) { rax = (rax & ~0xFFull) | (rbx & 0xFF); off += 2; }        /* mov al,bl */
        else if (o == 0x22 && o1 == 0xE0) {                                                           /* and ah,al */
            const UINT8 r = (UINT8)((rax >> 8) & rax & 0xFF);
            rax = (rax & ~0xFF00ull) | ((UINT64)r << 8); rfl = fl_logic8(rfl, r); off += 2; }
        else if (o == 0xA8) { rfl = fl_logic8(rfl, (UINT8)(rax & o1)); off += 2; }                   /* test al,ib */
        else if (o == 0x24) { rax &= ~0xFFull | o1; rfl = fl_logic8(rfl, (UINT8)rax); off += 2; }     /* and al,ib */
        else if (o == 0x3C) { rfl = fl_sub8(rfl, (UINT8)rax, o1, FALSE); off += 2; }                 /* cmp al,ib */
        else if (o == 0xFE && o1 == 0xCC) {                                                           /* dec ah (CF kept) */
            const UINT8 a8 = (UINT8)(rax >> 8); rfl = fl_sub8(rfl, a8, 1, TRUE);
            rax = (rax & ~0xFF00ull) | ((UINT64)(UINT8)(a8 - 1) << 8); off += 2; }
        else if (o == 0xFE && o1 == 0xCB) {                                                           /* dec bl (CF kept) */
            const UINT8 a8 = (UINT8)rbx; rfl = fl_sub8(rfl, a8, 1, TRUE);
            rbx = (rbx & ~0xFFull) | (UINT8)(a8 - 1); off += 2; }
        else if (o == 0x74 || o == 0x75) {                                                            /* jz · jnz rel8 */
            const BOOLEAN zf = (rfl >> 6) & 1, take = (o == 0x74) ? zf : !zf;
            const INT64 tgt = (INT64)off + 2 + (INT8)o1;
            if (take && (tgt < 0 || tgt >= (INT64)n)) break;   /* out of the bytes we hold — the CPU takes it (our flags are in) */
            off = take ? (UINT32)tgt : off + 2; }
        else if (o == 0x66 && o1 == 0x9C && off + 3 < n && b[off + 2] == 0x66 && b[off + 3] == 0x9D) off += 4;   /* pushfw · popfw (XP HAL's delay — a no-op pair; the dead word below SP is not restored) */
        else if (o == 0x8A && o1 == 0xC4) { rax = (rax & ~0xFFull) | ((rax >> 8) & 0xFF); off += 2; }   /* mov al,ah */
        else if (o == 0xB0) { rax = (rax & ~0xFFull) | o1; off += 2; }                             /* mov al,ib */
        else if (((d32 && o == 0x66 && o1 == 0xB8) || (!d32 && o == 0xB8)) && off + (d32 ? 3u : 2u) < n) {   /* mov ax,iw */
            const UINT32 q = off + (d32 ? 2u : 1u); rax = (rax & ~0xFFFFull) | b[q] | ((UINT64)b[q + 1] << 8); off = q + 2; }
        else if ((o == 0x8A && o1 == 0xE0) || (o == 0x88 && o1 == 0xC4)) { rax = (rax & ~0xFF00ull) | ((rax & 0xFF) << 8); off += 2; }   /* mov ah,al */
        else if (o == 0x86 && (o1 == 0xE0 || o1 == 0xC4)) {                                           /* xchg ah,al */
            rax = (rax & ~0xFFFFull) | ((rax & 0xFF) << 8) | ((rax >> 8) & 0xFF); off += 2; }
        else if ((o == 0xE4 || o == 0xE6) && fuse_port(o1)) {                                        /* in al,ib · out ib,al */
            ioport_io_t io = { .port = o1, .is_in = (o == 0xE4), .size = 1 };
            RV(k, R_RAX) = rax;
            ioport_dispatch(&io);                              /* IN: AL of the cached RAX · OUT: reads AL */
            rax = RV(k, R_RAX); off += 2; nio++;
        } else if (o == 0xE2) {                                                                        /* loop rel8 */
            const UINT64 m = d32 ? 0xFFFFFFFFull : 0xFFFFull;
            const UINT64 cx = ((rcx & m) - 1) & m;
            const INT64 tgt = (INT64)off + 2 + (INT8)o1;
            if (cx && (tgt < 0 || tgt >= (INT64)off)) break;  /* a jump out of the bytes we hold — leave it to the CPU */
            rcx = (rcx & ~m) | cx;
            off = cx ? (UINT32)tgt : off + 2;
        } else break;
        ninsn++;
    }
    /* §fuse-call — on past what the loop knows: ret · call · push (DJGPP's inportb/outportb) */
    UINT32 fc_n = 0;
    if ((RV(k, R_CR0) & 1) && d32 && k->r[R_SS].Segment.Default && !(k->r[R_SS].Segment.SegmentType & 4) &&
        g_a20_mask == A20_MASK_OPEN && nio < 64) {
        static int fc_on = -1;
        if (fc_on < 0) { const char *e = getenv("WHPX_FUSE_CALL"); fc_on = !(e && e[0] == '0'); }
        if (fc_on) {
            UINT64 g[8]; for (int i = 0; i < 8; i++) g[i] = RV(k, R_RAX + i);
            g[R_RAX] = rax; g[R_RCX] = rcx; g[R_RBX] = rbx;
            UINT32 eip = (UINT32)(RV(k, R_RIP) + (INT64)off - (INT64)pre), nio0 = nio;
            UINT64 rfl2 = rfl;
            g_fc_tc_n[0] = g_fc_tc_n[1] = 0;
            const int m = fc_run(k, g, &eip, &rfl2, &nio);
            /* ★kept whenever it ran anything — never dropped: «ret · push» writes the slot the return address was in, so the
             *   state before it is gone (each instruction boundary is a state the CPU could stop at) */
            if (m > 0) {
                for (int i = 0; i < 8; i++) RV(k, R_RAX + i) = g[i];
                RV(k, R_RIP) = eip; RV(k, R_RFL) = rfl2; k->dirty = TRUE;
                fc_n = (UINT32)m;
                if (nio) { g_fuse_io += nio; g_fuse_exits++; }
                if (nio > nio0 && ((++g_fc_exits & (g_fc_exits - 1)) == 0) && g_fc_exits >= 1024)
                    engine_log("[whpx] §fuse-call: exit %lu 번이 ret · call 너머의 IN/OUT 까지 (exit 아낌 · 이음 전체 %lu 번 · IN/OUT %lu 개)\n",
                                  g_fc_exits, g_fuse_exits, g_fuse_io);
                return (int)(ninsn + fc_n) + 1;
            }
        }
    }
    if (!nio) {                                                /* no further IN/OUT — the cache untouched: the CPU runs them itself */
        static UINT32 said;                                    /* WHPX_FUSE_DBG=p:<hex> — what stopped it (the bytes from RIP-pre) */
        if (dbg_port >= 0 && port == dbg_port && said < 16 && ((++said, 1))) {
            char hx[100]; int o = 0; hx[0] = 0;
            for (UINT32 i = 0; i < n && i < 40; i++) o += snprintf(hx + o, sizeof hx - o, i == pre ? "|%02x" : "%02x", fb[i]);
            serial_printf("[whpx-fuse] port %x 못 이음 · cs:ip %x:%lx · 멈춘 곳 +%d · %a\n", (UINT64)port, (UINT64)k->r[R_CS].Segment.Selector,
                          RV(k, R_RIP), (INT64)off - (INT64)pre, (UINT64)(UINTN)hx);
        }
        return 0;
    }
    UINT64 rip = RV(k, R_RIP) + (INT64)off - (INT64)pre;        /* (a loop may end before RIP — off < pre) */
    if (!d32) rip &= 0xFFFF;
    RV(k, R_RIP) = rip; RV(k, R_RAX) = rax; RV(k, R_RCX) = rcx; RV(k, R_RBX) = rbx; RV(k, R_RFL) = rfl; k->dirty = TRUE;
    g_fuse_io += nio; g_fuse_exits++;
    if ((g_fuse_exits & (g_fuse_exits - 1)) == 0 && g_fuse_exits >= 1024)
        engine_log("[whpx] §whpx-fuse: exit %lu 번에 IN/OUT %lu 개를 이어 실행 (exit 아낌)\n", g_fuse_exits, g_fuse_io);
    return (int)ninsn + 1;
}
static vm_io_info_t w_get_io_info(vcpu_t *v)
{
    wv_t *k = WV(v); vm_io_info_t io = {0};
    io.port = k->io_port; io.is_in = k->io_in; io.size = k->io_size;
    io.is_rep = k->io_count > 1; io.is_str = FALSE; io.count = k->io_count;
    io.addr_size = 2; io.seg = VM_SEG_DS; io.next_rip = RV(k, R_RIP);
    return io;
}
static void w_complete_io_read(vcpu_t *v, UINT8 size)
{
    wv_t *k = WV(v);
    for (UINT32 i = 0; i < size && i < 8; i++) k->io_buf[i] = (UINT8)(RV(k, R_RAX) >> (i * 8));
}
static void w_prime_io_write(vcpu_t *v, UINT8 size)
{
    wv_t *k = WV(v);
    UINT8 n = size > 8 ? 8 : size;
    UINT64 m = n >= 8 ? ~0ull : ((1ull << (n * 8)) - 1), x = 0;
    for (UINT8 i = 0; i < n; i++) x |= (UINT64)k->io_buf[i] << (i * 8);
    RV(k, R_RAX) = (RV(k, R_RAX) & ~m) | (x & m);            /* cache only, like kvm.c (the guest RAX is put back by the loop) */
}
static UINT8 *w_io_str_buf(vcpu_t *v)       { return WV(v)->io_buf; }
static BOOLEAN w_io_is_string(vcpu_t *v)    { return WV(v)->io_str; }

/* ================================================================== */
/* MMIO — WinHvEmulation replay (see the header)                       */
/* ================================================================== */
typedef struct { WHV_REGISTER_NAME n; WHV_REGISTER_VALUE x; } stage_t;
typedef struct { UINT64 gpa; UINT8 n; UINT8 d[8]; } wstage_t;
typedef struct {
    wv_t    *k;
    UINT32   nacc;                     /* MMIO accesses seen in this run */
    BOOLEAN  stopped;                  /* reached an access not served yet */
    BOOLEAN  wrote;                    /* §whpx-mmio-w — the first new access was a write, let through */
    BOOLEAN  rep1;                     /* REP string: RCX shown as 1 */
    UINT64   amask;
    stage_t  st[48];  UINT32 nst;
    wstage_t ws[64];  UINT32 nws;
    BOOLEAN  overflow;
} emu_t;
static int cache_idx(WHV_REGISTER_NAME n) { for (int i = 0; i < R_N; i++) if (g_rn[i] == n) return i; return -1; }

static HRESULT CALLBACK cb_io(VOID *ctx, WHV_EMULATOR_IO_ACCESS_INFO *a) { (void)ctx; (void)a; return E_NOTIMPL; }
static HRESULT CALLBACK cb_mem(VOID *ctx, WHV_EMULATOR_MEMORY_ACCESS_INFO *a)
{
    emu_t *e = (emu_t *)ctx; wv_t *k = e->k;
    BOOLEAN wr = a->Direction != 0;
    UINT32 n = a->AccessSize > 8 ? 8 : a->AccessSize;
    /* plain memory?  (all bytes backed) */
    BOOLEAN ram = TRUE;
    for (UINT32 i = 0; i < n; i++) if (!phys_ptr(a->GpaAddress + i, wr)) ram = FALSE;
    if (ram) {
        if (!wr) { for (UINT32 i = 0; i < n; i++) a->Data[i] = *phys_ptr(a->GpaAddress + i, FALSE);
                   for (UINT32 w = 0; w < e->nws; w++)        /* a byte this instruction already wrote */
                       for (UINT32 i = 0; i < n; i++) for (UINT32 j = 0; j < e->ws[w].n; j++)
                           if (e->ws[w].gpa + j == a->GpaAddress + i) a->Data[i] = e->ws[w].d[j]; }
        else if (e->nws < 64) { e->ws[e->nws].gpa = a->GpaAddress; e->ws[e->nws].n = (UINT8)n; memcpy(e->ws[e->nws].d, a->Data, n); e->nws++; }
        else e->overflow = TRUE;
        return S_OK;
    }
    UINT32 i = e->nacc++;
    if (i < k->mm_ndone) {                                     /* replay: served already */
        if (!wr) for (UINT32 b = 0; b < n; b++) a->Data[b] = (UINT8)(k->mm_done[i].val >> (b * 8));
        return S_OK;
    }
    /* ★§whpx-mmio-w — a WRITE needs nothing back from the device: let the emulation go on past it.  If it was the
     *   instruction's only new device access, the run retires here (mmio_step commits and reports the write — no replay,
     *   ~6.7 µs a write exit in DOOM2's Mode X).  A further new access stops the run as before, the write pending. */
    if (wr && !e->stopped && !e->wrote) {
        UINT64 val = 0;
        for (UINT32 b = 0; b < n; b++) val |= (UINT64)a->Data[b] << (b * 8);
        k->mm_pend = (mmacc_t){ .gpa = a->GpaAddress, .size = (UINT8)n, .wr = TRUE, .val = val };
        k->mm_has_pend = TRUE;
        e->wrote = TRUE;
        return S_OK;
    }
    if (!e->stopped) {
        e->stopped = TRUE;
        if (!e->wrote) {                                       /* (else the write let through is the pending access) */
            UINT64 val = 0;
            if (wr) for (UINT32 b = 0; b < n; b++) val |= (UINT64)a->Data[b] << (b * 8);
            k->mm_pend = (mmacc_t){ .gpa = a->GpaAddress, .size = (UINT8)n, .wr = wr, .val = val };
            k->mm_has_pend = TRUE;
        }
    }
    return E_PENDING;                                          /* stop the emulator here — this run is discarded anyway */
}
static HRESULT CALLBACK cb_getreg(VOID *ctx, const WHV_REGISTER_NAME *names, UINT32 cnt, WHV_REGISTER_VALUE *vals)
{
    emu_t *e = (emu_t *)ctx; wv_t *k = e->k;
    for (UINT32 i = 0; i < cnt; i++) {
        int c = cache_idx(names[i]);
        if (c == R_PEND) vals[i] = k->mm_pend0;              /* ★an IRQ the loop queued after the exit is not the emulator's business: it
                                                             *  refuses (GuestCannotBeFaulted) while one is pending.  It goes in after the commit. */
        else if (c == R_DELIV) vals[i] = k->mm_deliv0;
        else if (c >= 0) { if ((1ull << c) & SLOW_MASK) ensure_slow(k); vals[i] = k->r[c]; }
        else if (FAILED(WHvGetVirtualProcessorRegisters(g_part, 0, &names[i], 1, &vals[i]))) {
            fprintf(stderr, "[whpx] emulator asked for register 0x%x — get failed\n", (unsigned)names[i]);
            return E_FAIL;
        }
        for (UINT32 s = 0; s < e->nst; s++) if (e->st[s].n == names[i]) vals[i] = e->st[s].x;   /* this run's own writes */
        if (names[i] == WHvX64RegisterRcx && e->rep1) {
            BOOLEAN written = FALSE;
            for (UINT32 s = 0; s < e->nst; s++) if (e->st[s].n == WHvX64RegisterRcx) written = TRUE;
            if (!written) vals[i].Reg64 = (vals[i].Reg64 & ~e->amask) | 1;
        }
    }
    return S_OK;
}
static HRESULT CALLBACK cb_setreg(VOID *ctx, const WHV_REGISTER_NAME *names, UINT32 cnt, const WHV_REGISTER_VALUE *vals)
{
    emu_t *e = (emu_t *)ctx;
    for (UINT32 i = 0; i < cnt; i++) {
        UINT32 s = 0;
        for (; s < e->nst; s++) if (e->st[s].n == names[i]) break;
        if (s == e->nst) { if (e->nst >= 48) { e->overflow = TRUE; continue; } e->nst++; }
        e->st[s].n = names[i]; e->st[s].x = vals[i];
    }
    return S_OK;
}
static UINT64 g_xl_n, g_xl_t;           /* WHPX_PROF — emulator address translations (count · tsc) */
/* ★§whpx-xlate — the emulator translates every operand page; WHvTranslateGva is a hypercall (~5.3 µs of an MMIO exit's
 *   ~7.4 µs in DOOM2, WHPX_PROF 2026-11-26).  Our guests page with the legacy 2-level tables (DOS/4GW · EMM386 · Win9x):
 *   walk those here.  Anything not plainly allowed — not present · a write the bits refuse · a user access to a supervisor
 *   page · PAE / long mode · a table outside RAM — goes to the hypervisor as before (it reports the fault properly).
 *   A/D are set as the CPU would when the emulator asks (SetPageTableBits).  WHPX_SOFT_XLATE=0 = always the hypervisor. */
static BOOLEAN soft_xlate(wv_t *k, UINT64 gva, UINT32 fl, UINT64 *gpa)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("WHPX_SOFT_XLATE"); on = !(e && e[0] == '0'); }
    if (!on) return FALSE;
    UINT64 cr0 = RV(k, R_CR0), cr4 = RV(k, R_CR4), efer = RV(k, R_EFER);
    if (!(cr0 & 0x80000000ull)) { *gpa = gva & 0xFFFFFFFFull; return TRUE; }   /* no paging: linear = physical */
    if ((cr4 & 0x20) || (efer & 0x400)) return FALSE;                          /* PAE · long mode */
    BOOLEAN wr = (fl & WHvTranslateGvaFlagValidateWrite) != 0;
    BOOLEAN user = k->r[R_SS].Segment.DescriptorPrivilegeLevel == 3 && !(fl & WHvTranslateGvaFlagPrivilegeExempt);
    BOOLEAN setb = (fl & WHvTranslateGvaFlagSetPageTableBits) != 0;
    BOOLEAN wp = (cr0 & 0x10000) != 0;
    UINT32 lin = (UINT32)gva;
    UINT32 *pde = (UINT32 *)phys_ptr((RV(k, R_CR3) & 0xFFFFF000ull) + ((lin >> 22) << 2), setb);
    if (!pde) return FALSE;
    UINT32 d = *pde;
    if (!(d & 1)) return FALSE;
    if ((d & 0x80) && (cr4 & 0x10)) {                                             /* 4 MB page (PSE) */
        if (wr && !(d & 2) && (user || wp)) return FALSE;
        if (user && !(d & 4)) return FALSE;
        if (setb) *pde = d | 0x20 | (wr ? 0x40 : 0);
        *gpa = (d & 0xFFC00000u) | (lin & 0x3FFFFFu);
        return TRUE;
    }
    UINT32 *pte = (UINT32 *)phys_ptr((d & 0xFFFFF000u) + (((lin >> 12) & 0x3FF) << 2), setb);
    if (!pte) return FALSE;
    UINT32 t = *pte;
    if (!(t & 1)) return FALSE;
    if (wr && (!(d & 2) || !(t & 2)) && (user || wp)) return FALSE;
    if (user && (!(d & 4) || !(t & 4))) return FALSE;
    if (setb) { *pde = d | 0x20; *pte = t | 0x20 | (wr ? 0x40 : 0); }
    *gpa = (t & 0xFFFFF000u) | (lin & 0xFFFu);
    return TRUE;
}
static HRESULT CALLBACK cb_xlate(VOID *ctx, WHV_GUEST_VIRTUAL_ADDRESS gva, WHV_TRANSLATE_GVA_FLAGS fl,
                                 WHV_TRANSLATE_GVA_RESULT_CODE *res, WHV_GUEST_PHYSICAL_ADDRESS *gpa)
{
    emu_t *e = (emu_t *)ctx;
    UINT64 sg;
    if (soft_xlate(e->k, gva, (UINT32)fl, &sg)) { *gpa = sg; *res = WHvTranslateGvaResultSuccess; return S_OK; }
    WHV_TRANSLATE_GVA_RESULT r;
    UINT64 xt0 = tsc_rdtsc();
    HRESULT hr = WHvTranslateGva(g_part, 0, gva, fl, &r, gpa);
    g_xl_n++; g_xl_t += tsc_rdtsc() - xt0;
    *res = r.ResultCode;
    if (FAILED(hr) || r.ResultCode != WHvTranslateGvaResultSuccess) {
        static UINT32 said;
        if (said++ < 16) fprintf(stderr, "[whpx] emulator translate gva=%llx fl=%x → hr=0x%08lx result=%u\n",
                                 (unsigned long long)gva, (unsigned)fl, (unsigned long)hr, (unsigned)r.ResultCode);
    }
    return hr;
}
static const WHV_EMULATOR_CALLBACKS g_emu_cb = {
    .Size = sizeof(WHV_EMULATOR_CALLBACKS),
    .WHvEmulatorIoPortCallback = cb_io, .WHvEmulatorMemoryCallback = cb_mem,
    .WHvEmulatorGetVirtualProcessorRegisters = cb_getreg, .WHvEmulatorSetVirtualProcessorRegisters = cb_setreg,
    .WHvEmulatorTranslateGvaPage = cb_xlate,
};

/* REP + string opcode (A4–A7 · AA–AF) — run one iteration per emulation */
static BOOLEAN rep_string(wv_t *k, UINT64 *amask)
{
    const UINT8 *b = k->mm_ctx.InstructionBytes; UINT32 n = k->mm_ctx.InstructionByteCount;
    BOOLEAN rep = FALSE, a32 = k->r[R_CS].Segment.Default != 0;
    for (UINT32 i = 0; i < n; i++) {
        UINT8 p = b[i];
        if (p == 0xF2 || p == 0xF3) { rep = TRUE; continue; }
        if (p == 0x67) { a32 = !a32; continue; }
        if (p == 0x66 || p == 0xF0 || p == 0x26 || p == 0x2E || p == 0x36 || p == 0x3E || p == 0x64 || p == 0x65) continue;
        *amask = a32 ? 0xFFFFFFFFull : 0xFFFFull;
        return rep && ((p >= 0xA4 && p <= 0xA7) || (p >= 0xAA && p <= 0xAF));
    }
    return FALSE;
}
/* ★§simd-mmio on WHPX (kvm.c's peer · guest/cpu/x86/simd_mmio.c): WinHvEmulation does no x87/MMX/SSE memory forms, and a
 *   failed emulation ended the run — XP's Voodoo3 driver `fstp dword [edx]` into its CMDFIFO window (e403e2dc · HYBRID ·
 *   12-01).  The instruction runs natively on the guest's FXSAVE image; only the operand goes to the device. */
static void fx_get(UINT8 *fx); static void fx_set(const UINT8 *fx);
static BOOLEAN simd_mem_w(void *ctx, UINT32 lin, UINT8 *buf, UINT32 n, BOOLEAN wr)
{
    (void)ctx;
    while (n) {
        UINT32 room = (UINT32)(PGSZ - (lin & (PGSZ - 1))), c = n < room ? n : room;
        UINT64 gpa;
        if (!gva_to_gpa(lin, wr, &gpa)) return FALSE;
        UINT8 *h = phys_ptr(gpa, wr);
        if (h && !phys_ptr(gpa + c - 1, wr)) h = NULL;        /* (one page: the same answer — belt and braces) */
        simd_mmio_piece(gpa, h, buf, c, wr);
        lin += c; buf += c; n -= c;
    }
    return TRUE;
}
static UINT64 g_simd_n, g_simd_fail;
static BOOLEAN whpx_simd_mmio(wv_t *k)
{
    ensure_slow(k);
    UINT8 ib[16]; UINT32 il = k->mm_ctx.InstructionByteCount > 15 ? 15 : k->mm_ctx.InstructionByteCount;
    memcpy(ib, k->mm_ctx.InstructionBytes, il);
    if (il < 15) {                                             /* fewer bytes than the longest form — read the rest */
        UINT64 base = k->r[R_CS].Segment.Base + RV(k, R_RIP);
        for (; il < 15; il++) if (!lin_copy(base + il, &ib[il], 1, FALSE)) break;
    }
    simd_mmio_in_t in = { .ib = ib, .il = il,
        .gpr = { RV(k, R_RAX), RV(k, R_RCX), RV(k, R_RDX), RV(k, R_RBX), RV(k, R_RSP), RV(k, R_RBP), RV(k, R_RSI), RV(k, R_RDI) },
        .rip = RV(k, R_RIP), .rflags = RV(k, R_RFL), .cr0 = RV(k, R_CR0), .cs_db = k->r[R_CS].Segment.Default != 0 };
    static const int sr[6] = { R_ES, R_CS, R_SS, R_DS, R_FS, R_GS };
    for (int s = 0; s < 6; s++) { in.seg_base[s] = k->r[sr[s]].Segment.Base; in.seg_sel[s] = k->r[sr[s]].Segment.Selector; }
    static UINT8 gfx[512] __attribute__((aligned(16)));
    fx_get(gfx);
    simd_mmio_out_t o;
    if (!simd_mmio_exec(&in, gfx, simd_mem_w, NULL, &o)) {
        if (g_simd_fail++ < 8) {
            fprintf(stderr, "[whpx] §simd-mmio: 못 함 — 바이트");
            for (UINT32 j = 0; j < il; j++) fprintf(stderr, " %02x", ib[j]);
            fprintf(stderr, "\n");
        }
        return FALSE;
    }
    fx_set(gfx);
    RV(k, R_RIP) = o.new_rip;
    k->dirty = TRUE;
    if (g_simd_n++ < 6) {
        fprintf(stderr, "[whpx] §simd-mmio: %s %d B lin %x · 바이트", o.dir == 2 ? "쓰기" : "읽기", o.sz, o.lin);
        for (UINT32 j = 0; j < o.len; j++) fprintf(stderr, " %02x", ib[j]);
        fprintf(stderr, " (WHPX 에뮬레이터가 못 하는 x87/MMX/SSE 메모리 명령 — 우리가 함 · #%llu)\n", (unsigned long long)g_simd_n);
    }
    return TRUE;
}

/* §int-mmio (12-18) — WinHvEmulation also refused a plain MOV whose linear address wraps past 4 GB (DS base 10000000h · limit
 *   FFFFFFFFh · Quake on DOS writing the VGA window · HV / HYBRID): the run ended.  The same decode-and-move as §simd-mmio for
 *   the MOV forms (guest/cpu/x86/simd_mmio.c int_mmio_exec) — the address is computed in 32 bits, as the CPU does. */
static UINT64 g_int_n, g_rep_mmio_n;
static BOOLEAN whpx_int_mmio(wv_t *k)
{
    ensure_slow(k);
    UINT8 ib[16]; UINT32 il = k->mm_ctx.InstructionByteCount > 15 ? 15 : k->mm_ctx.InstructionByteCount;
    memcpy(ib, k->mm_ctx.InstructionBytes, il);
    if (il < 15) {
        UINT64 base = k->r[R_CS].Segment.Base + RV(k, R_RIP);
        for (; il < 15; il++) if (!lin_copy(base + il, &ib[il], 1, FALSE)) break;
    }
    simd_mmio_in_t in = { .ib = ib, .il = il,
        .gpr = { RV(k, R_RAX), RV(k, R_RCX), RV(k, R_RDX), RV(k, R_RBX), RV(k, R_RSP), RV(k, R_RBP), RV(k, R_RSI), RV(k, R_RDI) },
        .rip = RV(k, R_RIP), .rflags = RV(k, R_RFL), .cr0 = RV(k, R_CR0), .cs_db = k->r[R_CS].Segment.Default != 0 };
    static const int sr[6] = { R_ES, R_CS, R_SS, R_DS, R_FS, R_GS };
    for (int s = 0; s < 6; s++) { in.seg_base[s] = k->r[sr[s]].Segment.Base; in.seg_sel[s] = k->r[sr[s]].Segment.Selector; }
    simd_mmio_out_t o; UINT64 g[8];
    if (!int_mmio_exec(&in, simd_mem_w, NULL, &o, g)) return FALSE;
    static const int gr[8] = { R_RAX, R_RCX, R_RDX, R_RBX, R_RSP, R_RBP, R_RSI, R_RDI };
    for (int j = 0; j < 8; j++) RV(k, gr[j]) = g[j];
    RV(k, R_RIP) = o.new_rip;
    k->dirty = TRUE;
    if (g_int_n++ < 4) {
        fprintf(stderr, "[whpx] §int-mmio: %s %d B lin %x · 바이트", o.dir == 2 ? "쓰기" : "읽기", o.sz, o.lin);
        for (UINT32 j = 0; j < o.len; j++) fprintf(stderr, " %02x", ib[j]);
        fprintf(stderr, " (에뮬레이터가 거절한 MOV · 문자열이거나 §rep-mmio — 우리가 함 · #%llu)\n", (unsigned long long)g_int_n);
    }
    return TRUE;
}

/* run the emulator over the kept instruction.  TRUE = it stopped at a new access (k->mm_pend · report an exit);
 * FALSE = the instruction retired (state committed) or failed (logged · k->reason = UNKNOWN) */
static BOOLEAN mmio_step(wv_t *k)
{
    static emu_t e;
    memset(&e, 0, sizeof e);
    e.k = k;
    UINT64 rcx0 = RV(k, R_RCX), rip0 = RV(k, R_RIP);
    e.rep1 = rep_string(k, &e.amask);
    if (e.rep1 && !(rcx0 & e.amask)) { RV(k, R_RIP) += k->mm_vp.InstructionLength; k->dirty = TRUE; k->pc = WXC_NONE; return FALSE; }
    k->mm_has_pend = FALSE;
    /* ★§rep-mmio (12-18) — a REP string into a device (DOS Quake · PCPBench `rep movsd` into the Cirrus A0000 window — trapped
     *   in 13h: the VRAM is plane-interleaved) went one element per guest entry above (rep1): ~10 µs each, Quake demo1 6.6 fps
     *   on HV where KVM coalesces the window (1001).  Ours whole instead: up to 4096 elements per exit, each to the device in
     *   order (int_mmio_exec · simd_mem_w); a page that will not translate stops the slice there and the guest re-executes the
     *   rest.  `WHPX_REPMMIO=0` = one per entry as before. */
    static int rep_ours = -1;
    if (rep_ours < 0) { const char *x = getenv("WHPX_REPMMIO"); rep_ours = !(x && x[0] == '0'); }
    /*   ★HV_ONLY only: under HYBRID the meter books the time inside the exit as device work JIT pays too, so a batched REP
     *   made HV look cheap and kept it there (Cirrus PCPBench HYBRID 710 → 254–490 · JIT 734) — HYBRID has the JIT for these. */
    if (rep_ours && e.rep1 && (rcx0 & e.amask) > 1 && !k->mm_ndone && !hyb_hybrid_on() && whpx_int_mmio(k)) {
        g_rep_mmio_n++;
        k->pc = WXC_NONE;
        return FALSE;                                          /* retired (or held with fewer left) */
    }
    WHV_EMULATOR_STATUS st; st.AsUINT32 = 0;
    HRESULT hr = WHvEmulatorTryMmioEmulation(g_emu, &e, &k->mm_vp, &k->mm_ctx, &st);
    if (e.stopped) { k->pc = WXC_MMIO; return TRUE; }
    k->pc = WXC_NONE;
    if ((FAILED(hr) || !st.EmulationSuccessful || e.overflow) && !e.nacc && !e.nws && !e.nst && !k->mm_ndone &&
        (whpx_simd_mmio(k) || whpx_int_mmio(k))) {             /* §simd-mmio · §int-mmio — nothing done by the emulator yet: ours whole */
        k->pc = WXC_NONE;
        return FALSE;                                          /* retired */
    }
    if (FAILED(hr) || !st.EmulationSuccessful || e.overflow) {
        static UINT32 said;
        if (said++ < 8) {
            fprintf(stderr, "[whpx] ★MMIO emulation failed hr=0x%08lx status=0x%x gpa=%llx rip=%llx bytes",
                    (unsigned long)hr, st.AsUINT32, (unsigned long long)k->mm_ctx.Gpa, (unsigned long long)rip0);
            for (UINT32 i = 0; i < k->mm_ctx.InstructionByteCount; i++) fprintf(stderr, " %02x", k->mm_ctx.InstructionBytes[i]);
            const WHV_X64_SEGMENT_REGISTER *cs = &k->r[R_CS].Segment, *ds = &k->r[R_DS].Segment;
            fprintf(stderr, " · served %u seen %u ram-w %u regs-w %u · cs %x/%llx/%x/%x ds %x/%llx/%x/%x cr0 %llx efl %llx gva %llx(%u) acc %u\n",
                    k->mm_ndone, e.nacc, e.nws, e.nst, cs->Selector, (unsigned long long)cs->Base, cs->Limit, cs->Attributes,
                    ds->Selector, (unsigned long long)ds->Base, ds->Limit, ds->Attributes,
                    (unsigned long long)RV(k, R_CR0), (unsigned long long)RV(k, R_RFL),
                    (unsigned long long)k->mm_ctx.Gva, (unsigned)k->mm_ctx.AccessInfo.GvaValid, (unsigned)k->mm_ctx.AccessInfo.AccessType);
        }
        k->reason = VM_EXIT_UNKNOWN;
        return FALSE;
    }
    for (UINT32 w = 0; w < e.nws; w++)                         /* commit: memory, then registers */
        for (UINT32 j = 0; j < e.ws[w].n; j++) { UINT8 *p = phys_ptr(e.ws[w].gpa + j, TRUE); if (p) *p = e.ws[w].d[j]; }
    for (UINT32 s = 0; s < e.nst; s++) {
        int c = cache_idx(e.st[s].n);
        if (c == R_DELIV) continue;                            /* (ours — the loop's window request stands) */
        if (c == R_PEND) {                                     /* only a fault the emulator raises replaces our queued IRQ */
            if (!e.st[s].x.PendingInterruption.InterruptionPending) continue;
            /* ★an ExtInt here is OURS, read back as it stood at the exit — not a fault.  Taking it as one untracked our
             *   queued IRQ while it stayed in the slot: no delivery confirmation (no PIC ACK), an HV → JIT switch that saw
             *   nothing in flight, and at the next JIT → HV switch that stale ExtInt went in with IF=0 — the hypervisor
             *   refused the registers (0xC0350015) and the VM died (11-27, Hybrid, after 2826 s of play). */
            if (e.st[s].x.PendingInterruption.InterruptionType == WHvX64PendingInterrupt) continue;
            if (k->r[R_PEND].PendingInterruption.InterruptionPending) g_deliver_track_vec = -1;
        }
        if (c >= 0 && ((1ull << c) & SLOW_MASK)) ensure_slow(k);
        if (c >= 0) k->r[c] = e.st[s].x;
        else if (FAILED(WHvSetVirtualProcessorRegisters(g_part, 0, &e.st[s].n, 1, &e.st[s].x))) whpx_fail("emulator register write", E_FAIL);
    }
    if (e.rep1) {                                              /* one iteration of a REP: the real count, RIP held if more */
        UINT64 cx = ((rcx0 & e.amask) - 1) & e.amask;
        RV(k, R_RCX) = (RV(k, R_RCX) & ~e.amask) | cx;
        if (cx) RV(k, R_RIP) = rip0;
    }
    k->dirty = TRUE;
    if (e.wrote) { k->reason = VM_EXIT_NPF; return TRUE; }    /* §whpx-mmio-w — retired; the run loop gives the device the write */
    return FALSE;
}
static vm_mmio_info_t w_get_mmio_info(vcpu_t *v)
{
    wv_t *k = WV(v); vm_mmio_info_t m = {0};
    m.gpa = k->mm_pend.gpa; m.is_write = k->mm_pend.wr; m.size = k->mm_pend.size; m.value = k->mm_pend.val;
    return m;
}
static void w_complete_mmio_read(vcpu_t *v, UINT64 value) { WV(v)->mm_pend.val = value; }
static vm_npf_info_t w_get_npf_info(vcpu_t *v)
{
    wv_t *k = WV(v); vm_npf_info_t n = {0};
    n.gpa = k->mm_pend.gpa; n.is_write = k->mm_pend.wr; n.next_rip = RV(k, R_RIP);
    return n;
}

/* the completion KVM runs at the top of the next KVM_RUN.  TRUE = it produced a new exit (k->reason set) */
static BOOLEAN complete_pending(wv_t *k)
{
    if (k->pc == WXC_IO) { io_finish(k); return FALSE; }
    if (k->pc == WXC_MMIO) {
        if (k->mm_has_pend && k->mm_ndone < 8) k->mm_done[k->mm_ndone++] = k->mm_pend;
        k->mm_has_pend = FALSE;
        if (mmio_step(k)) { k->reason = VM_EXIT_NPF; return TRUE; }
        if (k->reason == VM_EXIT_UNKNOWN) return TRUE;
    }
    return FALSE;
}
static void w_flush_pending_io(vcpu_t *v)
{
    wv_t *k = WV(v);
    if (k->pc == WXC_IO) io_finish(k);
    k->reason = VM_EXIT_INTR;
}
static BOOLEAN w_run_pending_completion(vcpu_t *v)
{
    wv_t *k = WV(v);
    if (complete_pending(k)) return k->reason == VM_EXIT_NPF;
    k->reason = VM_EXIT_INTR;
    return FALSE;
}

/* ================================================================== */
/* FPU — the fxsave image ↔ WHPX's FP/XMM registers                    */
/* ================================================================== */
static WHV_REGISTER_NAME g_fpn[26];
static void fpn_init(void)
{
    for (int i = 0; i < 8; i++)  g_fpn[i] = (WHV_REGISTER_NAME)(WHvX64RegisterFpMmx0 + i);
    g_fpn[8] = WHvX64RegisterFpControlStatus; g_fpn[9] = WHvX64RegisterXmmControlStatus;
    for (int i = 0; i < 16; i++) g_fpn[10 + i] = (WHV_REGISTER_NAME)(WHvX64RegisterXmm0 + i);
}
static void fx_get(UINT8 *fx)
{
    WHV_REGISTER_VALUE x[26];
    memset(x, 0, sizeof x);
    if (FAILED(WHvGetVirtualProcessorRegisters(g_part, 0, g_fpn, 26, x))) { whpx_fail("FPU get", E_FAIL); return; }
    memset(fx, 0, 512);
    const WHV_X64_FP_CONTROL_STATUS_REGISTER *f = &x[8].FpControlStatus;
    const WHV_X64_XMM_CONTROL_STATUS_REGISTER *m = &x[9].XmmControlStatus;
    *(UINT16 *)(fx + 0) = f->FpControl; *(UINT16 *)(fx + 2) = f->FpStatus; fx[4] = f->FpTag;
    *(UINT16 *)(fx + 6) = f->LastFpOp; *(UINT32 *)(fx + 8) = f->LastFpEip; *(UINT16 *)(fx + 12) = f->LastFpCs;
    *(UINT32 *)(fx + 16) = m->LastFpDp; *(UINT16 *)(fx + 20) = m->LastFpDs;
    *(UINT32 *)(fx + 24) = m->XmmStatusControl; *(UINT32 *)(fx + 28) = m->XmmStatusControlMask;
    for (int i = 0; i < 8; i++)  memcpy(fx + 32 + 16 * i, &x[i].Fp.AsUINT128, 16);
    for (int i = 0; i < 16; i++) memcpy(fx + 160 + 16 * i, &x[10 + i].Reg128, 16);
}
static void fx_set(const UINT8 *fx)
{
    WHV_REGISTER_VALUE x[26];
    memset(x, 0, sizeof x);
    WHV_X64_FP_CONTROL_STATUS_REGISTER *f = &x[8].FpControlStatus;
    WHV_X64_XMM_CONTROL_STATUS_REGISTER *m = &x[9].XmmControlStatus;
    f->FpControl = *(const UINT16 *)(fx + 0); f->FpStatus = *(const UINT16 *)(fx + 2); f->FpTag = fx[4];
    f->LastFpOp = *(const UINT16 *)(fx + 6); f->LastFpEip = *(const UINT32 *)(fx + 8); f->LastFpCs = *(const UINT16 *)(fx + 12);
    m->LastFpDp = *(const UINT32 *)(fx + 16); m->LastFpDs = *(const UINT16 *)(fx + 20);
    m->XmmStatusControl = *(const UINT32 *)(fx + 24); m->XmmStatusControlMask = *(const UINT32 *)(fx + 28);
    for (int i = 0; i < 8; i++)  memcpy(&x[i].Fp.AsUINT128, fx + 32 + 16 * i, 16);
    for (int i = 0; i < 16; i++) memcpy(&x[10 + i].Reg128, fx + 160 + 16 * i, 16);
    if (FAILED(WHvSetVirtualProcessorRegisters(g_part, 0, g_fpn, 26, x))) whpx_fail("FPU set", E_FAIL);
}
static UINT8 *w_fpu_area(vcpu_t *v) { return WV(v)->fxsave; }
static void   w_fpu_load(vcpu_t *v) { fx_get(WV(v)->fxsave); }
static void   w_fpu_store(vcpu_t *v) { fx_set(WV(v)->fxsave); }

static void w_save_hw_state(vcpu_t *v, void *buf)
{
    wv_t *k = WV(v);
    ensure_slow(k);
    UINT8 *p = (UINT8 *)buf;
    memset(p, 0, HWST_FPU + 512);
    for (int i = VM_SEG_ES; i <= VM_SEG_TR; i++) {
        vm_seg_t s = w_get_seg(v, i);
        hwst_seg_t *d = (hwst_seg_t *)(p + HWST_SEG(i));
        d->selector = s.selector; d->attrib = s.attrib; d->limit = s.limit; d->base = s.base;
    }
    p[HWST_CPL] = w_get_cpl(v);
    *(UINT64 *)(p + HWST_EFER) = RV(k, R_EFER);  *(UINT64 *)(p + HWST_CR2) = RV(k, R_CR2);
    *(UINT64 *)(p + HWST_CR4)  = RV(k, R_CR4);   *(UINT64 *)(p + HWST_CR3) = RV(k, R_CR3);
    *(UINT64 *)(p + HWST_CR0)  = RV(k, R_CR0);   *(UINT64 *)(p + HWST_DR7) = RV(k, R_DR7);
    *(UINT64 *)(p + HWST_DR6)  = RV(k, R_DR6);   *(UINT64 *)(p + HWST_RFLAGS) = RV(k, R_RFL);
    *(UINT64 *)(p + HWST_RIP)  = RV(k, R_RIP);   *(UINT64 *)(p + HWST_RSP) = RV(k, R_RSP);
    *(UINT64 *)(p + HWST_RAX)  = RV(k, R_RAX);
    fx_get(p + HWST_FPU);
}
static void w_load_hw_state(vcpu_t *v, const void *buf)
{
    wv_t *k = WV(v);
    ensure_slow(k);
    const UINT8 *p = (const UINT8 *)buf;
    for (int i = VM_SEG_ES; i <= VM_SEG_TR; i++) {
        const hwst_seg_t *s = (const hwst_seg_t *)(p + HWST_SEG(i));
        w_set_seg(v, i, (vm_seg_t){ .selector = s->selector, .attrib = s->attrib, .limit = s->limit, .base = s->base });
    }
    w_set_cpl(v, p[HWST_CPL]);
    RV(k, R_EFER) = *(const UINT64 *)(p + HWST_EFER); RV(k, R_CR2) = *(const UINT64 *)(p + HWST_CR2);
    RV(k, R_CR4)  = *(const UINT64 *)(p + HWST_CR4);  RV(k, R_CR3) = *(const UINT64 *)(p + HWST_CR3);
    RV(k, R_CR0)  = *(const UINT64 *)(p + HWST_CR0);
    RV(k, R_RFL)  = *(const UINT64 *)(p + HWST_RFLAGS); RV(k, R_RIP) = *(const UINT64 *)(p + HWST_RIP);
    RV(k, R_RSP)  = *(const UINT64 *)(p + HWST_RSP);    RV(k, R_RAX) = *(const UINT64 *)(p + HWST_RAX);
    k->dirty = TRUE;
    const UINT8 *fx = p + HWST_FPU;
    UINT8 fix[512];
    BOOLEAN allzero = TRUE;                                    /* §fxsave-all-zero — kvm_load_hw_state's rule */
    for (UINT32 i = 0; i < 512 && allzero; i++) if (fx[i]) allzero = FALSE;
    if (allzero) {
        memset(fix, 0, sizeof fix);
        *(UINT16 *)(fix + 0) = 0x037F; *(UINT32 *)(fix + 24) = 0x1F80; *(UINT32 *)(fix + 28) = 0xFFFF;
        serial_printf("[SNAP] ★ fxsave image is all-zero — installing the FNINIT default\n");
        fx = fix;
    }
    wv_push(k);
    fx_set(fx);
    memcpy(k->fxsave, fx, 512);
}

/* ================================================================== */
/* Run                                                                  */
/* ================================================================== */
/* bsp_kick → here (host/win/include/sys/syscall.h).  Any thread. */
void whpx_kick(void)
{
    if (!g_part) return;
    InterlockedExchange(&g_kick, 1);
    if (g_in_run) WHvCancelRunVirtualProcessor(g_part, 0, 0);
}
/* the 10 Hz safety net of kvm's preempt timer: a guest that neither exits nor gets an event still comes out */
static DWORD WINAPI net_thread(LPVOID a)
{
    (void)a;
    for (;;) { Sleep(100); if (g_in_run) WHvCancelRunVirtualProcessor(g_part, 0, 0); }
    return 0;
}

static void gtsc_sync(wv_t *k)
{
    (void)k;
    UINT64 off;
    extern void gtsc_hv_realign(void);
    gtsc_hv_realign();
    if (!gtsc_offset_stale(&off)) return;
    set_one(WHvX64RegisterTsc, gtsc_read());                    /* (no TSC-offset register on this API — the value now) */
    gtsc_offset_set();
}

/* ══ §whpx-leaf (4c) — kvm.c §leaf-bound on WHPX: a coverage leaf (the JIT's gap stepped by the CPU) is bounded to «that
 *   one instruction» by an execute breakpoint on the next instruction (run.c §leaf-bp gives its address).  Bounded → the JIT
 *   keeps its soft TLB (kvm_last_step_bounded).  KVM sets that BP through KVM_SET_GUEST_DEBUG (host-owned DRs, the guest never
 *   sees them); WHPX has no such thing, so the GUEST's DR2/DR7 are borrowed for the one entry and #DB is intercepted only
 *   for it (ExceptionExitBitmap) — then both go back.  A gap that is itself a MOV DRx would read the borrowed values:
 *   that one is not bounded (the caller flushes conservatively, as for any unbounded leaf). ══ */
#define LEAF_CR2_TAG 0x00005A5A00000000ull   /* §leaf-pf — canonical (bit 47 = 0) · kvm.c's */
static BOOLEAN g_leaf_role;            /* this VM window is a coverage leaf */
static UINT64  g_leaf_bp_lin, g_leaf_bp_rip;
static BOOLEAN g_vm_step_bounded;
/* g_leaf_armed (declared above w_io_fuse): the BP is in the guest's DRs right now */
static int     g_leaf_hit;
BOOLEAN kvm_last_step_bounded(void) { return g_vm_step_bounded; }
void kvm_leaf_bound_set(BOOLEAN on)
{
    static int en = -1;
    if (en < 0) { const char *e = getenv("KVM_LEAF_STEP"); en = (e && *e == '0') ? 0 : 1; }
    g_leaf_role = en ? on : FALSE;
}
static UINT64 g_leaf_last_lin, g_leaf_last_rip;   /* §leaf-retry — vcpu.c 가 같은 BP 로 다시 밟는다 */
void kvm_leaf_bound_at(UINT64 lin, UINT64 rip) { g_leaf_bp_lin = g_leaf_last_lin = lin; g_leaf_bp_rip = g_leaf_last_rip = rip; }
void kvm_leaf_bound_again(void) { g_leaf_bp_lin = g_leaf_last_lin; g_leaf_bp_rip = g_leaf_last_rip; }
static UINT64 g_xb_cur;
static void set_xbitmap(UINT64 bits)
{
    if (bits == g_xb_cur) return;
    g_xb_cur = bits;
    HRESULT hr = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeExceptionExitBitmap, &bits, sizeof bits);
    if (FAILED(hr)) whpx_fail("ExceptionExitBitmap", hr);
}
static BOOLEAN insn_is_mov_dr(wv_t *k)
{
    UINT8 b[16] = {0};
    if (!lin_copy(k->r[R_CS].Segment.Base + RV(k, R_RIP), b, 4, FALSE)) return TRUE;   /* unreadable: do not risk it */
    UINT32 i = 0;
    while (i < 3 && (b[i] == 0x66 || b[i] == 0x67 || b[i] == 0xF2 || b[i] == 0xF3 || b[i] == 0x2E || b[i] == 0x3E ||
                     b[i] == 0x26 || b[i] == 0x36 || b[i] == 0x64 || b[i] == 0x65)) i++;
    return b[i] == 0x0F && (b[i + 1] == 0x21 || b[i + 1] == 0x23);
}
static UINT64 g_lsv_dr2, g_lsv_dr6, g_lsv_dr7;
static UINT64 g_xb_base;                /* #UD when allowed (WHPX_UD) — applied only while smm.c is in SMM (xbitmap_sync) */
static UINT64 g_xb_dbg;                 /* WHPX_XBDBG=<hex vector mask> — extra exception exits, logged then re-injected (diagnosis) */
static void leaf_arm(wv_t *k)
{
    ensure_slow(k);
    g_leaf_armed = TRUE; g_leaf_hit = 0;
    g_lsv_dr2 = RV(k, R_DR2); g_lsv_dr6 = RV(k, R_DR6); g_lsv_dr7 = RV(k, R_DR7);
    RV(k, R_DR2) = g_leaf_bp_lin; k->pub->dr[2] = k->dr_seen[2] = g_leaf_bp_lin;
    RV(k, R_DR7) = (g_lsv_dr7 & ~0x0F000030ull) | (1ull << 4) | (1ull << 9);     /* slot 2: L2 · execute · len 1 · GE */
    k->dirty = TRUE;
}
static void leaf_disarm(wv_t *k)
{
    ensure_slow(k);
    g_leaf_armed = FALSE;
    RV(k, R_DR2) = g_lsv_dr2; k->pub->dr[2] = k->dr_seen[2] = g_lsv_dr2;
    RV(k, R_DR6) = g_lsv_dr6; RV(k, R_DR7) = g_lsv_dr7;
    k->dirty = TRUE;
}

extern UINT64 g_tlb_flush_gen;
static void tlb_cross(wv_t *k)
{
    static UINT64 seen;
    if (g_tlb_flush_gen == seen) return;
    seen = g_tlb_flush_gen;
    set_one(WHvX64RegisterCr4, RV(k, R_CR4) ^ (1ull << 7));   /* CR4.PGE flip = a full TLB flush; the push puts it back */
    k->snap[R_CR4].Reg64 = RV(k, R_CR4) ^ (1ull << 7);         /* §whpx-regs — so the push sees CR4 differ and restores it */
    k->dirty = TRUE;
    g_kvm_tlb_cross++;
}

/* one exit → what the run loop sees.  FALSE = handled here, enter again. */
static BOOLEAN classify(vcpu_t *v, wv_t *k)
{
    switch (k->ex.ExitReason) {
    case WHvRunVpExitReasonX64IoPortAccess:
        if (!io_begin(k)) return FALSE;
        k->reason = VM_EXIT_IOIO; return TRUE;
    case WHvRunVpExitReasonMemoryAccess:
        if (g_map_dirty || g_map_a20 != g_a20_mask) {         /* a stale mapping — the page may be RAM by now */
            BOOLEAN wr = k->ex.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessWrite;
            apply_maps();
            if (phys_ptr(k->ex.MemoryAccess.Gpa, wr)) return FALSE;
        }
        {   /* WHPX_MMPAGES=1 — each new 4 KB page that takes a memory exit, once (diagnosis: RAM pages that trap) */
            static int on = -1; static UINT64 seen[256]; static UINT32 ns;
            if (on < 0) { const char *e = getenv("WHPX_MMPAGES"); on = e && e[0] == '1'; }
            UINT64 pg = k->ex.MemoryAccess.Gpa >> 12; BOOLEAN dup = FALSE;
            if (on) { for (UINT32 i = 0; i < ns; i++) if (seen[i] == pg) { dup = TRUE; break; }
                      if (!dup && ns < 256) { seen[ns++] = pg;
                          const pg_t *p = pg < g_managed ? &g_pm[pg] : NULL;
                          fprintf(stderr, "[whpx-mmpage] gpa %llx %s kind %d hva %p · %x:%llx · bytes %02x %02x %02x\n",
                                  (unsigned long long)k->ex.MemoryAccess.Gpa,
                                  k->ex.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessWrite ? "W" : "R",
                                  p ? p->kind : -1, p ? (void *)p->hva : NULL,
                                  (unsigned)k->r[R_CS].Segment.Selector, (unsigned long long)RV(k, R_RIP),
                                  k->ex.MemoryAccess.InstructionBytes[0], k->ex.MemoryAccess.InstructionBytes[1],
                                  k->ex.MemoryAccess.InstructionBytes[2]); } }
        }
        k->mm_vp = k->ex.VpContext; k->mm_ctx = k->ex.MemoryAccess; k->mm_ndone = 0; k->reason = VM_EXIT_NPF;
        k->mm_pend0 = k->r[R_PEND]; k->mm_deliv0 = k->r[R_DELIV];
        if (!k->mm_ctx.InstructionByteCount) {                 /* Hyper-V gave no bytes — fetch them (the emulator and rep_string need them) */
            UINT64 lin = k->r[R_CS].Segment.Base + RV(k, R_RIP);
            UINT32 n = (UINT32)(PGSZ - (lin & (PGSZ - 1))); if (n > 16) n = 16;
            if (lin_copy(lin, k->mm_ctx.InstructionBytes, n, FALSE)) k->mm_ctx.InstructionByteCount = (UINT8)n;
        }
        if (mmio_step(k)) return TRUE;
        return k->reason == VM_EXIT_UNKNOWN;                  /* retired without a device access → go on */
    case WHvRunVpExitReasonX64Halt:
        k->reason = VM_EXIT_HLT; return TRUE;
    case WHvRunVpExitReasonX64ApicInitSipiTrap: {              /* §whpx-split — the guest's INIT·SIPI (no APs here) */
        static UINT32 said;
        if (said++ < 4) serial_printf("[whpx-split] INIT·SIPI 버림 (ICR %lx · 게스트 CPU 하나)\n", (UINT64)k->ex.ApicInitSipi.ApicIcr);
        return FALSE; }
    case WHvRunVpExitReasonX64ApicEoi:                         /* §whpx-split — a level vector's EOI → our IOAPIC */
        ioapic_eoi((UINT8)k->ex.ApicEoi.InterruptVector);
        return FALSE;
    case WHvRunVpExitReasonX64InterruptWindow:
        k->r[R_DELIV].DeliverabilityNotifications.InterruptNotification = 0; k->dirty = TRUE;
        k->reason = VM_EXIT_IRQ_WINDOW; return TRUE;
    case WHvRunVpExitReasonCanceled:
        g_preempt_consumed = 1;
        k->reason = VM_EXIT_INTR; return TRUE;
    case WHvRunVpExitReasonX64Cpuid: {
        UINT32 o[4];
        cpuid_answer((UINT32)k->ex.CpuidAccess.Rax, (UINT32)k->ex.CpuidAccess.Rcx, o);
        RV(k, R_RAX) = o[0]; RV(k, R_RBX) = o[1]; RV(k, R_RCX) = o[2]; RV(k, R_RDX) = o[3];
        RV(k, R_RIP) += k->ex.VpContext.InstructionLength;
        k->dirty = TRUE;
        return FALSE;
    }
    case WHvRunVpExitReasonX64MsrAccess: {
        UINT32 idx = k->ex.MsrAccess.MsrNumber;
        BOOLEAN wr = k->ex.MsrAccess.AccessInfo.IsWrite;
        UINT64 val = wr ? ((k->ex.MsrAccess.Rdx << 32) | (UINT32)k->ex.MsrAccess.Rax) : 0;
        k->msr_idx = idx; k->msr_wr = wr; k->msr_val = val; k->msr_len = k->ex.VpContext.InstructionLength;
        BOOLEAN ok;
        {   /* WHPX_CRLOG=1 — every MSR exit (diagnosis) */
            static int on = -1; static UINT32 said;
            if (on < 0) { const char *e = getenv("WHPX_CRLOG"); on = e && e[0] == '1'; }
            if (on && said++ < 300)
                serial_printf("[crlog] msr %x %a val %lx · owned %d · at %lx\n", (UINT64)idx, wr ? "W" : "R", val,
                              (INT64)msr_emu_owns(idx), RV(k, R_RIP));
        }
        if (!msr_emu_owns(idx) && hw_msr(v, idx, wr, &val, &ok)) { w_complete_msr(v, ok, val); return FALSE; }
        k->reason = VM_EXIT_MSR; return TRUE;
    }
    case WHvRunVpExitReasonException: {
        /* ★§whpx-rsm — WHPX has no native SMM, so an SMI is the software path (smm.c), which leaves SMM on RSM.  Outside
         *   a real SMM the CPU raises #UD for RSM — we intercept #UD and hand an RSM (0F AA) to the run loop as
         *   VM_EXIT_RSM (smm_rsm restores the saved state, or the loop gives the guest its #UD).  Any other #UD goes
         *   back to the guest unchanged (VM_EXIT_EXCEPTION → re-injected). */
        const WHV_VP_EXCEPTION_CONTEXT *x = &k->ex.VpException;
        if (x->ExceptionType == 1 && g_leaf_armed &&                /* §whpx-leaf — our boundary BP, not a guest event */
            k->r[R_CS].Segment.Base + RV(k, R_RIP) == g_leaf_bp_lin) {
            g_leaf_hit++;
            k->reason = VM_EXIT_INTR;
            return TRUE;
        }
        UINT8 b[16] = {0}; UINT32 n = x->InstructionByteCount;
        if (n) memcpy(b, x->InstructionBytes, n > 16 ? 16 : n);
        else lin_copy(k->r[R_CS].Segment.Base + RV(k, R_RIP), b, 2, FALSE);
        /* ★§whpx-gp-msr — Hyper-V answers an MSR it lacks with #GP and no exit (IA32_MISC_ENABLE 1A0h on the AMD dev PC ·
         *   UnimplementedMsrAction=Exit is refused on Windows 10 19045): Linux's verify_cpu reads it on an Intel CPUID (our
         *   P4) before any IDT → triple fault → reset loop (i386 Debian, 12-06).  A CPL-0 RDMSR / WRMSR #GP on an MSR msr_emu
         *   models becomes the MSR exit KVM would have given (msr_emu answers · w_complete_msr moves RIP); the #GP is dropped. */
        if (x->ExceptionType == 13 && b[0] == 0x0F && (b[1] == 0x32 || b[1] == 0x30) && k->r[R_CS].Segment.DescriptorPrivilegeLevel == 0
            && msr_emu_owns((UINT32)RV(k, R_RCX))) {
            static UINT32 said;
            k->msr_idx = (UINT32)RV(k, R_RCX); k->msr_wr = b[1] == 0x30;
            k->msr_val = k->msr_wr ? ((RV(k, R_RDX) << 32) | (UINT32)RV(k, R_RAX)) : 0; k->msr_len = 2;
            if (said++ < 4) serial_printf("[whpx] §whpx-gp-msr %a %x at %lx — Hyper-V's #GP, msr_emu answers\n",
                                          k->msr_wr ? "WRMSR" : "RDMSR", (UINT64)k->msr_idx, RV(k, R_RIP));
            k->reason = VM_EXIT_MSR;
            return TRUE;
        }
        if (g_xb_dbg & (1ull << x->ExceptionType)) {
            static UINT32 said;
            ensure_slow(k);
            if (said++ < 40)
                serial_printf("[xbdbg] ecx %lx eax %lx · #%u err %x param %lx at %x:%lx · cr0 %lx cr2 %lx cr3 %lx cr4 %lx efer %lx · bytes %x %x %x %x\n",
                              RV(k, R_RCX), RV(k, R_RAX), (UINT64)x->ExceptionType, (UINT64)x->ErrorCode, (UINT64)x->ExceptionParameter,
                              (UINT64)k->r[R_CS].Segment.Selector, RV(k, R_RIP), RV(k, R_CR0), RV(k, R_CR2), RV(k, R_CR3),
                              RV(k, R_CR4), RV(k, R_EFER), (UINT64)b[0], (UINT64)b[1], (UINT64)b[2], (UINT64)b[3]);
            if (said <= 40) {   /* the stack as the guest sees it (lin_copy = the guest's mapping) and the PAM state of its page */
                extern UINT8 shadow_attr_at(UINT32 gpa);
                UINT8 st[8] = {0};
                const UINT64 sl = k->r[R_SS].Segment.Base + (RV(k, R_RSP) & 0xFFFF);
                const BOOLEAN ok = lin_copy(sl - 4, st, 8, FALSE);
                serial_printf("[xbdbg]   rflags %lx · ss %x:%lx (lin %lx) · stack-4..+4 %a %x %x %x %x %x %x %x %x · PAM attr of that page %x\n",
                              RV(k, R_RFL), (UINT64)k->r[R_SS].Segment.Selector, RV(k, R_RSP), sl, ok ? "" : "(unreadable)",
                              (UINT64)st[0], (UINT64)st[1], (UINT64)st[2], (UINT64)st[3], (UINT64)st[4], (UINT64)st[5], (UINT64)st[6], (UINT64)st[7],
                              (UINT64)shadow_attr_at((UINT32)sl));
            }
        }
        k->reason = (x->ExceptionType == 6 && b[0] == 0x0F && b[1] == 0xAA) ? VM_EXIT_RSM : VM_EXIT_EXCEPTION;
        return TRUE;
    }
    case WHvRunVpExitReasonUnrecoverableException:
        fprintf(stderr, "[whpx] unrecoverable exception (triple fault) at %x:%llx cr0=%llx efl=%llx\n",
                (unsigned)k->r[R_CS].Segment.Selector, (unsigned long long)RV(k, R_RIP),
                (unsigned long long)RV(k, R_CR0), (unsigned long long)RV(k, R_RFL));
        k->reason = VM_EXIT_SHUTDOWN; return TRUE;
    default: {
        static UINT32 said;
        if (said++ < 8) fprintf(stderr, "[whpx] exit reason 0x%x at %x:%llx — not handled\n", (unsigned)k->ex.ExitReason,
                                (unsigned)k->ex.VpContext.Cs.Selector, (unsigned long long)k->ex.VpContext.Rip);
        k->reason = VM_EXIT_UNKNOWN; return TRUE;
    }
    }
}

/* WHPX_PROF=1 — where an exit's time goes (diagnosis · every 2 s on stderr): outside = the run loop between two
 * vmruns (device handlers · IRQ · pacing) · complete = the deferred completion (MMIO replay) · push / run / pull /
 * classify (exit decode + MMIO emulation).  µs totals over the window and per surfaced exit. */
enum { PF_OUT, PF_COMPLETE, PF_PUSH, PF_RUN, PF_PULL, PF_CLASSIFY, PF_N };
static UINT64 g_pf[PF_N], g_pf_exits, g_pf_runs, g_pf_last_ret, g_pf_t0;
static int    g_pf_on = -1;
static inline UINT64 pf_now(void) { return g_pf_on ? tsc_rdtsc() : 0; }
static void pf_report(void)
{
    UINT64 now = tsc_rdtsc();
    if (!g_pf_t0) { g_pf_t0 = now; return; }
    if (tsc_to_us(now - g_pf_t0) < 2000000) return;
    static const char *nm[PF_N] = { "outside", "complete", "push", "run", "pull", "classify" };
    UINT64 wall = tsc_to_us(now - g_pf_t0);
    fprintf(stderr, "[whpx-prof] %llu exits · %llu Run calls / %llu ms:", (unsigned long long)g_pf_exits,
            (unsigned long long)g_pf_runs, (unsigned long long)(wall / 1000));
    for (int i = 0; i < PF_N; i++)
        fprintf(stderr, " %s %llu ms (%.2f us/exit)", nm[i], (unsigned long long)(tsc_to_us(g_pf[i]) / 1000),
                g_pf_exits ? (double)tsc_to_us(g_pf[i]) / (double)g_pf_exits : 0.0);
    fprintf(stderr, " | xlate %llu calls %llu ms", (unsigned long long)g_xl_n, (unsigned long long)(tsc_to_us(g_xl_t) / 1000));
    g_xl_n = g_xl_t = 0;
    fprintf(stderr, " | set calls %llu regs:", (unsigned long long)g_pf_sets);
    for (int i = 0; i < R_N; i++) if (g_pf_reg[i]) fprintf(stderr, " #%d=%llu", i, (unsigned long long)g_pf_reg[i]);
    memset(g_pf_reg, 0, sizeof g_pf_reg); g_pf_sets = 0;
    fprintf(stderr, "\n");
    memset(g_pf, 0, sizeof g_pf); g_pf_exits = g_pf_runs = 0; g_pf_t0 = now;
}

static void w_vmrun(vcpu_t *v)
{
    if (g_pf_on < 0) { const char *e = getenv("WHPX_PROF"); g_pf_on = e && e[0] == '1'; g_pf_regs_on = g_pf_on; }
    UINT64 pf_a = pf_now();
    if (g_pf_on && g_pf_last_ret) g_pf[PF_OUT] += pf_a - g_pf_last_ret;
    wv_t *k = WV(v);
    g_preempt_consumed = 0;
    g_vm_step_n++;
    if (g_dead) { k->reason = VM_EXIT_UNKNOWN; return; }
    {   BOOLEAN more = complete_pending(k);
        if (g_pf_on) { UINT64 t = tsc_rdtsc(); g_pf[PF_COMPLETE] += t - pf_a; pf_a = t; }
        if (more) { g_vm_step_bounded = FALSE; g_leaf_bp_lin = 0; if (g_pf_on) { g_pf_exits++; g_pf_last_ret = tsc_rdtsc(); pf_report(); } return; }   /* the completion made the next exit */
    }
    BOOLEAN want = g_leaf_role && g_leaf_bp_lin != 0;
    if (want && !insn_is_mov_dr(k)) leaf_arm(k);
    UINT64 rip_pre = RV(k, R_RIP);
    /* ★§leaf-pf (kvm.c's · 12-16) — a leaf instruction that faults runs the guest's #PF handler in hardware (PTE change ·
     *   INVLPG) and is re-executed onto the same BP: RIP and BP alone read «exactly that instruction», and the soft TLB keeps
     *   the old frame.  A #PF always writes CR2, and a 32-bit guest's linear address has zero upper bits: tag them and see if
     *   the tag is gone.  The low half is the guest's own value. */
    if (want) { ensure_slow(k); RV(k, R_CR2) = (UINT32)RV(k, R_CR2) | LEAF_CR2_TAG; k->dirty = TRUE; }

    for (;;) {
        if (g_map_dirty || g_map_a20 != g_a20_mask) apply_maps();
        tlb_cross(k);
        { UINT64 t0 = pf_now(); wv_push(k); if (g_pf_on) g_pf[PF_PUSH] += tsc_rdtsc() - t0; }
        apicbase_mirror(FALSE);                                    /* §whpx-apicbase — a 1Bh the JIT wrote */
        if (g_wsplit && !apic_bus_kernel() && vcpu_cpu() == VCPU_CPU_HV_ONLY)   /* §whpx-split — the HV engine: the hypervisor holds it (kvm.c's) */
            apic_bus_set_kernel(TRUE);
        gtsc_sync(k);
        /* exception exits only while needed: #UD inside smm.c's SMM (its RSM · §whpx-rsm — outside, an RSM is the guest's own
         * #UD, and Win9x's ARPL #UDs cost a round trip each: ~400/s on an idle desktop) · #DB while a leaf is armed */
        /* §whpx-gp-msr — #GP while protected mode runs without paging (boot loaders · a kernel's first steps): an RDMSR /
         *   WRMSR of an MSR Hyper-V lacks (1A0h on an AMD host) comes to us instead of killing a guest with no IDT yet */
        const BOOLEAN early_pm = (RV(k, R_CR0) & 0x80000001ull) == 1ull;
        set_xbitmap((smm_is_active() ? g_xb_base : 0) | (g_leaf_armed ? (1ull << 1) : 0) | (early_pm ? (1ull << 13) : 0) | g_xb_dbg);
        /* ★§whpx-kick — «running» first, then the kick check: a kick that lands in between then sees g_in_run and cancels
         *   (a cancel issued before the Run starts carries over to it — WHPX_CANCEL_TEST measures that).  The other order lost
         *   such a kick until the 100 ms net — IRQ latency (suspected in the HV-axis sound stutter the user heard 2026-11-26 — not yet measured). */
        InterlockedExchange(&g_in_run, 1);
        if (InterlockedExchange(&g_kick, 0)) { InterlockedExchange(&g_in_run, 0); g_preempt_consumed = 1; k->reason = VM_EXIT_INTR; break; }
        UINT64 pf_r = pf_now();
        const UINT64 hm_t0_ = g_hyb_meter ? tsc_rdtsc() : 0;                 /* §hyb-meter */
        ULONG64 cyc0_ = 0;
        const BOOLEAN hm_split_ = hm_t0_ && g_wsplit && apic_bus_kernel();
        if (hm_split_) QueryThreadCycleTime(GetCurrentThread(), &cyc0_);
        HRESULT hr = WHvRunVirtualProcessor(g_part, 0, &k->ex, sizeof k->ex);
        if (hm_t0_) {
            UINT64 d_ = tsc_rdtsc() - hm_t0_;
            /* §whpx-split — HLT sleeps inside the hypervisor and WHPX's runtime counter counts it (TotalRuntime ≈ wall, measured
             *   12-15: XP xpwork «busy» 110 of 110 s).  The thread's cycle count does not grow while the VP sleeps (root scheduler:
             *   the VP runs on this thread) — the entry's wall minus those cycles is «쉼».  Long entries only (≥ 20 µs). */
            if (hm_split_ && g_hm_dbg) {                                     /* WHPX_STAT — gap (wall - thread cycles) by entry length */
                ULONG64 cyc1_ = 0; QueryThreadCycleTime(GetCurrentThread(), &cyc1_);
                const UINT64 r_ = cyc1_ - cyc0_, us_ = d_ / (tsc_per_us ? tsc_per_us : 1);
                const int bk_ = us_ < 5 ? 0 : us_ < 20 ? 1 : us_ < 100 ? 2 : us_ < 1000 ? 3 : 4;
                g_hm_n[bk_]++; g_hm_wall[bk_] += d_; if (r_ < d_) g_hm_gap[bk_] += d_ - r_;
            }
            if (hm_split_ && d_ > 20u * (UINT64)tsc_per_us) {
                ULONG64 cyc1_ = 0; QueryThreadCycleTime(GetCurrentThread(), &cyc1_);
                const UINT64 ran_ = cyc1_ - cyc0_;                           /* (thread cycles tick at the TSC rate on this hardware) */
                if (ran_ < d_) { const UINT64 h_ = d_ - ran_; g_halt_ns += tsc_to_us(h_) * 1000u; hyb_meter_add_halt(h_); d_ = ran_; }
            }
            hyb_meter_add_run(d_);
        }
        if (g_dl_on) g_dl_ran = TRUE;                                        /* §hyb-dirty — bits to stage before the JIT */
        if (g_pf_on) { g_pf[PF_RUN] += tsc_rdtsc() - pf_r; g_pf_runs++; }
        InterlockedExchange(&g_in_run, 0);
        if (FAILED(hr)) { whpx_fail("WHvRunVirtualProcessor", hr); g_dead = TRUE; k->reason = VM_EXIT_UNKNOWN; break; }
        { UINT64 t0 = pf_now(); wv_pull(k); if (g_pf_on) g_pf[PF_PULL] += tsc_rdtsc() - t0; }
        if (k->ex.ExitReason == WHvRunVpExitReasonCanceled) InterlockedExchange(&g_kick, 0);
        {   /* WHPX_STAT=1 — exits by reason every 2 s + where the guest is (diagnosis) */
            static int on = -1; static UINT64 n[8], t0; static UINT32 lastport; static UINT64 lastgpa;
            if (on < 0) { const char *e = getenv("WHPX_STAT"); on = e && e[0] == '1'; g_hm_dbg = on; t0 = GetTickCount64();
                          if (on) { extern volatile int g_kstat_on; g_kstat_on = 1; } }   /* §kstat-dump — who kicks (timer.c · timer_timerfd.c) */
            if (on) {
                UINT32 r = k->ex.ExitReason;
                n[r == WHvRunVpExitReasonX64IoPortAccess ? 0 : r == WHvRunVpExitReasonMemoryAccess ? 1 :
                  r == WHvRunVpExitReasonX64Halt ? 2 : r == WHvRunVpExitReasonCanceled ? 3 :
                  r == WHvRunVpExitReasonX64InterruptWindow ? 4 : r == WHvRunVpExitReasonX64Cpuid ? 5 :
                  r == WHvRunVpExitReasonX64MsrAccess ? 6 : 7]++;
                if (r == WHvRunVpExitReasonX64IoPortAccess) lastport = k->ex.IoPortAccess.PortNumber;
                if (r == WHvRunVpExitReasonMemoryAccess) lastgpa = k->ex.MemoryAccess.Gpa;
                /* §exit-where (12-15 · 할 일 A1) — which port / MMIO address the exits go to (EOI = out 20h/A0h · LAPIC fee000b0 ·
                 *   virtio notify): top 10 per window.  key: io = bit 63 | write<<16 | port · mmio = gpa & ~3 | write */
                static UINT64 wk[64]; static UINT32 wn[64], wm; static UINT64 wdrop;
                if (r == WHvRunVpExitReasonX64IoPortAccess || r == WHvRunVpExitReasonMemoryAccess) {
                    UINT64 key = r == WHvRunVpExitReasonX64IoPortAccess
                        ? (1ull << 63) | ((UINT64)k->ex.IoPortAccess.AccessInfo.IsWrite << 16) | k->ex.IoPortAccess.PortNumber
                        : (k->ex.MemoryAccess.Gpa & ~3ull) | (UINT64)(k->ex.MemoryAccess.AccessInfo.AccessType == WHvMemoryAccessWrite);
                    UINT32 i = 0; while (i < wm && wk[i] != key) i++;
                    if (i < wm) wn[i]++; else if (wm < 64) { wk[wm] = key; wn[wm++] = 1; } else wdrop++;
                }
                if (GetTickCount64() - t0 >= 2000 && wm) {
                    char wb_[400]; int o = 0; wb_[0] = 0;
                    for (int t = 0; t < 10 && o < (int)sizeof wb_ - 40; t++) {
                        UINT32 bi = 0; for (UINT32 i = 1; i < wm; i++) if (wn[i] > wn[bi]) bi = i;
                        if (!wn[bi]) break;
                        const UINT64 key = wk[bi];
                        if (key >> 63) o += snprintf(wb_ + o, sizeof wb_ - o, " %s%x:%u", (key >> 16) & 1 ? "out" : "in", (unsigned)(key & 0xFFFF), wn[bi]);
                        else o += snprintf(wb_ + o, sizeof wb_ - o, " %s%llx:%u", key & 1 ? "w" : "r", (unsigned long long)(key & ~3ull), wn[bi]);
                        wn[bi] = 0;
                    }
                    fprintf(stderr, "[whpx-stat]   exits at (2 s):%s%s\n", wb_, wdrop ? " (+ more)" : "");
                    wm = 0; wdrop = 0;
                }
                /* where the guest was when a kick (Canceled) took it out — a sampler at random moments; top 6 per window */
                static UINT32 sk[32], sn[32]; static UINT32 sm;
                if (r == WHvRunVpExitReasonCanceled) {
                    UINT32 key = ((UINT32)k->r[R_CS].Segment.Selector << 16) | (UINT32)(RV(k, R_RIP) & 0xFFF0u);   /* 16-byte bins */
                    UINT32 i = 0; while (i < sm && sk[i] != key) i++;
                    if (i < sm) sn[i]++; else if (sm < 32) { sk[sm] = key; sn[sm++] = 1; }
                }
                if (GetTickCount64() - t0 >= 2000 && sm) {
                    char b[200]; int o = 0;
                    for (int t = 0; t < 6; t++) {
                        UINT32 bi = 0; for (UINT32 i = 1; i < sm; i++) if (sn[i] > sn[bi]) bi = i;
                        if (!sn[bi]) break;
                        o += snprintf(b + o, sizeof b - o, " %x:%x0:%u", sk[bi] >> 16, (sk[bi] & 0xFFFFu) >> 4, sn[bi]); sn[bi] = 0;
                    }
                    fprintf(stderr, "[whpx-stat] kicked at (cs:ip/16):%s\n", b);
                    {   extern int timer_dbg_dump(char *, int), timer_kick_dump(char *, int);   /* function addresses — llvm-symbolizer on the debug exe */
                        char kl[640]; int kn = snprintf(kl, sizeof kl, "[whpx-stat]   bspq=");
                        kn += timer_dbg_dump(kl + kn, (int)sizeof kl - kn);
                        kn += snprintf(kl + kn, sizeof kl - kn, " kick="); kn += timer_kick_dump(kl + kn, (int)sizeof kl - kn);
                        fprintf(stderr, "%s (base %p)\n", kl, (void *)&w_io_fuse); }
                    if (g_hm_dbg) {
                        static const char *nm[5] = { "<5", "5-20", "20-100", "100-1k", ">=1k" };
                        char hb[400]; int ho = snprintf(hb, sizeof hb, "[whpx-stat]   entries us n/wall ms/gap ms:");
                        for (int q = 0; q < 5; q++) {
                            ho += snprintf(hb + ho, sizeof hb - ho, " %s %llu/%llu/%llu", nm[q], (unsigned long long)g_hm_n[q],
                                           (unsigned long long)(g_hm_wall[q] / (tsc_per_us * 1000u)), (unsigned long long)(g_hm_gap[q] / (tsc_per_us * 1000u)));
                            g_hm_n[q] = g_hm_wall[q] = g_hm_gap[q] = 0;
                        }
                        fprintf(stderr, "%s\n", hb);
                    }
                    {   static UINT32 shown[16]; static UINT32 nshown;   /* the code at the top 3 bins, once each (real mode: cs*16+ip) */
                        UINT32 key = 0, best = 0;
                        const char *bp_ = b; int adv = 0;
                        for (int tb = 0; tb < 3 && sscanf(bp_, " %x:%x%n", &key, &best, &adv) == 2; tb++, bp_ += adv, bp_ = strchr(bp_, ' ') ? strchr(bp_, ' ') : bp_ + strlen(bp_)) {
                            UINT32 lin = (key << 4) + best, j = 0;
                            while (j < nshown && shown[j] != lin) j++;
                            if (j == nshown && nshown < 16) {
                                shown[nshown++] = lin;
                                const UINT8 *pp = phys_ptr(lin & ~0xFULL, FALSE);
                                if (pp) {
                                    char hx[200]; int q = 0;
                                    for (int c = -32; c < 48; c++) q += snprintf(hx + q, sizeof hx - q, "%02x", pp[c]);
                                    fprintf(stderr, "[whpx-stat]   code @%x (-32..+48): %s\n", lin, hx);
                                }
                            }
                        }
                    }
                    sm = 0;
                }
                if (GetTickCount64() - t0 >= 2000) {
                    t0 = GetTickCount64();
                    fprintf(stderr, "[whpx-stat] io %llu mmio %llu hlt %llu cancel %llu win %llu cpuid %llu msr %llu other %llu · "
                            "%x:%llx efl %llx cr0 %llx · port %x gpa %llx · pend %llx\n",
                            n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7], (unsigned)k->r[R_CS].Segment.Selector,
                            (unsigned long long)RV(k, R_RIP), (unsigned long long)RV(k, R_RFL), (unsigned long long)RV(k, R_CR0),
                            lastport, (unsigned long long)lastgpa, (unsigned long long)k->r[R_PEND].Reg64);
                    fprintf(stderr, "[whpx-stat]   io single %llu · string %llu (elements %llu)\n",
                            (unsigned long long)g_st_io_single, (unsigned long long)g_st_io_str, (unsigned long long)g_st_io_str_elems);
                    {   extern void pic_debug_state(UINT8 out[6]);
                        UINT8 ps[6]; pic_debug_state(ps);
                        fprintf(stderr, "[whpx-stat]   pic irr %02x isr %02x imr %02x · slave irr %02x isr %02x imr %02x · track %d · winreq %u\n",
                                ps[0], ps[1], ps[2], ps[3], ps[4], ps[5], g_deliver_track_vec,
                                (unsigned)k->r[R_DELIV].DeliverabilityNotifications.InterruptNotification);
                    }
                    memset(n, 0, sizeof n);
                }
            }
        }
        {   UINT64 t0 = pf_now(); BOOLEAN out = classify(v, k);
            if (g_pf_on) g_pf[PF_CLASSIFY] += tsc_rdtsc() - t0;
            if (out) break; }
    }

    {   /* §whpx-leaf — «exactly that instruction» after the fact: the BP hit at the next RIP, or nothing ran at all */
        BOOLEAN armed = g_leaf_armed;
        if (armed) leaf_disarm(k);
        BOOLEAN nothing = !g_leaf_hit && RV(k, R_RIP) == rip_pre && k->reason == VM_EXIT_INTR;
        BOOLEAN leaf_pf = FALSE;
        if (want && !g_dead) {                                 /* §leaf-pf */
            ensure_slow(k);
            const UINT64 cr2 = RV(k, R_CR2);
            leaf_pf = (cr2 & ~0xFFFFFFFFull) != LEAF_CR2_TAG;
            if (!leaf_pf) { RV(k, R_CR2) = (UINT32)cr2; k->dirty = TRUE; }
        }
        g_vm_step_bounded = armed && !leaf_pf && ((g_leaf_hit == 1 && RV(k, R_RIP) == g_leaf_bp_rip) || nothing);
        if (want && !g_vm_step_bounded) {
            g_vm_step_unbounded_n++;
            static UINT32 named;
            if (named++ < 12)
                fprintf(stderr, "[leaf-unbounded] #%llu reason=%d hit=%d armed=%d pf=%d rip=%llx want %llx\n",
                        (unsigned long long)g_vm_step_unbounded_n, (int)k->reason, g_leaf_hit, (int)armed, (int)leaf_pf,
                        (unsigned long long)RV(k, R_RIP), (unsigned long long)g_leaf_bp_rip);
        }
        g_leaf_bp_lin = 0;                                     /* one-shot — the next gap arms again */
        /* §whpx-msr-learn — a bounded leaf that was exactly `rdmsr` of a hypervisor-owned constant MSR: keep the answer */
        if (want && g_vm_step_bounded && RV(k, R_RIP) == rip_pre + 2u) msr_learn_from_leaf(k, rip_pre);
    }
    if (g_pf_on) { g_pf_exits++; g_pf_last_ret = tsc_rdtsc(); pf_report(); }
    /* deferred ACK: the ExtInt left the pending slot = the CPU took it */
    if (g_deliver_track_vec >= 0 && !k->r[R_PEND].PendingInterruption.InterruptionPending) {
        g_delivered_vec = g_deliver_track_vec;
        g_deliver_track_vec = -1;
    }
    if (g_ext_ev >= 0 && !g_dead) {                            /* §whpx-split — the ExtInt left WHvRegisterPendingEvent = taken */
        WHV_REGISTER_VALUE x;
        if (get_one(WHvRegisterPendingEvent, &x.Reg64) && !x.ExtIntEvent.EventPending && !k->r[R_PEND].PendingInterruption.InterruptionPending) {
            g_delivered_vec = g_ext_ev; g_ext_ev = -1;
        }
    }
}
static vm_exit_t w_get_exit_reason(vcpu_t *v) { return WV(v)->reason; }
static UINT64    w_get_raw_exit(vcpu_t *v)    { return WV(v)->ex.ExitReason; }

static const vm_ops_t whpx_ops = {
    .get_rax = w_get_rax, .set_rax = w_set_rax, .get_rsp = w_get_rsp, .set_rsp = w_set_rsp,
    .get_rip = w_get_rip, .set_rip = w_set_rip, .get_rflags = w_get_rflags, .set_rflags = w_set_rflags,
    .get_gpr = w_get_gpr, .set_gpr = w_set_gpr,
    .get_cr0 = w_get_cr0, .set_cr0 = w_set_cr0, .get_cr3 = w_get_cr3, .set_cr3 = w_set_cr3,
    .get_cr4 = w_get_cr4, .set_cr4 = w_set_cr4, .get_cr2 = w_get_cr2, .set_cr2 = w_set_cr2,
    .get_fault_addr = w_get_fault_addr,
    .get_seg = w_get_seg, .set_seg = w_set_seg,
    .get_cpl = w_get_cpl, .set_cpl = w_set_cpl,
    .get_dr6 = w_get_dr6, .set_dr6 = w_set_dr6, .get_dr7 = w_get_dr7, .set_dr7 = w_set_dr7, .sync_dr = w_sync_dr,
    .inject_event = w_inject_event,
    .raise_smi = w_raise_smi,
    .read_msr = w_read_msr, .write_msr = w_write_msr,
    .get_exit_excp_err_code = w_get_exit_excp_err_code,
    .vmrun = w_vmrun,
    .get_exit_reason = w_get_exit_reason, .get_exit_excp_vec = w_get_exit_excp_vec,
    .get_io_info = w_get_io_info, .get_npf_info = w_get_npf_info, .get_raw_exit = w_get_raw_exit,
    .get_mmio_info = w_get_mmio_info, .complete_mmio_read = w_complete_mmio_read,
    .get_msr_info = w_get_msr_info, .complete_msr = w_complete_msr,
    .complete_io_read = w_complete_io_read, .prime_io_write = w_prime_io_write,
    .io_fuse = w_io_fuse,           /* §whpx-fuse */
    .io_str_buf = w_io_str_buf, .io_is_string = w_io_is_string,
    .flush_pending_io = w_flush_pending_io, .run_pending_completion = w_run_pending_completion,
    .enable_host_intr = w_host_intr, .disable_host_intr = w_host_intr, .get_intr_vector = w_get_intr_vector,
    .save_hw_state = w_save_hw_state, .load_hw_state = w_load_hw_state,
    .fpu_area = w_fpu_area, .fpu_load = w_fpu_load, .fpu_store = w_fpu_store,
    .msrs_get = w_msrs_get, .msrs_set = w_msrs_set,
    .backend_id = VM_BACKEND_KVM,          /* blob + attrib encoding are KVM's — snapshots cross over */
    .set_page_perm = w_set_page_perm, .remap_page = w_remap_page, .map_region = w_map_region,
    .request_irq_window = w_request_irq_window, .clear_irq_window = w_clear_irq_window,
    .irq_injectable = w_irq_injectable,
    .defers_irq_ack = TRUE,
    .irq_delivered_vector = w_irq_delivered_vector,
    .get_event = w_get_event, .set_event = w_set_event,
    .get_pending_vintr = w_get_pending_vintr, .set_pending_vintr = w_set_pending_vintr,
    .clear_intr_state = w_clear_intr_state,
    .get_int_shadow = w_get_int_shadow, .set_int_shadow = w_set_int_shadow,
    .seg_db_bit = 10,
    .seg_attrib_is_hwst = TRUE,
    .ctrl_area = w_ctrl_area,
};
const vm_ops_t *kvm_backend_ops(void) { return &whpx_ops; }

/* ================================================================== */
/* Setup (kvm.h)                                                        */
/* ================================================================== */
static BOOLEAN whpx_wanted(void)
{
    const char *e = getenv("OSA_WHPX");
    return !(e && e[0] == '0');                      /* always, as KVM on Linux — OSA_WHPX=0 = off (comparison) */
}

/* §whpx-notice (사용자 11-26) — the box runner with no usable hypervisor (the «Windows Hypervisor Platform» feature off,
 * or virtualization off in the firmware) runs on the JIT only: say once, at the first run, what that costs and how to turn
 * it on.  Not in automated runs (TEST_ENGINE · OSA_HV_NOTICE=0): a modal stops the guest. */
static const char *const g_hv_notice[] = {
    "The Windows Hypervisor Platform is not available, so",
    "this PC runs on the JIT engine only.  The Host CPU",
    "(Direct) and Hybrid engines need it; without them",
    "Windows 9x and other heavy guests may run slower.",
    "",
    "To turn it on (then restart Windows):",
    "- Turn Windows features on or off > check",
    "  \"Windows Hypervisor Platform\", or in PowerShell",
    "  as administrator:",
    "    Enable-WindowsOptionalFeature -Online",
    "      -FeatureName HypervisorPlatform",
    "- Virtualization (VT-x / AMD-V) must be on in the",
    "  PC's BIOS/UEFI setup.",
    "",
    "Then choose Host CPU or Hybrid in Setup > Main >",
    "Execution Engine.",
};
static BOOLEAN whpx_present(void)
{
    if (!whpx_load()) return FALSE;
    WHV_CAPABILITY cap; UINT32 got = 0;
    memset(&cap, 0, sizeof cap);
    HRESULT hr = WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof cap, &got);
    return SUCCEEDED(hr) && cap.HypervisorPresent;
}

/* host_hv_present (host/vcpu_soft.c) with no VM: would a machine get WHPX for the guest — as kvm_backend_global_init */
BOOLEAN whpx_hv_present(void)
{
    const char *e = getenv("OSA_WHPX"), *qn = getenv("OSA_HV_NOTICE");
    return !(e && e[0] == '0') && !(qn && qn[0] == '2') && whpx_present();
}

int kvm_backend_global_init(void)
{
    const char *qn = getenv("OSA_HV_NOTICE");                     /* 2 = act as if absent (to see the notice) */
    if (!whpx_present() || (qn && qn[0] == '2')) {
        const char *q = qn;
        if (!getenv("TEST_ENGINE") && !(q && q[0] == '0')) {
            extern void ui_post_boot_notice(const char *title, const char *const *lines, UINT32 nlines);
            ui_post_boot_notice("Performance Notice", g_hv_notice, sizeof g_hv_notice / sizeof g_hv_notice[0]);
        }
        fprintf(stderr, "[whpx] no hypervisor (Windows Hypervisor Platform off?) — JIT only\n");
        serial_printf("[whpx] 하이퍼바이저 없음 (Windows 하이퍼바이저 플랫폼 꺼짐 · 펌웨어 가상화 꺼짐?) — JIT 만\n");
        return -1;
    }
    if (!whpx_wanted()) {
        serial_printf("[whpx] OSA_WHPX=0 — 게스트용 WHPX 안 세움 (JIT 만 · 실행 중 엔진 전환 없음)\n");
        return -1;
    }
    HRESULT hr;
    BOOLEAN umsr = TRUE;   /* §whpx-umsr — UnimplementedMsrAction=Exit (off on the second try) */
    {   /* what this hypervisor offers for a kernel-side local APIC (split irqchip's peer) · once in the log */
        WHV_CAPABILITY c; UINT32 got = 0; UINT64 icf = 0;
        memset(&c, 0, sizeof c);
        BOOLEAN lae = SUCCEEDED(WHvGetCapability(WHvCapabilityCodeFeatures, &c, sizeof c, &got)) && c.Features.LocalApicEmulation;
        (void)WHvGetCapability(WHvCapabilityCodeInterruptClockFrequency, &icf, sizeof icf, &got);
        serial_printf("[whpx] 로컬 APIC 에뮬 %a · 인터럽트 시계 %lu Hz\n", lae ? "있음" : "없음", icf);
    }
again:
    if (FAILED(hr = WHvCreatePartition(&g_part))) { whpx_fail("WHvCreatePartition", hr); return -1; }
    /* §r0-share — VP 0 = the guest · VP 1 = the JIT's ring-0 runtime (host/win/ring0_win.c): WHPX lets one partition per
     * process map memory, so the runtime VM lives HERE as a second VP instead of a partition of its own (Linux: its own KVM
     * VM).  Its view of the process is the high alias GPA = HVA + 2^46, clear of the guest's low GPAs. */
    {   const char *r0 = getenv("JIT_RING0");
        UINT32 nvp = (r0 && r0[0] == '0') ? 1u : 2u;
        if (FAILED(hr = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeProcessorCount, &nvp, sizeof nvp))) {
            whpx_fail("ProcessorCount", hr); return -1;
        }
        g_r0_slot = nvp == 2u;
    }
    WHV_EXTENDED_VM_EXITS ev; ev.AsUINT64 = 0;
    ev.X64CpuidExit = 1; ev.X64MsrExit = 1; ev.ExceptionExit = 1;
    if (FAILED(hr = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeExtendedVmExits, &ev, sizeof ev))) {
        whpx_fail("ExtendedVmExits", hr); return -1;
    }
    { const char *u = getenv("WHPX_UD"); g_xb_base = (u && u[0] == '0') ? 0 : (1ull << 6); }
    { const char *d = getenv("WHPX_XBDBG"); g_xb_dbg = d ? strtoull(d, NULL, 16) : 0; }   /* #UD only — §whpx-rsm (WHPX_UD=0: off · diagnosis) */
    UINT64 xb = 0;                                             /* nothing until needed — xbitmap_sync before each entry */
    if (FAILED(hr = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeExceptionExitBitmap, &xb, sizeof xb))) {
        whpx_fail("ExceptionExitBitmap", hr); return -1;
    }
    WHV_X64_MSR_EXIT_BITMAP mb; mb.AsUINT64 = 0;
    mb.UnhandledMsrs = 1; mb.TscMsrRead = 1; mb.TscMsrWrite = 1; mb.McUpdatePatchLevelMsrRead = 1;   /* msr_emu's */
    /* ★§whpx-misc-enable — IA32_MISC_ENABLE (1A0h) is msr_emu's too.  Hyper-V on an AMD host answers a read with #GP
     *   itself (no exit — measured 12-06): Linux's verify_cpu reads it on an Intel CPUID (our P4) to clear XD_DISABLE, and
     *   the i386 Debian kernel took the #GP with no IDT yet → triple fault → reset loop.  KVM emulates it (Linux never saw). */
    mb.MiscEnableMsrRead = 1;   /* (no effect on the AMD dev PC — the property below is what works there) */
    if (machine_get()->has_lapic) mb.ApicBaseMsrWrite = 1;   /* §whpx-apicbase — the guest's APIC_BASE writes go to lapic.c */
    if (umsr) {   WHV_MSR_ACTION act = WHvMsrActionExit;   /* an MSR the hypervisor does not implement: exit to us (msr_emu) — not #GP */
        HRESULT h2 = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeUnimplementedMsrAction, &act, sizeof act);
        if (FAILED(h2)) serial_printf("[whpx] ★UnimplementedMsrAction=Exit refused (%x) — MSRs Hyper-V lacks (1A0h on AMD) #GP the guest\n", (UINT64)(UINT32)h2);
    }
    if (FAILED(hr = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeX64MsrExitBitmap, &mb, sizeof mb)))
        whpx_fail("X64MsrExitBitmap (every MSR exits then — this file sorts them)", hr);
    static UINT32 leaves[96]; UINT32 nl = 0;
    for (UINT32 f = 0; f <= 0x1F; f++) leaves[nl++] = f;
    for (UINT32 f = 0x40000000u; f <= 0x4000000Fu; f++) leaves[nl++] = f;
    for (UINT32 f = 0x80000000u; f <= 0x8000001Fu; f++) leaves[nl++] = f;
    if (FAILED(hr = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeCpuidExitList, leaves, nl * sizeof leaves[0]))) {
        whpx_fail("CpuidExitList", hr); return -1;
    }
    {   /* §whpx-split — the hypervisor's xAPIC for a machine with a local APIC (before WHvSetupPartition) */
        const char *e = getenv("WHPX_SPLIT");
        WHV_CAPABILITY c; UINT32 got = 0; memset(&c, 0, sizeof c);
        const BOOLEAN lae = SUCCEEDED(WHvGetCapability(WHvCapabilityCodeFeatures, &c, sizeof c, &got)) && c.Features.LocalApicEmulation;
        /* on by default (사용자 12-15 — Debian dd 4k direct HV 50 → 68 MB/s · HYBRID 60–67) · the machine's Setup ▶ Engine ▶
         *   Hypervisor APIC = Off keeps it out (XP — its TPR writes · DESIGN-WINDOWS-PORT §whpx-split) · WHPX_SPLIT=0|1 wins over both */
        const BOOLEAN want = e ? e[0] != '0' : setup_cfg_hv_apic() != 2;
        if (want && machine_get()->has_lapic && lae && p_gics2 && p_sics2 && p_reqint) {
            WHV_X64_LOCAL_APIC_EMULATION_MODE m = WHvX64LocalApicEmulationModeXApic;
            HRESULT h2 = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeLocalApicEmulationMode, &m, sizeof m);
            if (SUCCEEDED(h2)) {
                g_wsplit = TRUE;
                if (!getenv("VAPIC")) _putenv_s("VAPIC", "0");   /* §whpx-split — no TPR record peer (vapic.c reads it at machine init) */
                mb.ApicBaseMsrWrite = 1;
                (void)WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeX64MsrExitBitmap, &mb, sizeof mb);
                /* INIT·SIPI from the guest's ICR come to us, not to the partition's other VPs: VP 1 is the JIT's ring-0 VM
                 *   (§r0-share) and SeaBIOS's «all but self» AP wake-up reset it (12-15).  One guest CPU — dropped, as lapic.c does. */
                ev.X64ApicInitSipiExitTrap = 1;
                HRESULT h3 = WHvSetPartitionProperty(g_part, WHvPartitionPropertyCodeExtendedVmExits, &ev, sizeof ev);
                if (FAILED(h3)) serial_printf("[whpx-split] ★InitSipi 트랩 거절 (%x) — 링 0 VM 이 게스트의 INIT·SIPI 를 받을 수 있다\n", (UINT64)(UINT32)h3);
                serial_printf("[whpx-split] 켬 — 로컬 APIC = 하이퍼바이저 xAPIC (HV 엔진) · lapic.c (JIT) · VAPIC %a\n", getenv("VAPIC"));
            } else serial_printf("[whpx-split] ★LocalApicEmulationMode 거절 (%x) — lapic.c 그대로\n", (UINT64)(UINT32)h2);
        }
        else if (!want && machine_get()->has_lapic)
            serial_printf("[whpx-split] 끔 (%a) — 로컬 APIC = lapic.c\n", e ? "WHPX_SPLIT=0" : "Setup ▶ Hypervisor APIC = Off");
        else if (want && machine_get()->has_lapic)
            serial_printf("[whpx-split] 못 켬 — LAPIC 머신 %d · 에뮬 %d · API %d%d%d\n", (INT64)machine_get()->has_lapic, (INT64)lae,
                          (INT64)(p_gics2 != NULL), (INT64)(p_sics2 != NULL), (INT64)(p_reqint != NULL));
    }
    if (FAILED(hr = WHvSetupPartition(g_part))) {
        /* ★§whpx-umsr (12-21) — Windows 11 26H2 (10.0.26300 · Ryzen 7 7745) takes UnimplementedMsrAction=Exit at
         *   WHvSetPartitionProperty but then refuses the setup with E_INVALIDARG (measured: every other property alone is
         *   fine · without this one setup = S_OK).  Make the partition again without it — the MSRs Hyper-V lacks #GP the
         *   guest then (1A0h on AMD — §whpx-misc-enable), which beats no hypervisor at all. */
        if (umsr && hr == E_INVALIDARG && p_delp) {
            p_delp(g_part); g_part = NULL; umsr = FALSE;
            fprintf(stderr, "[whpx] setup refused with UnimplementedMsrAction=Exit (hr=0x%08lx) — again without it\n", (unsigned long)hr);
            serial_printf("[whpx] ★§whpx-umsr — UnimplementedMsrAction=Exit 로 셋업 거절 (%x) — 빼고 다시 (Hyper-V 에 없는 MSR 은 게스트에 #GP)\n", (UINT64)(UINT32)hr);
            goto again;
        }
        whpx_fail("WHvSetupPartition", hr); return -1;
    }
    if (FAILED(hr = WHvCreateVirtualProcessor(g_part, 0, 0))) { whpx_fail("WHvCreateVirtualProcessor", hr); return -1; }
    if (FAILED(hr = WHvEmulatorCreateEmulator(&g_emu_cb, &g_emu))) { whpx_fail("WHvEmulatorCreateEmulator", hr); return -1; }
    {   /* WHPX_CANCEL_TEST=1 — does a cancel issued while the VP is NOT running carry over to the next Run? (§whpx-kick) */
        const char *ct = getenv("WHPX_CANCEL_TEST");
        if (ct && ct[0] == '1') {
            WHV_RUN_VP_EXIT_CONTEXT x; memset(&x, 0, sizeof x);
            HRESULT h1 = WHvCancelRunVirtualProcessor(g_part, 0, 0);
            HRESULT h2 = WHvRunVirtualProcessor(g_part, 0, &x, sizeof x);
            fprintf(stderr, "[whpx] cancel-test: cancel hr=0x%08lx · run hr=0x%08lx exit=0x%x (0x2001 = Canceled → sticky)\n",
                    (unsigned long)h1, (unsigned long)h2, (unsigned)x.ExitReason);
        }
    }
    fpn_init();
    {   extern BOOLEAN (*g_hv_would_trap)(UINT64, BOOLEAN);
        g_hv_would_trap = whpx_hv_would_trap;                   /* §hyb-meter (kvm.c does the same) */
        g_hyb_hvt_rebuild = w_hvt_rebuild; }                    /* §hyb-hvt */
    regsets_init();                                           /* §whpx-regs */
    {   /* WHPX_REGBENCH=1 — what a register call costs: fixed per call, or per register? (design input, 11-26) */
        const char *rb = getenv("WHPX_REGBENCH");
        if (rb && rb[0] == '1') {
            WHV_REGISTER_VALUE x[R_N];
            UINT32 ns[] = { 1, 2, 4, 10, R_N };
            for (UINT32 j = 0; j < sizeof ns / sizeof ns[0]; j++) {
                LARGE_INTEGER f, t0, t1, t2;                       /* (TSC is not calibrated yet here) */
                QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
                for (int i = 0; i < 2000; i++) WHvGetVirtualProcessorRegisters(g_part, 0, g_rn, ns[j], x);
                QueryPerformanceCounter(&t1);
                for (int i = 0; i < 2000; i++) WHvSetVirtualProcessorRegisters(g_part, 0, g_rn, ns[j], x);
                QueryPerformanceCounter(&t2);
                fprintf(stderr, "[whpx-regbench] %2u regs: get %.2f us · set %.2f us\n", ns[j],
                        (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)f.QuadPart / 2000.0,
                        (double)(t2.QuadPart - t1.QuadPart) * 1e6 / (double)f.QuadPart / 2000.0);
            }
            for (int r = 0; r < R_N; r++) {                   /* each one alone */
                LARGE_INTEGER f, t0, t1, t2;
                QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
                for (int i = 0; i < 500; i++) WHvGetVirtualProcessorRegisters(g_part, 0, &g_rn[r], 1, x);
                QueryPerformanceCounter(&t1);
                for (int i = 0; i < 500; i++) WHvSetVirtualProcessorRegisters(g_part, 0, &g_rn[r], 1, x);
                QueryPerformanceCounter(&t2);
                fprintf(stderr, "[whpx-regbench] reg #%2d (0x%08x): get %.2f us · set %.2f us\n", r, (unsigned)g_rn[r],
                        (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)f.QuadPart / 500.0,
                        (double)(t2.QuadPart - t1.QuadPart) * 1e6 / (double)f.QuadPart / 500.0);
            }
        }
    }
    CreateThread(NULL, 0, net_thread, NULL, 0, NULL);
    serial_printf("[whpx] 파티션 준비 (HV 축 = Windows 하이퍼바이저 플랫폼)\n");
    fprintf(stderr, "[whpx] partition ready\n");
    return 0;
}

int kvm_backend_set_ram(UINT64 size, void *hva)
{
    g_managed = size / PGSZ;
    g_pm = (pg_t *)calloc(g_managed, sizeof *g_pm);
    if (!g_pm) return -1;
    for (UINT64 p = 0; p < g_managed; p++) { g_pm[p].hva = (UINT8 *)hva + p * PGSZ; g_pm[p].kind = PG_RAM; }
    g_map_dirty = TRUE;
    return 0;
}

int kvm_backend_create_vcpu(vcpu_t *v, UINT16 cs_sel, UINT64 cs_base, UINT64 ip)
{
    wv_t *k = (wv_t *)calloc(1, sizeof *k);
    if (!k) return -1;
    k->pub = v;
    v->ops = &whpx_ops;
    v->backend = k;
    gtsc_bind((UINT32)(tsc_per_us * 1000u), 0);                /* no TSC scaling on this API — the host rate */
    wv_pull_all(k);                                           /* §whpx-regs — the one full fetch (slow + ours too) */
    k->r[R_CS].Segment.Selector = cs_sel; k->r[R_CS].Segment.Base = cs_base; k->r[R_CS].Segment.Limit = 0xFFFF;
    RV(k, R_RIP) = ip; RV(k, R_RFL) = 0x2;
    k->dirty = TRUE;
    wv_push(k);
    fx_get(k->fxsave);
    return 0;
}

/* ── the rest of kvm.h's surface: not on this axis yet (header) ── */
/* §hyb-dirty — on: the RAM ranges are mapped again with TrackDirtyPages before the next entry (apply_maps · map_same sees the
 * flag change).  No WHvQueryGpaRangeDirtyBitmap (pre-1903): stays off — run.c / the engine switch take the whole flush. */
void kvm_backend_enable_dirty_log(BOOLEAN on)
{
    BOOLEAN want = on && p_qdb != NULL;
    if (g_dl_on != want) { g_dl_on = want; g_map_dirty = TRUE; }
}
BOOLEAN kvm_backend_dirty_log_on(void) { return g_dl_on; }
/* ★staged OUTSIDE the ring-0 VM: collect (below) runs at the JIT's entry, which is inside the runtime VM (VP 1 · §r0-share),
 *   and a WHPX call made there does not come back (11-27, §hyb-meter).  So the bitmaps are read here — run.c jit_step, just
 *   before the JIT window, and only when the guest VP ran since — into the pending set collect hands out. */
void kvm_backend_dirty_stage(void)
{
    if (!g_dl_on || !g_dl_ran) return;
    g_dl_ran = FALSE;
    g_dl_qcalls = g_dl_qpages = 0;
    UINT64 found = 0;
    for (UINT32 h = 0; h < g_have_n; h++) found += dl_stage_map(&g_have[h]);
    hyb_meter_note_dirty_query(g_dl_qcalls, g_dl_qpages, found);   /* §dl-split */
    if (gs_on()) { g_gs_st++; gs_report(); }
}
/* the guest RAM pages the HV engine wrote since the last call — one cb per page (no WHPX call: kvm_backend_dirty_stage read them) */
UINT64 kvm_backend_dirty_collect(void (*cb)(UINT64 gpa, void *arg), void *arg)
{
    if (!g_dl_on) return 0;
    UINT64 n = 0;
    if (g_dl_pend) {
        for (UINT64 i = 0; i < (g_dl_pend_pages + 63) / 64; i++)
            for (UINT64 b = g_dl_pend[i]; b; b &= b - 1) { cb((i * 64 + (UINT64)__builtin_ctzll(b)) * PGSZ, arg); n++; }
        memset(g_dl_pend, 0, (g_dl_pend_pages + 63) / 64 * 8);
    }
    for (UINT32 i = 0; i < g_dl_hi_n; i++) { cb(g_dl_hi[i] * PGSZ, arg); n++; }   /* §dl-backing — high GPAs */
    g_dl_hi_n = 0;
    return n;
}
BOOLEAN kvm_backend_page_is_dirty(UINT64 gpa) { (void)gpa; return TRUE; }
void    kvm_backend_reset_perms(void *hva)
{
    for (UINT64 p = 0; p < g_managed; p++) { g_pm[p].hva = (UINT8 *)hva + p * PGSZ; g_pm[p].kind = PG_RAM; }
    g_map_dirty = TRUE;
}

/* kvm.c's AMD Zen VME erratum answer — a host CPU question, the same on Windows */
int kvm_host_needs_vme_mask(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 0;
    do {
        if (getenv("KVM_FORCE_VME")) break;
        unsigned a, b, c, d;
        if (!__get_cpuid(0, &a, &b, &c, &d)) break;
        if (!(b == 0x68747541 && d == 0x69746E65 && c == 0x444D4163)) break;
        if (!__get_cpuid(1, &a, &b, &c, &d)) break;
        unsigned bf = (a >> 8) & 0xF, fam = bf + (bf == 0xF ? ((a >> 20) & 0xFF) : 0);
        cached = (fam == 0x17);
    } while (0);
    if (cached) fprintf(stderr, "[whpx] AMD Zen VME erratum host — masking guest CPUID.1.EDX.VME on BOTH engines\n");
    return cached;
}
/* §kirq (kvm.c) — not on WHPX: the 8259 pair and the 8254 stay ours on both engines. */
#include "guest/irq/kirq.h"
BOOLEAN kvm_backend_kirq(void) { return FALSE; }
BOOLEAN kvm_backend_kpit(void) { return FALSE; }
BOOLEAN kvm_backend_kosa(void) { return FALSE; }
BOOLEAN kvm_backend_kpit_gate2(UINT8 g) { (void)g; return FALSE; }
void kvm_boot_sector_seen(void) { }
BOOLEAN kvm_backend_kpit_late(void) { return FALSE; }
BOOLEAN kvm_backend_kpit_win(void) { return FALSE; }
void    kvm_backend_irq_line(UINT8 irq, BOOLEAN level) { (void)irq; (void)level; }
BOOLEAN kvm_backend_kpic_get(int slave, kirq_pic_t *s) { (void)slave; (void)s; return FALSE; }
BOOLEAN kvm_backend_kpic_set(int slave, const kirq_pic_t *s) { (void)slave; (void)s; return FALSE; }
BOOLEAN kvm_backend_kpit_get(kirq_pit_t *s) { (void)s; return FALSE; }
BOOLEAN kvm_backend_kpit_set(const kirq_pit_t *s) { (void)s; return FALSE; }
UINT64  kvm_backend_kpit_floor_ns(void) { return 0; }
INT64   kvm_backend_kclock_ns(void) { return 0; }
