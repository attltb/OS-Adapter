/*
 * tools/tests/device/comport.c
 *
 * COM port (16550A) Layer-0 contract test — docs/device/DESIGN-SERIAL-LPT.md §3.
 *
 * ★THE POINT: every check below runs against a port with NOTHING PLUGGED IN.
 * That is not a reduced test, it is the state the port ships in, and it is the
 * state every period guest detects a serial port from.  Loopback (MCR bit 4)
 * is what makes it possible — it wires the transmitter to the receiver inside
 * the chip, so the data path, the FIFO, the IIR priority encoder and the modem
 * status lines can all be exercised with no second party on the wire.
 *
 * ★POLLING, NOT ASSUMING.  Our port transmits instantaneously; 86Box clocks
 * bytes out on a timer derived from the divisor latch.  Both are defensible
 * (see com.c's header), but it means "write THR then read LSR" answers at
 * different instants on the two axes.  So every wait is a BOUNDED SPIN on the
 * condition itself, and only the resolved value is logged — the outcome is
 * comparable line-by-line while the timing is allowed to differ.  A test that
 * read the register once would report our axis passing and the oracle failing,
 * and the difference would be the harness, not the device.
 *
 * ★A DIVISOR IS PROGRAMMED FIRST, and it is not cosmetic: 86Box treats a zero
 * divisor as 65536, which is ~0.57 s per BIT.  Leaving it at reset would make
 * the oracle appear to hang.
 *
 * Build: 8 chars or fewer (`comport`) — DOS 8.3, see Makefile's fixture rule.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[COMPORT] "

/* Register offsets from the port base. */
#define R_RBR 0   /* read */
#define R_THR 0   /* write */
#define R_DLL 0   /* DLAB=1 */
#define R_IER 1
#define R_DLM 1   /* DLAB=1 */
#define R_IIR 2   /* read */
#define R_FCR 2   /* write */
#define R_LCR 3
#define R_MCR 4
#define R_LSR 5
#define R_MSR 6
#define R_SCR 7

#define MCR_DTR  0x01
#define MCR_RTS  0x02
#define MCR_OUT1 0x04
#define MCR_OUT2 0x08
#define MCR_LOOP 0x10

#define SPIN 20000U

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

/* ---- bounded waits -------------------------------------------------- */

/* Wait for received data.  Returns the LSR VALUE that first showed it, not a
 * boolean.
 *
 * ★It has to return the value, because reading LSR is destructive: bits 1..4
 * (overrun / parity / framing / break) are cleared BY the read, on real
 * hardware and on both emulated axes.  A helper that polled LSR and then let
 * the caller read LSR again would hand the caller a register whose error bits
 * it had already consumed — which is exactly how the first version of this
 * file reported a missing overrun bit against a port that had set it. */
static unsigned int wait_dr(unsigned int base)
{
    unsigned int i, v;
    for (i = 0; i < SPIN; i++) {
        v = in_byte(base + R_LSR);
        if (v & 0x01)
            return v;
    }
    return 0;
}

/* Wait until the FIFO holds at least n bytes. */
static int wait_count(unsigned int base, unsigned int n)
{
    unsigned int i, seen;
    /* No count register exists on a 16550, so the only portable way to know
     * "n bytes have landed" is that the interrupt the FIFO would raise for
     * them has resolved.  Callers set IER so that shows up in IIR. */
    (void)n;
    for (i = 0; i < SPIN; i++) {
        seen = in_byte(base + R_IIR) & 0x0F;
        if (seen != 0x01)
            return (int)seen;
    }
    return 0;
}

/* Wait for the transmitter to go idle (THR and shift register both empty). */
static int wait_txidle(unsigned int base)
{
    unsigned int i;
    for (i = 0; i < SPIN; i++)
        if ((in_byte(base + R_LSR) & 0x60) == 0x60)
            return 1;
    return 0;
}

/* ---- BDA ------------------------------------------------------------ */

static unsigned int bda_word(unsigned int off)
{
    unsigned int __far *p = (unsigned int __far *)MK_FP(0x0040, off);
    return *p;
}

/* ---- the suite ------------------------------------------------------ */

static void set_divisor(unsigned int base, unsigned int div)
{
    out_byte(base + R_LCR, 0x80);               /* DLAB */
    out_byte(base + R_DLL, (unsigned char)(div & 0xFF));
    out_byte(base + R_DLM, (unsigned char)(div >> 8));
    out_byte(base + R_LCR, 0x03);               /* 8N1, DLAB off */
}

static void test_port(int n, unsigned int base)
{
    unsigned int v, i;
    unsigned char rx[8];

    log_str(TAG "port=");
    log_dec((unsigned int)n);
    log_str(" base=");
    log_hex16(base);
    log_nl();

    /* --- scratch register: the simplest proof the block decodes at all --- */
    out_byte(base + R_SCR, 0xA5);
    chk("scr.a5", in_byte(base + R_SCR), 0xA5);
    out_byte(base + R_SCR, 0x5A);
    chk("scr.5a", in_byte(base + R_SCR), 0x5A);

    /* --- divisor latch round-trip behind DLAB --- */
    set_divisor(base, 0x0001);
    out_byte(base + R_LCR, 0x80);
    chk("dll", in_byte(base + R_DLL), 0x01);
    chk("dlm", in_byte(base + R_DLM), 0x00);
    out_byte(base + R_LCR, 0x03);
    /* With DLAB clear the same two addresses are RBR/IER again. */
    chk("lcr", in_byte(base + R_LCR), 0x03);

    /* --- SeaBIOS's own detection, replayed ---
     * third_party/seabios/src/serial.c detect_serial.  IIR must be DERIVED
     * (THRE pending because IER bit 1 is set and the transmitter is empty),
     * which a port that merely stores a value cannot fake. */
    out_byte(base + R_IER, 0x02);
    chk("det.ier", in_byte(base + R_IER), 0x02);
    chk("det.iir", (unsigned int)(in_byte(base + R_IIR) & 0x3F), 0x02);
    out_byte(base + R_IER, 0x00);

    /* --- IER is four bits wide --- */
    out_byte(base + R_IER, 0xFF);
    chk("ier.mask", in_byte(base + R_IER), 0x0F);
    out_byte(base + R_IER, 0x00);

    /* --- loopback: modem control out -> modem status in ---
     * RTS->CTS, DTR->DSR, OUT1->RI, OUT2->DCD.  The low nibble is the delta
     * ("changed since last read") and is cleared BY the read, so each level
     * is checked twice: once with its delta, once without. */
    out_byte(base + R_MCR, MCR_LOOP);
    (void)in_byte(base + R_MSR);                /* clear whatever deltas stand */

    out_byte(base + R_MCR, MCR_LOOP | MCR_DTR | MCR_RTS);
    chk("lb.msr.dtr_rts", in_byte(base + R_MSR), 0x33);   /* DSR+CTS, both changed */
    chk("lb.msr.settle",  in_byte(base + R_MSR), 0x30);

    out_byte(base + R_MCR, MCR_LOOP | MCR_OUT1 | MCR_OUT2);
    /* DCD and RI rise, CTS and DSR fall.  RI's delta is a TRAILING-edge
     * detector, so it does NOT latch on this rise — that asymmetry is real
     * 8250 behaviour and a common place to get it wrong. */
    chk("lb.msr.out12", in_byte(base + R_MSR), 0xCB);
    chk("lb.msr.settle2", in_byte(base + R_MSR), 0xC0);

    out_byte(base + R_MCR, MCR_LOOP);
    /* Now RI falls, so its delta DOES latch. */
    chk("lb.msr.drop", in_byte(base + R_MSR), 0x0C);
    chk("lb.msr.settle3", in_byte(base + R_MSR), 0x00);

    /* --- loopback data path, no FIFO --- */
    out_byte(base + R_FCR, 0x00);
    out_byte(base + R_MCR, MCR_LOOP);
    out_byte(base + R_THR, 0x5A);
    chk("lb.dr", (unsigned int)(wait_dr(base) & 0x01), 0x01);
    chk("lb.rx", in_byte(base + R_RBR), 0x5A);
    chk("lb.dr.cleared", (unsigned int)(in_byte(base + R_LSR) & 0x01), 0x00);

    /* --- overrun: a second byte lands on top of one never read ---
     * The verdict is taken from the SAME read that observes the arrival; see
     * wait_dr for why a second read would be too late. */
    out_byte(base + R_THR, 0x11);
    (void)wait_dr(base);
    out_byte(base + R_THR, 0x22);
    v = wait_dr(base);
    chk("lb.overrun", (unsigned int)(v & 0x02), 0x02);
    chk("lb.overrun.cleared", (unsigned int)(in_byte(base + R_LSR) & 0x02), 0x00);
    (void)in_byte(base + R_RBR);

    /* --- FIFO mode, trigger level 1 --- */
    out_byte(base + R_FCR, 0x07);               /* enable + clear rx + clear tx */
    chk("fifo.iir.top", (unsigned int)(in_byte(base + R_IIR) & 0xC0), 0xC0);
    out_byte(base + R_IER, 0x01);               /* receive interrupts on */
    for (i = 0; i < 4; i++)
        out_byte(base + R_THR, (unsigned char)(0x40 + i));
    chk("fifo.iir.rda", (unsigned int)wait_count(base, 4), 0x04);
    for (i = 0; i < 4; i++)
        rx[i] = in_byte(base + R_RBR);
    chk("fifo.rx0", rx[0], 0x40);
    chk("fifo.rx1", rx[1], 0x41);
    chk("fifo.rx2", rx[2], 0x42);
    chk("fifo.rx3", rx[3], 0x43);
    chk("fifo.drained", (unsigned int)(in_byte(base + R_LSR) & 0x01), 0x00);

    /* --- FIFO below the trigger level: the character timeout is the only
     * thing that tells an interrupt-driven driver the bytes are there --- */
    out_byte(base + R_FCR, 0x87);               /* enable + clear rx, trigger 8 */
    out_byte(base + R_THR, 0x77);
    chk("fifo.iir.cti", (unsigned int)wait_count(base, 1), 0x0C);
    chk("fifo.cti.rx", in_byte(base + R_RBR), 0x77);

    /* --- IIR priority: received data outranks transmitter-empty --- */
    out_byte(base + R_FCR, 0x07);
    out_byte(base + R_IER, 0x03);               /* RDA + THRE both enabled */
    out_byte(base + R_THR, 0x99);
    chk("prio.iir", (unsigned int)wait_count(base, 1), 0x04);
    (void)in_byte(base + R_RBR);
    /* With the receiver drained, THRE is what is left. */
    chk("prio.thre", (unsigned int)(in_byte(base + R_IIR) & 0x0F), 0x02);

    /* --- back to a quiet port --- */
    out_byte(base + R_IER, 0x00);
    out_byte(base + R_FCR, 0x00);
    out_byte(base + R_MCR, 0x00);
    chk("tx.idle", (unsigned int)wait_txidle(base), 1);
}

int main(void)
{
    unsigned int com1, com2, equip;

    log_str(TAG "begin");
    log_nl();

    com1  = bda_word(0x0000);
    com2  = bda_word(0x0002);
    equip = bda_word(0x0010);

    /* The BIOS wrote these by probing the ports.  They are the closest thing
     * to an absolute verdict this test has: no oracle is consulted, the guest
     * simply reports what its own firmware concluded about our hardware. */
    chk("bda.com1", com1, 0x03F8);
    chk("bda.com2", com2, 0x02F8);
    chk("bda.ncom", (equip >> 9) & 0x07, 2);

    if (com1) test_port(1, com1);
    if (com2) test_port(2, com2);

    log_str(TAG "end pass=");
    log_dec((unsigned int)g_pass);
    log_str(" fail=");
    log_dec((unsigned int)g_fail);
    log_nl();

    halt_guest();
    return 0;
}
