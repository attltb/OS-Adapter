/*
 * tools/tests/device/mpu401t.c
 *
 * MPU-401 (UART mode) verifier — the MIDI block on the Sound Blaster 16.
 *
 * ★DETECTION IS AN ACTION, NOT A READ.  There is no ID register here: a
 * driver finds this chip by RESETTING it and looking for the 0xFE ACK that
 * turns up in the receive queue.  A dead port cannot fake that — the
 * unclaimed-port sink answers 0xFF, which decodes as "no data available"
 * because the status bits are ACTIVE-LOW.  So every phase below is a
 * request-and-observe, the same shape the COM/LPT layer needed
 * (feedback_detection_asks_the_device_to_act).
 *
 * ★WHAT MAKES THIS CARD DIFFERENT FROM A REAL MPU-401 is what it REFUSES.
 * The SB16's block is UART-only: of the ~60 commands an intelligent
 * MPU-401 answers, it recognises exactly two — 0x3F (enter UART mode) and
 * 0xFF (reset) — and swallows the rest without an ACK.  Phase C is that
 * negative check, and it is the phase that would fail if someone ever
 * "helpfully" wired in the intelligent-mode command set.
 *
 * ★EVERY COMMAND IS SPACED BY A TIMER TICK.  A reset latches a busy window
 * (~0.9 ms) during which a further command is DEFERRED and replayed when
 * the window closes — so two commands issued back-to-back produce a third,
 * delayed event that would land in the middle of whatever is measured
 * next.  Spacing on the BDA tick counter (55 ms) makes the sequence
 * deterministic on every axis instead of depending on how fast the axis
 * executes (feedback_fix_one_coordinate_before_bisecting: the coordinate
 * here is the tick, not an instruction count).
 *
 * Axis notes — expected, not defects:
 *   - Status bits 0-5.  86Box (and we) read them high, which is what an
 *     undriven ISA data line does; Bochs's independent implementation
 *     reads them 0.  The checks below mask to bits 6-7 and the raw byte is
 *     logged separately.
 *   - Mixer 0x84 bit 0 = "no gameport".  Both we and the oracle answer 1
 *     (86Box's SB16 gameport config defaults to disabled), but the checks
 *     mask to bits 2-1 anyway — the bit belongs to a device this test is
 *     not about, and it will move the day one of the axes grows a joystick
 *     port.  The raw byte is logged next to every masked check.
 *
 * ISR + IVT plumbing follows tools/tests/device/comirq.c (DS-is-zero rule
 * for a Watcom __interrupt in a tiny .COM — the handler cannot touch
 * DGROUP globals, so everything it needs lives in BDA scratch).
 *
 * Build: 8 chars or fewer (`mpu401t`) — DOS 8.3, see the Makefile rule.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[MPU401] "

/* ---- the chip ------------------------------------------------------- */
#define MPU_BASE  0x0330u
#define MPU_ALT   0x0300u
#define MPU_DATA(b)   (b)          /* R: receive queue   W: MIDI out */
#define MPU_STAT(b)   ((b) + 1)    /* R: status                      */
#define MPU_CMD(b)    ((b) + 1)    /* W: command                     */

#define ST_OUT_NOT_READY 0x40      /* active-low: set = cannot accept */
#define ST_IN_NOT_READY  0x80      /* active-low: set = nothing to read */

#define CMD_UART  0x3F
#define CMD_RESET 0xFF
/* A command a REAL (intelligent) MPU-401 acknowledges and this card must
 * not: "internal clock", one of the sequencer-mode settings. */
#define CMD_INTELLIGENT_ONLY 0x80
#define MSG_ACK   0xFE

/* ---- the card it lives on ------------------------------------------- */
#define SB_MIX_IDX   0x0224u
#define SB_MIX_DATA  0x0225u
#define MIX_IRQ_STAT 0x82          /* bit 2 = MPU-401 request latched */
#define MIX_IRQ_MASK 0x83          /* bit 2 = MPU-401 may drive the line */
#define MIX_MPU_CTRL 0x84          /* bits 2-1 = window placement */
#define SB_IRQ       5

#define PIC1_DATA 0x21
#define PIC1_CMD  0x20
#define PIC_EOI   0x20

/* BDA scratch the ISR reads under DS=0.  Disjoint from comirq.c's words. */
#define BDA_SEG     0x0040u
#define TICK_OFF    0x006Cu   /* 4 B — BIOS 18.2 Hz tick counter (read-only) */
#define CNT_OFF     0x00F0u   /* 2 B — interrupts taken */
#define ST82_OFF    0x00F2u   /* 2 B — mixer 0x82 as read INSIDE the handler */
#define DATA_OFF    0x00F4u   /* 2 B — data byte drained INSIDE the handler */

#define SPIN 30000U

/* Where the report lands on the guest disk.  ★The 86Box axis has no debug
 * console — OUT 0xE9 goes to a dead port there — so a test whose only
 * output is the E9 stream is a test that cannot be compared against the
 * primary oracle at all.  The same lines therefore also go to a FILE,
 * which every axis's disk backend preserves and which
 * tools/read-guest-report.sh pulls back out (see vga_rep.h). */
#define REPORT_PATH "MPUREP.TXT"

/* DOS 41h.  ★The report is DELETED at entry and written at exit, so its
 * mere presence means "this run finished" — nothing else can produce it.
 * That is not tidiness: build/installed-<t>.img is the image the 86Box axis
 * is BUILT FROM, so a report left behind by our own run is copied into the
 * oracle's disk before the oracle has executed a single instruction, and
 * reading it back looks exactly like a successful oracle measurement.  It
 * did, once — 36/36 "from 86Box", 15 seconds after launch, our own bytes.
 * A gate at production time is the fix
 * (feedback_dont_close_a_symptom_you_could_not_reproduce). */
extern void dos_unlink(const char __near *name);
#pragma aux dos_unlink = "mov ah, 41h" "int 21h" parm [dx] modify [ax];

static char g_rep[3072];
static unsigned int g_replen = 0;

static int g_pass = 0;
static int g_fail = 0;

static void rep_ch(char c)
{
    if (g_replen < sizeof(g_rep) - 1) g_rep[g_replen++] = c;
}

static void rep_str(const char *s)
{
    while (*s) rep_ch(*s++);
}

static void rep_hex16(unsigned int v)
{
    const char *d = "0123456789abcdef";
    rep_ch(d[(v >> 12) & 0xF]); rep_ch(d[(v >> 8) & 0xF]);
    rep_ch(d[(v >>  4) & 0xF]); rep_ch(d[v & 0xF]);
}

static void rep_dec(unsigned int v)
{
    char tmp[6];
    int n = 0;
    if (!v) { rep_ch('0'); return; }
    while (v && n < 5) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n--) rep_ch(tmp[n]);
}

static void chk(const char *what, unsigned int got, unsigned int want)
{
    int ok = (got == want);
    log_str(TAG); log_str(what);
    log_str(" got="); log_hex16(got);
    log_str(" want="); log_hex16(want);
    log_str(" "); log_pass(ok); log_nl();

    rep_str(what);
    rep_str(" got="); rep_hex16(got);
    rep_str(" want="); rep_hex16(want);
    rep_str(ok ? " PASS\r\n" : " FAIL\r\n");

    if (ok) g_pass++; else g_fail++;
}

static void note(const char *what, unsigned int val)
{
    log_str(TAG); log_str(what);
    log_str("="); log_hex16(val); log_nl();

    rep_str(what); rep_ch('='); rep_hex16(val); rep_str("\r\n");
}

/* ---- BDA ------------------------------------------------------------ */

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

/*
 * Wait n BIOS timer ticks (55 ms each).  ★The wait is on a clock the guest
 * shares with every axis, not on a spin count: the same loop count is a
 * different amount of time on a 486-paced oracle and on a natively-executed
 * one, and what has to elapse here is a device deadline measured in
 * microseconds (feedback_reference_timings_assume_the_reference_clock).
 */
static void wait_ticks(unsigned int n)
{
    while (n--) {
        unsigned int t0 = bda_get(TICK_OFF);
        unsigned long guard = 0;
        /* Bounded: if IRQ0 is not running this must not hang the run.  The
         * bound must not end a wait a live tick would end: 60000 reads of 21h
         * outlasted a tick only while each read cost an ISA bus cycle (1.3 µs);
         * at zero PIC bus time (§pic-nopace) it ended every wait early — as in
         * midisyn.c (ed124dbb).  4M reads: tens to hundreds of ms today. */
        while (bda_get(TICK_OFF) == t0 && ++guard < 4000000UL)
            (void)in_byte(PIC1_DATA);
    }
}

/* ---- mixer ---------------------------------------------------------- */

static unsigned char mix_read(unsigned char idx)
{
    out_byte(SB_MIX_IDX, idx);
    return in_byte(SB_MIX_DATA);
}

static void mix_write(unsigned char idx, unsigned char val)
{
    out_byte(SB_MIX_IDX, idx);
    out_byte(SB_MIX_DATA, val);
}

/* ---- chip helpers --------------------------------------------------- */

static unsigned char mpu_status(unsigned int base)
{
    return in_byte(MPU_STAT(base));
}

/* Drain everything the queue holds, bounded.  Returns how many bytes came
 * out; the LAST one is left in *last (0xFFFF if none). */
static unsigned int mpu_drain(unsigned int base, unsigned int *last)
{
    unsigned int n = 0;
    *last = 0xFFFF;
    while (!(mpu_status(base) & ST_IN_NOT_READY) && n < 64) {
        *last = in_byte(MPU_DATA(base));
        n++;
    }
    return n;
}

/*
 * Put the chip in the known NON-UART state, queue empty, with the reset
 * busy window closed.  ★A reset issued FROM UART mode does not ACK, one
 * from any other state does — so this cannot be written as "reset once and
 * assume": it resets, drains whatever that produced, and waits.
 */
static void mpu_quiesce(unsigned int base)
{
    unsigned int last;
    out_byte(MPU_CMD(base), CMD_RESET);
    wait_ticks(2);
    (void)mpu_drain(base, &last);
}

/* ================================================================== */
/* ISR                                                                 */
/* ================================================================== */

/*
 * ★The handler samples mixer 0x82 BEFORE draining the queue.  Read after
 * the fact it would report a register the handler itself had already
 * cleared — two samples at two instants are not a comparison
 * (feedback_two_samples_at_different_instants_are_not_a_comparison).
 *
 * Draining is also what retires the request: the MPU holds its line while
 * the queue is non-empty, so a handler that only EOI'd would be re-entered
 * forever.
 */
void __interrupt __far mpu_isr(void)
{
    unsigned int __far *cnt  = MK_FP(BDA_SEG, CNT_OFF);
    unsigned int __far *st82 = MK_FP(BDA_SEG, ST82_OFF);
    unsigned int __far *dat  = MK_FP(BDA_SEG, DATA_OFF);

    out_byte(SB_MIX_IDX, MIX_IRQ_STAT);
    *st82 = (unsigned int)in_byte(SB_MIX_DATA);

    *dat = (unsigned int)in_byte(MPU_DATA(MPU_BASE));

    out_byte(PIC1_CMD, PIC_EOI);
    (*cnt)++;
}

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

/* Bounded wait for the ISR counter to move; returns the final count. */
static unsigned int wait_count(unsigned int before)
{
    unsigned int i;
    for (i = 0; i < SPIN; i++)
        if (bda_get(CNT_OFF) != before) break;
    return bda_get(CNT_OFF);
}

/* Silence measured over the same window "it fired" was measured in. */
static unsigned int wait_silence(void)
{
    unsigned int i;
    for (i = 0; i < SPIN; i++) (void)in_byte(PIC1_DATA);
    return bda_get(CNT_OFF);
}

/* ================================================================== */
/* Phases                                                              */
/* ================================================================== */

/* A — the chip is there, and it answers a reset with an ACK. */
static void phase_presence(void)
{
    unsigned int last;
    unsigned char st;

    note("entry.status", mpu_status(MPU_BASE));

    /* Known state first: whatever the BIOS/DOS left behind is not a
     * power-on assumption we are entitled to make
     * (feedback_read_the_chip_dont_assume_power_on). */
    mpu_quiesce(MPU_BASE);

    st = mpu_status(MPU_BASE);
    chk("idle.in_not_ready", st & ST_IN_NOT_READY, ST_IN_NOT_READY);
    chk("idle.out_ready",    st & ST_OUT_NOT_READY, 0);
    note("idle.status.raw", st);

    /* Reset from the non-UART state ACKs. */
    out_byte(MPU_CMD(MPU_BASE), CMD_RESET);
    st = mpu_status(MPU_BASE);
    chk("reset.in_ready", st & ST_IN_NOT_READY, 0);
    chk("reset.ack", in_byte(MPU_DATA(MPU_BASE)), MSG_ACK);
    chk("reset.drained", mpu_status(MPU_BASE) & ST_IN_NOT_READY, ST_IN_NOT_READY);
    wait_ticks(2);
    /* Nothing else turns up once the busy window closes: a lone reset
     * defers no command, so there is no replay. */
    chk("reset.no_replay", mpu_drain(MPU_BASE, &last), 0);
}

/* B — UART mode entry ACKs; a reset FROM UART mode does not. */
static void phase_uart(void)
{
    unsigned int last;
    unsigned char st;

    out_byte(MPU_CMD(MPU_BASE), CMD_UART);
    st = mpu_status(MPU_BASE);
    chk("uart.in_ready", st & ST_IN_NOT_READY, 0);
    chk("uart.ack", in_byte(MPU_DATA(MPU_BASE)), MSG_ACK);
    wait_ticks(2);

    /* ★The asymmetry every detection routine has to cope with, which is
     * why they send the reset twice. */
    out_byte(MPU_CMD(MPU_BASE), CMD_RESET);
    chk("reset_from_uart.no_ack",
        mpu_status(MPU_BASE) & ST_IN_NOT_READY, ST_IN_NOT_READY);
    wait_ticks(2);
    chk("reset_from_uart.still_silent", mpu_drain(MPU_BASE, &last), 0);
}

/* C — UART-only card: an intelligent-mode command is swallowed, not ACKed.
 * Runs in the NON-UART state, where a real MPU-401 would answer. */
static void phase_uart_only(void)
{
    unsigned int last;

    mpu_quiesce(MPU_BASE);
    out_byte(MPU_CMD(MPU_BASE), CMD_INTELLIGENT_ONLY);
    wait_ticks(2);
    chk("uart_only.no_ack", mpu_drain(MPU_BASE, &last), 0);
    chk("uart_only.status",
        mpu_status(MPU_BASE) & ST_IN_NOT_READY, ST_IN_NOT_READY);
}

/* D — the data port's idle content is the ACK byte, not 0xFF and not the
 * last byte read.  A driver that skips the status check sees this. */
static void phase_idle_read(void)
{
    mpu_quiesce(MPU_BASE);
    chk("idle_read.byte", in_byte(MPU_DATA(MPU_BASE)), MSG_ACK);
    chk("idle_read.twice", in_byte(MPU_DATA(MPU_BASE)), MSG_ACK);
}

/* E — a MIDI stream is accepted and changes nothing observable. */
static void phase_midi_out(void)
{
    unsigned int last;

    mpu_quiesce(MPU_BASE);
    out_byte(MPU_CMD(MPU_BASE), CMD_UART);
    wait_ticks(2);
    (void)mpu_drain(MPU_BASE, &last);

    out_byte(MPU_DATA(MPU_BASE), 0x90);   /* note on, channel 1 */
    out_byte(MPU_DATA(MPU_BASE), 0x40);   /* key 64 */
    out_byte(MPU_DATA(MPU_BASE), 0x7F);   /* velocity */
    out_byte(MPU_DATA(MPU_BASE), 0x80);   /* note off */
    out_byte(MPU_DATA(MPU_BASE), 0x40);
    out_byte(MPU_DATA(MPU_BASE), 0x00);

    chk("midi.no_queue", mpu_drain(MPU_BASE, &last), 0);
    chk("midi.out_ready", mpu_status(MPU_BASE) & ST_OUT_NOT_READY, 0);

    mpu_quiesce(MPU_BASE);
}

/*
 * F — mixer 0x84 moves the window, and the OLD address goes dead.
 *
 * ★The negative half is the point.  A model that registered the new
 * address without releasing the old one passes "it answers at 0x300" and
 * is still wrong — nothing reachable from inside the guest would say so
 * except asking whether 0x330 still decodes.
 */
static void phase_relocate(void)
{
    unsigned char m;

    m = mix_read(MIX_MPU_CTRL);
    note("mix84.default.raw", m);
    chk("mix84.default", m & 0x06, 0x00);           /* 330h */

    mix_write(MIX_MPU_CTRL, 0x04);                   /* -> 300h */
    note("mix84.alt.raw", mix_read(MIX_MPU_CTRL));
    chk("mix84.alt", mix_read(MIX_MPU_CTRL) & 0x06, 0x04);
    chk("alt.alive", mpu_status(MPU_ALT) & ST_IN_NOT_READY, ST_IN_NOT_READY);
    chk("alt.status.decodes", mpu_status(MPU_ALT) != 0xFF, 1);
    chk("alt.old_dead", mpu_status(MPU_BASE), 0xFF);

    mix_write(MIX_MPU_CTRL, 0x02);                   /* -> disabled */
    note("mix84.off.raw", mix_read(MIX_MPU_CTRL));
    chk("mix84.off", mix_read(MIX_MPU_CTRL) & 0x06, 0x02);
    chk("off.330_dead", mpu_status(MPU_BASE), 0xFF);
    chk("off.300_dead", mpu_status(MPU_ALT),  0xFF);

    mix_write(MIX_MPU_CTRL, 0x00);                   /* -> 330h again */
    chk("mix84.restored", mix_read(MIX_MPU_CTRL) & 0x06, 0x00);
    chk("restored.alive",
        mpu_status(MPU_BASE) & ST_IN_NOT_READY, ST_IN_NOT_READY);
    chk("restored.300_dead", mpu_status(MPU_ALT), 0xFF);
}

/*
 * G — the ACK reaches the 8259 through the SB16's IRQ, and the mixer's
 * mask register gates it.
 *
 * ★The MPU has no IRQ of its own on this card: it is a block on the SB16
 * and borrows the card's line, latching its request in mixer 0x82 bit 2.
 * So "an interrupt arrived" is only half the claim — the other half is
 * that the card, not something else, is what raised it, which the 0x82
 * sample inside the handler establishes.
 */
static void phase_irq(void)
{
    unsigned char vec = (unsigned char)(0x08 + SB_IRQ);
    unsigned long saved;
    unsigned char pic_save, mask_save;
    unsigned int c0, c1;

    mpu_quiesce(MPU_BASE);

    bda_set(CNT_OFF, 0);
    /* ★Sentinels are chosen so that "the handler never ran" FAILS the check
     * that follows.  0xFFFF was wrong for the 0x82 slot: the check masks to
     * bit 2 and an all-ones sentinel has it set, so the negative control
     * (no MPU at all, ISR never entered) reported irq.mix82_bit2 as a PASS.
     * 0 cannot be mistaken for "the card asked for this interrupt"
     * (feedback_zero_is_never_a_which_axis_sentinel, read the other way
     * round: pick the sentinel the check must reject).  DATA keeps 0xFFFF,
     * which no 8-bit port read can produce. */
    bda_set(ST82_OFF, 0x0000);
    bda_set(DATA_OFF, 0xFFFF);

    mask_save = mix_read(MIX_IRQ_MASK);
    note("irq.mask.entry", mask_save);
    mix_write(MIX_IRQ_MASK, (unsigned char)(mask_save | 0x04));

    saved    = install_ivt_cs(vec, (unsigned int)mpu_isr);
    pic_save = in_byte(PIC1_DATA);
    out_byte(PIC1_DATA, (unsigned char)(pic_save & ~(1u << SB_IRQ)));

    /* ---- 1. the reset ACK raises IRQ5 ------------------------------- */
    c0 = bda_get(CNT_OFF);
    out_byte(MPU_CMD(MPU_BASE), CMD_RESET);
    c1 = wait_count(c0);
    chk("irq.fired", c1 - c0, 1);
    chk("irq.mix82_bit2", bda_get(ST82_OFF) & 0x04, 0x04);
    chk("irq.byte", bda_get(DATA_OFF), MSG_ACK);
    /* Draining inside the handler retired the request. */
    chk("irq.retired", mix_read(MIX_IRQ_STAT) & 0x04, 0x00);
    wait_ticks(2);

    /* ---- 2. masked in the mixer: latched, but no interrupt ---------- */
    mix_write(MIX_IRQ_MASK, (unsigned char)(mask_save & ~0x04));
    c0 = bda_get(CNT_OFF);
    out_byte(MPU_CMD(MPU_BASE), CMD_RESET);
    c1 = wait_silence();
    chk("irq.masked.silent", c1 - c0, 0);
    /* ...and the ACK really is sitting there — the mask is a GATE, not a
     * missing event.  Without this half a chip that simply failed to queue
     * anything would pass the line above. */
    chk("irq.masked.latched", mix_read(MIX_IRQ_STAT) & 0x04, 0x04);
    chk("irq.masked.readable",
        mpu_status(MPU_BASE) & ST_IN_NOT_READY, 0);
    chk("irq.masked.byte", in_byte(MPU_DATA(MPU_BASE)), MSG_ACK);
    chk("irq.masked.cleared", mix_read(MIX_IRQ_STAT) & 0x04, 0x00);
    wait_ticks(2);

    /* ---- restore ---------------------------------------------------- */
    mix_write(MIX_IRQ_MASK, mask_save);
    out_byte(PIC1_DATA, pic_save);
    restore_ivt(vec, saved);
    mpu_quiesce(MPU_BASE);

    note("irq.total", bda_get(CNT_OFF));
}

/*
 * H — leave the chip in a state a snapshot can be ASKED about.
 *
 * ★A restore check needs MOVING STATE.  Every earlier phase tidies up
 * after itself, so a snapshot taken at the end would carry an all-zero
 * payload — and an all-zero payload round-trips byte-identically even if
 * the loader restored nothing at all
 * (feedback_a_restore_check_needs_moving_state).  So the last thing this
 * test does is put the chip somewhere distinctive and LEAVE it there:
 * UART mode, one unread ACK in the receive queue, interrupt request
 * standing.  A save/load gate run against this image is then a real
 * question.  The guest is halting anyway, so nothing downstream cares.
 */
static void phase_leave_state(void)
{
    mpu_quiesce(MPU_BASE);
    out_byte(MPU_CMD(MPU_BASE), CMD_UART);   /* -> UART, queues one ACK */
    wait_ticks(2);
    note("leave.status", mpu_status(MPU_BASE));   /* expect input READY */
    note("leave.mix82", mix_read(MIX_IRQ_STAT));  /* expect bit 2 set */
}

int main(void)
{
    dos_unlink(REPORT_PATH);

    log_str(TAG "begin");
    log_nl();

    phase_presence();
    phase_uart();
    phase_uart_only();
    phase_idle_read();
    phase_midi_out();
    phase_relocate();
    phase_irq();
    phase_leave_state();

    log_str(TAG "end pass=");
    log_dec((unsigned int)g_pass);
    log_str(" fail=");
    log_dec((unsigned int)g_fail);
    log_nl();

    rep_str("end pass="); rep_dec((unsigned int)g_pass);
    rep_str(" fail=");    rep_dec((unsigned int)g_fail);
    rep_str("\r\n");

    {
        unsigned int h = report_to_file(REPORT_PATH, g_rep, g_replen);
        log_str(TAG "report handle="); log_hex16(h);
        log_str(" bytes="); log_dec(g_replen); log_nl();
    }

    halt_guest();
    return 0;
}
