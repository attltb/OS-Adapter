#include "vm.h"          /* vcpu — guest CS:IP at the mask event */
#include "guest/pic/pic.h"
#include "guest/command.h"
#include "guest/ioport.h"
#include "lock.h"
#include "tools/debug/debug_printf.h"
#include "tools/snapshot.h"
#include "guest/debug/devlog.h"   /* devlog_rec — audio-diag event ring */
#include "guest/debug/blkring.h"  /* mask-window path capture */
#include "guest/debug/irqev.h"    /* irqev_pic — comprehensive IRQ/PIC event ring */
#include "tools/serial.h"     /* pic_irq_ring_dump — wedge diagnostics */
#include "tools/tsc.h"        /* DBG_CLASSES=IRQ0 report cadence */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "guest/cpu/x86/cpu_mode.h"   /* vcpu_cpu — §pit-reinject is the HV engine's */
#include "tools/timer.h"             /* §pit-reinject-space — 보충 틱의 한 발 타이머 */
#include "guest/irq/kirq.h"          /* §kirq — the kernel may hold the 8259 pair */

/* Cluster B per-device locking (docs/device/DESIGN-DEVICE-LOCKING.md).  The PIC is the
 * single LEAF lock: sparked / EOI'd from the BSP (guest I/O, PIT/RTC/PCI/ATA),
 * the audio worker (SB16 IRQ5), and the present worker (i8042 drain → IRQ1), so
 * its IRR/ISR/IMR are genuinely cross-thread.  Route this file's already-
 * delineated lock_acquire/lock_release critical sections to a dedicated, always-
 * on, NON-recursive pic mutex — replacing the old global kvm_guest_lock that was
 * default-OFF (= no serialization, the IRR/ISR-corruption race).  No pic public
 * fn calls another under the lock (verified) so non-recursive is safe; bsp_kick /
 * pic_mark_irq_dirty run OUTSIDE the lock.  The lock_t arg is vestigial. */
static pthread_mutex_t pic_mtx = PTHREAD_MUTEX_INITIALIZER;
static UINT64 pic_lk_acq;   /* §lock-cycles — 뮤텍스 안에서만 증가 */
#if DEBUG_FREEZE
pthread_mutex_t *pic_watchdog_mutex(void) { return &pic_mtx; }
/* §lock-cycles — 획득 «횟수».  워치독이 «지금 잡혀 있다»(trylock 실패)와
 * «계속 잡혔다 풀렸다»(정상 부하)를 가르는 유일한 신호다.  이 값이 틱 사이에
 * 늘었으면 그 락은 돌고 있는 것이지 물린 것이 아니다 (freeze.c §lock-deadlock). */
UINT64 pic_watchdog_acq(void) { return pic_lk_acq; }  /* freeze.c lock-deadlock probe */
#endif

#undef lock_acquire
#undef lock_release
#define lock_acquire(lkp) do { (void)(lkp); pthread_mutex_lock(&pic_mtx); pic_lk_acq++; } while (0)
#define lock_release(lkp) do { (void)(lkp); pthread_mutex_unlock(&pic_mtx); } while (0)

typedef struct {
    UINT8   imr;            /* Interrupt Mask Register (OCW1) */
    UINT8   isr;            /* In-Service Register */
    UINT8   irr;            /* Interrupt Request Register */
    UINT8   vector_base;    /* ICW2: interrupt vector base */
    UINT8   icw_step;       /* ICW initialization step (0=idle, 1-4=ICW1-4) */
    BOOLEAN need_icw4;      /* ICW1 bit 0: ICW4 needed */
    BOOLEAN read_isr;       /* OCW3: next read returns ISR (else IRR) */
    UINT8   elcr;           /* Edge/Level Control Register */
    UINT8   line_level;     /* Current electrical line level per IRQ (bitmask) */
    /* ICW3 (cascade wiring) as the guest wrote it.  Our cascade is hardwired to
     * IR2 so nothing reads this yet — but it IS guest-written 8259 state, and
     * throwing it away means a snapshot cannot carry the machine's cascade
     * configuration at all.  Recorded so the byte survives; when the cascade
     * stops being hardwired this is already the value to use. */
    UINT8   icw3;
    /* 8259 canonical modes (Bochs pic.cc parity).  Defaults (lowest_priority=7,
     * others 0) make every path identical to the prior fixed-priority/manual-EOI
     * behavior, so non-rotating guests are unaffected. */
    UINT8   lowest_priority;     /* OCW2 rotate/set-priority: lowest-priority IRQ (7 = IRQ0 highest) */
    BOOLEAN special_mask;        /* OCW3 special-mask mode */
    BOOLEAN auto_eoi;            /* ICW4 bit1: AEOI — ISR auto-cleared at acknowledge */
    BOOLEAN rotate_on_autoeoi;   /* OCW2 set/clear rotate-on-AEOI */
} pic_chip_t;

typedef struct {
    pic_chip_t master;      /* I/O ports 0x20-0x21 */
    pic_chip_t slave;       /* I/O ports 0xA0-0xA1 */
} pic_state_t;

static pic_state_t pic;

/* IRQ-deliverability dirty flag (see pic.h).  Seeded to 1 so the first
 * VMRUN dispatches. */
volatile UINT32 __pic_irq_dirty = 1u;

static int pic_grant_bound(const pic_chip_t *chip);
static UINT16 g_relatch;   /* §irq-relatch — below (tentative definition) */
static UINT32 g_irq0_backlog;   /* §pit-reinject — below */
/* §time-fidelity — IRQ0 edges raised · finally lost (merged onto a latched one, not kept by §irq-relatch / §pit-reinject,
 *   line unmasked).  Always counted (two adds per edge): the Hybrid decision reads them per tick (hyb_meter.c). */
static volatile UINT64 g_irq0_fid_raised, g_irq0_fid_lost, g_irq0_fid_merged;
void pic_irq0_fidelity(UINT64 *raised, UINT64 *lost) { *raised = g_irq0_fid_raised; *lost = g_irq0_fid_lost; }
/* §irq-keepup — edges that found the previous IRQ0 still latched (lost, or kept by §irq-relatch / §pit-reinject and so
 *   delivered late, bunched): «this engine does not keep up with the guest's timer rate» */
UINT64 pic_irq0_merged(void) { return g_irq0_fid_merged; }
static int irq0_dlv_on(void);
extern UINT64 g_irq0_blocked, g_irq0_eoi;
extern UINT64 g_pic_collect_calls, g_pic_collect_irq0_pending;
extern UINT64 g_pic_gap_prev_us, g_pic_gap_max_us, g_pic_gap_over14, g_pic_gap_over25;
extern UINT64 g_r2r_prev_us, g_r2r_lt1, g_r2r_lt5, g_r2r_lt10, g_r2r_ge10, g_r2r_u40, g_r2r_u120, g_r2r_u400;
extern UINT64 g_irq0_lowered, g_pic_icw1;
extern UINT64 g_m0_since_us, g_m0_windows, g_m0_total_us, g_m0_max_us, g_m0_over14;
extern UINT16 g_m0_cs, g_m0_ip;
UINT16 g_m0_cs, g_m0_ip;
/* How long IRQ0 stays masked, per window.  ★This is the quantity now: 86Box
 * runs the SAME guest code through these scenes with no slowdown, so the guest
 * masking is not by itself the story — the WINDOW LENGTH is.  A window longer
 * than one PIT period (14.4 ms) means a second raise lands on an IRR bit that
 * is already set, and two ticks become one delivery. */
UINT64 g_m0_since_us, g_m0_windows, g_m0_total_us, g_m0_max_us, g_m0_over14;
/* IRR bit 0 cleared WITHOUT a grant.  Only two paths can: a line lower, and
 * ICW1 re-initialisation.  Half the raises vanish before any collection sees
 * them, so one of these is running ~35 times a second. */
UINT64 g_irq0_lowered, g_pic_icw1;
/* Separation between consecutive IRQ0 RAISES.  There are two sources per game
 * frame — the counter reaching terminal, and the control-word forced edge —
 * and IRR is one bit.  If they land inside one collection window they become a
 * single delivery.  Bucketed, because the mean of "0.1 ms and 28 ms" is a
 * number that describes neither. */
UINT64 g_r2r_prev_us, g_r2r_lt1, g_r2r_lt5, g_r2r_lt10, g_r2r_ge10, g_r2r_u40, g_r2r_u120, g_r2r_u400;
/* Gap between consecutive collections.  One PIT period here is 14.4 ms, so a
 * gap longer than that is a tick that had nowhere to go: the second raise
 * lands on an IRR bit already set and the two become one delivery.  Max plus
 * a bucket count, because an average hides exactly the shape that matters —
 * 151 collections/s can be uniform (6.6 ms apart, nothing lost) or bursty
 * (three in a row, then 28 ms of nothing). */
UINT64 g_pic_gap_prev_us, g_pic_gap_max_us, g_pic_gap_over14, g_pic_gap_over25;
/* How often the vCPU comes to COLLECT a pending interrupt at all.  IRR is one
 * bit per line: two raises before one collection are one delivery.  So if the
 * collection cadence is 35/s while the PIT raises at 70/s, half of them merge
 * — and nothing in the PIC is at fault, the guest simply is not being offered
 * an interrupt often enough. */
UINT64 g_pic_collect_calls, g_pic_collect_irq0_pending;
extern UINT8  g_irq0_block_isr;
extern UINT64 g_irq0_raise, g_irq0_isr_block, g_irq0_lost_irr, g_irq0_lost_inflight, g_irq0_lost_isr, g_irq0_lost_imr;

/* §cascade-derived — the master's IR2 request is a FUNCTION of the slave's
 * pending state, recomputed after every change to slave irr/imr/isr.  It is
 * NOT an edge that gets consumed.
 *
 * 정본 = 86Box src/pic.c pic_update_pending_at():
 *     pic2.int_pending = (find_best_interrupt(&pic2) != -1);
 *     if (pic2.int_pending) pic.irr |=  (1 << pic2.icw3);
 *     else                  pic.irr &= ~(1 << pic2.icw3);
 * called after every state change.  Real 8259 hardware behaves that way: the
 * slave holds its INT output asserted while ANY grantable request remains, so
 * the master's IR2 stays requested.
 *
 * ★What this replaced (the 2026-08-01 koumei freeze bug): we asserted master
 * IRR bit 2 on a slave raise and cleared it UNCONDITIONALLY at grant.  With two
 * slave requests pending, granting the first consumed the cascade bit and the
 * second went invisible — pic_get_pending_vector() and pic_has_pending() both
 * gate the slave scan on master IRR bit 2 — until some new slave raise happened
 * to re-assert it.  Measured signature: sIRR=0x80 unmasked, sISR=0, mISR=0, and
 * IRQ15 never injected for 13 s while IRQ0 kept flowing.  It stranded a CD
 * completion IRQ, so GSCDROM.SYS spun out its full ~234-tick timeout inside a
 * 16-bit driver and starved Win3.1's cooperative scheduler.  Mouse-only trigger
 * because IRQ12 and IRQ15 are BOTH on the slave; keyboard (IRQ1) is on the
 * master and never touches the cascade bit.
 *
 * Caller must hold the pic lock. */
static void pic_update_cascade(void)
{
    int sbound = pic_grant_bound(&pic.slave);
    UINT8 sreq = (UINT8)(pic.slave.irr & ~pic.slave.imr
                & (UINT8)((sbound >= 8) ? 0xFFu : ((1u << sbound) - 1u)));
    if (sreq) pic.master.irr |=  (UINT8)(1 << 2);
    else      pic.master.irr &= (UINT8)~(1 << 2);
}

/* Forward decl — definition is in the snapshot section below. */
static snapshot_device_ops_t pic_snap_ops;

/* ================================================================== */
/* IRQ lifecycle ring (debug) — records RAISE/INJECT/EOI with the      */
/* master IRR/ISR snapshot at each step.  Dumped by the freeze/hammer  */
/* watchdog at a wedge to show whether an ISR bit is stuck in-service   */
/* (EOI never arrived) vs the line never re-raising.  Recorders run     */
/* under the pic lock at their call sites; reads here are benign.       */
/* ================================================================== */
enum { PICEV_RAISE = 0, PICEV_INJECT = 1, PICEV_EOI = 2 };
/* PIC lifecycle quick-look ring (feeds pic_irq_ring_dump wedge diagnostic).
 * Pure diagnostic → folded into DEBUG_IRQEV (which also carries the richer
 * irqev_pic mirror below); compiled out (no buffer) unless armed. */
#if DEBUG_MODE >= 1 && DEBUG_IRQEV
#define PIC_RING_SZ 256
static struct { UINT8 ev; UINT8 irq; UINT8 mirr; UINT8 misr; } g_pic_ring[PIC_RING_SZ];
static UINT32 g_pic_ring_n;
#endif

static void pic_ring_rec(UINT8 ev, UINT8 irq)
{
#if DEBUG_MODE >= 1 && DEBUG_IRQEV
    /* record all IRQs (PIT included) — need EOI interleaving around the stranding */
    UINT32 i = g_pic_ring_n++ % PIC_RING_SZ;
    g_pic_ring[i].ev   = ev;
    g_pic_ring[i].irq  = irq;
    g_pic_ring[i].mirr = pic.master.irr;
    g_pic_ring[i].misr = pic.master.isr;
#endif
    devlog_rec(DEVLOG_PIC, ev, irq,
               (UINT32)pic.master.irr | ((UINT32)pic.master.isr << 8));
    /* Mirror into the comprehensive irqev ring with the FULL master+slave state.
     * PICEV_RAISE/INJECT/EOI (0/1/2) → IRQEV_RAISE/INJECT/EOI. */
    static const UINT8 ev2k[3] = { IRQEV_RAISE, IRQEV_INJECT, IRQEV_EOI };
    irqev_pic(ev2k[ev < 3 ? ev : 0], irq,
              pic.master.irr, pic.master.isr, pic.master.imr,
              pic.slave.irr,  pic.slave.isr,  pic.slave.imr);
}

void pic_irq_ring_dump(void)
{
#if DEBUG_MODE >= 1 && DEBUG_IRQEV
    static const char *evn[3] = { "RAISE ", "INJECT", "EOI   " };
    serial_printf("[pic-ring] n=%u | master IRR=%x ISR=%x IMR=%x | slave IRR=%x ISR=%x IMR=%x\n",
                  (UINT64)g_pic_ring_n,
                  (UINT64)pic.master.irr, (UINT64)pic.master.isr, (UINT64)pic.master.imr,
                  (UINT64)pic.slave.irr,  (UINT64)pic.slave.isr,  (UINT64)pic.slave.imr);
    UINT32 cnt   = g_pic_ring_n < PIC_RING_SZ ? g_pic_ring_n : PIC_RING_SZ;
    UINT32 start = g_pic_ring_n < PIC_RING_SZ ? 0 : g_pic_ring_n % PIC_RING_SZ;
    for (UINT32 k = 0; k < cnt; k++) {
        UINT32 i = (start + k) % PIC_RING_SZ;
        UINT8 ev = g_pic_ring[i].ev;
        serial_printf("[pic-ring] %s irq=%u -> mIRR=%x mISR=%x\n",
                      evn[ev < 3 ? ev : 0], (UINT64)g_pic_ring[i].irq,
                      (UINT64)g_pic_ring[i].mirr, (UINT64)g_pic_ring[i].misr);
    }
#endif
}

/* ================================================================== */
/* Init                                                               */
/* ================================================================== */

void pic_init(void)
{
    /* Master PIC: vector base 0x08 (IRQ0-7 → INT 08h-0Fh) */
    pic.master.vector_base = 0x08;
    pic.master.imr = 0x00;  /* all unmasked */
    pic.master.isr = 0x00;
    pic.master.irr = 0x00;
    g_relatch = 0;
    g_irq0_backlog = 0;
    pic.master.icw_step = 0;
    pic.master.need_icw4 = FALSE;
    pic.master.read_isr = FALSE;
    pic.master.elcr = 0x00;        /* all edge-triggered */
    pic.master.line_level = 0x00;
    pic.master.lowest_priority = 7;
    pic.master.special_mask = FALSE;
    pic.master.auto_eoi = FALSE;
    pic.master.rotate_on_autoeoi = FALSE;

    /* Slave PIC: vector base 0x70 (IRQ8-15 → INT 70h-77h) */
    pic.slave.vector_base = 0x70;
    pic.slave.imr = 0x00;
    pic.slave.isr = 0x00;
    pic.slave.irr = 0x00;
    pic.slave.icw_step = 0;
    pic.slave.need_icw4 = FALSE;
    pic.slave.read_isr = FALSE;
    pic.slave.elcr = 0x00;
    pic.slave.line_level = 0x00;
    pic.slave.lowest_priority = 7;
    pic.slave.special_mask = FALSE;
    pic.slave.auto_eoi = FALSE;
    pic.slave.rotate_on_autoeoi = FALSE;

    snapshot_register(&pic_snap_ops);
}

/* ================================================================== */
/* ICW/OCW handling for a single chip                                 */
/* ================================================================== */

/* Bochs clear_highest_interrupt parity: clear the highest-priority in-service
 * bit, priority order starting at (lowest_priority+1) and wrapping.  Returns the
 * cleared IRQ index (0-7) or -1.  Default lowest_priority=7 → starts at 0 =
 * clears the lowest-numbered ISR bit (== the prior fixed-priority behavior). */
static int pic_clear_highest_isr(pic_chip_t *chip)
{
    int start = (chip->lowest_priority + 1) & 7;
    int irq = start;
    do {
        if (chip->isr & (1 << irq)) { chip->isr &= (UINT8)~(1 << irq); return irq; }
        irq = (irq + 1) & 7;
    } while (irq != start);
    return -1;
}

static void pic_write_cmd(pic_chip_t *chip, UINT8 val, const char *name)
{
    if (val & 0x10) {
        /* ICW1: bit 4 set → initialization sequence */
        chip->icw_step = 1;
        chip->need_icw4 = (val & 0x01) != 0;
        if (irq0_dlv_on() && chip == &pic.master) g_pic_icw1++;
        chip->isr = 0;
        chip->irr = 0;
        g_relatch &= (UINT16)(chip == &pic.master ? 0xFF00u : 0x00FFu);   /* §irq-relatch — this chip's lines too */
        if (chip == &pic.master) g_irq0_backlog = 0;                        /* §pit-reinject */
        chip->imr = 0;
        chip->read_isr = FALSE;
        pic_update_cascade();      /* §cascade-derived — slave cleared → drop IR2 */
        debug_printf(DBG_CLS_PIC, "%s ICW1 val=%x need_icw4=%d\n",
                     name, (UINT64)val, (INT64)chip->need_icw4);
        return;
    }

    if ((val & 0x18) == 0x00) {
        /* OCW2: EOI commands */
        /* OCW2 full decode (Bochs pic.cc parity).  cmd = bits 7:5. */
        UINT8 cmd  = (val >> 5) & 0x07;
        UINT8 base = (chip == &pic.master) ? 0 : 8;
        switch (cmd) {
        case 0x01: {  /* non-specific EOI */
            int c = pic_clear_highest_isr(chip);
            if (irq0_dlv_on() && chip == &pic.master && c == 0) g_irq0_eoi++;
            if (c >= 0) pic_ring_rec(PICEV_EOI, (UINT8)(base + c));
            break;
        }
        case 0x05: {  /* rotate on non-specific EOI */
            int c = pic_clear_highest_isr(chip);
            if (c >= 0) { chip->lowest_priority = (UINT8)c;
                          pic_ring_rec(PICEV_EOI, (UINT8)(base + c)); }
            break;
        }
        case 0x03: {  /* specific EOI */
            UINT8 b = val & 0x07;
            if (irq0_dlv_on() && chip == &pic.master && b == 0) g_irq0_eoi++;
            chip->isr &= (UINT8)~(1 << b);
            pic_ring_rec(PICEV_EOI, (UINT8)(base + b));
            break;
        }
        case 0x07: {  /* specific EOI + rotate */
            UINT8 b = val & 0x07;
            chip->isr &= (UINT8)~(1 << b);
            chip->lowest_priority = b;
            pic_ring_rec(PICEV_EOI, (UINT8)(base + b));
            break;
        }
        case 0x06:    /* set priority */          chip->lowest_priority = val & 0x07; break;
        case 0x04:    /* set rotate-on-AEOI */    chip->rotate_on_autoeoi = TRUE;  break;
        case 0x00:    /* clear rotate-on-AEOI */  chip->rotate_on_autoeoi = FALSE; break;
        case 0x02:    /* no-op */                 break;
        }
        /* §cascade-derived — the guest's EOI (or a priority-rotate) can unblock
         * a slave request that pic_grant_bound() was masking.  Re-derive IR2 so
         * the next dispatch sees it; without this the remaining request waits
         * for an unrelated new slave raise. */
        pic_update_cascade();
        return;
    }

    if ((val & 0x18) == 0x08) {
        /* OCW3 */
        /* OCW3 special-mask mode (bits 6:5): 0x40 = clear, 0x60 = set (Bochs). */
        if ((val & 0x60) == 0x60)       chip->special_mask = TRUE;
        else if ((val & 0x60) == 0x40)  chip->special_mask = FALSE;
        if (val & 0x02) {
            chip->read_isr = (val & 0x01) != 0;
            debug_printf(DBG_CLS_PIC, "%s OCW3 read_reg_select isr=%d\n",
                         name, (INT64)chip->read_isr);
        } else {
            debug_printf(DBG_CLS_PIC, "%s OCW3 val=%x (no read-reg change)\n",
                         name, (UINT64)val);
        }
        return;
    }
}

static void pic_write_data(pic_chip_t *chip, UINT8 val, const char *name)
{
    if (chip->icw_step > 0) {
        switch (chip->icw_step) {
        case 1:     /* ICW2: vector base */
            chip->vector_base = val & 0xF8;
            debug_printf(DBG_CLS_PIC, "%s ICW2 vector_base=%x\n",
                         name, (UINT64)chip->vector_base);
            chip->icw_step = 2;
            break;
        case 2:     /* ICW3: cascade config — record; our cascade is hardwired to IR2 */
            chip->icw3 = val;
            debug_printf(DBG_CLS_PIC, "%s ICW3 cascade=%x\n",
                         name, (UINT64)val);
            chip->icw_step = chip->need_icw4 ? 3 : 0;
            break;
        case 3:     /* ICW4: mode config — bit1 = AEOI (Bochs auto_eoi) */
            chip->auto_eoi = (val & 0x02) != 0;
            debug_printf(DBG_CLS_PIC, "%s ICW4 val=%x auto_eoi=%d\n",
                         name, (UINT64)val, (INT64)chip->auto_eoi);
            chip->icw_step = 0;
            break;
        }
        return;
    }

    /* OCW1: IMR write */
    if (irq0_dlv_on() && chip == &pic.master) {
        UINT8 was = chip->imr & 1, now = val & 1;
        UINT64 nu = tsc_to_us(tsc_now());
        if (!was && now) {                    /* unmasked -> masked */
            g_m0_since_us = nu;
            /* ★WHO masks it.  86Box splits this scene into 70 short windows a
             * second where we make 35 long ones — different window COUNT means
             * the guest is taking a different branch, not just running slower.
             * The caller's address is what names that branch, and it is the one
             * value both axes can print at the identical event. */
            g_m0_cs = (UINT16)vcpu_seg_sel(vcpu, VM_SEG_CS);
            g_m0_ip = (UINT16)(vcpu_rip(vcpu) & 0xFFFF);
        } else if (was && !now && g_m0_since_us) {   /* masked -> unmasked */
            UINT64 w = nu - g_m0_since_us;
            g_m0_windows++;
            g_m0_total_us += w;
            if (w > g_m0_max_us) g_m0_max_us = w;
            if (w > 14400) {
                g_m0_over14++;
                /* ★Pin the event, then read the path.  The window that just
                 * ended is the one that swallowed a PIT tick; the ring holds
                 * the blocks that ran inside it, so dumping HERE (once) gives
                 * the code we are stuck in — as opposed to enumerating
                 * suspects, which is how the last several rounds went
                 * (feedback_pin_the_event_then_trace_dont_enumerate_suspects). */
                static int dumped = 0;
                if (!dumped) {
                    dumped = 1;
                    blkring_dump_file_path("/BLKMASK.BIN");
                    serial_print("[IRQ0-DLV] ★blkring dumped at an over-period "
                                 "mask window -> /BLKMASK.BIN\n");
                }
            }
            g_m0_since_us = 0;
        }
    }
    chip->imr = val;
    /* §cascade-derived — unmasking a slave line must re-assert IR2, masking the
     * last one must drop it.  VPICD masks/unmasks IRQs constantly, so this is a
     * hot path for the stranded-request bug, not a corner case. */
    pic_update_cascade();
    debug_printf(DBG_CLS_PIC, "%s OCW1 imr=%x\n", name, (UINT64)val);
    irqev_pic(IRQEV_MASK, (chip == &pic.master) ? 0 : 1,
              pic.master.irr, pic.master.isr, pic.master.imr,
              pic.slave.irr,  pic.slave.isr,  pic.slave.imr);
}

static UINT8 pic_read_cmd(pic_chip_t *chip)
{
    return chip->read_isr ? chip->isr : chip->irr;
}

static UINT8 pic_read_data(pic_chip_t *chip)
{
    return chip->imr;
}

/* ================================================================== */
/* I/O port callbacks (ioport dispatcher interface)                   */
/* ================================================================== */

static UINT8 pic_io_read(UINT16 port)
{
    lock_t lk;
    lock_acquire(&lk);
    UINT8 val;
    switch (port) {
    case 0x20: val = pic_read_cmd(&pic.master);  break;
    case 0x21: val = pic_read_data(&pic.master); break;
    case 0xA0: val = pic_read_cmd(&pic.slave);   break;
    case 0xA1: val = pic_read_data(&pic.slave);  break;
    default:   val = 0xFF; break;
    }
    lock_release(&lk);
    return val;
}

static void pic_io_write(UINT16 port, UINT8 val)
{
    lock_t lk;
    lock_acquire(&lk);
    switch (port) {
    case 0x20: pic_write_cmd (&pic.master, val, "master"); break;
    case 0x21: pic_write_data(&pic.master, val, "master"); break;
    case 0xA0: pic_write_cmd (&pic.slave,  val, "slave");  break;
    case 0xA1: pic_write_data(&pic.slave,  val, "slave");  break;
    default: break;
    }
    lock_release(&lk);

    /* After EOI (OCW2) or mask change (OCW1/ICW), any IRR bit that was
     * blocked by priority/ISR or a just-lifted mask now has room to
     * fire.  Mark the deliverability dirty flag so the run loop re-
     * evaluates injection before the next VMRUN; the newly unblocked
     * vector lands on the next entry.
     * ★Only when a grantable IRQ actually exists after the write.  The flag is the
     * one signal the JIT's IN/OUT windows read, and it is a LEVEL (kept while IF=0),
     * so marking it on writes that cannot unblock anything — OCW3 register selects,
     * same-value masks — made every later IN/OUT window leave the block until the
     * next IF=1 boundary.  Measured 2026-10-11 (Win3.1 386enh desktop): VPICD's
     * `out 20h` (OCW3) under CLI set it with nothing pending; the following IN/OUT
     * windows exited ~55 k/s with pic_has_pending() false.  A raise from another
     * thread between the release above and this check marks the flag itself. */
    if (pic_has_pending())
        pic_mark_irq_dirty();
}

void pic_ioport_init(void)
{
    /* i8259A: byte-only, rw.  Master 0x20/0x21, slave 0xA0/0xA1. */
    ioport_set_read8 (0x20, pic_io_read);
    ioport_set_write8(0x20, pic_io_write);
    ioport_set_read8 (0x21, pic_io_read);
    ioport_set_write8(0x21, pic_io_write);
    ioport_set_read8 (0xA0, pic_io_read);
    ioport_set_write8(0xA0, pic_io_write);
    ioport_set_read8 (0xA1, pic_io_read);
    ioport_set_write8(0xA1, pic_io_write);
    /* §pic-nopace — 버스 시간 0.  86Box 정본 `pic.c` 도 청구하지 않는다 (ISA_CYCLES 는 PIT · RTC · 61h · OPL 등 «시간 기준»
     *   포트만).  ISA 기본 1300 ns 면 Win95 의 1 ms IRQ0 하나 (21h 가림 · 20h EOI · 21h 풂) 에 3.9 µs — 86Box 의 그
     *   인터럽트 전체 (2.6 µs) 보다 길었다 (docs/cpu/DESIGN-PERF-CASES.md §11). */
    ioport_set_nopace(0x20); ioport_set_nopace(0x21);
    ioport_set_nopace(0xA0); ioport_set_nopace(0xA1);
}

/* ================================================================== */
/* IRQ operations                                                     */
/* ================================================================== */

/* Edge-triggered one-shot event: unconditionally set IRR.
 *
 * No line_level tracking: from the PIC's (and software's) point of
 * view, there's no observable difference between "line has been high
 * for a while" and "line just now went high".  IRR clearing is always
 * via INTA/ICW1, never via the line falling. */
/* Internal helper — sets IRR.bit, optionally honoring the
 * in-service guard.  Two callers differ only in `coalesce`. */
/* Per-line lifetime raise counter (diagnostic).  Plain u32 stores under the
 * pic lock at every latch site; read racily by pic_debug_raise_counts().  Lets
 * a wedge dump answer "which device lines are still firing while the guest
 * spins waiting for an IRQ" — a mask/pending snapshot alone cannot. */
static UINT32 g_pic_raise_cnt[16];
/* §merge-loss — 합치기 없는 소스에서 «이미 선 IRR 비트에 다시 올린» 횟수 = 잃은
 * 이벤트.  공개 접근자로 빼서 장치 자가검사가 자기 선의 수를 읽는다. */
static UINT32 g_pic_merge_lost[16];
UINT32 pic_merge_lost(UINT8 irq) { return (irq < 16) ? g_pic_merge_lost[irq] : 0; }

/* ★§irq-relatch (2026-11-27) — a deferred-ACK HV backend (kvm.c · whpx.c: the ACK IRR→ISR waits for the backend to
 *   CONFIRM delivery, at the next exit — the keyboard-wedge rule) leaves a delivered IRQ's IRR bit set until then.  On
 *   the chip the CPU's INTA cleared it at delivery, so the NEXT edge latches.  Here that edge found IRR set and merged:
 *   Win98 Super Tetris's 1.93 kHz PIT lost ~half its IRQ0s on WHPX (EOI 990/s of 1926 raises · 80 % of the losses
 *   onto the injected-but-unconfirmed vector) — the game's tick-paced stretches ran ~2× long on HV, and Hybrid's
 *   decision (exits · guest time) could not see it.  An edge onto the in-flight vector is kept as one re-latch, set
 *   back into IRR by that vector's ACK (pic_ack_vector).  One per line, as the chip's IRR holds one. */
static UINT16 g_relatch;
/* ★§pit-reinject (2026-11-27) — where guest time is the wall clock (the HV engine · Hybrid on either engine — §mode-g) an IRQ0 edge that finds the previous one still latched and NOT yet
 *   injectable (the guest has IF=0) is kept as a backlog tick and latched again after the next IRQ0 ACK.  Why: the guest's
 *   IF=0 stretches are long on HV only because of OUR exits — Win98 Super Tetris writes AdLib registers with IF=0, each
 *   write + ~35 status-port delay reads = ~40 exits × ~18 µs ≈ 0.7 ms > its 520 µs PIT period (a P2-300 does those reads
 *   in ~1 µs; the JIT loses none).  Lost ticks = guest time falling behind = its tick-paced stretches running long.
 *   Under Hybrid the JIT lost 18 % the same way (wall-clock G: an IF=0 stretch slower than the
 *   chip's).  JIT_ONLY (ledger G — guest time slows with the emulation) keeps the chip's exact behaviour.
 *   This is KVM's in-kernel PIT «reinject» idea, limited to where our latency causes it.  Cap 8 ticks.
 *   HV_PIT_REINJECT=0 turns it off. */
BOOLEAN pit_reinject_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("HV_PIT_REINJECT"); on = !(e && e[0] == '0'); }
    extern BOOLEAN hyb_hybrid_on(void);
    return on && (vcpu_cpu() == VCPU_CPU_HV_ONLY || hyb_hybrid_on());   /* the wall clock is guest time (HV · Hybrid) */
}
/* ★§pit-reinject-space (12-08) — 쌓인 틱은 IRQ0 을 받는 그 자리 (ACK) 에서 곧바로 다시 세우지 않는다: 채널 0 반 주기 뒤의 한 발
 *   타이머가 하나씩 세운다.  곧바로 세우면 게스트의 EOI 직후 다음 IRQ0 이 들어가 «수십 µs 간격» 으로 몰렸다 — 실기의 8254 는 한 주기
 *   (DOOM2 140 Hz = 7 ms) 보다 가깝게 IRQ0 을 내지 않는다.  윈도우 박스 DOOM2 (JIT_ONLY → HYBRID 라이브 전환 직후 JIT → HV) 에서
 *   셋이 ~60 µs 간격으로 몰렸고 게스트는 세 번째 EOI 를 내지 않았다 — ISR0 이 영영 서서 IRQ1 · IRQ5 까지 막혀 SB16 이 한 블록을
 *   되풀이했다 (HV_PIT_REINJECT=0 이면 0/3 · 켜면 4/5 재현).  반 주기 = 보충 속도는 실기의 두 배까지 · 간격은 실기 주기의 절반 이상. */
static BOOLEAN g_bl_arm;          /* ACK 가 «쌓인 것이 있다» 를 봤다 — 잠금 밖에서 타이머를 건다 */
static int     g_bl_timer = -1;   /* 걸린 한 발 (휠 손잡이) */
static UINT64  g_bl_armed_tsc;
static void pit_backlog_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    timer_unregister(g_bl_timer); g_bl_timer = -1;
    lock_t lk; lock_acquire(&lk);
    BOOLEAN go = g_irq0_backlog && !(pic.master.irr & 1u);   /* 진짜 엣지가 이미 래치돼 있으면 그것이 이번 틱 — 다음 ACK 가 다시 건다 */
    if (go) g_irq0_backlog--;
    lock_release(&lk);
    if (go) pic_spark_irq_coalesce(0);
}
void pit_backlog_arm(void)
{
    if (!g_bl_arm) return;
    g_bl_arm = FALSE;
    extern UINT32 pit_ch0_period_us(void);
    UINT64 half = pit_ch0_period_us() / 2u; if (half < 50u) half = 50u;
    if (g_bl_timer >= 0) {                                    /* 이미 걸림 — 스냅샷 로드 등으로 휠에서 사라졌으면 다시 */
        if (tsc_now() - g_bl_armed_tsc < (half * 4u + 1000u) * tsc_per_us) return;
        timer_unregister(g_bl_timer); g_bl_timer = -1;
    }
    g_bl_armed_tsc = tsc_now();
    g_bl_timer = timer_register_bsp(pit_backlog_fire, NULL, half);
}
static int pic_line_vector(UINT8 irq)
{
    return irq < 8 ? pic.master.vector_base + irq : pic.slave.vector_base + (irq - 8);
}
static BOOLEAN pic_line_in_flight(UINT8 irq)
{
    extern int kvm_backend_extint_in_flight_vec(void);
    int v = kvm_backend_extint_in_flight_vec();
    return v >= 0 && v == pic_line_vector(irq);
}

static void pic_spark_irq_impl(UINT8 irq, BOOLEAN coalesce)
{
    pic_chip_t *chip;
    UINT8 bit;
    BOOLEAN slave = FALSE;

    if (irq < 8) {
        chip = &pic.master;
        bit  = irq;
    } else if (irq < 16) {
        chip = &pic.slave;
        bit  = irq - 8;
        slave = TRUE;
    } else {
        return;
    }

    lock_t lk;
    lock_acquire(&lk);

    if (irq == 0 && !slave) {                                               /* §time-fidelity · §irq-keepup */
        g_irq0_fid_raised++;
        /* ★§keepup-dev (12-05) — vCPU 스레드가 HV exit 의 장치 처리기 안에 있는 동안 온 엣지는 세지 않는다 (vcpu.c g_vcpu_in_dev).
         *   처리기가 오래 걸리면 (Glide 패스스루 호스트 호출 ~2.4 ms) 그동안 IRQ0 은 IRR 에서 기다린다 — JIT 에서도 같은 처리기가 같은
         *   시간 vCPU 를 잡으므로 «엔진이 못 따라감» 이 아니다.  Win98 Q2 timedemo (1 kHz) 에서 30 % 가 그렇게 잡혀 HV_ONLY 판에서
         *   keepup 이 961 번 섰고 (IRQ0 lost 0) · 자연 Hybrid 는 JIT 에 60 초 묶였다 (110 swaps/s · HV 226). */
        extern volatile BOOLEAN g_vcpu_in_dev;
        if ((pic.master.irr & 1u) && !(pic.master.imr & 1u) && !g_vcpu_in_dev) g_irq0_fid_merged++;
    }
    if (irq == 0 && irq0_dlv_on()) {
        g_irq0_raise++;
        UINT64 nu = tsc_to_us(tsc_now());
        if (g_r2r_prev_us) {
            UINT64 d = nu - g_r2r_prev_us;
            if (d < 40) g_r2r_u40++; else if (d < 120) g_r2r_u120++; else if (d < 400) g_r2r_u400++;   /* µs — a batch vs a period */
            if (d < 1000) g_r2r_lt1++; else if (d < 5000) g_r2r_lt5++;
            else if (d < 10000) g_r2r_lt10++; else g_r2r_ge10++;
        }
        g_r2r_prev_us = nu;
    }
    if ((chip->irr & (UINT8)(1 << bit)) && !(g_relatch & (1u << irq)) && pic_line_in_flight(irq)) {
        g_relatch |= (UINT16)(1u << irq);                   /* §irq-relatch — latches again at the in-flight one's ACK */
        g_pic_raise_cnt[irq]++;
    } else if (coalesce && (chip->isr & (UINT8)(1 << bit)) && (chip->irr & (UINT8)(1 << bit))) {
        if (irq == 0 && irq0_dlv_on()) g_irq0_isr_block++;
        if (irq == 0 && !(chip->imr & 1u)) g_irq0_fid_lost++;              /* §time-fidelity */
        /* Coalesce: vector in service AND an edge already latched — drop
         * this one.  That is the 8259 itself: IRR holds one request per
         * line, so while the handler runs the FIRST new edge is kept and
         * delivered after EOI, and only the ones after it are lost.
         * ★It used to drop on ISR alone, which threw that first edge away
         * too — FBGFX's 1 kHz timer (FMINES) lost one tick per 1.6 ms
         * screen update, ~6 % of IRQ0 where real hardware loses ~3 %.
         * Used only by periodic sources (PIT, RTC).  Queue-driven sources
         * (i8042 kbd chain, FDC, ATA, ...) must NOT use this path; their
         * second spark represents new queued data that the guest must
         * receive after EOI. */
        debug_printf(DBG_CLS_PIC, "coalesce_drop irq=%d\n", (UINT64)irq);
    } else {
        /* §merge-loss — **이미 서 있는 IRR 비트에 다시 올리는 것**은, 합치기를
         * 쓰지 않는(queue-driven) 소스에서는 **확정적으로 잃은 이벤트**다.
         * IRR 은 선당 한 비트라 두 사건이 하나의 전달이 되고, 그 소스들은
         * (kbd 체인 · FDC · ATA · SB16 블록완료 · NIC RX) 각 사건이 «새 데이터»
         * 를 뜻하므로 실기라면 게스트가 둘 다 봤어야 한다.
         * ★합치는 소스(PIT/RTC)의 병합은 «설계» 이므로 여기 안 센다 — 그쪽은
         * 실기의 한 주기 한 래치를 흉내내는 것이다.
         * 비용: 래치당 비교 하나.  이 수가 크면 그 선의 상류가 **엣지를 버스트로
         * 쏟고 있다**는 뜻이고, 그건 장치 쪽에서 고칠 일이다. */
        if (!coalesce && (chip->irr & (UINT8)(1 << bit)))
            g_pic_merge_lost[irq]++;
        if (irq == 0 && !slave && (chip->irr & 1u)) {
            if (!(chip->isr & 1u) && pit_reinject_on() && g_irq0_backlog < 8) g_irq0_backlog++;   /* §pit-reinject */
            else if (!(chip->imr & 1u)) g_irq0_fid_lost++;                                      /* §time-fidelity */
        }
        if (irq == 0 && irq0_dlv_on() && (chip->irr & 1u)) {       /* an IRQ0 edge onto a still-latched one = lost */
            extern BOOLEAN kvm_backend_extint_in_flight(void);
            g_irq0_lost_irr++;
            if (kvm_backend_extint_in_flight()) g_irq0_lost_inflight++;
            else if (chip->isr & 1u) g_irq0_lost_isr++;
            else if (chip->imr & 1u) g_irq0_lost_imr++;
        }
        chip->irr |= (UINT8)(1 << bit);
        g_pic_raise_cnt[irq]++;
    }

    if (slave) {
        /* §cascade-derived — recompute master IR2 from the slave's pending
         * state instead of poking a one-shot edge.  The old coalesce guard
         * (skip the assert while a slave IRQ is in service) is now implicit:
         * pic_grant_bound() inside the recompute already blocks equal/lower
         * priority slave requests, and a HIGHER-priority one legitimately
         * re-requests the cascade. */
        pic_update_cascade();
    }
    pic_ring_rec(PICEV_RAISE, irq);
    lock_release(&lk);
}

/* Snapshot-resume window guard: set across the ENTIRE load→first-instruction
 * window (vmm_main.c, alongside tsc_pause).  The guest is NOT running, so any
 * host event that arrives during the load (SDL mouse/kbd → PS/2 → IRQ12/1,
 * device completions, etc.) must NOT latch a guest IRQ — otherwise the restored
 * (faithful) IRR gains a spurious pending IRQ that the window-entry delivery
 * then vectors into an ISR at gcount 0, a load-ENVIRONMENT artifact (appliance
 * gets it, headless prun doesn't) that corrupts snapshot-based repro/bisection.
 * tsc_pause alone only freezes the GUEST-clock PIT, not async host-device IRQs. */
BOOLEAN        g_pic_load_freeze   = FALSE;
static BOOLEAN g_pic_inject_active = FALSE;

/* ================================================================== */
/* §kirq — the KVM kernel holds the 8259 pair (HV engine · kirq.h)      */
/* ================================================================== */
/* While g_pic_kern a device's line change goes to KVM_IRQ_LINE (under our lock, so a handoff cannot slip between the
 *   flag and the ioctl) and our model is not touched — except line_level, which is where a held line is remembered for
 *   the way back.  The kernel's model is QEMU-KVM's: a spark is a 0→1 edge (on a held line: drop and raise again),
 *   a lower or revoke only drops the line (an edge request already in IRR stays — ours would drop it). */
static BOOLEAN g_pic_kern;
enum { KF_RAISE, KF_LOWER, KF_SPARK };
static BOOLEAN pic_kfwd(UINT8 irq, int how)
{
    if (!g_pic_kern || irq >= 16) return FALSE;
    if (irq == 0 && kvm_backend_kpit()) return TRUE;          /* the kernel PIT drives IRQ0 — a straggler edge of ours is dropped */
    lock_t lk;
    lock_acquire(&lk);
    if (!g_pic_kern) { lock_release(&lk); return FALSE; }
    pic_chip_t *chip = irq < 8 ? &pic.master : &pic.slave;
    const UINT8 mask = (UINT8)(1u << (irq & 7));
    switch (how) {
    case KF_RAISE: chip->line_level |= mask;  kvm_backend_irq_line(irq, TRUE);  break;
    case KF_LOWER: chip->line_level &= ~mask; kvm_backend_irq_line(irq, FALSE); break;
    default:
        if (chip->line_level & mask) { kvm_backend_irq_line(irq, FALSE); kvm_backend_irq_line(irq, TRUE); }
        else                         { kvm_backend_irq_line(irq, TRUE);  kvm_backend_irq_line(irq, FALSE); }
        break;
    }
    lock_release(&lk);
    return TRUE;
}
/* ★§kirq-pulse (2027-01-01) — master lines only KVM itself drives: IRQ0 (its 8254) and IRQ2 (the cascade).  KVM moves them as a
 *   pulse, 1 then 0, and KVM_GET_IRQCHIP can land in between — last_irr then says «high», and that is never a held line.  Carried back
 *   at the next JIT → HV handoff it swallowed the first tick: no 0→1 edge, no IRR, no EOI, and KVM's reinject waits for that EOI
 *   before it sends another — IRQ0 dead until the next handoff (Super Tetris froze; opening the menu revived it).  With the 8254
 *   at 5 kHz one read in ~1400 lands there.  So these levels do not travel, either way. */
static UINT8 kpic_pulse_lines(void) { return (UINT8)((1u << 2) | (kvm_backend_kpit() ? 1u : 0u)); }
static void kpic_from_chip(const pic_chip_t *c, kirq_pic_t *k, BOOLEAN slave)
{
    memset(k, 0, sizeof *k);
    k->last_irr = slave ? c->line_level : (UINT8)(c->line_level & ~kpic_pulse_lines()); k->irr = c->irr; k->imr = c->imr; k->isr = c->isr;
    k->priority_add = (UINT8)((c->lowest_priority + 1u) & 7u);
    k->irq_base = c->vector_base; k->read_reg_select = c->read_isr ? 1 : 0;
    k->special_mask = c->special_mask ? 1 : 0;
    k->init_state = c->icw_step <= 3 ? c->icw_step : 0;       /* same numbering: 1 = ICW2 next · 2 = ICW3 · 3 = ICW4 */
    k->auto_eoi = c->auto_eoi ? 1 : 0; k->rotate_on_auto_eoi = c->rotate_on_autoeoi ? 1 : 0;
    k->init4 = c->need_icw4 ? 1 : 0;
    k->elcr = c->elcr; k->elcr_mask = slave ? 0xDE : 0xF8;    /* = KVM's own masks (kvm_pic_init) */
}
static void chip_from_kpic(pic_chip_t *c, const kirq_pic_t *k)
{
    c->line_level = k->last_irr; c->irr = k->irr; c->imr = k->imr; c->isr = k->isr;
    c->lowest_priority = (UINT8)((k->priority_add + 7u) & 7u);
    c->vector_base = k->irq_base; c->read_isr = k->read_reg_select ? TRUE : FALSE;
    c->special_mask = k->special_mask ? TRUE : FALSE;
    c->icw_step = k->init_state; c->need_icw4 = k->init4 ? TRUE : FALSE;
    c->auto_eoi = k->auto_eoi ? TRUE : FALSE; c->rotate_on_autoeoi = k->rotate_on_auto_eoi ? TRUE : FALSE;
    c->elcr = k->elcr;
}
/* kernel → our struct (owner unchanged) — snapshot save · import.  Caller holds the lock. */
static void pic_kpull_locked(void)
{
    kirq_pic_t m, sl;
    if (kvm_backend_kpic_get(0, &m) && kvm_backend_kpic_get(1, &sl)) { m.last_irr &= (UINT8)~kpic_pulse_lines(); chip_from_kpic(&pic.master, &m); chip_from_kpic(&pic.slave, &sl); }
}
/* our struct → kernel — export · snapshot load.  Caller holds the lock.  The kernel keeps each line's level outside the
 *   chip block (irq_states — KVM_SET_IRQCHIP does not touch it): restate every line first (that may latch edges), then
 *   the chip block overwrites IRR/last_irr with ours.  IRQ0 is the kernel PIT's own source, IRQ2 the cascade. */
static void pic_kpush_locked(void)
{
    for (UINT8 irq = 0; irq < 16; irq++) {
        if (irq == 2 || (irq == 0 && kvm_backend_kpit())) continue;
        const pic_chip_t *c = irq < 8 ? &pic.master : &pic.slave;
        kvm_backend_irq_line(irq, (c->line_level >> (irq & 7)) & 1u);
    }
    kirq_pic_t m, sl;
    kpic_from_chip(&pic.master, &m, FALSE); kpic_from_chip(&pic.slave, &sl, TRUE);
    kvm_backend_kpic_set(0, &m); kvm_backend_kpic_set(1, &sl);
}
void pic_kirq_export(void)
{
    lock_t lk;
    lock_acquire(&lk);
    if (!g_pic_kern) {
        pic_kpush_locked();
        g_relatch = 0; g_irq0_backlog = 0;                      /* ours — the kernel has its own (reinject) */
        g_pic_kern = TRUE;
    }
    lock_release(&lk);
}
void pic_kirq_import(void)
{
    lock_t lk;
    lock_acquire(&lk);
    if (g_pic_kern) {
        pic_kpull_locked();
        pic_update_cascade();
        g_pic_kern = FALSE;
        {   static unsigned n; if (n++ < 4) serial_printf("[kirq] PIC 가져옴: M irr %x isr %x imr %x base %x lvl %x step %u · S irr %x isr %x imr %x base %x\n",
                (UINT64)pic.master.irr, (UINT64)pic.master.isr, (UINT64)pic.master.imr, (UINT64)pic.master.vector_base, (UINT64)pic.master.line_level,
                (UINT64)pic.master.icw_step, (UINT64)pic.slave.irr, (UINT64)pic.slave.isr, (UINT64)pic.slave.imr, (UINT64)pic.slave.vector_base); }
    }
    lock_release(&lk);
    pic_mark_irq_dirty();
}
void pic_inject_irq(UINT8 irq)
{
    /* Inject via the SAME PIC entry the real device uses, so the injected IRQ is
     * byte-identical to a hardware one (coherent PIC state for the HV handoff).
     * The PIT periodic tick (pit.c ch0_fire) raises IRQ0 with the COALESCING
     * spark; mirror that exactly for the timer.  (Other ISA edge devices use the
     * plain spark — extend here per-line if we ever inject them.)  The
     * g_pic_inject_active flag bypasses g_pic_load_freeze for this one latch. */
    g_pic_inject_active = TRUE;
    pic_spark_irq_coalesce(irq);   /* == pit.c:323 ch0_fire path for IRQ_PIT */
    g_pic_inject_active = FALSE;
}

/* ★Snapshot-restore latch — deliberately NOT subject to g_pic_load_freeze.
 *
 * That freeze exists to keep ASYNC HOST events (SDL input, device completions
 * arriving while the guest is not running) out of the restored IRR.  This is not
 * one of those.  It re-establishes an invariant that was already TRUE in the
 * saved machine and that the edge-latched IRR cannot carry across a save: a KBC
 * with OBF full holds its INT line ASSERTED (level).  Restoring the staging slot
 * without it strands the byte — measured 2026-08-12, the guest's next bare 0x60
 * poll ate the restored break OUTSIDE INT 09h (ring: a lone READ60 9d right
 * after SNAPLOAD, with none of the 0xAD/re-read/0xAE frame every real handler
 * read carries) and the phantom modifier survived.
 *
 * The determinism argument does not apply here either: a snapshot whose replay
 * must be instruction-exact is taken by a code-patched event hook, not by a
 * keystroke — a key-triggered snapshot has already accepted uncertainty about
 * when the key lands. */
void pic_spark_irq_restore(UINT8 irq)
{
    if (pic_kfwd(irq, KF_SPARK)) return;                     /* §kirq */
    pic_spark_irq_impl(irq, FALSE);
    pic_mark_irq_dirty();
    bsp_kick();
}

void pic_spark_irq(UINT8 irq)
{
    if (g_pic_load_freeze && !g_pic_inject_active) return;   /* determinism: drop async latch */
    if (pic_kfwd(irq, KF_SPARK)) return;                     /* §kirq */
    /* Default: real-HW IR latch.  New edge sets IRR.bit unconditionally
     * (independent of ISR).  Use for queue-driven sources whose
     * subsequent spark represents new data (i8042 kbd/aux chain, FDC,
     * ATA, NIC RX, USB IRQs). */
    pic_spark_irq_impl(irq, FALSE);
    pic_mark_irq_dirty();
    bsp_kick();
}

/* Map an injected vector back to its IRQ line (0-15), or -1 if the vector is
 * outside both PICs' programmed ranges.  Lock-free single-byte reads of the
 * vector bases (set at ICW2, rarely changed) — fine for the diagnostic caller. */
int pic_vector_to_irq(UINT8 vec)
{
    UINT8 mb = pic.master.vector_base;
    UINT8 sb = pic.slave.vector_base;
    if (vec >= mb && vec < (UINT8)(mb + 8)) return vec - mb;
    if (vec >= sb && vec < (UINT8)(sb + 8)) return 8 + (vec - sb);
    return -1;
}

/* §pic-masked-kick (12-11) — a spark on a line the 8259 masks (IMR · for the slave also the master's cascade bit) cannot
 *   change INTR, so the vCPU need not be called out for it: the edge stays latched in IRR, and the guest's own unmask
 *   (OCW1 — a vCPU port write; pic_io_write re-marks the dirty flag when anything is grantable) re-evaluates it.
 *   Why: an APIC-mode guest (XP on the i845) masks the whole 8259 and takes the same timer edge through the I/O APIC
 *   (straight to the kernel's local APIC as an MSI), yet every PIT / RTC tick still kicked the vCPU out to user space
 *   (signal exit + VMSCAPE IBPB) — 136 per XP cmd launch → 44 (QEMU-KVM 0).  The cmd launch time did not move
 *   (same-binary A/B 40.1 ↔ 39.7 ms) — kept because the exits are pure waste, not for a measured gain.
 *   Lock-free byte reads: IRR is stored first, and a racing unmask runs on the vCPU afterwards, so it sees the edge.
 *   `PIC_KICK_MASKED=1` = the old way (always kick). */
static BOOLEAN pic_line_masked(UINT8 irq)
{
    static int always = -1;
    if (always < 0) { const char *e = getenv("PIC_KICK_MASKED"); always = e && atoi(e) == 1; }
    if (always) return FALSE;
    if (irq < 8) return (__atomic_load_n(&pic.master.imr, __ATOMIC_ACQUIRE) >> irq) & 1u;
    if (irq < 16) return ((__atomic_load_n(&pic.slave.imr, __ATOMIC_ACQUIRE) >> (irq - 8)) & 1u)
                      || ((__atomic_load_n(&pic.master.imr, __ATOMIC_ACQUIRE) >> 2) & 1u);
    return FALSE;
}

void pic_spark_irq_coalesce(UINT8 irq)
{
    if (g_pic_load_freeze && !g_pic_inject_active) return;   /* determinism: drop async latch */
    if (pic_kfwd(irq, KF_SPARK)) return;                     /* §kirq */
    /* Coalescing variant: while the vector is in service, at most one
     * edge stays latched (the 8259's own one-bit IRR); later ones are
     * dropped.  Use for periodic sources (PIT ch0_fire, RTC periodic/
     * second tick) whose host-side timer-tick catch-up loop sparks the
     * same vector several times per guest period. */
    pic_spark_irq_impl(irq, TRUE);
    pic_mark_irq_dirty();
    if (!pic_line_masked(irq)) bsp_kick();                   /* §pic-masked-kick */
}

void pic_raise_irq(UINT8 irq)
{
    if (g_pic_load_freeze && !g_pic_inject_active) return;   /* determinism: drop async level-raise */
    if (pic_kfwd(irq, KF_RAISE)) return;                     /* §kirq */
    pic_chip_t *chip;
    UINT8 bit;
    BOOLEAN slave = FALSE;

    if (irq < 8) {
        chip = &pic.master;
        bit  = irq;
    } else if (irq < 16) {
        chip = &pic.slave;
        bit  = irq - 8;
        slave = TRUE;
    } else {
        return;
    }

    lock_t lk;
    lock_acquire(&lk);

    UINT8 mask = (UINT8)(1 << bit);
    BOOLEAN was_low = !(chip->line_level & mask);

    chip->line_level |= mask;

    if (chip->elcr & mask) {
        /* Level-triggered: set IRR whenever line is high */
        chip->irr |= mask;
        g_pic_raise_cnt[irq]++;
    } else {
        /* Edge-triggered: set IRR only on 0→1 transition */
        if (was_low) {
            chip->irr |= mask;
            g_pic_raise_cnt[irq]++;
        }
    }

    /* §cascade-derived — see pic_update_cascade(). */
    if (slave)
        pic_update_cascade();

    lock_release(&lk);
    pic_mark_irq_dirty();
    bsp_kick();
}

void pic_lower_irq(UINT8 irq)
{
    if (pic_kfwd(irq, KF_LOWER)) return;                     /* §kirq */
    pic_chip_t *chip;
    UINT8 bit;

    if (irq < 8) {
        chip = &pic.master;
        bit  = irq;
    } else if (irq < 16) {
        chip = &pic.slave;
        bit  = irq - 8;
    } else {
        return;
    }

    lock_t lk;
    lock_acquire(&lk);

    UINT8 mask = (UINT8)(1 << bit);
    chip->line_level &= ~mask;

    /* ★A WITHDRAWN REQUEST STOPS BEING A REQUEST — in edge mode too.
     *
     * This used to clear IRR only for ELCR-level inputs, with the comment
     * "edge-triggered: IRR remains set until serviced".  That is not what the
     * part does.  The 8259A datasheet settles it from the other end: "if the
     * IR input goes low before the INTA sequence, the 8259A will issue an
     * interrupt level 7" — the spurious-IRQ7 case.  The resolver can only fail
     * to identify the source at INTA if the falling edge already took the
     * request out of IRR; if the bit survived, INTA would find it and issue
     * its real vector, and spurious IRQ7 could not exist.  Both references
     * agree and neither conditions it on the trigger mode (Bochs pic.cc
     * lower_irq: `irr &= ~mask`; 86Box picint_common with set=0: `pic.irr &=
     * ~num`).
     *
     * ★What it cost while it was wrong, measured 2026-08-16: Win95 Setup's
     * GetCOMIRQ works out which line a serial port is on by arming the UART
     * with the line masked and reading the IRR.  Our stale bits from earlier
     * probes were already standing, so the "which bit just came up" answer was
     * empty and DETLOG said "failed to detect IRQ, use default 4" where the
     * reference says nothing at all.  A previous session had already met this
     * bug from the other side and worked around it for ONE device
     * (pic_clear_pending_irq, ATA's INTRQ negate) — that revoke is now the
     * general rule it always was.
     *
     * The cost of the change is a genuine hardware property, not a
     * regression: a pulse that is raised and dropped before the guest can take
     * it is LOST, exactly as it would be on the real part.  That is why every
     * ISA device holds its request until it is serviced. */
    if (irq0_dlv_on() && chip == &pic.master && (mask & 1)) g_irq0_lowered++;
    chip->irr &= ~mask;
    pic_update_cascade();      /* §cascade-derived */

    irqev_pic(IRQEV_LOWER, irq,
              pic.master.irr, pic.master.isr, pic.master.imr,
              pic.slave.irr,  pic.slave.isr,  pic.slave.imr);
    lock_release(&lk);
}

/* See pic.h — revoke a not-yet-taken interrupt (device deasserted before the
 * guest could take it).  Unlike pic_lower_irq() this clears IRR regardless of
 * ELCR, because the device is retracting the request, not merely driving the
 * wire low. */
void pic_clear_pending_irq(UINT8 irq)
{
    if (pic_kfwd(irq, KF_LOWER)) return;                     /* §kirq — the kernel model can only drop the line */
    pic_chip_t *chip;
    UINT8 bit;

    if (irq < 8) {
        chip = &pic.master;
        bit  = irq;
    } else if (irq < 16) {
        chip = &pic.slave;
        bit  = irq - 8;
    } else {
        return;
    }

    lock_t lk;
    lock_acquire(&lk);

    UINT8 mask = (UINT8)(1 << bit);
    chip->line_level &= ~mask;
    chip->irr        &= ~mask;      /* revoked: drop the latch too */
    pic_update_cascade();

    irqev_pic(IRQEV_LOWER, irq,
              pic.master.irr, pic.master.isr, pic.master.imr,
              pic.slave.irr,  pic.slave.isr,  pic.slave.imr);
    lock_release(&lk);
}

BOOLEAN pic_irq_masked(UINT8 irq)
{
    lock_t lk;
    lock_acquire(&lk);
    BOOLEAN masked;
    if (irq < 8)
        masked = (pic.master.imr & (1 << irq)) != 0;
    else if (irq < 16)
        masked = (pic.slave.imr & (1 << (irq - 8))) != 0 ||
                 (pic.master.imr & (1 << 2)) != 0;  /* cascade IRQ2 */
    else
        masked = TRUE;
    lock_release(&lk);
    return masked;
}

/* Highest in-service priority of a chip, as an exclusive grant bound:
 * 8 = nothing in service (all 8 priorities grantable), else the index
 * of the highest-priority ISR bit — fully nested mode grants only
 * requests at STRICTLY higher priority (8259A datasheet; mirrors Bochs
 * pic.cc service_master_pic "max_irq" in normal mode, fixed priority —
 * we model neither priority rotation nor special mask, and standard PC
 * BIOS init (ICW4=0x01, no SFNM/AEOI) never enables them. */
static int pic_grant_bound(const pic_chip_t *chip)
{
    for (int j = 0; j < 8; j++)
        if (chip->isr & (1 << j))
            return j;
    return 8;
}

/* "INTR line asserted" — TRUE only when some request is actually
 * grantable under the fully nested priority rule (same rule as
 * pic_get_pending_vector).  IRR bits blocked by an in-service equal-or-
 * higher priority do NOT raise INTR on real 8259 hardware, so e.g. a
 * HLT must not wake on them. */
BOOLEAN pic_has_pending(void)
{
    lock_t lk;
    lock_acquire(&lk);
    BOOLEAN pending = FALSE;
    int bound = pic_grant_bound(&pic.master);
    UINT8 req = pic.master.irr & ~pic.master.imr
              & (UINT8)((bound >= 8) ? 0xFFu : ((1u << bound) - 1u));
    if (req & ~(1u << 2)) {
        pending = TRUE;
    } else if (req & (1u << 2)) {
        /* Cascade slot grantable — is anything grantable on the slave? */
        int sbound = pic_grant_bound(&pic.slave);
        UINT8 sreq = pic.slave.irr & ~pic.slave.imr
                   & (UINT8)((sbound >= 8) ? 0xFFu : ((1u << sbound) - 1u));
        pending = sreq != 0;
    }
    lock_release(&lk);
    return pending;
}
/* §inj-nowin (2026-11-27) — a backend that ACKs only on confirmed delivery (defers_irq_ack: KVM · WHPX) still sees the
 * vector it just queued in IRR, so pic_has_pending() said «pending» right after every injection and the dispatch asked
 * for an interrupt window — one extra exit per IRQ when the handler re-enabled IF (WHPX, Super Tetris title: ~1 000
 * window exits/s for ~1 000 IRQs/s).  This asks the same question with that one IRR bit left out. */
BOOLEAN pic_has_pending_except(int vec)
{
    lock_t lk;
    lock_acquire(&lk);
    UINT8 mx = 0, sx = 0;
    if (vec >= pic.master.vector_base && vec < pic.master.vector_base + 8) mx = (UINT8)(1u << (vec - pic.master.vector_base));
    else if (vec >= pic.slave.vector_base && vec < pic.slave.vector_base + 8) sx = (UINT8)(1u << (vec - pic.slave.vector_base));
    BOOLEAN pending = FALSE;
    int bound = pic_grant_bound(&pic.master);
    UINT8 req = pic.master.irr & ~pic.master.imr & (UINT8)~mx
              & (UINT8)((bound >= 8) ? 0xFFu : ((1u << bound) - 1u));
    if (req & ~(1u << 2)) {
        pending = TRUE;
    } else if (req & (1u << 2)) {
        int sbound = pic_grant_bound(&pic.slave);
        UINT8 sreq = pic.slave.irr & ~pic.slave.imr & (UINT8)~sx
                   & (UINT8)((sbound >= 8) ? 0xFFu : ((1u << sbound) - 1u));
        pending = sreq != 0;
    }
    lock_release(&lk);
    return pending;
}

/* DBG_CLASSES=IRQ0 — the ONE question the previous Tyrian defect was about:
 * does the guest RECEIVE its timer interrupt at the right rate?  That bug had
 * nothing to do with execution speed; it was edges that never reached the
 * guest.  pit.c already counts IRQ0 RAISED (~70/s in both the fast and the
 * slow scene).  This counts GRANTED, at every place the PIC hands a vector
 * out, because three earlier probes each sat on a path this build does not
 * take and read 0 — so cover all of them rather than guess a fourth. */
UINT64 g_irq0_grant, g_irq0_peek, g_irq0_ack;
/* Why a raise does NOT become a grant.  Three ways to lose it, and they need
 * different fixes: the request never latched (IRR), the guest masked it (IMR),
 * or fully-nested priority is still holding an in-service interrupt (ISR).
 * Counted at raise time so each lost edge is attributed as it happens. */
UINT64 g_irq0_raise, g_irq0_lost_irr, g_irq0_masked, g_irq0_isr_block;
UINT64 g_irq0_lost_inflight, g_irq0_lost_isr, g_irq0_lost_imr;   /* of lost_irr: the latched one was injected (HV) but its delivery not yet confirmed */
/* When a pending, unmasked IRQ0 is NOT granted, what is holding it?  In fully
 * nested mode IRQ0 is the highest priority, so the only thing that can block
 * it is IRQ0's OWN in-service bit — i.e. the guest has not EOI'd the previous
 * one.  Recording the whole ISR byte anyway: if some other bit turns up here
 * the priority model is wrong, and that is a different bug entirely. */
UINT64 g_irq0_blocked, g_irq0_eoi;
UINT8  g_irq0_block_isr;
static UINT64 g_irq0_last_us;
static int irq0_dlv_on(void)
{
    return debug_class_is_on(DBG_CLS_IRQ0);
}
void pic_irq0_report(void)
{
    /* 꺼져 있는 동안은 창의 기준 시각을 버린다 — 실행 중에 켜면 첫 창에 꺼져
     * 있던 시간이 섞여 초당 값이 희석된다. */
    if (!irq0_dlv_on()) { g_irq0_last_us = 0; return; }
    UINT64 now = tsc_to_us(tsc_now());
    if (!g_irq0_last_us) { g_irq0_last_us = now; return; }
    UINT64 dt = now - g_irq0_last_us;
    if (dt < 2000000ULL) return;
    serial_printf("[IRQ0-DLV] raise=%d/s grant=%d/s | already-in-IRR=%d/s "
                  "masked=%d/s isr-blocked=%d/s (%d ms)\n",
                  (INT64)(g_irq0_raise * 1000000ULL / dt),
                  (INT64)(g_irq0_grant * 1000000ULL / dt),
                  (INT64)(g_irq0_lost_irr  * 1000000ULL / dt),
                  (INT64)(g_irq0_masked    * 1000000ULL / dt),
                  (INT64)(g_irq0_isr_block * 1000000ULL / dt), (INT64)(dt / 1000));
    serial_printf("[IRQ0-DLV]   lost onto a latched IRQ0=%d/s (of which injected, delivery unconfirmed=%d/s · IRQ0 in service=%d/s · masked=%d/s)  ack=%d/s\n",
                  (INT64)(g_irq0_lost_irr * 1000000ULL / dt), (INT64)(g_irq0_lost_inflight * 1000000ULL / dt),
                  (INT64)(g_irq0_lost_isr * 1000000ULL / dt), (INT64)(g_irq0_lost_imr * 1000000ULL / dt),
                  (INT64)(g_irq0_ack * 1000000ULL / dt));
    g_irq0_lost_inflight = g_irq0_lost_isr = g_irq0_lost_imr = 0;
    serial_printf("[IRQ0-DLV]   blocked-by-ISR=%d/s (isr=%02x)  guest EOI=%d/s\n",
                  (INT64)(g_irq0_blocked * 1000000ULL / dt), (INT64)g_irq0_block_isr,
                  (INT64)(g_irq0_eoi * 1000000ULL / dt));
    serial_printf("[IRQ0-DLV]   collect calls=%d/s (irq0 pending at %d/s)\n",
                  (INT64)(g_pic_collect_calls * 1000000ULL / dt),
                  (INT64)(g_pic_collect_irq0_pending * 1000000ULL / dt));
    g_irq0_blocked = g_irq0_eoi = 0;
    {   /* ★The reprogram cadence is ~35/s in BOTH scenes, but UPSTREAM-DEFECTS
         * §2.2 says Tyrian reprograms at every VRETRACE — which for mode 13h is
         * ~70 Hz.  So print what vertical period the guest is actually being
         * given: if it is 28 ms rather than 14 ms, the game is being paced at
         * half rate by our CRTC timing and the PIT is only downstream of that. */
        extern UINT32 vga_debug_vtotal_usec(void);
        serial_printf("[IRQ0-DLV]   vga vtotal=%d us (%d Hz)\n",
                      (INT64)vga_debug_vtotal_usec(),
                      (INT64)(vga_debug_vtotal_usec() ? 1000000 / vga_debug_vtotal_usec() : 0));
    }
    serial_printf("[IRQ0-DLV]   mask writer cs:ip=%04x:%04x\n",
                  (INT64)g_m0_cs, (INT64)g_m0_ip);
    serial_printf("[IRQ0-DLV]   IRQ0 mask windows=%d/s  avg=%d us  max=%d us  >14.4ms=%d/s  duty=%d%%\n",
                  (INT64)(g_m0_windows * 1000000ULL / dt),
                  (INT64)(g_m0_windows ? g_m0_total_us / g_m0_windows : 0),
                  (INT64)g_m0_max_us,
                  (INT64)(g_m0_over14 * 1000000ULL / dt),
                  (INT64)(g_m0_total_us * 100 / dt));
    g_m0_windows = g_m0_total_us = g_m0_max_us = g_m0_over14 = 0;
    serial_printf("[IRQ0-DLV]   IRR cleared w/o grant: lower=%d/s  ICW1=%d/s\n",
                  (INT64)(g_irq0_lowered * 1000000ULL / dt),
                  (INT64)(g_pic_icw1 * 1000000ULL / dt));
    g_irq0_lowered = g_pic_icw1 = 0;
    serial_printf("[IRQ0-DLV]   raise->raise gap µs: <40=%d  40-120=%d  120-400=%d\n", (INT64)g_r2r_u40, (INT64)g_r2r_u120, (INT64)g_r2r_u400);
    g_r2r_u40 = g_r2r_u120 = g_r2r_u400 = 0;
    serial_printf("[IRQ0-DLV]   raise->raise gap: <1ms=%d  1-5ms=%d  5-10ms=%d  >=10ms=%d\n",
                  (INT64)g_r2r_lt1, (INT64)g_r2r_lt5, (INT64)g_r2r_lt10, (INT64)g_r2r_ge10);
    g_r2r_lt1 = g_r2r_lt5 = g_r2r_lt10 = g_r2r_ge10 = 0;
    serial_printf("[IRQ0-DLV]   collect gap: max=%d us  >14.4ms=%d/s  >25ms=%d/s\n",
                  (INT64)g_pic_gap_max_us,
                  (INT64)(g_pic_gap_over14 * 1000000ULL / dt),
                  (INT64)(g_pic_gap_over25 * 1000000ULL / dt));
    g_pic_collect_calls = g_pic_collect_irq0_pending = 0;
    g_pic_gap_max_us = g_pic_gap_over14 = g_pic_gap_over25 = 0;
    g_irq0_grant = g_irq0_peek = g_irq0_ack = 0;
    g_irq0_raise = g_irq0_lost_irr = g_irq0_masked = g_irq0_isr_block = 0;
    g_irq0_last_us = now;
}

int pic_get_pending_vector(void)
{
    lock_t lk;
    pic_irq0_report();
    lock_acquire(&lk);

    /* Check master IRQs 0-7 (lower number = higher priority).  Fully
     * nested mode: an in-service interrupt blocks all requests of equal
     * or lower priority until its EOI — without this, a slow handler
     * (JIT execution stretches them) gets illegally re-entered
     * by lower-priority IRQs, which non-reentrant DOS handler stubs
     * answer with corrupted frames and lost EOIs (Doom/DOS4GW wedge,
     * master ISR stuck at 0x03). */
    int master_bound = pic_grant_bound(&pic.master);
    UINT8 master_pending = pic.master.irr & ~pic.master.imr;
    if (irq0_dlv_on()) {
        UINT64 nowu = tsc_to_us(tsc_now());
        if (g_pic_gap_prev_us) {
            UINT64 gap = nowu - g_pic_gap_prev_us;
            if (gap > g_pic_gap_max_us) g_pic_gap_max_us = gap;
            if (gap > 14400) g_pic_gap_over14++;
            if (gap > 25000) g_pic_gap_over25++;
        }
        g_pic_gap_prev_us = nowu;
        g_pic_collect_calls++;
        if (master_pending & 1) g_pic_collect_irq0_pending++;
        /* ★This increment did not exist while the report printed "masked=0/s".
         * An uninstrumented counter reads zero and looks like evidence — it is
         * not (feedback_verify_paths_no_guest_can_reach: a path nothing drives
         * proves nothing).  IRR set but IMR masking it is the one remaining way
         * a latched raise never becomes a delivery. */
        if ((pic.master.irr & 1) && (pic.master.imr & 1)) g_irq0_masked++;
    }
    if (irq0_dlv_on() && (master_pending & 1) && master_bound == 0) {
        g_irq0_blocked++;
        g_irq0_block_isr = pic.master.isr;
    }
    for (int i = 0; i < master_bound; i++) {
        if (master_pending & (1 << i)) {
            if (i == 2) {
                /* Cascade: check slave — its own fully nested rule.
                 * (Master ISR bit 2 set already blocks the cascade slot
                 * above, matching no-SFNM behavior: one slave IRQ in
                 * service blocks all further slave IRQs.) */
                int slave_bound = pic_grant_bound(&pic.slave);
                UINT8 slave_pending = pic.slave.irr & ~pic.slave.imr;
                for (int j = 0; j < slave_bound; j++) {
                    if (slave_pending & (1 << j)) {
                        pic.slave.irr &= ~(1 << j);
                        pic.slave.isr |= (1 << j);
                        pic.master.isr |= (1 << 2);
                        pic_ring_rec(PICEV_INJECT, (UINT8)(8 + j));
                        if (pic.slave.auto_eoi) {       /* AEOI: clear in-service at ack */
                            pic.slave.isr &= (UINT8)~(1 << j);
                            if (pic.slave.rotate_on_autoeoi) pic.slave.lowest_priority = (UINT8)j;
                        }
                        if (pic.master.auto_eoi) pic.master.isr &= (UINT8)~(1 << 2);
                        /* §cascade-derived — AFTER the slave irr/isr move, so a
                         * second still-pending slave request keeps IR2 asserted
                         * instead of being stranded. */
                        pic_update_cascade();
                        lock_release(&lk);
                        return pic.slave.vector_base + j;
                    }
                }
                continue;  /* no grantable slave IRQ */
            }
            pic.master.irr &= ~(1 << i);
            pic.master.isr |= (1 << i);
            if (i == 0 && g_irq0_backlog) g_bl_arm = TRUE;   /* §pit-reinject — a backlog the HV built is delivered after a switch to
                                                     * the JIT too (Hybrid) · §pit-reinject-space: 한 발 타이머로, 반 주기 뒤 */
            pic_ring_rec(PICEV_INJECT, (UINT8)i);
            if (pic.master.auto_eoi) {              /* AEOI: clear in-service at ack */
                pic.master.isr &= (UINT8)~(1 << i);
                if (pic.master.rotate_on_autoeoi) pic.master.lowest_priority = (UINT8)i;
            }
            lock_release(&lk);
            if (i == 0) pit_backlog_arm();
            if (irq0_dlv_on() && i == 0) g_irq0_grant++;
            return pic.master.vector_base + i;
        }
    }

    lock_release(&lk);
    return -1;  /* nothing pending/grantable */
}

/* Read-only twin of pic_get_pending_vector(): return the vector that WOULD be
 * granted+ACKed next, WITHOUT moving IRR→ISR.  Used by the KVM userspace-irqchip
 * backend, where the guest CPU takes the interrupt asynchronously (KVM injects
 * it at a later VM entry).  ACKing at queue time would set an ISR bit for an
 * interrupt the guest has not yet taken; a guest non-specific EOI then clears
 * that phantom bit instead of the line it actually serviced, permanently
 * stranding the lower-priority line (the keyboard IRQ1 wedge).  So KVM peeks
 * here, queues via KVM_INTERRUPT, and defers the ACK (pic_ack_vector) until KVM
 * confirms delivery.  Synchronous backends (VMX/SVM EVENTINJ) keep using
 * pic_get_pending_vector — their injection is atomic with the next entry. */
int pic_peek_pending_vector(void)
{
    lock_t lk;
    /* Report BEFORE taking the lock — it emits ~20 serial lines once a minute,
     * and this is the LEAF lock a raise path (the timer thread, after P3) waits
     * on to latch an edge.  DESIGN-DEVICE-LOCKING rule 5 ("short — no serial /
     * ioctl / bsp_kick under a device lock"); pic_get_pending_vector() already
     * calls it outside, this leg did not. */
    pic_irq0_report();
    lock_acquire(&lk);
    int vec = -1;
    int master_bound = pic_grant_bound(&pic.master);
    UINT8 master_pending = pic.master.irr & ~pic.master.imr;
    for (int i = 0; i < master_bound && vec < 0; i++) {
        if (!(master_pending & (1 << i))) continue;
        if (i == 2) {
            int slave_bound = pic_grant_bound(&pic.slave);
            UINT8 slave_pending = pic.slave.irr & ~pic.slave.imr;
            for (int j = 0; j < slave_bound; j++)
                if (slave_pending & (1 << j)) { vec = pic.slave.vector_base + j; break; }
            continue;  /* no grantable slave IRQ → keep scanning master */
        }
        vec = pic.master.vector_base + i;
    }
    lock_release(&lk);
    if (irq0_dlv_on() && vec == pic.master.vector_base) g_irq0_peek++;
    return vec;
}

/* Perform the deferred ACK for a vector previously returned by
 * pic_peek_pending_vector() and confirmed delivered by KVM.  Mirrors exactly the
 * IRR→ISR move (incl. cascade + AEOI + ring record) that pic_get_pending_vector
 * does inline, but targeted at the specific already-chosen vector. */
void pic_ack_vector(int vec)
{
    if (vec < 0) return;
    if (irq0_dlv_on() && vec == pic.master.vector_base) g_irq0_ack++;
    lock_t lk;
    lock_acquire(&lk);
    if (vec >= pic.master.vector_base && vec < pic.master.vector_base + 8) {
        int i = vec - pic.master.vector_base;
        pic.master.irr &= (UINT8)~(1 << i);
        pic.master.isr |=  (UINT8)(1 << i);
        if (g_relatch & (1u << i)) { g_relatch &= (UINT16)~(1u << i); pic.master.irr |= (UINT8)(1 << i); }   /* §irq-relatch */
        else if (i == 0 && g_irq0_backlog) g_bl_arm = TRUE;                                                     /* §pit-reinject (-space) */
        pic_ring_rec(PICEV_INJECT, (UINT8)i);
        if (pic.master.auto_eoi) {
            pic.master.isr &= (UINT8)~(1 << i);
            if (pic.master.rotate_on_autoeoi) pic.master.lowest_priority = (UINT8)i;
        }
    } else if (vec >= pic.slave.vector_base && vec < pic.slave.vector_base + 8) {
        int j = vec - pic.slave.vector_base;
        pic.slave.irr  &= (UINT8)~(1 << j);
        pic.slave.isr  |=  (UINT8)(1 << j);
        if (g_relatch & (1u << (8 + j))) { g_relatch &= (UINT16)~(1u << (8 + j)); pic.slave.irr |= (UINT8)(1 << j); }   /* §irq-relatch */
        pic.master.isr |=  (UINT8)(1 << 2);
        pic_ring_rec(PICEV_INJECT, (UINT8)(8 + j));
        if (pic.slave.auto_eoi) {
            pic.slave.isr &= (UINT8)~(1 << j);
            if (pic.slave.rotate_on_autoeoi) pic.slave.lowest_priority = (UINT8)j;
        }
        if (pic.master.auto_eoi) pic.master.isr &= (UINT8)~(1 << 2);
        pic_update_cascade();      /* §cascade-derived */
    }
    lock_release(&lk);
    pit_backlog_arm();
}

/* Reverse a pic_get_pending_vector() ACK: move the line back ISR→IRR so a
 * later path re-delivers it.  Used by the JIT's PM gate vectoring,
 * which ACKs to learn the vector but may then find the gate unmodelable and
 * fall back to the VM step — without this the IRQ would be stuck in ISR
 * (ACKed, never delivered).  Exactly undoes the IRR→ISR move for `vec`. */
void pic_unget_vector(int vec)
{
    if (vec < 0) return;
    lock_t lk;
    lock_acquire(&lk);
    if (vec >= pic.master.vector_base && vec < pic.master.vector_base + 8) {
        int i = vec - pic.master.vector_base;
        pic.master.isr &= ~(1 << i);
        pic.master.irr |=  (1 << i);
    } else if (vec >= pic.slave.vector_base && vec < pic.slave.vector_base + 8) {
        int j = vec - pic.slave.vector_base;
        pic.slave.isr  &= ~(1 << j);
        pic.slave.irr  |=  (1 << j);
        pic.master.isr &= ~(1 << 2);   /* restore cascade exactly as set */
        pic_update_cascade();          /* §cascade-derived */
    }
    lock_release(&lk);
}

void pic_eoi(UINT8 irq)
{
    lock_t lk;
    lock_acquire(&lk);
    if (irq < 8) {
        pic.master.isr &= ~(1 << irq);
    } else if (irq < 16) {
        pic.slave.isr &= ~(1 << (irq - 8));
        pic.master.isr &= ~(1 << 2);  /* also clear cascade */
        /* §cascade-derived — an EOI can UNBLOCK a lower-priority slave request
         * that pic_grant_bound() was masking, so IR2 must be re-derived here. */
        pic_update_cascade();
    }
    lock_release(&lk);
}

/* ================================================================== */
/* ELCR (Edge/Level Control Register)                                  */
/* ================================================================== */

/*
 * ELCR valid bits per chip (82371SB PIIX3 datasheet):
 *   Master: bits 3-7 only (IRQ 3,4,5,6,7). IRQ 0,1,2 always edge.
 *   Slave:  bits 1-4, 6-7 (IRQ 9,10,11,12,14,15). IRQ 8,13 always edge.
 */
#define ELCR_MASTER_MASK  0xF8   /* bits 3-7 */
#define ELCR_SLAVE_MASK   0xDE   /* bits 1-4, 6-7 */

void pic_set_elcr(UINT8 chip, UINT8 value)
{
    lock_t lk;
    lock_acquire(&lk);
    if (chip == 0)
        pic.master.elcr = value & ELCR_MASTER_MASK;
    else if (chip == 1)
        pic.slave.elcr = value & ELCR_SLAVE_MASK;
    lock_release(&lk);
}

/* Raw register snapshot for debug instrumentation (lock-free racy read —
 * diagnostic only). */
void pic_debug_state(UINT8 out[6])
{
    out[0] = pic.master.irr; out[1] = pic.master.isr; out[2] = pic.master.imr;
    out[3] = pic.slave.irr;  out[4] = pic.slave.isr;  out[5] = pic.slave.imr;
}

UINT32 pic_debug_tick(void) { return g_pic_raise_cnt[0]; }

void pic_debug_raise_counts(UINT32 out[16])
{
    for (int i = 0; i < 16; i++) out[i] = g_pic_raise_cnt[i];
}

UINT8 pic_get_elcr(UINT8 chip)
{
    lock_t lk;
    lock_acquire(&lk);
    UINT8 val = 0;
    if (chip == 0) val = pic.master.elcr;
    else if (chip == 1) val = pic.slave.elcr;
    lock_release(&lk);
    return val;
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* Layout: 14 bytes per chip, master then slave (28 bytes total).      */
/* Fixed I/O so fingerprint is constant 0.                              */
/*                                                                     */
/* §pic-snap-wide — the payload used to stop at byte 8 and silently     */
/* drop the four canonical-8259 mode fields (rotating priority, special */
/* mask, AEOI, rotate-on-AEOI) plus ICW3.  A guest that had rotated     */
/* priority or armed AEOI came back from a snapshot with the RESET      */
/* defaults, so the restored PIC dispatched in a different order than   */
/* the machine that was saved.  Found while giving 86Box the same       */
/* module: the oracle carries all of them, and a field the oracle keeps */
/* but we drop is our gap, not a format difference.                     */
/* ================================================================== */

#define PIC_SNAP_CHIP  14U
#define PIC_SNAP_SIZE  (PIC_SNAP_CHIP * 2U)

static void save_chip(const pic_chip_t *c, UINT8 *p)
{
    p[0]  = c->imr;
    p[1]  = c->isr;
    p[2]  = c->irr;
    p[3]  = c->vector_base;
    p[4]  = c->icw_step;
    p[5]  = c->need_icw4 ? 1 : 0;
    p[6]  = c->read_isr  ? 1 : 0;
    p[7]  = c->elcr;
    p[8]  = c->line_level;
    p[9]  = c->lowest_priority;
    p[10] = c->special_mask      ? 1 : 0;
    p[11] = c->auto_eoi          ? 1 : 0;
    p[12] = c->rotate_on_autoeoi ? 1 : 0;
    p[13] = c->icw3;
}

static void load_chip(pic_chip_t *c, const UINT8 *p)
{
    c->imr         = p[0];
    c->isr         = p[1];
    c->irr         = p[2];
    c->vector_base = p[3];
    c->icw_step    = p[4];
    c->need_icw4   = p[5];
    c->read_isr    = p[6];
    c->elcr        = p[7];
    c->line_level  = p[8];
    c->lowest_priority   = p[9];
    c->special_mask      = p[10] ? TRUE : FALSE;
    c->auto_eoi          = p[11] ? TRUE : FALSE;
    c->rotate_on_autoeoi = p[12] ? TRUE : FALSE;
    c->icw3              = p[13];
}

/* Raw in-memory save/restore (IRQ-aware oracle).  Captures the whole pic_state_t
 * plus the irq-dirty flag so a delivery can be re-run from an identical PIC
 * environment.  POD struct (no pointers) — a flat copy is exact. */
typedef struct { pic_state_t pic; UINT32 dirty; } pic_raw_t;
UINTN pic_state_bytes(void) { return sizeof(pic_raw_t); }
void pic_state_capture(void *buf)
{
    pic_raw_t *r = (pic_raw_t *)buf;
    lock_t lk;
    lock_acquire(&lk);           /* §pic-snap-lock */
    if (g_pic_kern) pic_kpull_locked();                      /* §kirq */
    r->pic   = pic;
    lock_release(&lk);
    r->dirty = __atomic_load_n(&__pic_irq_dirty, __ATOMIC_ACQUIRE);
}
void pic_state_restore(const void *buf)
{
    const pic_raw_t *r = (const pic_raw_t *)buf;
    lock_t lk;
    lock_acquire(&lk);           /* §pic-snap-lock */
    pic = r->pic;
    if (g_pic_kern) pic_kpush_locked();                      /* §kirq */
    lock_release(&lk);
    __atomic_store_n(&__pic_irq_dirty, r->dirty, __ATOMIC_RELEASE);
}

static UINT32 pic_snap_size(void) { return PIC_SNAP_SIZE; }

/* §pic-snap-lock — the exchange image is 28 separate byte reads of live,
 * cross-thread state.  The audio and present workers already latch edges here,
 * and after P3 the timer thread does too at PIT rate, so an unlocked save can
 * capture a chip HALFWAY through a raise: IRR from before the edge next to the
 * cascade IR2 the same edge just derived.  That image is internally
 * inconsistent, and the machine it restores is one that never existed — the
 * failure a roundtrip gate cannot see, because saver and loader share the hole
 * (feedback_a_hole_both_sides_agree_on_is_invisible).  Save/load happen once
 * per snapshot, so the lock costs nothing measurable. */
static void pic_snap_save(void *buf)
{
    UINT8 *p = (UINT8 *)buf;
    lock_t lk;
    lock_acquire(&lk);
    if (g_pic_kern) pic_kpull_locked();                      /* §kirq — the kernel's is the live state */
    save_chip(&pic.master, p);
    save_chip(&pic.slave,  p + PIC_SNAP_CHIP);
    lock_release(&lk);
}

static EFI_STATUS pic_snap_load(const void *buf, UINT32 size)
{
    if (size != PIC_SNAP_SIZE) return EFI_COMPROMISED_DATA;
    const UINT8 *p = (const UINT8 *)buf;
    lock_t lk;
    lock_acquire(&lk);
    load_chip(&pic.master, p);
    load_chip(&pic.slave,  p + PIC_SNAP_CHIP);
    /* §cascade-derived — a saved state can carry a pending slave request whose
     * IR2 edge was already consumed in the ORIGINAL boot.  Re-derive so the
     * restored request is deliverable; otherwise it stays stranded forever and
     * the snapshot replays a freeze that the live machine had already left. */
    pic_update_cascade();
    if (g_pic_kern) pic_kpush_locked();                      /* §kirq */
    lock_release(&lk);
    pic_mark_irq_dirty();        /* outside the lock, like every raise path */
    return EFI_SUCCESS;
}

static snapshot_device_ops_t pic_snap_ops = {
    .name        = "pic",
    .magic       = 0x20434950U,   /* 'PIC ' */
    .version     = 2,   /* §pic-snap-wide */
    .size        = pic_snap_size,
    .fingerprint = NULL,
    .save        = pic_snap_save,
    .load        = pic_snap_load,
};

/* ================================================================== */
/* Test support                                                        */
/* ================================================================== */

UINT8 pic_master_vector_base(void) { return pic.master.vector_base; }
UINT8 pic_slave_vector_base(void)  { return pic.slave.vector_base; }

#if DEBUG_AUDIODBG
/* Copy the IRQ lifecycle ring for the audio-diag dump (Ctrl+Alt+A): a leading
 * UINT32 lifetime-count, then PIC_RING_SZ records {ev,irq,mirr,misr} in slot
 * order (newest = (count-1) % PIC_RING_SZ). */
UINT32 pic_copy_ring(void *dst, UINT32 cap)
{
    UINT8 *d = (UINT8 *)dst; UINT32 o = 0;
    if (cap >= 4) { UINT32 n = g_pic_ring_n; d[0]=(UINT8)n; d[1]=(UINT8)(n>>8); d[2]=(UINT8)(n>>16); d[3]=(UINT8)(n>>24); o = 4; }
    UINT32 rb = (UINT32)sizeof(g_pic_ring);
    if (o + rb > cap) rb = (cap > o) ? cap - o : 0;
    for (UINT32 i = 0; i < rb; i++) d[o+i] = ((const UINT8 *)g_pic_ring)[i];
    return o + rb;
}
#endif /* DEBUG_AUDIODBG */
