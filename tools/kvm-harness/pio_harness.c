/*
 * tools/kvm-harness/pio_harness.c — phase 3 increment 1.
 *
 * Proves the REAL guest-side port-I/O dispatch core (src/guest/ioport.c) links
 * and runs on the KVM backend under glibc — not a synthetic handler.  This is
 * the first real app-code (beyond kvm.c) compiled for the Linux/KVM target, and
 * it validates the measurement's central claim: ioport.c is host-agnostic and
 * recompiles unchanged.
 *
 * Wiring mirrors the production run loop (src/guest/vcpu.c VM_EXIT_IOIO case):
 * set the global `vcpu` singleton to the KVM vcpu, build an ioport_io_t from
 * get_io_info, advance RIP to next_rip, and call ioport_dispatch — which reaches
 * the guest RAX through GET_RAX/SET_RAX (= the global vcpu's vm_ops, now KVM).
 *
 * Build & run:  make -C the VMM build (vmm.mk) run-pio
 */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "vm.h"
#include "kvm_backend.h"
#include "guest/ioport.h"

/* The global vCPU singleton that ioport.c reaches via GET_RAX/SET_RAX. */
vcpu_t *vcpu;

/* Stubs for ioport.c deps not pulled into this increment: no PCI claimed, so
 * every port falls through to the ISA dispatch table we register into. */
BOOLEAN pci_io_port_claimed(UINT16 port) { (void)port; return FALSE; }
void    pci_io_dispatch(const ioport_io_t *io) { (void)io; }
void    timer_hw_consume_preempt(void) {}   /* §2.4 step2 drain — no timer backend here */
/* kvm.o mirrors the perm/backing shadow for in-window pages; g_guest_num_pages=0
 * here disables that, these just satisfy the link. */
UINTN g_guest_num_pages; UINT8 *guest_pages_perm; UINT8 **guest_pages;
UINT8 *guest_mem_base;   /* kvm.c AS1 SMRAM override reads it; NULL here disables that path */

static int g_captured = -1;       /* value the guest OUT 0x80 wrote     */
static int g_echoed   = -1;       /* value the guest read via IN then echoed to 0x81 */
static void test_out80(UINT16 port, UINT8 val) { (void)port; g_captured = val; }
static void test_out81(UINT16 port, UINT8 val) { (void)port; g_echoed   = val; }
static UINT8 test_in84(UINT16 port) { (void)port; return 0xA5; }  /* IN source */

#define GUEST_MEM_SIZE 0x100000u

int main(void)
{
    if (kvm_backend_global_init() != 0) return 1;
    void *mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) { perror("mmap"); return 1; }
    if (kvm_backend_set_ram(GUEST_MEM_SIZE, mem) != 0) return 1;

    /* guest: mov al,0x5A ; out 0x80,al   (OUT test)
     *        in  al,0x84 ; out 0x81,al   (IN test: read 0xA5, echo it back)
     *        hlt
     * The IN proves complete_io_read: KVM takes IN data from run->io.data_offset,
     * not the userspace-set RAX, so AL must read back 0xA5 (else stale/0). */
    static const unsigned char code[] = {
        0xB0,0x5A, 0xE6,0x80,        /* mov al,0x5A ; out 0x80,al */
        0xE4,0x84, 0xE6,0x81,        /* in  al,0x84 ; out 0x81,al */
        0xF4 };                      /* hlt */
    memcpy((unsigned char *)mem + 0x1000, code, sizeof code);

    vcpu_t v; memset(&v, 0, sizeof v);
    if (kvm_backend_create_vcpu(&v, 0, 0, 0x1000) != 0) return 1;
    vcpu = &v;                       /* wire the global singleton */

    ioport_init();
    ioport_set_write8(0x80, test_out80);   /* register real ISA handlers */
    ioport_set_write8(0x81, test_out81);
    ioport_set_read8 (0x84, test_in84);

    /* Run loop — the production VM_EXIT_IOIO contract (vcpu.c:206-231). */
    for (;;) {
        v.ops->vmrun(&v);
        vm_exit_t r = v.ops->get_exit_reason(&v);
        if (r == VM_EXIT_IOIO) {
            vm_io_info_t info = v.ops->get_io_info(&v);
            ioport_io_t pio = {
                .port = info.port, .is_in = info.is_in, .size = info.size,
                .is_rep = info.is_rep, .is_str = info.is_str,
                .addr_size = info.addr_size, .seg = info.seg,
            };
            v.ops->set_rip(&v, info.next_rip);
            ioport_dispatch(&pio);          /* REAL src/guest/ioport.c */
            if (pio.is_in && v.ops->complete_io_read)
                v.ops->complete_io_read(&v, pio.size);
            continue;
        }
        break;   /* HLT */
    }

    int out_ok = (g_captured == 0x5A);
    int in_ok  = (g_echoed   == 0xA5);
    printf("  [%s] guest OUT 0x80,0x5A reached the ISA handler (got 0x%02X)\n",
           out_ok ? "PASS" : "FAIL", g_captured);
    printf("  [%s] guest IN 0x84 read 0xA5 back into AL via complete_io_read (echoed 0x%02X)\n",
           in_ok ? "PASS" : "FAIL", g_echoed);
    int ok = out_ok && in_ok;
    printf("%s\n", ok ? "RESULT: PASS — real guest PIO IN+OUT dispatch runs on KVM under glibc."
                      : "RESULT: FAIL");
    return ok ? 0 : 1;
}
