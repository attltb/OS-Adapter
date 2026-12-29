/*
 * tools/tests/device/comirq.c
 *
 * COM port (16550A) Layer-1 test — IRQ DELIVERY.  docs/device/DESIGN-SERIAL-LPT.md
 * §7 Q6, which this file closes for the UART half.
 *
 * ★WHY THIS IS POSSIBLE WITH NOTHING PLUGGED IN: loopback.  MCR bit 4 wires
 * the transmitter to the receiver inside the chip, so writing THR manufactures
 * a real received-data condition — and a condition is what an interrupt needs.
 * The LPT half of Q6 has no such trick (its interrupt source is nACK, driven
 * by a printer that does not exist), which is why only this half closes here.
 *
 * ★THE CHECK THAT MATTERS IS THE ONE THAT MUST *NOT* FIRE.  On a PC the UART's
 * INTRPT pin reaches the bus only through the MCR bit-3 (OUT2) tri-state
 * buffer.  A model that raised the PIC line whenever a condition existed would
 * pass "the interrupt arrives" and fail nothing else — every DOS comms driver
 * of the era sets OUT2 for exactly this reason, and a port that interrupts
 * without it would fire in machines that never armed a handler.  So the
 * sequence is: fire with OUT2, then the identical stimulus without OUT2 and
 * confirm SILENCE, then restore.  Same shape for the PIC mask.
 *
 * ★IIR IS READ INSIDE THE HANDLER, not after.  The identifier is what tells a
 * driver which condition it is servicing, and reading it after the fact reads
 * a register the handler already changed (RBR was read, the condition retired)
 * — two samples at two instants are not a comparison
 * (feedback_two_samples_at_different_instants_are_not_a_comparison).
 *
 * ISR + IVT plumbing follows tools/tests/device/ne2kext.c, including the
 * DS-is-zero rule for a Watcom __interrupt in a tiny .COM: the handler cannot
 * touch DGROUP globals, so everything it needs lives in BDA scratch.
 *
 * Build: 8 chars or fewer (`comirq`) — DOS 8.3, see the Makefile fixture rule.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[COMIRQ] "

#define R_RBR 0
#define R_THR 0
#define R_DLL 0
#define R_IER 1
#define R_DLM 1
#define R_IIR 2
#define R_FCR 2
#define R_LCR 3
#define R_MCR 4
#define R_LSR 5
#define R_MSR 6

#define MCR_DTR  0x01
#define MCR_RTS  0x02
#define MCR_OUT1 0x04
#define MCR_OUT2 0x08
#define MCR_LOOP 0x10

#define IER_RDA  0x01
#define IER_THRE 0x02
#define IER_MSR  0x08

#define PIC1_DATA 0x21
#define PIC1_CMD  0x20
#define PIC_OCW3_IRR 0x0A       /* next read of PIC1_CMD returns the IRR */
#define PIC_EOI   0x20

/* BDA scratch the ISR reads under DS=0.  Same neighbourhood ne2kext uses; the
 * offsets are disjoint from it and from the S1x scratch words. */
#define BDA_SEG        0x0040u
#define CNT_OFF        0x00FAu   /* 2 B — interrupts taken */
#define BASE_OFF       0x00FCu   /* 2 B — port base for the ISR */
#define IIRSEEN_OFF    0x00FEu   /* 2 B — IIR as read INSIDE the handler */

#define SPIN 20000U

static int g_pass = 0;
static int g_fail = 0;

static void chk(const char *what, unsigned int got, unsigned int want)
{
    int ok = (got == want);
    log_str(TAG); log_str(what);
    log_str(" got="); log_hex16(got);
    log_str(" want="); log_hex16(want);
    log_str(" "); log_pass(ok); log_nl();
    if (ok) g_pass++; else g_fail++;
}

/* Labelled check — the port prefix ("com1." / "com2.") is carried separately
 * so the two ports produce distinct, greppable lines. */
static void chkl(const char *pfx, const char *what,
                 unsigned int got, unsigned int want)
{
    int ok = (got == want);
    log_str(TAG); log_str(pfx); log_str(what);
    log_str(" got="); log_hex16(got);
    log_str(" want="); log_hex16(want);
    log_str(" "); log_pass(ok); log_nl();
    if (ok) g_pass++; else g_fail++;
}

static void note(const char *pfx, const char *what, unsigned int val)
{
    log_str(TAG); log_str(pfx); log_str(what);
    log_str("="); log_hex16(val); log_nl();
}

/* ---- BDA ------------------------------------------------------------ */

static unsigned int bda_word(unsigned int off)
{
    unsigned int __far *p = (unsigned int __far *)MK_FP(BDA_SEG, off);
    return *p;
}

/* ---- BDA scratch accessors ----------------------------------------- */

static unsigned int bda_get(unsigned int off)
{
    unsigned int __far *p = MK_FP(BDA_SEG, off);
    return *p;
}

static void bda_set(unsigned int off, unsigned int v)
{
    unsigned int __far *p = MK_FP(BDA_SEG, off);
    *p = v;
}

/* ---- IVT install / restore (ne2kext's wlink-relocation workaround) --- */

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

/* ---- the handler ----------------------------------------------------
 *
 * Reads IIR (the identifier), then DRAINS whatever raised the line, then EOIs.
 * ★Draining is not optional: this UART holds INTRPT asserted while the
 * condition stands (16450 and later are level, not pulse), so a handler that
 * only EOI'd would leave the request standing and the machine would live in
 * the ISR.  Every branch below clears its own condition.
 */
void __interrupt __far com_isr(void)
{
    unsigned int __far *cnt  = MK_FP(BDA_SEG, CNT_OFF);
    unsigned int __far *basep= MK_FP(BDA_SEG, BASE_OFF);
    unsigned int __far *seen = MK_FP(BDA_SEG, IIRSEEN_OFF);
    unsigned int base = *basep;
    unsigned char iir = in_byte(base + R_IIR);

    *seen = (unsigned int)iir;

    switch (iir & 0x0F) {
        case 0x06: (void)in_byte(base + R_LSR); break;   /* line status  */
        case 0x0C:                                        /* char timeout */
        case 0x04: (void)in_byte(base + R_RBR); break;   /* received data*/
        case 0x02: out_byte(base + R_IER, 0x00);  break; /* THRE — reading
                                                          * IIR retires it,
                                                          * but disarm too so
                                                          * the next THR write
                                                          * cannot re-raise
                                                          * inside the ISR */
        case 0x00: (void)in_byte(base + R_MSR); break;   /* modem status */
        default:   break;
    }

    out_byte(PIC1_CMD, PIC_EOI);
    (*cnt)++;
}

/* Bounded wait for the counter to move.  Returns the final count. */
static unsigned int wait_count(unsigned int before)
{
    unsigned int i;
    for (i = 0; i < SPIN; i++)
        if (bda_get(CNT_OFF) != before) break;
    return bda_get(CNT_OFF);
}

/* Silence has to be waited for too — the same bounded spin, so that "did not
 * fire" is measured over the same window "did fire" was measured in. */
static unsigned int wait_silence(void)
{
    unsigned int i;
    /* ★Reads a harmless port rather than spinning on nothing: an empty loop is
     * exactly the shape a compiler is allowed to delete, and a deleted wait
     * would report "it stayed silent" without ever having waited. */
    for (i = 0; i < SPIN; i++) (void)in_byte(PIC1_DATA);
    return bda_get(CNT_OFF);
}

/* Put the port into a quiet, known state: loopback armed, no interrupts
 * enabled, FIFOs off, receiver drained. */
static void quiesce(unsigned int base)
{
    out_byte(base + R_IER, 0x00);
    out_byte(base + R_FCR, 0x00);
    out_byte(base + R_MCR, MCR_LOOP);
    (void)in_byte(base + R_RBR);
    (void)in_byte(base + R_LSR);
    (void)in_byte(base + R_MSR);
    (void)in_byte(base + R_IIR);
}

static void test_port(const char *pfx, unsigned int base, unsigned char irq)
{
    unsigned char vec = (unsigned char)(0x08 + irq);
    unsigned long saved;
    unsigned char pic_save;
    unsigned int c0, c1;

    bda_set(BASE_OFF, base);
    bda_set(CNT_OFF, 0);
    bda_set(IIRSEEN_OFF, 0xFFFF);

    /* A divisor first — see comport.c's header on why zero is not neutral. */
    out_byte(base + R_LCR, 0x83);
    out_byte(base + R_DLL, 0x0C);
    out_byte(base + R_DLM, 0x00);
    out_byte(base + R_LCR, 0x03);

    quiesce(base);

    saved    = install_ivt_cs(vec, (unsigned int)com_isr);
    pic_save = in_byte(PIC1_DATA);
    out_byte(PIC1_DATA, (unsigned char)(pic_save & ~(1u << irq)));

    /* ---- 1. received data raises the line (loopback + OUT2) ---------- */
    out_byte(base + R_MCR, (unsigned char)(MCR_LOOP | MCR_OUT2));
    out_byte(base + R_IER, IER_RDA);
    c0 = bda_get(CNT_OFF);
    out_byte(base + R_THR, 0x5A);
    c1 = wait_count(c0);
    chkl(pfx, "rda.fired", c1 - c0, 1);
    /* The identifier a driver would branch on, sampled INSIDE the handler. */
    chkl(pfx, "rda.iir", bda_get(IIRSEEN_OFF) & 0x0F, 0x04);

    /* ---- 2. OUT2 cleared: same stimulus, no interrupt ---------------- */
    quiesce(base);
    out_byte(base + R_MCR, MCR_LOOP);              /* loopback, OUT2 OFF */
    out_byte(base + R_IER, IER_RDA);
    c0 = bda_get(CNT_OFF);
    out_byte(base + R_THR, 0x5B);
    c1 = wait_silence();
    chkl(pfx, "out2.gate", c1 - c0, 0);
    /* ...and the condition IS there: IIR shows it while the PIC saw nothing.
     * This half is what proves the gate is a GATE and not a missing
     * condition — without it a port that simply failed to notice the byte
     * would pass the line above. */
    chkl(pfx, "out2.iir", in_byte(base + R_IIR) & 0x0F, 0x04);

    /* ---- 3. the PIC mask, the other place it can be stopped ---------- */
    quiesce(base);
    out_byte(PIC1_DATA, (unsigned char)(pic_save | (1u << irq)));   /* masked */
    out_byte(base + R_MCR, (unsigned char)(MCR_LOOP | MCR_OUT2));
    out_byte(base + R_IER, IER_RDA);
    c0 = bda_get(CNT_OFF);
    out_byte(base + R_THR, 0x5C);
    c1 = wait_silence();
    chkl(pfx, "masked", c1 - c0, 0);

    /* Unmask with the request still standing.  The UART holds INTRPT while
     * the condition stands, so lifting the mask must deliver it — an edge-only
     * model would have lost it at the masked moment and stay silent here. */
    out_byte(PIC1_DATA, (unsigned char)(pic_save & ~(1u << irq)));
    c1 = wait_count(c0);
    chkl(pfx, "unmask.late", c1 - c0, 1);

    /* ---- 4. transmitter-empty raises it too -------------------------- */
    quiesce(base);
    out_byte(base + R_MCR, (unsigned char)(MCR_LOOP | MCR_OUT2));
    c0 = bda_get(CNT_OFF);
    out_byte(base + R_IER, IER_THRE);              /* THR is already empty */
    c1 = wait_count(c0);
    chkl(pfx, "thre.fired", c1 - c0, 1);
    chkl(pfx, "thre.iir", bda_get(IIRSEEN_OFF) & 0x0F, 0x02);

    /* ---- 5. modem status: loopback turns RTS into a CTS delta -------- */
    quiesce(base);
    out_byte(base + R_MCR, (unsigned char)(MCR_LOOP | MCR_OUT2));
    (void)in_byte(base + R_MSR);                   /* clear pending deltas */
    out_byte(base + R_IER, IER_MSR);
    c0 = bda_get(CNT_OFF);
    out_byte(base + R_MCR, (unsigned char)(MCR_LOOP | MCR_OUT2 | MCR_RTS));
    c1 = wait_count(c0);
    chkl(pfx, "msr.fired", c1 - c0, 1);
    chkl(pfx, "msr.iir", bda_get(IIRSEEN_OFF) & 0x0F, 0x00);

    /* ---- 6. the line is VISIBLE IN THE PIC's IRR --------------------
     *
     * ★This is the mechanism a period OS uses to work out WHICH irq a serial
     * port is on: mask the line so nothing is delivered, arm the UART, and
     * read the 8259's interrupt-request register to see which bit came up.
     * Win95 Setup's GetCOMIRQ does exactly that, and on our axis it logs
     * "failed to detect IRQ, use default 4" where the reference logs nothing
     * — so this check exists to say whether the mechanism itself works here,
     * independently of anything Windows does around it.
     *
     * Masked on purpose: an unmasked request is taken immediately and moves
     * from IRR to ISR, so the read would find the bit already gone. */
    quiesce(base);
    out_byte(PIC1_DATA, (unsigned char)(pic_save | (1u << irq)));
    out_byte(base + R_MCR, (unsigned char)(MCR_LOOP | MCR_OUT2));
    out_byte(base + R_IER, IER_THRE);           /* THR empty -> request */
    out_byte(PIC1_CMD, PIC_OCW3_IRR);
    chkl(pfx, "irr.set", (unsigned int)((in_byte(PIC1_CMD) >> irq) & 1), 1);

    out_byte(base + R_IER, 0x00);               /* condition retired */
    out_byte(PIC1_CMD, PIC_OCW3_IRR);
    chkl(pfx, "irr.clear", (unsigned int)((in_byte(PIC1_CMD) >> irq) & 1), 0);
    out_byte(PIC1_DATA, (unsigned char)(pic_save & ~(1u << irq)));

    /* ---- restore ----------------------------------------------------- */
    quiesce(base);
    out_byte(base + R_MCR, 0x00);
    out_byte(PIC1_DATA, pic_save);
    restore_ivt(vec, saved);

    note(pfx, "interrupts.total", bda_get(CNT_OFF));
}

int main(void)
{
    unsigned int com1, com2;

    log_str(TAG "begin");
    log_nl();

    com1 = bda_word(0x0000);
    com2 = bda_word(0x0002);
    chk("bda.com1", com1, 0x03F8);
    chk("bda.com2", com2, 0x02F8);

    /* IRQ4 and IRQ3 are the chassis's assignment for the two ports; they are
     * not discoverable from the port itself (the BDA holds addresses only), so
     * a wrong routing shows up as a test that never fires rather than as a
     * wrong number.  That is the right failure: the guest has no other way to
     * learn it either. */
    if (com1) test_port("com1.", com1, 4);
    if (com2) test_port("com2.", com2, 3);

    log_str(TAG "end pass=");
    log_dec((unsigned int)g_pass);
    log_str(" fail=");
    log_dec((unsigned int)g_fail);
    log_nl();

    halt_guest();
    return 0;
}
