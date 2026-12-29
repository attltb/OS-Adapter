/*
 * tools/kvm-harness/vcpu_harness.c — phase 3 increment 3 (run loop).
 *
 * The culmination of increments 1 (real ioport.c) and 2 (real mmio.c): this
 * links and drives the REAL production run loop — src/guest/vcpu.c's vcpu_run()
 * and vcpu_handle_exit() — on the KVM backend under glibc.  It proves the
 * unified exit dispatcher (PIO + MMIO + every other exit reason) is
 * host-agnostic and recompiles unchanged, closing the increment-1-measured
 * coupling: vcpu.c pulled in ui/ui.h -> render/surface.h -> <efilib.h>, which a
 * glibc build could not satisfy.  The efi.h + efilib.h shims (this dir) supply
 * the handful of scalar/opaque EFI types those headers reference; everything
 * the bare-metal run loop calls but the dev-box does not exercise (boot markers,
 * UI pause gate, jit gates, perf counters, IRQ dispatch, host reset) is
 * stubbed to its no-op/identity, exactly as increments 1-2 stubbed the PCI and
 * decode paths.
 *
 * Guest: out 0x80,0x5A ; write 0x3C to a trapped MMIO page ; read it back ; hlt.
 * Verifies the real vcpu_handle_exit routes PIO through ioport_dispatch and MMIO
 * through the increment-2 data channel (get_mmio_info -> mmio_try_access ->
 * complete_mmio_read).  The terminal hlt is the documented bare-metal-vs-KVM
 * gap: SVM/VMX do not intercept HLT, so the production switch has no VM_EXIT_HLT
 * case and treats it as fatal — which conveniently terminates vcpu_run here.
 * Giving HLT a real run-loop meaning under KVM (idle until a host IRQ / inject a
 * pending guest IRQ) is the NEXT increment (run-loop / host-init adaptation).
 *
 * Build & run:  make -C the VMM build (vmm.mk) run-vcpu
 */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "vm.h"
#include "kvm_backend.h"
#include "guest/cpu/x86/vm/vcpu.h"
#include "guest/ioport.h"
#include "guest/mmio.h"

/* ============================ globals the run loop reaches ============= */
vcpu_t *vcpu;                          /* the global singleton vcpu_run uses */
volatile UINT32 __pic_irq_dirty;       /* pic.h: 0 => no IRQ dispatch */
UINT64  tsc_pause_offset; BOOLEAN tsc_paused; UINT64 tsc_pause_start;  /* tsc.h */

/* guest-layer perm shadow (vm.c) — mmio.c region_for consults it */
UINTN  g_guest_num_pages;
UINT8 *guest_pages_perm;
UINT8 *guest_mem_base;   /* kvm.c AS1 SMRAM override reads it; NULL here disables that path */

/* ---- link-only stubs for the mmio.c / ioport.c decode + PCI paths the KVM
 * legs never take (mirrors pio_harness.c + mmio_harness.c). */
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

/* ---- run-loop dependencies stubbed to their inert behavior ---- */
void boot_marker(int s) { (void)s; }
void boot_marker_hex(UINT64 v, UINT32 y, UINT32 c) { (void)v; (void)y; (void)c; }
void boot_marker_vmexit(void) {}
void dbg_spark_poll(void) {}
BOOLEAN ui_is_guest_paused(void) { return FALSE; }      /* never paused */
static vm_reset_kind_t g_reset = VM_RESET_NONE;
vm_reset_kind_t vm_reset_pending(void) { return g_reset; }
vm_reset_kind_t vm_consume_reset(void) { vm_reset_kind_t k = g_reset; g_reset = VM_RESET_NONE; return k; }
BOOLEAN pic_has_pending(void) { return FALSE; }   /* no IRQ in this PIO+MMIO test */
/* host/event.h park wakeup: this test raises no guest IRQ, so the guest's
 * terminal HLT parks here.  Request a reset to terminate vcpu_run cleanly — the
 * HLT-park -> IRQ -> ISR cycle itself is exercised by the run-vcpu-hlt harness. */
void host_wait_for_event(void) { g_reset = VM_RESET_SOFT; }
void host_pause_idle(void) {}   /* UI pause gate not exercised in this harness */
void host_poll_events(void) {}   /* §2.4 between-vmexit drain — no host sources here */
void timer_hw_consume_preempt(void) {}   /* §2.4 step2 drain — no timer backend here */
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
void    try_irq_dispatch(void) {}
void    try_irq_dispatch_bsp(void) {}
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

/* ============================ the test ============================ */
#define GUEST_MEM_SIZE 0x100000u
#define MMIO_GPA       0x000E0000u

static UINT32 g_pio_captured = 0xFFFFFFFFu;
static UINT32 g_mmio_write   = 0xFFFFFFFFu;
static void   pio_out80(UINT16 p, UINT8 v) { (void)p; g_pio_captured = v; }
static void   dev_write(void *ctx, UINT32 a, UINT32 v, UINT32 sz) { (void)a; (void)sz; g_mmio_write = v; }
static UINT32 dev_read (void *ctx, UINT32 a, UINT32 sz) { (void)a; (void)sz; return 0xA5u; }

int main(void)
{
    if (kvm_backend_global_init() != 0) return 1;
    void *mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) { perror("mmap"); return 1; }
    if (kvm_backend_set_ram(GUEST_MEM_SIZE, mem) != 0) return 1;

    static UINT8 perm[GUEST_MEM_SIZE >> GUEST_PAGE_SHIFT];
    g_guest_num_pages = GUEST_MEM_SIZE >> GUEST_PAGE_SHIFT;
    guest_pages_perm  = perm;
    memset(perm, GUEST_PERM_RWX, sizeof perm);
    perm[MMIO_GPA >> GUEST_PAGE_SHIFT] = GUEST_PERM_R | GUEST_PERM_X;  /* trapping */

    /* real mode, CS=0:
     *   mov al,0x5A ; out 0x80,al            ; PIO
     *   mov ax,0xE000 ; mov ds,ax            ; DS:0 == 0xE0000
     *   mov bl,0x3C ; mov [0x0000],bl        ; MMIO write
     *   mov cl,[0x0000]                      ; MMIO read -> CL
     *   hlt                                                          */
    static const unsigned char code[] = {
        0xB0, 0x5A,              /* mov al, 0x5A     */
        0xE6, 0x80,              /* out 0x80, al     */
        0xB8, 0x00, 0xE0,        /* mov ax, 0xE000   */
        0x8E, 0xD8,              /* mov ds, ax       */
        0xB3, 0x3C,              /* mov bl, 0x3C     */
        0x88, 0x1E, 0x00, 0x00,  /* mov [0x0000], bl */
        0x8A, 0x0E, 0x00, 0x00,  /* mov cl, [0x0000] */
        0xF4,                    /* hlt              */
    };
    memcpy((unsigned char *)mem + 0x1000, code, sizeof code);

    vcpu_t v; memset(&v, 0, sizeof v);
    if (kvm_backend_create_vcpu(&v, 0, 0, 0x1000) != 0) return 1;
    vcpu = &v;

    v.ops->set_page_perm(&v, MMIO_GPA, FALSE, FALSE, FALSE);
    kvm_backend_flush_slots();

    ioport_init();
    ioport_set_write8(0x80, pio_out80);
    mmio_init();
    if (mmio_register(MMIO_GPA, 0x1000, MMIO_GPA, NULL, dev_read, dev_write) < 0) {
        printf("RESULT: FAIL — mmio_register full\n"); return 1;
    }

    /* Drive the REAL production run loop.  The guest's terminal HLT parks the
     * loop (DESIGN §2.3); our host_wait_for_event stub requests a reset, so
     * vcpu_run returns with reset_requested. */
    vm_exit_result_t r = vcpu_run(&v);

    UINT32 cl = (UINT32)(v.ops->get_gpr(&v, VM_GPR_RCX) & 0xFF);
    int ok = (g_pio_captured == 0x5A) && (g_mmio_write == 0x3C) && (cl == 0xA5) &&
             r.reset_requested;
    printf("  [%s] vcpu_handle_exit routed PIO out 0x80 -> 0x%02X (want 0x5A)\n",
           g_pio_captured == 0x5A ? "PASS" : "FAIL", g_pio_captured);
    printf("  [%s] vcpu_handle_exit routed MMIO write -> 0x%02X (want 0x3C)\n",
           g_mmio_write == 0x3C ? "PASS" : "FAIL", g_mmio_write);
    printf("  [%s] MMIO read 0xA5 reached guest CL=0x%02X via the data channel\n",
           cl == 0xA5 ? "PASS" : "FAIL", cl);
    printf("  [%s] terminal HLT parked the loop (not fatal); reset ended the run\n",
           r.reset_requested ? "PASS" : "FAIL");
    printf("%s\n", ok ? "RESULT: PASS — real vcpu_run drives PIO+MMIO dispatch on KVM under glibc."
                      : "RESULT: FAIL");
    return ok ? 0 : 1;
}
