/*
 * tools/tests/device/s3snap.c
 *
 * S3 legacy "Enhanced Commands" register file — DOES IT SURVIVE A SNAPSHOT?
 *
 * The engine (src/guest/vga/s3_accel.c, 86Box vid_s3.c) keeps ~40 registers at
 * I/O 0x*2E8 that no index space describes: they are not CRTC, not sequencer,
 * not graphics controller, not attribute, not DAC.  The snapshot exchange
 * payload for 'VGA ' is exactly those index spaces plus VRAM plus a small card
 * appendix — so until this block existed the whole 8514/A file fell outside it
 * and a load left whatever the previous machine had.
 *
 * That is invisible to the round-trip gate (`snapcheck`): it compares bytes WE
 * wrote against bytes WE wrote, and a field absent from the payload is absent
 * from both sides.  Missing state only shows when the machine RUNS ON — which
 * is what the replay gate does:
 *
 *     A save -> N frames -> B save -> A load -> N frames -> C save,  B == C ?
 *
 * The probe runs in two phases.
 *
 * PHASE 1 — EVOLVE (S3SNAP_EVOLVE iterations).  Read the whole file back, fold
 * the observation into a hash chain that lives in guest RAM, then rewrite every
 * register from the iteration number:
 *
 *     loop i:   h  = hash(read back the whole file)      <- what the DEVICE holds
 *               acc = acc*FNV ^ h                        <- permanent record, in RAM
 *               program the file from i                  <- next iteration's expectation
 *
 * The read comes BEFORE the write on purpose: it observes the device rather
 * than the value just written.
 *
 * PHASE 2 — STEP.  Program the file once, then sit still for eight seconds of
 * BIOS ticks without touching an S3 port; repeat with the next iteration
 * number.  Two properties have to hold at once, and this is the shape that
 * gets both:
 *
 *   · STILL, so the measurement is arithmetic.  During a step the file holds
 *     exactly what ctx_w(i) wrote — computable from one integer, with no
 *     oracle in the loop — so "did the load restore the engine" is decided by
 *     recomputation rather than by two runs agreeing.  That matters here: with
 *     phase 1 running continuously, `snapreplay 600` came back 94 bytes
 *     mismatched on one run and 229 on the next, because the oracle runs its
 *     blitter on a HOST THREAD and every accel port write goes through a queue
 *     — how far the guest gets in a fixed cycle budget depends on host
 *     scheduling.  Two runs of that machine do not agree with each other,
 *     never mind with a restored one.
 *   · MOVING between steps, so the gate has teeth.  ★A machine that never
 *     changes cannot tell restoring from not restoring: measured 2026-08-09,
 *     with the file frozen for good, the save->run on->load->save check passed
 *     even under OSA_SNAP_VGA_NOCARD=1 (the knob that switches the restore
 *     OFF).  It passed because the live values still equalled the saved ones.
 *     Stepping the file means a load that does nothing leaves a LATER step's
 *     numbers behind, and the verifier reads the step number straight out of
 *     COLOR_CMP.
 *
 * ★NO COMMAND IS EVER TRIGGERED.  THREE registers start the drawing engine on
 *   write, not one, and they are read here but never written:
 *
 *     0x9AE9  CMD high byte      — the obvious one
 *     0x9EE9  SHORT_STROKE high  — ★one word write to 0x9EE8 executes TWO
 *                                  short-stroke vectors (both bytes of the
 *                                  word are commands).  Measured: writing it
 *                                  once per iteration wedged the oracle — its
 *                                  engine runs on a FIFO thread, the queue
 *                                  never drained, and the emulation thread
 *                                  blocked with fifo_thread pinned at 100%.
 *     0xE2E8  PIX_TRANS          — when CMD bit 8 asks for CPU data
 *
 *   The engine writes VRAM, and VRAM here is the text screen this test
 *   reports on, so a triggered command would corrupt the very channel the
 *   result comes back through.  The probe is about the register FILE; s3acc.c
 *   exercises the drawing side.  All three still ride in the exchange block —
 *   CMD is even observed, through the 0xBEE8 read-back walk.
 *
 *   The test therefore stays in mode 3 and never sets a video mode at all.
 *
 * Output goes to both channels — 0xE9 LOG (ours) and INT 21h screen (86Box,
 * which has no port-0xE9 console) — one line per 256 iterations, so a shot of
 * either axis shows the chain advancing and `86run.sh snapreplay` has a
 * deterministic guest to run twice.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[S3SNAP] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

/* ---- report on both channels ---- */

static void emit(char c)
{
    log_char(c);
    if (c == '\n') dos_putch('\r');
    dos_putch(c);
}
static void say(const char *s) { while (*s) emit(*s++); }
static void say_hex(unsigned long v, unsigned int digits)
{
    static const char hex[] = "0123456789ABCDEF";
    while (digits--) emit(hex[(unsigned int) ((v >> (digits * 4)) & 0x0FUL)]);
}

/* ---- CRTC ---- */

static unsigned char crtc_r(unsigned char idx)
{
    out_byte(0x3D4, idx);
    return in_byte(0x3D5);
}
static void crtc_w(unsigned char idx, unsigned char val)
{
    out_byte(0x3D4, idx);
    out_byte(0x3D5, val);
}
static void s3_unlock(void)          /* CR38/CR39 keys, as every S3 driver */
{
    crtc_w(0x38, 0x48);
    crtc_w(0x39, 0xA5);
}

/* ---- the read-back set --------------------------------------------------
 *
 * Only ports whose read IS the stored value.  Deliberately absent: 0x9AE8/9,
 * whose low byte is the FIFO depth and whose high byte is a synthesised GP
 * status — a pure function of the command, so it would report agreement it
 * did not measure.  CMD itself is still covered, through the 0xBEE8 read-back
 * walk below (selector 7).
 */
static const unsigned int RB_PORT[] = {
    0x82E8u, 0x82E9u,   /* CUR_Y        */
    0x86E8u, 0x86E9u,   /* CUR_X        */
    0x8AE8u, 0x8AE9u,   /* DESTY_AXSTP  */
    0x8EE8u, 0x8EE9u,   /* DESTX_DIASTP */
    0x92E8u, 0x92E9u,   /* ERR_TERM     */
    0x96E8u, 0x96E9u,   /* MAJ_AXIS_PCNT*/
    0x9EE8u, 0x9EE9u,   /* SHORT_STROKE */
    0xA2E8u, 0xA2E9u,   /* BKGD_COLOR   */
    0xA6E8u, 0xA6E9u,   /* FRGD_COLOR   */
    0xAAE8u, 0xAAE9u,   /* WRT_MASK     */
    0xAEE8u, 0xAEE9u,   /* RD_MASK      */
    0xB2E8u, 0xB2E9u,   /* COLOR_CMP    */
    0xB6E8u,            /* BKGD_MIX     */
    0xBAE8u,            /* FRGD_MIX     */
    0xE2E8u, 0xE2E9u, 0xE2EAu, 0xE2EBu  /* PIX_TRANS  */
};
#define RB_N ((unsigned int) (sizeof(RB_PORT) / sizeof(RB_PORT[0])))

#define FNV_PRIME 16777619UL
#define FNV_BASIS 2166136261UL

/* One full observation of the register file.
 *
 * The 0xBEE8/0xBEE9 pair is a WALKING read-back: each high-byte read advances
 * an internal selector, so sixteen pairs sweep the whole selectable set —
 * MULTIFUNC 0-4/A/D/E, CMD, SUBSYS_CNTL, SETUP_MD — and land the selector back
 * where it started.  That selector is itself state the snapshot has to carry,
 * and the sweep is what makes a wrong one show up. */
static unsigned long rb_pass(void)
{
    unsigned int  i;
    unsigned long h = FNV_BASIS;

    for (i = 0; i < RB_N; i++) {
        h ^= (unsigned long) in_byte(RB_PORT[i]);
        h *= FNV_PRIME;
    }
    for (i = 0; i < 16u; i++) {
        h ^= (unsigned long) in_byte(0xBEE8u);
        h *= FNV_PRIME;
        h ^= (unsigned long) in_byte(0xBEE9u);
        h *= FNV_PRIME;
    }
    return h;
}

/* Program the whole file from the iteration number.  Every value moves every
 * iteration, so "the file came back" and "the file happened to look the same"
 * cannot be confused.  Odd multipliers keep the low bits moving too. */
static void ctx_w(unsigned long i)
{
    unsigned int k;

    out_word(0x82E8u, (unsigned int) ((i *  3UL) & 0x0FFFUL));  /* CUR_Y        */
    out_word(0x86E8u, (unsigned int) ((i *  5UL) & 0x0FFFUL));  /* CUR_X        */
    out_word(0x8AE8u, (unsigned int) ((i *  7UL) & 0x0FFFUL));  /* DESTY_AXSTP  */
    out_word(0x8EE8u, (unsigned int) ((i * 11UL) & 0x0FFFUL));  /* DESTX_DIASTP */
    out_word(0x92E8u, (unsigned int) ((i * 13UL) & 0x0FFFUL));  /* ERR_TERM     */
    out_word(0x96E8u, (unsigned int) ((i * 17UL) & 0x0FFFUL));  /* MAJ_AXIS_PCNT*/
    out_word(0xA2E8u, (unsigned int) ( i * 23UL));              /* BKGD_COLOR   */
    out_word(0xA6E8u, (unsigned int) ( i * 29UL));              /* FRGD_COLOR   */
    out_word(0xAAE8u, (unsigned int) ( i * 31UL));              /* WRT_MASK     */
    out_word(0xAEE8u, (unsigned int) ( i * 37UL));              /* RD_MASK      */
    /* ★COLOR_CMP carries the step number VERBATIM.  Every other register is a
     * multiple of i modulo a mask, which does not invert — the verifier would
     * have to guess which of several i values produced them.  One register
     * holding i outright makes the block self-describing: read i here, then
     * recompute everything else and demand it match. */
    out_word(0xB2E8u, (unsigned int) ( i & 0xFFFFUL));          /* COLOR_CMP=i  */
    out_byte(0xB6E8u, (unsigned char) ((i * 43UL) & 0xFFUL));   /* BKGD_MIX     */
    out_byte(0xBAE8u, (unsigned char) ((i * 47UL) & 0xFFUL));   /* FRGD_MIX     */

    /* MULTIFUNC: index in [15:12], data in [11:0].
     *
     * ★Index 0 is written LAST of the data indices, not first, because index 0
     *   is not an ordinary slot — it is ALT_PCNT, and the card keeps a `height`
     *   shadow of it with a two-step interlock: a write that lands while a
     *   read-back of the height register is half-done puts the SHADOW back into
     *   multifunc[0], so the driver cannot lose the value it wrote first.  The
     *   read-back pass above leaves exactly that half-done state, so an index-0
     *   write at the top of this function is reverted every single iteration —
     *   measured, multifunc[0] and height sat at 0 for all 2000 iterations.
     *   Writing it after another index has cleared the interlock makes it
     *   stick, and then `height` follows it on the index-F write below.
     *
     * ★Index F is the read-back SELECTOR, not a slot, and it goes last: it
     *   pins where the walking read starts, which is the only reason the hash
     *   of a walk can be compared across runs at all. */
    for (k = 1; k < 15u; k++)
        out_word(0xBEE8u, (unsigned int) (((unsigned long) k << 12) |
                                          (((i + k) * 53UL) & 0x0FFFUL)));
    out_word(0xBEE8u, (unsigned int) ((i * 53UL) & 0x0FFFUL));   /* index 0 */
    out_word(0xBEE8u, 0xF000u);                                  /* index F */
}

/* How many evolving iterations before the file starts stepping.  The number is
 * part of the contract with tools/s3snap-verify.py — keep the two in step. */
#define S3SNAP_EVOLVE 2000UL

/* Seconds a step holds still.
 *
 * Long enough that a whole load-and-capture fits inside one step: the sharp
 * question on the receiving axis is "does the engine hold step i the moment the
 * machine resumes", and the guest itself would rewrite the file at the next
 * step boundary — answering "the guest resumed" instead, which is a different
 * and much weaker claim.  Thirty seconds covers booting our app straight into a
 * snapshot and taking one back out.
 *
 * Short enough that the harness's "let the machine run on" still crosses a
 * boundary in a reasonable wait — which is what gives the check its teeth. */
#define S3SNAP_STEP_SECS 30UL

/* BIOS tick count at 0040:006C, 18.2 Hz.  A tick-counted wait is the same
 * length of GUEST time on any host and needs no S3 access — a calibrated spin
 * would be neither. */
static unsigned long bios_ticks(void)
{
    unsigned long far *t = (unsigned long far *) MK_FP(0x0040u, 0x006Cu);
    return *t;
}

static void wait_secs(unsigned long secs)
{
    unsigned long target = (secs * 182UL) / 10UL;
    unsigned long start  = bios_ticks();

    /* Tolerate the midnight wrap by comparing a difference, not an endpoint. */
    while ((bios_ticks() - start) < target)
        ;
}

int main(void)
{
    unsigned long i   = 0;
    unsigned long acc = FNV_BASIS;
    unsigned long h;

    say(TAG); say("start\n");

    s3_unlock();

    /* CR40 bit 0 — "enable 8514/A functions".  With it clear every write and
     * read above 0x8000 is dropped and the hash would be a constant: a chain
     * that never moves cannot tell a restored file from a lost one.  The first
     * two report lines below are what proves it moved. */
    crtc_w(0x40, (unsigned char) (crtc_r(0x40) | 0x01));

    /* ---- phase 1: evolve ---- */
    for (i = 0; i < S3SNAP_EVOLVE; i++) {
        h = rb_pass();                 /* ★read BEFORE write — see header */
        acc ^= h;
        acc *= FNV_PRIME;

        ctx_w(i);

        if ((i & 0xFFUL) == 0UL) {
            say(TAG);
            say("i=");   say_hex(i, 8);
            say(" rb="); say_hex(h, 8);
            say(" acc="); say_hex(acc, 8);
            emit('\n');
        }
    }

    say(TAG); say("evolve done, acc="); say_hex(acc, 8); emit('\n');
    say(TAG); say("stepping every "); say_hex(S3SNAP_STEP_SECS, 2);
    say("s — snapshot any time\n");

    /* ---- phase 2: step ----
     *
     * ctx_w() is the ONLY thing here that touches an S3 port, and it runs once
     * per step.  No read-back: its 0xA2E9-family reads flip MULT_MISC bit 4 and
     * its 0xBEE9 reads walk the selector, which would leave the file moving
     * while it is supposed to be still. */
    for (;; i++) {
        ctx_w(i);
        say(TAG); say("step i="); say_hex(i, 8); emit('\n');
        wait_secs(S3SNAP_STEP_SECS);
    }
    /* not reached — the harness stops the machine */
}
