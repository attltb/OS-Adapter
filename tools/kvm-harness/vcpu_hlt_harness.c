/*
 * tools/kvm-harness/vcpu_hlt_harness.c — phase 3 increment 4.
 *
 * Drives the REAL production run loop (src/guest/vcpu.c) through the KVM HLT
 * park cycle defined in DESIGN-LINUX-KVM-PIVOT §2.3.  Where increment 3 proved
 * vcpu_run routes PIO/MMIO, this proves it handles a halted guest the way a
 * userspace-irqchip VMM must: on KVM_EXIT_HLT it does NOT treat HLT as fatal
 * but parks, blocks on host events, and re-enters only once a guest IRQ is
 * deliverable — so the guest resumes into its ISR rather than skipping the
 * RIP-advanced HLT.
 *
 * The three run-loop seams the park depends on are mocked into a small state
 * machine (the rest of vcpu.c is the real thing):
 *   - host_wait_for_event(): the park's blocking primitive.  First park (guest
 *     halted, nothing pending) -> "an IRQ arrived" (pic pending := TRUE).
 *     Second park (after the ISR returned and main signalled done) -> request a
 *     reset so vcpu_run terminates.  Source-agnostic, exactly as §2.3 says.
 *   - pic_has_pending(): the deliverable-IRQ peek the park re-checks each wake.
 *   - try_irq_dispatch(): the injection the loop performs once pending — here it
 *     drives the real KVM backend (v->ops->inject_event = KVM_INTERRUPT).
 *
 * Guest (real mode, CS=0):
 *   main @0x2000: sti; hlt ; (ISR returns here) mov al,0xDD; out 0x80; hlt
 *   ISR  @0x3010: mov al,0xBB; mov [0x4000],al; iret      (IVT[0x21] -> 0x3010)
 * Expect: ISR ran (mem[0x4000]==0xBB) AFTER the park injected IRQ 0x21, the IRET
 * resumed main (out 0x80 == 0xDD), exactly one injection, and the run ended via
 * the second-HLT reset.
 *
 * Build & run:  make -C the VMM build (vmm.mk) run-vcpu-hlt
 */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "vm.h"
#include "kvm_backend.h"
#include "guest/cpu/x86/vm/vcpu.h"
#include "guest/ioport.h"
#include "guest/mmio.h"

vcpu_t *vcpu;
volatile UINT32 __pic_irq_dirty;
UINT64  tsc_pause_offset; BOOLEAN tsc_paused; UINT64 tsc_pause_start;
UINTN  g_guest_num_pages;
UINT8 *guest_pages_perm;
UINT8 *guest_mem_base;   /* kvm.c AS1 SMRAM override reads it; NULL here disables that path */

/* ---- link-only stubs for the decode/PCI paths the KVM legs never take ---- */
BOOLEAN pci_io_port_claimed(UINT16 p) { (void)p; return FALSE; }
void    pci_io_dispatch(const ioport_io_t *io) { (void)io; }
BOOLEAN x86_decode(const UINT8 *b, BOOLEAN d, void *o) { (void)b; (void)d; (void)o; return FALSE; }
UINT64  guest_himap_read(UINT64 g, UINT32 w) { (void)g; (void)w; return 0; }
void    guest_himap_write(UINT64 g, UINT32 w, UINT64 v) { (void)g; (void)w; (void)v; }
unsigned char **guest_pages;
int     bp_sw_active;
void    bp_check_write(UINT32 g) { (void)g; }
void    bp_check_read (UINT32 g) { (void)g; }
UINT32 *g_dc_stamp; UINT8 *g_dc_codebits; UINT32 g_dc_maxline;
void serial_print(const char *s) { (void)s; }
void serial_printf(const char *f, ...) { (void)f; }
void serial_putc(char c) { (void)c; }
void serial_print_hex8(UINT8 v) { (void)v; }
void serial_print_hex16(UINT16 v) { (void)v; }
void serial_print_hex32(UINT32 v) { (void)v; }
void serial_print_dec(UINT64 v) { (void)v; }

/* ---- inert run-loop deps ---- */
void boot_marker(int s) { (void)s; }
void boot_marker_hex(UINT64 v, UINT32 y, UINT32 c) { (void)v; (void)y; (void)c; }
void boot_marker_vmexit(void) {}
void dbg_spark_poll(void) {}
BOOLEAN ui_is_guest_paused(void) { return FALSE; }
void vc_do_reset(void) {}
void guest_cpu_mark_runnable(BOOLEAN r) { (void)r; }
BOOLEAN jit_in_test_mode(void) { return FALSE; }
UINT8   jit_in_markverify(void) { return 0; }
BOOLEAN jit_in_sustained(void) { return FALSE; }
BOOLEAN jit_consume_enter_request(void) { return FALSE; }
void    jit_set_sustained(BOOLEAN on) { (void)on; }
void    jit_note_vm_step(void) {}
void    jit_irqdbg_exc(vcpu_t *v, UINT8 vec, UINT32 err) { (void)v; (void)vec; (void)err; }
BOOLEAN jit_mv_hv_marker_hit(void) { return FALSE; }
UINTN   jit_run(vcpu_t *v) { (void)v; return 0; }
void    try_irq_dispatch_bsp(void) {}     /* loop-top path; pic_consume_irq_dirty is FALSE */
void    cpuid_handle_exit(vcpu_t *v) { (void)v; }
BOOLEAN cpbp_try_hit(vcpu_t *v) { (void)v; return FALSE; }
BOOLEAN bp_handle_db(void) { return FALSE; }
BOOLEAN smm_rsm(void) { return FALSE; }
void    checkpoint_break(void) {}
void    host_reset_warm(void) {}
void    meta_log_flush(void) {}
void perf_record_exit(vm_exit_t r) { (void)r; }
void perf_record_io(UINT16 p) { (void)p; }
void perf_record_npf(BOOLEAN w) { (void)w; }
void perf_record_handle_cycles(vm_exit_t r, UINT64 c) { (void)r; (void)c; }
void perf_record_io_handle_by_port(UINT16 p, UINT64 c) { (void)p; (void)c; }

/* ======================= the HLT-park state machine ======================= */
static BOOLEAN g_done;                 /* main signalled completion (out 0x80,0xDD) */
static BOOLEAN g_pending;              /* a guest IRQ is pending (mocked PIC IRR) */
static int     g_injected;             /* # of injections the run loop performed */
static vm_reset_kind_t g_reset = VM_RESET_NONE;

vm_reset_kind_t vm_reset_pending(void) { return g_reset; }
vm_reset_kind_t vm_consume_reset(void) { vm_reset_kind_t k = g_reset; g_reset = VM_RESET_NONE; return k; }
BOOLEAN pic_has_pending(void) { return g_pending; }

/* The park's blocking wait.  Source-agnostic: first park raises the IRQ, the
 * post-ISR park (main done) requests the terminating reset. */
void host_wait_for_event(void)
{
    if (!g_done) g_pending = TRUE;
    else         g_reset   = VM_RESET_SOFT;
}
void host_pause_idle(void) {}   /* UI pause gate not exercised in this harness */
void host_poll_events(void) {}   /* §2.4 between-vmexit drain — no host sources here */
void timer_hw_consume_preempt(void) {}   /* §2.4 step2 drain — no timer backend here */

/* The injection the run loop performs once an IRQ is deliverable — drives the
 * real KVM backend, exactly as the production try_irq_dispatch would. */
void try_irq_dispatch(void)
{
    if (!g_pending) return;
    vcpu->ops->inject_event(vcpu, 0x21, 0 /*EXTINT*/, 0, 0);   /* KVM_INTERRUPT */
    g_pending = FALSE;
    g_injected++;
}

#define GUEST_MEM_SIZE 0x100000u
static UINT32 g_io_done = 0;
static void pio_out80(UINT16 p, UINT8 v) { (void)p; g_io_done = v; if (v == 0xDD) g_done = TRUE; }

int main(void)
{
    if (kvm_backend_global_init() != 0) return 1;
    void *mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) { perror("mmap"); return 1; }
    if (kvm_backend_set_ram(GUEST_MEM_SIZE, mem) != 0) return 1;
    unsigned char *m = mem;

    static UINT8 perm[GUEST_MEM_SIZE >> GUEST_PAGE_SHIFT];
    g_guest_num_pages = GUEST_MEM_SIZE >> GUEST_PAGE_SHIFT;
    guest_pages_perm  = perm;
    memset(perm, GUEST_PERM_RWX, sizeof perm);

    /* IVT[0x21] = 0000:3010  (real-mode vector*4 = offset:segment) */
    m[0x21*4] = 0x10; m[0x21*4+1] = 0x30; m[0x21*4+2] = 0; m[0x21*4+3] = 0;
    /* ISR @0x3010: mov al,0xBB ; mov [0x4000],al ; iret */
    static const unsigned char isr[] = { 0xB0,0xBB, 0xA2,0x00,0x40, 0xCF };
    memcpy(m + 0x3010, isr, sizeof isr);
    /* main @0x2000: sti ; hlt ; mov al,0xDD ; out 0x80,al ; hlt */
    static const unsigned char code[] = { 0xFB, 0xF4, 0xB0,0xDD, 0xE6,0x80, 0xF4 };
    memcpy(m + 0x2000, code, sizeof code);

    vcpu_t v; memset(&v, 0, sizeof v);
    if (kvm_backend_create_vcpu(&v, 0, 0, 0x2000) != 0) return 1;
    vcpu = &v;

    ioport_init();
    ioport_set_write8(0x80, pio_out80);
    mmio_init();

    /* Drive the REAL run loop: sti;hlt -> park -> (host_wait raises IRQ) ->
     * try_irq_dispatch injects 0x21 -> re-enter -> ISR writes mem[0x4000] ->
     * iret -> out 0x80,0xDD -> 2nd hlt park -> reset -> return. */
    vm_exit_result_t r = vcpu_run(&v);

    UINT32 isr_mark = m[0x4000];
    int ok = (isr_mark == 0xBB) && (g_io_done == 0xDD) &&
             (g_injected == 1) && r.reset_requested;
    printf("  [%s] HLT parked, host event woke it, IRQ 0x21 injected (%d injection)\n",
           g_injected == 1 ? "PASS" : "FAIL", g_injected);
    printf("  [%s] guest resumed into ISR after injection (mem[0x4000]=0x%02X, want 0xBB)\n",
           isr_mark == 0xBB ? "PASS" : "FAIL", isr_mark);
    printf("  [%s] ISR iret resumed main past the HLT (out 0x80=0x%02X, want 0xDD)\n",
           g_io_done == 0xDD ? "PASS" : "FAIL", g_io_done);
    printf("  [%s] 2nd HLT parked, not skipped; reset ended the run\n",
           r.reset_requested ? "PASS" : "FAIL");
    printf("%s\n", ok ? "RESULT: PASS — real vcpu_run handles the KVM HLT park cycle (§2.3)."
                      : "RESULT: FAIL");
    return ok ? 0 : 1;
}
