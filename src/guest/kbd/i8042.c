/*
 * i8042.c — Virtual i8042 PS/2 Controller + Keyboard & Mouse Devices.
 *
 * Emulates the full 8042 PS/2 controller (ports 0x60 data, 0x64
 * status/command) with both the primary (keyboard) and auxiliary
 * (mouse) channels.
 *
 * Keyboard scancode delivery is push-driven: host backends (PS/2 and
 * USB) feed kbd_dev; the input router is kbd_dev's sole notify
 * consumer and calls i8042_drain_kbd_dev here only when the
 * hypervisor UI is not active.  Mouse follows the same pattern via
 * mouse_dev and i8042_service_aux.  This module has no knowledge of
 * the host hardware or of the UI state — it just exposes drain/
 * service entry points to the router.
 *
 * Mouse data flows through the auxiliary channel:
 *   - USB mouse events are processed via VMEXIT callback, accumulated
 *     in mouse_dev, then pulled by a BSP timer to build PS/2 packets
 *     and raise guest IRQ12.
 *   - Guest communicates with the mouse device via controller command
 *     0xD4 (Write to Mouse), which forwards bytes to the emulated
 *     PS/2 mouse device.  Responses go through the aux output queue.
 *
 * Typematic repeat is driven by a self-contained BSP timer callback
 * (4ms resolution).  Only the last pressed key repeats, matching
 * real AT keyboard hardware behavior.
 *
 * Bochs reference: iodev/keyboard.cc
 * PS/2 Mouse standard: OSDev Wiki, Adam Chapweske specification
 */

#include "guest/quiesce.h"    /* guest_dev_enter/leave */
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/kbd/i8042.h"
#include "guest/kbd/scancode_set2.h"
#include "guest/a20.h"
#include "guest/ioport.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "guest/debug/devlog.h"   /* devlog_rec — audio/IRQ diag event ring */
#include "vm.h"
#include "driver/kbd_dev.h"
#include "driver/mouse_dev.h"
#include "driver/input_router.h"
#include "lock.h"
#include "vm.h"
#include "guest/cpu/x86/vm/vcpu.h"
#include "tools/timer.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"
#include "tools/snapshot.h"
#include "config/setup_cfg.h"   /* setup_cfg_get — ini mouse_rate */
#include "guest/vga/vga_device.h" /* vga_stat1_reads — §mouse-auto */
#include "fs/meta.h"              /* meta_write_file — /I8042.BIN ring dump */
#include <pthread.h>
#include <string.h>
#include <stdlib.h>               /* getenv/strtoull — I8042_IBF_US (§ibf) */

/* Cluster B per-device locking (docs/device/DESIGN-DEVICE-LOCKING.md).  i8042 state
 * (OBF/queues/typematic) is cross-thread: BSP (guest port 0x60/0x64 I/O,
 * typematic/pacer bsp_only ticks) + the PRESENT worker (SDL input drain via
 * on_kbd_dev_update→guest_kbd_drain, and ui_tick inject helpers).  Route this
 * file's delineated critical sections to a dedicated always-on NON-recursive
 * i8042 mutex (replacing the default-OFF global).  Ordering: i8042 sections that
 * spark take pic_mtx INSIDE (i8042_raise_irq→pic_spark) — i8042_lock → pic_lock,
 * pic never re-enters i8042, no cycle.  No i8042 public fn calls another under
 * the lock (static helpers only).  The lock_t arg is vestigial. */
static pthread_mutex_t i8042_mtx = PTHREAD_MUTEX_INITIALIZER;
static UINT64 i8042_lk_acq;   /* §lock-cycles — 뮤텍스 안에서만 증가 */
#if DEBUG_FREEZE
pthread_mutex_t *i8042_watchdog_mutex(void) { return &i8042_mtx; }
/* §lock-cycles — 획득 «횟수».  워치독이 «지금 잡혀 있다»(trylock 실패)와
 * «계속 잡혔다 풀렸다»(정상 부하)를 가르는 유일한 신호다.  이 값이 틱 사이에
 * 늘었으면 그 락은 돌고 있는 것이지 물린 것이 아니다 (freeze.c §lock-deadlock). */
UINT64 i8042_watchdog_acq(void) { return i8042_lk_acq; }  /* freeze.c lock-deadlock probe */
#endif

#undef lock_acquire
#undef lock_release
#define lock_acquire(lkp) do { (void)(lkp); pthread_mutex_lock(&i8042_mtx); i8042_lk_acq++; } while (0)
#define lock_release(lkp) do { (void)(lkp); pthread_mutex_unlock(&i8042_mtx); } while (0)

/* Forward decl — definition in the snapshot section near end of file. */
static snapshot_device_ops_t i8042_snap_ops;

/* ================================================================== */
/* Diagnostic event ring (ps2_recvbyte timeout hunt)                   */
/*                                                                     */
/* Per-event in-memory ring — serial logging perturbs timing and the   */
/* wedge is intermittent, so we record silently and dump on demand     */
/* (chk-cmd i8042-ring).  Status reads (0x64) are intentionally NOT    */
/* recorded: recvbyte's poll loop would flood the ring.  All record    */
/* sites run under the global lock already — no extra sync needed.     */
/* ================================================================== */

#define I8R_N 32768  /* ~12 events/mouse-packet → ~2700 packets ≈ 27s of history at
                      * the synthetic mouse's 100Hz.  Wide enough that a manual `i8042`
                      * dump a dozen seconds after the latch still contains the working→
                      * broken transition.  Safe at this size: the deferred dump prints
                      * from the pacer's lock-free prologue, so a long print never
                      * freezes the VM (2× 32768-entry static arrays ≈ 1.5MB, fine). */

enum {
    I8R_CMD64 = 1,   /* guest write 0x64       val=cmd  a=expecting_data b=pending_cmd (pre)  */
    I8R_DATA60,      /* guest write 0x60       val      a=expecting_data b=pending_cmd (pre)  */
    I8R_MOUSECMD,    /* byte reached mouse dev val      a=expecting_param b=mode (pre)        */
    I8R_KBDENQ,      /* push to kbd outq       val      a=count(pre)      b=1 if DROPPED      */
    I8R_AUXENQ,      /* push to mouse auxq     val      a=count(pre)      b=1 if DROPPED      */
    I8R_CTRLRESP,    /* ctrl response staged   val      a=prev pending(overwrite!)            */
    I8R_PUMP,        /* queue→OBF transfer     val      a=src 0=ctrl 1=kbd 2=aux              */
    I8R_READ60,      /* guest read 0x60        val      a=src 0=kbd 1=aux 2=stale             */
    I8R_KBDFLUSH,    /* i8042_flush_kbd_outq   val=count flushed                              */
    I8R_AUXFLUSH,    /* i8042_flush_aux_outq   val=count flushed  a=staged aux byte dropped   */
    I8R_SNAPLOAD,    /* snapshot load rewrote all state                                       */
    I8R_IRQINJ,      /* IRQ12 injected into guest  val=vec  a=obf|auxb<<1  b=auxq.count (pre)  */
};

typedef struct {
    UINT32 t_us;     /* host-TSC µs, truncated (relative ordering + gaps) */
    UINT8  type;
    UINT8  val;
    UINT8  a;
    UINT8  b;
} i8r_ev_t;

static i8r_ev_t i8r_ring[I8R_N];
static UINT32   i8r_total;   /* monotonic event count */

/* §ps2-wire — once the guest drains OBF, the NEXT keyboard byte cannot appear
 * instantly: on a real PS/2 wire it still has to be clocked over, ~870 µs for
 * the 11-bit frame.  That delay is what makes the standard INT 09h idiom safe,
 * because the handler's own frame is shorter than it:
 *
 *     READ60 (1st read) → 0xAD → READ60 (2nd read, must see the SAME byte) → 0xAE
 *
 * The 0xAD gate in i8042_pump_one covers the middle; this covers the gap BEFORE
 * it, which the gate cannot see (the keyboard is still enabled there).  Measured
 * 2026-08-12 with the gate alone: the guest read 9d, and 205 µs later — still
 * before its 0xAD — the pacer clocked b8 in, so the 2nd read returned b8 and the
 * 9d release was lost.  Real keystrokes never expose this (40-100 ms apart); our
 * multi-byte reconcile batches do, every time.
 *
 * Keyboard path only.  The aux path has its own measured cadence (§sample-rate)
 * and a packet-phase history; changing it needs its own measurement. */
#define I8042_WIRE_US  870ULL
static UINT64 g_obf_free_tsc;   /* when the guest last emptied the OBF */

/* §relgap — the resume release batch (i8042_replay_release_batch) stands in for keys the user let go of AFTER the save:
 * separate key events, which a real keyboard sends tens of ms apart.  The wire gap alone is not enough there: a guest
 * whose INT 09 chain reads 0x60 twice (a TSR hook, then the BIOS) with a long handler between them sees the NEXT
 * release in the second read and loses the first.  Measured 2026-10-25 (Korean DOS + hangul driver, snapshot taken
 * with Ctrl+Alt held): hook read 9d → nested IRQ0 ran the driver's 4000-read screen sweep (> 870 µs) → BIOS read b8 →
 * Ctrl stayed held → ENTER arrived as Ctrl+ENTER (LF) and the command line never executed — in ~all runs at the
 * ring-0 JIT's speed, 1 in 4 at the other.  So between the batch's key events the gate waits a keystroke gap; bytes
 * of one key (after an E0 prefix) keep the wire gap. */
#define I8042_KEYGAP_US 50000ULL
static UINT32 g_relgap_n, g_relgap_left;   /* batch size · batch bytes not yet pumped */
static UINT8  g_last_pumped_sc;

static BOOLEAN ps2_wire_ready(void)
{
    const BOOLEAN keygap = g_relgap_left && g_relgap_left < g_relgap_n && g_last_pumped_sc != 0xE0;
    return ((guest_now() - g_obf_free_tsc) / tsc_per_us) >= (keygap ? I8042_KEYGAP_US : I8042_WIRE_US);
}

/* §ibf — status bit 1 (input-buffer-full).
 *
 * A real 8042 sets IBF when the guest writes 0x60/0x64 and clears it when the
 * controller firmware fetches that byte.  We execute the command inside the
 * write, so there was no window at all and a guest could NEVER observe IBF set.
 * Measured 2026-08-23 (Win98 SE korean setup, snapshot->format->ENTER prompt):
 * ours 9,300 reads of 0x64, IBF=0 in every one; the 86Box axis 187,197 reads
 * with IBF=1 in 177,897 of them (status 0x1a).
 *
 * ★The three references disagree, so neither of them decides this.  Bochs
 * (iodev/keyboard.cc) only ever assigns `inpb = 0` — three sites, no setter.
 * QEMU (hw/input/pckbd.c) defines KBD_STAT_IBF and never sets it.  Only 86Box
 * sets it, and it explicitly clears it again for 0xD1 / 0xFx / 0xAD / 0xAE
 * ("Fast track it because of the Bochs BIOS") — which is exactly the A20
 * traffic that dominates a Win9x install.  Its 100 us window is that
 * emulator's KBC poll-timer period, not a silicon measurement.
 *
 * So what is modelled here is a real latency, the same shape as §ps2-wire
 * above: a TSC deadline armed by the write.  Width is a model parameter —
 * I8042_IBF_US, 0 = never set (the old behaviour, and Bochs's and QEMU's,
 * kept as the A/B arm).  The default is picked against the one anchor this
 * tree already carries: ISA ports are paced at IOPORT_PACE_ISA_NS = 1300 ns,
 * so 10 us is about seven polls of a guest loop running at bus speed — the
 * order of magnitude an AT guest sees, and far below the oracle's 100 us
 * (which is 86Box's KBC poll-timer period, not a silicon figure: measured
 * 2026-08-23 its guest polled ~82 times per window).
 *
 * ★Backends do not need to agree on the poll COUNT, and they roughly do.
 * ioport_pace_ns() is applied on the JIT/jit paths only, so there a poll
 * costs a fixed 1300 ns.  The HV path is unpaced and does not need to be: a
 * VM-exit round trip is already as slow as the slowest port, so an unpaced
 * IN on KVM lands in the same ballpark as a paced one.
 *
 * ★A count-of-polls variant was tried on 2026-08-24 and reverted.  It read as
 * more "stable", but it invents two behaviours hardware does not have: a read
 * by anyone else (an INT 09h handler polls 0x64 too) consumes the window,
 * where real IBF is not read-to-clear; and the window never expires on its
 * own, so a guest that writes and comes back milliseconds later still sees IBF
 * up.  The measurement that motivated it was taken with DBG_CLASSES=IO
 * armed — the trace formatter sits in this very dispatch path and inflates the
 * gap between two accesses, so it was the instrument being measured, not the
 * model.  Verifying THIS window needs a channel outside that path (a counter
 * in the device, one summary line per N reads) — not a per-access trace.
 *
 * ★This gates VISIBILITY ONLY.  Writes still execute immediately, exactly as
 * before, so no guest that used to make progress can start spinning on a
 * command we now refuse to process. */
#define I8042_IBF_US_DEFAULT  10ULL
static UINT64 g_ibf_us = I8042_IBF_US_DEFAULT;
static UINT64 g_ibf_clear_tsc;         /* 0 = clear; else the TSC it lifts at */

static void i8042_ibf_set(void)
{
    if (g_ibf_us)
        g_ibf_clear_tsc = guest_now() + g_ibf_us * tsc_per_us;
}

static BOOLEAN i8042_ibf_busy(void)
{
    BOOLEAN busy = FALSE;
    if (g_ibf_clear_tsc) {
        if (guest_now() >= g_ibf_clear_tsc)
            g_ibf_clear_tsc = 0;
        else
            busy = TRUE;
    }
    return busy;
}

/* Thread-safe: the injection-side note (i8042_note_irq_inject, called on the
 * vcpu thread WITHOUT i8042_mtx) records here concurrently with the mtx-held
 * pump/read sites, so the slot index must be claimed atomically. */
static void i8r_rec(UINT8 type, UINT8 val, UINT8 a, UINT8 b)
{
    UINT32 idx = __atomic_fetch_add(&i8r_total, 1, __ATOMIC_RELAXED);
    i8r_ev_t *e = &i8r_ring[idx % I8R_N];
    e->t_us = (UINT32)(tsc_now() / tsc_per_us);
    e->type = type;
    e->val  = val;
    e->a    = a;
    e->b    = b;
}

/* One-shot auto-dump: armed via console `i8042 arm`, fires i8042_ring_dump()
 * the instant a mouse-channel desync signature appears (see i8042.h).  The
 * ring wraps in ~1 s of active movement, so a human can't manually dump AT
 * the unpredictable transition; arm before using the mouse and the ring is
 * captured automatically at the shift.  Disarmed after one fire so the heavy
 * dump neither floods nor re-perturbs. */
static BOOLEAN i8r_autodump_armed = FALSE;

/* Set by the injection-side note (vcpu thread, no mtx) when a mouse IRQ12 is
 * injected with no fresh aux byte in the OBF; consumed under i8042_mtx in
 * i8042_read_data (same vcpu thread) to run the heavy ring dump in a lock-safe
 * context — avoids taking i8042_mtx on the injection hot path (deadlock order). */
static int i8r_race_pending = 0;

/* Deferred-dump request.  Auto-dump triggers fire from WITHIN i8042_mtx
 * (create_mouse_packet / read_data / queue_push), and i8042_ring_dump()
 * re-acquires i8042_mtx for its snapshot — a self-deadlock on the non-
 * recursive mutex (and, even fixed, an 8k-line serial dump under the lock
 * freezes every other thread).  So triggers only SET this flag; the actual
 * dump runs from i8042_pacer_tick's lock-free prologue. */
static volatile int i8r_dump_req = 0;

void i8042_ring_arm(void)
{
    i8r_autodump_armed = TRUE;
    serial_print("[i8042-ring] auto-dump ARMED (fires on first aux desync)\n");
}

static void i8r_autodump(const char *why)
{
    if (!i8r_autodump_armed) return;
    i8r_autodump_armed = FALSE;
    serial_printf("[i8042-ring] AUTO-DUMP (trigger: %a)\n", why);
    /* Do NOT dump here — every caller holds i8042_mtx and i8042_ring_dump()
     * re-acquires it (self-deadlock on the non-recursive mutex).  Defer to the
     * pacer's lock-free prologue. */
    i8r_dump_req = 1;
}

/* ================================================================== */
/* Output buffer queue (scancode FIFO)                                 */
/* ================================================================== */

#define I8042_QUEUE_SIZE  32

typedef struct {
    UINT8  buf[I8042_QUEUE_SIZE];
    UINT8  head;
    UINT8  tail;
    UINT8  count;
    /* ★Provenance, one bit per slot: is buf[i] keyboard SCANCODE data?
     * Device/controller responses ride the same wire and the same queue (0xFA
     * ACK, 0xAA BAT-complete — which is also L Shift's break code, 0xAB 0x83
     * keyboard ID), so the guest-held ledger must not decode them.  Runtime only:
     * NOT serialized (I8042_SNAP_SIZE is sizeof the wire struct), and a restored
     * queue is deliberately left untagged — the ledger comes from the snapshot in
     * its own module, and an untagged byte can at worst cause one redundant
     * release, whereas a mis-tagged ACK would corrupt the ledger. */
    UINT32 sc_mask;
} i8042_queue_t;

/* Diagnostic ring: the i8042 state struct is defined below, so queue
 * identity (kbd outq vs mouse auxq) is resolved via this pointer, set
 * once in i8042_emu_init.  Every enqueue — including full-queue DROPS —
 * is recorded from this single site. */
static const void *i8r_auxq_ptr;

/* §pacer-lazy — 출력버퍼 페이서(1 ms = PS/2 와이어 클럭)의 «급함» 을 큐 상태에
 * 따라 뒤집는다.  등록 시점의 고정 lazy 로는 안 되는 이유가 실측으로 있다:
 *
 * P3b 가 이 셋을 lazy 로 표시했을 때의 논증은 「엣지를 만들면 그때 pic_spark_*
 * 가 스스로 vCPU 를 부르니 지연이 무의미하다」였다.  페이서에는 그 논증이
 * 자기순환이다 — **돌아야 비로소 엣지가 생긴다**(pump → raise_irq/irq12).
 * 그래서 큐에 바이트가 있어도 vCPU 가 딴 이유로 나올 때까지 클럭이 서고,
 * 실측(2026-08-17, Win95 설치 GUI): 한 마우스 패킷의 바이트 간격이 ~1 ms 가
 * 아니라 **11 / 43 ms**(합 ≈ 54 ms = PIT 18.2 Hz 주기).  게스트 드라이버의
 * 바이트간 리싱크에 걸려 패킷이 통째로 버려졌고 커서가 0 픽셀 움직였다.
 *
 * 그래서 「비어 있으면 lazy(P3b 의 이득 = 유휴 시 깨우기 0), 실을 것이 있으면
 * 급함」으로 만든다.  뒤집는 지점은 enqueue 셋과 pump 하나 — 전부 i8042 락
 * 안이므로 값이 일관된다. */
static int     g_pacer_timer  = -1;
static void    pacer_sync(void);

static void queue_push_tagged(i8042_queue_t *q, UINT8 val, BOOLEAN is_scancode)
{
    i8r_rec((q == i8r_auxq_ptr) ? I8R_AUXENQ : I8R_KBDENQ,
            val, q->count, q->count >= I8042_QUEUE_SIZE);
    if (q->count >= I8042_QUEUE_SIZE) {
        if (q == i8r_auxq_ptr) i8r_autodump("auxq overflow drop");
        return;  /* drop if full */
    }
    q->buf[q->tail] = val;
    if (is_scancode) q->sc_mask |=  (1u << q->tail);
    else             q->sc_mask &= ~(1u << q->tail);
    q->tail = (q->tail + 1) % I8042_QUEUE_SIZE;
    q->count++;
    pacer_sync();
}

/* Default: NOT scancode data.  Every ACK / self-test / ID byte goes through
 * here; only i8042_process_scancode and the resume-time release replay claim
 * the scancode tag. */
static void queue_push(i8042_queue_t *q, UINT8 val)
{
    queue_push_tagged(q, val, FALSE);
}



/* Insert at the HEAD — the byte jumps ahead of everything already queued.
 *
 * Only one caller has a right to this: the resume path replaying the releases
 * the saving host still owed the guest.  Those releases describe the machine's
 * state BEFORE anything else in the queue happened, so they must be consumed
 * first.  Appending them instead lets a key that was already sitting in the
 * queue — e.g. the ENTER that `keysnap` bakes in to make an interactive moment
 * reproducible — reach the guest while the phantom modifier is still held, so it
 * arrives as Ctrl+ENTER and the app discards it.  Measured 2026-08-12: the baked
 * ENTER was silently wasted exactly that way. */
static void queue_push_front_tagged(i8042_queue_t *q, UINT8 val, BOOLEAN is_scancode)
{
    i8r_rec((q == i8r_auxq_ptr) ? I8R_AUXENQ : I8R_KBDENQ,
            val, q->count, q->count >= I8042_QUEUE_SIZE);
    if (q->count >= I8042_QUEUE_SIZE)
        return;  /* drop if full — same policy as queue_push */
    q->head = (UINT8)((q->head + I8042_QUEUE_SIZE - 1) % I8042_QUEUE_SIZE);
    q->buf[q->head] = val;
    if (is_scancode) q->sc_mask |=  (1u << q->head);
    else             q->sc_mask &= ~(1u << q->head);
    q->count++;
    pacer_sync();
}

static BOOLEAN queue_pop(i8042_queue_t *q, UINT8 *val)
{
    if (q->count == 0)
        return FALSE;
    *val = q->buf[q->head];
    q->head = (q->head + 1) % I8042_QUEUE_SIZE;
    q->count--;
    pacer_sync();          /* 마지막 바이트가 빠지면 다시 lazy 로 */
    return TRUE;
}

/* ================================================================== */
/* Controller state                                                    */
/* ================================================================== */

typedef struct {
    /* Two-stage delivery (matches Bochs iodev/keyboard.cc).  The legacy
     * `outq` / `auxq` arrays now act as the keyboard/mouse *internal*
     * queues — bytes accumulated by device-side push paths (drain,
     * mouse packets, command responses) that have not yet been clocked
     * out onto the controller's serial line.  A periodic BSP timer
     * (i8042_pacer_tick, ~1 ms) moves one byte at a time from those
     * queues into the single-byte output staging slot below, raising
     * the corresponding IRQ on transfer.  Real PS/2 hardware paces
     * bytes by wire timing; we approximate with a periodic tick. */
    i8042_queue_t  outq;           /* Keyboard internal queue */
    i8042_queue_t  auxq;           /* Mouse aux internal queue */
    BOOLEAN        c_d;            /* Status bit 3 (C/D): last port write was
                                     * 0x64 (command, 1) vs 0x60 (data, 0). */
    UINT8          cmd_byte;       /* Controller command byte (read via 0x20)
                                    * bit 0: IRQ1 enable (keyboard)
                                    * bit 1: IRQ12 enable (mouse)
                                    * bit 4: kbd clock disable
                                    * bit 5: aux clock disable
                                    * bit 6: scancode translation */
    BOOLEAN        expecting_data; /* Next OUT 0x60 is data for a command */
    UINT8          pending_cmd;    /* Which command is awaiting data */
    BOOLEAN        outb_is_sc;     /* staged byte is keyboard SCANCODE data (ledger feed) */
    BOOLEAN        kbd_enabled;    /* Keyboard scan enabled */
    BOOLEAN        aux_enabled;    /* Mouse aux clock enabled */

    /* Scancode set the KEYBOARD DEVICE is in (0xF0).  A real AT keyboard
     * powers up in set 2 and the controller translates to set 1 when the
     * command byte's bit 6 is on — see kbc_translate() below. */
    UINT8          scan_set;       /* 1, 2 or 3 */

    /* Output staging — exactly what is visible at port 0x60 right now.
     *
     * outb  = output-buffer-full (status reg bit 0).  Cleared on read.
     * auxb  = staged byte is from aux channel (status reg bit 5).
     *
     * kbd_out_buf is preserved across reads — when outb=0 the next
     * port-0x60 read returns the last keyboard byte (stale-latching, as
     * Bochs does, see iodev/keyboard.cc:398).  This is what lets a
     * chained INT 09h handler (PoP1 → SeaBIOS handle_09) see the same
     * scancode the upstream handler just read, instead of stealing the
     * next pending byte from a shared queue.
     *
     * aux_out_buf is cleared on read (Bochs behavior, line 347). */
    BOOLEAN        outb;
    BOOLEAN        auxb;
    UINT8          kbd_out_buf;
    UINT8          aux_out_buf;

    /* Controller-response channel — separate from kbd/aux queues.
     *
     * Real i8042: responses to 0x64 commands (0xAA→0x55 self-test,
     * 0x20→cmd_byte, 0xAB→0x00 interface-test, 0xD0→output port, etc.)
     * come from the controller itself, not the keyboard device.  They
     * preempt any pending kbd scancodes in OBF.
     *
     * Without this channel, our flat outq lets stale kbd scancodes
     * (user mashing Ctrl+Alt during boot) appear at port 0x60 in front
     * of controller responses → SeaBIOS sees 0xB8 (Alt break) instead
     * of 0x55 → "i8042 self test failed (got b8 not 0x55)".
     *
     * No IRQ is raised on transfer to OBF — BIOS polls 0x64 status. */
    BOOLEAN        ctrl_response_pending;
    UINT8          ctrl_response_val;
    /* Output port (P2).  Only bits 1:0 are modelled — A20 gate and the CPU
     * INIT line; the rest are kept as written so a readback is self-consistent. */
    UINT8          p2;
    /* §kbc-scratch — 8042 내부 RAM.  AT KBC 는 명령 0x20-0x3F 로 32 바이트를
     * 읽고 0x60-0x7F 로 쓴다.  인덱스 0 은 커맨드 바이트인데 그건 위
     * cmd_byte 가 정본이라 여기서는 안 쓴다(1..31 만 산다).  BIOS 가 여기에
     * 뭔가 쟁여두는 경우가 있고, 우리는 그 명령들을 통째로 무시하고 있었다 —
     * 86Box 에 같은 모듈을 주면서 드러난 갭이다(그쪽은 mem[0x100] 을 든다). */
    UINT8   ram[32];
} i8042_state_t;

static i8042_state_t i8042;

/* §pacer-lazy 의 본체 (선언은 queue_push_tagged 위).  i8042 락 안에서만 불린다.
 * 「실을 것이 하나라도 있으면 급함」 — 페이서가 돌아야 그 바이트가 OBF 로 가고
 * 그때 비로소 IRQ 엣지가 선다. */
static void i8042_pacer_tick(void *arg, UINT64 sched);   /* §pacer-on-demand */

static void pacer_sync(void)
{
    BOOLEAN idle = (i8042.outq.count == 0) && (i8042.auxq.count == 0) &&
                   !i8042.ctrl_response_pending;

    /* §pacer-on-demand — 유휴면 **타이머를 아예 뗀다**.
     *
     * 페이서의 존재 이유는 큐에 실린 바이트를 1 ms 에 하나씩 OBF 로 밀어
     * 연쇄 INT 09h 를 실기처럼 만드는 것이다.  큐가 비어 있으면 틱이 할 일이
     * 없는데도 초당 1000회 vCPU 를 부른다 — 게스트 자원을 그냥 태운다.
     *
     * ★예전에 이걸 lazy 로만 낮추고 등록은 유지했다.  뗐더니 타이머 지각이
     * 크게 나빠져서(worst 8 → 69 ms) 되돌린 적이 있는데, 그때 이유를 몰랐다.
     * 이유는 이 틱이 **타이밍 스레드를 계속 runnable 하게 붙드는 스케줄링
     * 목발**이었다는 것이고, 목발이 필요했던 원인은 타이밍 스레드가 포화된
     * vCPU 와 같은 스케줄 계층에서 경쟁한 것이었다.  그건 `f4fdaaef`
     * (SCHED_FIFO) 로 직접 닫았다.  「이유를 설명 못 하는 코드를 성능 때문에
     * 유지」하는 상태를 끝낸다. */
    if (idle) {
        if (g_pacer_timer >= 0) {
            timer_unregister(g_pacer_timer);
            g_pacer_timer = -1;
        }
    } else {
        if (g_pacer_timer < 0) {
            g_pacer_timer = timer_register_bsp(i8042_pacer_tick, NULL, 1000);
            timer_set_lazy(g_pacer_timer, FALSE);       /* 실을 것이 있다 = 급함 */
        }
    }
}

/* ================================================================== */
/* KBC scancode translation (command byte bit 6)                       */
/*                                                                     */
/* The keyboard device speaks its selected scancode set; the CONTROLLER */
/* converts set 2 -> set 1 when bit 6 of the command byte is on.  Every */
/* byte on the keyboard channel goes through it, responses included —   */
/* which is the whole reason a real machine reports the keyboard ID as  */
/* AB 41 while the device itself sends AB 83 (nont_to_t[0x83] = 0x41,   */
/* nont_to_t[0xAB] = 0xAB).  We used to advertise bit 6 on (cmd_byte    */
/* 0x61) with no translator behind it and answered 0xF2 with a          */
/* hardcoded AB 83, i.e. the untranslated value while claiming to       */
/* translate.  Reference: 86Box kbc_at.c:240 kbc_translate(), applied   */
/* at :374 to channel 1 only (controller responses bypass it).          */
/* ================================================================== */

/* Non-translated (set 2) to translated (set 1) scan codes.
 * Verbatim from 86Box kbc_at.c:157.  ★Do not take the copy in
 * keyboard_at.c:5954 — that one lives under #ifdef
 * SCAN_CODE_TABLES_COMPARISON and is a test fixture, not the live path. */
static const UINT8 nont_to_t[256] = {
    0x00, 0x43, 0x41, 0x3f, 0x3d, 0x3b, 0x3c, 0x58,
    0x64, 0x44, 0x42, 0x40, 0x3e, 0x0f, 0x29, 0x59,
    0x65, 0x38, 0x2a, 0x70, 0x1d, 0x10, 0x02, 0x5a,
    0x66, 0x71, 0x2c, 0x1f, 0x1e, 0x11, 0x03, 0x5b,
    0x67, 0x2e, 0x2d, 0x20, 0x12, 0x05, 0x04, 0x5c,
    0x68, 0x39, 0x2f, 0x21, 0x14, 0x13, 0x06, 0x5d,
    0x69, 0x31, 0x30, 0x23, 0x22, 0x15, 0x07, 0x5e,
    0x6a, 0x72, 0x32, 0x24, 0x16, 0x08, 0x09, 0x5f,
    0x6b, 0x33, 0x25, 0x17, 0x18, 0x0b, 0x0a, 0x60,
    0x6c, 0x34, 0x35, 0x26, 0x27, 0x19, 0x0c, 0x61,
    0x6d, 0x73, 0x28, 0x74, 0x1a, 0x0d, 0x62, 0x6e,
    0x3a, 0x36, 0x1c, 0x1b, 0x75, 0x2b, 0x63, 0x76,
    0x55, 0x56, 0x77, 0x78, 0x79, 0x7a, 0x0e, 0x7b,
    0x7c, 0x4f, 0x7d, 0x4b, 0x47, 0x7e, 0x7f, 0x6f,
    0x52, 0x53, 0x50, 0x4c, 0x4d, 0x48, 0x01, 0x45,
    0x57, 0x4e, 0x51, 0x4a, 0x37, 0x49, 0x46, 0x54,
    0x80, 0x81, 0x82, 0x41, 0x54, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
    0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f,
    0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
    0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
    0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
    0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
    0xc8, 0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf,
    0xd0, 0xd1, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
    0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf,
    0xe0, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
    0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef,
    0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
    0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff
};

/* Push one KEYBOARD-CHANNEL byte, translating if the command byte says to.
 *
 * `sc_or` carries the set-2 break prefix (F0) across to the byte it applies
 * to.  It is a parameter rather than device state because every caller emits
 * a whole make/break in one go, so the F0 and the code it modifies never
 * straddle a snapshot — which is why the payload only grew by scan_set. */
static void kbd_wire_push(UINT8 val, BOOLEAN is_scancode, UINT8 *sc_or)
{
    if (i8042.cmd_byte & 0x40) {
        if (val == 0xF0) {           /* set-2 break prefix — swallowed, remembered */
            *sc_or = 0x80;
            return;
        }
        /* A translated make that already has bit 7 set would be read as a
         * break; real controllers drop it rather than emit a bogus release
         * (86Box kbc_at.c:256). */
        if (*sc_or == 0x80 && (nont_to_t[val] & 0x80)) {
            *sc_or = 0;
            return;
        }
        UINT8 out = (UINT8)(nont_to_t[val] | *sc_or);
        *sc_or = 0;
        queue_push_tagged(&i8042.outq, out, is_scancode);
        return;
    }
    queue_push_tagged(&i8042.outq, val, is_scancode);
}

/* Convenience for the device-response bytes (ACK, ID, BAT) — no break
 * prefix can occur in those, so the sc_or latch is local and discarded. */
static void kbd_wire_push1(UINT8 val)
{
    UINT8 sc_or = 0;
    kbd_wire_push(val, FALSE, &sc_or);
}

/* ================================================================== */
/* PS/2 Mouse device state (PS/2 standard)                             */
/*                                                                     */
/* The i8042 controller manages the mouse device internally, just      */
/* like real hardware.  Guest communicates via 0xD4 command.           */
/*                                                                     */
/* Reference: PS/2 Mouse Protocol (OSDev Wiki, Chapweske spec)        */
/* ================================================================== */

#define MOUSE_MODE_RESET  0
#define MOUSE_MODE_STREAM 1
#define MOUSE_MODE_REMOTE 2
#define MOUSE_MODE_WRAP   3

static struct {
    UINT8   sample_rate;      /* default 100 samples/sec */
    UINT8   resolution_cpmm;  /* default 4 counts/mm */
    UINT8   scaling;          /* 1=1:1, 2=2:1 */
    UINT8   mode;             /* RESET/STREAM/REMOTE/WRAP */
    UINT8   saved_mode;       /* mode before entering wrap mode */
    BOOLEAN enable;           /* data reporting enabled (0xF4) */
    UINT8   button_status;    /* bit0=L, bit1=R, bit2=M */
    INT16   delayed_dx;       /* accumulated X movement */
    INT16   delayed_dy;       /* accumulated Y movement */
    INT8    delayed_dz;       /* accumulated Z (wheel) */
    UINT8   im_hist[6];       /* last 6 bytes sent to the mouse — IntelliMouse detection (86Box last_data) */
    BOOLEAN im_mode;          /* IntelliMouse wheel mode active */
    UINT8   expecting_param;  /* command expecting parameter (0xE8/0xF3, else 0) */
} mouse_state;

static void mouse_enq(UINT8 data);
static void mlat_read(void);       /* §mouse-lat */
static BOOLEAN create_mouse_packet(BOOLEAN force_enq);
static void i8042_service_aux(void);
static void aux_retune(void);          /* §sample-rate — defined with the report clock */
static void i8042_mouse_command(UINT8 val);

/* ================================================================== */
/* Keyboard device: typematic repeat                                   */
/*                                                                     */
/* In real hardware, the keyboard itself (not the i8042 controller)    */
/* generates typematic repeats.  We emulate both in one module since   */
/* the guest only sees ports 0x60/0x64.                                */
/* ================================================================== */

/* Default: 500ms delay, ~10.9 cps (~92ms period) — AT power-on default */
#define DEFAULT_DELAY_MS   500
#define DEFAULT_RATE_MS    92

/*
 * 0xF3 rate byte → period lookup.
 * Period (ms) = base[A] << B, where A = bits[2:0], B = bits[4:3].
 * Base values approximate 1000 / (30.0 / (1 + A/8)) for AT keyboard.
 */
static const UINT8 typematic_base_ms[8] = {
    33, 37, 42, 46, 50, 54, 58, 63
};

/* 0xF3 rate byte → delay lookup.  Bits[6:5]: 0=250, 1=500, 2=750, 3=1000 */
static UINT64 g_tm_press_wall, g_tm_repeat_wall;   /* §turbo — 타이프매틱의 벽시계 도장 (raw TSC) */
static const UINT16 typematic_delay_ms[4] = {
    250, 500, 750, 1000
};

static struct {
    UINT16 last_make;      /* Last make code (E0-prefixed: 0x0100|code) */
    UINT32 delay_ms;       /* Initial delay before repeat starts */
    UINT32 rate_ms;        /* Interval between repeats */
    UINT64 press_tsc;      /* TSC when last key was pressed */
    UINT64 last_repeat_tsc;/* TSC of last repeat emission */
    /* (§turbo 의 벽시계 도장은 구조체 밖 — g_tm_*: 이 구조체는 스냅샷 대상일 수 있다) */
    BOOLEAN in_repeat;     /* Past initial delay, now repeating */
    BOOLEAN in_e0;         /* Parsing E0 prefix sequence */
} kbd_state;

static void typematic_emit(void);

/* ================================================================== */
/* IRQ helpers                                                         */
/* ================================================================== */

/* IRQ raise is now driven exclusively by i8042_pump_one when a byte is
 * actually clocked into the output staging slot — that's the moment a
 * real PS/2 controller asserts INT.  Push paths queue into the internal
 * FIFOs and don't touch the PIC. */
static void i8042_raise_irq(void)
{
    if ((i8042.cmd_byte & 0x01) && i8042.outb && !i8042.auxb) {
        gsi_spark(IRQ_KBD);
        devlog_rec(DEVLOG_KBD, KBDEV_SPARK, i8042.kbd_out_buf, i8042.cmd_byte);
    }
}

static void i8042_raise_irq12(void)
{
    if ((i8042.cmd_byte & 0x02) && i8042.outb && i8042.auxb)
        gsi_spark(IRQ_MOUSE);
}

/* Called from command.c try_irq_dispatch (vcpu/BSP thread, NO i8042_mtx) at the
 * instant a vector is injected into the guest.  For the mouse IRQ12, record the
 * OBF state into the ring timeline (interleaved with PUMP/READ60) so a dump
 * shows the inject-vs-byte ordering.  If IRQ12 is injected with no fresh aux
 * byte in the OBF (outb&&auxb false), the guest's IRQ12 ISR reads a stale or
 * wrong-channel byte and its 3-byte packet phase shifts — the transient
 * teleport / permanent distortion, which HV's async injection hits but the
 * serialized JIT/Bochs don't.  Unlocked reads are fine here: byte loads are
 * atomic on x86 and a slightly-stale snapshot is acceptable for a diagnostic;
 * i8r_rec claims its slot atomically; the heavy dump is deferred to read_data
 * (same thread, under mtx) via i8r_race_pending to avoid a lock-order deadlock. */
void i8042_note_irq_inject(UINT8 vec)
{
    if (pic_vector_to_irq(vec) != IRQ_MOUSE) return;
    UINT8 st = (UINT8)((i8042.outb ? 1 : 0) | (i8042.auxb ? 2 : 0));
    i8r_rec(I8R_IRQINJ, vec, st, i8042.auxq.count);
    if (!(i8042.outb && i8042.auxb))
        i8r_race_pending = 1;
}

/* Stage a controller-side response byte (separate from kbd/aux queues).
 * Caller must hold the i8042 lock.  Pump will surface this byte ahead
 * of any pending scancodes — see i8042_state_t::ctrl_response_pending. */
static void i8042_push_ctrl_response(UINT8 val)
{
    i8r_rec(I8R_CTRLRESP, val, i8042.ctrl_response_pending, i8042.ctrl_response_val);
    i8042.ctrl_response_pending = TRUE;
    i8042.ctrl_response_val     = val;
    pacer_sync();
}

/* Pump one byte from the internal queues to the output staging slot,
 * with priority: controller response → kbd outq → mouse auxq (Bochs
 * order for the last two).  Caller must hold the i8042 lock.  Returns
 * TRUE iff a byte was transferred — informational only; injection
 * happens in vcpu_run's pre-VMRUN try_irq_dispatch. */
static BOOLEAN i8042_pump_one(void)
{
    if (i8042.outb) return FALSE;        /* slot still occupied */

    /* Controller responses preempt kbd data — matches real HW where the
     * controller's command-response path is independent of the keyboard
     * device's scancode stream.  No IRQ — BIOS polls 0x64 status. */
    if (i8042.ctrl_response_pending) {
        i8r_rec(I8R_PUMP, i8042.ctrl_response_val, 0, 0);
        /* §ibf — a controller RESPONSE means the firmware has already fetched
         * the command byte, so IBF is down by definition.  Real HW never shows
         * OBF and IBF up for the same transaction; only this path can, because
         * only this path answers a write we are still holding the window open
         * for.  Keyboard/aux bytes below are unrelated to IB and must NOT
         * clear it. */
        g_ibf_clear_tsc              = 0;
        i8042.kbd_out_buf            = i8042.ctrl_response_val;
        i8042.outb_is_sc             = FALSE;
        i8042.outb                   = TRUE;
        i8042.auxb                   = FALSE;
        i8042.ctrl_response_pending  = FALSE;
        return TRUE;
    }

    /* ★The interface-disable bits (0xAD/0xA7, command byte b4/b5) gate the
     * CONTROLLER→OBF clock, not merely device→controller submission.  Real HW
     * pulls the keyboard clock line low: while the interface is disabled NO new
     * byte can appear at port 0x60.  That guarantee is what makes the standard
     * INT 09h idiom safe —
     *
     *     read 0x60 → 0xAD (disable) → read 0x60 again → 0xAE (enable)
     *
     * the handler's two reads are guaranteed to return the SAME byte.
     *
     * This used to clock regardless ("a controller-layer job"), so a multi-byte
     * batch — the host's pending-key-release replay, on every UI return and on
     * every snapshot load — landed its SECOND byte
     * inside that window and the handler's re-read returned a DIFFERENT
     * scancode.  Measured 2026-08-12 in /I8042.BIN, live, no snapshot involved:
     *
     *     READ60 9d      handler's 1st read  (L Ctrl break)
     *     CMD64  ad      keyboard disabled
     *     PUMP   b8      ← same µs: L Alt break clocked in anyway
     *     READ60 b8      handler's 2nd read — 9d was due here
     *
     * Net effect: the FIRST byte of every injected batch was swallowed, so the
     * guest kept believing Ctrl was held and read Enter as Ctrl+Enter (INT 09h
     * turns its ASCII 0x0D into 0x0A) — the "resumed guest ignores Enter" bug,
     * on the live UI path and the snapshot path alike.  A real key tap always
     * worked because human keystrokes are ~40-100 ms apart and never collide.
     * Mirrors Bochs keyboard.cc periodic(), which gates on kbd_clock_enabled /
     * aux_clock_enabled.
     *
     * ★Gate on the COMMAND-BYTE bit, not i8042.kbd_enabled: that flag also
     * carries the device-side "scanning disabled" (0xF5), and 0xF5's own 0xFA
     * ACK is queued here — gating on it would strand the ACK and hang any guest
     * that waits for it. */
    UINT8 val;
    /* ★Both gates below describe the free-running SCANCODE stream, and only
     * that.  A device COMMAND response (0xFF reset's FA+AA, 0xF2's ID, an echo)
     * is a controller-mediated transaction: the reference hands it back through
     * kbc_delay_to_ob() the moment the device answers, regardless of the
     * interface-disable bit and with no wire-frame gap behind the previous
     * byte.  Same argument that already makes the aux path below ungated
     * (333017a6) — 0xD4 is mediated too.
     *
     * Measured 2026-08-12, cold boot of the real Award ROM, both axes:
     *
     *   oracle   FA AA        (BAT lands right behind the ACK, before the BIOS
     *                          moves on to the mouse)
     *   ours     FA … 65 AA   (BAT held 870 µs behind the ACK, then behind the
     *                          BIOS's own 0xAD, so it surfaced several
     *                          controller commands late)
     *
     * The BIOS reacted to that late byte with an extra 0xAD/0xAE wait cycle and
     * then declared "Keyboard error or no keyboard present".
     *
     * The queue already carries the distinction per byte — queue_push() tags
     * command responses as not-scancode, scancodes go through the tagged
     * variant — so the gate can ask instead of guessing. */
    BOOLEAN head_is_sc = (i8042.outq.count > 0) &&
                         ((i8042.outq.sc_mask >> i8042.outq.head) & 1);
    if (i8042.outq.count > 0 &&
        (!head_is_sc || (!(i8042.cmd_byte & 0x10) && ps2_wire_ready()))) {
        i8042.outb_is_sc = head_is_sc;
        (void)queue_pop(&i8042.outq, &val);
        if (head_is_sc) { g_last_pumped_sc = val; if (g_relgap_left) g_relgap_left--; }   /* §relgap */
        i8r_rec(I8R_PUMP, val, 1, 0);
        i8042.kbd_out_buf = val;
        i8042.outb        = TRUE;
        i8042.auxb        = FALSE;
        i8042_raise_irq();
        return TRUE;
    }
    /* ★NO aux gate here — deliberately asymmetric with the keyboard side above.
     *
     * The 0xA7 "disable aux" bit was gated here too, purely for symmetry and
     * without a measurement.  It deadlocks BIOS mouse init: the AMI POST writes
     * command byte 0x65 (b5 set = aux disabled) and THEN issues 0xD4 + 0xFF to
     * reset the mouse, which correctly answers FA AA 00 — and the gate held all
     * three in auxq forever while the BIOS spun on `in al,0x64 / test al,1`
     * waiting for OBF.  Measured 2026-08-12 (f000:cb30 spin, auxq holding the
     * ACK).  0xD4 is a controller-MEDIATED transaction: the controller forwards
     * the byte and hands the device's answer back regardless of the free-running
     * clock enable, which is what that bit actually gates.  The keyboard-side
     * gate above stays — that one is measured, and it models 0xAD, which really
     * does stop the interface for the whole INT 09h critical section. */
    if (i8042.auxq.count > 0 && queue_pop(&i8042.auxq, &val)) {
        i8r_rec(I8R_PUMP, val, 2, 0);
        i8042.aux_out_buf = val;
        i8042.outb        = TRUE;
        i8042.auxb        = TRUE;
        i8042_raise_irq12();
        return TRUE;
    }
    return FALSE;
}

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

void i8042_emu_init(void)
{
    /* Controller state */
    i8042.outq.head      = 0;
    i8042.outq.tail      = 0;
    i8042.outq.count     = 0;
    i8042.auxq.head      = 0;
    i8042.auxq.tail      = 0;
    i8042.auxq.count     = 0;
    /* Cold-boot controller command byte.  bit0 kbd IRQ enable, bit5 aux clock
     * disable(=PS/2 mouse clock on for us), bit6 translation on — but NOT bit2
     * (SYSF).  A real KBC powers up with the system flag CLEAR; the BIOS sets it
     * by writing the command byte after its self-test, and a period BIOS reads
     * the status at POST entry to tell cold boot from warm.  We used to seed
     * 0x65 (SYSF set), i.e. every boot looked warm. */
    i8042.c_d            = TRUE;   /* see i8042_read_status bit 3 */
    i8042.cmd_byte       = 0x61;
    /* A real AT/PS2 keyboard powers up in scancode set 2; the command byte
     * above turns on the controller's set2->set1 translation, so the guest
     * still sees set 1.  The two together are what make the keyboard report
     * ID AB 41 instead of the device's own AB 83. */
    i8042.scan_set       = 2;
    /* Output port power-on value.  86Box resets P2 to 0xCD: bit 0 set (CPU not
     * held in reset) and bit 1 CLEAR — the A20 gate starts CLOSED on real
     * hardware and firmware opens it during POST.  a20_reset() puts the shared
     * gate state back in step with that. */
    i8042.p2             = 0xCD;
    a20_reset();
    i8042.expecting_data = FALSE;
    i8042.pending_cmd    = 0;
    i8042.kbd_enabled    = TRUE;
    i8042.aux_enabled    = TRUE;
    i8042.outb                  = FALSE;
    i8042.auxb                  = FALSE;
    i8042.kbd_out_buf           = 0;
    i8042.aux_out_buf           = 0;
    i8042.ctrl_response_pending = FALSE;
    i8042.ctrl_response_val     = 0;

    /* Keyboard typematic state */
    kbd_state.last_make      = 0;
    kbd_state.delay_ms       = DEFAULT_DELAY_MS;
    kbd_state.rate_ms        = DEFAULT_RATE_MS;
    kbd_state.press_tsc      = 0;
    kbd_state.last_repeat_tsc = 0;
    kbd_state.in_repeat      = FALSE;
    kbd_state.in_e0          = FALSE;

    /* PS/2 mouse device — defaults per PS/2 standard */
    mouse_state.sample_rate     = 100;
    mouse_state.resolution_cpmm = 4; mouse_dev_set_guest_cpmm(mouse_state.resolution_cpmm);
    mouse_state.scaling         = 1;
    mouse_state.mode            = MOUSE_MODE_RESET;
    mouse_state.saved_mode      = MOUSE_MODE_STREAM;
    mouse_state.enable          = FALSE;
    mouse_state.button_status   = 0;
    mouse_state.delayed_dx      = 0;
    mouse_state.delayed_dy      = 0;
    mouse_state.delayed_dz      = 0;
    __builtin_memset(mouse_state.im_hist, 0, sizeof mouse_state.im_hist);
    mouse_state.im_mode         = FALSE;
    mouse_state.expecting_param = 0;

    i8r_auxq_ptr = &i8042.auxq;   /* diagnostic ring queue identity */

    snapshot_register(&i8042_snap_ops);
}

/* ================================================================== */
/* Port handlers                                                       */
/* ================================================================== */

static UINT8 i8042_read_status(void)
{
    UINT8 status = 0;
    /* bit 0: OBF — a byte is staged at port 0x60 (clears on read). */
    if (i8042.outb)
        status |= 0x01;
    /* bit 1: IBF — the byte the guest just wrote has not been fetched yet.  §ibf */
    if (i8042_ibf_busy())
        status |= 0x02;
    /* bit 2: SYSF — mirrors the controller command byte's bit 2, which is what
     * the architecture says: the KBC copies CCB[2] into the status register, so
     * a guest that writes the command byte with the flag clear must then READ it
     * clear.  This used to be hardcoded set, which made SYSF unwritable and hid
     * the cold-boot state entirely (see the reset default below). */
    if (i8042.cmd_byte & 0x04)
        status |= 0x04;
    /* bit 3: C/D — set when the last port write went to 0x64 (a command),
     * clear when it went to 0x60 (data).  Reset value is 1 on both independent
     * lineages we checked (Bochs kbd_controller.c_d = 1, QEMU
     * KBD_STAT_CMD in its reset status), and we did not model it at all — so a
     * guest asking "was that a command or data?" always read 0. */
    if (i8042.c_d)
        status |= 0x08;
    /* bit 4: INH — keyboard not inhibited.  On the AT 8042 this reflects the
     * keyboard-lock input (P1 bit 7); we model no lock, so it reads 1 always.
     * It was missing, so every status read said "keyboard locked". */
    status |= 0x10;
    /* ★bits 7:5 stay clear at power-on, and that is a DECISION, not an omission.
     * Measured 2026-08-12 on a real-Award cold POST: the very first status read
     * of the boot is ours 0x18 against the oracle's 0xF0, and the oracle keeps
     * that upper nibble all POST long (0xFA = 0xF0|IBF|CD after a command).
     * 0xE0 there is PARITY | RTIMEOUT | TTIMEOUT — a controller announcing a
     * parity error and both line timeouts before anything has been sent.
     *
     * Nothing in the reference's KBC sets those three bits on purpose: they
     * have #defines and no writer (kbc_at.c), and the only paths that can put
     * 0xF0 in the upper nibble are commands 0xC1/0xC2, which copy P1 (0xFF at
     * reset) into it — and the guest never issues either.  So it is an
     * init-time artifact of that axis, not silicon, and the BIOS does not care:
     * it tests OBF/IBF here and POST completes on both axes.
     *
     * We follow the datasheet instead, with two independent lineages agreeing
     * (Bochs, QEMU) — see the C/D note above, which is the same story with the
     * opposite sign: there the reference reads 0 and we read 1. */
    /* bit 5: AUXB — staged byte came from aux channel. */
    if (i8042.outb && i8042.auxb)
        status |= 0x20;
    return status;
}

/* ★Draining the output buffer DEASSERTS the controller's INT line, and the PIC
 * has to be told — otherwise the latch outlives the condition that made it.
 *
 * We only ever sparked the line (pic_spark_irq) and never revoked it, and
 * pic.h says what that costs: for an edge line "IRR stays set until serviced".
 * Serviced is the catch — while the guest has IRQ1 masked at the PIC it never
 * will be, so the latch sits in the IRR forever and any guest that reads the
 * IRR to ask "is there still keyboard input pending?" is told yes for good.
 *
 * Measured 2026-08-17, win95-predetect-trio64, Win95 Setup "시스템 분석", both
 * axes resumed from one snapshot.  The driver masks IRQ1 (out 21,BA), does the
 * F2 Read-ID exchange, then asks the PIC:
 *
 *     15B: outb(20, 0A)      ; OCW3 = read IRR
 *     169: in b(20)   ours -> 02   oracle -> 00
 *
 * On 00 the oracle unmasked (out 21,B8) and moved on — four reads of 0x60 for
 * the whole exchange.  On 02 we entered the drain loop at 16F/175/17A and spun
 * 196,570 times reading a stale 0x41 against a status of 0x14 (OBF clear).
 * The reference clears it exactly here: kbc_at.c kbc_at_port_1_read() calls
 * picintclevel() on the 0x60 read, this machine (p65up5_cpknd) having no
 * MACHINE_PS2_KBC flag and so running the AT model where IRQ1 is tied to OBF.
 *
 * gsi_revoke() is the same revoke ATA already uses (pic.h §revoke):
 * it drops IRR and the line level but leaves ISR alone, so an interrupt already
 * granted to the guest still completes.  The pacer re-sparks when it clocks the
 * next byte into the buffer, which is what the real line does too. */
static UINT8 i8042_read_data(void)
{
    UINT8 val;
    const char *src;

    if (i8042.outb && i8042.auxb) {
        val = i8042.aux_out_buf;
        i8042.aux_out_buf = 0;             /* Bochs: aux buf cleared */
        i8042.outb        = FALSE;
        i8042.auxb        = FALSE;
        g_obf_free_tsc    = guest_now();     /* §ps2-wire */
        gsi_revoke(IRQ_MOUSE);  /* OBF drained → INT deasserts */
        mlat_read();                       /* §mouse-lat */
        src = "aux";
    } else if (i8042.outb) {
        val = i8042.kbd_out_buf;
        /* kbd_out_buf NOT cleared — stale-latching.  A chained INT 09h
         * handler that re-reads port 0x60 sees the same byte the
         * upstream handler took (matches Bochs iodev/keyboard.cc:398). */
        i8042.outb = FALSE;
        i8042.auxb = FALSE;
        g_obf_free_tsc = guest_now();        /* §ps2-wire */
        gsi_revoke(IRQ_KBD);    /* OBF drained → INT deasserts */
        /* ★The guest has now CONSUMED this byte — the one moment at which its
         * belief about held keys actually changes.  Feed the ledger, but only for
         * bytes the controller tagged as scancode data (see i8042_queue_t). */
        if (i8042.outb_is_sc)
            kbd_dev_note_guest_scancode(val);
        i8042.outb_is_sc = FALSE;
        src = "kbd";
    } else {
        /* OBF=0: stale read returns the last kbd byte presented.  The
         * pacer will fire IRQ again when it transfers the next pending
         * byte from the internal queue. */
        val = i8042.kbd_out_buf;
        src = "stale";
    }

    i8r_rec(I8R_READ60, val,
            (src[0] == 'a') ? 1 : (src[0] == 's') ? 2 : 0, 0);
    /* Phase-desync auto-dump: a stale read (guest took a phantom byte) or a
     * kbd byte consumed while mouse bytes are still queued (channel misroute)
     * shifts the guest's PS/2 packet phase.  Guarded on auxq pending so
     * boot-time OBF-empty polling (no mouse data) never trips the one-shot. */
    if (i8042.auxq.count > 0 && (src[0] == 's' || src[0] == 'k'))
        i8r_autodump(src[0] == 's' ? "stale read w/ aux queued"
                                   : "kbd read w/ aux queued (misroute?)");
    /* Deferred from the injection path (i8042_note_irq_inject): a mouse IRQ12
     * was injected with no fresh aux byte in the OBF — dump here under mtx. */
    if (i8r_race_pending) {
        i8r_race_pending = 0;
        i8r_autodump("IRQ12 inject race (no aux byte in OBF at inject)");
    }
    devlog_rec(DEVLOG_KBD, KBDEV_READ60, val,
               (src[0] == 'a') ? 1u : (src[0] == 's') ? 2u : 0u);
    debug_printf(DBG_CLS_I8042, "read port=0x60 val=%x (%s)\n",
                 (UINT64)val, src);
    return val;
}

static void i8042_write_cmd(UINT8 val)
{
    i8r_rec(I8R_CMD64, val, i8042.expecting_data, i8042.pending_cmd);
    debug_printf(DBG_CLS_I8042, "cmd port=0x64 val=%x\n", (UINT64)val);

    /* Commands 0xF0..0xFF pulse bits 3:0 of the output port P2 low
     * (low nibble acts as a bitmask: 0 = pulse, 1 = leave alone).
     * The only line that matters for us is bit 0, which on real HW
     * drives the CPU's INIT/CPURST input — *not* chipset RESET#.
     * The bus, PCI devices, DRAM and BIOS shadow RAM all keep their
     * state; only the CPU restarts at the reset vector.  This is the
     * AT-era warm-boot path (BDA 0x40:0x72 = 0x1234 → BIOS POST sees
     * "warm" and skips memory test → INT 19h).  This covers 0xFE
     * (low nibble = 1110) and any other "pulse-0 included" variant.
     * QEMU pckbd.c and Bochs keyboard.cc both escalate to a full
     * system reset, but that contradicts the PIIX3/8042 datasheet —
     * we follow the datasheet (SOFT) per real-HW fidelity.  SeaBIOS's
     * tryReboot() falls through to qemu_reboot/0xCF9 when its warm
     * path can't make progress, so the end-user behavior of a
     * SeaBIOS-initiated 0xFE is still a chipset reset; only the
     * chipset-layer semantics differ. */
    if ((val & 0xF0) == 0xF0) {
        if (!(val & 0x01)) {
            serial_printf("[RESET SRC] i8042 0x64 ← %x (pulse P2 → CPU INIT)\n",
                          (UINT64)val);
            vm_request_reset(VM_RESET_SOFT);
        }
        return;
    }

    switch (val) {
    case 0x20:  /* Read command byte */
        i8042_push_ctrl_response(i8042.cmd_byte);
        break;
    case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27:
    case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0x2E:
    case 0x2F: case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35:
    case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C:
    case 0x3D: case 0x3E: case 0x3F:
        /* §kbc-scratch — read internal RAM byte (val & 0x1F). */
        i8042_push_ctrl_response(i8042.ram[val & 0x1F]);
        break;
    case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
    case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x6E:
    case 0x6F: case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
    case 0x76: case 0x77: case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C:
    case 0x7D: case 0x7E: case 0x7F:
        /* §kbc-scratch — next OUT 0x60 writes internal RAM byte (val & 0x1F). */
        i8042.expecting_data = TRUE;
        i8042.pending_cmd    = val;
        break;
    case 0x60:  /* Write command byte — next OUT 0x60 is the data */
        i8042.expecting_data = TRUE;
        i8042.pending_cmd = 0x60;
        break;
    case 0xAD:  /* Disable keyboard */
        i8042.kbd_enabled = FALSE;
        i8042.cmd_byte |= 0x10;  /* bit 4: kbd disabled */
        break;
    case 0xAE:  /* Enable keyboard */
        i8042.kbd_enabled = TRUE;
        i8042.cmd_byte &= ~0x10;
        break;
    case 0xA7:  /* Disable auxiliary (mouse) clock */
        i8042.aux_enabled = FALSE;
        i8042.cmd_byte |= 0x20;   /* bit 5: aux disabled */
        break;
    case 0xA8:  /* Enable auxiliary (mouse) clock */
        i8042.aux_enabled = TRUE;
        i8042.cmd_byte &= ~0x20;
        break;
    case 0xA9:  /* Auxiliary port test → return 0x00 (OK) */
        i8042_push_ctrl_response(0x00);
        break;
    case 0xAA:  /* Controller self-test → return 0x55 (OK) */
        i8042_push_ctrl_response(0x55);
        break;
    case 0xAB:  /* Keyboard interface test → return 0x00 (OK) */
        i8042_push_ctrl_response(0x00);
        break;
    case 0xC0:  /* Read input port (P1) */
        /* P1 is the controller's board-strapping port.  Two of its bits gate
         * POST outright, which is why omitting this command hung a real Award
         * BIOS in an endless 0x64 poll (it waits for OBF that never arrives):
         *   bit 5 = manufacturing jumper — 0 means "installed", and the BIOS
         *           then enters its factory-test loop and never boots.  1.
         *   bit 6 = primary display type, 0 = color / 1 = MDA.  We always
         *           present a color adapter (VGA/Cirrus/S3), so 0.
         * The rest are the classic AT strappings: bit 7 keyboard-not-inhibited,
         * bit 4 planar RAM size, bit 3 board-specific, bit 2 keyboard power OK.
         * Bits 1/0 are the live AUX/KBD data lines.  ★They are NOT idle-high
         * constants, and the sentence that used to stand here — "86Box supplies
         * the two data-in bits, i.e. the same value" — was wrong.  The
         * reference advances them on EVERY read (machine_table.c
         * machine_get_p1):
         *
         *     low_bits   = ((machine_p1 >> 8) + 1) & 0x03;   // 2-bit counter
         *     ret       |= ((machine_p1 >> 8) & 0xff);       // current value
         *     machine_p1 = ... | (low_bits << 8);            // store advanced
         *
         * i.e. bits 1:0 cycle 00→01→10→11→00 across successive P1 reads, which
         * is how a serial data line that is being clocked looks to a CPU
         * sampling it asynchronously.  With p65up5_cpknd's strapping
         * (kbc_p1 = 0x00000cf0) that makes the port read 0xBC|counter.
         *
         * ★This is not cosmetic — it is a POST gate.  The Award ROM samples P1
         * repeatedly right after the keyboard reset and treats a line that
         * never moves as no keyboard attached.  Measured 2026-08-12, cold boot,
         * both axes on experiments/ini/win95/install-kor-realbios.ini:
         *
         *     ours    C0 → BF BF BF BF        → "Keyboard error or no keyboard
         *                                        present" and POST stops
         *     oracle  C0 → BC BD BE BF ...    → POST completes
         *
         * The keyboard reset itself was fine on both axes (FA then AA read back
         * in the same order); the divergence is only here.
         *
         * The phase lives in a file static rather than in the snapshot payload
         * on purpose: every phase is equally legal on real silicon (it is a
         * free-running line, not a register the guest can set), so a resumed or
         * cross-loaded machine starting at a different phase is authentic, not
         * drift.  The reference keeps it the same way — in a machine global,
         * outside the KBC device state it snapshots. */
        {
            static UINT8 p1_data_phase;   /* bits 1:0 — see above */
            i8042_push_ctrl_response((UINT8)(0xBC | (p1_data_phase & 0x03)));
            p1_data_phase = (UINT8)((p1_data_phase + 1) & 0x03);
        }
        break;
    case 0xD0:  /* Read output port (P2) */
        /* Was a hardcoded 0x02 ("A20 on").  A guest that drives A20 through
         * this port reads it back to confirm the write took — HIMEM.SYS does
         * exactly that, and a constant made its "close the gate" step look
         * like a no-op, so it refused to install ("Unable to control A20
         * line").  Report the live bit. */
        i8042_push_ctrl_response((UINT8)((i8042.p2 & ~0x02u) |
                                         (a20_kbc_bit() ? 0x02u : 0x00u)));
        break;
    case 0xD1:  /* Write output port — next OUT 0x60 is the data */
        i8042.expecting_data = TRUE;
        i8042.pending_cmd = 0xD1;
        break;
    case 0xD2:  /* Write keyboard output buffer — next OUT 0x60 queued as kbd */
        i8042.expecting_data = TRUE;
        i8042.pending_cmd = 0xD2;
        break;
    case 0xD3:  /* Write to mouse output buffer — next OUT 0x60 queued as aux */
        i8042.expecting_data = TRUE;
        i8042.pending_cmd = 0xD3;
        break;
    case 0xD4:  /* Write to mouse device — next OUT 0x60 sent to mouse */
        i8042.expecting_data = TRUE;
        i8042.pending_cmd = 0xD4;
        break;
    case 0xDD:  /* Disable A20 (AMIKey-style single-byte command) */
    case 0xDF:  /* Enable A20  */
        /* Same output-port bit as 0xD1, reached without the data byte —
         * 86Box routes both through write_p2 with (p2 & 0xFD) | (cmd & 0x02),
         * i.e. the command byte's own bit 1 IS the new A20 level. */
        i8042.p2 = (UINT8)((i8042.p2 & ~0x02u) | (val & 0x02u));
        a20_set_kbc((val & 0x02) != 0);
        break;
    default:
        break;
    }
    /* Command responses (BAT 0x55, interface-test 0x00, cmd-byte read,
     * etc.) must surface at port 0x60 by the time BIOS polls — its
     * i8042_wait_read loop has a fairly small effective timeout in
     * early POST.  Pump synchronously here so the response is visible
     * on the very next status read.  Scancode delivery (drain /
     * typematic) intentionally stays pacer-driven for chained-INT 09h
     * correctness. */
    i8042_pump_one();
}

static void i8042_apply_typematic_byte(UINT8 val)
{
    UINT8 A = val & 0x07;
    UINT8 B = (val >> 3) & 0x03;
    UINT8 D = (val >> 5) & 0x03;

    kbd_state.rate_ms  = (UINT32)typematic_base_ms[A] << B;
    kbd_state.delay_ms = typematic_delay_ms[D];
}

static void i8042_write_data(UINT8 val)
{
    i8r_rec(I8R_DATA60, val, i8042.expecting_data, i8042.pending_cmd);
    if (i8042.expecting_data) {
        debug_printf(DBG_CLS_I8042, "data port=0x60 val=%x (param for cmd=%x)\n",
                     (UINT64)val, (UINT64)i8042.pending_cmd);
        i8042.expecting_data = FALSE;
        /* §kbc-scratch — 0x61-0x7F 은 내부 RAM 쓰기(커맨드 바이트는 0x60). */
        if (i8042.pending_cmd >= 0x61 && i8042.pending_cmd <= 0x7F) {
            i8042.ram[i8042.pending_cmd & 0x1F] = val;
            return;
        }
        switch (i8042.pending_cmd) {
        case 0x60:  /* Write command byte */
            i8042.cmd_byte = val;
            i8042.kbd_enabled = !(val & 0x10);
            i8042.aux_enabled = !(val & 0x20);
            /* Re-raise for a byte already STAGED in the output buffer —
             * enabling the int with OBF full must fire it.  Predicate
             * is outb/auxb (staging), NOT the internal queues — matches
             * Bochs keyboard.cc:463.  This is the self-recovery path
             * when a guest abandons an unread aux byte in OBF (e.g. a
             * timed-out command ACK): restoring the ctr re-fires IRQ12,
             * the ISR reads 0x60, the pipe unplugs.  Queue-only data
             * needs no action here — the pacer raises on transfer. */
            if ((val & 0x02) && i8042.outb && i8042.auxb)
                i8042_raise_irq12();
            else if ((val & 0x01) && i8042.outb && !i8042.auxb)
                i8042_raise_irq();
            break;
        case 0xD1:
            /* Write output port (P2).  Bit 0 drives the CPU INIT/CPURST
             * input — *not* chipset RESET#; same semantics as the 0xF0
             * pulse path above (see comment there).  Bit 1 is the A20 gate.
             * Other bits (IRQ1/IRQ12 enables, KBD/MOUSE data+clock) are not
             * modelled — guests that care drive them via 0x64 commands
             * 0xAD/0xAE/0xA7/0xA8 instead. */
            i8042.p2 = (UINT8)((i8042.p2 & ~0x03u) | (val & 0x03u));
            a20_set_kbc((val & 0x02) != 0);
            if (!(val & 0x01)) {
                serial_printf("[RESET SRC] i8042 0xD1 outport ← %x (CPU INIT)\n",
                              (UINT64)val);
                vm_request_reset(VM_RESET_SOFT);
            }
            break;
        /* §d2d3-pump — D2/D3 are controller-mediated like a command response: the reference hands the byte to
         * the output buffer through kbc_delay_to_ob() at its next 100 µs poll (86Box kbc_at.c 0xd2/0xd3).  This
         * branch returns before the write path's synchronous pump, so the byte used to wait for the next
         * periodic pump — the mouse sample timer, milliseconds — and a guest that writes D3 then waits briefly
         * for IRQ12 saw it one injection late (input/auxmouse.ini phase B/C, failing since before 11-29).  Pump here;
         * an occupied output buffer keeps it queued as before. */
        case 0xD2:  /* Write keyboard output buffer — queue as kbd → IRQ1 */
            queue_push(&i8042.outq, val);
            i8042_pump_one();
            break;
        case 0xD3:  /* Write to mouse output buffer — queue as aux data → IRQ12 */
            mouse_enq(val);
            i8042_pump_one();
            break;
        case 0xD4:  /* Write to mouse device — forward to PS/2 mouse */
            i8042_mouse_command(val);
            break;
        case 0xED:  /* LED byte */
            kbd_wire_push1(0xFA);  /* ACK */
            i8042_raise_irq();
            break;
        case 0xF0:  /* Scancode set number */
            kbd_wire_push1(0xFA);  /* ACK */
            /* 0 = report the current set, 1/2/3 = select it.  Anything else
             * is left alone (a real keyboard just ACKs).  The reported byte
             * rides the keyboard channel, so with translation on it goes
             * through the table like any other device byte. */
            if (val == 0)
                kbd_wire_push1(i8042.scan_set);
            else if (val >= 1 && val <= 3)
                i8042.scan_set = val;
            i8042_raise_irq();
            break;
        case 0xF3:  /* Typematic rate/delay byte */
            i8042_apply_typematic_byte(val);
            kbd_wire_push1(0xFA);  /* ACK */
            i8042_raise_irq();
            break;
        default:
            break;
        }
        return;
    }

    /* Keyboard commands (forwarded to keyboard device) */
    debug_printf(DBG_CLS_I8042, "data port=0x60 val=%x (kbd_cmd)\n", (UINT64)val);
    switch (val) {
    case 0xED:  /* Set LEDs — respond ACK, wait for LED byte */
        kbd_wire_push1(0xFA);  /* ACK */
        i8042_raise_irq();
        i8042.expecting_data = TRUE;
        i8042.pending_cmd = 0xED;
        break;
    case 0xF0:  /* Set scancode set — ACK, wait for set number */
        kbd_wire_push1(0xFA);
        i8042_raise_irq();
        i8042.expecting_data = TRUE;
        i8042.pending_cmd = 0xF0;
        break;
    case 0xF2:  /* Identify keyboard → ACK + AT keyboard ID */
        kbd_wire_push1(0xFA);
        kbd_wire_push1(0xAB);
        kbd_wire_push1(0x83);
        i8042_raise_irq();
        break;
    case 0xF3:  /* Set typematic rate — ACK, wait for rate byte */
        kbd_wire_push1(0xFA);
        i8042_raise_irq();
        i8042.expecting_data = TRUE;
        i8042.pending_cmd = 0xF3;
        break;
    case 0xF4:  /* Enable scanning */
        i8042.kbd_enabled = TRUE;
        kbd_wire_push1(0xFA);
        i8042_raise_irq();
        break;
    case 0xF5:  /* Disable scanning */
        i8042.kbd_enabled = FALSE;
        kbd_wire_push1(0xFA);
        i8042_raise_irq();
        kbd_state.last_make = 0;  /* Stop typematic */
        break;
    case 0xF6:  /* Set defaults */
        kbd_state.delay_ms = DEFAULT_DELAY_MS;
        kbd_state.rate_ms  = DEFAULT_RATE_MS;
        kbd_state.last_make = 0;
        kbd_wire_push1(0xFA);
        i8042_raise_irq();
        break;
    case 0xFF:  /* Reset keyboard → ACK + self-test pass (0xAA) */
        kbd_wire_push1(0xFA);
        kbd_wire_push1(0xAA);
        i8042_raise_irq();
        i8042.kbd_enabled = TRUE;
        kbd_state.delay_ms = DEFAULT_DELAY_MS;
        kbd_state.rate_ms  = DEFAULT_RATE_MS;
        kbd_state.last_make = 0;
        break;
    case 0xEE:  /* Diagnostic echo — the keyboard answers 0xEE, NOT an ACK */
        kbd_wire_push1(0xEE);
        i8042_raise_irq();
        break;
    case 0xEF:  /* Documented "invalid command" opcodes.  These two are the */
    case 0xF1:  /* ones a real MF2 keyboard ACKs instead of refusing —      */
        kbd_wire_push1(0xFA);  /* 86Box keyboard_at.c inv_cmd_response=0xFA */
        i8042_raise_irq();
        break;
    case 0xF7: case 0xF8: case 0xF9: case 0xFA:
    case 0xFB: case 0xFC: case 0xFD:
        /* Set-all/set-some-keys typematic commands (scan set 3).  Valid on a
         * PS/2 keyboard, which is what we model, so they ACK.  We do not
         * implement their EFFECT — the per-key typematic table is not modelled
         * — but answering Resend here would be a worse lie than answering ACK
         * to a command the keyboard really does accept.  86Box gates the same
         * seven on FLAG_PS2_KBD and ACKs them (keyboard_at.c:5881..5933). */
        kbd_wire_push1(0xFA);
        i8042_raise_irq();
        break;
    default:
        /* ★Not a keyboard command at all → RESEND (0xFE), not ACK.
         *
         * We used to ACK everything, and that is guest-visible: an OS probes
         * the keyboard by sending a byte that is not a command and reading what
         * comes back.  Measured 2026-08-17 on win95-predetect-trio64 (Win95
         * Setup "시스템 분석", both axes resumed from one snapshot) — the driver
         * at 2274:1A2 sends 0x05, which is no command:
         *
         *     ours    in b(60) = FA   (ACK)
         *     oracle  in b(60) = FE   (Resend)
         *
         * On the FA answer the driver took a branch the oracle never entered
         * and spun 196,570 times at 2274:16F/17A — reading PIC IRR (0x02, IRQ1
         * pending), 0x60 (stale 0x41) and 0x64 (0x14, OBF clear) round and
         * round.  The oracle's whole exchange was four reads of 0x60.
         *
         * ★0xFE (resend last byte) lands here too, and that is a KNOWN GAP: we
         * keep no ledger of the last byte put on the wire, and inventing one
         * that the snapshot payload does not carry would resend a stale byte
         * after every resume.  Nothing in the target era sends it — an emulated
         * wire garbles nothing — so it stays unmodelled rather than half-built.
         * If a guest ever does send it, the symptom is a resend loop, and that
         * is the signal to add the ledger properly (payload included). */
        kbd_wire_push1(0xFE);
        i8042_raise_irq();
        break;
    }
    /* Same rationale as i8042_write_cmd: keyboard/mouse command ACKs
     * and parameter responses surface at port 0x60 immediately. */
    i8042_pump_one();
}

/* ================================================================== */
/* Internal: process one scancode (queue + typematic tracking)         */
/* ================================================================== */

/* Pause burst pass-through counter — see kbd_wire_emit_sc().  Transient by
 * construction: kbd_dev hands the whole 6-byte burst to one drain loop, so
 * this never has to survive a snapshot. */
static UINT8 wire_e1_left;

/* Render one SET-1 byte from the key front-end into the set the DEVICE is
 * currently in, then hand it to the translator.
 *
 * The front-end labels keys by their set-1 code (kbd_dev.h KBD_KEY_CODE), so
 * "set 2" means looking the label up in the generated table.  The generator
 * proves nont_to_t[set2] == set1 for every entry it emits, which is what makes
 * this safe: with the power-on configuration (device in set 2, translation on)
 * the guest sees byte-for-byte what it saw before this layer existed. */
static void kbd_wire_emit_sc(UINT8 sc)
{
    UINT8 sc_or = 0;

    /* ★Pause is passed through verbatim, untranslated.  Its set-2 form is a
     * different LENGTH than its set-1 form (set 1: E1 1D 45 E1 9D C5; set 2:
     * E1 14 77 E1 F0 14 F0 77), so it cannot be re-encoded byte by byte the
     * way the rest of this path is — a byte-wise swap would emit a sequence
     * that exists in neither set.  Known gap: a guest that selects set 2 and
     * reads Pause gets the set-1 burst. */
    if (sc == 0xE1) {
        wire_e1_left = 2;
        queue_push_tagged(&i8042.outq, sc, TRUE);
        return;
    }
    if (wire_e1_left) {
        wire_e1_left--;
        queue_push_tagged(&i8042.outq, sc, TRUE);
        return;
    }

    /* E0 occupies the same position in both sets, so it can go out before we
     * have seen the code byte.  kbd_state.in_e0 still holds the previous
     * byte's verdict here — process_scancode updates it after we return. */
    if (sc == 0xE0) {
        kbd_wire_push(sc, TRUE, &sc_or);
        return;
    }

    BOOLEAN is_break = (sc & 0x80) != 0;
    UINT8   code     = (UINT8)(sc & 0x7F);
    UINT8   s2       = sc1_to_sc2[(kbd_state.in_e0 ? 0x100u : 0u) | code];

    if (i8042.scan_set == 2 && s2 != 0) {
        if (is_break)
            kbd_wire_push(0xF0, TRUE, &sc_or);   /* set-2 break prefix */
        kbd_wire_push(s2, TRUE, &sc_or);
        return;
    }
    if (i8042.scan_set == 2) {
        /* A key the generated table does not cover (see gen-scancode-set2.py:
         * the E0 prefix itself, Pause, and three reference oddities).  We have
         * no set-2 spelling for it, so emit the set-1 byte unchanged and skip
         * the translator — translating an already-translated byte is how you
         * turn 'A' into '9'. */
        queue_push_tagged(&i8042.outq, sc, TRUE);
        return;
    }

    /* Sets 1 and 3 — the device sends what the front-end gave us.  If the
     * command byte still says translate, the controller translates it anyway:
     * that is what real hardware does, which is why set 1 with translation
     * left on is a misconfiguration that yields nonsense rather than a mode.
     * ★Set 3 is not modelled; selecting it gets set-1 codes. */
    kbd_wire_push(sc, TRUE, &sc_or);
}

static void i8042_process_scancode(UINT8 sc)
{
    if (!i8042.kbd_enabled)
        return;

    /* Queue only — the pacer timer will clock the byte onto port 0x60.
     * Tagged as SCANCODE data: this is the real key stream, so the guest-held
     * ledger must track it when the guest reads it back. */
    kbd_wire_emit_sc(sc);

    /* Track key state for typematic.  ★This tracking stays on the SET-1 byte
     * we were handed, not on what went out on the wire: it is about key
     * identity (which key is repeating), not about the encoding. */
    if (sc == 0xE0) {
        kbd_state.in_e0 = TRUE;
        return;
    }
    if (sc == 0xE1) {
        /* Pause key — multi-byte, no typematic */
        kbd_state.last_make = 0;
        return;
    }

    BOOLEAN is_break = (sc & 0x80) != 0;
    UINT8 make_code  = sc & 0x7F;
    UINT16 key       = kbd_state.in_e0 ? (0x0100 | make_code) : make_code;

    if (is_break) {
        /* Stop typematic if this key was repeating */
        if (kbd_state.last_make == key)
            kbd_state.last_make = 0;
    } else {
        /* New key press — start typematic */
        kbd_state.last_make        = key;
        kbd_state.press_tsc        = guest_now();
        kbd_state.last_repeat_tsc  = 0;
        kbd_state.in_repeat        = FALSE;
        g_tm_press_wall            = tsc_rdtsc();   /* §turbo */
    }

    kbd_state.in_e0 = FALSE;
}

/* ================================================================== */
/* PS/2 Mouse device emulation                                         */
/*                                                                     */
/* All commands arrive via controller command 0xD4 (Write to Mouse).   */
/* Responses are placed in the aux queue with IRQ12 signaling.         */
/* Reference: PS/2 Mouse Protocol specification.                       */
/* ================================================================== */

/* Enqueue a byte into the aux (mouse) internal queue.  Pacer clocks
 * it out to port 0x60 + raises IRQ12 at the next tick. */
/* ★§mouse-lat — MOUSE_LAT=1: how long a host mouse movement takes to reach the guest,
 *   by stage (host TSC, µs): A host report → packet built (mouse_dev accumulator +
 *   sample-rate grid) · B built → guest reads the packet's first byte at 60h (queue,
 *   IRQ12 delivery, the guest getting round to it) · C read → the guest moves the
 *   Cirrus hardware cursor (SR10).  Every 2 s: count, mean, p50, max per stage. */
extern UINT64 g_mouse_taken_first_tsc;
static int    g_mlat_on = -1;
static UINT64 g_mlat_enq, g_mlat_rd;            /* aux bytes enqueued / read since the last flush */
static struct { UINT64 at, t_host, t_built; } g_mlat_q[64];
static UINT32 g_mlat_h, g_mlat_t;
static UINT64 g_mlat_last_read;                 /* t of the last packet-start read (0 = cursor already seen) */
#define MLAT_N 512
static UINT64 g_mlat_pub_from;                   /* t of the last packet read not yet in a drawn frame */
static UINT32 g_mlat_s[4][MLAT_N], g_mlat_n[4];
static UINT64 g_mlat_print;
static BOOLEAN mlat_on(void) { if (g_mlat_on < 0) g_mlat_on = getenv("MOUSE_LAT") != NULL; return g_mlat_on; }
static void mlat_add(int k, UINT64 dtsc)
{
    if (g_mlat_n[k] < MLAT_N) g_mlat_s[k][g_mlat_n[k]++] = (UINT32)(dtsc / (tsc_per_us ? tsc_per_us : 1));
}
static int mlat_cmp(const void *a, const void *b) { UINT32 x = *(const UINT32 *)a, y = *(const UINT32 *)b; return x < y ? -1 : x > y; }
static void mlat_report(UINT64 now)
{
    if (!g_mlat_print) g_mlat_print = now;
    if (now - g_mlat_print < 2000000ull * (tsc_per_us ? tsc_per_us : 1)) return;
    g_mlat_print = now;
    static const char *nm[4] = { "host->pkt", "pkt->read", "read->hwcur", "read->pub" };
    serial_printf("[mouse-lat]");
    for (int k = 0; k < 4; k++) {
        UINT32 n = g_mlat_n[k]; UINT64 sum = 0;
        if (!n) { serial_printf(" %a n=0 |", nm[k]); continue; }
        qsort(g_mlat_s[k], n, sizeof(UINT32), mlat_cmp);
        for (UINT32 i = 0; i < n; i++) sum += g_mlat_s[k][i];
        serial_printf(" %a n=%u avg=%u p50=%u max=%u us |", nm[k], (UINT64)n, (UINT64)(sum / n),
                      (UINT64)g_mlat_s[k][n / 2], (UINT64)g_mlat_s[k][n - 1]);
        g_mlat_n[k] = 0;
    }
    serial_printf("\n");
}
static void mlat_built(void)
{
    if (!mlat_on()) return;
    UINT32 nx = (g_mlat_t + 1u) & 63u;
    if (nx == g_mlat_h) return;
    g_mlat_q[g_mlat_t].at = g_mlat_enq; g_mlat_q[g_mlat_t].t_host = g_mouse_taken_first_tsc;
    g_mlat_q[g_mlat_t].t_built = tsc_now(); g_mlat_t = nx;
}
static void mlat_read(void)
{
    if (!mlat_on()) return;
    UINT64 now = tsc_now();
    while (g_mlat_h != g_mlat_t && g_mlat_q[g_mlat_h].at < g_mlat_rd) g_mlat_h = (g_mlat_h + 1u) & 63u;
    if (g_mlat_h != g_mlat_t && g_mlat_q[g_mlat_h].at == g_mlat_rd) {
        if (g_mlat_q[g_mlat_h].t_host) mlat_add(0, g_mlat_q[g_mlat_h].t_built - g_mlat_q[g_mlat_h].t_host);
        mlat_add(1, now - g_mlat_q[g_mlat_h].t_built);
        g_mlat_last_read = now;
        if (!g_mlat_pub_from) g_mlat_pub_from = now;
        g_mlat_h = (g_mlat_h + 1u) & 63u;
    }
    g_mlat_rd++;
    mlat_report(now);
}
static void mlat_flush(void) { g_mlat_h = g_mlat_t = 0; g_mlat_enq = g_mlat_rd = 0; }
void mouse_lat_note_cursor(void)
{
    if (g_mlat_on != 1 || !g_mlat_last_read) return;
    mlat_add(2, tsc_now() - g_mlat_last_read);
    g_mlat_last_read = 0;
}

/* A drawn frame went out (render_ctx publish, same thread as the guest devices).
 * The present thread picks the seq up and stamps the flush that shows it. */
UINT32 g_mlat_flush_seq;
UINT64 g_mlat_flush_from;
void mouse_lat_note_publish(UINT32 seq)
{
    if (g_mlat_on != 1 || !g_mlat_pub_from) return;
    UINT64 now = tsc_now();
    mlat_add(3, now - g_mlat_pub_from);
    g_mlat_pub_from = 0;
    if (!__atomic_load_n(&g_mlat_flush_seq, __ATOMIC_ACQUIRE)) {
        g_mlat_flush_from = now;
        __atomic_store_n(&g_mlat_flush_seq, seq, __ATOMIC_RELEASE);
    }
}
/* Present thread: called after fb_flush with the seq it just showed. */
void mouse_lat_note_flush(UINT32 seq)
{
    static UINT32 s[MLAT_N], n;
    static UINT64 last;
    if (g_mlat_on != 1) return;
    UINT32 want = __atomic_load_n(&g_mlat_flush_seq, __ATOMIC_ACQUIRE);
    if (!want || (INT32)(seq - want) < 0) return;
    UINT64 now = tsc_now(), per = tsc_per_us ? tsc_per_us : 1;
    if (n < MLAT_N) s[n++] = (UINT32)((now - g_mlat_flush_from) / per);
    __atomic_store_n(&g_mlat_flush_seq, 0, __ATOMIC_RELEASE);
    if (!last) last = now;
    if (now - last < 2000000ull * per || !n) return;
    last = now;
    UINT64 sum = 0;
    qsort(s, n, sizeof(UINT32), mlat_cmp);
    for (UINT32 i = 0; i < n; i++) sum += s[i];
    serial_printf("[mouse-lat] pub->flush n=%u avg=%u p50=%u max=%u us\n", (UINT64)n, sum / n,
                  (UINT64)s[n / 2], (UINT64)s[n - 1]);
    n = 0;
}

/* §mouse-phase — end-to-end lag from the host pointer to the guest cursor.
 * Both sides run a reversal detector on their y track (host: the running sum
 * of reported dy; guest: the Cirrus HW cursor y register).  A reversal is
 * timed at the extreme, confirmed once the track has come back MPH_HYST.
 * Each guest reversal is paired with the last host reversal of the same
 * direction: lag = guest extreme − host extreme.  This is the number a
 * hand shaking the mouse sees, whatever stage the time goes to. */
#define MPH_HYST 12
typedef struct { INT32 ext; UINT64 ext_t; int dir; } mph_t;   /* dir +1 rising, −1 falling */
static int mph_step(mph_t *m, INT32 v, UINT64 now, UINT64 *rev_t)
{
    if (!m->dir) { if (v != m->ext) { m->dir = v > m->ext ? 1 : -1; m->ext = v; m->ext_t = now; } return 0; }
    if ((m->dir > 0 && v >= m->ext) || (m->dir < 0 && v <= m->ext)) {
        if (v != m->ext) { m->ext = v; m->ext_t = now; }
        return 0;
    }
    if ((m->dir > 0 ? m->ext - v : v - m->ext) < MPH_HYST) return 0;
    int was = m->dir;                     /* +1: a top (max) just confirmed */
    *rev_t = m->ext_t;
    m->dir = -m->dir; m->ext = v; m->ext_t = now;
    return was;
}
static int    g_mph_on = -1;
static mph_t  g_mph_h, g_mph_g;
static INT32  g_mph_hy;
static volatile UINT64 g_mph_hrev[2];     /* [0] host max (screen-down extreme), [1] host min */
UINT64 g_mph_pkts, g_mph_clamp; INT32 g_mph_remmax;
static BOOLEAN mph_on(void) { if (g_mph_on < 0) g_mph_on = getenv("MOUSE_LAT") != NULL || getenv("MOUSE_TRACE") != NULL; return g_mph_on; }
/* MOUSE_LAT_WATCH=<gpa>[,<gpa>…] — 게스트 RAM 의 16 비트 값(앱이 쥔 커서 y 등)을 호스트 스레드가
 * 1 kHz 로 읽어 같은 방향 전환 검출기에 넣는다.  게스트 코드엔 손대지 않는다: «앱이 받은 값이
 * 늦나 / 그리기가 늦나» 를 가른다. */
#include <pthread.h>
#include <string.h>
#include <unistd.h>
static void *mph_watch_fn(void *arg)
{
    extern UINT8 *guest_mem_base;
    char *spec = (char *)arg;
    UINT64 gpa[8]; mph_t m[8]; INT32 last[8]; int n = 0;
    for (char *t = strtok(spec, ","); t && n < 8; t = strtok(NULL, ",")) gpa[n++] = strtoull(t, NULL, 0);
    memset(m, 0, sizeof m);
    for (int i = 0; i < n; i++) last[i] = 0x7fffffff;
    UINT64 per = tsc_per_us ? tsc_per_us : 1;
    for (;;) {
        usleep(500);
        if (!guest_mem_base) continue;
        UINT64 now = tsc_now();
        for (int i = 0; i < n; i++) {
            INT32 v = *(volatile INT16 *)(guest_mem_base + gpa[i]);
            if (v == last[i]) continue;
            last[i] = v;
            UINT64 t;
            int r = mph_step(&m[i], v, now, &t);
            if (!r) continue;
            UINT64 h = __atomic_load_n(&g_mph_hrev[r > 0 ? 0 : 1], __ATOMIC_ACQUIRE);
            serial_printf("[mouse-phase] mem %08x %a v=%d lag=%d ms\n", gpa[i], r > 0 ? "bottom" : "top", (INT64)v,
                          h ? (INT64)((INT64)(t - h) / (INT64)per / 1000) : (INT64)-1);
        }
    }
    return NULL;
}
void mouse_phase_host(INT16 dy)            /* host input thread */
{
    if (!mph_on()) return;
    static int started;
    if (!started) { started = 1; const char *w = getenv("MOUSE_LAT_WATCH");
                    pthread_t th; if (w && *w) pthread_create(&th, NULL, mph_watch_fn, strdup(w)); }
    UINT64 t;
    g_mph_hy += dy;
    int r = mph_step(&g_mph_h, g_mph_hy, tsc_now(), &t);
    if (r) __atomic_store_n(&g_mph_hrev[r > 0 ? 0 : 1], t, __ATOMIC_RELEASE);
}
UINT64 g_mph_hwc_last;
UINT32 g_mph_chg;                          /* published frames that changed (render_ctx) */
static void mph_guest(mph_t *g, const char *src, INT32 y);
void mouse_phase_guest(INT32 y)            /* guest device context — HW cursor y */
{
    if (!mph_on()) return;
    g_mph_hwc_last = tsc_now();
    mph_guest(&g_mph_g, "hw", y);
}
void mouse_phase_guest_sw(INT32 y)         /* render_ctx publish — changed-row span middle */
{
    static mph_t m;
    mph_guest(&m, "sw", y);
}
/* §mouse-ev — the same moves seen at four points, as start/stop events instead of
 * reversals (a hand that rests, flicks, rests again pairs without ambiguity):
 *   X   the X server's pointer (own connection, XQueryPointer at 1 kHz) — what the
 *       host cursor on the screen does
 *   sdl reports reaching mouse_dev (accumulated)
 *   hw  the Cirrus HW cursor registers
 *   scr the cursor position on the frame the present thread just swapped
 * A track that changes after resting ≥ MEV_REST_US prints «go» at that change and
 * the «stop» (its last change) that ended the rest before it.  Host TSC µs. */
#include <dlfcn.h>
#define MEV_REST_US 150000ull
typedef struct { UINT64 last; INT32 x, y; int seen; } mev_t;
static const char *const MEV_NAME[7] = { "X", "sdl", "hw", "scr", "draw", "pub", "pick" };
static mev_t g_mev[7];
static void mouse_ev_note_aux(int src, INT32 x, INT32 y, UINT64 aux);
void mouse_ev_note(int src, INT32 x, INT32 y) { mouse_ev_note_aux(src, x, y, 0); }
/* draw: the HW cursor as the render drew it, aux = that frame's anchor (frame top, host
 * TSC) · pub: the frame carrying it was published · pick: the present thread took it */
/* §mouse-trace — MOUSE_TRACE=1: EVERY change at every point above, plus the counts
 * after §mouse-dpi (G) and each PS/2 packet built (P), one line each into
 * ./mouse-trace.log — «where does a slow, even hand move turn into stalls and
 * jumps».  Writers (input thread · vCPU · render · present) only claim a slot
 * and store; a host thread started from the input side writes the file. */
#include <stdio.h>
#define MT_N (1u << 21)
typedef struct { UINT64 t; INT32 a, b; char k; volatile char ok; } mt_ent_t;
static mt_ent_t *g_mt;
static UINT32 g_mt_n;
static int g_mt_on = -1;
static const char MT_KIND[7] = { 'X', 'A', 'C', 'S', 'D', 'U', 'K' };  /* X host pointer · A host counts summed · C cursor reg · S on screen · D drawn · U published · K picked */
void mouse_trace(char k, INT32 a, INT32 b)
{
    if (g_mt_on <= 0 || !g_mt) return;
    UINT32 i = __atomic_fetch_add(&g_mt_n, 1, __ATOMIC_RELAXED);
    if (i >= MT_N) return;
    mt_ent_t *e = &g_mt[i];
    e->t = tsc_now(); e->a = a; e->b = b; e->k = k;
    __atomic_store_n(&e->ok, 1, __ATOMIC_RELEASE);
}
static void *mt_writer_fn(void *arg)
{
    (void)arg;
    FILE *f = fopen("mouse-trace.log", "w");
    if (!f) { serial_printf("[mouse-trace] cannot open ./mouse-trace.log\n"); return NULL; }
    UINT64 per = tsc_per_us ? tsc_per_us : 1;
    fprintf(f, "# us kind a b  (H/G/P = counts this report/packet, others = position)\n");
    UINT32 done = 0;
    for (;;) {
        UINT32 n = __atomic_load_n(&g_mt_n, __ATOMIC_RELAXED);
        if (n > MT_N) n = MT_N;
        while (done < n && __atomic_load_n(&g_mt[done].ok, __ATOMIC_ACQUIRE)) {
            mt_ent_t *e = &g_mt[done++];
            fprintf(f, "%lu %c %d %d\n", (unsigned long)(e->t / per), e->k, (int)e->a, (int)e->b);
        }
        fflush(f);
        usleep(100000);
    }
    return NULL;
}
static void mouse_trace_start(void)        /* host input thread */
{
    if (g_mt_on >= 0) return;
    g_mt_on = getenv("MOUSE_TRACE") != NULL;
    if (!g_mt_on) return;
    g_mt = calloc(MT_N, sizeof *g_mt);
    if (!g_mt) { g_mt_on = 0; return; }
    pthread_t th; pthread_create(&th, NULL, mt_writer_fn, NULL); pthread_detach(th);
    serial_printf("[mouse-trace] on -> ./mouse-trace.log\n");
}
static void mouse_ev_note_aux(int src, INT32 x, INT32 y, UINT64 aux)
{
    if (!mph_on()) return;
    mev_t *m = &g_mev[src];
    if (m->seen && x == m->x && y == m->y) return;
    UINT64 per = tsc_per_us ? tsc_per_us : 1, now = tsc_now() / per;
    mouse_trace(MT_KIND[src], x, y);
    if (m->seen && now - m->last >= MEV_REST_US)
        serial_printf("[mouse-ev] %a go t=%lu stop_before=%lu (%d,%d)->(%d,%d) aux=%lu\n", MEV_NAME[src], now, m->last,
                      (INT64)m->x, (INT64)m->y, (INT64)x, (INT64)y, aux ? aux / per : 0);
    m->x = x; m->y = y; m->last = now; m->seen = 1;
}
static void *mev_x_fn(void *arg)
{
    (void)arg;
    void *h = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!h) { serial_printf("[mouse-ev] X: no libX11 (%a)\n", dlerror()); return NULL; }
    void *(*xopen)(const char *) = (void *(*)(const char *))dlsym(h, "XOpenDisplay");
    unsigned long (*xdroot)(void *) = (unsigned long (*)(void *))dlsym(h, "XDefaultRootWindow");
    int (*xqp)(void *, unsigned long, unsigned long *, unsigned long *, int *, int *, int *, int *, unsigned *) =
        (int (*)(void *, unsigned long, unsigned long *, unsigned long *, int *, int *, int *, int *, unsigned *))dlsym(h, "XQueryPointer");
    void *d = xopen ? xopen(NULL) : NULL;
    if (!d || !xdroot || !xqp) { serial_printf("[mouse-ev] X: cannot open display\n"); return NULL; }
    unsigned long root = xdroot(d);
    serial_printf("[mouse-ev] X pointer poll on (1 kHz)\n");
    for (;;) {
        unsigned long r, c; int rx, ry, wx, wy; unsigned mk;
        if (xqp(d, root, &r, &c, &rx, &ry, &wx, &wy, &mk)) mouse_ev_note(0, rx, ry);
        usleep(1000);
    }
    return NULL;
}
static INT32 g_mev_hx, g_mev_hy;
void mouse_ev_host(INT16 dx, INT16 dy)     /* host input thread */
{
    if (!mph_on()) return;
    mouse_trace_start();
    mouse_trace('H', dx, dy);
    static int started;
    if (!started) { started = 1; pthread_t th; pthread_create(&th, NULL, mev_x_fn, NULL); }
    g_mev_hx += dx; g_mev_hy += dy;
    mouse_ev_note(1, g_mev_hx, g_mev_hy);
}
/* §mouse-scr — the cursor y each published frame carries (render: the HW cursor as
 * drawn, or the software cursor's changed-row middle), handed to the present thread
 * by seq.  When the present thread has swapped a frame, its y goes to one more
 * reversal detector: host → «on the swapped frame», no stage sums. */
INT32 g_mph_draw_y = 0x7fffffff;           /* set by the frame's cursor source; reset per publish */
INT32 g_mph_draw_x;
#define MPH_RING 16u
static struct { UINT32 seq; INT32 x, y; } g_mph_pub[MPH_RING];
void mouse_phase_pub(UINT32 seq)           /* guest device context — after the frame is filled */
{
    if (!mph_on()) return;
    UINT32 i = seq % MPH_RING;
    g_mph_pub[i].y = g_mph_draw_y; g_mph_pub[i].x = g_mph_draw_x;
    if (g_mph_draw_y != 0x7fffffff) mouse_ev_note(5, g_mph_draw_x, g_mph_draw_y);   /* §mouse-ev */
    __atomic_store_n(&g_mph_pub[i].seq, seq, __ATOMIC_RELEASE);
    /* sticky: the buffer keeps the last cursor drawn into it until the next one (§band-publish publishes many times a frame) */
}
void mouse_phase_pick(UINT32 seq)          /* present thread — took the published frame seq */
{
    if (!mph_on()) return;
    UINT32 i = seq % MPH_RING;
    if (__atomic_load_n(&g_mph_pub[i].seq, __ATOMIC_ACQUIRE) != seq || g_mph_pub[i].y == 0x7fffffff) return;
    mouse_ev_note(6, g_mph_pub[i].x, g_mph_pub[i].y);
}
void mouse_hwc_drawn(INT32 x, INT32 y)     /* render — the HW cursor drawn at (x,y) this frame */
{
    extern UINT64 g_vga_frame_tsc;
    g_mph_draw_x = x; g_mph_draw_y = y;
    mouse_ev_note_aux(4, x, y, g_vga_frame_tsc);
}
void mouse_phase_flush(UINT32 seq)         /* present thread — after fb_flush showed seq */
{
    if (!mph_on()) return;
    static mph_t m; static INT32 last = 0x7fffffff;
    UINT32 i = seq % MPH_RING;
    if (__atomic_load_n(&g_mph_pub[i].seq, __ATOMIC_ACQUIRE) != seq) return;
    INT32 y = g_mph_pub[i].y;
    if (y != 0x7fffffff) mouse_ev_note(3, g_mph_pub[i].x, y);   /* §mouse-ev */
    if (y == 0x7fffffff || y == last) return;
    last = y;
    UINT64 t, per = tsc_per_us ? tsc_per_us : 1;
    int r = mph_step(&m, y, tsc_now(), &t);
    if (!r) return;
    UINT64 h = __atomic_load_n(&g_mph_hrev[r > 0 ? 0 : 1], __ATOMIC_ACQUIRE);
    serial_printf("[mouse-phase] scr swap %a y=%d lag=%d ms\n", r > 0 ? "bottom" : "top", (INT64)y,
                  h ? (INT64)((INT64)(t - h) / (INT64)per / 1000) : (INT64)-1);
}
static void mph_guest(mph_t *g, const char *src, INT32 y)
{
    UINT64 t, now = tsc_now(), per = tsc_per_us ? tsc_per_us : 1;
    int r = mph_step(g, y, now, &t);
    if (!r) return;
    UINT64 h = __atomic_load_n(&g_mph_hrev[r > 0 ? 0 : 1], __ATOMIC_ACQUIRE);
    static UINT64 last_t, last_hlt;
    extern UINT64 jit_hlt_wall(void); extern UINT32 pit_ch0_period_dbg(void);
    UINT64 hw = jit_hlt_wall();
    UINT64 idle = last_t && now > last_t ? (hw - last_hlt) * 100 / (now - last_t) : 0; last_hlt = hw;
    UINT64 dt = last_t ? (now - last_t) / per / 1000 : 0; last_t = now;
    serial_printf("[mouse-phase]   chg=%u frames idle=%u%% pit0=%u\n", (UINT64)g_mph_chg, idle, (UINT64)pit_ch0_period_dbg());
    g_mph_chg = 0;
    serial_printf("[mouse-phase] %a guest %a y=%d lag=%d ms (host rev %d ms ago) | pkts=%u clamp=%u remmax=%d rate=%u | since last %u ms\n",
                  src, r > 0 ? "bottom" : "top", (INT64)y,
                  h ? (INT64)((INT64)(t - h) / (INT64)per / 1000) : (INT64)-1,
                  h ? (INT64)((now - h) / per / 1000) : (INT64)-1,
                  g_mph_pkts, g_mph_clamp, (INT64)g_mph_remmax, (UINT64)mouse_state.sample_rate, dt);
    g_mph_pkts = g_mph_clamp = 0; g_mph_remmax = 0;
}

static void mouse_enq(UINT8 data)
{
    g_mlat_enq++;
    queue_push(&i8042.auxq, data);
}

/* 2:1 scaling table per PS/2 standard */
static INT16 apply_scaling_2to1(INT16 val)
{
    BOOLEAN neg = (val < 0);
    INT16 abs_val = neg ? -val : val;
    INT16 result;

    switch (abs_val) {
    case 0: result = 0; break;
    case 1: result = 1; break;
    case 2: result = 1; break;
    case 3: result = 3; break;
    case 4: result = 6; break;
    case 5: result = 9; break;
    default: result = abs_val * 2; break;
    }
    return neg ? -result : result;
}

/* Build and enqueue a PS/2 mouse packet from accumulated deltas.  TRUE = a packet went out. */
static BOOLEAN create_mouse_packet(BOOLEAN force_enq)
{
    /* Don't enqueue if aux queue already has data (unless forced) */
    if (i8042.auxq.count > 0 && !force_enq)
        return FALSE;

    INT16 dx, dy;
    INT8  dz;
    UINT8 buttons;

    /* Pull accumulated deltas from mouse_dev */
    BOOLEAN got_data = mouse_dev_get_deltas(&dx, &dy, &dz, &buttons);

    /* Host backends (host_evdev / host_sdl_input) deliver screen/HID-convention
     * Y (down = +); the PS/2 mouse protocol is the opposite (up = +).  The i8042
     * owns the PS/2 sign convention (the backends pass yrel raw, by design), so
     * flip Y here — before combining with delayed_dy, so every downstream value
     * (clamp, remainder, packet sign/overflow bits) is in PS/2 convention.  X
     * needs no flip (right = + on both sides). */
    dy = (INT16)(-dy);
    /* Same for the wheel: the backends deliver up = +, the IntelliMouse Z byte is up = −
     * (86Box mouse_ps2.c: mouse_subtract_z(..., invert = 1)). */
    dz = (INT8)(-dz);

    /* Also add any locally accumulated deltas */
    dx += mouse_state.delayed_dx;
    dy += mouse_state.delayed_dy;
    dz += mouse_state.delayed_dz;

    BOOLEAN btn_changed = (buttons != mouse_state.button_status);
    mouse_state.button_status = buttons;

    if (!force_enq && !got_data && dx == 0 && dy == 0 && dz == 0 && !btn_changed)
        return FALSE;

    /* Apply 2:1 scaling if enabled */
    if (mouse_state.scaling == 2) {
        dx = apply_scaling_2to1(dx);
        dy = apply_scaling_2to1(dy);
    }

    /* Clamp to 9-bit signed range (-256 to +255) and compute remainder */
    INT16 send_dx = dx;
    INT16 send_dy = dy;

    if (send_dx > 255)  send_dx = 255;
    if (send_dx < -256) send_dx = -256;
    if (send_dy > 255)  send_dy = 255;
    if (send_dy < -256) send_dy = -256;
    /* §mouse-aa00: +170, 0 puts AA 00 on the wire — what a mouse says when it has just been plugged in.  Win98 takes it for that and drops the
     * move (169 and 171 go through): send 169, and the 1 left over in the next packet. */
    if (send_dx == 0xAA && !send_dy) send_dx = 0xA9;

    mouse_state.delayed_dx = dx - send_dx;
    mouse_state.delayed_dy = dy - send_dy;
    g_mph_pkts++;                                            /* §mouse-phase */
    mouse_trace('P', send_dx, send_dy);                      /* §mouse-trace (PS/2 sign: up = +) */
    if (send_dx != dx || send_dy != dy) g_mph_clamp++;
    { INT32 a = mouse_state.delayed_dy < 0 ? -mouse_state.delayed_dy : mouse_state.delayed_dy;
      INT32 b = mouse_state.delayed_dx < 0 ? -mouse_state.delayed_dx : mouse_state.delayed_dx;
      if (a > g_mph_remmax) g_mph_remmax = a;
      if (b > g_mph_remmax) g_mph_remmax = b; }
    mouse_state.delayed_dz = 0;  /* Z is sent fully each time */

    /* Confirm the runaway: a healthy remainder stays small (a few counts); a
     * value past ±1024 means the accumulator is snowballing toward the INT16
     * overflow — the transient-jump signature.  Fires (if armed) BEFORE the
     * clamp below caps it, so a dump captures the runaway in the act. */
    if (mouse_state.delayed_dx >  1024 || mouse_state.delayed_dx < -1024 ||
        mouse_state.delayed_dy >  1024 || mouse_state.delayed_dy < -1024)
        i8r_autodump("mouse delta remainder runaway (>1024) — accumulation jump");

    /* Bound the carried remainder the same way mouse_dev bounds its own
     * accumulator (±2048).  Without this the INT16 remainder grows unbounded
     * under sustained fast/lagged movement and eventually overflows INT16 at
     * the `dx += delayed` above — signed overflow is UB (‑O2 may not cleanly
     * wrap/drain, latching a corrupt delta).  A mouse can never legitimately
     * need >2048 counts buffered, so clamping only discards pathological
     * backlog that mouse_dev already discards. */
    if (mouse_state.delayed_dx >  2048) mouse_state.delayed_dx =  2048;
    if (mouse_state.delayed_dx < -2048) mouse_state.delayed_dx = -2048;
    if (mouse_state.delayed_dy >  2048) mouse_state.delayed_dy =  2048;
    if (mouse_state.delayed_dy < -2048) mouse_state.delayed_dy = -2048;

    if (!mouse_state.im_mode)
        dz = 0;

    /* Build byte 0: [Y-ovfl][X-ovfl][Y-sign][X-sign][1][M][R][L] */
    UINT8 b0 = 0x08;  /* bit 3 always set */
    b0 |= (buttons & 0x01);        /* bit 0: left */
    b0 |= (buttons & 0x02);        /* bit 1: right */
    b0 |= (buttons & 0x04);        /* bit 2: middle */
    if (send_dx < 0) b0 |= 0x10;   /* bit 4: X sign */
    if (send_dy < 0) b0 |= 0x20;   /* bit 5: Y sign */

    /* Overflow: set if original value exceeded ±255 */
    if (dx > 255 || dx < -256) b0 |= 0x40;   /* bit 6: X overflow */
    if (dy > 255 || dy < -256) b0 |= 0x80;   /* bit 7: Y overflow */

    /* Transient "big jump across the screen" auto-dump: an overflow packet
     * (delta clamped from >±255) is the on-the-wire signature of the cursor
     * leaping to the far side.  Abundant in HV/SDL Windows; capturing one
     * shows whether it's a lone large host-pointer delta (SDL ungrabbed-
     * pointer artifact) or rides a mouse-command/ACK (shared root with the
     * permanent phase shift). */
    if (b0 & 0xC0)
        i8r_autodump("overflow packet (big-jump delta)");

    if (got_data) mlat_built();     /* §mouse-lat — before b0 goes in (its index) */
    mouse_enq(b0);
    mouse_enq((UINT8)(send_dx & 0xFF));
    mouse_enq((UINT8)(send_dy & 0xFF));

    /* 4th byte for IntelliMouse (wheel) */
    if (mouse_state.im_mode) {
        /* -8 to +7, SIGN-EXTENDED to the whole byte (86Box mouse_ps2.c: `if (delta_z & 0x08) delta_z |= 0xf0`).
         * One notch up is FF, not 0F: a driver reads this as a signed byte. */
        INT8 send_dz = dz;
        if (send_dz > 7) send_dz = 7;
        if (send_dz < -8) send_dz = -8;
        mouse_enq((UINT8)send_dz);
    }
    return TRUE;
}

/* Wheel mode decides the packet length (3 or 4 bytes), so every change of it is worth a line. */
static void mouse_im_set(BOOLEAN on)
{
    if (mouse_state.im_mode != on)
        serial_printf("[mouse-cfg] wheel mode %a (%u-byte packets)\n", (UINT64)(UINTN)(on ? "ON" : "OFF"), (UINT64)(on ? 4 : 3));
    mouse_state.im_mode = on;
}

/* Reset mouse to default state (per PS/2 standard) */
static void mouse_reset_defaults(void)
{
    mouse_state.sample_rate     = 100;
    aux_retune();                       /* §sample-rate: default 100/s */
    mouse_state.resolution_cpmm = 4; mouse_dev_set_guest_cpmm(mouse_state.resolution_cpmm);
    mouse_state.scaling         = 1;
    mouse_state.mode            = MOUSE_MODE_STREAM;
    mouse_state.enable          = FALSE;
    mouse_state.delayed_dx      = 0;
    mouse_state.delayed_dy      = 0;
    mouse_state.delayed_dz      = 0;
    mouse_im_set(FALSE);               /* 86Box ps2_set_defaults: flags &= 0x688 clears FLAG_INTMODE */
}

/* IntelliMouse detection: the LAST SIX BYTES sent to the mouse are exactly F3 C8 F3 64 F3 50 (86Box
 * mouse_ps2.c last_data).  Rates alone are not enough: a BIOS or driver that sets 200, 100 and 80 with
 * other commands in between has not asked for the wheel, and must keep getting 3-byte packets. */
static void mouse_check_intellimouse(UINT8 val)
{
    static const UINT8 magic[6] = { 0xF3, 0xC8, 0xF3, 0x64, 0xF3, 0x50 };
    UINT8 *h = mouse_state.im_hist;
    __builtin_memmove(h, h + 1, 5);
    h[5] = val;
    if (__builtin_memcmp(h, magic, 6) == 0)
        mouse_im_set(TRUE);
}

static void i8042_mouse_command_body(UINT8 val);
/* Process a command byte sent to the mouse device (via 0xD4) */
static void i8042_mouse_command(UINT8 val)
{
    i8042_mouse_command_body(val);
    mouse_check_intellimouse(val);     /* after the byte took effect, as 86Box does */
}

static void i8042_mouse_command_body(UINT8 val)
{
    i8r_rec(I8R_MOUSECMD, val, mouse_state.expecting_param, mouse_state.mode);
    /* Interleave hazard: this command's ACK/response (mouse_enq below) will
     * queue BEHIND movement bytes already sitting in auxq.  The guest, having
     * just sent the command, reads 0x60 for its ACK and instead consumes a
     * movement byte0; the real ACK later lands mid-movement-packet → the
     * guest's 3-byte packet phase shifts by one, permanently (matches the
     * teleport + phantom-click + unrecoverable signature).  Delivery stays
     * 1:1, so the stale/drop/misroute triggers never see it — THIS is the
     * one that catches the transition. */
    if (i8042.auxq.count > 0)
        i8r_autodump("mouse cmd while aux movement queued (ACK interleave)");
    /* If expecting a parameter for a previous command */
    if (mouse_state.expecting_param) {
        UINT8 cmd = mouse_state.expecting_param;
        mouse_state.expecting_param = 0;

        switch (cmd) {
        case 0xE8:  /* Set Resolution parameter */
            switch (val) {
            case 0: mouse_state.resolution_cpmm = 1; break;
            case 1: mouse_state.resolution_cpmm = 2; break;
            case 2: mouse_state.resolution_cpmm = 4; break;
            case 3: mouse_state.resolution_cpmm = 8; break;
            default: mouse_state.resolution_cpmm = 4; break;
            }
            serial_printf("[mouse-cfg] guest set resolution %u counts/mm\n", (UINT64)mouse_state.resolution_cpmm);
            mouse_dev_set_guest_cpmm(mouse_state.resolution_cpmm);   /* §mouse-dpi */
            mouse_enq(0xFA);  /* ACK */
            break;
        case 0xF3:  /* Set Sample Rate parameter */
            mouse_state.sample_rate = val;
            aux_retune();                 /* §sample-rate (86Box mouse_ps2.c:185) */
            mouse_enq(0xFA);  /* ACK */
            break;
        default:
            /* A parameter byte arrived for a command that takes none — the
             * mouse answers ERROR (0xFC), not ACK.  86Box mouse_ps2.c:210 has
             * the same `default` under the same "this byte is a parameter"
             * gate.  (0xE8/0xF3 above take ANY value there, exactly as the
             * reference does — the range check is ours, in how we MAP the
             * value, not a reason to refuse it.) */
            mouse_enq(0xFC);
            break;
        }
        return;
    }

    /* Wrap mode: echo everything except 0xFF and 0xEC */
    if (mouse_state.mode == MOUSE_MODE_WRAP) {
        if (val != 0xFF && val != 0xEC) {
            mouse_enq(val);  /* echo */
            return;
        }
    }

    switch (val) {
    case 0xE6:  /* Set Scaling 1:1 */
        mouse_state.scaling = 1;
        if (mph_on()) serial_printf("[mouse-cfg] guest set scaling 1:1\n");   /* §mouse-lat */
        mouse_enq(0xFA);
        break;

    case 0xE7:  /* Set Scaling 2:1 */
        mouse_state.scaling = 2;
        if (mph_on()) serial_printf("[mouse-cfg] guest set scaling 2:1\n");   /* §mouse-lat */
        mouse_enq(0xFA);
        break;

    case 0xE8:  /* Set Resolution — ACK, then expect parameter */
        mouse_enq(0xFA);
        mouse_state.expecting_param = 0xE8;
        break;

    case 0xE9: {  /* Status Request → ACK + 3 status bytes */
        mouse_enq(0xFA);
        /* Status byte: [0][mode][enable][scaling][0][left][middle][right] */
        UINT8 status = 0;
        if (mouse_state.mode == MOUSE_MODE_REMOTE)
            status |= 0x40;
        if (mouse_state.enable)
            status |= 0x20;
        if (mouse_state.scaling == 2)
            status |= 0x10;
        status |= (mouse_state.button_status & 0x01) << 2;  /* left */
        status |= (mouse_state.button_status & 0x04) >> 1;  /* middle → bit 1 */
        status |= (mouse_state.button_status & 0x02) >> 1;  /* right → bit 0 */
        mouse_enq(status);
        /* Resolution byte */
        UINT8 res_byte = 0;
        switch (mouse_state.resolution_cpmm) {
        case 1: res_byte = 0; break;
        case 2: res_byte = 1; break;
        case 4: res_byte = 2; break;
        case 8: res_byte = 3; break;
        }
        mouse_enq(res_byte);
        /* Sample rate */
        mouse_enq(mouse_state.sample_rate);
        break;
    }

    case 0xEA:  /* Set Stream Mode */
        mouse_state.mode = MOUSE_MODE_STREAM;
        mouse_enq(0xFA);
        break;

    case 0xEB:  /* Read Data — ACK + current packet */
        mouse_enq(0xFA);
        create_mouse_packet(TRUE);
        break;

    case 0xEC:  /* Reset Wrap Mode */
        if (mouse_state.mode == MOUSE_MODE_WRAP) {
            mouse_state.mode = mouse_state.saved_mode;
            mouse_enq(0xFA);
        }
        break;

    case 0xEE:  /* Set Wrap Mode */
        mouse_state.saved_mode = mouse_state.mode;
        mouse_state.mode = MOUSE_MODE_WRAP;
        mouse_enq(0xFA);
        break;

    case 0xF0:  /* Set Remote Mode */
        mouse_state.mode = MOUSE_MODE_REMOTE;
        mouse_enq(0xFA);
        break;

    case 0xF2:  /* Get Device ID */
        mouse_enq(0xFA);
        if (mouse_state.im_mode)
            mouse_enq(0x03);  /* IntelliMouse (wheel) */
        else
            mouse_enq(0x00);  /* Standard PS/2 mouse */
        break;

    case 0xF3:  /* Set Sample Rate — ACK, then expect rate byte */
        mouse_enq(0xFA);
        mouse_state.expecting_param = 0xF3;
        break;

    case 0xF4:  /* Enable Data Reporting */
        mouse_state.enable = TRUE;
        mouse_state.mode = MOUSE_MODE_STREAM;
        mouse_enq(0xFA);
        break;

    case 0xF5:  /* Disable Data Reporting */
        mouse_state.enable = FALSE;
        mouse_enq(0xFA);
        break;

    case 0xF6:  /* Set Defaults */
        mouse_reset_defaults();
        mouse_enq(0xFA);
        break;

    case 0xFF:  /* Reset */
        mouse_state.sample_rate     = 100;
        aux_retune();                   /* §sample-rate: default 100/s */
        mouse_state.resolution_cpmm = 4; mouse_dev_set_guest_cpmm(mouse_state.resolution_cpmm);
        mouse_state.scaling         = 1;
        mouse_state.mode            = MOUSE_MODE_STREAM;
        mouse_state.enable          = FALSE;
        mouse_im_set(FALSE);
        mouse_state.delayed_dx      = 0;
        mouse_state.delayed_dy      = 0;
        mouse_state.delayed_dz      = 0;
        mouse_state.expecting_param = 0;
        mouse_enq(0xFA);  /* ACK */
        mouse_enq(0xAA);  /* BAT passed */
        mouse_enq(0x00);  /* Device ID (standard) */
        break;

    default:
        /* ★Not a mouse command → RESEND (0xFE), not ACK.  Same defect and the
         * same reasoning as the keyboard `default` above: an OS classifies the
         * device by sending a byte that is no command and reading the answer,
         * so ACKing everything is guest-visible.  86Box mouse_ps2.c:316 logs
         * "Bad command" and queues 0xFE.
         *
         * The old comment credited Bochs for the ACK; Bochs is not the fidelity
         * reference here and the two references we do hold (86Box, the PS/2
         * device spec) both say Resend. */
        mouse_enq(0xFE);
        break;
    }
}

/* §sample-rate — a PS/2 mouse in STREAM mode reports at the rate the GUEST
 * programmed with 0xF3, and at no other rate.  We used to build a packet on
 * every caller: the 4 ms typematic tick (250 Hz) and, worse, the input router's
 * per-host-event drain, which fires as fast as the host mouse delivers motion.
 * Windows 3.1 asks for 40-100 samples/s, so we were reporting several times
 * over — and every extra report costs the S3 display driver a full
 * vertical-retrace synchronisation (~1.5 frames) in the interlaced modes, which
 * is how a moving mouse came to monopolise the guest.
 *
 * The reference paces it with a timer re-armed at exactly this period
 * (86Box mouse.c mouse_set_sample_rate: `timer_on_auto(&mouse_timer,
 * 1000000.0 / sample_rate)`, re-armed each poll in mouse_timer_poll, and
 * mouse_ps2.c's 0xF3 handler calls it with the value the guest wrote).
 *
 * ★보고 시계는 «격자» 다.  실제 PS/2 마우스는 자기 샘플 시계로 일정하게 보고한다 — 허용 시각을
 * «보낸 시각 + 주기» 로 잡고 위상이 무관한 주기 타이머와 섞으면 간격이 주기 + 0~(호스트 사건 간격)
 * 로 흔들리고 패킷마다 담기는 호스트 사건 수가 출렁여 등속 이동이 튄다
 * (bench-results/20261006-mouse-latency).
 *   · 연속 이동: 다음 허용 시각 = 지난 허용 시각 + 주기 (드리프트 없음).
 *   · 쉬었다가 처음 움직임: 지금 바로 보고, 여기가 새 원점.
 *   · 보낼 것이 남아 있을 때만 그 허용 시각에 원샷(급함)을 건다 — 움직임이 없으면 타이머도 없다.
 * 사건 경로(입력 스레드 · 라우터)와 원샷이 같은 함수를 지나므로 둘이 같은 격자를 본다. */
static UINT64 g_aux_next_tsc;      /* 다음 보고가 나갈 수 있는 격자 시각 (0 = 지금 바로) */
static int    g_aux_timer = -1;    /* 원샷 — 보낼 것이 남았을 때만 */
static void   i8042_aux_tick(void *arg, UINT64 sched);

/* §mouse-auto — ini `mouse_rate = auto` (the default, setup_cfg.h).  Report at
 * AUX_AUTO_RATE, the most a PS/2 mouse can be asked for and what DOSBox's INT 15h
 * path posts, unless the guest is seen to pay for each report: a driver that syncs
 * every cursor move to retrace busy-polls 0x3DA while the mouse moves and not
 * while it rests, and at 200/s it falls behind (the Win3.1 S3 driver in an
 * interlaced mode waits 1.5 fields a move — project_s3_hires_mouse_lag).  Then
 * report at the guest's own 0xF3 rate, which its driver was written for.
 *
 * The test is causal, so a guest that polls retrace all the time (a DOS game
 * waiting for vsync every frame) is not caught by it: the rest rate is the
 * baseline.  Measured 11-09 (prun · polls in 10 s of `mg fast`):
 *   Win3.1 trio64 1024x768 interlaced  rest 0 · moving 8.2 M (40/s), 11.3 M (200/s)
 *   Win3.1 trio64 1024x768 60 Hz       rest 0 · moving 0 (200/s)
 *   Win95  trio64 1024x768x32 interl.  rest 0 · moving 0 (200/s)
 * so the windows below only have to tell ~0 from ~1000 polls/ms.
 *   · a REST is a gap of AUX_AUTO_REST_US between reports; its poll rate is the
 *     baseline.  The first report after it opens a motion window.
 *   · each AUX_AUTO_WIN_US of motion is judged: polls/ms more than 4x the rest
 *     rate and AUX_AUTO_FLOOR above it → guest rate; otherwise → AUX_AUTO_RATE.
 *     Judged at either rate, so a mode change that ends the polling (or starts
 *     it) moves the rate back within one window. */
#define AUX_AUTO_RATE     200u
#define AUX_AUTO_REST_US  200000u
#define AUX_AUTO_WIN_US   100000u
#define AUX_AUTO_FLOOR    50u            /* polls per ms that moving must add */
static BOOLEAN g_auto_low;               /* TRUE = moving costs the guest retrace polls */
static UINT64  g_auto_last_t, g_auto_win_t, g_auto_rest_ppm;
static UINT32  g_auto_last_p, g_auto_win_p;

static void aux_auto_note(UINT64 now)    /* a report just went out (i8042 lock held) */
{
    UINT32 p   = vga_stat1_reads();
    UINT64 tpu = tsc_per_us ? tsc_per_us : 1ull;
    if (!g_auto_last_t || (now - g_auto_last_t) / tpu >= AUX_AUTO_REST_US) {
        if (g_auto_last_t) {
            UINT64 ms = (now - g_auto_last_t) / tpu / 1000u;
            g_auto_rest_ppm = ms ? (UINT32)(p - g_auto_last_p) / ms : 0;
        }
        g_auto_win_t = now; g_auto_win_p = p;
    } else if ((now - g_auto_win_t) / tpu >= AUX_AUTO_WIN_US) {
        UINT64 ms = (now - g_auto_win_t) / tpu / 1000u;
        UINT64 mv = (UINT32)(p - g_auto_win_p) / (ms ? ms : 1u);
        BOOLEAN costly = mv > g_auto_rest_ppm * 4u && mv - g_auto_rest_ppm > AUX_AUTO_FLOOR;
        if (costly != g_auto_low) {
            g_auto_low = costly;
            serial_printf("[mouse] §mouse-auto: %s — moving %u polls/ms, resting %u\n",
                          costly ? "guest rate (moving makes the guest poll retrace)"
                                 : "200/s", mv, g_auto_rest_ppm);
        }
        g_auto_win_t = now; g_auto_win_p = p;
    }
    g_auto_last_t = now; g_auto_last_p = p;
}

static UINT32 aux_period_us(void)
{
    UINT32 rate = mouse_state.sample_rate ? mouse_state.sample_rate : 100u;
    { const setup_cfg_t *sc = setup_cfg_get();          /* ini mouse_rate — setup_cfg.h */
      UINT16 mr = sc ? sc->mouse_rate : SETUP_MOUSE_RATE_AUTO;
      /* ★실행 노브 MOUSE_AUTO=0 — 실기 밖의 변경이라 ini 를 안 고치고도 언제든 끈다
       * (사용자 11-09): auto 를 guest 로 (게스트 0xF3 그대로).  고정 값 ini 는 그대로. */
      { static int off = -1;
        if (off < 0) { const char *e = getenv("MOUSE_AUTO"); off = (e && e[0] == '0') ? 1 : 0;
                       if (off) serial_printf("[mouse] MOUSE_AUTO=0 — §mouse-auto off, guest rate\n"); }
        if (off && mr == SETUP_MOUSE_RATE_AUTO) mr = SETUP_MOUSE_RATE_GUEST; }
      if (mr == SETUP_MOUSE_RATE_AUTO) {
          if (!g_auto_low && rate < AUX_AUTO_RATE) rate = AUX_AUTO_RATE;
      } else if (mr != SETUP_MOUSE_RATE_GUEST) {
          static UINT32 logged_guest;          /* log once per guest 0xF3 value */
          if (logged_guest != rate) {
              logged_guest = rate;
              serial_printf("[mouse] mouse_rate = %d (ini) — guest asked %d\n",
                            (INT64)mr, (INT64)rate);
          }
          rate = mr;
      } }
    { static int ov = -1; if (ov < 0) { const char *e = getenv("MOUSE_RATE_DBG"); ov = e ? atoi(e) : 0; }   /* §mouse-phase 실험 */
      if (ov > 0) rate = (UINT32)ov; }
    return 1000000u / rate;
}

static UINT64 aux_period_tsc(void)
{
    return (UINT64)aux_period_us() * (tsc_per_us ? tsc_per_us : 1ull);
}

/* The guest changed the rate (0xF3) or a reset restored the default: the next
 * report may go at once and the new period starts the grid from there. */
static void aux_retune(void)
{
    g_aux_next_tsc = 0;
}

static BOOLEAN aux_pending(void)
{
    return mouse_dev_has_data() ||
           mouse_state.delayed_dx || mouse_state.delayed_dy || mouse_state.delayed_dz;
}

/* 원샷 지연의 하한.  PS/2 바이트 하나가 선 위에서 ≈1 ms 라 격자를 µs 로 맞출 뜻이 없고, 휠은 122 µs 미만
 * 등록을 «빠른 주기» 로 경고한다(timer.c FAST register).  늦어진 만큼은 쌓이지 않는다 — 격자는 앞 격자점에서 잇는다. */
#define AUX_ARM_MIN_US 250u
static void aux_arm(UINT64 delay_us)
{
    if (g_aux_timer >= 0) return;          /* 이미 걸려 있다 — 그 발화가 다시 본다 */
    g_aux_timer = timer_register_bsp(i8042_aux_tick, NULL, delay_us > AUX_ARM_MIN_US ? delay_us : AUX_ARM_MIN_US);
}

/* Service the aux channel: pull data from mouse_dev, create packets */
static void i8042_service_aux(void)
{
    if (mouse_state.mode != MOUSE_MODE_STREAM)
        return;
    if (!mouse_state.enable)
        return;
    if (!i8042.aux_enabled)
        return;

    UINT64 now = guest_now();
    if (now >= g_aux_next_tsc) {
        if (create_mouse_packet(FALSE)) {
            aux_auto_note(now);            /* §mouse-auto — before the period is read */
            UINT64 p = aux_period_tsc();
            g_aux_next_tsc = (g_aux_next_tsc && now - g_aux_next_tsc < p) ? g_aux_next_tsc + p : now + p;
        } else if (aux_pending()) {
            aux_arm(1000);                 /* 앞 패킷이 아직 큐에 — 페이서가 비우는 대로 (≈1 바이트) */
            return;
        }
    }
    if (aux_pending()) {
        UINT64 d = g_aux_next_tsc > now ? g_aux_next_tsc - now : 0;
        aux_arm(d / (tsc_per_us ? tsc_per_us : 1ull));
    }
}

/* ================================================================== */
/* Drain kbd_dev buffer into i8042 queue                               */
/* ================================================================== */

/* §quiesce — 이 둘은 present/입력 워커에서 불리고 **게스트 i8042 상태**를 바꾼다.
 * 스냅샷이 「정숙 ack」을 받으려면 여기도 게이트 안이어야 한다(guest/quiesce.h).
 * ★게이트는 i8042 락 «바깥» 이다 — 안쪽에 두면 워커가 장치 락을 쥔 채 게이트에서
 * 잠들고, 그 락을 원하는 정지자와 맞물려 교착이 된다. */
static void i8042_drain_kbd_dev(void)
{
    guest_dev_enter();
    lock_t lk;
    lock_acquire(&lk);
    UINT8 sc;
    while (kbd_dev_get_scancode(&sc))
        i8042_process_scancode(sc);
    lock_release(&lk);
    guest_dev_leave();
}

/* Locked wrapper for the input-router aux drain — mirrors i8042_drain_kbd_dev.
 * The router calls this from the input/SDL worker thread holding NO i8042 lock,
 * concurrently with the BSP typematic tick which services the same aux channel
 * under i8042_mtx.  Without this lock the two paths raced on queue_push(auxq)
 * and the delayed_dx/dy accumulator, double-enqueuing a mouse packet (seen as
 * AUXENQ a=0,0,1,1,2,2 in the ring) and shifting the guest's 3-byte PS/2 packet
 * phase by one — a permanent mouse corruption once a down-move dy=0xFx (bit3
 * set) lands as a phantom byte0.  typematic_tick calls the unlocked core
 * i8042_service_aux directly since it already holds the (non-recursive) mutex;
 * re-locking there would self-deadlock. */
static void i8042_drain_aux(void)
{
    guest_dev_enter();              /* §quiesce — 락 «바깥» (위 주석) */
    lock_t lk;
    lock_acquire(&lk);
    i8042_service_aux();
    lock_release(&lk);
    guest_dev_leave();
}

/* ================================================================== */
/* Typematic timer callback (BSP, ~4ms resolution)                     */
/* ================================================================== */

static void typematic_emit(void)
{
    UINT16 key = kbd_state.last_make;
    if (key == 0) return;

    /* Flow control: never let an auto-repeat fill the last slots of outq.
     * Real key events (especially a key-UP break) must always have room — a
     * dropped break is what leaves the guest stuck "key held".  A real PS/2
     * keyboard likewise stops clocking typematic out while the controller
     * buffer is full.  Reserve a few slots (E0-extended repeat needs 2). */
    if (i8042.outq.count >= I8042_QUEUE_SIZE - 4)
        return;

    /* Same wire path as the original make — a repeat that skipped the set
     * rendering would arrive in a different encoding than the press. */
    if (key & 0x0100) {
        kbd_wire_emit_sc(0xE0);
        kbd_wire_emit_sc((UINT8)(key & 0xFF));
    } else {
        kbd_wire_emit_sc((UINT8)key);
    }
    /* No explicit raise — pacer transfers the head byte and sparks. */
}

static void i8042_typematic_tick(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;

    lock_t lk;
    lock_acquire(&lk);

    if (kbd_state.last_make == 0) {
        lock_release(&lk);
        return;
    }

    /* Authoritative physical-key gate.  last_make tracks the host scancode BYTE
     * stream; the matching break (key-up) may not have been PROCESSED yet — it is
     * usually just in flight (still in the kbd sc_queue / i8042 outq) when this
     * 4 ms BSP tick fires, since the break is drained on the input/present path.
     * kbd_dev's pressed-bitmap is written straight from the host key events (no
     * queue), so if the key is no longer physically held, stop repeating now and
     * let the real break deliver on its own.  This is the NORMAL key-release path
     * — SILENT.  (It earlier cried "dropped break?" and froze, but a capture
     * proved the break was sitting in the outq = a typematic-vs-drain RACE, not a
     * drop.  Real overflow-drops are prevented upstream in kbd_dev sc_push_seq,
     * which never drops a break.) */
    if (!kbd_dev_is_pressed(kbd_state.last_make)) {
        kbd_state.last_make = 0;
        kbd_state.in_repeat = FALSE;
        lock_release(&lk);
        return;
    }

    /* §turbo — 키를 누르고 있는 건 사람의 벽시계다: G 로 재면 짧은 탭이 반복으로 번진다 */
    UINT64 now = g_turbo ? tsc_rdtsc() : guest_now();
    UINT64 elapsed_us = (now - (g_turbo ? g_tm_press_wall : kbd_state.press_tsc)) / tsc_per_us;
    UINT64 delay_us = (UINT64)kbd_state.delay_ms * 1000;
    UINT64 rate_us  = (UINT64)kbd_state.rate_ms * 1000;

    if (!kbd_state.in_repeat) {
        if (elapsed_us >= delay_us) {
            kbd_state.in_repeat = TRUE;
            kbd_state.last_repeat_tsc = guest_now();
            g_tm_repeat_wall = tsc_rdtsc();
            typematic_emit();
        }
        lock_release(&lk);
        return;
    }

    /* Emit at most ONE repeat per due interval — never a catch-up burst.  A
     * delayed tick (vCPU busy between host_poll_events drains) must not dump a
     * backlog of phantom repeats: that floods i8042.outq, overflows it, and a
     * dropped byte can be a real key-up — the exact path to the stuck key above.
     * Real hardware doesn't replay missed typematic intervals either. */
    UINT64 since_last = (now - (g_turbo ? g_tm_repeat_wall : kbd_state.last_repeat_tsc)) / tsc_per_us;
    if (since_last >= rate_us) {
        typematic_emit();
        kbd_state.last_repeat_tsc = guest_now();
        g_tm_repeat_wall = tsc_rdtsc();
    }

    lock_release(&lk);
}

/* ================================================================== */
/* Host-side read API (for pre-VM test loops)                          */
/* ================================================================== */

BOOLEAN i8042_has_data(void)
{
    lock_t lk;
    lock_acquire(&lk);
    BOOLEAN has = i8042.outb
               || i8042.outq.count > 0
               || i8042.auxq.count > 0;
    lock_release(&lk);
    return has;
}

BOOLEAN i8042_get_data(UINT8 *out)
{
    lock_t lk;
    lock_acquire(&lk);
    BOOLEAN ok = FALSE;
    /* Consume order: staged byte first (no longer in queue), then any
     * remaining internal queue entries.  Caller is the pre-VM host-
     * side test loop — no IRQ side effects. */
    if (i8042.outb) {
        *out = i8042.auxb ? i8042.aux_out_buf : i8042.kbd_out_buf;
        if (i8042.auxb) i8042.aux_out_buf = 0;
        i8042.outb  = FALSE;
        i8042.auxb  = FALSE;
        ok = TRUE;
    } else if (i8042.outq.count > 0) {
        ok = queue_pop(&i8042.outq, out);
    } else if (i8042.auxq.count > 0) {
        ok = queue_pop(&i8042.auxq, out);
    }
    lock_release(&lk);
    return ok;
}

/* ================================================================== */
/* UI pause boundary helpers                                           */
/* ================================================================== */

void i8042_flush_kbd_outq(void)
{
    lock_t lk;
    lock_acquire(&lk);
    i8r_rec(I8R_KBDFLUSH, i8042.outq.count, i8042.outb && !i8042.auxb, 0);
    i8042.outq.head    = 0;
    i8042.outq.tail    = 0;
    i8042.outq.count   = 0;
    i8042.outq.sc_mask = 0;
    /* If the currently-staged byte is from kbd, drop it too. */
    if (i8042.outb && !i8042.auxb) {
        i8042.outb = FALSE;
        /* Aux could still have a pending byte — let pacer promote. */
    }

    /* Typematic 상태도 함께 리셋 — UI 진입 시 inject_kbd_byte 로 break 를
     * 직접 outq 에 push 하느라 process_scancode 를 거치지 않아 last_make 가
     * "pause 직전 마지막 make" (예: hotkey 의 Alt) 로 남는다.  pause 가
     * 끝나고 typematic_tick 이 첫 발화하면 그 stale 키의 make 가 게스트로
     * 다시 흘러 가 phantom held 상태가 된다.  재개 후엔 사용자의 다음 실제
     * 키 입력이 process_scancode 를 통해 typematic 을 새로 세팅하므로 여기서
     * 0 으로 비워 두는 게 정답. */
    kbd_state.last_make       = 0;
    kbd_state.in_e0           = FALSE;
    kbd_state.in_repeat       = FALSE;
    kbd_state.press_tsc       = 0;
    kbd_state.last_repeat_tsc = 0;
    lock_release(&lk);
}

void i8042_flush_aux_outq(void)
{
    lock_t lk;
    lock_acquire(&lk);
    i8r_rec(I8R_AUXFLUSH, i8042.auxq.count, i8042.outb && i8042.auxb, 0);
    mlat_flush();                          /* §mouse-lat — byte indices restart */
    i8042.auxq.head  = 0;
    i8042.auxq.tail  = 0;
    i8042.auxq.count = 0;
    /* If the staged byte is from aux, drop it too. */
    if (i8042.outb && i8042.auxb) {
        i8042.outb        = FALSE;
        i8042.auxb        = FALSE;
        i8042.aux_out_buf = 0;
    }
    lock_release(&lk);
}

/* Inject one keyboard SCANCODE byte (UI release replay, console `keysnap`).
 * Tagged as scancode data so the guest-held ledger tracks it. */
void i8042_inject_kbd_byte(UINT8 sc)
{
    lock_t lk;
    lock_acquire(&lk);
    /* Callers hand us a SET-1 byte (that is what KBD_KEY_* labels are), so
     * it goes through the same render+translate path as a real key. */
    kbd_wire_emit_sc(sc);
    lock_release(&lk);
}

/* Resume-path replay of the releases the saving host owed the guest.
 *
 * Everything about the ordering here is deliberate:
 *
 *  · The batch goes at the FRONT.  These releases describe the machine BEFORE
 *    anything else that is queued, so the guest must see them first.
 *  · A KEYBOARD byte already staged in the OBF is demoted back to the head of
 *    the queue first, so the batch gets ahead of THAT too.  A front-insert into
 *    the queue alone cannot jump the staging slot, and `keysnap` — the tool that
 *    bakes an interactive keystroke into a repro asset — parks its key exactly
 *    there.  Measured 2026-08-12: without the demotion the baked ENTER was read
 *    out first, i.e. while the modifier was still phantom-held, so it arrived as
 *    Ctrl+ENTER and the app discarded it.  Demoting preserves the key (it is
 *    still delivered, just after the releases), which is what keysnap promises.
 *    An AUX byte is left alone — different channel, different queue.
 *  · Then one pump, and re-assert the INT the staged byte implies: we run inside
 *    the snapshot-load window where the ordinary spark is dropped on purpose.
 *
 * Safe to un-stage here because the restored guest has not executed yet. */
void i8042_replay_release_batch(const UINT8 *sc, UINTN n)
{
    if (!sc || !n) return;
    lock_t lk;
    lock_acquire(&lk);
    if (i8042.outb && !i8042.auxb) {
        queue_push_front_tagged(&i8042.outq, i8042.kbd_out_buf, i8042.outb_is_sc);
        i8042.outb = FALSE;
    }
    for (UINTN i = n; i-- > 0; )
        queue_push_front_tagged(&i8042.outq, sc[i], TRUE);
    g_relgap_n = g_relgap_left = (UINT32)n;   /* §relgap — key-event gap between these */
    (void)i8042_pump_one();
    lock_release(&lk);
    i8042_reassert_obf_irq();
}

/* Re-assert the INT line that a full OBF implies.
 *
 * Resume-path only, and it exists because the ordinary spark is deliberately
 * swallowed there: g_pic_load_freeze drops every async latch across the whole
 * load→first-instruction window so the restored IRR stays faithful.  A byte
 * sitting in the OBF is not an async event though — it is a LEVEL condition of
 * the machine being restored, and leaving it unlatched strands the byte (nothing
 * can pump past a full OBF, so the guest's next bare 0x60 poll eats it outside
 * INT 09h).  Callers: i8042_snap_load, for an OBF restored full; snapshot.c,
 * after replaying the saving host's pending key releases.
 *
 * Lock-free on purpose — both callers run on the resume path with the guest
 * stopped and no device threads racing. */
void i8042_reassert_obf_irq(void)
{
    if (!i8042.outb) return;
    if (i8042.auxb) { if (i8042.cmd_byte & 0x02) gsi_spark_restore(IRQ_MOUSE); }
    else            { if (i8042.cmd_byte & 0x01) gsi_spark_restore(IRQ_KBD);   }
}

void i8042_raise_kbd_irq_now(void)
{
    lock_t lk;
    lock_acquire(&lk);
    BOOLEAN sparked = i8042_pump_one();
    /* §pacer-on-demand — 자기 해제.  `i8042_pump_one()` 은 바이트를 뺐을 때만
     * pacer_sync() 를 부른다(pop 경로).  큐가 이미 빈 채로 틱이 돌면 아무도
     * 안 부르므로 페이서가 영영 안 떨어진다 — 여기서 한 번 더 부른다. */
    pacer_sync();
    lock_release(&lk);
    (void)sparked;
}

/* Periodic pacer (BSP timer).  Moves one byte from the internal queue
 * into the output staging slot if free, sparking IRQ1/12 on transfer.
 * The 1 ms tick approximates PS/2 serial wire timing (~870 µs per
 * byte) and matches Bochs's serial_delay-based pacing — see Bochs
 * iodev/keyboard.cc:1144 periodic(). */
/* §sample-rate — the mouse's own report clock.  Separate from the 4 ms
 * typematic tick (a KEYBOARD timer whose period has nothing to do with the
 * mouse) so the cadence is the guest's programmed one and can be retuned. */
static void i8042_aux_tick(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    lock_t lk;
    lock_acquire(&lk);
    if (g_aux_timer >= 0) { timer_unregister(g_aux_timer); g_aux_timer = -1; }   /* 원샷 */
    i8042_service_aux();
    lock_release(&lk);
}

static void i8042_pacer_tick(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;
    /* Lock-free prologue: service a deferred ring dump requested by an
     * auto-dump trigger (which fired from inside i8042_mtx and so could not
     * dump itself).  i8042_ring_dump() locks only for its brief snapshot then
     * prints unlocked — safe here because we hold no lock yet. */
    if (i8r_dump_req) {
        i8r_dump_req = 0;
        i8042_ring_dump();
    }
    lock_t lk;
    lock_acquire(&lk);
    BOOLEAN sparked = i8042_pump_one();
    lock_release(&lk);
    (void)sparked;
}

/* ================================================================== */
/* I/O port callbacks                                                  */
/* ================================================================== */

static UINT8 i8042_io_read(UINT16 port)
{
    lock_t lk;
    lock_acquire(&lk);
    UINT8 val;
    switch (port) {
    case 0x60: val = i8042_read_data(); break;
    case 0x64: val = i8042_read_status(); break;
    default:   val = 0xFF; break;
    }
    lock_release(&lk);
    return val;
}

static void i8042_io_write(UINT16 port, UINT8 val)
{
    lock_t lk;
    lock_acquire(&lk);
    /* §ibf — arm BEFORE the handler runs, so the ordering matches hardware:
     * IBF goes up on the write, and anything the command stages into OBF
     * happens after the controller has fetched the byte (see i8042_pump_one). */
    if (port == 0x60 || port == 0x64)
        i8042_ibf_set();
    switch (port) {
    case 0x60: i8042.c_d = FALSE; i8042_write_data(val); break;
    case 0x64: i8042.c_d = TRUE;  i8042_write_cmd(val);  break;
    default: break;
    }
    lock_release(&lk);
}

void i8042_ioport_init(void)
{
    /* i8042 PS/2 controller: byte-only.  0x60 = data rw, 0x64 =
     * status (read) / command (write). */
    ioport_set_read8 (0x60, i8042_io_read);
    ioport_set_write8(0x60, i8042_io_write);
    ioport_set_read8 (0x64, i8042_io_read);
    ioport_set_write8(0x64, i8042_io_write);

    /* Register guest-path drain hooks with the input router.  The
     * router is the single subscriber to kbd_dev/mouse_dev notifies
     * and calls these only when the hypervisor UI is not active. */
    input_router_set_guest_drains(i8042_drain_kbd_dev, i8042_drain_aux);

    /* §lazy-tick (DESIGN-GUEST-TIMER §2.1 P3b) — 이 셋은 «급하지 않다».
     *
     * 대부분의 발화에서 하는 일이 없고(큐가 비어 있다), 일이 있을 때 만드는 것은
     * IRQ 엣지인데 그 순간 `pic_spark_irq` 가 스스로 vCPU 를 부른다.  그런데도
     * 발화마다 vCPU 를 KVM_RUN 에서 끌어내면 — 셋을 합쳐 초당 ~1350 번 —
     * 게스트의 «프레임 내부» 타이밍이 그만큼 흔들린다.  실측(2026-08-17, SR
     * CREDITS): 게스트가 귀선을 본 뒤 스크롤 레지스터를 쓰기까지의 흔들림이
     * 커져 스크롤 두 소비 지점의 경계를 프레임마다 넘나들었다 = 가로 진동.
     *
     * lazy 로 표시하면 큐에는 그대로(순서대로) 실리고, vCPU 가 어차피 나오는
     * 다음 지점에서 돈다.  사람 손가락 규모의 지연은 여기서 무의미하다. */

    /* Typematic repeat timer (4ms = 4000us, BSP only) */
    timer_set_lazy(timer_register_bsp(i8042_typematic_tick, NULL, 4000), TRUE);

    /* Mouse report clock — a one-shot armed on demand (§sample-rate). */

    /* Output-buffer pacer: clock one byte at a time from the kbd/mouse
     * internal queues onto port 0x60.  ~1 ms approximates a real PS/2
     * serial cycle (~870 µs) and is the keystone of chained-INT-09h
     * correctness — keeps successive scancodes in separate IRQ entries
     * so PoP1's hook receives every byte before SeaBIOS handle_09
     * consumes the next one.
     *
     * ★이것만 등록이 «고정» 이 아니다 — §pacer-lazy·§pacer-on-demand 참조.
     * 유휴일 땐 떼어 두고, 큐에 실을 것이 생기면 급함으로 단다.  pacer_sync() 가
     * enqueue/pop 마다 맞춘다. */
    {
        /* §ibf — 창 폭(µs).  0 = 세우지 않음(옛 동작 = Bochs/QEMU). */
        const char *ibf = getenv("I8042_IBF_US");
        if (ibf && *ibf) {
            g_ibf_us = (UINT64)strtoull(ibf, NULL, 0);
            serial_printf("[i8042] I8042_IBF_US=%u — IBF 창 %s\n",
                          (UINT64)g_ibf_us,
                          g_ibf_us ? "재설정" : "꺼짐(옛 동작)");
        }
        /* §pacer-on-demand — 부팅 직후는 큐가 비어 있어 달지 않는다.  첫 enqueue 의
         * pacer_sync() 가 그때 등록한다. */
    }
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* Full state — kbd queue, aux queue, controller flags, mouse device   *
 * state, kbd typematic (sans TSCs).  TSC fields are intentionally     *
 * dropped: load resets typematic to "no key held" since the post-load *
 * user is unlikely to be holding a physical key, and even if so the   *
 * typematic state machine recovers on the next make/break event.      */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    /* Keyboard output FIFO */
    UINT8  outq_buf[32];
    UINT8  outq_head;
    UINT8  outq_tail;
    UINT8  outq_count;

    /* Mouse aux FIFO */
    UINT8  auxq_buf[32];
    UINT8  auxq_head;
    UINT8  auxq_tail;
    UINT8  auxq_count;

    /* Controller */
    UINT8  cmd_byte;
    UINT8  expecting_data;     /* BOOLEAN */
    UINT8  pending_cmd;
    UINT8  kbd_enabled;        /* BOOLEAN */
    UINT8  scan_set;           /* keyboard device scancode set (1/2/3) */
    UINT8  aux_enabled;        /* BOOLEAN */
    UINT8  auxb;               /* BOOLEAN: output buffer holds aux byte */

    /* Mouse device */
    UINT8  m_sample_rate;
    UINT8  m_resolution_cpmm;
    UINT8  m_scaling;
    UINT8  m_mode;
    UINT8  m_saved_mode;
    UINT8  m_enable;           /* BOOLEAN */
    UINT8  m_button_status;
    INT16  m_delayed_dx;
    INT16  m_delayed_dy;
    INT8   m_delayed_dz;
    UINT8  m_im_request;
    UINT8  m_im_mode;          /* BOOLEAN */
    UINT8  m_expecting_param;

    /* Keyboard typematic (TSC fields excluded — re-anchored on load) */
    UINT16 kbd_last_make;
    UINT32 kbd_delay_ms;
    UINT32 kbd_rate_ms;
    UINT8  kbd_in_e0;          /* BOOLEAN */

    /* Output staging (added with Bochs-style 2-stage refactor) */
    UINT8  outb;               /* BOOLEAN */
    UINT8  kbd_out_buf;
    UINT8  aux_out_buf;

    /* Controller-response channel */
    UINT8  ctrl_response_pending;  /* BOOLEAN */
    UINT8  ctrl_response_val;

    /* Output port (P2) — bit 1 is an A20 source, so it is guest-visible state. */
    UINT8  p2;

    /* §kbc-scratch — 8042 internal RAM (commands 0x20-0x3F read, 0x60-0x7F
     * write).  Index 0 is the command byte, carried above as cmd_byte; the
     * array's slot 0 is unused and always zero so the two never disagree. */
    UINT8  ram[32];
} i8042_snap_v1_t;

#define I8042_SNAP_SIZE  ((UINT32)sizeof(i8042_snap_v1_t))

static UINT32 i8042_snap_size_fn(void) { return I8042_SNAP_SIZE; }

static void i8042_snap_save(void *buf)
{
    i8042_snap_v1_t *s = (i8042_snap_v1_t *)buf;
    /* §canonical (com.c 의 같은 주석) — 링을 «가장 오래된 것부터» 선형으로,
     * head = 0, 큐 밖은 0.  배열을 통째로 베끼면 다 읽어간 뒤의 옛 바이트와
     * head 위치까지 실려, 같은 상태인데도 상대 축과 페이로드가 갈린다.
     * 로더는 head/tail 을 그대로 읽으므로 이 인코딩과 호환된다. */
    for (UINT8 i = 0; i < 32; i++)
        s->outq_buf[i] = (i < i8042.outq.count)
                       ? i8042.outq.buf[(i8042.outq.head + i) % I8042_QUEUE_SIZE] : 0;
    s->outq_head  = 0;
    s->outq_tail  = i8042.outq.count;
    s->outq_count = i8042.outq.count;
    for (UINT8 i = 0; i < 32; i++)
        s->auxq_buf[i] = (i < i8042.auxq.count)
                       ? i8042.auxq.buf[(i8042.auxq.head + i) % I8042_QUEUE_SIZE] : 0;
    s->auxq_head  = 0;
    s->auxq_tail  = i8042.auxq.count;
    s->auxq_count = i8042.auxq.count;

    s->cmd_byte       = i8042.cmd_byte;
    s->scan_set       = i8042.scan_set;
    s->expecting_data = i8042.expecting_data ? 1 : 0;
    s->pending_cmd    = i8042.pending_cmd;
    s->kbd_enabled    = i8042.kbd_enabled ? 1 : 0;
    s->aux_enabled    = i8042.aux_enabled ? 1 : 0;
    s->auxb           = i8042.auxb        ? 1 : 0;

    s->m_sample_rate     = mouse_state.sample_rate;
    s->m_resolution_cpmm = mouse_state.resolution_cpmm;
    s->m_scaling         = mouse_state.scaling;
    s->m_mode            = mouse_state.mode;
    s->m_saved_mode      = mouse_state.saved_mode;
    s->m_enable          = mouse_state.enable ? 1 : 0;
    s->m_button_status   = mouse_state.button_status;
    s->m_delayed_dx      = mouse_state.delayed_dx;
    s->m_delayed_dy      = mouse_state.delayed_dy;
    s->m_delayed_dz      = mouse_state.delayed_dz;
    s->m_im_request      = 0;          /* retired field — detection history is not state worth carrying */
    s->m_im_mode         = mouse_state.im_mode ? 1 : 0;
    s->m_expecting_param = mouse_state.expecting_param;

    s->kbd_last_make = kbd_state.last_make;
    s->kbd_delay_ms  = kbd_state.delay_ms;
    s->kbd_rate_ms   = kbd_state.rate_ms;
    s->kbd_in_e0     = kbd_state.in_e0 ? 1 : 0;

    s->outb        = i8042.outb ? 1 : 0;
    s->kbd_out_buf = i8042.kbd_out_buf;
    s->aux_out_buf = i8042.aux_out_buf;

    s->ctrl_response_pending = i8042.ctrl_response_pending ? 1 : 0;
    s->ctrl_response_val     = i8042.ctrl_response_val;
    s->p2                    = i8042.p2;
    for (UINTN i = 0; i < 32; i++) s->ram[i] = i8042.ram[i];
}

static EFI_STATUS i8042_snap_load(const void *buf, UINT32 size)
{
    if (size != I8042_SNAP_SIZE) return EFI_COMPROMISED_DATA;
    const i8042_snap_v1_t *s = (const i8042_snap_v1_t *)buf;
    i8r_rec(I8R_SNAPLOAD, 0, 0, 0);

    /* §ibf — the window belongs to the machine being replaced, and the payload
     * has no room for it (the layout is the exchange schema the 86Box fork
     * mirrors — osa_i8042_t — so it cannot grow here alone).  A load is a
     * quiescent point: land with IBF down rather than inherit a window. */
    g_ibf_clear_tsc = 0;

    for (UINT8 i = 0; i < 32; i++) i8042.outq.buf[i] = s->outq_buf[i];
    i8042.outq.head    = s->outq_head;
    i8042.outq.tail    = s->outq_tail;
    i8042.outq.count   = s->outq_count;
    i8042.outq.sc_mask = 0;   /* untagged on purpose — see i8042_queue_t */
    for (UINT8 i = 0; i < 32; i++) i8042.auxq.buf[i] = s->auxq_buf[i];
    i8042.auxq.head  = s->auxq_head;
    i8042.auxq.tail  = s->auxq_tail;
    i8042.auxq.count = s->auxq_count;

    i8042.cmd_byte       = s->cmd_byte;
    /* Pre-scanset snapshots do not carry this; the migration tool seeds 2
     * (the power-on set), which is what those machines were running. */
    i8042.scan_set       = s->scan_set ? s->scan_set : 2;
    i8042.expecting_data = s->expecting_data ? TRUE : FALSE;
    i8042.pending_cmd    = s->pending_cmd;
    i8042.kbd_enabled    = s->kbd_enabled ? TRUE : FALSE;
    i8042.aux_enabled    = s->aux_enabled ? TRUE : FALSE;
    i8042.auxb           = s->auxb        ? TRUE : FALSE;

    mouse_state.sample_rate     = s->m_sample_rate;
    mouse_state.resolution_cpmm = s->m_resolution_cpmm; mouse_dev_set_guest_cpmm(mouse_state.resolution_cpmm);
    mouse_state.scaling         = s->m_scaling;
    mouse_state.mode            = s->m_mode;
    mouse_state.saved_mode      = s->m_saved_mode;
    mouse_state.enable          = s->m_enable ? TRUE : FALSE;
    mouse_state.button_status   = s->m_button_status;
    mouse_state.delayed_dx      = s->m_delayed_dx;
    mouse_state.delayed_dy      = s->m_delayed_dy;
    mouse_state.delayed_dz      = s->m_delayed_dz;
    __builtin_memset(mouse_state.im_hist, 0, sizeof mouse_state.im_hist);
    mouse_state.im_mode         = s->m_im_mode ? TRUE : FALSE;
    mouse_state.expecting_param = s->m_expecting_param;

    kbd_state.delay_ms  = s->kbd_delay_ms;
    kbd_state.rate_ms   = s->kbd_rate_ms;

    /* Park typematic in a true "no key held" state.  last_make /
     * in_e0 from the saved struct are intentionally NOT restored:
     * combined with press_tsc=0 below, a non-zero last_make would
     * make the very first typematic_tick see elapsed = tsc_now (huge)
     * and immediately enter repeat phase — flooding the outq with
     * phantom scancodes (the Quick Save hotkey is Ctrl+Alt+Insert,
     * so the saver's last_make is typically Alt 0x38).  An orphan
     * in_e0=TRUE would similarly corrupt the next fresh make code
     * by tagging it as E0-prefixed. */
    kbd_state.last_make       = 0;
    kbd_state.in_e0           = FALSE;
    kbd_state.press_tsc       = 0;
    kbd_state.last_repeat_tsc = 0;
    kbd_state.in_repeat       = FALSE;

    i8042.outb        = s->outb ? TRUE : FALSE;
    i8042.outb_is_sc  = FALSE;   /* untagged on purpose — see i8042_queue_t */
    i8042.kbd_out_buf = s->kbd_out_buf;
    i8042.aux_out_buf = s->aux_out_buf;

    i8042.ctrl_response_pending = s->ctrl_response_pending ? TRUE : FALSE;
    i8042.ctrl_response_val     = s->ctrl_response_val;
    /* A20 is guest-visible state: put this source back into the shared gate,
     * or a resumed guest wakes with the gate closed (the module's power-on
     * position) while its XMS manager believes it is open. */
    i8042.p2                    = s->p2;
    for (UINTN i = 0; i < 32; i++) i8042.ram[i] = s->ram[i];
    a20_set_kbc((i8042.p2 & 0x02) != 0);

    /* ★OBF full ⇒ the KBC's INT line is asserted.  That is a LEVEL condition of
     * the saved machine; the PIC's edge-latched IRR cannot carry it across a
     * save, so restoring the staging slot alone leaves the byte with no
     * interrupt behind it.  Nothing can ever pump past it either — pump_one
     * refuses while outb is set — so the byte waits for whatever polls 0x60
     * next, which is not necessarily the interrupt handler.  Measured
     * 2026-08-12: the restored L Ctrl break was eaten by a bare poll right after
     * SNAPLOAD and the resumed guest kept reading Enter as Ctrl+Enter.
     * Re-assert unconditionally (subject only to the guest's own IRQ enable
     * bits) via the restore entry point, which is exempt from the load-window
     * freeze — see pic_spark_irq_restore. */
    i8042_reassert_obf_irq();

    /* Keys the SAVING host still owed its guest a release for are replayed by
     * snapshot.c after the whole device stream — from kbd_dev's own snapshotted
     * set, so it lands on top of the queue restored above rather than under it,
     * and so the decision never has to be guessed back out of guest RAM. */

    return EFI_SUCCESS;
}

static snapshot_device_ops_t i8042_snap_ops = {
    .name        = "i8042",
    .magic       = 0x32343038U,    /* '8042' */
    .version     = 4,             /* v4 +scan_set (KBC 변환 계층); v3 +ram[32]
                                   * (§kbc-scratch); v2 +p2 (A20 source). */
    .size        = i8042_snap_size_fn,
    .fingerprint = NULL,
    .save        = i8042_snap_save,
    .load        = i8042_snap_load,
};

/* ================================================================== */
/* Diagnostic ring dump (chk-cmd i8042-ring)                           */
/* ================================================================== */

void i8042_ring_dump(void)
{
    /* Copy under the lock, print unlocked — a full dump is ~1k serial
     * lines and must not hold the global lock for that long. */
    static i8r_ev_t snap[I8R_N];
    UINT32 total;
    UINT8  st_outb, st_auxb, st_kbuf, st_abuf, st_oq, st_aq, st_crp, st_crv;
    UINT8  st_exp, st_pend, st_cmdb, st_men, st_mmode, st_mexp;

    lock_t lk;
    lock_acquire(&lk);
    total = i8r_total;
    for (UINT32 i = 0; i < I8R_N; i++) snap[i] = i8r_ring[i];
    st_outb  = i8042.outb;          st_auxb = i8042.auxb;
    st_kbuf  = i8042.kbd_out_buf;   st_abuf = i8042.aux_out_buf;
    st_oq    = i8042.outq.count;    st_aq   = i8042.auxq.count;
    st_crp   = i8042.ctrl_response_pending;
    st_crv   = i8042.ctrl_response_val;
    st_exp   = i8042.expecting_data;
    st_pend  = i8042.pending_cmd;   st_cmdb = i8042.cmd_byte;
    st_men   = mouse_state.enable;  st_mmode = mouse_state.mode;
    st_mexp  = mouse_state.expecting_param;
    lock_release(&lk);

    static const char *const nm[] = {
        "?", "CMD64", "DATA60", "MOUSECMD", "KBDENQ", "AUXENQ",
        "CTRLRESP", "PUMP", "READ60", "KBDFLUSH", "AUXFLUSH", "SNAPLOAD", "IRQINJ",
    };

    UINT32 n     = (total > I8R_N) ? I8R_N : total;
    UINT32 start = total - n;
    serial_printf("[i8042-ring] total=%d showing=%d (oldest first)\n",
                  (UINT64)total, (UINT64)n);
    UINT32 prev_t = n ? snap[start % I8R_N].t_us : 0;
    for (UINT32 i = start; i < total; i++) {
        const i8r_ev_t *e = &snap[i % I8R_N];
        serial_printf("[i8r] #%d t=%d +%d %s val=%x a=%x b=%x\n",
                      (UINT64)i, (UINT64)e->t_us,
                      (UINT64)(UINT32)(e->t_us - prev_t),
                      nm[e->type <= I8R_IRQINJ ? e->type : 0],
                      (UINT64)e->val, (UINT64)e->a, (UINT64)e->b);
        prev_t = e->t_us;
    }
    serial_printf("[i8042-ring] state: outb=%d auxb=%d kbuf=%x abuf=%x "
                  "outq=%d auxq=%d ctrlresp=%d/%x exp_data=%d pend=%x "
                  "cmdbyte=%x | mouse en=%d mode=%d exp_param=%x\n",
                  (UINT64)st_outb, (UINT64)st_auxb, (UINT64)st_kbuf,
                  (UINT64)st_abuf, (UINT64)st_oq, (UINT64)st_aq,
                  (UINT64)st_crp, (UINT64)st_crv, (UINT64)st_exp,
                  (UINT64)st_pend, (UINT64)st_cmdb, (UINT64)st_men,
                  (UINT64)st_mmode, (UINT64)st_mexp);
}

/* ------------------------------------------------------------------ */
/* Binary file dump — mirror of irqev_dump_file (guest/debug/irqev.c).  */
/* ------------------------------------------------------------------ */
/* The serial i8042_ring_dump() is unusable at I8R_N=32768 (tens of thousands
 * of lines to scrape off the console).  This stages a fixed header + the raw
 * ring into a static buffer and writes it to the META partition, decoded by
 * tools/decode-i8042.py into the same "[i8r] #N ..." text.  The ring is a
 * circular buffer: we write it verbatim plus the lifetime `total`, and the
 * decoder reorders (start = total - min(total, ring_size)).  Snapshot under
 * the lock (concurrent mtx-held pump/read + lock-free injection note), write
 * unlocked. */
typedef struct __attribute__((packed)) {
    char   magic[4];     /* "I842" */
    UINT32 version;      /* 1 */
    UINT32 rec_size;     /* sizeof(i8r_ev_t) */
    UINT32 ring_size;    /* I8R_N */
    UINT64 total;        /* lifetime event count (for wrap reorder) */
    /* controller/mouse state at dump time (same fields as the serial trailer) */
    UINT8  outb, auxb, kbuf, abuf, oq, aq, crp, crv;
    UINT8  exp, pend, cmdb, men, mmode, mexp;
    UINT8  _pad[2];
} i8042_dump_hdr_t;

static UINT8 i8042_dumpbuf[sizeof(i8042_dump_hdr_t) + sizeof(i8r_ring)];

void i8042_ring_dump_file_path(const char *path)
{
    i8042_dump_hdr_t *h = (i8042_dump_hdr_t *)i8042_dumpbuf;
    i8r_ev_t *payload = (i8r_ev_t *)(i8042_dumpbuf + sizeof(i8042_dump_hdr_t));

    lock_t lk;
    lock_acquire(&lk);
    h->magic[0] = 'I'; h->magic[1] = '8'; h->magic[2] = '4'; h->magic[3] = '2';
    h->version   = 1;
    h->rec_size  = (UINT32)sizeof(i8r_ev_t);
    h->ring_size = I8R_N;
    h->total     = i8r_total;
    for (UINT32 i = 0; i < I8R_N; i++) payload[i] = i8r_ring[i];
    h->outb = i8042.outb;          h->auxb = i8042.auxb;
    h->kbuf = i8042.kbd_out_buf;   h->abuf = i8042.aux_out_buf;
    h->oq   = (UINT8)i8042.outq.count; h->aq = (UINT8)i8042.auxq.count;
    h->crp  = i8042.ctrl_response_pending;
    h->crv  = i8042.ctrl_response_val;
    h->exp  = i8042.expecting_data;
    h->pend = i8042.pending_cmd;   h->cmdb = i8042.cmd_byte;
    h->men  = mouse_state.enable;  h->mmode = mouse_state.mode;
    h->mexp = mouse_state.expecting_param;
    h->_pad[0] = h->_pad[1] = 0;
    lock_release(&lk);

    UINTN off = sizeof(i8042_dump_hdr_t) + (UINTN)I8R_N * sizeof(i8r_ev_t);
    EFI_STATUS st = meta_write_file(path, i8042_dumpbuf, off);
    UINT32 n = (h->total > I8R_N) ? I8R_N : (UINT32)h->total;
    serial_printf("[i8042-ring] dumped %d/%d events (%d bytes) -> %a st=%lx\n",
                  (UINT64)n, (UINT64)h->total, (UINT64)off, path, (UINT64)st);
}

void i8042_ring_dump_file(void) { i8042_ring_dump_file_path("/I8042.BIN"); }
