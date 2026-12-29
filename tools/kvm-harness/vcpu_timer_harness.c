/*
 * tools/kvm-harness/vcpu_timer_harness.c — phase 3 increment 5 (host wait + real PIC).
 *
 * Builds on increment 4 (KVM HLT park) and increment 5a (real §5.4 host wait):
 * this version removes the mocked PIC/dispatch seam too, linking the REAL guest
 * 8259 PIC (src/guest/pic/pic.c).  The only thing standing in for hardware now
 * is the timer SOURCE — a real timerfd plays the part the bare-metal host APIC
 * timer played, raising the guest PIT's IRQ0 line each tick.
 *
 * Everything below the timer is real: the run loop (vcpu.c) parks on a real
 * poll(2) (host/kvm_wait.c), wakes on the timerfd, the callback drives the real
 * PIC (pic_spark_irq(0) -> IRR), the park's pic_has_pending() reads the real
 * IRR, try_irq_dispatch() pulls the real vector (pic_get_pending_vector, IRR->
 * ISR) and injects it via KVM_INTERRUPT, the guest ISR runs and EOIs through the
 * real PIC ioport path (out 0x20,0x20 -> ISR cleared), and the cycle repeats.
 * That full real-PIC round trip (mask/priority/ACK/EOI) is what increment 5
 * proves on the KVM run loop.
 *
 * Guest (real mode, CS=0), IRQ0 -> INT 08h (PIC master vector base 0x08):
 *   main @0x2000: sti ; L: hlt ; jmp L
 *   ISR  @0x3010: inc byte [0x4000] ; out 0x20,0x20 (EOI) ; iret   (IVT[8])
 *
 * lock.h is shadowed by the dev-box no-op shim (single vCPU thread; the real
 * cli/sti+APIC spinlock is ring-0 and migration-temporary — DESIGN §5.1).
 *
 * Build & run:  make -C the VMM build (vmm.mk) run-vcpu-timer
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/timerfd.h>

#include "vm.h"
#include "kvm_backend.h"
#include "host/event.h"
#include "guest/cpu/x86/vm/vcpu.h"
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "guest/pic/pic.h"
#include "guest/command.h"   /* real try_irq_dispatch / guest_cpu_mark_runnable */

vcpu_t *vcpu;
/* __pic_irq_dirty is now provided by the real pic.o (linked into this target). */
UINT64  tsc_pause_offset; BOOLEAN tsc_paused; UINT64 tsc_pause_start; UINT64 tsc_per_us;
UINTN  g_guest_num_pages;
UINT8 *guest_pages_perm;
UINT8 *guest_mem_base;   /* kvm.c AS1 SMRAM override reads it; NULL here disables that path */

/* ---- link-only stubs for the decode/PCI paths the KVM legs never take ---- */
BOOLEAN pci_io_port_claimed(UINT16 p) { (void)p; return FALSE; }
void    pci_io_dispatch(const ioport_io_t *io) { (void)io; }
void    timer_hw_consume_preempt(void) {}   /* §2.4 step2 drain — no timer backend here */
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
/* PIC pulls these (debug logging / snapshot registration / AP wake) — inert here. */
void _debug_printf_impl(int cls, const char *fmt, ...) { (void)cls; (void)fmt; }
UINT8 dbg_class_enabled[256];          /* all zero -> debug_printf compiles out */
void snapshot_register(void *ops) { (void)ops; }
void bsp_kick(void) {}                 /* single thread: no AP to wake */

/* ---- inert run-loop deps ---- */
void boot_marker(int s) { (void)s; }
void boot_marker_hex(UINT64 v, UINT32 y, UINT32 c) { (void)v; (void)y; (void)c; }
void boot_marker_vmexit(void) {}
void dbg_spark_poll(void) {}
BOOLEAN ui_is_guest_paused(void) { return FALSE; }
void vc_do_reset(void) {}
BOOLEAN apic_is_bsp(void) { return TRUE; }   /* command.c try_irq_dispatch gate */
BOOLEAN jit_in_test_mode(void) { return FALSE; }
UINT8   jit_in_markverify(void) { return 0; }
BOOLEAN jit_in_sustained(void) { return FALSE; }
BOOLEAN jit_consume_enter_request(void) { return FALSE; }
void    jit_set_sustained(BOOLEAN on) { (void)on; }
void    jit_note_vm_step(void) {}
void    jit_irqdbg_exc(vcpu_t *v, UINT8 vec, UINT32 err) { (void)v; (void)vec; (void)err; }
BOOLEAN jit_mv_hv_marker_hit(void) { return FALSE; }
UINTN   jit_run(vcpu_t *v) { (void)v; return 0; }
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

/* ---- dispatch glue: now the REAL PIC *and* the REAL command.c IRQ dispatch
 * (try_irq_dispatch / try_irq_dispatch_bsp / guest_cpu_mark_runnable come from
 * command.o).  Only the timer SOURCE and the run-ending reset stay mocked. ---- */
#define GUEST_MEM_SIZE 0x100000u
#define TARGET_TICKS   3

static unsigned char  *m;
static vm_reset_kind_t g_reset = VM_RESET_NONE;

vm_reset_kind_t vm_reset_pending(void) { return g_reset; }
vm_reset_kind_t vm_consume_reset(void) { vm_reset_kind_t k = g_reset; g_reset = VM_RESET_NONE; return k; }

/* timerfd source callback (real host_wait_for_event/poll).  Each expiry raises
 * the guest PIT's IRQ0 on the REAL PIC; after TARGET_TICKS serviced, end run. */
static int g_tfd;
static void timer_cb(void *ctx)
{
    (void)ctx;
    uint64_t exp; (void)!read(g_tfd, &exp, sizeof exp);
    if (m[0x4000] >= TARGET_TICKS) g_reset = VM_RESET_SOFT;
    else                           pic_spark_irq(0);   /* IRQ0 -> real IRR */
}

static double ms_now(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(void)
{
    if (kvm_backend_global_init() != 0) return 1;
    void *mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) { perror("mmap"); return 1; }
    if (kvm_backend_set_ram(GUEST_MEM_SIZE, mem) != 0) return 1;
    m = mem;

    static UINT8 perm[GUEST_MEM_SIZE >> GUEST_PAGE_SHIFT];
    g_guest_num_pages = GUEST_MEM_SIZE >> GUEST_PAGE_SHIFT;
    guest_pages_perm  = perm;
    memset(perm, GUEST_PERM_RWX, sizeof perm);

    /* IVT[8] = 0000:3010  (IRQ0 -> INT 08h, PIC master vector base) */
    m[8*4] = 0x10; m[8*4+1] = 0x30; m[8*4+2] = 0; m[8*4+3] = 0;
    static const unsigned char isr[]  = { 0xFE,0x06,0x00,0x40,   /* inc byte [0x4000] */
                                           0xB0,0x20, 0xE6,0x20,  /* mov al,0x20; out 0x20,al (EOI) */
                                           0xCF };                /* iret */
    static const unsigned char code[] = { 0xFB, 0xF4, 0xEB,0xFD };   /* sti; L: hlt; jmp L */
    memcpy(m + 0x3010, isr,  sizeof isr);
    memcpy(m + 0x2000, code, sizeof code);

    vcpu_t v; memset(&v, 0, sizeof v);
    if (kvm_backend_create_vcpu(&v, 0, 0, 0x2000) != 0) return 1;
    vcpu = &v;

    ioport_init();
    pic_init();             /* master base 0x08, IMR=0 (IRQ0 unmasked) */
    pic_ioport_init();      /* wire 0x20/0x21/0xA0/0xA1 so the guest EOI lands */
    mmio_init();
    guest_cpu_mark_runnable(TRUE);   /* arm command.c's try_irq_dispatch */

    g_tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    if (g_tfd < 0) { perror("timerfd_create"); return 1; }
    struct itimerspec its = {
        .it_interval = { .tv_sec = 0, .tv_nsec = 2 * 1000 * 1000 },
        .it_value    = { .tv_sec = 0, .tv_nsec = 2 * 1000 * 1000 },
    };
    timerfd_settime(g_tfd, 0, &its, NULL);
    host_event_register(g_tfd, timer_cb, NULL);

    double t0 = ms_now();
    vm_exit_result_t r = vcpu_run(&v);
    double elapsed = ms_now() - t0;

    UINT32 ticks = m[0x4000];
    BOOLEAN really_waited = elapsed >= (TARGET_TICKS * 2 * 0.5);
    int ok = (ticks == TARGET_TICKS) && r.reset_requested && really_waited;
    printf("  [%s] real PIC IRQ0 (INT 08h) woke the halted guest %d times (want %d)\n",
           ticks == TARGET_TICKS ? "PASS" : "FAIL", ticks, TARGET_TICKS);
    printf("  [%s] real command.c try_irq_dispatch serviced each tick (ACK->inject->ISR)\n",
           ticks == TARGET_TICKS ? "PASS" : "FAIL");
    printf("  [%s] guest ISR EOI'd through the real PIC ioport path (re-armed each tick)\n",
           ticks == TARGET_TICKS ? "PASS" : "FAIL");
    printf("  [%s] park really blocked in poll(2): %.1f ms over %d ticks\n",
           really_waited ? "PASS" : "FAIL", elapsed, TARGET_TICKS);
    printf("%s\n", ok ? "RESULT: PASS — real vcpu_run + real PIC + real command.c dispatch + timerfd wait."
                      : "RESULT: FAIL");
    close(g_tfd);
    return ok ? 0 : 1;
}
