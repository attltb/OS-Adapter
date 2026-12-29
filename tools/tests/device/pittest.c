/*
 * tools/tests/pittest.c
 *
 * OS Adapter Layer 2 scenario S12 — PIT channel-0 cadence at 18.2065 Hz
 * (1193182 / 65536), cross-checked against CMOS RTC seconds.
 *
 * Built as DOS .COM via OpenWatcom tiny model.  Same FDAUTO.BAT-
 * injection fixture pattern as S8/S9/S10/S11.
 *
 * Measurement window:
 *
 *   1. Spin until CMOS reg 0x00 (seconds) changes value — start of
 *      a fresh RTC second.
 *   2. Reset our IRQ0 counter (BDA scratch 0x40:0xF0 — distinct slot
 *      from S10's IRQ5 counter at 0x40:0xF8 so the two tests can
 *      coexist in the same image without aliasing).
 *   3. Spin until CMOS seconds changes again — exactly one RTC
 *      second has elapsed (give or take ~1 ms of polling latency).
 *   4. Snapshot the counter.
 *
 * Expected: 18 or 19 ticks per second (real HW reads as 18.2065 Hz,
 * the RTC second granularity rounds to 18 or 19 depending on phase).
 * PASS threshold: [16, 20].
 *
 * Combinatorial coverage: PIT (IRQ0 cadence under POST's default
 * channel-0 mode 2, reload=65536) + PIC (IRQ0 routing through master,
 * EOI ack) + CMOS RTC (1 Hz second tick, independent of PIT).  We
 * install our own IRQ0 vector so the BIOS BDA[0x46C] timer counter
 * pauses for the test duration; old vector is restored on exit.
 *
 * Variable across axes: only the exact count (16-20).  Our PIT
 * counter-latch model is TSC-based (vs Bochs's CLK-scheduled reload)
 * per project memory; the IRQ-delivery rate should still converge.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * Port + vector constants.
 * =====================================================================
 */

#define PIC1_CMD       0x20
#define PIC1_DATA      0x21
#define PIC_EOI        0x20

#define CMOS_INDEX     0x70
#define CMOS_DATA      0x71

#define IRQ0_VECTOR    0x08

/* BDA scratch slot for the IRQ0 counter.  0x40:0xF0 is free in the
 * intra-applications communication area and disjoint from S10's IRQ5
 * counter at 0x40:0xF8 — both tests can coexist in the same fixture. */
#define IRQ0_COUNT_SEG 0x0040u
#define IRQ0_COUNT_OFF 0x00F0u

/* INT 1Ch hook counter.  0x40:0xF4 — free between S12's IRQ0 slot (0xF0) and
 * S10's IRQ5 slot (0xF8), so all three tests coexist in one image. */
#define INT1C_VECTOR     0x1C
#define TICK1C_COUNT_SEG 0x0040u
#define TICK1C_COUNT_OFF 0x00F4u

/* BIOS main tick counter, BDA 0x40:0x6C (32-bit, bumped by clock_update). */
#define BDA_TICK_SEG 0x0040u
#define BDA_TICK_OFF 0x006Cu

/* =====================================================================
 * Port I/O — in_byte (test_lib provides out_byte).
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* =====================================================================
 * IVT install helper — same pattern as S10.  See feedback memory
 * `watcom-isr-in-tiny-com` for why _dos_setvect doesn't work here.
 * =====================================================================
 */

extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs =       \
    "xor bh, bh"                    \
    "shl bx, 1"                     \
    "shl bx, 1"                     \
    "cli"                           \
    "push ds"                       \
    "xor cx, cx"                    \
    "mov ds, cx"                    \
    "mov si, [bx]"                  \
    "mov di, [bx+2]"                \
    "mov [bx], ax"                  \
    "mov [bx+2], cs"                \
    "pop ds"                        \
    "sti"                           \
    parm [bl] [ax]                  \
    value [di si]                   \
    modify [bx cx si di];

extern void restore_ivt(unsigned char vec, unsigned long saved);
#pragma aux restore_ivt =          \
    "xor bh, bh"                    \
    "shl bx, 1"                     \
    "shl bx, 1"                     \
    "cli"                           \
    "push ds"                       \
    "xor cx, cx"                    \
    "mov ds, cx"                    \
    "mov [bx], si"                  \
    "mov [bx+2], di"                \
    "pop ds"                        \
    "sti"                           \
    parm [bl] [di si]               \
    modify [bx cx];

/* =====================================================================
 * IRQ0 ISR — increment BDA counter, EOI.
 *
 * Body uses ONLY MK_FP-based __far pointer access (ES override path),
 * never DS-resolved globals — see `watcom-isr-in-tiny-com` for why
 * the __interrupt prologue's DS=0 issue forces this pattern.
 * =====================================================================
 */

void __interrupt __far pit_irq0_isr(void)
{
    unsigned int __far *counter = MK_FP(IRQ0_COUNT_SEG, IRQ0_COUNT_OFF);
    out_byte(PIC1_CMD, PIC_EOI);
    (*counter)++;
}

/* INT 1Ch hook — the BIOS's per-tick user hook.  Counts only; no EOI (the
 * BIOS's handle_08 owns that) and no chaining (the stock 1Ch is an IRET stub).
 *
 * ★WHY 1Ch IS THE RIGHT PROBE.  SeaBIOS's handle_08 does clock_update() —
 * which is what bumps 40:6C — and calls INT 1Ch immediately AFTER it.  So a
 * 1Ch invocation means "handle_08 ran and the tick was incremented".  Counting
 * it beside the 40:6C delta in the SAME window splits the two ways the tick can
 * fall behind the interrupts the guest provably receives:
 *
 *   1Ch == 40:6C delta < IRQ0 count -> handle_08 never ran for those ticks;
 *                                      they were lost before it (the PIC's
 *                                      in-service window — SeaBIOS EOIs LAST,
 *                                      after floppy/usb/ps2/sercon polling and
 *                                      the 1Ch chain, so a re-raise during that
 *                                      stretch has nowhere to queue).
 *   1Ch == IRQ0 count > 40:6C delta -> handle_08 ran but the BDA write did not
 *                                      stick.
 */
void __interrupt __far tick_1c_isr(void)
{
    unsigned int __far *counter = MK_FP(TICK1C_COUNT_SEG, TICK1C_COUNT_OFF);
    (*counter)++;
}

static unsigned int irq0_count_read(void)
{
    unsigned int __far *p = MK_FP(IRQ0_COUNT_SEG, IRQ0_COUNT_OFF);
    return *p;
}

static void irq0_count_reset(void)
{
    unsigned int __far *p = MK_FP(IRQ0_COUNT_SEG, IRQ0_COUNT_OFF);
    *p = 0;
}

/* =====================================================================
 * CMOS RTC seconds.  Reg 0x00, format-agnostic (BCD or binary —
 * comparison `s != prev` works either way).  Spin UIP (reg 0x0A bit 7)
 * out before reading so we don't catch a mid-update value.
 *
 * `out_byte(0x70, reg | 0x80)` keeps NMI disabled across the access.
 * =====================================================================
 */

static unsigned char cmos_read(unsigned char reg)
{
    out_byte(CMOS_INDEX, reg | 0x80);
    return in_byte(CMOS_DATA);
}

static unsigned char rtc_seconds(void)
{
    /* Spin out Update-In-Progress.  After UIP clears we have ~244us
     * to safely read the time registers per MC146818 spec. */
    while (cmos_read(0x0A) & 0x80) { /* spin */ }
    return cmos_read(0x00);
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[PITTEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    unsigned long  saved_isr;
    unsigned char  s0, s1, s2;
    unsigned int   count;

    log_str(TAG); log_str("begin\n");

    /* A. Install our IRQ0 ISR.  Save the old one (SeaBIOS's BDA tick
     * handler) and restore on exit so the system clock resumes. */
    irq0_count_reset();
    saved_isr = install_ivt_cs(IRQ0_VECTOR, (unsigned int)pit_irq0_isr);

    /* B. Align to a fresh RTC second.  Read current seconds, spin
     * until it changes — that's the edge of a new second. */
    s0 = rtc_seconds();
    log_tag("rtc_seed"); log_str("="); log_hex8(s0); log_nl();

    while (rtc_seconds() == s0) { /* spin to edge */ }
    s1 = rtc_seconds();

    /* C. Reset counter at the edge.  Any IRQ0 that fired between the
     * UIP-clear in rtc_seconds() and now is lost — small bias
     * (max ~55ms = 1 PIT tick) acceptable, hence threshold [16,20]. */
    irq0_count_reset();
    log_tag("window_start"); log_str("rtc_s="); log_hex8(s1); log_nl();

    /* D. Wait for next RTC second edge. */
    while (rtc_seconds() == s1) { /* spin one full second */ }
    s2 = rtc_seconds();
    count = irq0_count_read();

    log_tag("window_end"); log_str("rtc_s="); log_hex8(s2);
    log_str(" elapsed_s=1"); log_nl();

    log_tag("count_per_sec"); log_str("="); log_dec(count); log_nl();
    log_tag("expected"); log_str("18..19 nominal, 16..20 acceptable\n");
    log_tag("result"); log_str(" "); log_pass(count >= 16 && count <= 20);
    log_str(" count="); log_dec(count); log_nl();

    /* D2. The SAME count over a TEN-second window.  Reported, not judged.
     *
     * ★WHY A SECOND WINDOW EXISTS.  The one-second window above cannot tell
     * 18.2065 Hz from 17.4 Hz — both land on 17..19 ticks and both pass
     * [16,20].  That blind spot let a real shortfall sit unseen: `pitrate`
     * measures the BIOS tick (40:6C) against the same RTC and reads 17.3-17.4
     * per second reproducibly, and for a while this test's "18 PASS" was read
     * as evidence that IRQ0 was fine.  It was not evidence either way.
     *
     * Ten seconds separates the hypotheses because the totals differ by 8:
     * 18.2065 Hz -> 182, 17.4 Hz -> 174.
     *
     * And this phase counts OUR OWN ISR, which answers the half the BIOS tick
     * cannot — did the interrupt reach the guest at all?
     *
     *   ~182 here while 40:6C reads ~174  -> delivery is fine; the loss is
     *                                        downstream (SeaBIOS handle_08 or
     *                                        the BDA write).
     *   ~174 here as well                 -> the interrupts are coalesced
     *                                        before the guest ever sees them
     *                                        (edge-triggered IRQ0 re-raised
     *                                        while the previous is unserviced).
     *
     * Measured context: the PIT's own schedule is exact — ch0_fire reports
     * guest_us_per_256 = 14,060,790..14,060,810 against a target of 14,060,800
     * (KVM_DBG_CLASSES=PIT), so whatever is lost is lost after the timer. */
    {
        unsigned int  i, count10;
        unsigned char sp, sc;

        sp = rtc_seconds();
        while (rtc_seconds() == sp) { /* spin to a fresh edge */ }
        irq0_count_reset();
        sp = rtc_seconds();
        for (i = 0; i < 10; i++) {
            sc = sp;
            while (rtc_seconds() == sc) { /* spin one RTC second */ }
            sp = rtc_seconds();
        }
        count10 = irq0_count_read();

        log_tag("count_per_10s"); log_str("="); log_dec(count10);
        log_str(" (18.2065Hz=182 17.4Hz=174; reported, not judged)"); log_nl();
    }

    /* E. Restore BIOS IRQ0 handler. */
    restore_ivt(IRQ0_VECTOR, saved_isr);

    /* F. With the BIOS handler back in place, count INT 1Ch against the 40:6C
     * delta over ten RTC seconds.  See tick_1c_isr for what the two numbers
     * separate.  Reported, not judged. */
    {
        unsigned long  saved_1c;
        unsigned int   i, n1c;
        unsigned char  sp, sc;
        unsigned long __far *bda_tick = MK_FP(BDA_TICK_SEG, BDA_TICK_OFF);
        unsigned long  t0, t1;

        *(unsigned int __far *)MK_FP(TICK1C_COUNT_SEG, TICK1C_COUNT_OFF) = 0;
        saved_1c = install_ivt_cs(INT1C_VECTOR, (unsigned int)tick_1c_isr);

        sp = rtc_seconds();
        while (rtc_seconds() == sp) { /* spin to a fresh edge */ }
        t0 = *bda_tick;
        *(unsigned int __far *)MK_FP(TICK1C_COUNT_SEG, TICK1C_COUNT_OFF) = 0;
        sp = rtc_seconds();
        for (i = 0; i < 10; i++) {
            sc = sp;
            while (rtc_seconds() == sc) { /* spin one RTC second */ }
            sp = rtc_seconds();
        }
        t1  = *bda_tick;
        n1c = *(unsigned int __far *)MK_FP(TICK1C_COUNT_SEG, TICK1C_COUNT_OFF);

        restore_ivt(INT1C_VECTOR, saved_1c);

        log_tag("bios_path_per_10s"); log_str("=int1c="); log_dec(n1c);
        log_str(" bda6c_delta="); log_dec((unsigned int)(t1 - t0));
        log_str(" (own-ISR window above measures the interrupts delivered)");
        log_nl();
    }

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
