/*
 * tools/kvm-harness/harness.c — KVM backend dev-box.
 *
 * Drives src/kvm.c through the REAL vm_ops_t vtable (not raw ioctls).
 *
 *   increment 1 — lifecycle / register sync / vmrun / exit decode / get_io_info:
 *     a real-mode guest writes "KVM OK\n" to port 0xE9 and HLTs.
 *   increment 2 — memory slots (DESIGN §3): set_page_perm / remap_page produce
 *     normal-RAM / read-only-write-trap / no-access-trap / re-backed pages, and
 *     KVM_MEM_LOG_DIRTY_PAGES reports written pages.
 *
 * Build & run:  make -C the VMM build (vmm.mk) run
 */
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "vm.h"
#include "kvm_backend.h"

#define GUEST_MEM_SIZE   0x100000u     /* 1 MiB */
#define DATA_GPA         0x8000u       /* test data page (page 8)             */
#define DATA_SEG         0x0800u       /* segment whose base*16 == DATA_GPA   */

static unsigned char *g_mem;           /* host backing of guest phys 0        */
static int g_fail = 0;

static void check(const char *name, int ok)
{
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) g_fail = 1;
}

/* Run `code` (placed at gpa `code_gpa`) on a fresh real-mode vCPU until it
 * exits, returning the exit reason.  On an I/O-out to 0xE9, the byte (AL) is
 * stored through io_byte.  On an NPF/MMIO trap, trap_gpa and trap_write are set. */
static vm_exit_t run_guest(const unsigned char *code, int len, unsigned code_gpa,
                           int *io_byte, unsigned long *trap_gpa, int *trap_write)
{
    memcpy(g_mem + code_gpa, code, len);
    vcpu_t v; memset(&v, 0, sizeof v);
    if (kvm_backend_create_vcpu(&v, 0, 0, code_gpa) != 0) { g_fail = 1; return VM_EXIT_UNKNOWN; }

    for (;;) {
        v.ops->vmrun(&v);
        vm_exit_t r = v.ops->get_exit_reason(&v);
        if (r == VM_EXIT_IOIO) {
            vm_io_info_t io = v.ops->get_io_info(&v);
            if (!io.is_in && io.port == 0xE9 && io_byte)
                *io_byte = (int)(v.ops->get_rax(&v) & 0xFF);
            continue;
        }
        if (r == VM_EXIT_NPF) {
            vm_npf_info_t n = v.ops->get_npf_info(&v);
            if (trap_gpa)   *trap_gpa = n.gpa;
            if (trap_write) *trap_write = n.is_write;
            return r;
        }
        return r;   /* HLT / SHUTDOWN / ... */
    }
}

/* --- guest snippets (real mode, cs=0) -----------------------------------------
 * set ds=DATA_SEG so ds:0 == DATA_GPA, then touch [0]. */
#define LOAD_DS  0xB8, (DATA_SEG & 0xFF), (DATA_SEG >> 8), 0x8E, 0xD8  /* mov ax,seg; mov ds,ax */

static const unsigned char g_write[]  = { LOAD_DS, 0xC6,0x06,0x00,0x00,0x5A, 0xF4 };       /* mov b[0],5A; hlt */
static const unsigned char g_read_e9[]= { LOAD_DS, 0xA0,0x00,0x00, 0xE6,0xE9, 0xF4 };       /* mov al,[0]; out E9; hlt */

/* kvm.o's kvm_service_string_io references ioport_dispatch (string PIO, not
 * exercised by this phase-2 demo) — link-only stub. */
void ioport_dispatch(const void *io) { (void)io; }
void timer_hw_consume_preempt(void) {}   /* §2.4 step2 drain — no timer backend here */
/* kvm.o mirrors the perm/backing shadow for in-window pages; g_guest_num_pages=0
 * here disables that, these just satisfy the link. */
UINTN g_guest_num_pages; UINT8 *guest_pages_perm; UINT8 **guest_pages;
UINT8 *guest_mem_base;   /* kvm.c AS1 SMRAM override reads it; NULL here disables that path */

int main(void)
{
    if (kvm_backend_global_init() != 0) return 1;
    g_mem = mmap(NULL, GUEST_MEM_SIZE, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (g_mem == MAP_FAILED) { perror("mmap guest mem"); return 1; }
    if (kvm_backend_set_ram(GUEST_MEM_SIZE, g_mem) != 0) return 1;

    /* ---- increment 1: I/O + HLT ------------------------------------------- */
    printf("increment 1 — vm_ops lifecycle / I/O / HLT:\n");
    {
        static const unsigned char code[] = {
            0xB0,'K',0xE6,0xE9, 0xB0,'V',0xE6,0xE9, 0xB0,'M',0xE6,0xE9, 0xB0,' ',0xE6,0xE9,
            0xB0,'O',0xE6,0xE9, 0xB0,'K',0xE6,0xE9, 0xB0,'\n',0xE6,0xE9, 0xF4,
        };
        char out[32]; int n = 0, b;
        memcpy(g_mem + 0x1000, code, sizeof code);
        vcpu_t v; memset(&v, 0, sizeof v);
        kvm_backend_create_vcpu(&v, 0, 0, 0x1000);
        vm_exit_t r;
        do {
            v.ops->vmrun(&v); r = v.ops->get_exit_reason(&v);
            if (r == VM_EXIT_IOIO && n < 31) { b = v.ops->get_rax(&v) & 0xFF; out[n++] = (char)b; }
        } while (r == VM_EXIT_IOIO);
        out[n] = 0;
        check("guest emits \"KVM OK\" via port 0xE9 + HLT",
              r == VM_EXIT_HLT && strcmp(out, "KVM OK\n") == 0);
    }

    /* ---- increment 2: memory slots --------------------------------------- */
    printf("increment 2 — set_page_perm / remap_page / dirty-log:\n");
    vcpu_t dummy; memset(&dummy, 0, sizeof dummy);  /* perm calls ignore vcpu */
    dummy.ops = kvm_backend_ops();

    /* T1: plain RAM — write reaches host backing, no trap. */
    {
        kvm_backend_reset_perms(g_mem);
        g_mem[DATA_GPA] = 0x00;
        int io = -1; vm_exit_t r = run_guest(g_write, sizeof g_write, 0x2000, &io, NULL, NULL);
        check("RAM page: guest write reaches backing, clean HLT",
              r == VM_EXIT_HLT && g_mem[DATA_GPA] == 0x5A);
    }

    /* T2: read-only page — write traps (MMIO), backing unchanged. */
    {
        kvm_backend_reset_perms(g_mem);
        g_mem[DATA_GPA] = 0x11;
        dummy.ops->set_page_perm(&dummy, DATA_GPA, /*r*/TRUE, /*w*/FALSE, /*x*/FALSE);
        unsigned long tg = 0; int tw = -1;
        vm_exit_t r = run_guest(g_write, sizeof g_write, 0x2000, NULL, &tg, &tw);
        check("RO page: guest write traps as MMIO write at the right gpa",
              r == VM_EXIT_NPF && tg == DATA_GPA && tw == 1);
        check("RO page: backing byte unchanged by the trapped write",
              g_mem[DATA_GPA] == 0x11);
    }

    /* T3: no-access page — read traps (MMIO read). */
    {
        kvm_backend_reset_perms(g_mem);
        dummy.ops->set_page_perm(&dummy, DATA_GPA, /*r*/FALSE, /*w*/FALSE, /*x*/FALSE);
        unsigned long tg = 0; int tw = -1;
        vm_exit_t r = run_guest(g_read_e9, sizeof g_read_e9, 0x2000, NULL, &tg, &tw);
        check("no-access page: guest read traps as MMIO read at the right gpa",
              r == VM_EXIT_NPF && tg == DATA_GPA && tw == 0);
    }

    /* T4: remap_page — page sees a DIFFERENT host backing. */
    {
        kvm_backend_reset_perms(g_mem);
        static unsigned char alt[0x1000] __attribute__((aligned(0x1000)));
        alt[0] = 0x42;
        dummy.ops->remap_page(&dummy, DATA_GPA, (UINT64)(uintptr_t)alt, TRUE, TRUE, TRUE);
        int io = -1; vm_exit_t r = run_guest(g_read_e9, sizeof g_read_e9, 0x2000, &io, NULL, NULL);
        check("remap_page: guest read returns the new backing's byte (0x42)",
              r == VM_EXIT_HLT && io == 0x42);
    }

    /* T5: dirty-log — a written RAM page is reported dirty; an untouched one isn't. */
    {
        kvm_backend_reset_perms(g_mem);
        kvm_backend_enable_dirty_log(TRUE);
        kvm_backend_flush_slots();
        int io = -1; vm_exit_t r = run_guest(g_write, sizeof g_write, 0x2000, &io, NULL, NULL);
        int dirty_data  = kvm_backend_page_is_dirty(DATA_GPA);
        int dirty_other = kvm_backend_page_is_dirty(0x9000);   /* untouched */
        check("dirty-log: written page reported dirty, untouched page clean",
              r == VM_EXIT_HLT && dirty_data && !dirty_other);
        kvm_backend_enable_dirty_log(FALSE);
    }

    /* ---- increment 3: event injection / IRQ window ----------------------- */
    printf("increment 3 — inject_event / request_irq_window:\n");
    kvm_backend_reset_perms(g_mem);
    kvm_backend_flush_slots();

    /* Install real-mode IVT entries (vector*4 = offset:segment) + handlers.
     * Each handler reports a fixed byte via port 0xE9 then IRETs. */
    #define IVT_PUT(vec, ip) do { unsigned a = (vec) * 4; \
        g_mem[a] = (ip) & 0xFF; g_mem[a+1] = (ip) >> 8; g_mem[a+2] = 0; g_mem[a+3] = 0; } while (0)
    static const unsigned char h20[] = { 0xB0,0xAA, 0xE6,0xE9, 0xCF };   /* mov al,AA; out E9; iret */
    static const unsigned char h21[] = { 0xB0,0xBB, 0xE6,0xE9, 0xCF };   /* mov al,BB; out E9; iret */
    memcpy(g_mem + 0x3000, h20, sizeof h20);  IVT_PUT(0x20, 0x3000);
    memcpy(g_mem + 0x3010, h21, sizeof h21);  IVT_PUT(0x21, 0x3010);
    static const unsigned char g_sti_hlt[] = { 0xFB, 0xF4, 0xF4 };       /* sti; hlt; hlt */

    /* E1: inject into an already-interruptible, halted guest (no window). */
    {
        memcpy(g_mem + 0x2000, g_sti_hlt, sizeof g_sti_hlt);
        vcpu_t v; memset(&v, 0, sizeof v);
        kvm_backend_create_vcpu(&v, 0, 0, 0x2000);
        v.ops->vmrun(&v);                                   /* sti; hlt -> HLT exit */
        int ok = (v.ops->get_exit_reason(&v) == VM_EXIT_HLT);
        v.ops->inject_event(&v, 0x20, 0 /*EXTINT*/, 0, 0);  /* KVM_INTERRUPT */
        int got = -1;
        for (;;) {
            v.ops->vmrun(&v);
            vm_exit_t r = v.ops->get_exit_reason(&v);
            if (r == VM_EXIT_IOIO) { got = v.ops->get_rax(&v) & 0xFF; continue; }
            break;                                          /* handler IRET -> 2nd HLT */
        }
        check("inject_event(EXTINT): handler 0x20 ran (emitted 0xAA)", ok && got == 0xAA);
    }

    /* E2: request_irq_window on an interruptible-but-not-halted guest (a spin
     * loop — HLT would exit to userspace first, since we have no in-kernel
     * irqchip, pre-empting the window exit).  Break as soon as the handler
     * reports, so we never re-enter the guest's infinite spin. */
    {
        static const unsigned char g_sti_spin[] = { 0xFB, 0xEB, 0xFE };  /* sti; L: jmp L */
        memcpy(g_mem + 0x2400, g_sti_spin, sizeof g_sti_spin);
        vcpu_t v; memset(&v, 0, sizeof v);
        kvm_backend_create_vcpu(&v, 0, 0, 0x2400);
        v.ops->request_irq_window(&v);
        int got = -1, saw_window = 0;
        for (;;) {
            v.ops->vmrun(&v);
            vm_exit_t r = v.ops->get_exit_reason(&v);
            if (r == VM_EXIT_IRQ_WINDOW) {
                saw_window = 1;
                v.ops->clear_irq_window(&v);
                v.ops->inject_event(&v, 0x21, 0 /*EXTINT*/, 0, 0);
                continue;
            }
            if (r == VM_EXIT_IOIO) { got = v.ops->get_rax(&v) & 0xFF; break; }
            break;
        }
        check("request_irq_window -> VM_EXIT_IRQ_WINDOW -> inject (handler 0x21 emitted 0xBB)",
              saw_window && got == 0xBB);
    }

    /* ---- increment 4: snapshot save/load_hw_state roundtrip -------------- */
    printf("increment 4 — save_hw_state / load_hw_state (HWST blob):\n");
    {
        /* Set a known architectural state on vcpu A, serialize to the HWST
         * exchange blob, then deserialize into a FRESH vcpu B and read it back
         * through the getters — exactly the snapshot save/restore use case
         * (and cross-vcpu, like a save loaded into a new run). */
        vcpu_t a; memset(&a, 0, sizeof a);
        kvm_backend_create_vcpu(&a, 0, 0, 0x1000);
        a.ops->set_rip(&a, 0x00001234);
        a.ops->set_rax(&a, 0xCAFEBABE);
        a.ops->set_rsp(&a, 0x00007E00);
        a.ops->set_rflags(&a, 0x00000202);
        a.ops->set_cr0(&a, 0x60000010);
        a.ops->set_cr3(&a, 0x00005000);
        a.ops->set_cr4(&a, 0x00000020);
        a.ops->set_cr2(&a, 0x0DEAD000);
        vm_seg_t cs = { .selector = 0xF000, .attrib = 0x0C9B, .limit = 0xFFFF, .base = 0xF0000 };
        a.ops->set_seg(&a, VM_SEG_CS, cs);
        vm_seg_t ds = { .selector = 0x1234, .attrib = 0x0C93, .limit = 0xFFFF, .base = 0x12340 };
        a.ops->set_seg(&a, VM_SEG_DS, ds);

        static UINT8 blob[0x1000];
        memset(blob, 0, sizeof blob);
        a.ops->save_hw_state(&a, blob);

        vcpu_t b; memset(&b, 0, sizeof b);
        kvm_backend_create_vcpu(&b, 0, 0, 0x9999);   /* deliberately different */
        b.ops->load_hw_state(&b, blob);

        vm_seg_t bcs = b.ops->get_seg(&b, VM_SEG_CS);
        vm_seg_t bds = b.ops->get_seg(&b, VM_SEG_DS);
        /* The HWST blob = VMCB save area: it carries RAX/RSP/RIP/RFLAGS but NOT
         * RBX..RBP — those are a separate serialization channel (vcpu->gprs for
         * svm/vmx).  NOTE/phase-6 gap: KVM keeps RBX..RBP in kvm_regs, so the
         * snapshot engine's GPR channel (which reads vcpu->gprs) must route
         * through vcpu_gpr() or KVM must mirror into vcpu->gprs. */
        int regs_ok =
            b.ops->get_rip(&b)    == 0x00001234 &&
            b.ops->get_rax(&b)    == 0xCAFEBABE &&
            b.ops->get_rsp(&b)    == 0x00007E00 &&
            b.ops->get_rflags(&b) == 0x00000202;
        int ctrl_ok =
            b.ops->get_cr0(&b) == 0x60000010 &&
            b.ops->get_cr3(&b) == 0x00005000 &&
            b.ops->get_cr4(&b) == 0x00000020 &&
            b.ops->get_cr2(&b) == 0x0DEAD000;
        int seg_ok =
            bcs.selector == 0xF000 && bcs.base == 0xF0000 && bcs.limit == 0xFFFF && bcs.attrib == 0x0C9B &&
            bds.selector == 0x1234 && bds.base == 0x12340 && bds.attrib == 0x0C93;

        check("HWST roundtrip: RAX/RSP/RIP/RFLAGS restored on a fresh vcpu", regs_ok);
        check("HWST roundtrip: CR0/CR2/CR3/CR4 restored", ctrl_ok);
        check("HWST roundtrip: segment base/limit/selector/attrib restored", seg_ok);
    }

    printf("%s\n", g_fail ? "RESULT: FAIL"
                          : "RESULT: PASS — vm_ops memory + interrupt + snapshot model maps onto KVM.");
    return g_fail ? 1 : 0;
}
