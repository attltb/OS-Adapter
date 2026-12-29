/*
 * tools/tests/opl3test.c
 *
 * OS Adapter Layer 2 scenario S29 — OPL3 FM synthesis port-level
 * expansion beyond B7 / B7b.
 *
 * Filename `opl3test` is 8 chars — FAT 8.3 fit.
 *
 * What's verified (port-level, all 3 axes):
 *   Phase A — Initial status (= 0x00).
 *   Phase B — T1 overflow path (reproduces B7b): reload = 0xFE
 *             (period = 2 × 80 µs = 160 µs), unmask T1, wait, expect
 *             status = 0xC0 (IRQ bit 7 + T1 bit 6).
 *   Phase C — T2 overflow path: reload = 0xFE (period = 2 × 320 µs =
 *             640 µs), unmask T2, wait, expect status = 0xA0 (IRQ
 *             bit 7 + T2 bit 5).
 *   Phase D — Mask combinations with both timers running:
 *             T1 unmask + T2 mask  → 0xC0 (T1 only).
 *             T1 mask  + T2 unmask → 0xA0 (T2 only).
 *             both unmask          → 0xE0 (T1 + T2 + IRQ).
 *   Phase E — IRQ reset (reg 0x04 bit 7) → status = 0x00.
 *   Phase F — Status port aliases — 0x388, 0x38A (secondary FM
 *             status), 0x220, 0x222 should all return the same value
 *             since the OPL3 emulation ignores port_offset.
 *   Phase G — Restore (all timers masked + status reset).
 *
 * The Adlib base 0x388-0x38B is only wired when the AdLib ports are on
 * (ini `soundN_adlib`, default on, or the stand-alone `adlib` card).  The companion experiments/ini/sound/opl3-disabled.ini sets
 * soundN_adlib = off — in that scenario this test's port reads return
 * 0xFF (unmapped ioport default) and verdicts are inverted-PASS.
 */

#include <i86.h>
#include "test_lib.h"

#define FM_STATUS_388   0x388  /* Adlib FM Status (= OPL3 primary) */
#define FM_INDEX_388    0x388
#define FM_DATA_389     0x389
#define FM_STATUS_38A   0x38A  /* OPL3 secondary FM Status */
#define FM_INDEX_38A    0x38A
#define FM_DATA_38B     0x38B
#define FM_STATUS_220   0x220  /* SB16 mirror — primary */
#define FM_STATUS_222   0x222  /* SB16 mirror — secondary */

/* OPL3 timer registers. */
#define OPL_REG_T1      0x02   /* Timer 1 count (80 µs / unit) */
#define OPL_REG_T2      0x03   /* Timer 2 count (320 µs / unit) */
#define OPL_REG_TCTRL   0x04   /* Timer ctrl: bit0 T1 start, bit1 T2 start,
                                  bit5 T2 mask, bit6 T1 mask, bit7 IRQ reset */
#define OPL_REG_NEW     0x05   /* OPL3 mode bit (NEW=1 enables 2nd bank) */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[OPL3TEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Indexed register write at the Adlib primary base.  Per OPL3 spec the
 * status / data ports require a short settle delay between index and
 * data writes — 6 dummy inputs on real hw, but emulated decode is
 * synchronous so any small delay (or none) works. */
static void opl_write(unsigned int port_base, unsigned char reg, unsigned char val)
{
    out_byte(port_base, reg);
    out_byte(port_base + 1, val);
}

/* Spin-wait for at least `us` µs on a 4.77 MHz - 1 GHz machine.  Uses
 * PIT ch0 read-back via 0x40 latch, but for simplicity we just count
 * I/O reads from a dummy port — emulated I/O takes ≥ 1 µs per VMEXIT
 * so 4 × `us` reads is safe upper-bound padding. */
static void busy_wait_us(unsigned int us)
{
    unsigned int i;
    for (i = 0; i < us * 4u; i++) (void)in_byte(0x80);  /* POST port */
}

int main(void)
{
    unsigned char st;
    unsigned char s388, s38a, s220, s222;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — initial status ===== */

    /* Reset any prior state — BIOS POST may have probed.  IRQ reset
     * (bit 7) + clear timer start bits. */
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x80);
    st = in_byte(FM_STATUS_388);
    log_tag("initial_status");
    log_hex8(st); log_str(" "); log_pass(st == 0x00); log_nl();

    /* ===== Phase B — T1 overflow ===== */

    opl_write(FM_INDEX_388, OPL_REG_T1, 0xFE);          /* period 2 × 80 µs */
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x01);       /* T1 start, T1 unmask */
    busy_wait_us(800);
    st = in_byte(FM_STATUS_388);
    log_tag("t1_overflow");
    log_hex8(st); log_str(" "); log_pass(st == 0xC0); log_nl();

    /* IRQ reset; status returns to 0 */
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x80);
    st = in_byte(FM_STATUS_388);
    log_tag("t1_reset");
    log_hex8(st); log_str(" "); log_pass(st == 0x00); log_nl();

    /* ===== Phase C — T2 overflow ===== */

    opl_write(FM_INDEX_388, OPL_REG_T2, 0xFE);          /* period 2 × 320 µs */
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x02);       /* T2 start, T2 unmask */
    busy_wait_us(2000);
    st = in_byte(FM_STATUS_388);
    log_tag("t2_overflow");
    log_hex8(st); log_str(" "); log_pass(st == 0xA0); log_nl();

    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x80);

    /* ===== Phase D — mask combinations ===== */

    /* Reload both timers fresh.  T1 fast (160 µs), T2 slow (640 µs). */
    opl_write(FM_INDEX_388, OPL_REG_T1, 0xFE);
    opl_write(FM_INDEX_388, OPL_REG_T2, 0xFE);

    /* D1: T1 unmask + T2 mask, both start (0x23 = T1 start + T2 start + T2 mask) */
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x23);
    busy_wait_us(800);
    st = in_byte(FM_STATUS_388);
    log_tag("t1_only");
    log_hex8(st); log_str(" "); log_pass(st == 0xC0); log_nl();
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x80);

    /* D2: T1 mask + T2 unmask (0x43 = T1 start + T2 start + T1 mask) */
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x43);
    busy_wait_us(2000);
    st = in_byte(FM_STATUS_388);
    log_tag("t2_only");
    log_hex8(st); log_str(" "); log_pass(st == 0xA0); log_nl();
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x80);

    /* D3: both unmask (0x03 = T1 start + T2 start, no mask bits) */
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x03);
    busy_wait_us(2000);
    st = in_byte(FM_STATUS_388);
    log_tag("both_unmask");
    log_hex8(st); log_str(" "); log_pass(st == 0xE0); log_nl();
    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x80);

    /* ===== Phase F — status port aliases =====
     *
     * Read all four mapped status ports.  Each should return the same
     * value (0x00 with timers reset).  Verifies that OPL3 emulation
     * ignores port_offset and that the SB16 mirror at 0x220/0x222 +
     * Adlib at 0x388/0x38A all wire to the same backing state. */

    s388 = in_byte(FM_STATUS_388);
    s38a = in_byte(FM_STATUS_38A);
    s220 = in_byte(FM_STATUS_220);
    s222 = in_byte(FM_STATUS_222);
    log_tag("alias_388_38A_220_222");
    log_hex8(s388); log_char(' ');
    log_hex8(s38a); log_char(' ');
    log_hex8(s220); log_char(' ');
    log_hex8(s222); log_char(' ');
    log_pass(s388 == s38a && s388 == s220 && s388 == s222); log_nl();

    /* ===== Phase G — restore ===== */

    opl_write(FM_INDEX_388, OPL_REG_TCTRL, 0x80);
    log_tag("end_status"); log_hex8(in_byte(FM_STATUS_388)); log_nl();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
