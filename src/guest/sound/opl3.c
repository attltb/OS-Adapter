/*
 * opl3.c — OPL3 FM synthesis emulation wrapper.
 *
 * Wraps Nuked OPL3 and adds timer emulation + I/O dispatch.
 * See opl3.h for interface description.
 *
 * Reference:
 *   - Nuked OPL3 (nukeykt): bit-accurate YMF262 emulation
 *   - Bochs sb16.cc: OPL timer handling
 *   - docs/ref/opl3-dosbox-reference.md: register map, timer details
 */

#include "guest/sound/opl3.h"
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/sound/nuked_opl3.h"
#include "tools/serial.h"    /* queue-overflow one-shot log */
#include "tools/tsc.h"
#include "tools/snapshot.h"
#include "tools/debug/debug_printf.h"   /* DBG_CLS_OPL detection/key-on trace */
#include "fs/meta.h"

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

static opl3_chip chip;

/* Index registers (Primary bank 0, Secondary bank 1) */
/* ONE address latch, as on the YMF262 and in 86Box (snd_opl3_nuked.c nuked_opl3_write_addr /
 * nuked_opl3_drv_write): an ADDRESS write (port 0 or 2) sets it — port 2 adds the bank-1 bit
 * when NEW is set or the address is 05h — and a DATA write (port 1 OR 3) goes to whatever it
 * holds.  The data port does not pick the bank.  We used to keep one latch per bank and let the
 * data port choose, so a driver that selects a bank-1 register at base+2 and writes the value at
 * base+1 (Win98's SB16 FM driver: DX-Ball, 222h 835 writes / 221h 1714 / 223h none in 2 s) put
 * every bank-1 value into the bank-0 register last addressed — wrong instruments, wrong pitch. */
static UINT16 opl_addr;

/* Output sample rate passed to OPL3_Reset() */
static UINT32 out_rate;

/* Silent-state cache.  TRUE iff all 36 operators are at max attenuation
 * (eg_out >= 0x1FF) AND no key is held — i.e. the chip is guaranteed
 * to produce a zero output regardless of how many samples we generate.
 * In that state OPL3_GenerateStream() does ~36-operator × N-sample
 * envelope/phase/output math for nothing.  Skip it: write a zero
 * buffer and advance timers only.  Invalidated by any FM register
 * write (timer writes don't matter) and by reset.  Re-confirmed after
 * each generated render by inspecting slot state. */
static BOOLEAN silent = TRUE;

/* ================================================================== */
/* OPL Timer emulation                                                 */
/*                                                                     */
/* Timer 1: 80 us resolution  (reg 02h)                                */
/* Timer 2: 320 us resolution (reg 03h)                                */
/* Timer control: reg 04h                                              */
/*                                                                     */
/* Timers are used almost exclusively for chip detection —             */
/* games write a value, wait, then read the status register to         */
/* see if the overflow flag is set.  We count in terms of              */
/* "samples rendered" to advance the timers.                           */
/* ================================================================== */

/* Timer state */
static UINT8  timer_val[2];       /* T1/T2 reload values (regs 02h/03h) */
static UINT16 timer_count[2];     /* ticks in the current period (§opl-timer-period) */
static UINT8  timer_ctrl;         /* reg 04h: masks, start, reset */
static UINT8  timer_status;       /* bits 7,6,5: IRQ, T1 flag, T2 flag */

/* Period anchors in G (§opl-timer-period below): start of each timer's current period;
 * timer_count[] holds that period's length in ticks. */
static UINT64 t1_start_tsc;
static UINT64 t2_start_tsc;

/* Retired render-clock fields: kept for the snapshot layout only (always 0). */
static UINT32 t1_samples_per_tick, t2_samples_per_tick, t1_frac, t2_frac;

/* §opl-timer-period — the two timers as the chip runs them, in guest time (G).
 *
 * Each timer counts in its own period (T1 80 µs, T2 320 µs ticks) from its preset up to
 * overflow, reloads the preset, and keeps going: the overflow REPEATS every (256 − preset)
 * ticks (YMF262 catalogue p.8 «When overflow occurs, this value is automatically re-loaded
 * into the counter»; 86Box nuked_opl3_timer_tick reloads timer_cur_count; DOSBox Staging
 * Timer::Update re-syncs start/trigger).  The flag is set at an overflow only if the timer is
 * unmasked AT THAT OVERFLOW (DOSBox: «Only set the overflow flag when not masked»).
 *
 * t*_start_tsc is the start of the current period and timer_count[] its length in ticks: the
 * first period after a start edge is (255 − preset), the YMF262 counting its first tick at the
 * start (§opl3-first-tick below), later ones (256 − preset).  A preset write changes the NEXT
 * reload, as on the chip.  timer_catch_up() walks the periods up to «now» with the mask as it
 * is; every 02h/03h/04h write runs it first, so a mask change splits the walk exactly where
 * the guest changed it.
 *
 * This replaces two half models: a render-callback advance on the HOST AUDIO clock (periodic,
 * but paused while masked, and run by the audio worker), and a G-based first overflow only.
 * A guest whose timer had been started long before saw a flag the instant it unmasked, one
 * started just now waited a whole first period — the same detection passed or failed with
 * the timer's history (Titus the Fox, 2026-10-29). */
#define OPL_T_US(t) ((t) ? 320ULL : 80ULL)

static void timer_catch_up_one(int t, UINT64 now)
{
    UINT8 run = t ? 0x02 : 0x01, mask = t ? 0x20 : 0x40;
    UINT64 *start = t ? &t2_start_tsc : &t1_start_tsc;
    if (!(timer_ctrl & run))
        return;
    for (;;) {
        UINT64 due = *start + (UINT64)timer_count[t] * OPL_T_US(t) * tsc_per_us;
        if (due > now)
            return;
        if (!(timer_ctrl & mask))
            timer_status |= (UINT8)(0x80 | mask);
        *start = due;
        timer_count[t] = (UINT16)(256u - timer_val[t]);
        {   /* a long idle span: skip whole periods at once (the flag is sticky, set once) */
            UINT64 per = (UINT64)timer_count[t] * OPL_T_US(t) * tsc_per_us;
            if (per && now - *start > 2u * per)
                *start += ((now - *start) / per - 1u) * per;
        }
    }
}

static void timer_catch_up(void)
{
    UINT64 now = guest_now();
    timer_catch_up_one(0, now);
    timer_catch_up_one(1, now);
}

/*
 * Handle writes to timer-related registers (02h, 03h, 04h).
 * Returns TRUE if the write was consumed (caller should NOT forward
 * to Nuked OPL3).
 */
static BOOLEAN timer_handle_write(UINT16 reg, UINT8 val)
{
    switch (reg) {
    case 0x02:
        timer_catch_up();
        timer_val[0] = val;
        return TRUE;

    case 0x03:
        timer_catch_up();
        timer_val[1] = val;
        return TRUE;

    case 0x04:
        debug_printf(DBG_CLS_OPL, "ctrl write val=%x (prev ctrl=%x)\n",
                     (UINT64)val, (UINT64)timer_ctrl);
        timer_catch_up();                      /* up to now, with the mask as it was */
        if (val & 0x80) {
            /* RST — clear status flags.  Leave timer_ctrl clear so a
             * subsequent start edge re-samples t*_start_tsc. */
            timer_status = 0;
            timer_ctrl = val & 0x7F;
            return TRUE;
        }

        /* Start edges (0→1): load the preset and count; the first period is one tick
         * short (§opl3-first-tick). */
        if ((val & 0x01) && !(timer_ctrl & 0x01)) {
            t1_start_tsc = guest_now();
            timer_count[0] = (UINT16)(255u - timer_val[0]);
        }
        if ((val & 0x02) && !(timer_ctrl & 0x02)) {
            t2_start_tsc = guest_now();
            timer_count[1] = (UINT16)(255u - timer_val[1]);
        }

        timer_ctrl = val;
        return TRUE;

    default:
        return FALSE;
    }
}

/*
 * Lazy TSC-based timer advance.  Called from opl3_read before returning
 * status.  Sets the appropriate status bits if enough wall-clock time
 * has elapsed since the last T1/T2 start edge or IRQ reset.
 */
/* §opl3-first-tick — the YMF262 counts its first tick AT the start, unlike the
 * OPL2: 86Box nuked_opl3_timer_control «Per the YMF 262 datasheet, OPL3 starts
 * counting immediately» (FLAG_OPL3 → timer_tick at once).  So the first overflow
 * is (255 − preset) ticks after the start edge, not (256 − preset) — with the
 * preset FF that detection routines use, it is set at once.  (DOSBox Staging,
 * of another lineage, also overflows early: it aligns the start to a free-running
 * 80 µs base, so FF overflows 0–80 µs after the start.)  We modelled a full
 * (256 − preset) period, and a fast guest whose detection delay fell short of
 * 80 µs read status 0: Cosmo on the PII 300 measured 72–74 µs, saw no AdLib,
 * and played no in-game music while 86Box did (2026-10-10).  The flag is sticky
 * until RST, so only the first overflow matters here. */

/* ================================================================== */
/* PoP-music silence probe (DBG_CLS_OPL)                               */
/*                                                                     */
/* Splits the two candidate causes of "FM BGM never plays":           */
/*   (A) chip-detection fails — the music driver writes timer regs,    */
/*       waits, reads 0x388 expecting 0xC0 (IRQ+T1 overflow) and gives */
/*       up if it doesn't see it.  opl3_read's status block logs   */
/*       read taken while a timer is armed (= the detection probe) so  */
/*       we see exactly what value the guest gets and the elapsed us.  */
/*   (B) detection passes but the sequencer never advances — then we   */
/*       see init writes but NO key-on (reg B0-B8 / 1B0-1B8 bit5=1).   */
/*       opl_dbg_note_write() counts writes and announces the first    */
/*       key-on; its absence in the log == cause (B).                  */
/* Toggle: qctl ... chk-cmd log-class OPL on  (default off).           */
/* ================================================================== */
#if DEBUG_MODE >= 1
static UINT64 opl_writes_total;
static UINT64 opl_keyon_count;

static void opl_dbg_note_write(UINT16 reg, UINT8 val)
{
    opl_writes_total++;
    UINT8 lo = (UINT8)(reg & 0xFF);
    /* B0-B8 = per-channel block/freq-hi + KEY bit (bit5).  Log every one,
     * on or off: a stream of key-OFF with no key-ON == sequencer never
     * triggers a note (cause B); no B0-B8 at all == channels never set up. */
    if (lo >= 0xB0 && lo <= 0xB8) {
        BOOLEAN on = (val & 0x20) != 0;
        if (on) opl_keyon_count++;
        debug_printf(DBG_CLS_OPL, "B-write reg=%x val=%x KEY=%s (writes=%d keyon=%d)\n",
                     (UINT64)reg, (UINT64)val, on ? "ON" : "off",
                     (INT64)opl_writes_total, (INT64)opl_keyon_count);
    } else if ((opl_writes_total % 256) == 0) {        /* periodic heartbeat */
        debug_printf(DBG_CLS_OPL, "writes=%d keyon=%d (heartbeat)\n",
                     (INT64)opl_writes_total, (INT64)opl_keyon_count);
    }
}
#else
#define opl_dbg_note_write(reg, val)   ((void)0)
#endif

/* ================================================================== */
/* Chip-write queue (lock-free synthesis decoupling)                   */
/*                                                                     */
/* lockstat measured sb16_render holding the GLOBAL lock avg 224 µs /  */
/* max 13 ms (Nuked OPL3 synthesis inside the lock) while the guest    */
/* hammers the same lock at 122k/s (PIT counter reads) — each long     */
/* render = an up-to-13 ms guest stall (in-game hitches, the PIT-fire  */
/* delay tail).  Decoupling: the guest port handler (BSP, already      */
/* under the global lock) only ENQUEUES chip register writes here;     */
/* the render callback (AP) drains the queue and synthesizes with NO   */
/* global lock — the Nuked chip is owned exclusively by the consumer   */
/* side.  SPSC ring: single producer (guest writes are serialized by   */
/* the global lock), single consumer (one audio render callback, re-   */
/* entry guarded in audio.c).                                          */
/*                                                                     */
/* Wrapper-side state stays guest-side and lock-protected as before:   */
/* opl_addr (producer-only), the OPL timers (status reads + writes +  */
/* the per-render advance, which moved into the sb16_render LOCKED     */
/* section as opl3_timers_tick).                                       */
/* ================================================================== */
#define OPLQ_SIZE 1024   /* power of two; Adlib music peaks at ~hundreds of
                          * writes/s — 4 ms of drain interval never sees
                          * more than a few dozen */
static struct { UINT64 t; UINT16 reg; UINT8 val; } oplq[OPLQ_SIZE];   /* t = G at the guest write (§opl-gtime) */
static volatile UINT32 oplq_head;       /* consumer-advanced */
static volatile UINT32 oplq_tail;       /* producer-advanced */
static UINT32 oplq_dropped;             /* producer-side overflow count */
/* §opl-gtime — the render's guest-time cursor (consumer-private).  Lag and
 * slip are the direct-mode DAC's (sb16.c DAC_LAG_US / DAC_SLIP_US): the
 * cursor trails G by 20 ms, re-anchors past 60 ms. */
#define OPL_LAG_US   20000u
#define OPL_SLIP_US  60000u
static UINT64 opl_cur, opl_frac;

/* Render-vs-serializer exclusion.  The render no longer holds the global
 * lock, so snapshot save/load (and reset) must fence the chip themselves:
 * freeze → wait out an in-flight render → drain the queue (consumer role
 * is safe to assume — the render is excluded) → touch the chip. */
static volatile UINT8 oplq_render_busy;
static volatile UINT8 oplq_frozen;

/* Write-through shadow of the OPL3 register index space (0x000-0x0FF bank 0,
 * 0x100-0x1FF bank 1).  ★This is what makes the device snapshottable.  The
 * Nuked chip struct cannot be dumped (it is full of self-referential pointers
 * into itself), and the old payload's answer to that was to carry NOTHING and
 * OPL3_Reset() on load — so every programmed instrument, channel volume and
 * key-on was lost and music went silent across a resume.  The architectural
 * register space has neither problem: it is what the guest actually wrote, it
 * is 512 flat bytes, and replaying it rebuilds the chip exactly.  Same move
 * VGA v2 made (register index space instead of a struct dump).
 *
 * The timer registers (0x02/0x03/0x04) never reach here — timer_handle_write()
 * takes them first — so this shadow and the timer fields are not two ledgers
 * for one value. */
static UINT8 reg_shadow[512];

static void oplq_push(UINT16 reg, UINT8 val)
{
    UINT32 t = oplq_tail;
    /* Record before the queue-full check: the shadow is the guest's intent,
     * so a dropped queue entry still lands here and is recovered on reload. */
    if (reg < 512)
        reg_shadow[reg] = val;
    if (t - oplq_head >= OPLQ_SIZE) {        /* full — drop, visibly */
        if (oplq_dropped++ == 0)
            serial_printf("[opl3] write queue overflow (reg=%x)\n", (UINT64)reg);
        return;
    }
    oplq[t & (OPLQ_SIZE - 1)].t   = guest_now();
    oplq[t & (OPLQ_SIZE - 1)].reg = reg;
    oplq[t & (OPLQ_SIZE - 1)].val = val;
    __atomic_store_n(&oplq_tail, t + 1, __ATOMIC_RELEASE);
}

/* Fence the render out (it zero-fills while frozen) and wait out any
 * in-flight pass.  Callers that rebuild the chip (reset / snapshot load
 * — the chip itself is never serialized, see the snapshot block below)
 * also DISCARD the queue: pending writes belong to the pre-reset world. */
void opl3_freeze(void)
{
    __atomic_store_n(&oplq_frozen, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&oplq_render_busy, __ATOMIC_ACQUIRE))
        __builtin_ia32_pause();              /* wait out in-flight render */
}

void opl3_unfreeze(void)
{
    __atomic_store_n(&oplq_frozen, 0, __ATOMIC_RELEASE);
}

static void oplq_discard(void)               /* under freeze only */
{
    oplq_head = __atomic_load_n(&oplq_tail, __ATOMIC_ACQUIRE);
}

/* ================================================================== */
/* I/O interface                                                       */
/* ================================================================== */

static void opl3_reset_state(void)
{
    /* Rebuild the entire OPL3 chip model from scratch at the rate the
     * audio pipeline is running at.  Matches what a PC would do on
     * RESET# — FM registers return to their Yamaha-default silent
     * state, timers are stopped and cleared.  The render owns the chip
     * lock-free, so fence it out first and drop stale queued writes. */
    opl3_freeze();
    oplq_discard();
    OPL3_Reset(&chip, out_rate);
    /* Reset leaves every slot at eg_out=0x1FF, key=0 (see OPL3_Reset
     * in nuked_opl3.c).  Mark silent so the first render takes the
     * fast path until a register write re-arms a voice. */
    silent = TRUE;

    opl_addr = 0;
    timer_val[0] = 0;
    timer_val[1] = 0;
    timer_count[0] = 0;
    timer_count[1] = 0;
    timer_ctrl = 0;
    timer_status = 0;
    t1_frac = 0;
    t2_frac = 0;
    t1_start_tsc = 0;
    t2_start_tsc = 0;

    opl3_unfreeze();
}

void opl3_init(UINT32 output_rate)
{
    out_rate = output_rate;
    opl3_reset_state();
    extern snapshot_device_ops_t opl3_snap_ops;
    snapshot_register(&opl3_snap_ops);
}

void opl3_write(UINT8 port_offset, UINT8 val)
{
    switch (port_offset & 3) {
    case 0:     /* address, bank 0 */
    case 2:     /* address, bank 1 — only once NEW (reg 105h bit 0) is set; 105h itself is
                 * always reachable, or NEW could never be turned on.  While NEW is clear the
                 * YMF262 is OPL2-compatible and this port mirrors bank 0.
                 *
                 * Win95 SYSDETMG detects OPL3 by exactly this asymmetry: it runs the AdLib timer
                 * drill through 38Ah/38Bh twice, NEW clear and NEW set, and requires the two to
                 * differ (DETLOG `IO=388-38b` vs `388-389`).  Bank 1 is no alias of the timers:
                 * Nuked decodes 104h as the 4-op select and 105h as NEW, so 102h/104h are not
                 * timer writes.
                 *
                 * ★NEW is read from reg_shadow, not `chip.newm`: chip writes are queued and only
                 * applied by the render drain, so newm lags.  oplq_push fills reg_shadow at
                 * guest-write time. */
    {
        UINT16 a = val;
        if ((port_offset & 2) && (val == 0x05 || (reg_shadow[0x105] & 0x01)))
            a |= 0x100;
        opl_addr = a;
        break;
    }
    case 1:     /* data — to the latched register, whichever data port */
    case 3:
        if (!timer_handle_write(opl_addr, val))
            oplq_push(opl_addr, val);        /* chip write → queue; the render drain clears `silent` */
        opl_dbg_note_write(opl_addr, val);
        break;
    }
}

UINT8 opl3_read(UINT8 port_offset)
{
    /*
     * Only the status port (port_offset & 1 == 0) is readable.
     * Bits 7:5 = IRQ, T1 overflow, T2 overflow.  Bits 4:0 = 0.
     *
     * Data-port reads are handled by the caller (sb16.c falls through
     * to the default 0xFF, matching Bochs sb16.cc:2606/2620 which
     * breaks out of the switch and reaches `return 0xff` at the end
     * of the read handler).  Our opl.cc reference (opl.cc:938
     * `return 0x00` in OPL3 mode) is not wired into the SB16 read
     * dispatch in either implementation.
     */
    (void)port_offset;
    timer_catch_up();
#if DEBUG_MODE >= 1
    /* Detection probe in flight (a timer is armed): show what the guest
     * gets vs what it needs (0xC0 = IRQ+T1 overflow).  See cause (A). */
    if (timer_ctrl & 0x03) {
        UINT64 now = guest_now();
        UINT64 t1_us = (timer_ctrl & 0x01) ? tsc_to_us(now - t1_start_tsc) : 0;
        debug_printf(DBG_CLS_OPL,
            "status=%x ctrl=%x v1=%x v2=%x t1_elapsed_us=%d need_us=%d\n",
            (UINT64)timer_status, (UINT64)timer_ctrl,
            (UINT64)timer_val[0], (UINT64)timer_val[1],
            (INT64)t1_us, (INT64)((255 - (UINT32)timer_val[0]) * 80));   /* §opl3-first-tick */
    }
#endif
    /* §opl-status-mask — a masked timer's flag does not show in the status read, and the
     * IRQ bit follows the flags that do: ymfm opl_registers::status_mask() = reg 04h & 0x78,
     * read = status & ~mask (ymfm_fm.h); MAME fmopl and DOSBox reset the masked flags on
     * the 04h write — same read.  Titus the Fox (FOX.COM) detects the AdLib by starting T1,
     * seeing C0, then writing 43h (mask T1, run T2) with no IRQ reset and expecting A0;
     * with T1's flag still showing it read E0, took the card for absent and beeped. */
    {
        UINT8 flags = timer_status & 0x60 & (UINT8)~(timer_ctrl & 0x60);
        return flags ? (UINT8)(0x80 | flags) : 0;
    }
}

/* ================================================================== */
/* Rendering                                                           */
/* ================================================================== */

/* OPL3 output gain — Q8.8 fixed point, applied after generation and before
 * the SB16 mixer sees the FM signal.  Unity: the FM:PCM balance at equal
 * mixer levels then matches 86Box within 0.5 dB (sb16lvl: 86Box −19.2 dB,
 * ours −19.7).  It was ×1.5, tuned by ear to QEMU in May 2026. */
/* §vol-staging: fm31/fm24 were −30.47/−44.47 dBFS, Staging −23.59/−37.58 (its OPL channel has a
 * 0 dB scalar of 1.5, opl.cpp).  +6.89 dB in all, 3.07 of it the card's stage (sb16.c), leaves
 * +3.82 dB here = ×1.552. */
#define OPL3_RENDER_GAIN_Q8_8  397

void opl3_render(INT16 *buf, UINT32 frames)
{
    UINT32 n = frames * 2;   /* stereo */

    /* Serializer fence: snapshot save/load or reset owns the chip.  One
     * zero block (≤ 5.3 ms of audio) is inaudible against a save pause. */
    if (__atomic_load_n(&oplq_frozen, __ATOMIC_ACQUIRE)) {
        for (UINT32 i = 0; i < n; i++)
            buf[i] = 0;
        return;
    }
    __atomic_store_n(&oplq_render_busy, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&oplq_frozen, __ATOMIC_ACQUIRE)) {   /* freeze raced in */
        __atomic_store_n(&oplq_render_busy, 0, __ATOMIC_RELEASE);
        for (UINT32 i = 0; i < n; i++)
            buf[i] = 0;
        return;
    }

    /* §opl-gtime — each queued write carries the G of the guest's OUT; the
     * chip hears it at THAT instant of a guest-time cursor walking
     * OPL_LAG_US behind G at the output rate, not at the start of whichever
     * host mixer tick drained it.  The guest-side pacer runs the vCPU in
     * bursts (measured up to ~25x model speed, then waiting on the wall
     * clock), so writes the guest spaced evenly arrive bunched in host time;
     * draining them per 4 ms tick put every key-on, envelope and pitch
     * change of a tick at the tick's first sample.  Same scheme as the
     * direct-mode DAC (sb16.c dac_render): re-anchor when the cursor is more
     * than OPL_SLIP_US off (pause, snapshot load, a large forgiveness), and
     * while the chip is silent with nothing queued the cursor just follows
     * the target.  Generation is split at the writes' sample positions. */
    {
        const UINT64 g = guest_now(), lag = gtime_lag_tsc(OPL_LAG_US), slip = (UINT64)OPL_SLIP_US * tsc_per_us;
        const UINT64 target = g > lag ? g - lag : 0;
        const UINT64 num = tsc_per_us * 1000000ull, q = num / out_rate, r = num % out_rate;
        UINT32 tail = __atomic_load_n(&oplq_tail, __ATOMIC_ACQUIRE);
        if (silent && oplq_head == tail) { opl_cur = target; opl_frac = 0; }
        else if (opl_cur + slip < target || opl_cur > target + slip) { opl_cur = target; opl_frac = 0; }
        UINT32 done = 0;
        while (done < frames) {
            /* apply every write due at or before the cursor */
            while (oplq_head != tail && oplq[oplq_head & (OPLQ_SIZE - 1)].t <= opl_cur) {
                UINT32 h = oplq_head & (OPLQ_SIZE - 1);
                OPL3_WriteRegBuffered(&chip, oplq[h].reg, oplq[h].val);
                __atomic_store_n(&oplq_head, oplq_head + 1, __ATOMIC_RELEASE);
                silent = FALSE;
            }
            /* frames until the next write's instant (or the end of the block) */
            UINT32 run = frames - done;
            if (oplq_head != tail) {
                const UINT64 te = oplq[oplq_head & (OPLQ_SIZE - 1)].t;
                const UINT64 k = q ? (te - opl_cur + q - 1u) / q : run;   /* te > opl_cur here */
                if (k < run) run = k ? (UINT32)k : 1u;
            }
            /* Silent fast path: chip quiescent (all eg_out at max attenuation,
             * no key held) and no write applied since — the samples are zero. */
            if (silent) { for (UINT32 i = 0; i < run * 2u; i++) buf[done * 2u + i] = 0; }
            else OPL3_GenerateStream(&chip, buf + done * 2u, run);
            done += run;
            {   const UINT64 fr = (UINT64)run * r + opl_frac;
                opl_cur += (UINT64)run * q + fr / out_rate; opl_frac = fr % out_rate; }
        }
    }

    /* Apply OPL3-only gain, with clipping at INT16 bounds. */
    if (OPL3_RENDER_GAIN_Q8_8 != 256) {
        for (UINT32 i = 0; i < n; i++) {
            INT32 v = ((INT32)buf[i] * OPL3_RENDER_GAIN_Q8_8) >> 8;
            if      (v >  32767) v =  32767;
            else if (v < -32768) v = -32768;
            buf[i] = (INT16)v;
        }
    }

    /* (Timer advance moved to opl3_timers_tick — wrapper timer state is
     * guest-visible (status reads) and stays under the global lock; the
     * sb16_render LOCKED section calls it.) */

    /* Recompute silent state: after the render, if every operator is
     * back at max attenuation and key-off, all subsequent samples are
     * guaranteed zero until the next register write.  Cheap — 36
     * single-byte/word reads. */
    BOOLEAN all_silent = TRUE;
    for (UINT32 i = 0; i < 36; i++) {
        if (chip.slot[i].eg_out < 0x1FF || chip.slot[i].key) {
            all_silent = FALSE;
            break;
        }
    }
    silent = all_silent;
    __atomic_store_n(&oplq_render_busy, 0, __ATOMIC_RELEASE);
}

/* Per-render OPL timer advance — the wrapper timer state is guest-visible
 * (0x388 status reads, timer control writes), so unlike the synthesis it
 * stays under the global lock: sb16_render calls this from its LOCKED
 * section, decoupled from the lock-free opl3_render above. */
void opl3_timers_tick(UINT32 frames)
{
    (void)frames;   /* §opl-timer-period — the timers run on G now, not on rendered frames */
}

/* ================================================================== */
/* Snapshot support — payload v3                                       */
/*                                                                     */
/* The Nuked opl3_chip struct (~20 KB) contains self-referential       */
/* pointers (channel[i].slotz[j] points into slot[k], slot[k].mod      */
/* points to another slot's output).  Those are absolute addresses     */
/* into this build's .bss `chip` global and go stale when the VMM base */
/* address moves between boots, so the struct cannot be dumped.        */
/*                                                                     */
/* What we save instead is the ARCHITECTURAL REGISTER SPACE: the 512   */
/* bytes the guest actually wrote (reg_shadow), replayed into a reset  */
/* chip on load.  Same move VGA made going from a v1 struct dump to a  */
/* v2 register index space.                                           */
/*                                                                     */
/* ★v2 saved no register state at all and its comment recorded that as */
/* an acceptable trade ("audio in flight goes silent... snapshot load  */
/* is a user-initiated jump anyway").  It was not a trade — loading a  */
/* snapshot mid-tune lost every programmed instrument, channel volume  */
/* and key-on, and the music simply stopped.  Fixed in f21980f7.       */
/*                                                                     */
/* Timer registers 02h/03h/04h are deliberately NOT in reg_shadow —    */
/* timer_handle_write() intercepts them upstream, so timer_val[] /     */
/* timer_ctrl are their only ledger.  86Box keeps the same split.      */
/*                                                                     */
/* 설계 = docs/platform/DESIGN-SNAPSHOT-CORRECTNESS.md (host pointer 저장 금지). */
/* 86Box 축 매핑 = docs/oracle/INVESTIGATION-86box-opl3-mapping.md            */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    UINT32 out_rate;
    UINT8  index_reg[2];
    UINT8  timer_val[2];
    UINT16 timer_count[2];
    UINT8  timer_ctrl;
    UINT8  timer_status;
    UINT8  reserved[2];
    UINT64 t1_start_tsc;
    UINT64 t2_start_tsc;
    UINT32 t1_samples_per_tick;
    UINT32 t2_samples_per_tick;
    UINT32 t1_frac;
    UINT32 t2_frac;
    /* v3: the register index space — see reg_shadow.  Without this the chip
     * came back reset and all audio in flight went silent. */
    UINT8  regs[512];
} opl3_meta_v1_t;

_Static_assert(sizeof(opl3_meta_v1_t) == 560, "OPL3 payload must be 560 bytes");

static UINT32 opl3_snap_size_fn(void)
{
    return (UINT32)sizeof(opl3_meta_v1_t);
}

static EFI_STATUS opl3_snap_save_stream(struct meta_file *f)
{
    opl3_meta_v1_t m = {0};
    m.out_rate            = out_rate;
    /* the single latch: low byte where bank 0's latch used to be, the bank bit in reserved[1];
     * reserved[0] = 0xA5 marks it (older snapshots carry two per-bank latches, reserved = 0) */
    m.index_reg[0]        = (UINT8)opl_addr;
    m.reserved[0]         = 0xA5;
    m.reserved[1]         = (UINT8)(opl_addr >> 8);
    m.timer_val[0]        = timer_val[0];
    m.timer_val[1]        = timer_val[1];
    m.timer_count[0]      = timer_count[0];
    m.timer_count[1]      = timer_count[1];
    m.timer_ctrl          = timer_ctrl;
    m.timer_status        = timer_status;
    m.t1_start_tsc        = t1_start_tsc;
    m.t2_start_tsc        = t2_start_tsc;
    m.t1_samples_per_tick = t1_samples_per_tick;
    m.t2_samples_per_tick = t2_samples_per_tick;
    m.t1_frac             = t1_frac;
    m.t2_frac             = t2_frac;
    for (UINTN i = 0; i < 512; i++)
        m.regs[i] = reg_shadow[i];

    return meta_write(f, &m, sizeof(m));
}

static EFI_STATUS opl3_snap_load_stream(struct meta_file *f, UINT32 size)
{
    if (size != sizeof(opl3_meta_v1_t))
        return EFI_COMPROMISED_DATA;

    opl3_meta_v1_t m;
    UINTN got = 0;
    EFI_STATUS st = meta_read(f, &m, sizeof(m), &got);
    if (EFI_ERROR(st)) return st;
    if (got != sizeof(m)) return EFI_END_OF_FILE;

    /* Rebuild chip with self-refs pointing into the new chip address.
     * The render synthesizes lock-free on the AP — fence it out and drop
     * stale queued writes (they belong to the pre-load world). */
    opl3_freeze();
    oplq_discard();
    OPL3_Reset(&chip, m.out_rate);
    silent = TRUE;

    out_rate            = m.out_rate;
    opl_addr            = (m.reserved[0] == 0xA5)
                        ? (UINT16)(m.index_reg[0] | ((m.reserved[1] & 1) << 8))
                        : m.index_reg[0];         /* older snapshot: bank 0's latch */
    timer_val[0]        = m.timer_val[0];
    timer_val[1]        = m.timer_val[1];
    timer_count[0]      = m.timer_count[0];
    timer_count[1]      = m.timer_count[1];
    timer_ctrl          = m.timer_ctrl;
    timer_status        = m.timer_status;
    t1_start_tsc        = m.t1_start_tsc;
    t2_start_tsc        = m.t2_start_tsc;
    t1_samples_per_tick = m.t1_samples_per_tick;
    t2_samples_per_tick = m.t2_samples_per_tick;
    t1_frac             = m.t1_frac;
    t2_frac             = m.t2_frac;

    /* Replay the register space onto the freshly reset chip.  Order matters:
     * 0x105 (NEW) switches the part into OPL3 mode and 0x104 selects the 4-op
     * pairs — write those first or every bank-1 register lands on a chip that
     * is still pretending to be an OPL2.  The bank-0 timer registers are not
     * in the shadow (timer_handle_write owns them), so nothing here re-arms a
     * timer behind the restored timer state's back. */
    for (UINTN i = 0; i < 512; i++)
        reg_shadow[i] = m.regs[i];

    OPL3_WriteRegBuffered(&chip, 0x105, reg_shadow[0x105]);
    OPL3_WriteRegBuffered(&chip, 0x104, reg_shadow[0x104]);
    for (UINTN i = 0; i < 512; i++) {
        if (i == 0x105 || i == 0x104)
            continue;
        if (reg_shadow[i])
            OPL3_WriteRegBuffered(&chip, (UINT16)i, reg_shadow[i]);
    }
    /* The chip now holds real program state again, so let it be heard. */
    silent = FALSE;

    opl3_unfreeze();
    return EFI_SUCCESS;
}

snapshot_device_ops_t opl3_snap_ops = {
    .name        = "opl3",
    .magic       = 0x334C504FU,    /* 'OPL3' */
    .version     = 3,   /* v3: 레지스터 인덱스 공간(512 B) 추가 — v2 는 로드 시 무음 */
    .size        = opl3_snap_size_fn,
    .fingerprint = NULL,
    .save_stream = opl3_snap_save_stream,
    .load_stream = opl3_snap_load_stream,
};
