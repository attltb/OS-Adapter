/*
 * tools/tests/pitrate.c
 *
 * Measure the actual rate at which BIOS timer_counter (BDA 0x40:0x6C,
 * read via INT 1Ah AH=00h) advances against CMOS RTC seconds.  Used to
 * verify whether our PIT IRQ0 cadence + SeaBIOS handle_08 BDA bump
 * matches the DOS-standard 18.2 Hz, or has drifted (audio fast-play
 * observation 2026-05-22).
 *
 * Output:
 *   ticks_start=<32-bit hex>
 *   sec_start=<dec>
 *   ticks_end=<32-bit hex>
 *   sec_end=<dec>
 *   sec_delta=<dec>          (real-time seconds elapsed per CMOS RTC)
 *   ticks_delta=<dec>
 *   ticks_per_sec=<dec>      (computed: ticks_delta / sec_delta)
 *
 * Reference: DOS standard = 18 (18.2 Hz).  S12 CMOS-RTC cross-check
 * reported 18 (3-axis), so the IRQ0 emission cadence is correct;
 * if pitrate reports >18, the gap is in the BDA-update path (multiple
 * handle_08 invocations per IRQ0, or external BDA writer).
 */

#include <i86.h>
#include "test_lib.h"

#define CMOS_INDEX  0x70
#define CMOS_DATA   0x71
#define CMOS_REG_SECOND  0x00
#define CMOS_REG_STATUSA 0x0A
#define STATUSA_UIP      0x80

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* INT 1Ah AH=00h: CX = high 16 bits, DX = low 16 bits of BDA timer_counter.
 * Return packed as DX:AX where DX=CX (high) and AX=DX (low). */
extern unsigned long bios_ticks(void);
#pragma aux bios_ticks =        \
    "xor ah, ah"                \
    "int 1ah"                   \
    "mov ax, dx"                \
    "mov dx, cx"                \
    value [dx ax]               \
    modify [ax cx dx];

static unsigned char cmos_read(unsigned char reg)
{
    out_byte(CMOS_INDEX, reg | 0x80);
    return in_byte(CMOS_DATA);
}

/* BCD nibble pair to binary (0x59 → 59). */
static unsigned int bcd_to_bin(unsigned char b)
{
    return (unsigned int)(((b >> 4) & 0x0F) * 10 + (b & 0x0F));
}

/* Read CMOS RTC seconds, retrying while Update-In-Progress is set so we
 * don't observe a half-updated value. */
static unsigned int rtc_sec(void)
{
    unsigned int s, t;
    /* Loop with bounded spins; UIP window is ~244 µs so a few reads
     * is plenty.  No infinite loop guard needed at this scale. */
    do {
        while (cmos_read(CMOS_REG_STATUSA) & STATUSA_UIP) { }
        s = bcd_to_bin(cmos_read(CMOS_REG_SECOND));
        /* Read again — if it changed, we caught a tick edge mid-read. */
        t = bcd_to_bin(cmos_read(CMOS_REG_SECOND));
    } while (s != t);
    return s;
}

#define TAG "[PITRATE] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Wait until CMOS RTC seconds advances by `delta_sec`.  Handles wraparound
 * across the minute boundary (seconds 0..59).  Returns the start second
 * value so caller can verify the elapsed value externally if it wants. */
static void wait_for_rtc_delta(unsigned int delta_sec)
{
    unsigned int s0 = rtc_sec();
    unsigned int elapsed = 0;
    unsigned int prev = s0;
    while (elapsed < delta_sec) {
        unsigned int now = rtc_sec();
        if (now != prev) {
            /* Count one second tick.  Wraps 59→0 still gives elapsed++. */
            elapsed++;
            prev = now;
        }
    }
}

int main(void)
{
    unsigned long ticks_start, ticks_end;
    unsigned int  sec_start,   sec_end;
    unsigned int  target_delta = 10;   /* 10 real seconds */

    log_str(TAG); log_str("begin\n");

    /* ★ALIGN TO A SECOND EDGE FIRST — without this the window is short by a
     * partial second and the whole test reads low.
     *
     * The bug this replaces, and how it was found (2026-08-11).  The start
     * snapshot used to be taken wherever the program happened to be inside the
     * current RTC second, and wait_for_rtc_delta() then counted ten CHANGES of
     * the seconds register.  The first of those changes arrives after the
     * REMAINDER of the second in progress, not after a full one — so the
     * measured interval is (1-phase) + 9 seconds, i.e. 9..10 s, mean 9.5 —
     * and the result was divided by 10 regardless.  Expected ticks at
     * 18.2065 Hz: 9.50 s -> 173, 9.56 s -> 174, 10.0 s -> 182.  This test
     * reported 173-174 reproducibly, which is that arithmetic exactly; it is
     * stable rather than noisy because the program starts at a deterministic
     * point after boot, so the phase barely moves between runs.
     *
     * It looked like a real 4.4% shortfall in the BIOS tick and it was not.
     * What ruled the machine out, in order:
     *   - PIT schedule is exact — ch0_fire guest_us_per_256 = 14,060,790..810
     *     against a target of 14,060,800 (KVM_DBG_CLASSES=PIT).
     *   - The interrupts reach the guest — pittest's own-ISR window counts
     *     182 per ten edge-aligned RTC seconds.
     *   - The BIOS path is intact — pittest counts int1c = 182 and a 40:6C
     *     delta of 182 in that same window, so handle_08 runs every time and
     *     clock_update() bumps the counter every time.
     * Three channels agreeing on 182 against this test's 174 is what pointed
     * back at the measurement instead of the machine. */
    {
        unsigned int e0 = rtc_sec();
        while (rtc_sec() == e0) { /* spin to a fresh second edge */ }
    }

    /* Snap start.  Capture order: BIOS ticks first, then CMOS seconds —
     * both should be near-simultaneous, but we want the tick read closer
     * to the seconds-boundary edge. */
    ticks_start = bios_ticks();
    sec_start   = rtc_sec();

    log_tag("ticks_start"); log_hex32(ticks_start); log_nl();
    log_tag("sec_start");   log_dec(sec_start);     log_nl();

    /* Wait for exactly target_delta RTC seconds to elapse. */
    wait_for_rtc_delta(target_delta);

    ticks_end = bios_ticks();
    sec_end   = rtc_sec();

    log_tag("ticks_end"); log_hex32(ticks_end); log_nl();
    log_tag("sec_end");   log_dec(sec_end);     log_nl();

    {
        unsigned long ticks_delta = ticks_end - ticks_start;
        unsigned int  sec_delta   = target_delta;   /* by construction */
        /* ticks_per_sec — careful with 32-bit divide on 16-bit DOS.
         * For our expected range (180..600 per 10s), 32/16 division
         * gives a clean result. */
        unsigned int ticks_per_sec_x10 =
            (unsigned int)((ticks_delta * 10UL) / (unsigned long)sec_delta);
        log_tag("sec_delta");   log_dec(sec_delta);   log_nl();
        log_tag("ticks_delta"); log_hex32(ticks_delta); log_nl();
        log_tag("ticks_per_sec_x10");
        log_dec(ticks_per_sec_x10);
        log_str(" (DOS standard = 182, == 18.2 Hz)");
        log_nl();
    }

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
