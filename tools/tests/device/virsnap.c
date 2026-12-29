/*
 * tools/tests/device/virsnap.c
 *
 * ViRGE streams processor + MMIO S3D 2D engine — DO THEY SURVIVE A SNAPSHOT?
 *
 * The ViRGE sibling of s3snap.c, and it exists because the two parts keep their
 * state in DIFFERENT UNITS.  A Trio64 carries the 8514/A "Enhanced Commands"
 * file at I/O 0x*2E8 (that is what s3snap probes); 86Box's ViRGE does not model
 * those ports at all and answers instead with two MMIO blocks — the streams
 * processor at 0x8180-0x81FC and the S3D blitter at 0xA000-0xAFFF.  Neither is
 * in any architectural index space, so the 'VGA ' exchange payload (index
 * spaces + VRAM + a card appendix) could not carry them and a load left
 * whatever the previous machine had.
 *
 * ★The streams block is not decoration.  With CR67[3:2]=11 the primary
 *   scan-out address, width and height come from these registers instead of the
 *   CRTC, so losing them across a load misplaces the whole desktop.
 *
 * ★The round-trip gate (`snapcheck`) is structurally blind to this: it compares
 *   bytes WE wrote against bytes WE wrote, and a field absent from the payload
 *   is absent from both sides.
 *
 * Same two phases as s3snap, for the same two reasons:
 *
 * PHASE 1 — EVOLVE.  Read the streams block back, fold it into a hash chain in
 * guest RAM, then program everything from the iteration number.  The read comes
 * FIRST so it observes the device rather than the value just written.  Its
 * other job is to put the machine somewhere a cold boot cannot reach: after
 * 2000 iterations the step number is a value no freshly booted guest holds, so
 * finding it on the other axis is itself the proof of where it came from.
 *
 * PHASE 2 — STEP.  Program once, then hold still for thirty seconds without
 * touching the card.  Both properties are needed at once:
 *
 *   · STILL, so the verdict is ARITHMETIC.  During a step every register is a
 *     closed-form function of one integer, so "did the load restore the units"
 *     is decided by recomputation and not by two runs agreeing.  That is not a
 *     preference: 86Box runs this engine on a FIFO thread AND a render thread,
 *     so how far a fixed cycle budget carries the guest depends on host
 *     scheduling — measured on the Trio64 probe, two runs of the same workload
 *     disagreed with each other by 94 bytes and then 229.
 *   · MOVING between steps, so the gate has teeth.  A machine that never
 *     changes cannot tell restoring from not restoring — measured 2026-08-09
 *     on the Trio64 probe, a frozen file passed even under
 *     OSA_SNAP_VGA_NOCARD=1, the knob that switches the restore OFF.
 *
 * ★NO DRAWING COMMAND IS EVER TRIGGERED.  CMD_SET is written with AUTOEXECUTE
 *   set, so the CMD_SET write itself does not fire; and the coordinate register
 *   that fires when AE is set (0xA50C RDEST) is never written.  On top of that
 *   the command field is held at NOP.  Two independent reasons, because getting
 *   this wrong is expensive: the engine writes VRAM, and VRAM here is the text
 *   screen this probe reports through — and on the Trio64 probe a single
 *   unintended trigger wedged the oracle with its FIFO thread pinned at 100%.
 *
 * ★What is NOT programmed, and why: the running cursor (src_x/y, dest_x/y,
 *   w/h) and the CPU-transfer remainder (data_left) are produced BY a command,
 *   not written by the guest, so a probe that triggers nothing leaves them at
 *   zero.  They still ride in the exchange block; s3blit.c is the test that
 *   drives the drawing side.
 *
 * Output goes to both channels — 0xE9 LOG (ours) and INT 21h screen (86Box has
 * no port-0xE9 console).
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[VIRSNAP] "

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

/* ---- the MMIO window ----------------------------------------------------
 *
 * CR53 bit 4 ("old MMIO") maps the whole register file over the 0xA0000 legacy
 * window, so segment 0xA000 reaches it from real mode — no unreal mode, no
 * linear aperture.  ★Bit 5 must stay CLEAR: with it set the window lands at
 * 0xB8000, which is the text screen this probe reports through.  Bit 3 ("new
 * MMIO") stays clear too, so there is exactly one window and one offset base.
 *
 * Accesses MUST be single 32-bit stores/loads.  A plain `*(unsigned long far
 * *)p = v` compiles to two 16-bit halves even at -3, and both axes route the
 * pattern RAM through a DWORD-only handler — the halves would be dropped
 * entirely.  Same idiom (and the same reason) as s3blit.c.
 */
static void mmio_on(void)
{
    s3_unlock();
    crtc_w(0x53, (unsigned char) ((crtc_r(0x53) & ~0x28) | 0x10));
}

unsigned long g_virval;

extern void reg_store(unsigned int off);
#pragma aux reg_store =      \
    "push es"                \
    "mov ax, 0A000h"         \
    "mov es, ax"             \
    "mov eax, g_virval"      \
    "mov es:[bx], eax"       \
    "pop es"                 \
    parm [bx] modify [ax];

extern unsigned long reg_load(unsigned int off);
#pragma aux reg_load =       \
    "push es"                \
    "mov ax, 0A000h"         \
    "mov es, ax"             \
    "mov eax, es:[bx]"       \
    "mov edx, eax"           \
    "shr edx, 16"            \
    "pop es"                 \
    parm [bx] value [dx ax] modify [ax dx];

static void reg_w(unsigned int off, unsigned long val)
{
    g_virval = val;
    reg_store(off);
}

/* ---- the read-back set --------------------------------------------------
 *
 * STREAMS ONLY, and that is deliberate.  Both axes answer a streams read with
 * the stored register (86Box s3_virge_mmio_read_l cases 0x8180-0x81fc; ours
 * reconstructs the same dword).  The S3D file is a different story: 86Box
 * answers its reads, WE DO NOT DECODE THEM AT ALL and return the undecoded
 * all-ones — a gap of ours, recorded rather than papered over here.  Hashing
 * a register one axis answers and the other does not would make the chain say
 * "the axes differ" when what differs is the read path, not the state.
 *
 * 0x8504 (status) is absent on purpose: reading it wakes the FIFO thread and
 * synthesises its answer from engine-busy flags, so it reports scheduling, not
 * state.
 */
static const unsigned int RB_OFF[] = {
    0x8180u, 0x8184u, 0x8190u, 0x8194u, 0x8198u, 0x81A0u,
    0x81C0u, 0x81C4u, 0x81C8u, 0x81CCu,
    0x81D0u, 0x81D4u, 0x81D8u, 0x81DCu,
    0x81E0u, 0x81E4u, 0x81E8u, 0x81ECu,
    0x81F0u, 0x81F4u, 0x81F8u, 0x81FCu
};
#define RB_N ((unsigned int) (sizeof(RB_OFF) / sizeof(RB_OFF[0])))

#define FNV_PRIME 16777619UL
#define FNV_BASIS 2166136261UL

static unsigned long rb_pass(void)
{
    unsigned int  i;
    unsigned long h = FNV_BASIS;

    for (i = 0; i < RB_N; i++) {
        h ^= reg_load(RB_OFF[i]);
        h *= FNV_PRIME;
    }
    return h;
}

/* ---- program everything from the step number ----------------------------
 *
 * Every value moves every step, so "the block came back" and "the block
 * happened to look the same" cannot be confused.  Odd multipliers keep the low
 * bits moving too.
 *
 * ★Three deliberate range limits, each avoiding a place where the two axes
 *   decode the SAME write differently.  They are dodged rather than exercised
 *   because this probe answers "does the state cross a snapshot", and a device
 *   divergence landing in the same numbers would be indistinguishable from a
 *   marshalling bug.  Each one is written up as its own finding:
 *
 *   1. src_base / dest_base.  86Box masks by 0x3FFFF8 unless the card has 8 MB;
 *      we mask by 0x7FFFF8 unconditionally.  Values below 4 MB decode alike.
 *   2. The framebuffer addresses are kept under 2 MB so the mask each axis
 *      applies (ours: VRAM size; 86Box's: a fixed 4 MB / 8 MB) cannot bite.
 *
 * ★K1/K2/DDA (0x81E0/E4/E8) USED to be a third limit and no longer is.  The
 *   two axes sign extended from different bits — we tested the top bit of the
 *   masked value, the reference the bit above the mask — so the probe first
 *   shipped keeping clear of the disputed bit.  That divergence is closed now
 *   (see the note at vbe.c case 0x8190), so these deliberately RUN THROUGH the
 *   full signed range, negatives included: the dodge became the check.
 */
#define R_PRI_CTRL    0x8180u
#define R_CHROMA      0x8184u
#define R_SEC_CTRL    0x8190u
#define R_CHROMA_UB   0x8194u
#define R_SEC_FILTER  0x8198u
#define R_BLEND       0x81A0u
#define R_PRI_FB0     0x81C0u
#define R_PRI_FB1     0x81C4u
#define R_PRI_STRIDE  0x81C8u
#define R_BUF_CTRL    0x81CCu
#define R_SEC_FB0     0x81D0u
#define R_SEC_FB1     0x81D4u
#define R_SEC_STRIDE  0x81D8u
#define R_OVERLAY     0x81DCu
#define R_K1V         0x81E0u
#define R_K2V         0x81E4u
#define R_DDAV        0x81E8u
#define R_FIFO_CTRL   0x81ECu
#define R_PRI_START   0x81F0u
#define R_PRI_SIZE    0x81F4u
#define R_SEC_START   0x81F8u
#define R_SEC_SIZE    0x81FCu

#define R_SRC_BASE    0xA4D4u
#define R_DST_BASE    0xA4D8u
#define R_CLIP_LR     0xA4DCu
#define R_CLIP_TB     0xA4E0u
#define R_STRIDE      0xA4E4u
#define R_MONO_PAT0   0xA4E8u
#define R_MONO_PAT1   0xA4ECu
#define R_PAT_BG      0xA4F0u
#define R_PAT_FG      0xA4F4u
#define R_SRC_BG      0xA4F8u
#define R_SRC_FG      0xA4FCu
#define R_CMD_SET     0xA500u
#define R_RECT_WH     0xA504u
#define R_RSRC_XY     0xA508u
#define R_PATTERN     0xA000u          /* 128 dwords, 0xA000-0xA1FC */

#define CMD_NOP_AE    0x78000001UL     /* command 15 (NOP) | AUTOEXECUTE */

/* ★Fill BOTH halves of the dword.  i stays under about 2100, so a plain
 * multiple of it leaves the top sixteen bits zero in every register — and a
 * marshalling bug that carries a 32-bit register as 16 bits would then be
 * invisible, which is precisely the kind of mistake this probe exists to
 * catch.  The upper half is a deterministic function of the lower, so the
 * verifier reproduces it from the same one integer. */
#define SPREAD(x) ((((unsigned long) (x)) & 0xFFFFUL) | \
                   (((((unsigned long) (x)) ^ 0xA5A5UL) & 0xFFFFUL) << 16))

static void ctx_w(unsigned long i)
{
    unsigned int k;

    /* ---- streams processor ---- */
    reg_w(R_PRI_CTRL,   SPREAD(i * 3UL));
    reg_w(R_CHROMA,     SPREAD(i * 5UL));
    reg_w(R_SEC_CTRL,   SPREAD(i * 7UL));
    reg_w(R_CHROMA_UB,  SPREAD(i * 11UL));
    reg_w(R_SEC_FILTER, SPREAD(i * 13UL));
    reg_w(R_BLEND,      SPREAD(i * 17UL));
    reg_w(R_PRI_FB0,    SPREAD(i * 19UL) & 0x001FFFF8UL);
    reg_w(R_PRI_FB1,    SPREAD(i * 23UL) & 0x001FFFF8UL);
    reg_w(R_PRI_STRIDE, SPREAD(i * 29UL));
    reg_w(R_BUF_CTRL,   SPREAD(i * 31UL));
    reg_w(R_SEC_FB0,    SPREAD(i * 37UL) & 0x001FFFF8UL);
    reg_w(R_SEC_FB1,    SPREAD(i * 41UL) & 0x001FFFF8UL);
    reg_w(R_SEC_STRIDE, SPREAD(i * 43UL));
    reg_w(R_OVERLAY,    SPREAD(i * 47UL));
    /* Full signed range on purpose — 12-bit K1/DDA, 11-bit K2, sign bit
     * included, so half the steps land on a negative scale factor. */
    reg_w(R_K1V,        SPREAD(i * 53UL) & 0xFFFUL);
    reg_w(R_K2V,        SPREAD(i * 59UL) & 0x7FFUL);
    reg_w(R_DDAV,       SPREAD(i * 61UL) & 0xFFFUL);
    reg_w(R_FIFO_CTRL,  SPREAD(i * 67UL));
    reg_w(R_PRI_START,  SPREAD(i * 71UL));
    reg_w(R_PRI_SIZE,   SPREAD(i * 73UL));
    reg_w(R_SEC_START,  SPREAD(i * 79UL));
    reg_w(R_SEC_SIZE,   SPREAD(i * 83UL));

    /* ---- S3D 2D register file ---- */
    reg_w(R_SRC_BASE,  SPREAD(i * 89UL) & 0x003FFFF8UL);  /* range limit 1 */
    reg_w(R_DST_BASE,  SPREAD(i * 97UL) & 0x003FFFF8UL);
    reg_w(R_CLIP_LR,    SPREAD(i * 101UL));
    reg_w(R_CLIP_TB,    SPREAD(i * 103UL));
    reg_w(R_STRIDE,     SPREAD(i * 107UL));
    reg_w(R_MONO_PAT0,  SPREAD(i * 109UL));
    reg_w(R_MONO_PAT1,  SPREAD(i * 113UL));
    reg_w(R_PAT_BG,     SPREAD(i * 127UL));
    reg_w(R_PAT_FG,     SPREAD(i * 131UL));
    /* ★SRC_BG carries the step number VERBATIM.  Every other register is a
     * multiple of i, often masked, which does not invert — the verifier would
     * have to guess which i produced them.  One register holding i outright
     * makes the block self-describing: read i here, recompute the rest, demand
     * a match.  It is a full 32-bit register with no mask on either axis, so
     * the number arrives intact. */
    reg_w(R_SRC_BG,     i);
    reg_w(R_SRC_FG,     SPREAD(i * 139UL));
    reg_w(R_RECT_WH,    SPREAD(i * 149UL));
    reg_w(R_RSRC_XY,    SPREAD(i * 151UL));
    /* AE set, command NOP — writing this does not fire, and RDEST (0xA50C),
     * the register that WOULD fire, is never written at all. */
    reg_w(R_CMD_SET,    CMD_NOP_AE | ((i * 157UL) & 0x07FFFFFEUL));

    /* Colour pattern RAM: 128 dwords.  One write fills all three per-format
     * views at once, each at its own indexing — the verifier replays the same
     * loop, which is how the views get checked without carrying the (nonexis-
     * tent) underlying RAM. */
    for (k = 0; k < 128u; k++)
        reg_w((unsigned int) (R_PATTERN + k * 4u), SPREAD((i + k) * 167UL));
}

/* How many evolving iterations before the block starts stepping.  Part of the
 * contract with tools/virsnap-verify.py — keep the two in step. */
#define VIRSNAP_EVOLVE 2000UL

/* Seconds a step holds still.  Long enough that a whole load-and-capture fits
 * inside one step — the sharp question on the receiving axis is "does the card
 * hold step i the moment the machine resumes", and a guest that reaches the
 * next boundary first answers the much weaker "did the guest resume".  Short
 * enough that the harness's "let it run on" crosses a boundary in a sane wait,
 * which is what gives the check its teeth. */
#define VIRSNAP_STEP_SECS 30UL

/* BIOS tick count at 0040:006C, 18.2 Hz.  A tick-counted wait is the same
 * length of GUEST time on any host and needs no card access — a calibrated
 * spin would be neither. */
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

    mmio_on();

    /* One sanity read before the chain starts.  If CR53 did not take (wrong
     * card, locked registers), every read below is the undecoded all-ones and
     * the chain would still "evolve" — a hash of constants moves too.  Print
     * the first read-back so the log says which it was. */
    reg_w(R_PRI_CTRL, 0x12345678UL);
    say(TAG); say("mmio probe: pri_ctrl reads back ");
    say_hex(reg_load(R_PRI_CTRL), 8); emit('\n');

    /* ---- phase 1: evolve ---- */
    for (i = 0; i < VIRSNAP_EVOLVE; i++) {
        h = rb_pass();                 /* ★read BEFORE write — see header */
        acc ^= h;
        acc *= FNV_PRIME;

        ctx_w(i);

        if ((i & 0xFFUL) == 0UL) {
            say(TAG);
            say("i=");    say_hex(i, 8);
            say(" rb=");  say_hex(h, 8);
            say(" acc="); say_hex(acc, 8);
            emit('\n');
        }
    }

    say(TAG); say("evolve done, acc="); say_hex(acc, 8); emit('\n');
    say(TAG); say("stepping every "); say_hex(VIRSNAP_STEP_SECS, 2);
    say("s — snapshot any time\n");

    /* ---- phase 2: step ----
     *
     * ctx_w() is the ONLY thing here that touches the card, once per step.  No
     * read-back: on the oracle a read of the S3D view drains the FIFO, which
     * would leave the machine doing work while it is supposed to be still. */
    for (;; i++) {
        ctx_w(i);
        say(TAG); say("step i="); say_hex(i, 8); emit('\n');
        wait_secs(VIRSNAP_STEP_SECS);
    }
    /* not reached — the harness stops the machine */
}
