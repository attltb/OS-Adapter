/*
 * tools/kvm-harness/mmio_harness.c — phase 3 increment 2 (MMIO).
 *
 * Sibling of pio_harness.c (increment 1, real ioport.c on KVM).  Proves the
 * REAL guest-side MMIO device-routing core (src/guest/mmio.c) links and runs on
 * the KVM backend under glibc — register a real MMIO region, run a guest that
 * writes then reads it, and route both through the unmodified mmio.c callbacks.
 *
 * The asymmetry this increment closes (DESIGN-LINUX-KVM-PIVOT §5, phase-2
 * deferred "service_mmio"): on SVM/VMX an NPF exit carries only the GPA, so
 * mmio.c decodes the trapped instruction to recover width/value (mmio_dispatch).
 * On KVM the kernel already decoded it and hands us run->mmio = {phys_addr,
 * data, len, is_write}.  The new vm_ops data channel (get_mmio_info /
 * complete_mmio_read) exposes that, and we service via mmio_try_access — the
 * SAME device callback the NPF path uses, with no instruction decode.  This is
 * exactly how the JIT already routes inline MMIO, so the core is reused
 * verbatim.  RIP and the destination register are completed by the kernel.
 *
 * Build & run:  make -C the VMM build (vmm.mk) run-mmio
 */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "vm.h"
#include "kvm_backend.h"
#include "guest/mmio.h"

/* The global vCPU singleton mmio.c's GPR helpers reach (the device-routing path
 * we exercise — mmio_try_access — does not touch it, but the decode path that
 * links into mmio.o references it). */
vcpu_t *vcpu;

/* Guest-layer page-permission shadow — normally allocated in vm.c by pmm.
 * mmio.c's region_for() consults it: a page mapped WRITABLE is treated as RAM
 * (chipset overlay won), so the trapping MMIO page must NOT carry GUEST_PERM_W. */
UINTN  g_guest_num_pages;
UINT8 *guest_pages_perm;
UINT8 *guest_mem_base;   /* kvm.c AS1 SMRAM override reads it; NULL here disables that path */

/* ---- stubs for the SVM/VMX decode path (mmio_dispatch), never reached on KVM.
 * Mirrors increment 1's pci_io_* stubs: link-only, the KVM path doesn't call
 * them.  Defining them here keeps the real mmio.c object linking unmodified. */
BOOLEAN x86_decode(const UINT8 *bytes, BOOLEAN cs_d_32, void *out) {
    (void)bytes; (void)cs_d_32; (void)out; return FALSE;
}
/* kvm.o's kvm_service_string_io references ioport_dispatch (string PIO, not
 * exercised by this MMIO harness) — link-only stub. */
void ioport_dispatch(const void *io) { (void)io; }
void timer_hw_consume_preempt(void) {}   /* §2.4 step2 drain — no timer backend here */
UINT64 guest_himap_read(UINT64 gpa, UINT32 w) {
    (void)gpa; (void)w; return 0;
}
void guest_himap_write(UINT64 gpa, UINT32 w, UINT64 val) {
    (void)gpa; (void)w; (void)val;
}
unsigned char **guest_pages;           /* decode-path mem_read* base (unused) */
int     bp_sw_active;                  /* guest breakpoints off in the dev-box */
void    bp_check_write(UINT32 gpa)     { (void)gpa; }
void    bp_check_read (UINT32 gpa)     { (void)gpa; }
UINT32 *g_dc_stamp;                    /* decode cache off (NULL) */
UINT8  *g_dc_codebits;
UINT32  g_dc_maxline;
void serial_print(const char *s)        { (void)s; }
void serial_putc(char c)                { (void)c; }
void serial_print_hex8(UINT8 v)          { (void)v; }
void serial_print_hex16(UINT16 v)        { (void)v; }
void serial_print_hex32(UINT32 v)        { (void)v; }
void serial_print_dec(UINT64 v)          { (void)v; }

#define GUEST_MEM_SIZE 0x100000u            /* 1 MiB */
#define MMIO_GPA       0x000E0000u          /* a legacy ROM window we trap */

static UINT32 g_write_val = 0xFFFFFFFFu;    /* captured by the device write */
static UINT32 g_read_val  = 0xA5u;          /* returned by the device read  */

static void   dev_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size) {
    (void)addr; (void)size; g_write_val = val;
}
static UINT32 dev_read(void *ctx, UINT32 addr, UINT32 size) {
    (void)addr; (void)size; return g_read_val;
}

int main(void)
{
    if (kvm_backend_global_init() != 0) return 1;
    void *mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) { perror("mmap"); return 1; }
    if (kvm_backend_set_ram(GUEST_MEM_SIZE, mem) != 0) return 1;

    /* Guest-layer perm shadow: all RAM RWX, except the trapping MMIO page which
     * must lack W so mmio.c routes it to the device rather than treating it as
     * a chipset-overlaid RAM page. */
    static UINT8 perm[GUEST_MEM_SIZE >> GUEST_PAGE_SHIFT];
    g_guest_num_pages = GUEST_MEM_SIZE >> GUEST_PAGE_SHIFT;
    guest_pages_perm  = perm;
    memset(perm, GUEST_PERM_RWX, sizeof perm);
    perm[MMIO_GPA >> GUEST_PAGE_SHIFT] = GUEST_PERM_R | GUEST_PERM_X;

    /* guest (real mode, CS=0):
     *   mov ax, 0xE000 ; mov ds, ax       ; DS:0 == 0xE0000
     *   mov al, 0x5A   ; mov [0x0000], al ; MMIO write trap
     *   mov bl, [0x0000]                  ; MMIO read trap -> BL
     *   hlt                                                          */
    static const unsigned char code[] = {
        0xB8, 0x00, 0xE0,        /* mov ax, 0xE000      */
        0x8E, 0xD8,              /* mov ds, ax          */
        0xB0, 0x5A,              /* mov al, 0x5A        */
        0x88, 0x06, 0x00, 0x00,  /* mov [0x0000], al    */
        0x8A, 0x1E, 0x00, 0x00,  /* mov bl, [0x0000]    */
        0xF4,                    /* hlt                 */
    };
    memcpy((unsigned char *)mem + 0x1000, code, sizeof code);

    vcpu_t v; memset(&v, 0, sizeof v);
    if (kvm_backend_create_vcpu(&v, 0, 0, 0x1000) != 0) return 1;
    vcpu = &v;

    /* Drop the MMIO page's memory slot -> every access there faults out to
     * KVM_EXIT_MMIO (the §3 "!read -> no slot" trap pattern). */
    v.ops->set_page_perm(&v, MMIO_GPA, FALSE, FALSE, FALSE);
    kvm_backend_flush_slots();

    mmio_init();
    int h = mmio_register(MMIO_GPA, 0x1000, MMIO_GPA, NULL, dev_read, dev_write);
    if (h < 0) { printf("RESULT: FAIL — mmio_register full\n"); return 1; }

    int writes = 0, reads = 0;
    for (;;) {
        v.ops->vmrun(&v);
        vm_exit_t r = v.ops->get_exit_reason(&v);
        if (r == VM_EXIT_NPF) {                 /* KVM_EXIT_MMIO */
            vm_mmio_info_t m = v.ops->get_mmio_info(&v);
            UINT32 val = m.value;
            BOOLEAN ok = mmio_try_access((UINT32)m.gpa, m.is_write, m.size, &val);
            if (ok && !m.is_write)
                v.ops->complete_mmio_read(&v, val);   /* hand read result back */
            if (m.is_write) writes++; else reads++;
            continue;
        }
        break;   /* HLT */
    }

    UINT32 bl = (UINT32)(v.ops->get_gpr(&v, VM_GPR_RBX) & 0xFF);
    int ok = (g_write_val == 0x5A) && (bl == g_read_val) &&
             (writes == 1) && (reads == 1);
    printf("  [%s] device write captured 0x%02X (want 0x5A)\n",
           g_write_val == 0x5A ? "PASS" : "FAIL", g_write_val);
    printf("  [%s] device read 0x%02X reached guest BL=0x%02X\n",
           bl == g_read_val ? "PASS" : "FAIL", g_read_val, bl);
    printf("  [%s] exits: %d write + %d read MMIO\n",
           (writes == 1 && reads == 1) ? "PASS" : "FAIL", writes, reads);
    printf("%s\n", ok ? "RESULT: PASS — real guest MMIO dispatch runs on KVM under glibc."
                      : "RESULT: FAIL");
    return ok ? 0 : 1;
}
