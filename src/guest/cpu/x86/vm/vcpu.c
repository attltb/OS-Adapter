/*
 * guest/vcpu.c — Guest CPU execution: VMEXIT dispatch and run loop.
 *
 * Vendor-neutral — uses vcpu accessors exclusively.  Per-exit-reason
 * dispatch lives in vcpu_handle_exit; the run loop in vcpu_run keeps
 * cycling vmrun → handle_exit until something fatal happens.
 */

#include "guest/machine.h"             /* §post-jit — post_needs_jit */
#include "tools/hyb_meter.h"           /* §hyb-meter */
#include "config/setup_cfg.h"   /* Execution Engine — exec_engine */
#include <stdlib.h>          /* getenv — must be declared (implicit int truncates the char*) */
#include <stdio.h>           /* fprintf — CPU 노브 거절 */
#include <string.h>
#include "tools/selfcheck.h"
#include "vm.h"
#include "lock.h"            /* guest-device lock — serialize port I/O vs worker IRQ raises */
#include "guest/cpu/x86/vm/vcpu.h"
#include "guest/command.h"
#include "guest/vc.h"
#include "tools/serial.h"
#include "tools/perf_counter.h"
#include "tools/tsc.h"
#include "tools/timer.h"   /* timer_hw_jit_signal — jit-mode preempt delivery */

#include "guest/pic/pic.h"
#include "guest/irq/intc.h"   /* §intc (A3) — the 8259 or the local APIC */
#include "guest/kbd/i8042.h"   /* i8042_ring_dump — snapshot wedge analysis */
#include "guest/bios/sysflash.h" /* sysflash_write — BIOS flash on the ROM window */
#include "guest/debug/blkring.h"  /* §anomaly-dump — 트리플 폴트 직전 링 덤프 */
#include "guest/debug/trap.h"     /* §1.1 — 삼중폴트 감지 시 TRAP=triple 행동 */
#include "guest/debug/irqev.h"   /* irqev_inject_count/_set_frozen — wedge self-detect */
#include "guest/debug/freeze.h"  /* debug_freeze — BSP-serviced full capture bundle */
#include "guest/ioport.h"
#include "guest/smm.h"
#include "guest/mmio.h"
#include "guest/cpu/x86/msr_emu.h"   /* the ONE MSR model — shared with the JIT's ih_rdmsr/ih_wrmsr */
#include "guest/cpu/x86/jit/jit_engine.h"
#include "guest/cpu/x86/cpu_mode.h"   /* cpu_mode_current — mode SSOT for the exec-mode self-report */
#include "guest/cpu/x86/cpu_backend.h" /* cpu_backend_t / g_vm_backend — VM engine behind the roster vtable */
#include "guest/cpu/x86/markverify.h"  /* markverify_marker — 영역 마커에서 끝난 창 */
#include "guest/cpuid/cpuid.h"
#include "driver/acpi_pm.h"
#include "tools/snapshot.h"
#include "tools/pmm.h"
#include "tools/debug/breakpoint.h"
#include "tools/debug/checkpoint.h"
#include "tools/debug/codepatch_bp.h"
#include "guest/debug/guest_debug_port.h"
#include "ui/ui.h"
#include "render/fb.h"   /* boot_marker — bare-metal hang localization */
#include "fs/meta.h"            /* meta_log_flush — bare-metal VMEXIT post-mortem */
#include "tools/debug/config.h" /* DEBUG_META_LOG */
#include "host/event.h"         /* host_wait_for_event — KVM HLT park (§2.3) */
#include "guest/debug/jitrr.h"  /* JIT_RECORD/REPLAY */

/* host_intr_handlers table and host_intr_register/unregister are in
 * driver/idt.c — ISR wrappers call callbacks directly. */

/* ================================================================== */
/* I/O port dispatch                                                   */
/* ================================================================== */

/* handle_io_exit was inlined into vcpu_handle_exit (R0 measurement work). */


/* ================================================================== */
/* VMEXIT dispatcher                                                   */
/* ================================================================== */

extern volatile int g_verify_marker;   /* jit.c: 0 none / 1 START / 2 END */

/* Transfer a KVM-coalesced string/REP IN/OUT batch (vm_io_info_t.count > 1,
 * is_str == FALSE).  The backend (via io_str_buf) hands us the buffer the kernel
 * batched `count` items into — it already did the ES:DI / DS:SI guest-memory
 * access (DF direction + address increment).  We reproduce only the PORT side,
 * feeding each item through the per-port single-access handler `count` times so
 * per-access device side effects are preserved (e.g. an ATA PIO buffer advancing
 * word-by-word and dropping DRQ at the end).
 * IN: dispatch reads -> RAX -> buffer.  OUT: buffer -> RAX -> dispatch writes.
 * RAX is restored afterward (string ops do not clobber it).
 *
 * INVARIANT this relies on: the port side of a REP string burst decomposes into
 * N single-access dispatches.  KVM owns the memory side (the kernel already did
 * the ES:DI / DS:SI access + DF increment), so we reproduce only the port side
 * by N single accesses — the SAME per-element single-dispatch model the JIT
 * do_insouts uses.  Every device that fields REP string I/O
 * (ata/fdc/sb16/fw_cfg/vbe/vga/ne2k) registers a per-element single accessor
 * (read8/16 / write8/16) for exactly this.  A device whose bulk port op is
 * NON-decomposable (one hardware transaction for the whole burst) would be
 * serviced WRONG here and must add its own KVM-aware path. */

/* One kernel-decoded MMIO access of at most 4 bytes.  No registered region
 * owns it → the unclaimed-GPA default instead of calling the exit fatal (mmio.h
 * explains why the two engines must agree here).  This subsumes the system ROM
 * window: that ROM is read-only to the EPT so the BIOS's legitimate ESCD / DMI
 * programming arrives as an unclaimed MMIO write, and the default routes it into
 * the flash decoder — via ONE offer, which is why the sysflash loop that used to
 * sit here is gone rather than left alongside (a stateful JEDEC command sequence
 * must not see the same cycle twice). */
static void kvm_mmio_dword(UINT32 gpa, BOOLEAN is_write, UINT32 size, UINT32 *val)
{
    if (!mmio_try_access(gpa, is_write, size, val))
        mmio_absorb_unclaimed(gpa, is_write, size, val);
}

/* §hv-coalesce (kvm.c) — 커널이 링에 쌓아 둔 MMIO 쓰기 하나를 exit 경로와 같은 입구로. */
void vcpu_mmio_write_raw(UINT32 gpa, UINT32 len, const UINT8 *data)
{
    UINT64 v = 0;
    UINT32 n = len > 8 ? 8 : len;
    for (UINT32 i = 0; i < n; i++) v |= (UINT64)data[i] << (i * 8);
    if (n == 8) {
        UINT32 lo = (UINT32)v, hi = (UINT32)(v >> 32);
        kvm_mmio_dword(gpa, TRUE, 4, &lo);
        kvm_mmio_dword(gpa + 4u, TRUE, 4, &hi);
        return;
    }
    UINT32 val = (UINT32)v;
    kvm_mmio_dword(gpa, TRUE, n, &val);
}

/* §hv-coalesce — 링에 쌓인 OUT 하나.  exit 경로와 같은 입구 (RAX 에 값 · 장치 잠금 · ioport_dispatch). */
void vcpu_pio_write_raw(vcpu_t *v, UINT16 port, UINT32 len, const UINT8 *data)
{
    UINT8  size = (UINT8)(len > 4 ? 4 : len);
    UINT64 rax_save = v->ops->get_rax(v), val = 0;
    UINT64 mask = (1ULL << (size * 8)) - 1;
    for (UINT32 b = 0; b < size; b++) val |= (UINT64)data[b] << (b * 8);
    ioport_io_t single = { .port = port, .is_in = FALSE, .size = size, .is_rep = FALSE, .is_str = FALSE, .addr_size = 2, .seg = VM_SEG_DS };
    lock_t iolk;
    lock_acquire(&iolk);
    v->ops->set_rax(v, (rax_save & ~mask) | (val & mask));
    ioport_dispatch(&single);
    v->ops->set_rax(v, rax_save);
    lock_release(&iolk);
}

/* HV_STRIN_VERIFY=1 — the KVM half of a coalesced INS (the kernel writes the
 * batch into guest memory at ES:(E)DI on the NEXT entry) checked from our side:
 * the batch and its linear start are kept here, and the next exit compares guest
 * memory there with what we handed over.  Counts are reported every 4096 batches. */
static int      g_sv_on = -1;
static UINT8    g_sv_buf[65536];
static UINT32   g_sv_len, g_sv_lin, g_sv_port, g_sv_pending;
static UINT64   g_sv_n, g_sv_bad, g_sv_skip;
static void strin_verify_check(vcpu_t *v)
{
    if (!g_sv_pending) return;
    g_sv_pending = 0;
    UINT32 bad = 0, first = 0xFFFFFFFFu;
    for (UINT32 i = 0; i < g_sv_len; i++) {
        UINT32 pa;
        if (!guest_lin_to_phys(v, g_sv_lin + i, &pa)) { g_sv_skip++; return; }
        if (mem_read8(pa) != g_sv_buf[i]) { if (!bad) first = i; bad++; }
    }
    g_sv_n++;
    if (bad) {
        g_sv_bad++;
        UINT32 pa = 0; guest_lin_to_phys(v, g_sv_lin + first, &pa);
        serial_printf("[strin-verify] ★port %x lin=%x len=%u: %u bytes differ, first +%u (pa=%x) want %02x got %02x\n",
                      (UINT64)g_sv_port, (UINT64)g_sv_lin, (UINT64)g_sv_len, (UINT64)bad, (UINT64)first,
                      (UINT64)pa, (UINT64)g_sv_buf[first], (UINT64)mem_read8(pa));
    }
    if ((g_sv_n & 4095) == 0)
        serial_printf("[strin-verify] %lu batches checked, %lu differ, %lu skipped (not mapped)\n",
                      g_sv_n, g_sv_bad, g_sv_skip);
}

static void service_string_io(vcpu_t *v, const vm_io_info_t *io)
{
    UINT8 *data  = v->ops->io_str_buf(v);
    UINT8  size  = io->size  ? io->size  : 1;
    UINT32 count = io->count ? io->count : 1;
    UINT64 rax_save = v->ops->get_rax(v);
    UINT64 mask = (size >= 8) ? ~0ULL : ((1ULL << (size * 8)) - 1);

    ioport_io_t single = {
        .port = io->port, .is_in = io->is_in, .size = size,
        .is_rep = TRUE, .is_str = FALSE,            /* is_rep = 문자열 원소 (읽는 곳은 §hyb-meter 뿐) */
        .addr_size = io->addr_size, .seg = io->seg,
    };

    for (UINT32 i = 0; i < count; i++) {
        UINT8 *slot = data + (UINTN)i * size;
        if (io->is_in) {
            ioport_dispatch(&single);              /* read fn -> RAX */
            UINT64 rax = v->ops->get_rax(v);
            for (UINT32 b = 0; b < size; b++)
                slot[b] = (UINT8)(rax >> (b * 8));
        } else {
            UINT64 val = 0;
            for (UINT32 b = 0; b < size; b++)
                val |= (UINT64)slot[b] << (b * 8);
            v->ops->set_rax(v, (rax_save & ~mask) | (val & mask));
            ioport_dispatch(&single);              /* write fn reads RAX */
        }
    }
    v->ops->set_rax(v, rax_save);

    if (g_sv_on < 0) { const char *e = getenv("HV_STRIN_VERIFY"); g_sv_on = (e && *e == '1'); }
    if (g_sv_on && io->is_in && (UINT64)count * size <= sizeof g_sv_buf &&
        !(vcpu_rflags(v) & 0x400)) {                       /* DF=0 only */
        UINT64 di = v->ops->get_gpr(v, VM_GPR_RDI);
        /* KVM does not report the address size; take the CS default (D bit) —
         * a 0x67-overridden INS would be checked at the wrong width (rare). */
        if (!(v->ops->get_seg(v, VM_SEG_CS).attrib & (1u << 10))) di &= 0xFFFF; else di &= 0xFFFFFFFFu;
        g_sv_lin  = (UINT32)(v->ops->get_seg(v, VM_SEG_ES).base + di);
        g_sv_len  = count * size;
        g_sv_port = io->port;
        memcpy(g_sv_buf, data, g_sv_len);
        g_sv_pending = 1;
    }
}

/* ★§keepup-dev (12-05) — vCPU 스레드가 HV exit 의 장치 처리기 안에 있다 (HLT 기다림 제외).  그동안 온 IRQ0 엣지가 앞 것에
 *   겹쳐도 그것은 «엔진이 못 따라감» 이 아니다 — 같은 처리기는 JIT 에서도 vCPU 를 같은 시간 잡는다 (pic.c §irq-keepup 집계). */
volatile BOOLEAN g_vcpu_in_dev;
vm_exit_result_t vcpu_handle_exit(vcpu_t *v)
{
    UINT64 t_enter = tsc_now();
    vm_exit_result_t r = {0};
    r.reason   = v->ops->get_exit_reason(v);
    r.raw_exit = v->ops->get_raw_exit(v);
    g_vcpu_in_dev = r.reason != VM_EXIT_HLT;

    perf_record_exit(r.reason);
    if (g_sv_pending) strin_verify_check(v);



    /* Pre-fetch IOIO info — the port goes into perf and the rest into the
     * dispatch struct.  One get_io_info call per IOIO exit. */
    vm_io_info_t pio_io = {0};
    if (r.reason == VM_EXIT_IOIO) {
        pio_io = v->ops->get_io_info(v);
        perf_record_io(pio_io.port);
    }

    /* Host runs with interrupts off for the entire VMEXIT handler.
     * Hardware already gave us IF=0 / GIF=0 on entry; we leave it
     * that way so the dispatch is atomic.  The only place that opens
     * an interrupt window is VM_EXIT_INTR below, which exists
     * specifically to deliver the physical IRQ that caused the exit. */

    switch (r.reason) {

    case VM_EXIT_IOIO: {
        /* Code-patch breakpoint: an OUT 0xE9,AL we planted at a guest RIP.
         * Checked before RIP advance so cpbp can match the patch location and
         * leave RIP there for the restored original instruction. */
        if (pio_io.port == 0xE9 && cpbp_try_hit(v))
            break;
        /* Sweep differential, HV replay leg: a guest OUT 0xE9 here is the region's
         * END marker (the marker-bounded codebuf window holds no e9 output / cpbp).
         * Latch the END and stop past the OUT so the replay loop ends.
         *
         * On KVM, KVM_EXIT_IO reports rip AT the OUT and defers the completion (rip
         * advance) to the NEXT KVM_RUN.  We break out of the replay here WITHOUT
         * that re-entry, so we must complete + CLEAR the deferred IO ourselves —
         * else the next case's replay KVM_RUN runs the stale completion against its
         * fresh KVM_SET_REGS baseline, advancing THAT rip past this OUT's length
         * (the +2 IP-shift the sweep hit on a codebuf layout change).  flush_pending_io
         * (immediate_exit) leaves rip past the OUT with nothing pending.  Backends
         * that advance rip at exit (EFI HV) have no deferred completion → NULL op,
         * fall back to a plain set past the (already-advanced) OUT rip. */
        if (pio_io.port == 0xE9 && jit_mv_hv_marker_hit()) {
            if (v->ops->flush_pending_io) v->ops->flush_pending_io(v);
            else                          vcpu_set_rip(v, pio_io.next_rip);
            break;
        }
        ioport_io_t pio = {
            .port      = pio_io.port,
            .is_in     = pio_io.is_in,
            .size      = pio_io.size,
            .is_rep    = pio_io.is_rep,
            .is_str    = pio_io.is_str,
            .addr_size = pio_io.addr_size,
            .seg       = pio_io.seg,
        };
        vcpu_set_rip(v, pio_io.next_rip);
        /* Guest-device lock: the port handlers below mutate i8042 / PIC / PIT
         * state that worker threads (timerfd PIT/typematic ticks, input drain)
         * also mutate when raising async IRQs.  Hold the lock across the whole
         * port operation so a multi-step handler (e.g. i8042 OBF state machine,
         * a PIC EOI) is atomic vs those raises (§5.1 lock TRANSFORM). */
        lock_t iolk;
        lock_acquire(&iolk);
        /* KVM-coalesced string/REP batch (count>1, is_str FALSE): the kernel did
         * the guest-memory access and batched `count` items into its PIO data
         * buffer, so transfer the whole batch through the per-port handler
         * rather than the single-access path below. */
        if (pio_io.count > 1 && !pio.is_str && v->ops->io_str_buf) {
            service_string_io(v, &pio_io);
            lock_release(&iolk);
            break;
        }
        /* Single OUT on KVM: the value the guest wrote is at run->io.data_offset.
         * For OUT DX,AX it equals AX, but for a per-word OUTS (count==1, not a
         * coalesced REP) it is the DS:SI memory operand, absent from AX — so load
         * it into the cached RAX before the write handler reads GET_RAX. */
        /* ★count==1 인 INS/OUTS: 아래 단일 접근 경로는 값을 캐시된 RAX 에 싣는다(set_rax ·
         * prime_io_write) — 문자열 폼은 누산기를 «안 바꾸는» 명령이라 되돌려 놓는다.
         * (striosem P-ins1/P-outs 가 잡았다: HV 레그의 AL 에 포트 바이트가 샜다.) */
        static int keep_rax = -1;                       /* §io-keep-rax (vm.h) — 백엔드가 버퍼로 완료하면 늘 되돌린다 */
        if (keep_rax < 0) { const char *e = getenv("HV_IO_KEEP_RAX"); keep_rax = !(e && e[0] == '0'); }
        BOOLEAN io_str1 = (keep_rax && v->ops->io_keep_rax) || (v->ops->io_is_string && v->ops->io_is_string(v));
        UINT64  rax_keep = io_str1 ? vcpu_rax(v) : 0;
        if (!pio.is_in && v->ops->prime_io_write)
            v->ops->prime_io_write(v, pio.size);
        ioport_dispatch(&pio);
        /* Sweep replay: a 0x8A00 VERIFY_END marker (out dx,ax — a 1-byte OUT) just
         * ended the region and the replay loop breaks WITHOUT the completing
         * re-entry KVM defers rip-advance to — so complete + clear the deferred IO
         * (flush_pending_io), leaving rip past the OUT with nothing pending.  Same
         * stale-completion hazard the 0xE9 marker fix above avoids; only the END
         * (==2) matters (the replay starts past START from the baseline).  Backends
         * that advance rip at exit (EFI HV) have a NULL op → the plain +1 set. */
        if (pio_io.port == DBG_PORT_IODEBUG && g_verify_marker == 2 && v->ops->flush_pending_io)
            v->ops->flush_pending_io(v);   /* KVM only; EFI HV already advanced rip at exit (line ~300) */
        /* KVM IN completion: the result set_rax just wrote must be pushed into
         * the kernel's PIO data buffer (KVM loads IN data from there, not from
         * KVM_SET_REGS).  No-op on SVM/VMX (op NULL — their set_rax suffices). */
        if (pio.is_in && v->ops->complete_io_read)
            v->ops->complete_io_read(v, pio.size);
        /* §pit-fuse — 래치 · 읽기 · 읽기 (Win98 VMM 의 카운터 0 읽기) 를 exit 하나로 (vm.h io_fuse) */
        if (v->ops->io_fuse && pio_io.count <= 1 && !pio.is_str && pio.size == 1 &&
            v->ops->io_fuse(v, pio.port, pio.is_in) > 0) { lock_release(&iolk); break; }
        if (io_str1) vcpu_set_rax(v, rax_keep);         /* INS/OUTS: 누산기 복원 */
        lock_release(&iolk);
        break;
    }

    case VM_EXIT_HLT:
        /* KVM surfaces HLT to userspace (no in-kernel irqchip; DESIGN §2.3).
         * Not fatal: the run loop parks until a guest IRQ is deliverable.
         * Bare-metal SVM/VMX never reach here — they do not intercept HLT
         * (the guest halts in-CPU and a physical IRQ wakes it via INTR). */
        r.halted = TRUE;
        break;

    case VM_EXIT_INTR:
        /* External IRQ caused the VMEXIT.  Briefly open the host
         * interrupt window so the corresponding ISR runs, then close
         * it before resuming dispatch. */
        v->ops->enable_host_intr(v);
        break;

    case VM_EXIT_IRQ_WINDOW:
        /* Guest became interruptible (STI / IRET with IF=1).
         * Clear the window request and inject any pending PIC IRQ. */
        v->ops->clear_irq_window(v);
        try_irq_dispatch();
        /* A pending HOST interrupt can sit at this exit boundary too — without
         * opening the window here it is serviced only at the next VMRUN's INTR
         * exit, one iteration late.  Open it now (STGI; host IF already 1) so the
         * host ISR runs promptly.  AFTER try_irq_dispatch so we are not holding
         * the global lock when a host ISR that also takes it fires.  (On a nested
         * SVM test host a pending host timer can surface AS this vintr exit rather
         * than a clean INTR exit; this is also what drains it there.) */
        v->ops->enable_host_intr(v);
        break;

    case VM_EXIT_CPUID:
        cpuid_handle_exit(v);
        break;

    case VM_EXIT_VMMCALL:
        /* Intercept stays wired so a future debug hypercall (e.g.
         * arbitrary-code-exec) can claim it; today no guest emitter
         * exists, so any VMMCALL is fatal. */
        r.fatal = TRUE;
        break;

    case VM_EXIT_EXCEPTION: {
        UINT8 vec = v->ops->get_exit_excp_vec(v);

#if DEBUG_MODE >= 1
        /* #DB — check our hardware breakpoint infrastructure first */
        if (vec == 1 && bp_handle_db()) {
            /* Our watchpoint fired — handled, don't re-inject */
            break;
        }
#endif

        /* Re-inject into the guest via IVT.  On a real PC the CPU
         * delivers exceptions through the IVT; guest software (DOS
         * debuggers, HimemX, EMM386, etc.) may install its own
         * handlers.  Let the guest handle it exactly as real
         * hardware would.  For #DF/#TS/#NP/#SS/#GP/#PF/#AC the CPU
         * pushes an error code on the exception frame, so we must
         * carry the original code through the round-trip — JEMMEX V86
         * monitor (and any other #GP-handling guest) reads it from
         * the stack to decode the trapped instruction. */
        /* #PF: the CPU writes CR2 with the faulting linear address BEFORE
         * vectoring to the handler.  An intercepted #PF (the exception bitmap)
         * does NOT update guest CR2 — the faulting address is delivered out of
         * band (SVM EXITINFO2 / VMX exit-qualification) — so we must propagate
         * it to CR2 before re-injecting.  Otherwise the guest's #PF handler /
         * demand-pager reads a stale CR2, services the wrong page, and the
         * faulting instruction refaults the same address forever. */
        if (vec == 14)
            vcpu_set_cr2(v, v->ops->get_fault_addr(v));

        if (vm_excp_has_err(vec)) {
            UINT32 err = v->ops->get_exit_excp_err_code(v);
            /* irqdbg causal ring (jit.c): record the exception stream and
             * fire the one-shot dump on the delivery-failure signature
             * (#GP with the IDT bit set = injecting an event itself faulted
             * at an IDT gate → re-inject loop / guest freeze). */
            jit_irqdbg_exc(v, vec, err);
            vcpu_inject_excp_err(v, vec, err);
        } else {
            jit_irqdbg_exc(v, vec, 0);
            vcpu_inject_event(v, vec, 3);  /* type 3 = hardware exception */
        }
        break;
    }

    case VM_EXIT_RSM:
        if (!smm_rsm()) {
            /* RSM outside SMM → inject #UD */
            vcpu_inject_event(v, 6, 3);
        }
        break;

    case VM_EXIT_SHUTDOWN:
        /* Triple fault — chipset would assert RESET# on real HW.
         * We realize chipset reset semantics by re-exec'ing the VMM
         * process so the firmware POST runs again (full boot screen +
         * SeaBIOS POST sequence) rather than a shortcut that would jump
         * straight to the guest reset vector with the host UI gone.
         * Does not return. */
        serial_print("[RESET SRC] triple fault (SHUTDOWN VMEXIT) → warm reset\n");
        /* §1.1 — 삼중폴트 감지+로그는 항상, 링/스냅은 TRAP=triple/ring 무장 시만.
         * ★리셋 «전에» 발화해야 한다 — host_reset_warm() 은 re-exec 라 안 돌아오고,
         * 그 뒤엔 링이 새 프로세스의 것이라 여기서 놓치면 영영 없다. */
        trap_event(TRAP_TRIPLE);
        host_reset_warm();
        break;

    case VM_EXIT_NPF:
    {
        vm_npf_info_t npf = v->ops->get_npf_info(v);
        r.npf_gpa      = npf.gpa;
        r.npf_is_write = npf.is_write;

        /* Dispatch to registered MMIO handlers.  Two service models
         * (DESIGN-LINUX-KVM-PIVOT §5): a kernel-decoded backend (KVM)
         * supplies the trapped access width/value via get_mmio_info, so we
         * route it through the device callback (mmio_try_access) with no
         * instruction decode and hand any read result back so the kernel
         * completes the load; SVM/VMX leave get_mmio_info NULL and recover
         * the access by decoding the trapped instruction (mmio_dispatch). */
        if (v->ops->get_mmio_info) {
            vm_mmio_info_t m = v->ops->get_mmio_info(v);
            /* §dev-m64 (mmio.h) — a 64-bit access is two dword cycles, low first.
             * KVM hands it whole (len 8); this used to keep only the low dword. */
            if (m.size == 8) {
                UINT32 lo = (UINT32)m.value, hi = (UINT32)(m.value >> 32);
                kvm_mmio_dword((UINT32)m.gpa,      m.is_write, 4, &lo);
                kvm_mmio_dword((UINT32)m.gpa + 4u, m.is_write, 4, &hi);
                if (!m.is_write)
                    v->ops->complete_mmio_read(v, (UINT64)lo | ((UINT64)hi << 32));
                break;
            }
            UINT32 val = (UINT32)m.value;
            kvm_mmio_dword((UINT32)m.gpa, m.is_write, m.size, &val);
            if (!m.is_write)
                v->ops->complete_mmio_read(v, val);
            break;
        } else if (mmio_dispatch(npf.gpa, npf.is_write, npf.next_rip)) {
            break;
        }

        /* Still unhandled — the access could not be RECOVERED (undecodable
         * instruction / unsupported paging), not merely unowned.  Fatal.
         * Caller logs context. */
        r.fatal = TRUE;
        break;
    }

    case VM_EXIT_MSR:
    {
        /* Guest RDMSR/WRMSR the backend deflected to us (kernel-decoded
         * backends only; NULL ops means the backend never raises this).  The
         * SAME model the JIT's ih_rdmsr/ih_wrmsr consult answers here — that is
         * the whole point: a register modelled in one engine and not the other
         * makes the guest's behaviour depend on which engine ran it. */
        if (!v->ops->get_msr_info || !v->ops->complete_msr) { r.fatal = TRUE; break; }
        vm_msr_info_t m = v->ops->get_msr_info(v);
        UINT64 val = m.value;
        BOOLEAN ok = m.is_write ? msr_emu_write(m.index, val)
                                : msr_emu_read(m.index, &val);
        if (!ok) {
            /* Not ours — #GP(0), exactly as before this channel existed.  Report
             * it once per index: this is the seam where an unmodelled P6
             * register shows up, and it used to be visible only as a host
             * kernel message ("Unhandled WRMSR"), i.e. outside the guest trace. */
            static UINT32 gp_seen[8], gp_n;
            BOOLEAN dup = FALSE;
            for (UINT32 i = 0; i < gp_n; i++) if (gp_seen[i] == m.index) dup = TRUE;
            if (!dup && gp_n < (sizeof gp_seen / sizeof gp_seen[0])) {
                gp_seen[gp_n++] = m.index;
                serial_printf("[MSR] unmodelled %a 0x%x — #GP(0) to the guest\n",
                              m.is_write ? "WRMSR" : "RDMSR", (UINT64)m.index);
            }
        }
        v->ops->complete_msr(v, ok, val);
        break;
    }

    default:
        /* Unknown exit reason — fatal.  Caller logs r.raw_exit. */
        r.fatal = TRUE;
        break;
    }

    if (r.reason == VM_EXIT_NPF)
        perf_record_npf(v->ops->get_npf_info(v).is_write);

    UINT64 h_cyc = tsc_now() - t_enter;
    perf_record_handle_cycles(r.reason, h_cyc);
    hyb_meter_exit(r.reason == VM_EXIT_IOIO ? HYB_X_IO : r.reason == VM_EXIT_NPF ? HYB_X_MMIO :   /* §hyb-meter */
                   r.reason == VM_EXIT_HLT  ? HYB_X_HLT : r.reason == VM_EXIT_INTR ? HYB_X_INTR : HYB_X_OTHER, h_cyc);
    if (r.reason == VM_EXIT_IOIO)
        perf_record_io_handle_by_port(pio_io.port, h_cyc);
    g_vcpu_in_dev = FALSE;
    return r;
}

/* §snap-complete (12-08) — a snapshot op at the safe point, right after an IO / MMIO / MSR exit on HV: KVM loads RAX
 * and moves RIP for that exit at the head of the NEXT KVM_RUN (as §switch-complete · §leaf-complete).  A load in
 * between puts the loaded registers in with KVM_SET_REGS — and that next KVM_RUN then finishes the old world's read
 * on top of them: RAX overwritten, RIP moved on by the old instruction's length.  Measured: XP + Voodoo3 HV_ONLY with
 * §whpx-ramfifo (every exit there is a Voodoo register read) — a load over a running Quake 2 → the game jumped to
 * bfeec284 (no module) or XP restarted (8042), 1-4 loads in 8; the carve, whose exits are mostly coalesced writes
 * that never reach userspace, 0 in 24.  So the instruction retires first (no guest entry · a REP's next repeat is
 * serviced as usual) — a save then also stores the state after it, not a read to run twice. */
int vcpu_cpu_is_jit(void);
static void snap_complete_pending(vcpu_t *v)
{
    if (!snapshot_deferred_pending() || vcpu_cpu_is_jit() || !v->ops->run_pending_completion)
        return;
    for (int i = 0; i < 1000000 && v->ops->run_pending_completion(v); i++) {
        vm_exit_result_t r = vcpu_handle_exit(v);
        if (r.fatal) break;
    }
}

/* ================================================================== */
/* vCPU run loop                                                       */
/* ================================================================== */

/* Backup executor (the JIT/JIT's fallback — see vm.h's seam comment).
 * Runs exactly ONE native VM window and returns its exit: vmrun, then the
 * confirmed-delivery PIC ACK (the keyboard-IRQ1-wedge invariant: ACK only a
 * vector this vmrun CONFIRMED, so a phantom ISR bit can't strand a line), the
 * decode-cache flush note (a native excursion may have written code pages), and
 * the canonical exit dispatch.  The loop-management tail stays in vcpu_run. */
static vm_exit_result_t vm_backup_step(vcpu_t *v)
{
    boot_marker(11);        /* [11] about to execute the first VMRUN */
    boot_marker_hex(11, 324, 0xFF40FF);  /* ★ checkpoint: about to first VMRUN */
    v->ops->vmrun(v);
    boot_marker(12);        /* [12] VMRUN returned (11 blocks = first VMRUN never came back) */
    boot_marker_hex(12, 324, 0xFF40FF);  /* ★ checkpoint: first VMRUN returned */
    if (v->ops->irq_delivered_vector) {
        int dv = v->ops->irq_delivered_vector(v);
        if (dv >= 0) {
            { extern void lapic_irqlog(char, int, int); lapic_irqlog('D', dv, 0); }
            intc_ack_vector((UINT8)dv);
            jrr_note_unreplayable("KVM 이 IRQ 를 배달했다 (VM 스텝)");
        }
    }
    jit_note_vm_step();   /* native excursion → flush decode cache next jit_run */
    vm_exit_result_t r = vcpu_handle_exit(v);
#if DEBUG_META_LOG
    serial_printf("[vmexit] code=%x rip=%x fatal=%d\n",
                  (UINT64)r.raw_exit, vcpu_rip(v), (UINT64)r.fatal);
    meta_log_flush();   /* persist the exit sequence — survives the next VMRUN's freeze */
#endif
    boot_marker(13);        /* [13] first exit handled → looping (12 = stuck in handle_exit) */
    return r;
}
/* VM engine in the backend roster (cpu_backend.h).  step = one native VM window
 * (vm_backup_step, the former g_guest_backup_step seam).  No enter/leave bracket
 * yet — in VM-native execution the VMCB holds authority, and the per-iteration
 * setup (IRQ dispatch) lives in vcpu_run's shared loop body, not a VM-specific
 * edge.  full_coverage: hardware decodes every instruction → the leaf target. */
cpu_backend_t g_vm_backend = {
    .name          = "VM",
    .step          = vm_backup_step,
    .enter         = NULL,
    .leave         = NULL,
    .full_coverage = TRUE,
};

/* ★JIT 창 한 벌 — JIT 엔진을 돌리는 자리는 전부 이것을 지난다.  `enter` 가 선점 신호(타이머 기한 · `bsp_kick`)를
 *   «배달 가능» 으로 풀어 그 처리기가 JIT 초인종(`g_jit_exit`)을 울리게 하고, `leave` 가 다시 막는다.
 *   ★test 모드·markverify 경로가 `jit_run` 을 맨손으로 불러 신호가 막힌 채였다 — 타이머 휠이 지연 스파크를 익혀
 *   `bsp_kick` 해도 블록 안 폴링 루프가 영영 안 깼다 (tcpuirq JIT 레그의 반복되던 멈춤, 2026-09-26). */
static jit_exit_t jit_window(vcpu_t *v)
{
    bsp_doorbell_live(TRUE);          /* §notify — 창이 경계마다 초인종을 본다: 알리는 쪽은 신호 없이 초인종만 */
    g_jit_backend.enter(v);
    vm_exit_result_t r = g_jit_backend.step(v);
    bsp_doorbell_live(FALSE);         /* 이제부터 알리는 쪽은 신호·eventfd 로 깨운다 */
    timer_bsp_drain();                /* 창이 닫히기 전 초인종만 남기고 큐에 넣은 발화 — 여기서 실행 (eventfd 가 안 울렸다) */
    g_jit_backend.leave(v);
    return (jit_exit_t)r.jit_exit;
}

/* §attention — a request that vcpu_run's loop top must look at (UI pause, a
 * guest-requested reset, a deferred snapshot op) is a VM-EXIT analog: the
 * requester RINGS the doorbell, it does not wait for the loop top to come by
 * on its own.  The JIT chain honours g_jit_exit at its next block boundary
 * (the same edge IRQ delivery rides), KVM_RUN returns on the kick signal; the
 * loop top then level-checks every live condition.  Nothing at the loop top
 * is reached «eventually» otherwise: a chained loop with no fallback never
 * comes back, and a paused guest has no timer to ring for it (measured
 * 2026-09-20: the menu drawn while the vCPU still executed the guest under
 * it, and the UI snapshot timed out waiting for a loop top that never came).
 * Idempotent and thread-agnostic — the vCPU may ring it for itself. */
volatile BOOLEAN g_vcpu_parked;                  /* TRUE while in the pause gate */
static volatile int g_vcpu_cpu_req = -1;          /* §engine-live — 요청된 CPU 모델 (-1 = 없음) */
static void vcpu_cpu_apply_request(void);
/* ★§smm-rearm (12-05) — 엔진 요청이 SMM 이라 미뤄진 채 (vcpu_cpu_apply_request) JIT 창이 RSM 뒤로 이어지면 아무도 창을 끝내지 않는다 —
 *   요청은 루프 머리에서만 적용되고, 창을 끝낸 초인종은 요청할 때 한 번 울렸을 뿐이다.  HYBRID Doom2 12 판 중 1 판: 부팅 첫 초의 →HV 가
 *   SeaBIOS SMI 안에서 미뤄져 판 내내 JIT 에 묶였다 (§hyb-fast 는 «적용될 때까지 판정 안 함» 으로 멈춤).  RSM 이 다시 울린다. */
void vcpu_cpu_req_rearm(void) { if (__atomic_load_n(&g_vcpu_cpu_req, __ATOMIC_ACQUIRE) >= 0) vcpu_request_loop_top(); }
void vcpu_request_loop_top(void)
{
    jit_request_exit(0);                      /* JIT: unwind at the next boundary */
    bsp_kick();                                  /* KVM_RUN: -EINTR; parked poll: eventfd */
}
BOOLEAN vcpu_is_parked(void) { return g_vcpu_parked; }

vm_exit_result_t vcpu_run(vcpu_t *v)
{
    /* Whether the next loop-top must drain the host event set.  A host source
     * (timerfd wheel / evdev / disk eventfd) only becomes ready behind our back
     * while we are inside KVM_RUN, and when it does it forces us out via an INTR
     * exit (timer preempt / bsp_kick — timer_timerfd.c).  So the between-exit
     * poll() is only needed after an INTR exit; a guest-caused VM exit leaves
     * nothing new ready and skips it (the hot win under IO/MMIO storms).  Starts
     * TRUE to prime the sources on the first iteration. */
    BOOLEAN need_poll = TRUE;
    /* Set by the KVM backend per vmrun: a preempt (timer deadline / bsp_kick)
     * was consumed → a host source forced us out of KVM_RUN, so the next top
     * must poll.  This is the authoritative signal; the surfaced exit reason
     * loses it when the deliver-retry loop swallows the -EINTR (the freeze). */
    extern volatile int g_preempt_consumed;
    hyb_meter_init();                       /* §hyb-meter — vCPU 스레드에서 한 번 */
    for (;;) {
        /* §deferred-snap (tools/snapshot.h) — a device event asked for a capture,
         * and the taker must exist at the boundary of WHICHEVER engine is running.
         * run.c's jit tail is the other one; which of the two is the live path
         * is a build-time choice (DEBUG_EXEC_MODE, tools/debug/config.h) that
         * cpu_mode.h expects to become a user setting.  An anchor keyed to a guest
         * EVENT must not silently become "whenever the OTHER engine next runs"
         * because of that choice, so both boundaries take.  HERE is the same
         * instruction boundary the freeze bundle below relies on: guest stopped,
         * CPU state written back.  No-op (one predicted branch) when nothing
         * requested. */
        snapshot_take_pending();

#if DEBUG_FREEZE

        /* Service any pending freeze-bundle request from another thread (the
         * manual Ctrl+Alt+A hotkey, or the i8042 dropped-break guard).  Done HERE
         * — top of the run loop, guest stopped — so the snapshot is consistent.
         * A worker thread can't take a coherent snapshot while we run KVM_RUN, so
         * it requests and we service it. */
        {
            char rs[64]; BOOLEAN fz;
            if (debug_freeze_take(rs, sizeof rs, &fz)) debug_freeze_service(rs, fz);
        }

        /* Guest-stuck / host-deadlock guard.  A pathological guest infinite loop
         * (e.g. a wild-jump into the IVT -> repeated #UD that never advances RIP)
         * spins this loop forever WITH the heartbeat advancing, so the heartbeat
         * watchdog misses it and the spinning BSP can starve the AP present/render
         * threads — the host hangs, hotkeys die, and no manual capture is possible.
         * The spinning BSP detects its own lack of guest progress (RIP frozen over
         * a huge iteration count) and dumps the IRQ-lifecycle diagnostic to serial,
         * the only capture path left when the host is wedged.  One-shot per episode;
         * re-arms when the guest advances. */
        {
            UINT64 srip = vcpu_rip(v);

            /* Generalized no-forward-progress wedge guard.  ONE rule covers all
             * observed freeze shapes: the guest injects no IRQ (no progress)
             * while cycling through a SMALL working set of code addresses —
             *   • frozen RIP            (#UD / HLT spin: working set = 1)
             *   • JEMMEX↔game CLI poll / stranded ISR  (a few RIPs, IF=0)
             *   • guest-internal infinite loop revisiting a handful of RIPs
             * An actual injection (timer/kbd/SB16 delivered) = forward progress
             * → reset.  >WS_N distinct RIPs = diverse execution → reset.  Freeze
             * the irqev ring at onset so the loop can't overwrite the pre-loop
             * history, then the BSP dumps EVERYTHING (heaviest possible) to META
             * itself — survives a host freeze; also still grabbable manually via
             * Ctrl+Alt+A while the host UI lives. */
            enum { WS_N = 32 };
            static UINT64  ws[WS_N];
            static int     ws_cnt = 0;
            static UINT64  ws_iters = 0, ws_last_inj = 0;
            static BOOLEAN ws_frozen = FALSE, ws_dumped = FALSE;
            UINT64 inj = irqev_inject_count();
            int in_ws = 0;
            /* ★JIT leg only.  The rule reads "one loop iteration = one JIT block
             * boundary, so 120k iterations over ≤32 RIPs with no injection is a
             * spin".  On the VM leg (VM_ONLY / perm-HV after a budget handoff) an
             * iteration is a VM EXIT, and a legitimate IF=0 stretch — HIMEM's CLI
             * extended-memory test at boot — takes thousands of preempt/INTR exits
             * with nothing injectable.  Measured 2026-09-21 (JIT_BUDGET=1,
             * CPU=HV_ONLY): the guard halted every HV boot at "HIMEM is testing
             * extended memory" (23 RIPs, IF=0) and kept re-tripping ~0.6/s all the
             * way through a Quake timedemo once it was told not to halt — the HV
             * bisection axis (DEBUG-INFRA §8) was dead behind it.  Treat the VM
             * leg as forward progress: reset and skip. */
            BOOLEAN vm_primary = (cpu_mode_binding(cpu_mode_current()).primary != &g_jit_backend);
            for (int i = 0; i < ws_cnt; i++) if (ws[i] == srip) { in_ws = 1; break; }
            if (vm_primary || inj != ws_last_inj || (!in_ws && ws_cnt >= WS_N)) {
                /* forward progress, or working set too diverse → not a wedge */
                ws_cnt = 0; ws_iters = 0; ws_dumped = FALSE;
                if (ws_frozen) { irqev_set_frozen(FALSE); ws_frozen = FALSE; }
            } else {
                if (!in_ws && ws_cnt < WS_N) ws[ws_cnt++] = srip;
                ws_iters++;
                if (ws_iters == 4096ull && !ws_frozen) {
                    /* Freeze EARLY (well before the 64K ring wraps) so the ring
                     * still holds the PRE-cascade history = the derailment that
                     * sent the guest into garbage, not just the steady-state loop.
                     * Freezing at 64K filled the whole ring with loop events and
                     * lost the onset.  If this turns out transient, the reset
                     * branch above thaws it again. */
                    irqev_set_frozen(TRUE); ws_frozen = TRUE;
                } else if (ws_iters == 120000ull && !ws_dumped) {
                    ws_dumped = TRUE;
                    UINT8 ps[6]; pic_debug_state(ps);
                    serial_printf("[wedge] no-progress loop: %d distinct RIPs, rip=%lx IF=%d, %lu iters\n",
                                  ws_cnt, srip, (UINT64)((vcpu_rflags(v) >> 9) & 1), (UINT64)ws_iters);
                    serial_printf("[wedge] PIC mIRR=%x mISR=%x mIMR=%x sIRR=%x sISR=%x sIMR=%x\n",
                                  (UINT64)ps[0],(UINT64)ps[1],(UINT64)ps[2],
                                  (UINT64)ps[3],(UINT64)ps[4],(UINT64)ps[5]);
                    i8042_ring_dump();
                    pic_irq_ring_dump();
                    /* Full bundle (diag files + guest snapshot) + halt — at the
                     * run-loop top with the guest stopped, so the snapshot is
                     * consistent.  Returns (debug_freeze_suspect). */
                    debug_freeze_suspect("wedge (no-progress loop)");
                }
            }
            ws_last_inj = inj;
        }

        /* ── IRQ-in-service-age tripwire (strand onset, measured in JIT C-ENTRIES,
         * not wall time) ─────────────────────────────────────────────────────
         * ★단위 (2026-09-21): 게스트 명령 수 계수(gcount)는 노브 아래(§xcount)로 갔다.
         * 상시 척도는 JIT 레그의 C 진입 수(`jit_c_entries`, = BLKRING 한 줄의 단위)다 —
         * 링(655k 줄)보다 훨씬 안쪽에서 울리는 것이 이 층의 목적이라 그 단위가 맞다.
         * vcpu_run 의 하트비트는 버스트 단위라 스핀 중엔 안 올라 못 쓴다.
         * The freeze.c stranded-ISR watchdog fires on ~2 s of WALL time; by then
         * the poll-loop spin has run tens of millions of blocks and blkring has
         * wrapped far past the delivery that SKIPPED its EOI.  This trips on
         * GUEST PROGRESS instead: a master ISR bit in-service for > STRAND_ENTRIES
         * JIT C-entries with no EOI is a strand (a legit ISR EOIs within a
         * few thousand), caught a few ms in — while blkring (tight-loop-collapsed)
         * still holds the ISR path that skipped EOI = the upstream divergence.
         * Cheap: one lock-free PIC read + 8 compares per loop iteration. */
        {
            enum { STRAND_ENTRIES = 100000ull };   /* >> any legit ISR (수백 진입), << BLKRING 655k 줄 */
            static UINT64  strand_set_gc[8];        /* C-entry count when master bit b's timing (re)started */
            static UINT64  strand_set_inj[8];       /* inject-count at that moment (progress baseline) */
            static UINT8   strand_seen;             /* master bits currently being timed */
            static BOOLEAN strand_tripped;
            /* ★UI 일시정지를 «가로질러» 전진을 재지 마라 — 게스트가 안 도는 것은
             * 설계다(핫키로 셋업 UI 진입).  freeze.c 의 워치독은 이미 정지 중에
             * 기준선을 리셋하고 빠지는데(freeze.c §pause-bail), 이 층은 루프의
             * **정지 게이트보다 위**에 있어 정지 동안에도 계속 돌았다 — 그래서
             * gc/inj 기준선이 정지 구간을 가로지르고, 재개 뒤 「전진 없음」으로
             * 오판했다.  실측 2026-08-19: Duke3D 실행 중 핫키로 셋업 UI 에 들어간
             * 순간 이 층이 기계를 세웠다(사용자 보고).  정지 중에는 재기만 한다. */
            if (ui_is_guest_paused()) {
                strand_seen = 0; strand_tripped = FALSE;
                for (int b = 0; b < 8; b++) { strand_set_gc[b] = 0; strand_set_inj[b] = 0; }
                goto strand_done;
            }
            UINT8 sps[6]; pic_debug_state(sps);
            UINT8 misr = sps[1];
            UINT64 gc  = jit_c_entries();
            UINT64 inj = irqev_inject_count();      /* forward-progress signal (mirrors the wedge) */
            for (int b = 0; b < 8; b++) {
                if (b == 2) continue;               /* cascade line — strand shows on the slave bit */
                if ((misr >> b) & 1) {
                    if (!((strand_seen >> b) & 1)) {
                        strand_seen |= (UINT8)(1u << b); strand_set_gc[b] = gc; strand_set_inj[b] = inj;
                    } else if (inj != strand_set_inj[b]) {
                        /* An IRQ was delivered while this bit stayed in-service = the
                         * guest is SERVICING interrupts (IF=1, forward progress), NOT
                         * frozen.  A lingering ISR bit with ongoing progress is a
                         * tolerated/transient strand — e.g. PoP clears the ISR via a
                         * non-standard-but-real route (AEOI / ICW re-init) our per-bit
                         * EOI accounting doesn't tally, while the game plays fine.
                         * Re-time (do NOT trip).  A REAL derail-freeze goes IF=0 and
                         * stops injecting, so inj freezes and the trip below fires. */
                        strand_set_gc[b] = gc; strand_set_inj[b] = inj;
                    } else if (!strand_tripped && gc - strand_set_gc[b] > STRAND_ENTRIES) {
                        strand_tripped = TRUE;
                        serial_printf("[strand-trip] IRQ%d in-service %lu JIT C-entries, NO EOI & NO forward "
                                      "progress (rip=%lx) — real strand; capturing bundle\n",
                                      (UINT64)b, (UINT64)(gc - strand_set_gc[b]), vcpu_rip(v));
                        debug_freeze_suspect("IRQ in-service >100k C-entries, no progress (strand onset)");
                    }
                } else {
                    strand_seen &= (UINT8)~(1u << b);     /* bit cleared (any route) → reset its timer */
                }
            }
            if (misr == 0) strand_tripped = FALSE;
        strand_done: ;
        }

#endif /* DEBUG_FREEZE */
        boot_marker(9);         /* [9]  vcpu_run loop top (stuck here = before pause gate) */
        boot_marker_vmexit();   /* bottom-left bar: grows per iteration = guest taking exits */

        /* Snapshot safe point.  A load/save requested by the UI or by the
         * hotkey dispatch is performed HERE, by this thread, with the guest
         * between instructions — it may not run concurrently with the guest and
         * its CPU-state ioctls are only valid on this thread.  Placed before the
         * pause gate so it is serviced whether or not the UI paused us: the
         * quick-load/quick-save hotkeys leave the mode RUNNING.  See the
         * deferral queue in tools/snapshot.c. */
        snap_complete_pending(v);
        snapshot_service_deferred();

        /* §2.4 between-vmexit event phase: drain any ready host source without
         * blocking.  On KVM this advances the timerfd-driven timer wheel (PIT/
         * RTC tick → PIC IRR) so the IRQ dispatch below injects it before the
         * next KVM_RUN — periodic guest IRQs otherwise arrive only at the HLT
         * park.  No-op on bare metal (the LAPIC ISR preempts asynchronously).
         *
         * Gated on need_poll: only an INTR exit (timer preempt / bsp_kick) can
         * make a host source ready while the guest ran, so a guest-caused VM
         * exit skips the poll() syscall entirely — removing its per-exit cost
         * under IO/MMIO storms.  The HLT park and pause idle drain the set
         * themselves; the jit paths keep polling (need_poll left TRUE). */
        if (need_poll)
            host_poll_events();
        need_poll = TRUE;   /* default; a pure non-INTR VM exit clears it below */
        /* (지연 스파크(포트 0x8A03)는 타이머 휠의 엣지가 익힌다 — guest_debug_port.c §spark.
         *  VMEXIT 마다 폴링하지 않는다: PIC 스파크가 여느 장치 IRQ 처럼 bsp_kick 으로 온다.) */

        /* Guest-pause gate: UI 오버레이가 떠 있거나(UI_MODE_ACTIVE) UI 는
         * 숨겨졌지만 일시정지 상태(UI_MODE_PAUSED_NO_UI) 라면 VMRUN 을
         * 타지 않고 호스트 IRQ 를 기다린다.  host IRQ (APIC timer, USB
         * MSI, PS/2) 가 hlt 를 풀어 ISR 이 돌고, 사용자가 메뉴에서
         * Continue/Resume 을 고르거나 그 항목이 RUNNING 으로 복귀시키면
         * ui_is_guest_paused()==FALSE 로 바뀌어 루프 탈출.  tsc_pause_begin
         * 이 걸려 있어 장치 tick 은 침묵, 한편 host 발 one-shot IRQ
         * (디스크 완료, USB hotplug) 는 PIC IRR 에 latch 되어 resume 시
         * 순서대로 주입된다.
         *
         * VMEXIT 직후 호스트 IRQ 는 SVM 에서 GIF=0, VMX 에서 IF=0 으로
         * 마스킹된 상태.  enable_host_intr(v) 가 양쪽의 게이트를 열어준다
         * (SVM: stgi, VMX: sti).  매 iter 호출해도 idempotent — ISR 이
         * 내부에서 cli/clgi 했을 경우도 복구. */
        {   /* ★§kirq-pause (12-11) — the kernel's 8254 runs on the host clock and its reinject delivers every tick of the pause
             *   after it (DOS, 30 s console pause: guest clock +2.8 / +18 s, still catching up 20 s later).  Our PIT stops with guest
             *   time — so a pause hands the 8259 · 8254 back to us; the next HV entry gives them to the kernel again (kvm_vmrun ·
             *   with our bundled kernel the phase travels too).  Only the 8254 keeps time: the 8259-only setup stays. */
            extern BOOLEAN kvm_backend_kpit(void); extern BOOLEAN kirq_kernel(void); extern void kirq_set_kernel(BOOLEAN);
            if (ui_is_guest_paused() && kvm_backend_kpit() && kirq_kernel()) kirq_set_kernel(FALSE);
        }
        while (ui_is_guest_paused()) {
            g_vcpu_parked = TRUE;                /* §attention — the requester's ack */
            /* ★Snapshot safe point, again — and this is the IMPORTANT one.  Every
             * UI path that loads or saves pauses the guest first (the Snapshot
             * Manager, the debug console's `srt`), which parks us in THIS loop:
             * the service call before the gate is then never reached again and
             * the request times out.  Here the guest is definitively stopped,
             * so it is also the best possible moment to do the work. */
            snap_complete_pending(v);
            snapshot_service_deferred();
            v->ops->enable_host_intr(v);
            /* Idle until a host event.  Bare-metal: hlt waits for a physical IRQ
             * (window opened above).  Linux/KVM: hlt is privileged in userspace,
             * so block on the host poll set instead (§5.4 host_event backend). */
            host_pause_idle();
        }
        g_vcpu_parked = FALSE;
        boot_marker(10);        /* [10] passed the pause gate (9 blocks + alive-flicker = stuck paused) */

        /* pause 풀린 직후 reset 큐 검사 — Setup 의 "Save Changes and
         * Reboot" 처럼 pause 중에 reset 이 큐잉된 경우, vmrun 에 들어가지
         * 않고 즉시 outer loop 에 surface.  vmrun 후 검사만으로는 게스트
         * 가 HLT 등 장기 vmrun 상태일 때 reset 관찰이 지연돼 freeze 처럼
         * 보이는 경우 발생. */
        if (vm_reset_pending() != VM_RESET_NONE) {
            vm_exit_result_t pre = { 0 };
            pre.fatal = TRUE;
            pre.reset_requested = TRUE;
            return pre;
        }

        if (__builtin_expect(hyb_live_pending() >= 0, 0)) hyb_live_apply();          /* §hyb-live — 판정 켬 · 끔 (엔진 요청보다 먼저) */
        if (__builtin_expect(g_vcpu_cpu_req >= 0, 0)) vcpu_cpu_apply_request();   /* §engine-live */

        /* TEST mode / markverify (TEST_ENGINE cksum engine=JIT · sweep) — «순수 JIT» 도구: 게스트를 JIT 으로만 돌리고
         * VM 스텝은 절대 밟지 않는다 (HV↔JIT 전환 없음).  경로를 따로 두지 않는다 — 창이 끝난 뒤 사유로 가른다(아래).
         * 창 «앞» 에서 쓰는 것은 «어느 엔진을 돌리나» 와 IRQ 주입 무장뿐이다: VM 스텝이 없으니 주입할 곳이 없고, 걸어 둔
         * EVENTINJ 는 거짓 배달 실패로만 드러난다 (COM 은 IRQ 를 가리고 tsc 를 멈춘다). */
        BOOLEAN pure_jit = jit_in_test_mode() || jit_in_markverify();

        /* Re-evaluate pending-IRQ injection before re-entering the guest,
         * but ONLY when interrupt deliverability actually changed since the
         * last VMRUN.  try_irq_dispatch_bsp() takes the global lock, which
         * reads the host LAPIC under nested virt (~1µs+); doing it on every
         * exit dominated the per-VMEXIT budget during VGA-write (NPF) and
         * port-poll (IOIO) storms.  pic_consume_irq_dirty() is a cheap
         * atomic test-and-clear of a flag set only at the PIC choke points
         * (raise / EOI / IMR — see pic.h), so storms that never touch the
         * PIC (VGA MMIO, VGA-register or SB16-mixer IOIO, CPUID) skip the
         * dispatch entirely.  A raise from an AP sets the flag (shared
         * memory) and sends bsp_kick → INTR, so the BSP sees it here; the
         * IF=0→1 transition is the separate IRQ_WINDOW exit, which injects
         * in its own handler.  AP can't inject (VMCB is BSP-bound), so this
         * runs on the BSP via the BSP-only fast path.
         *
         * GATED on VM-primary: in a JIT-primary mode the JIT delivers
         * IRQs itself (window-entry / service-exit → jit_deliver_intr_*).
         * Queuing a KVM_INTERRUPT here as well would get injected AGAIN on the
         * coverage-leaf VM step during the guest ISR, delivering the same vector
         * twice — the SeaBIOS keyboard double-scancode (jit ISR pass reads the
         * make code, the KVM ISR pass re-reads it stale → a doubled character;
         * VME-only, since only there does the ISR take a mid-processing VM step).
         * The VM leaf is a pure coverage escape (vm.h seam) — it never delivers
         * IRQs — so only arm the VM/KVM injection when the VM is the PRIMARY. */
        if (!pure_jit && cpu_mode_current() == CPU_MODE_VM_ONLY && pic_consume_irq_dirty())
            try_irq_dispatch_bsp();

        vm_exit_result_t r = { 0 };
        /* Resolve the mode's {primary, backup} role binding (cpu_backend.h) for
         * this iteration — the mode can flip at runtime (perm-HV / budget drop a
         * JIT mode to VM_ONLY mid-run), so rebind every loop.  The driver
         * dispatches on the binding instead of re-reading the jit flags. */
        cpu_binding_t bind  = cpu_mode_binding(cpu_mode_current());
        BOOLEAN jit_primary = (bind.primary == &g_jit_backend);
        /* JIT window (no VM entry, no VMEXIT;
         * jit_run returns once it falls back).  Run it when the mode drives
         * JIT as primary, or on a transient one-shot jit poke (chk-cmd).  The
         * poke is consumed ONLY when JIT is not already primary — preserving the
         * prior short-circuit (a sustained run leaves a pending request latched). */
        BOOLEAN one_shot    = !jit_primary && jit_consume_enter_request();
        BOOLEAN run_jit     = jit_primary || one_shot || pure_jit;
        jit_exit_t jx       = JIT_EXIT_NONE;
        if (run_jit) {
            /* JIT engine via the backend roster (cpu_backend.h).  Pivot host-
             * interrupt policy: there are no host ISRs in the VMM, so jit doesn't
             * open IF windows.  enter() makes the preempt signal (timer deadline /
             * bsp_kick) DELIVERABLE for the jit_run span — its handler sets
             * g_jit_exit, and jit_run polls the host event set at the next
             * boundary (filling the PIC IRR + draining input), then vectors any
             * pending IRQ; leave() re-masks (the signal still -EINTRs the fallback
             * VM step, so it is re-blocked on return). */
            jx = jit_window(v);
            /* ★CPU 모델은 vcpu 가 정한다 — JIT 은 창을 끝낸 사유만 알린다.
             *   JIT_BUDGET 도달 → 나머지는 HV_ONLY.  perm-HV → JIT 창이 «어떤 사유로든» 돌아오면 HV_ONLY
             *   (아래 VM 스텝은 이번 반복에 이미 묶인 리프 그대로 — 다음 반복부터 VM 이 프라이머리). */
            if (vcpu_cpu() == VCPU_CPU_JIT_ONLY && (jx == JIT_EXIT_BUDGET || vcpu_perm_hv()))
                vcpu_cpu_set(VCPU_CPU_HV_ONLY);
            /* markverify 영역 마커 — 판단은 vcpu 층의 markverify (START 기준 뜨기 · END 두 엔진 레그 대조).  VM 스텝은
             * 밟지 않는다 (밟으면 HV 가 템플릿과 END 를 실행해 START/END 짝이 끝까지 한 칸 밀린다).  markverify 는 COM 의
             * BREAK 로 창 «안» 에서 무장되므로, 창에 들어가기 전의 상태로 이 판단을 하면 안 된다 — 사유로만 가른다. */
            if (jx == JIT_EXIT_MARKER) {
                markverify_marker(v);
                continue;
            }
            /* 순수 JIT 도구: 마커가 아닌 사유로 돌아왔다.  TEST 모드면 JIT 이 못 이어가는 것이다 (사유는 jit_run 이
             * [test-gap] 으로 찍었다) — 테스터를 위해 서고, 재개하면 같은 자리로 다시 들어간다.  어느 쪽이든 VM 스텝 없음. */
            if (jit_in_test_mode())
                checkpoint_break();
            if (jit_in_test_mode() || jit_in_markverify())
                continue;
        }
        /* UI pause raised mid-window (jit_run's boundary poll yielded with
         * the VMCB synced): park at the loop-top gate instead of taking the
         * VM step — a VMRUN under the overlay would advance the guest until
         * its next intercept while the user believes it is frozen. */
        if (run_jit && ui_is_guest_paused())
            continue;
        /* JIT_RECORD/REPLAY — 틈이 아닌 이유(외부 요청·트랩·UI·리셋)로 끝난 버스트 뒤의 VM
         * 리프는 브릿지 밖의 한 명령이라 gcount 에 안 잡히고, 그 자리는 시각이 정한다 — 기록과
         * 재생의 좌표가 거기서 갈린다.  틈이 없으니 리프도 필요 없다: 루프 머리로. */
        if (run_jit && g_jrr_mode != JRR_OFF && jit_exit_nogap(jx))
            continue;
        /* VM window: as the mode's PRIMARY (VM_ONLY) or, after a JIT window, as
         * the coverage-escape LEAF (the JIT modes' backup — it advances the gap
         * the JIT fell back on).  IRQ/exception delivery is the JIT
         * engine's own job, so the leaf is purely the coverage escape.  Skipped
         * only for the transient one-shot jit poke (it was the whole turn).
         * The window is one native VM step (vm_backup_step) + confirmed-IRQ ACK +
         * exit dispatch; the loop tail (fatal/halt-park/need_poll/reset) stays
         * here — it is loop, not exec. */
        if (!one_shot) {
            {   extern BOOLEAN g_vm_soft;
                /* §soft — 틈이 아닌 이유로 끝난 JIT 창 (외부 요청 · UI · 트랩 …: jit_exit_nogap) 은 리프가 필요 없다 — soft
                 * 는 이것을 틈으로 알고 멈췄다 (콘솔 `cont` 뒤 · 녹화 시작 · 2026-11-26 윈도우).  JIT 창은 블록 경계에서
                 * 끝났으니 같은 자리에서 다시 들어간다.
                 * ★§nogap-leaf (2026-12-04) — KVM 에서도 건너뛴다.  «VM 이 한 명령 밟고 넘어갈 뿐» 이 아니었다: 리프는
                 *   다음 명령 주소의 DR 브레이크포인트로 묶는데 (kvm.c §leaf-bound) 분기는 못 묶고, 리프는 IRQ 를 주입하지
                 *   않는다.  HYBRID 실 Award POST 의 타이머 시험 (E000:0F95 `sti; loop $` · IRQ0 이 오면 AL=20) 에서 JIT 창이
                 *   요청 (jx 15) 으로 끝나 그 `loop` 에 리프가 걸리자 KVM 이 남은 반복을 IRQ 없이 다 돌아 시험 실패 → `cli;
                 *   jmp $` (3 판 중 3).  루프 머리로 돌아가면 IRQ 가 그 자리에서 배달된다. */
                if (jit_primary && jit_exit_nogap(jx))
                    continue;
                if (g_vm_soft && jit_primary && jx == JIT_EXIT_HLT_IF0) {
                    /* §soft-hlt (12-07) — IF=0 (또는 배달 꺼짐) 의 HLT 는 KVM 판에선 VM 이 그 한 명령을 밟고 HLT exit 로
                     * 나와 아래 park 에서 잔다.  하이퍼바이저가 없으면 그 일을 여기서: RIP 를 F4 뒤로 · r = HLT exit.
                     * (`cli; hlt` 는 정상 상태다 — XP 의 HalReturnToFirmware · RESET_FREEZE 판의 마지막 자리.) */
                    vcpu_set_rip(v, vcpu_rip(v) + 1u);
                    memset(&r, 0, sizeof r);
                    r.reason = VM_EXIT_HLT;
                    r.halted = TRUE;
                    goto soft_hlt;
                }
                if (g_vm_soft) {                     /* §soft — 리프를 밟을 VM 이 없다: 그 자리를 이름 붙여 멈춘다 */
                    serial_printf("[soft] ★★JIT 틈 — VM 스텝이 필요한데 하이퍼바이저가 없다: 사유 %d (%a) @ %x:%x  "
                                  "(JIT 가 이 자리를 덮어야 한다 · 위 [jit-gap] 줄이 그 명령)\n",
                                  (UINT64)jx, (UINT64)(UINTN)(jit_primary ? "JIT 리프" : "VM 프라이머리"),
                                  (UINT64)vcpu_seg(v, VM_SEG_CS).selector, vcpu_rip(v));
                    r.fatal = TRUE;
                    return r;
                }
            }
            cpu_backend_t *vmw = jit_primary ? bind.backup : bind.primary;
            /* §leaf-singlestep (kvm.c) — 이 VM 창이 «커버리지 리프» 일 때만 한
             * 명령으로 묶는다.  VM 이 프라이머리인 모드(perm-HV)는 그대로 달려야
             * 하므로 묶지 않는다. */
            { void kvm_leaf_bound_set(BOOLEAN); kvm_leaf_bound_set(jit_primary); }
            const UINT64 leaf_rip0 = vcpu_rip(v);   /* §leaf-retry */
            r = vmw->step(v);
            if (r.fatal)
                return r;
            /* ★§leaf-retry (12-19 · XP 재생 갈림) — 정확 계수 판 (기록/재생 · JIT_BUDGET · icount 트랩) 에서 리프가 명령을
             *   «밟기 전에» 나오면 (다른 스레드의 kick 이 그 한 명령의 진입을 취소: RIP 그대로 · INTR) JIT 으로 돌아가지 않고
             *   그 자리에서 다시 밟는다.  돌아가면 JIT 이 같은 틈 명령을 브릿지에서 한 번 더 세어 gcount 가 «시도 수» 가
             *   된다 — 헛리프 수는 kick 시점에 달려 판마다 달라 재생이 갈렸다 (HAL 의 rdmsr 179h · 1~3 판 헛리프 2 · 4 판 1 →
             *   104 번째 IRQ 자리 한 명령 차).  `LEAF_RETRY=0` = 예전 길. */
            {   extern BOOLEAN g_xcount_on;
                static int lr = -1;
                if (lr < 0) { const char *e = getenv("LEAF_RETRY"); lr = !(e && e[0] == '0'); }
                for (int t_ = 0; lr && jit_primary && g_xcount_on && t_ < 64
                                 && r.reason == VM_EXIT_INTR && vcpu_rip(v) == leaf_rip0; t_++) {
                    { void kvm_leaf_bound_again(void); kvm_leaf_bound_again(); }
                    r = vmw->step(v);
                    if (r.fatal)
                        return r;
                }
            }
            /* ★§vm-quick (12-10 · 대조 벤치 H5 · docs/cpu/BENCH-COMPARISON.md §8.5) — VM 이 프라이머리인 판에서 장치 exit (IO ·
             *   MMIO) 하나를 처리한 뒤 «루프 머리가 할 일» 이 없으면 곧장 다음 VM 스텝으로 간다.  루프 머리 (스냅샷 · UI 정지 문 ·
             *   디버그 감시 · 엔진 바인딩 · 부트 표시 …) 가 exit 마다 사용자 공간 처리의 ~30 % 였다 (Win98 IDE PIO 초당 ~9 만 exit ·
             *   IBPB 로 예측기가 빈 채 도는 긴 길).  exit 처리 자체 (vm_backup_step — 배달 확인 · vcpu_handle_exit · kvm_vmrun 의
             *   push/pull) 는 그대로 다 탄다.  머리로 돌아가는 조건 = 장치가 세운 것 (IRQ dirty · 리셋 요청) · 신호로 끊긴 진입 ·
             *   다른 스레드의 요청 (UI 정지 · 스냅샷 · 엔진 바꾸기 · 기록/재생 — 신호로 진입이 끊겨 INTR 로 온다) · vCPU 스레드
             *   자신의 bsp_kick (g_vcpu_self_kick) · 그리고 64 번마다 한 번 (늦어도 ~1 ms).
             *   `HV_QUICK=0` = 예전 길. */
            if (!jit_primary) {
                static int quick = -1;
                if (quick < 0) { const char *e = getenv("HV_QUICK"); quick = !(e && e[0] == '0'); }
                extern volatile int g_vcpu_self_kick;   /* timer_timerfd.c — 장치 처리기가 «머리로 와 달라» 했다 */
                for (int q_ = 0; quick && q_ < 64; q_++) {
                    if (__atomic_exchange_n(&g_vcpu_self_kick, 0, __ATOMIC_ACQ_REL)
                        || (r.reason != VM_EXIT_IOIO && r.reason != VM_EXIT_NPF) || r.halted
                        || __atomic_load_n(&__pic_irq_dirty, __ATOMIC_ACQUIRE) || g_preempt_consumed
                        || vm_reset_pending() != VM_RESET_NONE || cpu_mode_current() != CPU_MODE_VM_ONLY
                        || ui_is_guest_paused() || snapshot_deferred_pending()
                        || hyb_live_pending() >= 0 || g_vcpu_cpu_req >= 0 || g_jrr_mode != JRR_OFF)
                        break;
                    r = vmw->step(v);
                    if (r.fatal)
                        return r;
                }
            }
            /* §leaf-complete — KVM 은 IO/MMIO exit 를 «명령 중간» 에 낸다: IN 의 RAX 적재,
             * MMIO 읽기의 레지스터 writeback·RIP 전진은 커널이 **다음 KVM_RUN 머리** 에서
             * 마저 한다(complete_userspace_io).  VM 이 프라이머리면 다음 KVM_RUN 이 곧
             * 이어지니 문제없지만, 리프(JIT 프라이머리)에서는 그 사이에 JIT 이 수백만
             * 명령을 돌리고 «전혀 다른 문맥» 에서 다음 VM 스텝을 밟는다 — 그때 커널이
             * 밀린 완료를 실행해 옛 명령의 끝 상태(ECX/ESI/EDI/RIP)를 현재 레지스터에
             * 덮어쓴다.  Quake(CWSDPMI): `jmp tss` 리프가 클라이언트를 네이티브로 돌리다
             * `rep movsl` 의 VGA MMIO 읽기로 exit → JIT 인계 → 다음 `jmp tss` 스텝 머리에서
             * 그 rep 의 끝 상태가 태스크 68 에 덮여 CS 한도 밖 RIP → #GP (2026-09-22).
             * 그래서 리프의 IO/MMIO exit 는 «그 자리에서» 완료시키고 JIT 에 넘긴다 —
             * immediate_exit KVM_RUN(게스트 진입 없음).  ★한 번이 아니라 «명령이 은퇴할
             * 때까지» 다: rep 문자열의 완료는 커널 에뮬레이터가 다음 반복의 MMIO/IO 를
             * 이어서 내므로, 그 exit 를 평소처럼 서비스하고 또 돌린다(위 6 개 남은
             * `rep movsl` 이 그 모양이었다 — 1회성 flush 로는 안 잡혔다).  IOIO 는
             * set_rip(next_rip) 덕에 커널의 linear-rip 검사가 이중 스킵을 막지만, IN 의
             * RAX 덮어쓰기는 검사 앞이라 같은 구멍이다 — 둘 다 여기서 닫는다.
             * ★§leaf-msr (2026-12-04) — 유저 공간 RDMSR/WRMSR exit (KVM_EXIT_X86_RDMSR/WRMSR · MSR 필터) 도 같다: EAX:EDX
             *   적재와 RIP 전진이 다음 KVM_RUN 머리의 complete_userspace_io 다.  빠져 있던 동안: HYBRID 실 Award POST 에서
             *   리프가 L2 캐시 루틴의 `rdmsr` (E000:249F) 에서 나온 뒤 JIT 이 1B0D 까지 가고, 다음 리프의 KVM_RUN 이 밀린
             *   RDMSR 을 끝내며 옛 다음 명령 (24A1) 으로 뛰어 JIT 의 SP 로 `popad; ret` → E000:E140 (FF) → #UD 폭주 → POST
             *   18h 타이머 시험 실패 → `cli; jmp $` (E000:80A8).  강제 전환 1 ms 판 4 판 중 3 판. */
            if (jit_primary && v->ops->run_pending_completion) {
                while (!r.fatal && (r.reason == VM_EXIT_NPF || r.reason == VM_EXIT_IOIO || r.reason == VM_EXIT_MSR)) {
                    if (!v->ops->run_pending_completion(v)) break;
                    r = vcpu_handle_exit(v);          /* 이어진 반복의 IO/MMIO 서비스 */
                }
                if (r.fatal) return r;
            }
          soft_hlt:
            /* §pacer 2 안 — 리프는 사이클을 안 세고 페이서 자리도 안 지난다.  게스트가 탈선해 리프만 되풀이하면
             * (빈 디스크의 #UD) G 와 장치 타이머가 몇 초씩 멈췄다.  리프가 끝날 때마다 한 번 지난다. */
            if (jit_primary) {
                extern void jit_pace_vm_return(void);
                jit_pace_vm_return();
            }

            /* Next loop-top poll decision (see need_poll at the loop head).  A
             * pure VM step that took a guest-caused exit (IOIO/NPF/IRQ_WINDOW/
             * HLT) left no host source newly ready, so skip the top poll().
             * Drain only when a preempt was consumed (a host source forced us
             * out — g_preempt_consumed, which survives a retry-loop swallow that
             * the exit reason does not).  Keep polling whenever the JIT
             * ran this iteration — the jit poll rewiring is a separate task. */
            need_poll = run_jit || g_preempt_consumed;

            /* KVM HLT park (DESIGN §2.3).  A KVM HLT exit leaves the guest
             * halted with RIP already advanced past the HLT, so re-entering
             * with nothing pending would skip the halt.  Block on host events
             * until a guest IRQ is deliverable (or a reset / UI pause needs
             * the loop's attention).  Wakes are source-agnostic, so re-check
             * intc_has_pending() each iteration — a wake is a poke, not an IRQ.
             * Then arm injection so the next VMRUN resumes into the ISR rather
             * than past the HLT.  Bare-metal never sets r.halted (it does not
             * intercept HLT), so this whole block is KVM-only. */
            while (r.halted && !intc_has_pending() &&
                   vm_reset_pending() == VM_RESET_NONE &&
                   !ui_is_guest_paused() &&
                   !snapshot_deferred_pending()) {   /* §snap-progress — leave for the safe point */
                /* ★막기 «전에» 큐를 비운다.  P3 에서 휠은 다른 스레드에 있고,
                 * lazy 로 표시된 콜백(i8042 pacer/typematic/aux)은 vCPU 를 깨우지
                 * 않는다 — 게스트가 도는 동안의 방해를 없애려는 것이 그 목적이다.
                 * 그런데 여기서는 «깨우지 않는다» 가 «영영 안 돈다» 가 될 수 있다:
                 * 자고 있는 게스트를 깨울 그 바이트를 바로 그 pacer 가 옮긴다.
                 * 막기 전에 한 번 비우면 이미 실린 일은 반드시 돌고, 막은 뒤에
                 * 들어온 것만 깨우기(또는 파크 타임아웃)의 몫으로 남는다. */
                timer_bsp_drain();
                if (intc_has_pending()) break;
                UINT64 hm_t0_ = g_hyb_meter ? tsc_rdtsc() : 0;          /* §hyb-meter */
                host_wait_for_event();
                if (hm_t0_) hyb_meter_add_halt(tsc_rdtsc() - hm_t0_);
            }
            if (r.halted && intc_has_pending() && g_jrr_mode != JRR_REPLAY)   /* 재생은 라이브 IRQ 를 안 민다 */
                try_irq_dispatch();
        }

        /* Between VMEXITs is the only safe point to observe a
         * guest-requested reset — an IO handler may have latched one
         * while servicing this exit (e.g., 0x64 ← 0xFE, 0xCF9 ← 0x06).
         * Surface it to vcpu_session as a non-fatal terminal event so
         * the outer loop can apply vc_do_reset() and re-enter. */
        if (vm_reset_pending() != VM_RESET_NONE) {
            r.fatal = TRUE;
            r.reset_requested = TRUE;
            return r;
        }
    }
}

/* ================================================================== */
/* vCPU session — top-level entry for the VM's lifetime                */
/* ================================================================== */


/* ══ ★vcpu 의 CPU 모델 (cpu_mode.h) — vcpu 가 소유한다 ═══════════════════════════════════════════════════════════════
 * JIT_ONLY 의 JIT 쪽 사정(`g_sustained`)은 이 값을 따라간다 — 모델을 바꾸는 입구는 `vcpu_cpu_set` 하나. */
static vcpu_cpu_t g_vcpu_cpu = VCPU_CPU_HV_ONLY;
int vcpu_cpu_is_jit(void) { return g_vcpu_cpu == VCPU_CPU_JIT_ONLY; }   /* Fast Forward · CPU Speed (jit_plan_run.inc) */
vcpu_cpu_t  vcpu_cpu(void) { return g_vcpu_cpu; }
BOOLEAN     vcpu_perm_hv(void) { return DEBUG_EXEC_JIT_PERMHV != 0; }
const char *vcpu_cpu_name(vcpu_cpu_t cpu) { return cpu == VCPU_CPU_JIT_ONLY ? "JIT_ONLY" : "HV_ONLY"; }
/* ★실행 모드 ≠ 엔진 (사용자 11-22): HV_ONLY · JIT_ONLY · HYBRID 는 «실행 모드» 이름이고, 그 안에서 실제로 도는 것은 «엔진» HV · JIT 이다.
 *   HYBRID 에서 오가는 것은 엔진이다 — 로그는 모드와 엔진을 섞지 않는다. */
const char *vcpu_engine_name(vcpu_cpu_t cpu) { return cpu == VCPU_CPU_JIT_ONLY ? "JIT" : "HV"; }
const char *vcpu_mode_name(void)
{
    extern BOOLEAN hyb_hybrid_on(void);
    return hyb_hybrid_on() ? "HYBRID" : vcpu_cpu_name(g_vcpu_cpu);
}
/* §mode-g — HYBRID 를 나올 때 hyb_live_apply 가 «HYBRID → 다음 실행 모드» 를 한 줄로 찍는다.  다음 실행 모드 = 걸린 엔진 요청
 *   (성능 메뉴 · 핫키 · 콘솔이 HYBRID 를 끄고 바로 건다) · 없으면 지금 엔진의 _ONLY.  그 뒤 vcpu_cpu_set 은 같은 줄을 다시 안 찍는다. */
static BOOLEAN g_mode_logged;
const char *vcpu_mode_after_hybrid(void)
{
    int req = __atomic_load_n(&g_vcpu_cpu_req, __ATOMIC_ACQUIRE);
    if (req >= 0 && req != (int)g_vcpu_cpu) g_mode_logged = TRUE;
    return vcpu_cpu_name(req >= 0 ? (vcpu_cpu_t)req : g_vcpu_cpu);
}
void vcpu_cpu_set(vcpu_cpu_t cpu)
{
    if (cpu != g_vcpu_cpu)
    {   extern BOOLEAN hyb_hybrid_on(void);
        if (cpu != g_vcpu_cpu && !hyb_hybrid_on() && !g_mode_logged)   /* HYBRID 안의 엔진 전환은 [hybrid] 가 엔진 이름으로 · HYBRID 를 나오는 전환은 hyb_live_apply 가 찍었다 */
            serial_printf("[exec-mode] 실행 모드 %a → %a\n", vcpu_cpu_name(g_vcpu_cpu), vcpu_cpu_name(cpu));
    }
    if (g_vcpu_cpu == VCPU_CPU_JIT_ONLY && cpu != VCPU_CPU_JIT_ONLY) {
#ifdef _WIN32
        { extern void osa_wheel_unwatch(void); osa_wheel_unwatch(); }   /* §wheel-vcpu */
#endif
        extern void jit_pace_engine_leave(void);   /* §gt-leave — G 가 JIT 장부면 시계로 (HV 는 사이클을 안 센다) */
        jit_pace_engine_leave();
    }
    if (cpu != g_vcpu_cpu) { extern void hyb_meter_engine_changed(void); hyb_meter_engine_changed(); }   /* §hyb-meter */
    /* §split-irqchip — 로컬 APIC 의 주인을 엔진과 «같은 자리» 에서 바꾼다.  HV 쪽을 첫 진입까지 미루면 그 사이 IRQ 배분 (try_irq_dispatch) 이
     *   아직 우리 LAPIC 의 벡터를 KVM_INTERRUPT 로 넣고 그 IRR 도 커널로 넘어가 두 번 배달된다 (XP HYBRID 부팅 블루스크린 · 12-10). */
    if (cpu != g_vcpu_cpu) { extern void apic_bus_set_kernel(BOOLEAN); apic_bus_set_kernel(cpu == VCPU_CPU_HV_ONLY); }
    if (cpu != g_vcpu_cpu) { extern void kirq_set_kernel(BOOLEAN); kirq_set_kernel(cpu == VCPU_CPU_HV_ONLY); }   /* §kirq — 8259 · 8254 도 같은 자리 */
    if (cpu != g_vcpu_cpu) { extern volatile UINT64 g_vram_ugen; g_vram_ugen++; }   /* §vbe-dirty — JIT 의 VRAM 쓰기는 KVM 더티 로그에 없다 */
    g_mode_logged = FALSE;
    g_vcpu_cpu = cpu;
    jit_set_sustained(cpu == VCPU_CPU_JIT_ONLY);
}
/* ★§engine-live — 실행 중 엔진 바꾸기 (Setup ▶ Execution Engine · 콘솔 `engine`).  요청은 어느 스레드든 하고, 적용은 vCPU 가
 *   루프 머리에서 한다 (`vcpu_cpu_apply_request`) — JIT_BUDGET 핸드오프와 같은 경계.  막는 경우는 엔진 전환 자체를 정의로
 *   쥔 도구뿐이다: JIT_BUDGET · perm-HV (모델 전환이 그 도구의 좌표) · TEST_ENGINE · markverify (순수 JIT 도구) · JIT_RECORD/REPLAY
 *   (기록은 JIT 레그의 명령 좌표 — 끊기면 그 뒤는 기록이 아니다). */
const char *vcpu_cpu_switch_block(void)
{
    extern int testengine_cpu(void);
    extern BOOLEAN g_vm_soft;
    /* §soft — no hypervisor under this run: a switch to HV would reach the soft backend's vmrun (abort).  On Windows:
     * the «Windows Hypervisor Platform» feature is off, or OSA_WHPX=0 (host/win/whpx.c sets WHPX up whenever it can). */
#ifdef _WIN32
    if (g_vm_soft)             return "no hypervisor on this PC (turn on the Windows Hypervisor Platform, then restart Windows)";
#else
    if (g_vm_soft)             return "no hypervisor in this run (no KVM)";
#endif
    if (getenv("JIT_BUDGET"))  return "JIT_BUDGET run - the bisection owns the engine switch";
    if (vcpu_perm_hv())        return "perm-HV build - the debug mode owns the engine switch";
    if (testengine_cpu() >= 0) return "TEST_ENGINE run - the test leg fixes the engine";
    if (jit_in_test_mode() || jit_in_markverify()) return "a pure-JIT test tool is armed";
    if (g_jrr_mode != JRR_OFF) return "JIT_RECORD / JIT_REPLAY run - the recording is in JIT instruction coordinates";
    return NULL;
}
int vcpu_cpu_request(vcpu_cpu_t cpu)           /* 0 = 받음 · -1 = 막힘 (까닭은 vcpu_cpu_switch_block) */
{
    if (vcpu_cpu_switch_block()) return -1;
    __atomic_store_n(&g_vcpu_cpu_req, (int)cpu, __ATOMIC_RELEASE);
    vcpu_request_loop_top();                     /* JIT 창은 다음 경계에서 · KVM_RUN 은 -EINTR 로 */
    return 0;
}
static UINT64 g_kal_t0;                         /* §rt-align — JIT → HV 가 §kirq-align 으로 처음 미뤄진 TSC (0 = 안 미뤄짐) */
static void vcpu_cpu_apply_request(void)
{
    int req = __atomic_exchange_n(&g_vcpu_cpu_req, -1, __ATOMIC_ACQ_REL);
    if (req >= 0 && (vcpu_cpu_t)req != VCPU_CPU_HV_ONLY) g_kal_t0 = 0;   /* 미뤄진 →HV 를 다른 요청이 덮었다 */
    if (req < 0 || (vcpu_cpu_t)req == g_vcpu_cpu) return;
    UINT64 sw_t0 = tsc_rdtsc();                  /* §hyb-meter — 전환 동작 시간 */
    const char *why = vcpu_cpu_switch_block();
    if (why) { serial_printf("[exec-mode] 라이브 전환 거절: %a\n", why); return; }
    UINT64 sw_p[4];                              /* §hyb-swcost — 단계별 시각: SMM 검사 · SMBASE · 캐시 · 엔진 세우기 */
    {   /* ★§smm-switch — not inside SMM: the handler's RSM must run on the engine that entered SMM (the JIT's software SMM ·
         *   KVM's in-kernel SMM know nothing of each other).  11-30 a 1 s forced-switch run went to the JIT inside XP's
         *   ACPI-enable SMI and came back in real-mode garbage.  Retried at the next loop top, like the extint deferral below. */
        extern BOOLEAN smm_is_active(void); extern BOOLEAN kvm_backend_in_smm(void);
        if (smm_is_active() || (g_vcpu_cpu != VCPU_CPU_JIT_ONLY && kvm_backend_in_smm())) {
            /* §smm-rearm — 소프트 SMM 이면 RSM 이 루프 머리를 다시 부른다 (smm.c) */
            int none = -1;
            (void)__atomic_compare_exchange_n(&g_vcpu_cpu_req, &none, req, FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            return;
        }
    }
    sw_p[0] = tsc_rdtsc();
    {   /* §smm-switch — SMBASE: KVM relocates it in-kernel (an RSM it ran) and the software SMM never sees that; carry it
         *   across here, both ways (11-30: SeaBIOS relocated on the HV, XP's ACPI SMI came on the JIT → handler at 0x38000). */
        extern BOOLEAN kvm_backend_smbase(UINT32 *get, const UINT32 *set);
        extern UINT32 smm_smbase(void); extern void smm_smbase_from_hw(UINT32 v);
        if (req == VCPU_CPU_JIT_ONLY) { UINT32 sb; if (kvm_backend_smbase(&sb, NULL)) smm_smbase_from_hw(sb); }
        if (req == VCPU_CPU_JIT_ONLY) {   /* ★§tsc-mono — JIT 의 게스트 TSC 를 HV 가 마지막으로 낸 값에서 잇는다 (cpu_clock.c) */
            extern BOOLEAN kvm_backend_guest_tsc(UINT64 *v); extern void gtsc_continue_from(UINT64 hv_tsc); UINT64 t;
            if (kvm_backend_guest_tsc(&t)) gtsc_continue_from(t);
        }
        else { UINT32 sb = smm_smbase(); (void)kvm_backend_smbase(NULL, &sb); }
    }
    sw_p[1] = tsc_rdtsc();
    if (req == VCPU_CPU_JIT_ONLY && vcpu && vcpu->ops->run_pending_completion) {
        /* ★§switch-complete (11-30) — KVM 은 IN · MMIO 읽기를 «명령 중간» 에 내보내고 RAX 적재 · RIP 전진은 다음 KVM_RUN 머리에서
         *   한다.  이 전환이 그런 exit 바로 뒤면 (§hyb-fast 는 IO 폭풍을 본 exit 자리에서 요청한다 — 타이머 킥 (INTR) 뒤에만 바꾸던
         *   예전 판정 · 강제 전환은 이 자리를 안 밟았다) JIT 은 그 IN 을 다시 돌고, 다음 HV 진입에서 커널이 옛 완료로 지금 레지스터를
         *   덮는다 — XP 부팅이 깨지고 (8042 리셋) Quake 가 멈췄다.  리프 스텝의 §leaf-complete 와 같이 «명령이 은퇴할 때까지» 완료시킨다
         *   (밀린 것이 없으면 KVM_RUN 한 번 · 게스트 진입 없음). */
        while (vcpu->ops->run_pending_completion(vcpu)) {
            vm_exit_result_t r = vcpu_handle_exit(vcpu);       /* REP 의 다음 반복 */
            if (r.fatal) break;
        }
    }
    if (req == VCPU_CPU_JIT_ONLY) {
        /* HV → JIT.  상태는 jit_run 이 창마다 vcpu 에서 읽는다 (jit_load_cpu).  남는 것은 «JIT 쪽 캐시가 KVM 의 네이티브
         * 실행을 못 봤다» 는 것 — 블록·스텝 캐시 · 소프트 TLB · 디코드 캐시가 그 동안의 코드·페이지 표 쓰기를 모른다.  스냅샷
         * 로드와 같은 세 단계로 통째 버린다 (snapshot.c).  KVM 에 걸어 둔 외부 IRQ 가 배달 확인 전이면 미룬다 — JIT 이 PIC
         * 에서 스스로 배달하는데 KVM 에도 남으면 다음 리프 스텝에 한 번 더 주입된다 (ACK 는 확인 뒤라 PIC 에 그대로 있다). */
        extern void jit_flush_all(void); extern void tlb_flush_all(void); extern void dcache_flush(void);
        extern BOOLEAN kvm_backend_extint_in_flight(void);
        extern void jit_pace_engine_enter(void);
        extern BOOLEAN kvm_backend_switch_blocked(void);
        if (kvm_backend_switch_blocked()) {     /* 다음 루프 머리에서 다시 — HV 가 곧 배달한다 (§split-irqchip: 커널이 배달 중인 것도) */
            int none = -1;
            (void)__atomic_compare_exchange_n(&g_vcpu_cpu_req, &none, req, FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            return;
        }
        extern BOOLEAN kvm_backend_dirty_log_on(void);
        if (kvm_backend_dirty_log_on()) {
            /* §hyb-dirty — 블록은 버리지 않는다: 다음 JIT 진입 (run.c, `g_dc_vmstepped`) 이 HV 가 쓴 페이지만 알린다.
             *   소프트 TLB 도 거기서 (§hyb-tlb) — HV 가 쓴 페이지 표는 그 알림이 §ptw 대기에 적고, 못 본 INVLPG · 같은 값 CR3 는
             *   «대기만 무효화» 로 치른다 (MOV CR3 와 같은 규칙).  여기서 통째로 비우던 것은 전환마다 ~80 µs 였다 (§5.18). */
        } else {
            UINT64 f0 = tsc_rdtsc(); jit_flush_all(); UINT64 f1 = tsc_rdtsc(); tlb_flush_all(); UINT64 f2 = tsc_rdtsc(); dcache_flush(); UINT64 f3 = tsc_rdtsc();
            if (g_hyb_meter) serial_printf("[hybrid]   비우기: 블록 %lu µs · 소프트 TLB %lu µs · 디코드 %lu µs\n", tsc_to_us(f1 - f0), tsc_to_us(f2 - f1), tsc_to_us(f3 - f2));
        }
        jit_pace_engine_enter();
    } else {
        /* JIT → HV — JIT_BUDGET 핸드오프와 같은 길 (vcpu_cpu_set 이 §gt-leave).  JIT 이 그 동안 바꾼 페이지 표를 KVM 의 TLB 는
         * 모른다 — 다음 진입에서 비우게 무효화 세대를 올린다 (§tlb-cross). */
        extern BOOLEAN pit_kirq_handoff_ready(void);
        if (!pit_kirq_handoff_ready()) {        /* §kirq-align — 커널 PIT 는 «지금» 부터 센다: 우리 카운터 0 의 주기 머리까지 JIT 으로 */
            if (!g_kal_t0) g_kal_t0 = sw_t0;
            int none = -1;
            (void)__atomic_compare_exchange_n(&g_vcpu_cpu_req, &none, req, FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            return;
        }
        if (g_kal_t0) {                         /* §rt-align — 미뤄진 동안은 왕복 비용이다 (hyb_meter_note_align_wait) */
            hyb_meter_note_align_wait(sw_t0 - g_kal_t0);
            g_kal_t0 = 0;
        }
        extern UINT64 g_tlb_flush_gen;
        g_tlb_flush_gen++;
    }
    sw_p[2] = tsc_rdtsc();
    vcpu_cpu_set((vcpu_cpu_t)req);
    sw_p[3] = tsc_rdtsc();
    if (g_hyb_meter) {
        UINT64 parts[4] = { sw_p[0] - sw_t0, sw_p[1] - sw_p[0], sw_p[2] - sw_p[1], sw_p[3] - sw_p[2] };
        hyb_meter_note_switch(req, sw_p[3] - sw_t0, parts);
    }
    else serial_printf("[exec-mode] 라이브 전환 (Setup/콘솔 요청)\n");
}
static void vcpu_cpu_die(const char *msg)
{
    fprintf(stderr, "CPU: %s\n", msg);
    serial_printf("CPU: %a\n", msg);
    exit(1);
}
/* 부팅에 한 번 — 모델을 정한다.  우선순위: TEST_ENGINE 레그가 요구하는 모델 > CPU= 노브 > config.h 기본.  둘이 어긋나면
 * 거절한다 (조용히 한쪽을 고르지 않는다).  JIT_BUDGET 은 «JIT_ONLY 로 시작해 예산 뒤 HV_ONLY» 라 첫 모델이 JIT_ONLY 여야 한다. */
/* 우선순위 한 벌 (부작용 없음) — `vcpu_cpu_select` 와, 모델을 부팅 «전» 에 알아야 하는 초기화(§win0: 창 · pmm 공유는
 *   JIT_ONLY 판에만)가 같이 쓴다.  어긋남(CPU= ↔ TEST_ENGINE · JIT_BUDGET ↔ HV_ONLY)의 거절은 select 의 몫이다. */
/* §hybrid — 이 부팅이 HYBRID 인가 (부작용 없음): CPU=HYBRID, 또는 CPU= 없이 Setup ▶ Execution Engine = Hybrid.
 *   계측 켜기 (hyb_meter_init) · 판정 (dec_init) · 페이서 기본값 (jit.c — D2 벽시계 G) · 더티 로그 (vcpu_cpu_select) 가 같은 답을 본다. */
BOOLEAN vcpu_hybrid_boot(void)
{
    const char *e = getenv("CPU");
    if (e && *e) return !strcmp(e, "HYBRID");
    const setup_cfg_t *sc = setup_cfg_get();
    return sc && setup_cfg_engine(sc) == 3;              /* (auto) per machine — P4 = Hybrid */
}
vcpu_cpu_t vcpu_cpu_decide(const char **src_out)
{
    extern int testengine_cpu(void);                 /* vmm_test.c: -1 = TEST_ENGINE 없음 · 아니면 vcpu_cpu_t */
    vcpu_cpu_t  cpu = (DEBUG_MODE >= 1 && DEBUG_EXEC_MODE == DEBUG_EXEC_JIT) ? VCPU_CPU_JIT_ONLY : VCPU_CPU_HV_ONLY;
    const char *src = "config.h DEBUG_EXEC_MODE";
    const char *e = getenv("CPU");
    if (e && !strcmp(e, "HV_ONLY"))  { cpu = VCPU_CPU_HV_ONLY;  src = "CPU= 노브"; }
    if (e && !strcmp(e, "JIT_ONLY")) { cpu = VCPU_CPU_JIT_ONLY; src = "CPU= 노브"; }
    if (e && !strcmp(e, "HYBRID"))   { cpu = VCPU_CPU_HV_ONLY;  src = "CPU=HYBRID — 엔진 HV 로 시작 · 판정대로 HV ↔ JIT (DESIGN-HYBRID §3.0)"; }
    if (!(e && *e)) {                                /* Setup ▶ Main ▶ Execution Engine (DESIGN-SETUP-LAYOUT.md §3.6) — CPU= 가 이긴다 */
        const setup_cfg_t *sc = setup_cfg_get();
        UINT8 eng = sc && sc->exec_engine ? sc->exec_engine : 0;
        if (sc && !eng && setup_cfg_engine(sc) == 3) eng = 3;   /* (auto) = Hybrid on this machine (P4) · (auto) JIT keeps config.h */
        if (eng == 1) { cpu = VCPU_CPU_JIT_ONLY; src = "Setup Engine"; }
        if (eng == 2) { cpu = VCPU_CPU_HV_ONLY;  src = "Setup Engine"; }
        if (eng == 3) { cpu = VCPU_CPU_HV_ONLY;  src = "Setup Engine = Hybrid — 엔진 HV 로 시작 · 판정대로 HV ↔ JIT (DESIGN-HYBRID §3.0)"; }
    }
    int te = testengine_cpu();
    if (te >= 0) { cpu = (vcpu_cpu_t)te; src = "TEST_ENGINE"; }
    if (getenv("JIT_BUDGET")) { if (cpu != VCPU_CPU_JIT_ONLY) src = "JIT_BUDGET"; cpu = VCPU_CPU_JIT_ONLY; }
    if (src_out) *src_out = src;
    return cpu;
}
static BOOLEAN hyb_cpu_hybrid;   /* CPU=HYBRID (더티 로그는 그쪽이 켠다) */
static void vcpu_cpu_select(void)
{
    extern int testengine_cpu(void);                 /* vmm_test.c: -1 = TEST_ENGINE 없음 · 아니면 vcpu_cpu_t */
    vcpu_cpu_t  cpu;
    const char *src;
    if (getenv("JIT_NOJIT"))
        vcpu_cpu_die("JIT_NOJIT 는 없어졌다 — CPU=HV_ONLY 를 써라");
    const char *e = getenv("CPU");
    int knob = -1;
    if (e && *e) {
        if      (!strcmp(e, "HV_ONLY"))  knob = VCPU_CPU_HV_ONLY;
        else if (!strcmp(e, "JIT_ONLY")) knob = VCPU_CPU_JIT_ONLY;
        else if (!strcmp(e, "HYBRID")) {
            knob = VCPU_CPU_HV_ONLY;
            extern BOOLEAN g_vm_soft;
            const char *why = g_vm_soft ? NULL : vcpu_cpu_switch_block();   /* §soft: falls back to JIT_ONLY below (not a refusal) */
            if (why) { static char m[160]; snprintf(m, sizeof m, "CPU=HYBRID 는 엔진 전환이 막힌 판에서 못 쓴다 — %s", why); vcpu_cpu_die(m); }

        }
        else                             vcpu_cpu_die("CPU= 는 HV_ONLY | JIT_ONLY | HYBRID");
    }
    int te = testengine_cpu();
    if (te >= 0 && knob >= 0 && knob != te)
        vcpu_cpu_die("CPU= 와 TEST_ENGINE 의 엔진이 어긋난다 (TEST_ENGINE 레그가 모델을 정한다 — CPU= 를 빼라)");
    if (getenv("JIT_BUDGET") && ((knob >= 0 && knob == VCPU_CPU_HV_ONLY) || te == VCPU_CPU_HV_ONLY))
        vcpu_cpu_die("JIT_BUDGET 은 JIT_ONLY 로 시작한다 — HV_ONLY 와 함께 못 쓴다");
    cpu = vcpu_cpu_decide(&src);
    extern BOOLEAN g_vm_soft;
    if (g_vm_soft) {                                 /* §soft — 하이퍼바이저가 없으면 모델은 JIT_ONLY 하나다 (HV · Hybrid 를 골랐어도) */
        if (cpu != VCPU_CPU_JIT_ONLY || vcpu_hybrid_boot())
            serial_printf("[exec-mode] §soft: %a 를 골랐지만 하이퍼바이저가 없다 — JIT_ONLY 로\n",
                          (UINT64)(UINTN)(vcpu_hybrid_boot() ? "HYBRID" : vcpu_cpu_name(cpu)));
#ifdef _WIN32
        cpu = VCPU_CPU_JIT_ONLY; src = "§soft — 게스트용 WHPX 없음";
#else
        cpu = VCPU_CPU_JIT_ONLY; src = "§soft — 하이퍼바이저 없음";
#endif
    }
    if (!g_vm_soft && vcpu_hybrid_boot()) {                       /* §hybrid — CPU=HYBRID 또는 Setup Engine = Hybrid */
        const char *why = vcpu_cpu_switch_block();
        if (why) { static char m[160]; snprintf(m, sizeof m, "Hybrid 는 엔진 전환이 막힌 판에서 못 쓴다 — %s", why); vcpu_cpu_die(m); }
        const char *dz = getenv("HYB_DIRTY");          /* §hyb-dirty — 0 = 끔 (전환마다 통째 무효화 — 대조축) */
        if (!(dz && dz[0] == '0')) { extern void kvm_backend_enable_dirty_log(BOOLEAN); kvm_backend_enable_dirty_log(TRUE); }
        hyb_cpu_hybrid = TRUE;
    }
    /* ★§hyb-dirty (11-22 사용자) — JIT_ONLY 도 더티 로그: jit-gap 리프 (한 명령 HV) 뒤에 «모든 블록 무효» (세대 올리기) 대신 그 명령이
     *   쓴 페이지만 알린다 (run.c).  엔진 전환이 막힌 시험 도구 판 (TEST_ENGINE · markverify · JIT_BUDGET · JIT_RECORD/REPLAY · perm-HV) 은
     *   예전 그대로.  JIT_DIRTY=0 이면 끔. */
    if (cpu == VCPU_CPU_JIT_ONLY && !hyb_cpu_hybrid && !vcpu_cpu_switch_block() && !g_vm_soft) {
        const char *jd = getenv("JIT_DIRTY");
        if (!(jd && jd[0] == '0')) {
            extern void kvm_backend_enable_dirty_log(BOOLEAN); kvm_backend_enable_dirty_log(TRUE);
            extern BOOLEAN kvm_backend_dirty_log_on(void);
            if (kvm_backend_dirty_log_on())
                serial_printf("[exec-mode] §hyb-dirty: JIT_ONLY 리프 뒤 무효화 = HV 가 쓴 페이지만 (KVM 더티 로그 · JIT_DIRTY=0 이면 세대 통째)\n");
            else   /* WHPX: no dirty log yet (host/win/whpx.c) — run.c / the engine switch take the whole-flush way */
                serial_printf("[exec-mode] §hyb-dirty: 백엔드에 더티 로그 없음 — HV 다녀온 뒤 무효화 = 통째\n");
        }
    }
    g_vcpu_cpu = cpu;
    jit_set_sustained(cpu == VCPU_CPU_JIT_ONLY);
    serial_printf("[exec-mode] guest runs on: %a (%a)%a\n", hyb_cpu_hybrid ? "HYBRID" : vcpu_cpu_name(cpu), src,
                  getenv("JIT_BUDGET") ? " — JIT_BUDGET 소진 뒤 HV_ONLY" : "");
    if (hyb_cpu_hybrid) hyb_post_begin(TRUE);        /* §post-jit */
    else if (cpu == VCPU_CPU_HV_ONLY && machine_get()->post_needs_jit)
        serial_printf("[exec-mode] ★이 보드의 BIOS 는 HV_ONLY 로 시작하지 못한다 (속도 측정이 넘침 — DESIGN-486-CLASS §5)\n");
}

EFI_STATUS vcpu_session(void)
{
    vcpu_t *v = vcpu;
    boot_marker(7);   /* [7] vcpu_session entered */
    boot_marker_hex(7, 324, 0xFF40FF);  /* ★ checkpoint: vcpu_session entered */
#if DEBUG_META_LOG
    meta_log_flush();   /* baseline: full boot log up to guest entry, before any VMRUN */
#endif

    /* Enable try_irq_dispatch() for the lifetime of the run loop.
     * Before this, virtual device callbacks (e.g., pit_tick) running
     * from the APIC timer ISR would arm IRQ injection against an
     * uninitialized vcpu. */
    guest_cpu_mark_runnable(TRUE);

    /* ★CPU 모델을 정하고(기본값 · CPU= · TEST_ENGINE · JIT_BUDGET) «그 뒤» 에 한 줄로 알린다 — 이 판이 실제로 어느
     *   모델로 도는지를 추측하지 않게.  TEST_ENGINE 의 도구(test-mode · markverify)는 COM 의 BREAK 에서 무장되고
     *   그때 따로 알린다 (vmm_test.c checkpoint_break). */
    vcpu_cpu_select();


#if DEBUG_MODE >= 1 && DEBUG_BREAK_BEFORE_FIRST_RUN
    /* Pre-run break: give the host a chance to set breakpoints / enable
     * CHECKPOINTs / take an initial snapshot before the very first VMRUN.
     * No-op if COM2 is absent (qrun.sh --bp not used). */
    serial_print("[BRK] pre_first_vmrun\n");
    checkpoint_break();
#endif

#if DEBUG_MODE >= 1 && defined(CPBP_SELFTEST_LIN) && (CPBP_SELFTEST_LIN)
    /* TEMP cpbp self-test: arm a code-patch BP at a known divanchor PM-handler
     * RIP and continue (log-only) to prove HV stops via E6 E9 without DR/TF.
     * Set CPBP_SELFTEST_LIN=0 (or remove) to disable. */
    cpbp_set_stop_on_hit(FALSE);
    cpbp_arm(v, (UINT32)(CPBP_SELFTEST_LIN), "cpbp-selftest");
#endif

    boot_marker(8);   /* [8] first vcpu_run / VMRUN about to execute (8 blocks = guest entered) */
    vm_exit_result_t r;
    for (;;) {
        r = vcpu_run(v);
        if (!r.reset_requested)
            break;
        /* Guest asked for a SOFT reset (CPU INIT).  Consume the latch
         * (clears pending), apply CPU reset, and re-enter the inner
         * loop.  Real HW resumes fetching at the reset vector; our
         * reset_cpu() has already pointed CS:RIP there.  Chipset-level
         * resets do not flow through this path — they invoke UEFI
         * ResetSystem and never return. */
        const vm_reset_kind_t rk = vm_consume_reset();
        /* §s3-carry — the S3 wake re-execs with RAM carried (devices at power-on); returns only if it could not */
        if (rk == VM_RESET_S3_WAKE) { extern void pm_s3_reexec(void); pm_s3_reexec(); }
        serial_print(rk == VM_RESET_S3_WAKE ? "\n[RESET] S3 wake — CPU reset (RAM · devices kept)\n"
                                            : "\n[RESET] applying SOFT reset\n");
        vc_do_reset();
        if (rk == VM_RESET_S3_WAKE) { extern void pm_s3_resume_cpu(void); pm_s3_resume_cpu(); }
    }

    UINT64 rip = vcpu_rip(v);

    if (r.reason == VM_EXIT_NPF) {
        serial_printf("\n[NPF] GPA=%x RIP=%x %s\n",
                      (UINT64)r.npf_gpa, (UINT64)rip,
                      r.npf_is_write ? "WRITE" : "READ");
    } else {
        serial_printf("\n[EXIT] raw=%x RIP=%x\n",
                      (UINT64)r.raw_exit, (UINT64)rip);
    }

    /* Fatal-exit post-mortem: full architectural state + code bytes at the
     * faulting RIP.  The 16-bit chk-cmd regs view hides exactly what a PM
     * death needs (hidden seg bases, GDTR/LDTR/TR, 32-bit GPRs), so dump it
     * here while the VMCB still holds the dying context. */
    {
        static const char *sn[] = {"ES","CS","SS","DS","FS","GS"};
        serial_printf("[fatal] EAX=%x EBX=%x ECX=%x EDX=%x ESP=%x EBP=%x ESI=%x EDI=%x\n",
                      vcpu_rax(v),
                      vcpu_gpr(v, VM_GPR_RBX), vcpu_gpr(v, VM_GPR_RCX),
                      vcpu_gpr(v, VM_GPR_RDX), vcpu_rsp(v),
                      vcpu_gpr(v, VM_GPR_RBP), vcpu_gpr(v, VM_GPR_RSI),
                      vcpu_gpr(v, VM_GPR_RDI));
        serial_printf("[fatal] RFLAGS=%x CPL=%d CR0=%x CR3=%x CR4=%x\n",
                      vcpu_rflags(v), (UINT64)vcpu_cpl(v),
                      vcpu_cr0(v), vcpu_cr3(v), vcpu_cr4(v));
        for (int i = VM_SEG_ES; i <= VM_SEG_GS; i++) {
            vm_seg_t s = vcpu_seg(v, i);
            serial_printf("[fatal] %a sel=%x base=%x limit=%x attr=%x\n",
                          sn[i], (UINT64)s.selector, s.base,
                          (UINT64)s.limit, (UINT64)s.attrib);
        }
        vm_seg_t gd = vcpu_seg(v, VM_SEG_GDTR), id = vcpu_seg(v, VM_SEG_IDTR);
        vm_seg_t ld = vcpu_seg(v, VM_SEG_LDTR), tr = vcpu_seg(v, VM_SEG_TR);
        serial_printf("[fatal] GDTR base=%x lim=%x IDTR base=%x lim=%x\n",
                      gd.base, (UINT64)gd.limit, id.base, (UINT64)id.limit);
        serial_printf("[fatal] LDTR sel=%x base=%x lim=%x attr=%x TR sel=%x base=%x lim=%x attr=%x\n",
                      (UINT64)ld.selector, ld.base, (UINT64)ld.limit, (UINT64)ld.attrib,
                      (UINT64)tr.selector, tr.base, (UINT64)tr.limit, (UINT64)tr.attrib);
        /* Code bytes at CS.base+RIP — valid as a GPA only with paging off.
         * mem_read8 resolves RAM and the above-RAM himap ranges alike. */
        if (!(vcpu_cr0(v) & (1ull << 31))) {
            UINT64 lin = vcpu_seg(v, VM_SEG_CS).base + rip;
            UINT8 b[16];
            for (int i = 0; i < 16; i++)
                b[i] = mem_read8((UINT32)(lin + i));
            serial_printf("[fatal] code @%x: %02x %02x %02x %02x %02x %02x %02x %02x "
                          "%02x %02x %02x %02x %02x %02x %02x %02x\n", lin,
                          (UINT64)b[0],(UINT64)b[1],(UINT64)b[2],(UINT64)b[3],
                          (UINT64)b[4],(UINT64)b[5],(UINT64)b[6],(UINT64)b[7],
                          (UINT64)b[8],(UINT64)b[9],(UINT64)b[10],(UINT64)b[11],
                          (UINT64)b[12],(UINT64)b[13],(UINT64)b[14],(UINT64)b[15]);
        }
    }

    /* In debug mode, enter checkpoint pause so the user can inspect
     * state (regs, memory, breakpoints) before the VM dies.  Requires
     * --bp mode (COM2 socket). */
    checkpoint_break();

    guest_cpu_mark_runnable(FALSE);

    serial_print("\nVM stopped.\n");
    return EFI_SUCCESS;
}
