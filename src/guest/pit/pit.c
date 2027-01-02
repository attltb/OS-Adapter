/*
 * pit.c — Virtual 8254 PIT.
 *
 * CH0 (system timer, IRQ0) is fully emulated in software.  Each time
 * the guest programs an initial count we compute the exact firing
 * period and register a BSP timer callback at that cadence — so the
 * IRQ0 rate the guest sees matches precisely what it programmed, with
 * no quantization against a fixed polling interval.  The LAPIC timer
 * (driving tools/timer.c) is the host-side time source — we never
 * depend on a physical PIT IRQ reaching the IOAPIC, a path that is
 * not reliably wired on modern chipsets and is entirely absent in
 * QEMU kernel-irqchip.
 *
 * CH1 (DRAM refresh) IS modelled — not for the refresh itself (modern
 * DIMMs auto-refresh and we never touch the host PIT) but because its
 * OUT pin drives **port 0x61 bit 4**, and period BIOSes spin on that
 * bit as their I/O delay:
 *
 *     in al,0x61 / test al,0x10 / jz $-4     ; wait for the toggle
 *
 * We used to drop CH1 writes and fake bit 4 by flipping it on every
 * READ.  That makes any such loop exit immediately (so it always
 * "worked", with ~0 delay), and it left ctr[1] all-zero in the
 * snapshot payload.  An oracle that models CH1 properly then believes
 * "refresh counter is dead", freezes bit 4, and the real Award BIOS
 * never leaves the loop — measured 2026-08-11 on the 86Box axis: the
 * guest pinned at F000:ED6C on that exact instruction sequence while
 * keys piled up unread in the BIOS buffer at 40:1E.
 *
 * ∴ CH1 is programmed/counted like the others and bit 4 is DERIVED
 * from its OUT pulse parity, so the delay actually takes the time the
 * guest asked for.  ★Its phase is not carried across a snapshot: no
 * software latches CH1 (its consumers only wait for the NEXT edge), so
 * the payload reports the canonical cycle-start value and a load
 * starts a fresh cycle.  That keeps save->load->save byte-identical
 * without inventing a phase field the shared 86Box payload has no room
 * for (contrast CH0/CH2, whose phases ARE observable).
 *
 * CH2 (speaker) routes through pcspk → backend-selectable (HOST_PIT
 * passthrough or AUDIO_MIXER software synthesis, per Setup UI).
 *
 * Port 0x61 (system control port B / speaker gate) routes through
 * pcspk for the same reason.
 *
 * Control word (port 0x43):
 *   bits 7-6: channel select (00=CH0, 01=CH1, 10=CH2, 11=read-back)
 *   bits 5-4: access mode   (00=latch, 01=lo, 10=hi, 11=lo/hi)
 *   bits 3-1: mode           (000..101)
 *   bit  0  : BCD/binary     (0=binary — DOS always uses this)
 *
 * Only modes 0, 2, 3 are implemented for CH0.  These are the only
 * modes used by BIOS / DOS / Win9x / DOS games.  Mode 3 is handled
 * as mode 2 for IRQ cadence (the square-wave half-cycles aren't
 * observable from software, only the rate matters).
 *
 * Read-back command (control word bits 7-6 = 11) is intercepted and
 * applied to our virtual CH0 state.  CH1 / CH2 select bits are no-op
 * (CH1 has no tracked state; CH2 latch would need a separate pcspk
 * API and is rarely used by software — caller falls back to no value).
 *
 * Reference: Intel 82C54 datasheet, Bochs iodev/pit82c54.cc.
 */

#include "tools/hist.h"
#include <stdlib.h>          /* getenv — 노브 */
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/pit/pit.h"
#include "guest/ioport.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "guest/sound/pcspk.h"
#include "lock.h"
#include "tools/timer.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"
#include "guest/irq/kirq.h"   /* §kirq */
#include <string.h>
#include "tools/debug/test_snapshot.h"
#include "tools/snapshot.h"

/* Forward decl — definition in the snapshot section near end of file. */
static snapshot_device_ops_t pit_snap_ops;

/* driver/pit.c host-passthrough wrappers are no longer used from this
 * file — CH0 is fully emulated, CH1 is dropped, CH2 routes through pcspk. */

/* ================================================================== */
/* CH0 emulated state                                                  */
/* ================================================================== */

typedef struct {
    UINT8   mode;             /* 0..5 */
    UINT8   access;           /* 1=lo, 2=hi, 3=lo/hi */
    UINT8   wr_phase;         /* 0=next is lo, 1=next is hi (lo/hi mode) */
    UINT8   rd_phase;         /* same for reads */
    UINT8   wr_latch_lo;      /* pending low byte during lo/hi write */
    BOOLEAN latched;          /* latch command issued, read returns snapshot */
    UINT16  latched_value;
    UINT8   latched_status;   /* read-back status byte (consumed once) */
    BOOLEAN status_pending;   /* TRUE → next read returns status byte */
    UINT32  reload;           /* programmed reload (0 → 65536) */
    UINT64  cycle_start_tsc;  /* guest_now() at start of current count cycle —
                                 advanced by interval_tsc on each fire so
                                 the visible counter stays in sync with the
                                 next firing moment. */
    UINT64  interval_tsc;     /* cached TSC ticks per firing period */
    BOOLEAN running;          /* counter actively counting down */
    /* §edge-offload — IRQ0 의 엣지가 타이머 스레드에서 나가고 있는가
     * (주기 모드에서만 TRUE).  스냅샷에 안 넣는다: 등록 경로가 매번 다시
     * 정하는 파생값이라 실으면 조용히 썩는 사본이 하나 더 생긴다. */
    BOOLEAN edge_offloaded;
    UINT16  halt_count;       /* counter value frozen at ch0_halt() — read
                                 path returns this while !running, matching
                                 Intel 82C54 semantics where control-word
                                 write stops the counter without clearing
                                 its count register. */
    BOOLEAN awaiting_count;   /* between a control-word write and the
                                 initial-count load: OUT holds the forced
                                 initial state (mode 0 low, others high).
                                 NOT serialized (pit_snap_v2_t untouched);
                                 a load lands FALSE, which only misreads a
                                 guest frozen exactly mid-reprogram. */
    /* One-shot (0/1/4/5) past terminal count.  The timer is gone (one edge per
     * load), but the counter is NOT stopped: Intel 82C54 §MODE 0 — "the counter
     * continues to decrement" — so it wraps 0 → FFFF and a latch read just after
     * the IRQ shows FFxx.  `running` stays TRUE; only OUT and the timer differ. */
    BOOLEAN expired;
    int     handle;           /* registered timer handle, -1 if none */
} pit_ch0_t;

/* handle = -1 (not 0!) so pit_reset_state's "live timer present?" guard
 * doesn't unregister handle 0 (= someone else's timer) on the very first
 * call.  Triggered: present_tick lands at handle 0 in host_init now and
 * pit_dev_init runs later in guest_machine_init, so a static-zero default would
 * unregister the periodic presenter and freeze the framebuffer. */
static pit_ch0_t ch0 = { .handle = -1 };

/* Forward declarations */
static void ch0_fire(void *arg, UINT64 sched);
static BOOLEAN g_pit_kern;                                   /* §kirq (below) */
static void pit_kirq_gate(UINT8 before, UINT8 after);
static UINT16 ch0_compute_count(void);
static void ch0_arm_edge(void);   /* §edge-offload */

/* DBG_CLASSES=PITPHASE tally — see the block in the control-word path. */
static UINT64 pitp_writes, pitp_edges, pitp_fires;
static int pitp_on(void)
{
    return debug_class_is_on(DBG_CLS_PITPHASE);
}

/* Current effective reload value: 0 means 65536 per Intel 82C54. */
static UINT32 ch0_period(void)
{
    return ch0.reload ? ch0.reload : 65536;
}
UINT32 pit_ch0_period_dbg(void) { return ch0_period(); }   /* §mouse-phase log */
/* §pit-reinject-space (pic.c) — 채널 0 한 주기 (µs) */
UINT32 pit_ch0_period_us(void) { return (UINT32)(((UINT64)ch0_period() * 1000000ull) / PIT_FREQ); }

/* Mode taxonomy.
 *
 * Intel 82C54 modes split into two families by reload-from-CR cadence:
 *
 *   Periodic (Mode 2, 3 + aliases 6→2, 7→3):
 *     count register auto-reloads from inlatch at every terminal count;
 *     OUT generates a continuous waveform.  Reprogram mid-cycle latches
 *     the new value into inlatch but the running count keeps going to
 *     terminal count first.
 *
 *   One-shot (Mode 0, 1, 4, 5):
 *     count register loads from inlatch once and the counter decrements
 *     to zero; OUT does its mode-specific one-shot output and the
 *     counter stops.  Reprogram mid-cycle is a fresh restart (Mode 0/4
 *     on next CLK; Mode 1/5 on next GATE rising edge).  We don't model
 *     GATE edges, so Mode 1/5 behave as Mode 0/4 (start immediately).
 *
 * Many of our paths (fire, reload, read-count, status) need this
 * split — keep it in one place. */
static BOOLEAN ch0_is_periodic(void)
{
    return ch0.mode == 2 || ch0.mode == 3 ||
           ch0.mode == 6 || ch0.mode == 7;
}

/* Current CH0 OUT-pin level, derived lazily from TSC time — no half-period
 * timer (same pattern as pcspk's ch2_out_bit).  Consumers: the read-back
 * status bit 7 (polled) and the control-word write path below.  The only
 * ASYNCHRONOUS rising edges (terminal count) are already delivered by the
 * ch0_fire timer, so a level model evaluated at the synchronous access
 * points reproduces every observable pin event.
 *   Mode 0:   low from count load until terminal count, high after.
 *   Mode 1:   GATE-triggered one-shot (GATE unmodeled) ≈ mode 0.
 *   Mode 2:   high except a single-CLK low pulse at terminal — treat high.
 *   Mode 3:   square wave — high for the first half of the cycle, low for
 *             the second (odd reloads differ by ±½ CLK ≈ 0.4 µs; ignored).
 *   Mode 4/5: high with a single-CLK low strobe at terminal — treat high.
 * Between a control-word write and the initial-count load the pin holds the
 * forced initial state (mode 0: low, all others: high). */
static BOOLEAN ch0_out_level(void)
{
    if (ch0.awaiting_count)
        return ch0.mode != 0;
    if (!ch0.running)
        return TRUE;                  /* one-shot completed at terminal */
    switch (ch0.mode) {
    case 0: case 1:
        return ch0.expired;           /* low until terminal count, high after */
    case 3: {
        UINT64 phase = guest_now() - ch0.cycle_start_tsc;
        if (ch0.interval_tsc) phase %= ch0.interval_tsc;
        return phase < ch0.interval_tsc / 2;
    }
    default:
        return TRUE;                  /* modes 2/4/5 */
    }
}

/* ================================================================== */
/* Counter (re)programming                                             */
/* ================================================================== */

/* Unregister any pending timer and park CH0 in a halted state.
 * Called on control-word write (which halts the counter on real HW
 * until the initial count is reloaded) and on mode-0 terminal count. */
static void ch0_halt(void)
{
    /* Snapshot the live counter before stopping it.  Intel 82C54 §"Mode
     * Definitions": the count register retains its last value when the
     * control word halts counting — software that re-reads ch0 between
     * a control-word write and a new initial count load must see that
     * frozen value, not zero.  Second Reality's syncronize0 uses this
     * exact protocol as an implicit latch (out 43h, 36h followed by two
     * in al, 40h reads). */
    if (ch0.running)
        ch0.halt_count = ch0_compute_count();
    if (ch0.handle >= 0) {
        timer_unregister(ch0.handle);
        ch0.handle = -1;
    }
    ch0.running        = FALSE;
    ch0.expired        = FALSE;
    ch0.edge_offloaded = FALSE;   /* §edge-offload — 엔트리가 없으면 엣지도 없다 */
}

/* Compute the firing period from mode+reload and (re)register the
 * BSP timer.  Called on each complete initial-count load.
 *
 * Intel 82C54 §MODE behavior on count-register reload:
 *
 *   Mode 0 / 1 / 4 / 5 (one-shot family) — the new count goes into
 *     the Count Register and the counter starts decrementing from
 *     it immediately (mode 0: on next CLK; mode 1/5: on next GATE
 *     rising edge).  Re-arming with next_tsc = NOW + interval is
 *     correct.
 *
 *   Mode 2 / 3 (periodic) — the new count is latched in the input
 *     latch but the running count register continues with the old
 *     value until terminal count is reached.  The new value loads
 *     into the count register on the next reload-from-CR (at
 *     terminal count, or on a GATE rising edge).  Translation: the
 *     currently-scheduled IRQ deadline must NOT move; the new
 *     interval applies only to cycles AFTER the current one
 *     completes.
 *
 * Why mode 2/3 matters here: Second Reality's stmik player rewrites
 * the ch0 count register every ~50 ms while running at the default
 * 54.9 ms (18.2 Hz) rate.  Halt-and-restart on every write would
 * push next_tsc into the future on every rewrite and the IRQ would
 * never actually fire.  The mode-3 latch-then-finish-cycle semantics
 * is what real chips do, and it's what makes constant-rewrite
 * patterns work at all on real HW.
 *
 * (Bochs's pit82c54.cc::clock() implements this directly — mode 3
 * only set_count's from inlatch on triggerGATE/first_pass; otherwise
 * decrement continues the old value.  QEMU's userspace PIT resets
 * count_load_time on every write, but KVM's in-kernel PIT is
 * Bochs-style.  We pick the Bochs/KVM semantics — correct for any
 * guest that rewrites without expecting a restart.) */
static void ch0_reschedule(void)
{
    UINT32 period = ch0_period();

    /* interval_us = period / PIT_FREQ * 1e6, rounded to nearest µs.
     * Timer API resolution is 1 µs; clamp minimum to 1. */
    /* One-shot deadlines round UP: the IRQ may never precede terminal count.
     * Rounded to nearest, a 0x400 load (858.2 us) fired at 858 us with the
     * counter still at 1 — and Allegro's handler, which opens with
     * `read_timer() = (0x10000 - count) & 0xFFFF`, read 65535 ticks elapsed and
     * chained to the BIOS on 1152 of 1475 interrupts (EW Snake). */
    UINT64 interval_us = ch0_is_periodic()
        ? ((UINT64)period * 1000000ULL + PIT_FREQ / 2) / PIT_FREQ
        : ((UINT64)period * 1000000ULL + PIT_FREQ - 1) / PIT_FREQ;
    if (interval_us == 0) interval_us = 1;

    UINT64 new_interval_tsc = tsc_per_us * interval_us;

    /* Periodic mode (2/3/6/7) count-register rewrite while the counter is STILL running
     * — i.e. a bare count write (port 0x40) with no preceding control-word write, so
     * ch0_halt() did not stop it.  Per Intel 82C54 §MODE 2/3 the new count is latched
     * but the running count keeps decrementing to terminal; the new value loads only at
     * the next reload-from-CR (terminal count / GATE edge).  86Box (pit.c) models this
     * exactly: a data write does ctr_load() → pending latch, and ctr_set_state_1()
     * reloads only when do_reload = (mode==0) || (state==0) — never for a running
     * periodic counter.  So we must NOT move the current IRQ deadline; only the interval
     * for subsequent cycles changes.  Restarting here starves IRQ0 for any guest that
     * rewrites the count faster than the period (SDD's boot mode-probe writes ch0
     * ~550k/s with no control word → the deadline was pushed forward forever → 40:6C
     * froze → the mode-analysis tick-wait spun; SR's stmik has the same mid-cycle shape).
     * Control-word writers (syncronize / Tyrian / SR intti8) halt first (running=FALSE)
     * and fall through to the re-arm path below, so they are unaffected. */
    if (ch0_is_periodic() && ch0.running && ch0.handle >= 0) {
        if (ch0.interval_tsc != new_interval_tsc) {
            ch0.interval_tsc = new_interval_tsc;      /* next_tsc untouched */
            timer_set_interval(ch0.handle, interval_us);
        }
        ch0.awaiting_count = FALSE;
        return;
    }

    /* Fresh program (running==FALSE, after a control-word halt) or one-shot mode
     * (0/1/4/5): re-arm with deadline NOW + interval — the documented HW behavior.
     * ch0_halt() in the preceding control-word write already froze halt_count for the
     * implicit-latch read path (SR syncronize0). */
    if (ch0.handle >= 0) {
        timer_unregister(ch0.handle);
        ch0.handle = -1;
    }

    ch0.interval_tsc    = new_interval_tsc;
    ch0.cycle_start_tsc = guest_now();
    ch0.running         = TRUE;
    ch0.expired         = FALSE;
    ch0.awaiting_count  = FALSE;      /* count loaded — OUT follows the mode */
    ch0.handle          = timer_register_bsp(ch0_fire, NULL, interval_us);
    ch0_arm_edge();
}

/* §edge-offload (DESIGN-GUEST-TIMER §2.1 P3b) — IRQ0 의 «엣지» 만 타이머
 * 스레드에서 세운다.  PIC 만 만지므로 timer_set_edge 의 계약을 지킨다(ch0 상태
 * 를 안 읽는다 — 그래서 PIT 은 여전히 BSP 단독 장치다).
 *
 * ★주기 모드에만 단다.  원샷 계열(0/1/4/5)은 콜백이 `ch0_halt()` 로 자기를
 * 멈추는 것이 종료 조건인데, 엣지를 미리 내보내면 콜백이 배수되기 전까지 휠이
 * 계속 발화하며 **엣지가 여러 번 나갈 수 있다**.  원샷은 옛 경로(콜백이 스파크)
 * 그대로 두면 큐의 세대 규칙이 두 번째 발화를 버려 정확히 한 번만 나간다. */
static void ch0_edge(void *arg)
{
    (void)arg;
    gsi_spark_coalesce(IRQ_PIT);
}

static void ch0_arm_edge(void)
{
    if (ch0.handle < 0) return;
    timer_set_edge(ch0.handle, ch0_is_periodic() ? ch0_edge : NULL);
    ch0.edge_offloaded = ch0_is_periodic();
}

/* ================================================================== */
/* Timer callback — fires IRQ0 at the programmed cadence               */
/* ================================================================== */

static volatile BOOLEAN g_ktick_notify;   /* §kirq-align — a JIT → HV handoff waits for this fire */
static void ch0_fire(void *arg, UINT64 sched)
{
    (void)sched;
    if (pitp_on()) pitp_fires++;
    (void)arg;

    lock_t lk;
    lock_acquire(&lk);

    /* Sampled rate diagnostic.  Logs once per 256 fires with the
     * elapsed-time delta in two axes:
     *   - guest_us   = tsc_now() delta  (pause-aware virtual time)
     *   - host_us    = tsc_rdtsc() delta (raw real time)
     * At the default 18.2 Hz reload that's one line every ~14 s; at
     * 50 Hz one every ~5 s.  guest_us matching the programmed period
     * confirms PIT is firing on schedule.
     *
     * Interpreting the guest/host gap: the gap is the cumulative time
     * spent inside tsc_pause_begin/end blocks since the last sample.
     * No device emul holds guest time directly — this is purely the
     * cost of the diagnostic instrumentation itself (every other PIT
     * debug_printf call inside reload_complete / data_write /
     * ctrl_write contributes tsc_pause for its serial-drain).  When
     * the class is off the gap collapses to zero.
     *
     * Class-gated; zero cost when DBG_CLS_PIT off. */
    {
        static UINT32 fire_count    = 0;
        static UINT64 last_guest    = 0;
        static UINT64 last_host     = 0;
        if ((++fire_count & 0xFF) == 0) {
            UINT64 gnow      = guest_now();
            UINT64 host_now  = tsc_rdtsc();
            UINT64 guest_dt  = last_guest ? (gnow - last_guest) : 0;
            UINT64 host_dt   = last_host  ? (host_now  - last_host)  : 0;
            debug_printf(DBG_CLS_PIT,
                "ch0_fire rate count=%d guest_us_per_256=%d host_us_per_256=%d reload=%x\n",
                (UINT64)fire_count,
                guest_dt / (UINT64)tsc_per_us,
                host_dt  / (UINT64)tsc_per_us,
                (UINT64)(UINT16)ch0.reload);
            last_guest = gnow;
            last_host  = host_now;
        }
    }

    /* Per-fire diagnostic (rate measurement): one line per device-level
     * fire with the guest-time stamp, so fire intervals and the relation
     * to reload_complete events can be computed on the guest-time axis.
     * Class-gated; zero cost when DBG_CLS_PIT off. */
    debug_printf(DBG_CLS_PIT, "ch0_fire guest_us=%d reload=%x\n",
                 (UINT64)tsc_to_us(guest_now()), (UINT64)(UINT16)ch0.reload);

    /* PIT is a periodic source — host-side timer-tick catch-up can
     * call ch0_fire several times per guest period.  Use the
     * coalescing spark so a still-in-service handler isn't immediately
     * re-entered after EOI (real HW only sees one IR latch per PIT
     * period regardless of how many edges arrived during CLI).
     *
     * ★§edge-offload: 엣지가 타이머 스레드로 나가 있으면 여기서 또 세우지
     * 않는다 — 그 경우 이 콜백에 남는 일은 «나머지»(카운터 부기)뿐이다. */
    /* ★One-shot modes (0/1/4/5) latch IRR like real hardware — never coalesce.
     * Their edge is the ONLY one per load (the queue's generation rule and the
     * ch0_halt() below keep it to exactly one), so dropping it because IRQ0 is
     * still in service loses the timer for good: Allegro's DOS timer (EW Snake)
     * reprograms a ~0.86 ms one-shot inside its IRQ0 handler, and when the
     * handler outlasts it the edge lands before the EOI — the 8259 holds it in
     * IRR and delivers it after; coalescing threw it away, nothing reprogrammed
     * the PIT again, and the game froze with IMR clear and ISR = IRR = 0. */
    if (!ch0.edge_offloaded) {
        if (ch0_is_periodic()) gsi_spark_coalesce(IRQ_PIT);
        else                   gsi_spark(IRQ_PIT);
    }

    if (ch0_is_periodic()) {
        /* Mode 2/3 (and aliases 6/7): cycle_start_tsc IS the timer's next_tsc —
         * the read-path count computation is derived from it.  ★누적(+=)이 아니라
         * **대입**이다: `sched` 가 곧 그 값이므로 손으로 따라 그릴 필요가 없고,
         * 한 번 건너뛰어도 어긋나지 않으며 같은 콜백이 동시에 돌아도 결과가 같다
         * (DESIGN-GUEST-TIMER §1.4 — 재진입 위반 하나가 여기서 닫힌다). */
        ch0.cycle_start_tsc = sched ? sched : (ch0.cycle_start_tsc + ch0.interval_tsc);
        if (g_ktick_notify) {                  /* §kirq-align — the cycle just started: the waiting handoff goes now */
            g_ktick_notify = FALSE;
            extern void vcpu_request_loop_top(void);
            vcpu_request_loop_top();
        }
    } else {
        /* Mode 0/1/4/5 — one-shot family.  The edge is spent: drop the timer
         * entry (timer.c is safe against self-unregister from within a
         * callback — active=FALSE guard), but leave the counter running past
         * terminal count (`expired`, see the field).  If the wheel woke a hair
         * before the count actually reached 0, pull the anchor back so the
         * guest's first latch reads 0/FFxx, never a small positive count. */
        if (ch0.handle >= 0) {
            timer_unregister(ch0.handle);
            ch0.handle = -1;
        }
        ch0.edge_offloaded = FALSE;
        ch0.expired        = TRUE;
        if (tsc_per_us) {
            UINT64 need = ((UINT64)ch0_period() * tsc_per_us * 1000000ULL + PIT_FREQ - 1) / PIT_FREQ;
            UINT64 now  = guest_now();
            if (now >= need && now - ch0.cycle_start_tsc < need)
                ch0.cycle_start_tsc = now - need;
        }
    }

    lock_release(&lk);

    /* vcpu_run's pre-VMRUN try_irq_dispatch handles injection. */
}

/* ================================================================== */
/* Current visible counter value (for reads)                           */
/* ================================================================== */

/* §mode3-read — what a mode 3 (square wave) counter READS `p` ticks into a
 * `period`-tick cycle.  Unlike mode 2 it does not count down by one: the 82C54
 * decrements by TWO per CLK and reloads at every half cycle, so the count runs
 * period→0 twice per period.  86Box (pit.c ctr_tick mode 3) does exactly this:
 * high half `count -= newcount ? 1 : 2`, low half `count -= newcount ? 3 : 2`,
 * reload at 0 — for an odd period the high half is one CLK longer.
 *
 * We used to read mode 3 like mode 2 (period - p).  A guest that times an
 * interval by reading a mode 3 counter then measured HALF the real time —
 * Second Reality's player does (its frame-time calibration), so it armed the
 * per-frame timer at half a frame and its handler spun on 3DAh for the other
 * half: 52 % of the PLZPART plasma went to that wait (2026-10-23,
 * experiments/sr-plz-virge.ini (2026-11-02 정리로 지움 — git 이력), DBG_CLASSES=VR).
 *
 * Only the READ changes: the IRQ cadence (one rising edge per `period`) and
 * the OUT level (ch0_out_level) were already right. */
UINT16 pit_mode3_count(UINT32 period, UINT32 p)
{
    UINT32 high = (period + 1) / 2;          /* high-half length in CLKs */
    if (p == 0) return (UINT16)period;
    if (period & 1) {
        if (p < high) return (UINT16)(period + 1 - 2 * p);   /* -1 then -2s */
        p -= high;                                           /* low half */
        if (p == 0) return (UINT16)period;
        return (UINT16)(period - 1 - 2 * p);                 /* -3 then -2s */
    }
    if (p >= high) p -= high;
    return (UINT16)(period - 2 * p);
}

/* Compute the live counter value from cycle_start_tsc.  Caller must
 * have verified ch0.running — when halted, the counter is frozen at
 * ch0.halt_count instead (see ch0_current_count). */
static UINT16 ch0_compute_count(void)
{
    UINT32 period = ch0_period();
    UINT64 now    = guest_now();
    {   /* PIT_COUNT_LEAD_US=N (12-12 · Win98 HV 크래시 가름) — 카운터만 N µs 앞서 계산 → 주기마다 «감긴 카운터 + 빈 IRR» 틈을 N µs 만든다
         *   (KVM 커널 PIT 의 카운터=ktime · IRQ=hrtimer→kthread 틈을 부풀려 흉내).  기본 0. */
        static INT64 lead = -1;
        if (lead < 0) { const char *e = getenv("PIT_COUNT_LEAD_US"); lead = e ? (INT64)strtoull(e, NULL, 0) * (INT64)tsc_per_us : 0; }
        now += (UINT64)lead;
    }
    UINT64 elapsed_tsc =
        (now > ch0.cycle_start_tsc) ? (now - ch0.cycle_start_tsc) : 0;

    /* Convert TSC delta to PIT ticks:
     *   pit_ticks = elapsed_us * PIT_FREQ / 1e6
     *             = elapsed_tsc * PIT_FREQ / (tsc_per_us * 1e6) */
    UINT64 elapsed_ticks = pit_ticks_in(elapsed_tsc);

    if (!ch0_is_periodic()) {
        /* Mode 0/1/4/5 — counter decrements from reload through 0 and keeps
         * going (wraps 0 → FFFF); 16-bit unsigned arithmetic is the wrap. */
        return (UINT16)((UINT64)period - elapsed_ticks);
    }

    /* Mode 2/3 (+ aliases 6/7): wraps every `period` ticks.  Normally
     * elapsed_ticks stays < period (the timer fires exactly at period
     * and resets cycle_start_tsc), but if the firing was delayed for
     * any reason fall back to modulo. */
    UINT64 rem = elapsed_ticks % period;
    if (ch0.mode == 3 || ch0.mode == 7)
        return pit_mode3_count(period, (UINT32)rem);
    return (UINT16)(period - rem);
}

static UINT16 ch0_current_count(void)
{
    /* While halted (control word written, count register not yet
     * reloaded), the count register retains the value it held when the
     * control word stopped the counter.  Returning 0 here breaks the
     * "out 43h, 36h; in al, 40h ×2" implicit-latch protocol that
     * Second Reality's syncronize0 uses to read frame timing. */
    if (!ch0.running)
        return ch0.halt_count;
    /* §observe-catchup — 카운터가 0 을 지났으면 IRQ0 엣지도 서 있어야 한다(실기는 같은 순간).
     * 휠이 늦게 깨면 그 틈에 래치한 게스트가 «감긴 카운터 + 빈 IRR» 을 보고 시각을 한 주기
     * 뒤로 계산한다 — Win386 VTD 의 timeGetTime 이 그렇게 읽는다(초당 2.8 만 회).
     * 기한 하나에 엣지 하나는 그대로다(timer.h). */
    {   /* PIT_NO_CATCHUP=1 — 이 따라잡기를 끈다 (12-12 · KVM 커널 PIT 처럼 «감긴 카운터 + 빈 IRR» 틈을 둠 — Win98 HV 크래시 가름).  기본 켬. */
        static int nocu = -1;
        if (nocu < 0) { const char *e = getenv("PIT_NO_CATCHUP"); nocu = e && *e == '1'; }
        if (ch0.edge_offloaded && !nocu)
            timer_catch_up_edge(ch0.handle);
        else if (ch0.edge_offloaded) {   /* 틈 세기 — 읽기가 «감긴 카운터 + 빈 IRR» 에 떨어진 수 · 최대 늦음 · 10 초마다 */
            static UINT64 reads, gaps, maxl, t0;
            UINT64 l = timer_edge_overdue(ch0.handle), now = tsc_now();
            reads++; if (l) { gaps++; if (l > maxl) maxl = l; }
            if (!t0) t0 = now;
            if (tsc_to_us(now - t0) >= 10000000u) {
                serial_printf("[pit-gap] 10 s: 카운터 읽기 %lu · 틈에 떨어짐 %lu · 최대 늦음 %lu us\n", reads, gaps, tsc_to_us(maxl));
                reads = gaps = maxl = 0; t0 = now;
            }
        }
    }
    return ch0_compute_count();
}

/* ================================================================== */
/* Status byte composition for read-back (Intel 82C54 datasheet §STATUS) */
/* ================================================================== */

static UINT8 ch0_status_byte(void)
{
    /* bit 7: OUT pin level — the lazy TSC-derived model (ch0_out_level).
     * Notably mode 3's low half is HALF the period (not a sub-µs dip
     * like mode 2's), so software polling the status mid-cycle must see
     * it; the previous always-1 shortcut was wrong for mode 3. */
    UINT8 out_bit = ch0_out_level() ? 1 : 0;

    /* bit 6: NULL_COUNT — 1 means the counter has not loaded a fresh
     * reload value yet.  Set when running == FALSE (after control word
     * write, before initial count loaded). */
    UINT8 null_count = ch0.running ? 0 : 1;

    return (UINT8)((out_bit       << 7)
                 | (null_count    << 6)
                 | ((ch0.access & 0x03) << 4)
                 | ((ch0.mode   & 0x07) << 1));
    /* bit 0 (BCD) stays 0 — we never accept BCD mode. */
}

/* ================================================================== */
/* Read-back command (control word bits 7-6 = 11)                      */
/* ================================================================== */

static void pit_read_back(UINT8 val)
{
    /* Layout (Intel 82C54 datasheet §Read-Back Command):
     *   bit 5: /COUNT  (0 = latch count for selected channels)
     *   bit 4: /STATUS (0 = latch status for selected channels)
     *   bit 3: select CH2
     *   bit 2: select CH1
     *   bit 1: select CH0
     *   bit 0: reserved (must be 0) */
    BOOLEAN want_count  = (val & 0x20) == 0;
    BOOLEAN want_status = (val & 0x10) == 0;
    BOOLEAN sel_ch0     = (val & 0x02) != 0;

    debug_printf(DBG_CLS_PIT,
                 "readback want_count=%d want_status=%d sel0=%d sel1=%d sel2=%d\n",
                 (INT64)want_count, (INT64)want_status, (INT64)sel_ch0,
                 (INT64)((val & 0x04) != 0), (INT64)((val & 0x08) != 0));

    if (sel_ch0) {
        /* Per datasheet: status latch is sticky-once — if status is
         * already pending, a second status-latch is ignored. */
        if (want_status && !ch0.status_pending) {
            ch0.latched_status = ch0_status_byte();
            ch0.status_pending = TRUE;
        }
        /* Count latch: same sticky semantics via existing `latched` flag. */
        if (want_count && !ch0.latched) {
            ch0.latched_value = ch0_current_count();
            ch0.latched       = TRUE;
            ch0.rd_phase      = 0;
        }
    }

    /* CH1 / CH2 select bits: ignored.  CH1 has no tracked state.  CH2
     * latch would require a separate pcspk API; software that relies on
     * multi-channel atomic snapshots is rare (Linux uses it on CH0 only
     * for delta calibration; DOS games typically latch CH0 individually). */
}

/* ================================================================== */
/* CH1 — DRAM refresh / port 0x61 bit 4 source                         */
/* ================================================================== */

typedef struct {
    UINT8   mode;           /* 0..5 (AT BIOS programs 2) */
    UINT8   access;         /* 1=lo, 2=hi, 3=lo/hi */
    UINT8   bcd;
    UINT8   wr_phase;       /* next write is the high byte (access 3) */
    UINT8   rd_phase;       /* next read is the high byte (access 3) */
    UINT8   wr_latch_lo;
    BOOLEAN latched;
    UINT16  latched_value;
    UINT16  reload;         /* 0 -> 65536 */
    UINT64  start_tsc;      /* anchor of the current count cycle */
    BOOLEAN running;
    BOOLEAN awaiting_count; /* control word written, count not yet loaded */
} pit_ch1_t;

/* ★Power-on default = what an AT looks like once POST has run (control
 * word 0x54: CH1, lo-only, mode 2, binary; count 18).  Real refresh
 * circuitry toggles whether or not THIS guest reprogrammed the chip, and
 * a guest that spins on bit 4 before writing its own count must not
 * deadlock on us. */
static pit_ch1_t ch1 = {
    .mode = 2, .access = 1, .reload = 18, .running = TRUE,
};

static UINT32 ch1_period(void) { return ch1.reload ? ch1.reload : 65536U; }

/* Elapsed PIT ticks since the cycle anchor — pit_ticks_in, as every channel. */
static UINT64 ch1_ticks(void)
{
    UINT64 now = guest_now();
    UINT64 el  = (now > ch1.start_tsc) ? (now - ch1.start_tsc) : 0;
    return pit_ticks_in(el);   /* §pit-tsc */
}

static UINT16 ch1_current_count(void)
{
    UINT32 period = ch1_period();
    if (!ch1.running) return (UINT16)period;
    UINT64 into = ch1_ticks() % period;
    return (UINT16)(period - into);
}

/* Port 0x61 bit 4.  AT hardware flips this latch on every CH1 OUT pulse,
 * so the bit is the parity of the completed cycles — a square wave at
 * PIT_FREQ / (2 * reload) Hz (≈33 kHz with the BIOS's 18). */
UINT8 pit_ch1_refresh_bit(void)
{
    if (!ch1.running) return 0;
    return (UINT8)(((ch1_ticks() / ch1_period()) & 1ULL) ? 0x10 : 0x00);
}

static void ch1_data_write(UINT8 val)
{
    switch (ch1.access) {
    case 1: ch1.reload = val; break;
    case 2: ch1.reload = (UINT16)((UINT16)val << 8); break;
    default:
        if (!ch1.wr_phase) { ch1.wr_latch_lo = val; ch1.wr_phase = 1; return; }
        ch1.reload   = (UINT16)(((UINT16)val << 8) | ch1.wr_latch_lo);
        ch1.wr_phase = 0;
        break;
    }
    ch1.start_tsc      = guest_now();
    ch1.running        = TRUE;
    ch1.awaiting_count = FALSE;
    debug_printf(DBG_CLS_PIT, "ch1_count reload=%x\n", (UINT64)ch1.reload);
}

static UINT8 ch1_data_read(void)
{
    UINT16 v = ch1.latched ? ch1.latched_value : ch1_current_count();
    UINT8  out;

    switch (ch1.access) {
    case 1: out = (UINT8)(v & 0xFF); ch1.latched = FALSE; break;
    case 2: out = (UINT8)(v >> 8);   ch1.latched = FALSE; break;
    default:
        if (!ch1.rd_phase) { out = (UINT8)(v & 0xFF); ch1.rd_phase = 1; }
        else { out = (UINT8)(v >> 8); ch1.rd_phase = 0; ch1.latched = FALSE; }
        break;
    }
    return out;
}

/* ================================================================== */
/* Control word write (port 0x43)                                      */
/* ================================================================== */

static void pit_cmd_write(UINT8 val)
{
    UINT8 ch = (val >> 6) & 0x03;
    UINT8 acc = (val >> 4) & 0x03;
    UINT8 mode = (val >> 1) & 0x07;
    UINT8 bcd  = val & 0x01;

    debug_printf(DBG_CLS_PIT, "ctrl_write port=0x43 val=%x\n", (UINT64)val);

    if (ch == 3) {
        /* Read-back command — intercept and apply to virtual CH0. */
        pit_read_back(val);
        return;
    }
    if (ch == 2) {
        /* CH2 routes through pcspk → backend-selected (HOST_PIT
         * passthrough or AUDIO_MIXER software synthesis). */
        pcspk_pit_ch2_ctrl(val);
        return;
    }
    if (ch == 1) {
        if (acc == 0) {                       /* latch command */
            ch1.latched_value = ch1_current_count();
            ch1.latched       = TRUE;
            ch1.rd_phase      = 0;
            return;
        }
        ch1.mode           = mode;
        ch1.access         = acc;
        ch1.bcd            = bcd;
        ch1.wr_phase       = 0;
        ch1.rd_phase       = 0;
        ch1.awaiting_count = TRUE;
        /* ★`running` is deliberately left alone.  A real 8254 stops the
         * counter between the control word and the initial count, but that
         * window is two instructions wide in every BIOS that programs CH1 —
         * unobservable — while stopping here would freeze port 0x61 bit 4
         * inside it and deadlock anything spinning on the toggle. */
        debug_printf(DBG_CLS_PIT, "ch1_ctrl mode=%x acc=%x\n",
                     (UINT64)mode, (UINT64)acc);
        return;
    }

    if (acc == 0) {
        /* Latch command for CH0: snapshot current count */
        ch0.latched_value = ch0_current_count();
        ch0.latched = TRUE;
        ch0.rd_phase = 0;
        debug_printf(DBG_CLS_PIT, "latch ch=0 val=%x\n",
                     (UINT64)ch0.latched_value);
        return;
    }

    /* Mode/command write — program CH0 */
    UINT8 prev_mode = ch0.mode;
    /* 8254: the control-word write itself forces OUT to the new mode's
     * initial state (mode 0: low, all others: high) — and CH0's OUT pin is
     * hardwired to PIC IR0, so a low→high force IS a rising edge that
     * latches IRR.  Bochs: program command → set_OUT(thisctr,1) →
     * out_handler → DEV_pic_raise_irq(0).  Capture the pre-write level
     * from the OLD mode/cycle before any state is touched.
     *
     * This edge is load-bearing: Tyrian phase-locks its 69.57 Hz music/
     * frame timer (reload 0x4300 = 14.376 ms) to vsync by FULLY
     * reprogramming CH0 at every vertical retrace.  The write lands ~99%
     * into the cycle — mode 3's OUT low half — so real HW emits exactly
     * one IRQ0 edge per frame even though the counter never reaches
     * terminal count (the reprogram precedes expiry by ~91 µs, forever,
     * on our jitter-free clock).  Without the forced edge the game's
     * IRQ0-decremented frameCount starves (~2/s instead of ~70/s:
     * exit-modal pulse 0.4 step/s, mouse ~1 fps, music stalled — and the
     * same starvation under QEMU's userspace PIT, which also drops this
     * edge; Bochs runs it correctly). */
    BOOLEAN prev_out = ch0_out_level();
    /* DBG_CLASSES=PITPHASE: tally where the guest's control-word writes land in the
     * OUT waveform.  ★This is THE question for the Tyrian half-speed report:
     * the forced edge below only fires when OUT was LOW, so a write that lands
     * in mode 3's high half yields no IRQ0 for that frame.  If the slow scenes
     * split ~50/50 between the halves, the game gets half its timer ticks —
     * which is exactly the 1.93x measured from the two snapshots.
     * Off by default; a counter on the guest's 0x43 path is not something to
     * leave running (feedback_never_leave_hotpath_instrumentation). */
    if (pitp_on()) {
        pitp_writes++;
        if (!prev_out) pitp_edges++;
        /* ★Timestamped, and BOTH IRQ0 sources.  The first cut printed only a
         * running ratio every 256 writes, which could not distinguish a rate:
         * both scenes sat in the same 256-write bucket after 40 s, so "88% vs
         * 90%" looked like agreement while the actual question — edges per
         * WALL SECOND — was unmeasured.  A ratio is not a rate. */
        if ((pitp_writes % 256) == 0) {
            serial_printf("[PIT-PHASE] us=%d writes=%d edges=%d fires=%d\n",
                          (UINT64)tsc_to_us(guest_now()), (INT64)pitp_writes,
                          (INT64)pitp_edges, (INT64)pitp_fires);
        }
    }
    ch0.access = acc;
    ch0.mode = (mode > 5) ? (mode & 0x03) : mode;  /* modes 6,7 alias 2,3 */
    ch0.wr_phase = 0;
    ch0.rd_phase = 0;
    ch0.latched = FALSE;
    /* Per Intel 82C54 datasheet (Oct 1994, §READ/WRITE LOGIC, p.3):
     *   "CRM and CRL are cleared when the Counter is programmed.  In
     *   this way, if the Counter has been programmed for one byte
     *   counts (either most significant byte only or least significant
     *   byte only) the other byte will be zero."
     * Clearing the stored reload value here is what makes RW=01 or
     * RW=10 subsequent writes zero-extend (matching Bochs / QEMU).
     * Without this, a prior LSB+MSB load would bleed into a later
     * LSB-only or MSB-only reload.                                   */
    ch0.reload = 0;
    ch0.wr_latch_lo = 0;
    debug_printf(DBG_CLS_PIT, "program ch=0 acc=%d mode=%d bcd=%d\n",
                 (INT64)ch0.access, (INT64)ch0.mode, (INT64)bcd);
    (void)prev_mode;
    /* Intel 82C54 §READ/WRITE LOGIC: "Writing the control word causes
     * the counter to be stopped until the initial count is written."
     * Always halt — this is what the implicit-latch protocol used by
     * Second Reality's syncronize0 (`out 43h, 36h; in al, 40h ×2`)
     * relies on: ch0_halt() snapshots the live counter into halt_count,
     * and the subsequent reads return that frozen value.
     *
     * For periodic modes (2/3) where SR's intti8 pattern rewrites the
     * count at IRQ time (i.e. at terminal count, naturally), the halt
     * + reload pair restarts the cycle at the new reload value — the
     * next next_tsc lands one full period later, preserving the 18.2 Hz
     * IRQ cadence.  No push-into-future problem because the rewrite
     * happens at TC, not mid-cycle. */
    ch0_halt();
    ch0.awaiting_count = TRUE;        /* OUT holds forced initial state */

    /* Forced-OUT rising edge → PIC (see the prev_out comment above).
     * Non-coalescing spark: a genuine single edge, typically latched
     * while the guest holds IRQ0 masked in the IMR (delivered at the
     * unmask).  Mode 0's initial state is low — no edge. */
    if (!prev_out && ch0.mode != 0) {
        debug_printf(DBG_CLS_PIT, "ctrl_out_edge guest_us=%d\n",
                     (UINT64)tsc_to_us(guest_now()));
        gsi_spark(IRQ_PIT);
    }
}

/* ================================================================== */
/* Counter write (port 0x40)                                           */
/* ================================================================== */

static void ch0_data_write(UINT8 val)
{
    UINT16 new_reload = (UINT16)ch0.reload;

    debug_printf(DBG_CLS_PIT, "data_write port=0x40 val=%x phase=%d\n",
                 (UINT64)val, (INT64)ch0.wr_phase);

    switch (ch0.access) {
    case 1:  /* LSB only — MSB is 0 (cleared by control-word write per 82C54 spec) */
        new_reload = val;
        ch0.reload = new_reload;
        break;
    case 2:  /* MSB only — LSB is 0 (cleared by control-word write per 82C54 spec) */
        new_reload = (UINT16)val << 8;
        ch0.reload = new_reload;
        break;
    case 3:  /* lo then hi */
        if (ch0.wr_phase == 0) {
            ch0.wr_latch_lo = val;
            ch0.wr_phase = 1;
            /* Initial count not yet complete — don't (re)load */
            return;
        }
        new_reload = ((UINT16)val << 8) | ch0.wr_latch_lo;
        ch0.reload = new_reload;
        ch0.wr_phase = 0;
        break;
    default:
        return;
    }

    /* Initial count complete — register (or re-register) the timer. */
    debug_printf(DBG_CLS_PIT, "reload_complete ch=0 reload=%x cs:ip=%x:%x guest_us=%d\n",
                 (UINT64)(UINT16)ch0.reload,
                 (UINT64)vcpu_seg_sel(vcpu, VM_SEG_CS),
                 (UINT64)(vcpu_rip(vcpu) & 0xFFFF),
                 (UINT64)tsc_to_us(guest_now()));
    if (ch0_is_periodic()) hist_timer_rate(PIT_FREQ / ch0_period());
    ch0_reschedule();
}

/* ================================================================== */
/* Counter read (port 0x40)                                            */
/* ================================================================== */

static UINT8 ch0_data_read(void)
{
    /* Per 8254 datasheet: if a read-back latched the status byte,
     * the next read from this counter returns status (single byte,
     * consumed once).  Count bytes (if also latched) follow in the
     * usual access-mode sequence. */
    if (ch0.status_pending) {
        UINT8 s = ch0.latched_status;
        ch0.status_pending = FALSE;
        debug_printf(DBG_CLS_PIT, "readback_status val=%x\n", (UINT64)s);
        return s;
    }

    UINT16 val;
    if (ch0.latched) {
        val = ch0.latched_value;
    } else {
        val = ch0_current_count();
    }

    UINT8 byte;
    switch (ch0.access) {
    case 1:  /* lo only */
        byte = (UINT8)(val & 0xFF);
        ch0.latched = FALSE;
        break;
    case 2:  /* hi only */
        byte = (UINT8)(val >> 8);
        ch0.latched = FALSE;
        break;
    case 3:  /* lo then hi */
        if (ch0.rd_phase == 0) {
            byte = (UINT8)(val & 0xFF);
            ch0.rd_phase = 1;
        } else {
            byte = (UINT8)(val >> 8);
            ch0.rd_phase = 0;
            ch0.latched = FALSE;
        }
        break;
    default:
        byte = 0;
        break;
    }
    return byte;
}

/* ================================================================== */
/* I/O dispatchers                                                     */
/* ================================================================== */

static UINT8 pit_read(UINT16 port)
{
    if (port == PORT_PIT_MODE)
        return 0xFF;                          /* control-port read is undefined */

    if (port == PORT_PIT_COUNTER1) {
        lock_t lk1;
        lock_acquire(&lk1);
        UINT8 v1 = ch1_data_read();
        lock_release(&lk1);
        return v1;
    }

    if (port == PORT_PIT_COUNTER2) {
        /* CH2 counter read via pcspk — latch+read of the 16-bit downcounter
         * (and HOST_PIT passthrough).  Software times short intervals against
         * CH2 this way; e.g. Prince of Persia's sound-tempo calibration sets
         * CH2=0xFFFF, gates it (port 0x61 bit0), then latch+reads to measure
         * elapsed PIT ticks.  This previously returned 0 → garbage
         * calibration → silent music. */
        return pcspk_pit_ch2_count_read();
    }

    lock_t lk;
    lock_acquire(&lk);
    UINT8 val = ch0_data_read();
    lock_release(&lk);
    return val;
}

static void pit_write(UINT16 port, UINT8 val)
{
    /* CH2 → pcspk (backend-selected). */
    if (port == PORT_PIT_COUNTER2) {
        pcspk_pit_ch2_data(val);
        return;
    }
    if (port == PORT_PIT_COUNTER1) {
        lock_t lk1;
        lock_acquire(&lk1);
        ch1_data_write(val);
        lock_release(&lk1);
        return;
    }

    lock_t lk;
    lock_acquire(&lk);
    if (port == PORT_PIT_COUNTER0)
        ch0_data_write(val);
    else if (port == PORT_PIT_MODE)
        pit_cmd_write(val);
    lock_release(&lk);
}

/* ================================================================== */
/* Port 0x61 — System Control Port B (speaker gate)                    */
/* Routes through pcspk; the backend decides host PIT passthrough vs    */
/* audio-mixer shadow.                                                  */
/* ================================================================== */

static UINT8 port61_read(UINT16 port)
{
    (void)port;
    if (g_pit_kern) pit_kirq_ch2_pull();                       /* §kirq — OUT2 is the kernel counter's */
    return pcspk_port61_read();
}

static void port61_write(UINT16 port, UINT8 val)
{
    (void)port;
    if (g_pit_kern) {                                          /* §kirq */
        pit_kirq_ch2_pull();
        const UINT8 before = pcspk_port61_read();
        pcspk_port61_write(val);
        pit_kirq_gate(before, val);
        return;
    }
    pcspk_port61_write(val);
}

/* ================================================================== */
/* Snapshot dumper                                                     */
/*                                                                     */
/* Emits CH0 persistent state so the L1 leak detector can diff it      */
/* across before/after brackets.  CH1 is HW passthrough; CH2 IS        */
/* modelled, but in pcspk.c — this dumper stays CH0-only on purpose so */
/* the leak-detector surface does not change (the snapshot payload is  */
/* where CH2 travels — see §pit-snap-8254).                            */
/*                                                                     */
/* running / cycle_start_tsc / interval_tsc / handle are run-time      */
/* bookkeeping that moves every tick — excluded from the canonical     */
/* comparison surface.  If a test needs to assert on cadence it does   */
/* so explicitly via tp_assert(), not through snapshot diff.           */
/* ================================================================== */

static void pit_dump_state(void)
{
    lock_t lk;
    lock_acquire(&lk);

    serial_print("[SNAP dev=pit field=ch0 mode=");
    serial_print_hex8(ch0.mode);
    serial_print(" access=");
    serial_print_hex8(ch0.access);
    serial_print(" reload=");
    serial_print_hex16((UINT16)ch0.reload);
    serial_print(" wr_phase=");
    serial_print_hex8(ch0.wr_phase);
    serial_print(" rd_phase=");
    serial_print_hex8(ch0.rd_phase);
    serial_print(" latched=");
    serial_print_hex8(ch0.latched ? 1 : 0);
    /* latched_value is a stale snapshot when latched=0 — omit from the
     * canonical dump so a test that latch+reads doesn't leak a non-zero
     * residue into its AFTER snapshot.  Only observable when latched=1. */
    if (ch0.latched) {
        serial_print(" latched_value=");
        serial_print_hex16(ch0.latched_value);
    }
    serial_print(" wr_latch_lo=");
    serial_print_hex8(ch0.wr_latch_lo);
    serial_print(" running=");
    serial_print_hex8(ch0.running ? 1 : 0);
    serial_print(" handle=");
    serial_print_hex8((UINT8)(ch0.handle & 0xFF));
    serial_print("]\n");

    lock_release(&lk);
}

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

/* Return CH0 to power-on state.  Matches Intel 82C54 datasheet /
 * Bochs pit82c54.cc: all counters halted until software loads an
 * initial count.  Any live BSP timer is unregistered so the callback
 * can't continue firing after reset. */
static void pit_reset_state(void)
{
    if (ch0.handle >= 0) {
        timer_unregister(ch0.handle);
        ch0.handle = -1;
    }
    ch0.mode            = 4;
    ch0.access          = 1;
    ch0.wr_phase        = 0;
    ch0.rd_phase        = 0;
    ch0.latched         = FALSE;
    ch0.latched_status  = 0;
    ch0.status_pending  = FALSE;
    ch0.reload          = 0;
    ch0.cycle_start_tsc = 0;
    ch0.interval_tsc    = 0;
    ch0.running         = FALSE;
    ch0.expired         = FALSE;
}

void pit_dev_init(void)
{
    pit_reset_state();

    /* 8254 PIT: byte-only.  0x40-0x42 counters are read/write; 0x43
     * (command) is write-only per datasheet (reads return undefined —
     * 0xFF here via unregistered read8). */
    ioport_set_read8 (0x40, pit_read);  ioport_set_write8(0x40, pit_write);
    ioport_set_read8 (0x41, pit_read);  ioport_set_write8(0x41, pit_write);
    ioport_set_read8 (0x42, pit_read);  ioport_set_write8(0x42, pit_write);
    ioport_set_write8(0x43, pit_write); /* command — write-only */
    /* §pace-override — 접근 한 번 1 µs.  PIIX 에 통합된 8254 도 ISA 호환 사이클로 답한다: 86Box 는 AT 클럭 8 개
     *   (`pit_fast.c` ISA_CYCLES(8) = 300 MHz 에서 0.96 µs), DOSBox 는 읽기 1.0 · 쓰기 0.75 µs (`port.cpp`).
     *   ISA 기본값(1.3 µs)은 PoP AdLib 검출이 하중을 받으므로 여기만 바꾼다.  Quake(DJGPP uclock) 는 timedemo 에
     *   PIT 를 185 만 번 두드린다. */
    for (UINT16 p = 0x40; p <= 0x43; p++) ioport_set_pace_ns(p, 1000);

    /* Port 0x61: system control port B (speaker gate) — byte rw. */
    ioport_set_read8 (PORT_PS2_CTRLB, port61_read);
    ioport_set_write8(PORT_PS2_CTRLB, port61_write);

    test_snapshot_register_device("pit", pit_dump_state);
    snapshot_register(&pit_snap_ops);

    serial_print("[PIT-DEV] Virtual 8254 (CH0 emulated, CH1 dropped, CH2 via pcspk)\n");
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* §pit-snap-8254 — the payload now describes THE CHIP: an 8254 with    */
/* three counters, in architectural units.  It used to describe only    */
/* channel 0 and only the nine fields our timer path happened to need,  */
/* which cannot represent a PIT at all: counter 1 (DRAM refresh) and    */
/* counter 2 (speaker, which lives in pcspk.c on our side) had no place */
/* in the format, and even for channel 0 the read-back status byte, the */
/* status-pending flag, the halted count and the mid-reprogram flag     */
/* were dropped on the floor.                                           */
/*                                                                     */
/* Two consequences of the units choice.  The counter phase travels as  */
/* `count` — the value the guest would read — NOT as a host-TSC delta.  */
/* A TSC delta is meaningless outside the emulator that produced it     */
/* (ours is host TSC, 86Box's is a guest cycle count), while `count` is */
/* what the hardware register holds.  Load re-anchors cycle_start_tsc   */
/* so the read path resumes at exactly that count.                      */
/*                                                                     */
/* Counter 2 IS filled now — it is modelled in pcspk.c and reached      */
/* through the §pcspk-snap bridge, along with the port 0x61 latch that  */
/* drives its GATE.  That plumbing did not exist until 2026-08-08, and  */
/* the cost of not having it was audible: a load left the speaker in    */
/* the PRE-LOAD guest's state, so loading a snapshot over a title that  */
/* was mid-note left a tone gated on with nobody to turn it off.        */
/*                                                                     */
/* What we still do not fill: counter 1 (DRAM refresh), `bcd` and       */
/* `null_count`.  Those are real 8254 state that our PIT does not model */
/* yet.  They are IN the format on purpose — 86Box carries all of them, */
/* and the format has to be able to describe the chip before our side   */
/* can grow into it.                                                    */
/* ================================================================== */

#define PIT_SNAP_COUNTERS 3

typedef struct __attribute__((packed)) {
    UINT8  mode;            /* 0..5 */
    UINT8  access;          /* 0=latch cmd, 1=lo, 2=hi, 3=lo/hi */
    UINT8  bcd;             /* control word bit0 — not modelled here */
    UINT8  gate;            /* GATE input level */
    UINT8  out;             /* OUT pin level */
    UINT8  latched;         /* count latched by a latch command */
    UINT8  status_pending;  /* next read returns the read-back status byte */
    UINT8  latched_status;  /* that status byte */
    UINT8  wr_phase;        /* next write is the high byte */
    UINT8  rd_phase;        /* next read is the high byte */
    UINT8  wr_latch_lo;     /* low byte staged during a lo/hi write */
    UINT8  running;         /* counter is counting */
    UINT8  awaiting_count;  /* control word written, initial count not yet */
    UINT8  null_count;      /* 8254 NULL COUNT status bit */
    UINT16 latched_value;
    UINT16 count;           /* CURRENT counter value (what a read returns) */
    UINT32 reload;          /* programmed reload; 0 means 65536 */
} pit_snap_ctr_t;

typedef struct __attribute__((packed)) {
    UINT8  ctrl;            /* last control word written to port 0x43 */
    /* ★Channel 0's phase WITHIN the current count cycle, in TSC ticks.
     *
     * `ctr[].count` is a DERIVED value: save computes it from the elapsed TSC
     * (ch0_compute_count divides TSC->ticks) and load used to invert that
     * (ticks->TSC multiply) to re-anchor cycle_start_tsc.  Two integer
     * conversions in opposite directions do not compose to the identity, so a
     * save->load->save round-trip returned a count one tick off — measured
     * every time as pit's `srt` diff (0xa84e -> 0xa84f), with the guest stopped
     * and guest-virtual time paused, so it was never guest drift.
     *
     * Carrying the phase directly removes the conversion pair: load restores the
     * anchor verbatim and the next compute_count reproduces the same count.
     * Same treatment CMOS needed (payload v3 there): the sub-unit phase is not
     * recoverable from the displayed value, so it is carried as its own neutral
     * quantity rather than re-derived.
     *
     * ★`phase_valid` exists because 0 is a LEGAL phase (a cycle that just
     * started), so it cannot double as "field absent" — the trap that produced
     * this session's ATA pio_words_left bug.  A payload without it (the 86Box
     * mirror zero-fills here, and it does not model a TSC-anchored cycle) leaves
     * the flag clear and load falls back to the old derivation.
     *
     * Carved from what was reserved[7], so the payload size — and therefore the
     * 86Box mirror — is unchanged. */
    UINT8  ch0_phase_valid;
    /* ★Port 0x61 (System Control Port B) write latch.  Not an 8254 register,
     * but it is what drives counter 2's GATE (bit 0) and the speaker's audio
     * drive enable (bit 1).  It rides here because there is nowhere else for
     * it on EITHER axis — and while it had nowhere to ride, a load left the
     * speaker at whatever the pre-load guest set (2026-08-08: a Doom2 snapshot
     * loaded while Keen1 was playing left a beep that never stopped).
     *
     * ★`port61_valid` is separate because 0 is a LEGAL latch value (speaker
     * fully off), so it cannot double as "field absent" — the same trap that
     * produced the ATA pio_words_left bug and that ch0_phase_valid exists for.
     *
     * Carved from what was reserved[2], so the payload size — and therefore
     * the 86Box mirror — is unchanged. */
    UINT8  port61_valid;
    UINT8  port61;
    UINT32 ch0_elapsed_tsc;
    pit_snap_ctr_t ctr[PIT_SNAP_COUNTERS];
} pit_snap_v3_t;

/* The 86Box mirror asserts the same two numbers (osa_snap_pit.c).  This is a
 * shared exchange format: if one side grows a field the other must too, and a
 * silent size drift would be read as a corrupt payload rather than as the
 * format mismatch it is. */
_Static_assert(sizeof(pit_snap_ctr_t) == 22, "PIT counter record must be 22 bytes");
_Static_assert(sizeof(pit_snap_v3_t)  == 74, "PIT payload must be 74 bytes");

static UINT32 pit_snap_size_fn(void) { return (UINT32)sizeof(pit_snap_v3_t); }

static void pit_snap_save_ours(void *buf)
{
    pit_snap_v3_t *s = (pit_snap_v3_t *)buf;
    UINT8 *raw = (UINT8 *)buf;
    for (UINTN i = 0; i < sizeof(*s); i++) raw[i] = 0;

    pit_snap_ctr_t *c = &s->ctr[0];
    c->mode           = ch0.mode;
    c->access         = ch0.access;
    c->gate           = 1;              /* counter 0 GATE is tied high on a PC */
    c->out            = ch0_out_level() ? 1 : 0;
    c->latched        = ch0.latched ? 1 : 0;
    c->status_pending = ch0.status_pending ? 1 : 0;
    c->latched_status = ch0.latched_status;
    c->wr_phase       = ch0.wr_phase;
    c->rd_phase       = ch0.rd_phase;
    c->wr_latch_lo    = ch0.wr_latch_lo;
    c->running        = ch0.running ? 1 : 0;
    c->awaiting_count = ch0.awaiting_count ? 1 : 0;
    c->latched_value  = ch0.latched_value;
    c->reload         = ch0.reload;
    c->count          = ch0.running ? ch0_compute_count() : ch0.halt_count;

    /* Phase within the current cycle, carried verbatim so load does not have to
     * invert the TSC->ticks division above (see the payload comment). */
    {
        UINT64 now = guest_now();
        UINT64 el  = (now > ch0.cycle_start_tsc) ? (now - ch0.cycle_start_tsc) : 0;
        if (el <= 0xFFFFFFFFull) {
            s->ch0_elapsed_tsc = (UINT32)el;
            s->ch0_phase_valid = 1;
        }
        /* Out of range (a cycle longer than 2^32 TSC ticks — only reachable with
         * an absurd reload at an absurd clock) leaves the flag clear, so load
         * takes the derivation path rather than restoring a truncated phase. */
    }

    /* ctr[2] + port 0x61 — counter 2 is modelled in pcspk.c, so it comes
     * through the §pcspk-snap bridge.  This used to be left zero, and the
     * consequence was audible: a load left the SPEAKER at whatever the
     * pre-load guest had programmed, so loading a snapshot on top of a title
     * that was mid-note left the tone gated on with nobody to turn it off. */
    {
        pcspk_snap_t sp;
        pcspk_snap_save(&sp);
        pit_snap_ctr_t *c2 = &s->ctr[2];
        c2->mode           = sp.mode;
        c2->access         = sp.access;
        c2->gate           = sp.port61 & 0x01;   /* counter 2 GATE *is* 0x61 bit 0 */
        c2->out            = sp.out;
        c2->latched        = sp.latched;
        c2->wr_phase       = sp.wr_phase;
        c2->rd_phase       = sp.rd_phase;
        c2->wr_latch_lo    = sp.wr_latch_lo;
        c2->running        = (sp.port61 & 0x01) ? 1 : 0;
        c2->awaiting_count = sp.awaiting_count;
        c2->latched_value  = sp.latched_value;
        c2->reload         = sp.reload;
        c2->count          = sp.count;

        s->port61       = sp.port61 & 0x0F;
        s->port61_valid = 1;
    }
    /* ctr[1] — DRAM refresh.  This used to be left zero, and an oracle that
     * models CH1 read that as «the refresh counter is dead»: port 0x61 bit 4
     * froze and the real Award BIOS never left its refresh-wait delay loop
     * (2026-08-11, 86Box axis).  Nothing observable is lost by reporting the
     * canonical cycle start rather than the live phase — see the file header. */
    {
        pit_snap_ctr_t *c1 = &s->ctr[1];
        c1->mode           = ch1.mode;
        c1->access         = ch1.access;
        c1->bcd            = ch1.bcd;
        c1->gate           = 1;          /* AT: CH1's GATE is tied high */
        c1->out            = 1;          /* mode 2 OUT is high except for the
                                            single terminal-count tick, and the
                                            canonical phase below is cycle start */
        c1->latched        = ch1.latched ? 1 : 0;
        c1->latched_value  = ch1.latched_value;
        c1->wr_phase       = ch1.wr_phase;
        c1->rd_phase       = ch1.rd_phase;
        c1->wr_latch_lo    = ch1.wr_latch_lo;
        c1->running        = ch1.running ? 1 : 0;
        c1->awaiting_count = ch1.awaiting_count ? 1 : 0;
        c1->reload         = ch1.reload;
        c1->count          = (UINT16)ch1_period();   /* canonical: cycle start */
    }
}

static EFI_STATUS pit_snap_load_ours(const void *buf, UINT32 size)
{
    if (size != sizeof(pit_snap_v3_t)) return EFI_COMPROMISED_DATA;
    const pit_snap_v3_t *s = (const pit_snap_v3_t *)buf;
    const pit_snap_ctr_t *c = &s->ctr[0];

    /* Drop any current host timer registration. */
    if (ch0.handle >= 0) {
        timer_unregister(ch0.handle);
        ch0.handle = -1;
    }

    ch0.mode           = c->mode;
    ch0.access         = c->access;
    ch0.wr_phase       = c->wr_phase;
    ch0.rd_phase       = c->rd_phase;
    ch0.wr_latch_lo    = c->wr_latch_lo;
    ch0.latched        = c->latched ? TRUE : FALSE;
    ch0.latched_value  = c->latched_value;
    ch0.latched_status = c->latched_status;
    ch0.status_pending = c->status_pending ? TRUE : FALSE;
    ch0.reload         = c->reload;
    ch0.running        = c->running ? TRUE : FALSE;
    ch0.awaiting_count = c->awaiting_count ? TRUE : FALSE;
    ch0.halt_count     = c->count;

    /* Re-anchor the count cycle.  Prefer the phase the payload carries: it is
     * the exact TSC delta the save observed, so the anchor comes back verbatim
     * and the next ch0_compute_count() reproduces the same `count`.  Deriving it
     * from `count` instead means inverting compute_count's TSC->ticks division,
     * and the two conversions do not compose to the identity — that asymmetry is
     * what made pit diff on every round-trip.
     *
     * The derivation stays as the fallback for a payload that carries no phase
     * (the 86Box mirror, which has no TSC-anchored cycle to describe). */
    UINT32 period = ch0.reload ? ch0.reload : 65536;
    UINT64 now    = guest_now();
    UINT64 elapsed_tsc = 0;
    if (s->ch0_phase_valid) {
        elapsed_tsc = (UINT64)s->ch0_elapsed_tsc;
    } else if (tsc_per_us && c->count <= period) {
        UINT64 elapsed_ticks = (UINT64)(period - c->count);
        elapsed_tsc = (elapsed_ticks * tsc_per_us * 1000000ULL) / PIT_FREQ;
    }
    ch0.cycle_start_tsc = (elapsed_tsc <= now) ? (now - elapsed_tsc) : now;

    /* Recompute interval from reload — same path ch0_reschedule uses. */
    /* A one-shot already past terminal count comes back expired: its single
     * edge was spent before the save, so re-arming would fire a second one. */
    ch0.expired = FALSE;
    if (ch0.running && tsc_per_us && !ch0_is_periodic()) {
        UINT64 need = ((UINT64)period * tsc_per_us * 1000000ULL + PIT_FREQ - 1) / PIT_FREQ;
        if (elapsed_tsc >= need) ch0.expired = TRUE;
    }
    if (ch0.running && tsc_per_us && !ch0.expired) {
        UINT64 interval_us = ch0_is_periodic()
            ? ((UINT64)period * 1000000ULL + PIT_FREQ / 2) / PIT_FREQ
            : ((UINT64)period * 1000000ULL + PIT_FREQ - 1) / PIT_FREQ;
        if (interval_us == 0) interval_us = 1;
        ch0.interval_tsc = tsc_per_us * interval_us;
        ch0.handle = timer_register_bsp(ch0_fire, NULL, interval_us);
        /* ★The first fire ends the cycle the phase is already in — not a whole interval from now (12-11: every §kirq
         *   HV → JIT import pushed the next tick back by the HV stint · DOS TopBench HYBRID −1.7 % BIOS ticks; a snapshot
         *   load lost it once).  The anchor is the elapsed part of the cycle (above). */
        if (elapsed_tsc) {
            UINT64 next = ch0.cycle_start_tsc + (ch0_is_periodic() ? ch0.interval_tsc
                        : ((UINT64)period * tsc_per_us * 1000000ULL + PIT_FREQ - 1) / PIT_FREQ);
            timer_set_next(ch0.handle, next > now ? next : now + 1);
        }
        ch0_arm_edge();          /* §edge-offload — 등록마다 다시 정한다 */
    } else {
        ch0.interval_tsc = 0;
    }

    /* ctr[2] + port 0x61 back into pcspk.  Without this the speaker keeps the
     * PRE-LOAD guest's gate/enable — see the save side. */
    if (s->port61_valid) {
        const pit_snap_ctr_t *c2 = &s->ctr[2];
        pcspk_snap_t sp = {
            .access        = c2->access,
            .mode          = c2->mode,
            .wr_phase      = c2->wr_phase,
            .rd_phase      = c2->rd_phase,
            .wr_latch_lo   = c2->wr_latch_lo,
            .latched       = c2->latched,
            .awaiting_count = c2->awaiting_count,
            .out           = c2->out,
            .port61        = s->port61,
            .latched_value = c2->latched_value,
            .reload        = c2->reload,
            .count         = c2->count,
        };
        pcspk_snap_load(&sp);
    }
    /* ctr[1] — DRAM refresh.  ★A payload whose ctr[1] is entirely zero comes
     * from a saver that does not model CH1 (our own, before 2026-08-11).  Zero
     * there is not «stopped», it is «unknown» — believing it would freeze port
     * 0x61 bit 4 and hang any guest spinning on the refresh toggle, which is
     * exactly the failure this whole change exists to remove.  So keep the
     * running default in that case rather than adopting the hole. */
    {
        const pit_snap_ctr_t *c1 = &s->ctr[1];
        if (c1->reload || c1->running || c1->mode) {
            ch1.mode           = c1->mode;
            ch1.access         = c1->access ? c1->access : 1;
            ch1.bcd            = c1->bcd;
            ch1.wr_phase       = c1->wr_phase;
            ch1.rd_phase       = c1->rd_phase;
            ch1.wr_latch_lo    = c1->wr_latch_lo;
            ch1.latched        = c1->latched ? TRUE : FALSE;
            ch1.latched_value  = c1->latched_value;
            ch1.reload         = (UINT16)c1->reload;
            ch1.running        = c1->running ? TRUE : FALSE;
            ch1.awaiting_count = c1->awaiting_count ? TRUE : FALSE;
        }
        /* Fresh cycle — the phase is not carried (file header). */
        ch1.start_tsc = guest_now();
    }

    /* No 0x61 in the payload (a pre-v3.1 file, or an axis that does not carry
     * it) — say so rather than silently leaving a stuck speaker unexplained. */
    return EFI_SUCCESS;
}

/* ================================================================== */
/* §kirq — the KVM kernel holds the 8254 (HV engine · kirq.h)          */
/* ================================================================== */
/* The handoff speaks pit_snap_v3_t, the chip description the snapshot already uses — ours → payload → kernel, and
 *   kernel → payload → ours (pit_snap_load_ours re-arms our counter 0).  Port 61h stays ours: counter 2's state is
 *   pulled from the kernel on each 61h access and by the audio thread while the speaker drives (pcspk.c).
 *   ★KVM_SET_PIT2 restarts every counter's period at «now» (kvm_pit_load_count) — the export loses counter 0's phase
 *   (≤ one period · once per JIT → HV handoff or snapshot load).  The import keeps it (count_load_time is exact). */
static BOOLEAN g_pit_kern;
#define KRW_LSB 1
#define KRW_MSB 2
#define KRW_W0  3
#define KRW_W1  4
/* Elapsed input clocks since the kernel loaded this counter (KVM's `d` in pit_get_count / pit_get_out). */
static UINT64 kpit_ticks(const kirq_pit_ch_t *k, INT64 now)
{
    if (!k->count_load_time || now <= k->count_load_time) return 0;
    return (UINT64)(((unsigned __int128)(UINT64)(now - k->count_load_time) * PIT_FREQ) / 1000000000ull);
}
static UINT16 kpit_count(const kirq_pit_ch_t *k, UINT64 d)    /* = KVM pit_get_count */
{
    const UINT64 c = k->count ? k->count : 0x10000u;
    switch (k->mode) {
    case 0: case 1: case 4: case 5: return (UINT16)((c - d) & 0xFFFFu);
    case 3:                         return (UINT16)(c - ((2u * d) % c));
    default:                        return (UINT16)(c - (d % c));   /* 2 */
    }
}
static UINT8 kpit_out(const kirq_pit_ch_t *k, UINT64 d)       /* = KVM pit_get_out */
{
    const UINT64 c = k->count ? k->count : 0x10000u;
    switch (k->mode) {
    default:
    case 0: return d >= c;
    case 1: return d < c;
    case 2: return ((d % c) == 0) && d != 0;
    case 3: return (d % c) < ((c + 1) >> 1);
    case 4: case 5: return d == c;
    }
}
static void kpit_to_ctr(const kirq_pit_ch_t *k, pit_snap_ctr_t *c, INT64 now)
{
    memset(c, 0, sizeof *c);
    const BOOLEAN loaded = k->mode <= 5 && k->count_load_time != 0;
    const UINT64 d = kpit_ticks(k, now);
    c->mode           = k->mode <= 5 ? k->mode : 4;
    c->access         = k->rw_mode ? k->rw_mode : KRW_LSB;
    c->bcd            = k->bcd;
    c->gate           = k->gate;
    c->latched        = k->count_latched ? 1 : 0;
    c->latched_value  = k->latched_count;
    c->rd_phase       = k->count_latched ? (k->rw_mode == KRW_W0 && k->count_latched == KRW_MSB)
                                         : (k->read_state == KRW_W1);
    c->wr_phase       = k->write_state == KRW_W1;
    c->wr_latch_lo    = k->write_latch;
    c->status_pending = k->status_latched;
    c->latched_status = k->status;
    c->running        = loaded;
    c->reload         = k->count >= 0x10000u ? 0 : k->count;
    c->count          = loaded ? kpit_count(k, d) : 0;
    c->out            = loaded ? kpit_out(k, d) : 0;
    if (loaded && kvm_backend_kosa() && !k->gate && (k->mode == 2 || k->mode == 3)) c->out = 1;   /* §kirq-pit — the patched kernel's rule */
}
static void ctr_to_kpit(const pit_snap_ctr_t *c, kirq_pit_ch_t *k, UINT8 gate)
{
    memset(k, 0, sizeof *k);
    const UINT8 rw = c->access ? c->access : KRW_LSB;
    k->count       = c->reload ? c->reload : 0x10000u;
    k->rw_mode     = rw;
    k->mode        = (!c->running && !c->awaiting_count && !c->reload) ? 0xFF : c->mode;   /* never programmed = KVM's reset (no timer) */
    k->bcd         = c->bcd;
    k->gate        = gate;
    if (c->latched) {
        k->count_latched = rw == KRW_W0 ? (c->rd_phase ? KRW_MSB : KRW_W0) : rw;
        k->latched_count = c->latched_value;
        k->read_state    = rw;
    } else {
        k->read_state    = rw == KRW_W0 ? (c->rd_phase ? KRW_W1 : KRW_W0) : rw;
    }
    k->write_state    = rw == KRW_W0 ? (c->wr_phase ? KRW_W1 : KRW_W0) : rw;
    k->write_latch    = c->wr_latch_lo;
    k->status_latched = c->status_pending;
    k->status         = c->latched_status;
}
/* ★Counter 0's phase is not in KVM_GET_PIT2: the kernel derives counter 0 from its hrtimer and leaves count_load_time
 *   at 0 (i8254.c kpit_elapsed — only counters 1 · 2 carry it).  What we do know is when OUR export started it (SET_PIT2
 *   starts the period at «now»): while the guest has not reprogrammed it since (same mode · count), the phase counts from
 *   there.  Otherwise it is unknown → the start of a cycle (≤ one period, as the export). */
static INT64  g_kexp_t;
static UINT32 g_kexp_count;
static UINT8  g_kexp_mode, g_kexp_valid;
/* kernel → payload (61h from pcspk, which stays ours). */
static BOOLEAN kpit_to_snap(pit_snap_v3_t *s)
{
    kirq_pit_t k;
    if (!kvm_backend_kpit_get(&k)) return FALSE;
    memset(s, 0, sizeof *s);
    const INT64 now = kvm_backend_kclock_ns();
    if (k.ch[0].mode <= 5 && !(kvm_backend_kosa() && k.ch[0].count_load_time))   /* the patched kernel reports it */
        k.ch[0].count_load_time = (g_kexp_valid && k.ch[0].mode == g_kexp_mode && k.ch[0].count == g_kexp_count) ? g_kexp_t : now;
    for (int i = 0; i < 3; i++) kpit_to_ctr(&k.ch[i], &s->ctr[i], now);
    const kirq_pit_ch_t *k0 = &k.ch[0];
    if (s->ctr[0].running && tsc_per_us) {
        const UINT64 c = k0->count ? k0->count : 0x10000u;
        UINT64 el_ns = k0->count_load_time && now > k0->count_load_time ? (UINT64)(now - k0->count_load_time) : 0;
        if (k0->mode == 2 || k0->mode == 3) {                  /* KVM's period = count · 10⁹ / f (mul_u64_u32_div) — it keeps the load time */
            const UINT64 per = (c * 1000000000ull) / PIT_FREQ;
            if (per) el_ns %= per;
        }
        const UINT64 el_tsc = el_ns * tsc_per_us / 1000u;
        if (el_tsc <= 0xFFFFFFFFull) { s->ch0_elapsed_tsc = (UINT32)el_tsc; s->ch0_phase_valid = 1; }
    }
    pcspk_snap_t sp; pcspk_snap_save(&sp);
    s->port61 = sp.port61 & 0x0F; s->port61_valid = 1;
    s->ctr[2].gate = sp.port61 & 1u;                           /* the kernel sees only rising edges (§kirq-gate) — ours is the latch */
    return TRUE;
}
static void kpit_from_snap(const pit_snap_v3_t *s)
{
    kirq_pit_t k; memset(&k, 0, sizeof k);
    ctr_to_kpit(&s->ctr[0], &k.ch[0], 1);
    ctr_to_kpit(&s->ctr[1], &k.ch[1], 1);
    ctr_to_kpit(&s->ctr[2], &k.ch[2], s->port61_valid ? (s->port61 & 1u) : s->ctr[2].gate);
    if (kvm_backend_kosa()) {                                  /* §kirq-pit — each counter's phase travels (KVM_PIT_FLAGS_OSA_PHASE) */
        const INT64 now = kvm_backend_kclock_ns();
        for (int i = 0; i < 3; i++) {
            const pit_snap_ctr_t *c = &s->ctr[i];
            if (!c->running || k.ch[i].mode > 5) continue;
            UINT64 el_ns;
            if (i == 0 && s->ch0_phase_valid && tsc_per_us) el_ns = (UINT64)s->ch0_elapsed_tsc * 1000u / tsc_per_us;
            else {
                const UINT32 cnt = c->reload ? c->reload : 0x10000u;
                UINT64 d;
                switch (c->mode) {
                case 2:  d = cnt >= c->count ? cnt - c->count : 0; break;
                case 3:  d = (cnt >= c->count ? (cnt - c->count) / 2u : 0) + (c->out ? 0 : cnt / 2u); break;
                default: d = (cnt - c->count) & 0xFFFFu; break;
                }
                el_ns = d * 1000000000ull / PIT_FREQ;
            }
            k.ch[i].count_load_time = now - (INT64)el_ns;
            if (!k.ch[i].count_load_time) k.ch[i].count_load_time = 1;
        }
    }
    g_kexp_valid = kvm_backend_kpit_set(&k);
    g_kexp_t = kvm_backend_kclock_ns(); g_kexp_mode = k.ch[0].mode; g_kexp_count = k.ch[0].count;
}
/* ★§kirq-align (12-11 · 사용자 «1번으로») — KVM_SET_PIT2 starts counter 0's period at «now»: the part of the cycle already
 *   gone is lost on every JIT → HV handoff, and HYBRID hands off many times a second (12-11: guest clock ×2 slow).  So the
 *   handoff waits for our counter 0 to start a cycle and goes right after it — the kernel's «now» is then the cycle start
 *   (error = the fire → loop-top latency).  Cost: the switch to HV comes up to one period later.
 *   TRUE = hand off now.  FALSE = wait: the next fire calls the loop top back. */
static UINT64 g_kal_waits, g_kal_max, g_kal_lost;          /* TSC */
void pit_kirq_align_stats(UINT64 *waits, UINT64 *max_us, UINT64 *lost_us)
{
    *waits = g_kal_waits; *max_us = tsc_per_us ? g_kal_max / tsc_per_us : 0; *lost_us = tsc_per_us ? g_kal_lost / tsc_per_us : 0;
}
BOOLEAN pit_kirq_handoff_ready(void)
{
    static UINT64 wait_since;
    if (!kvm_backend_kirq() || !kvm_backend_kpit() || kvm_backend_kosa() || g_pit_kern) return TRUE;   /* the patched kernel takes the phase */
    lock_t lk; lock_acquire(&lk);
    BOOLEAN ready = TRUE;
    if (ch0.running && ch0_is_periodic() && ch0.handle >= 0 && ch0.interval_tsc) {
        const UINT64 now = guest_now();
        const UINT64 el  = now > ch0.cycle_start_tsc ? now - ch0.cycle_start_tsc : 0;
        UINT64 win = ch0.interval_tsc / 16;                        /* ≤ 1/16 period gone = «right after the fire» */
        if (win < 20u * (UINT64)tsc_per_us) win = 20u * (UINT64)tsc_per_us;
        if (el > win) {
            if (!wait_since) { wait_since = now; g_kal_waits++; }
            if (now - wait_since <= 2 * ch0.interval_tsc + 1000u * (UINT64)tsc_per_us) {   /* a lost fire must not pin the engine */
                g_ktick_notify = TRUE;
                ready = FALSE;
            }
        }
        if (ready) {
            if (wait_since && now - wait_since > g_kal_max) g_kal_max = now - wait_since;
            g_kal_lost += el;                                       /* the part of the cycle KVM_SET_PIT2 drops */
        }
    }
    if (ready) { wait_since = 0; g_ktick_notify = FALSE; }
    lock_release(&lk);
    return ready;
}
void pit_kirq_export(void)
{
    if (g_pit_kern || !kvm_backend_kpit()) return;
    pit_snap_v3_t s;
    pit_snap_save_ours(&s);
    kpit_from_snap(&s);
    lock_t lk; lock_acquire(&lk);
    ch0_halt();                                                /* our counter 0 stops firing — the kernel's runs */
    g_pit_kern = TRUE;
    lock_release(&lk);
}
void pit_kirq_import(void)
{
    if (!g_pit_kern) return;
    pit_snap_v3_t s;
    const BOOLEAN ok = kpit_to_snap(&s);
    g_pit_kern = FALSE;
    {   static unsigned n; if (n++ < 4) serial_printf("[kirq] PIT 가져옴: ch0 mode %u acc %u reload %x count %x running %u phase %u/%u · ch2 mode %u reload %x\n",
            (UINT64)s.ctr[0].mode, (UINT64)s.ctr[0].access, (UINT64)s.ctr[0].reload, (UINT64)s.ctr[0].count, (UINT64)s.ctr[0].running,
            (UINT64)s.ch0_phase_valid, (UINT64)s.ch0_elapsed_tsc, (UINT64)s.ctr[2].mode, (UINT64)s.ctr[2].reload); }
    if (ok) {
        /* 61h is ours and already right — don't replay its write through the load (pcspk_snap_load would). */
        pcspk_snap_t sp; pcspk_snap_save(&sp);
        s.port61 = sp.port61 & 0x0F;
        pit_snap_load_ours(&s, sizeof s);
    }
}
/* Counter 2 kernel → pcspk (port 61h reads OUT2 · the tone's divisor) — no 61h write replay. */
void pit_kirq_ch2_pull(void)
{
    if (!g_pit_kern) return;
    kirq_pit_t k;
    if (!kvm_backend_kpit_get(&k)) return;
    pit_snap_ctr_t c;
    kpit_to_ctr(&k.ch[2], &c, kvm_backend_kclock_ns());
    pcspk_snap_t sp = {
        .access = c.access, .mode = c.mode, .wr_phase = c.wr_phase, .rd_phase = c.rd_phase, .wr_latch_lo = c.wr_latch_lo,
        .latched = c.latched, .awaiting_count = 0, .out = c.out, .port61 = 0,
        .latched_value = c.latched_value, .reload = (UINT16)c.reload, .count = c.count,
    };
    pcspk_ch2_sync(&sp);
}
/* §kirq-gate — counter 2's GATE (61h bit 0) reaches the kernel only on a rising edge in modes 1 / 2 / 5, where KVM
 *   restarts the count (pit_set_gate).  Mode 3 (tones) and 0 / 4 ignore it there, and KVM_SET_PIT2 — the only way
 *   in — restarts counter 0's period too, so a speaker note must not cost a timer tick's phase. */
static void pit_kirq_gate(UINT8 before, UINT8 after)
{
    if (g_pit_kern && kvm_backend_kosa()) {                    /* §kirq-pit — every edge, the kernel keeps the 8254's rules */
        if ((before ^ after) & 1u) kvm_backend_kpit_gate2(after & 1u);
        return;
    }
    if (!g_pit_kern || (before & 1u) || !(after & 1u)) return;
    kirq_pit_t k;
    if (!kvm_backend_kpit_get(&k)) return;
    if (k.ch[2].mode != 1 && k.ch[2].mode != 2 && k.ch[2].mode != 5) return;
    k.ch[2].gate = 1;
    if (kvm_backend_kpit_set(&k) && k.ch[0].mode == g_kexp_mode && k.ch[0].count == g_kexp_count) g_kexp_t = kvm_backend_kclock_ns();   /* counter 0 restarted too */
}

/* §kpit-floor — while the kernel has the 8254 our IRQ0 counts stand still; the Hybrid's keep-up rule reads this instead.
 *   FALSE = ours, not periodic, or IRQ0 masked. */
BOOLEAN pit_kirq_rate(UINT64 *asked_ns, UINT64 *run_ns)
{
    kirq_pit_t k; kirq_pic_t m;
    if (!g_pit_kern || !kvm_backend_kpit_get(&k) || (k.ch[0].mode != 2 && k.ch[0].mode != 3)) return FALSE;
    if (!kvm_backend_kpic_get(0, &m) || (m.imr & 1u)) return FALSE;
    const UINT64 per = (k.ch[0].count ? k.ch[0].count : 0x10000u) * 1000000000ull / PIT_FREQ, fl = kvm_backend_kpit_floor_ns();
    if (!per) return FALSE;
    *asked_ns = per; *run_ns = per > fl ? per : fl;
    return TRUE;
}

static void pit_snap_save(void *buf)
{
    if (g_pit_kern && kpit_to_snap((pit_snap_v3_t *)buf)) return;   /* §kirq — the kernel's is the live chip */
    pit_snap_save_ours(buf);
}
static EFI_STATUS pit_snap_load(const void *buf, UINT32 size)
{
    EFI_STATUS st = pit_snap_load_ours(buf, size);
    if (st == EFI_SUCCESS && g_pit_kern) {                     /* §kirq — loaded into ours, hand it on (our timer stops) */
        kpit_from_snap((const pit_snap_v3_t *)buf);
        lock_t lk; lock_acquire(&lk); ch0_halt(); lock_release(&lk);
    }
    return st;
}

static snapshot_device_ops_t pit_snap_ops = {
    .name        = "pit",
    .magic       = 0x20544950U,    /* 'PIT ' */
    .version     = 3,   /* §pit-snap-8254 */
    .size        = pit_snap_size_fn,
    .fingerprint = NULL,
    .save        = pit_snap_save,
    .load        = pit_snap_load,
};
