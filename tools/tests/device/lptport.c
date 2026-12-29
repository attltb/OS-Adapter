/*
 * tools/tests/device/lptport.c
 *
 * LPT port (SPP) Layer-0 contract test — docs/device/DESIGN-SERIAL-LPT.md §3.
 *
 * ★Like comport.c, everything here is measured on a port with NOTHING
 * ATTACHED.  A parallel port has no loopback bit, so the observable surface is
 * narrower than the UART's: the data latch, the control register's read-back
 * shape, and the status register's unconnected constant.  That constant is the
 * interesting one — see below.
 *
 * Build name is 7 chars (`lptport`) — DOS 8.3.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[LPTPORT] "

#define R_DAT  0
#define R_STAT 1
#define R_CTRL 2

static int g_pass = 0;
static int g_fail = 0;

static void chk(const char *what, unsigned int got, unsigned int want)
{
    int ok = (got == want);
    log_str(TAG);
    log_str(what);
    log_str(" got=");
    log_hex16(got);
    log_str(" want=");
    log_hex16(want);
    log_str(" ");
    log_pass(ok);
    log_nl();
    if (ok) g_pass++; else g_fail++;
}

/* Record a value WITHOUT a verdict.
 *
 * ★Used for the bits nothing defines.  A parallel port's status bits 0..2 and
 * control bits 5..7 are not driven by the register — they are whatever the bus
 * floats to.  86Box (and we) model the ISA convention that an undriven line
 * reads as 1, which is the same rule our own I/O dispatcher already applies to
 * unclaimed ports (src/guest/ioport.c unclaimed_read_to_rax); Bochs returns 0.
 *
 * Neither has been resolved against silicon, so ASSERTING either one would be
 * asserting a convention and calling it a contract — and a 3-way run would
 * then report a failure that says nothing about whether the port works.  The
 * raw value is logged so the difference stays visible and a future session can
 * settle it with a real port instead of re-deriving the question.
 * DESIGN-SERIAL-LPT.md §7 Q5. */
static void note(const char *what, unsigned int got)
{
    log_str(TAG);
    log_str(what);
    log_str(" raw=");
    log_hex16(got);
    log_str(" (undefined bits — not asserted)");
    log_nl();
}

static unsigned int bda_word(unsigned int off)
{
    unsigned int __far *p = (unsigned int __far *)MK_FP(0x0040, off);
    return *p;
}

static void test_port(unsigned int base)
{
    unsigned int i, v;
    static const unsigned char pat[4] = { 0xAA, 0x55, 0x00, 0xFF };
    char name[12];

    /* Direction OUT before touching the data latch: with the port turned
     * around, the data register reads what the (absent) peripheral drives,
     * not what we wrote.  SeaBIOS's detect_parport clears this same bit for
     * the same reason. */
    out_byte(base + R_CTRL, (unsigned char)(in_byte(base + R_CTRL) & 0xDF));

    /* --- data latch round-trip --- */
    for (i = 0; i < 4; i++) {
        out_byte(base + R_DAT, pat[i]);
        name[0] = 'd'; name[1] = 'a'; name[2] = 't'; name[3] = '.';
        name[4] = (char)('0' + i); name[5] = 0;
        chk(name, in_byte(base + R_DAT), pat[i]);
    }

    /* --- status with nothing plugged in ---
     * The five DEFINED bits are what every period driver reads to decide
     * whether the peripheral is ready, and with nothing attached they are the
     * port's own idle terminations:
     *   bit 7 nBUSY=1   the peripheral is not holding us off
     *   bit 6 nACK=1    no acknowledge pulse in flight
     *   bit 5 PE=0      no paper-out signal
     *   bit 4 SELECT=1  the (absent) device reads as selected
     *   bit 3 nERROR=1  no error
     * = 0xD8, which is the constant 86Box hardcodes for the no-device case
     * (device/lpt.c:801).  Bits 2..0 are undefined and reported by note().
     *
     * A port answering 0x00 in the defined bits would look jammed with a paper
     * fault to every driver of the era. */
    v = in_byte(base + R_STAT);
    note("stat.first", v);
    v = in_byte(base + R_STAT);
    note("stat.settled", v);
    chk("stat.idle", v & 0x00F8, 0x00D8);
    chk("stat.idle2", (unsigned int)(in_byte(base + R_STAT) & 0x00F8), 0x00D8); /* not read-to-clear */

    /* --- the status port is read-only --- */
    out_byte(base + R_STAT, 0x00);
    chk("stat.ro", (unsigned int)(in_byte(base + R_STAT) & 0x00F8), 0x00D8);

    /* ★EVERY STATUS ASSERTION IS ABOVE THIS LINE, and the order is deliberate:
     * from here on the test drives STROBE, and a strobe edge is where an
     * attached peripheral answers.  Our port has nothing attached, so the
     * status lines stay at their idle terminations — but Bochs's parallel port
     * has a virtual printer wired in permanently (iodev/parallel.cc
     * virtual_printer(), which drops nACK and raises BUSY on every strobe).
     * Comparing status after a strobe would therefore be comparing an empty
     * port against a port with a printer on it, and calling the difference a
     * device bug.  It is a CHASSIS difference — docs/oracle/UPSTREAM-DEFECTS.md §2.6. */

    /* --- control register read-back ---
     * Bits 4..0 are the real control lines and must read back as written.
     * Bit 5 is direction (absent on unidirectional SPP) and 7..6 are unused;
     * all three are undefined, so they are noted, not asserted. */
    out_byte(base + R_CTRL, 0x00);
    v = in_byte(base + R_CTRL);
    note("ctrl.zero.raw", v);
    chk("ctrl.zero", v & 0x001F, 0x0000);
    out_byte(base + R_CTRL, 0x0F);
    v = in_byte(base + R_CTRL);
    note("ctrl.low.raw", v);
    chk("ctrl.low", v & 0x001F, 0x000F);
    out_byte(base + R_CTRL, 0x1F);              /* + IRQ enable */
    v = in_byte(base + R_CTRL);
    note("ctrl.irqen.raw", v);
    chk("ctrl.irqen", v & 0x001F, 0x001F);
    out_byte(base + R_CTRL, 0x00);

    /* --- the data latch survives control writes --- */
    out_byte(base + R_DAT, 0x3C);
    out_byte(base + R_CTRL, 0x0C);
    chk("dat.persist", in_byte(base + R_DAT), 0x3C);

    out_byte(base + R_CTRL, 0x00);
}

int main(void)
{
    unsigned int lpt1, equip;

    log_str(TAG "begin");
    log_nl();

    lpt1  = bda_word(0x0008);
    equip = bda_word(0x0010);

    chk("bda.lpt1", lpt1, 0x0378);
    chk("bda.nlpt", (equip >> 14) & 0x03, 1);

    if (lpt1) {
        log_str(TAG "base=");
        log_hex16(lpt1);
        log_nl();
        test_port(lpt1);
    }

    log_str(TAG "end pass=");
    log_dec((unsigned int)g_pass);
    log_str(" fail=");
    log_dec((unsigned int)g_fail);
    log_nl();

    halt_guest();
    return 0;
}
