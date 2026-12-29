/*
 * tools/tests/device/srfeat.c
 *
 * Second Reality feature scenarios — derived from the demo's SOURCE
 * (docs/ref/secondreality-master/, spec in docs/device/VGA-SCENARIOS-SR.md), not from a
 * recording of it.
 *
 * WHY NOT REPLAY THE DEMO.  Two reasons.  Reaching a part means driving the
 * demo to it in real time — we never got to the plasma part at all — and
 * replaying app timelines costs minutes per run for information we already
 * have.  What the verifier needs is the DEVICE STATE each part puts the card
 * in, and that is a handful of register writes.  So each scenario here is:
 * set the state, draw a small deterministic pattern, take one CRC, move on.
 * Milliseconds per scenario, and the pixels need not match the demo's — only
 * our CRC and 86Box's CRC must match each other.
 *
 * Run on both axes and diff the printed CRC column:
 *   tools/prun.sh  start experiments/ini/video/srfeat.ini
 *   tools/86run.sh --config experiments/ini/video/srfeat.ini --headless
 *
 * A DIFFERING CRC IS THE POINT: these scenarios are meant to include the ones
 * we currently get wrong, so the verifier reproduces known app breakage
 * instead of hiding it.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rb.h"
#include "vga_dump.h"
#include "vga_pat.h"
#include "scen_catalog.h"
#include "vga_stab.h"
#include "vga_band.h"
#include "vga_hold.h"
#include "vga_rep.h"

#define TAG "[SRFEAT] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* ---- buffered report (86Box has no 0xE9 console; the screen is the output) */

static char rep[8192];   /* band lines tripled the report; 3K silently truncated the FILE copy (the oracle channel) while our log kept everything, so the two axes disagreed on row COUNT */
static unsigned int rep_n;
static void emit(char c) { log_char(c); if (rep_n < sizeof rep - 1) rep[rep_n++] = c; }
static void say(const char *s) { while (*s) emit(*s++); }
static void nl(void) { emit('\n'); }
static void hex(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}
static void flush_screen(void)
{
    unsigned int i;
    for (i = 0; i < rep_n; i++) { if (rep[i] == '\n') dos_putch('\r'); dos_putch(rep[i]); }
}

/* ---- register helpers ---------------------------------------------------- */

static void seq_w(unsigned char idx, unsigned char val)
{ out_byte(0x3C4, idx); out_byte(0x3C5, val); }
static unsigned char seq_r(unsigned char idx)
{ out_byte(0x3C4, idx); return in_byte(0x3C5); }
static void gr_w(unsigned char idx, unsigned char val)
{ out_byte(0x3CE, idx); out_byte(0x3CF, val); }
static unsigned char gr_r(unsigned char idx)
{ out_byte(0x3CE, idx); return in_byte(0x3CF); }
static void crtc_w(unsigned char idx, unsigned char val)
{ out_byte(0x3D4, idx); out_byte(0x3D5, val); }
static unsigned char crtc_r(unsigned char idx)
{ out_byte(0x3D4, idx); return in_byte(0x3D5); }

/* Attribute controller: the index port is also the data port, sequenced by a
 * flip-flop that a 0x3DA read resets.  Bit 5 must stay set or the display
 * blanks (PAS = palette address source). */
static void ar_w(unsigned char idx, unsigned char val)
{
    (void)in_byte(0x3DA);
    out_byte(0x3C0, (unsigned char)(idx | 0x20));
    out_byte(0x3C0, val);
}

/* ---- scenario scaffolding ----------------------------------------------- */

static int g_ut;
static unsigned int g_n;

/* Step mode (srstep.c): hold each scenario on screen until a key arrives, so
 * the two axes can be photographed at the SAME scenario.  A CRC says "these
 * differ"; only the picture says how much — one pixel row or a whole layout. */
#ifdef STEP_MODE
extern unsigned int kb_wait(void);
#pragma aux kb_wait = "xor ax, ax" "int 16h" value [ax] modify [ax];
#define STEP() kb_wait()
#else
#define STEP() ((void)0)
#endif

/* One scenario = state + pattern + one CRC line.  The name is what a failing
 * diff points at, so it names the FEATURE, not the demo part.
 *
 * Two CRCs per line, because the judging contract has two channels: `crc=` is
 * what the screen shows, `rb=` is what the guest reads back out of the mode's
 * own addressing (vga_rb.h).  `rb` needs no unit tester — it is computed in the
 * guest — so it still prints when the tester is absent. */
static void report(const char *name, unsigned int rbkind)
{
    unsigned long crc = 0;
    unsigned int dims[8];

    vga_freeze_blink();
    say(TAG); hex(++g_n, 2); say(" "); say(name);
    say("  rb="); hex(rb_crc(rbkind, RB_LEN), 8);
    if (!g_ut) { say("  (no unit tester)"); nl(); return; }

    ut_settle(3);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say("  "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say("  crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");
    nl();
    /* Same capture the CRC above came from — vga_dump.h does not re-capture, so
     * the file and the number beside it can never show different frames. */
    vga_dump_frame(g_n, dims);

    /* Band CRCs on their own line: four row quarters then four column
     * quarters.  A scalar says two screens differ; these say WHERE, which is
     * the difference between a detector and a witness (vga_band.h). */
    {
        unsigned long bands[VGA_BANDS];
        unsigned int  bi;
        vga_band_crcs(dims[0], dims[1], 0, 0, bands);
        say(TAG); say("  bands=");
        for (bi = 0; bi < VGA_BANDS; bi++) {
            if (bi) say(",");
            hex(bands[bi], 8);
        }
        nl();
    }

    /* "Show me that step" costs one boot now, not a new binary (vga_hold.h). */
    vga_hold_if(g_n);
    STEP();
}

/* The surface the next fill writes into.  The pattern is a function of PIXEL
 * position, so the writer has to know how bytes map to pixels — which is per
 * mode, and only the scenario that set the mode knows it. */
static unsigned int srf_stride = 320u;
static unsigned int srf_fmt    = PAT_PACKED8;
static unsigned int srf_bytes  = 64000u;

static void surface(unsigned int w, unsigned int h,
                    unsigned int stride, unsigned int fmt)
{
    srf_stride = stride;
    srf_fmt    = fmt;
    srf_bytes  = stride * h;        /* per plane, for the planar formats */
    pat_setup(w, h, g_n + 1u);      /* the step this fill will be reported as */
}

/* Pattern writer.  This used to be `(i * 13 + (i >> 6) * 7 + salt) | 1` — a
 * ramp in the BYTE OFFSET, which says nothing about the screen and, being
 * periodic, let whole displacements through undetected (vga_pat.h).  Now the
 * value is what the pixels at that address should carry, so the picture states
 * its own coordinates.
 *
 * The write path is untouched: still one byte at a time into the span through
 * whatever device state the scenario just programmed, which is the thing these
 * scenarios exist to exercise.  `salt` is gone — the position IS the salt, and
 * two scenarios covering the same pixels SHOULD now produce the same bytes. */
static void fill(unsigned int seg, unsigned int off, unsigned int len,
                 unsigned int plane)
{
    pat_span(seg, off, len, srf_stride, srf_fmt, plane);
}

/* Cover the WHOLE surface.  The lengths used to be written out by hand and were
 * wrong in two directions at once: mode 13h got 32000 of its 64000 bytes, so
 * the bottom half of every 13h frame carried no test signal at all, and the
 * planar scenarios got a flat 16000 per plane where 0Dh needs 8000 and 12h
 * needs 38400 — under-filling one mode and running off the end of the other.
 * Deriving it from the surface cannot drift the way three constants did. */
static void fill_all(unsigned int plane)
{
    fill(0xA000, 0, srf_bytes, plane);
}

/*
 * The raster axis, reconciled against the recordings.
 *
 * The scenarios above are derived from READING Second Reality's source, which
 * gives the reproduction procedure but says nothing about weight.  The
 * recordings are the other half: they know which registers apps actually
 * rewrite mid-frame and how often, but the trace folds a storm to (file, index,
 * count) — values and scanlines are gone, so a recording can say "CR18 was
 * rewritten mid-frame" and still not replay a split screen.
 *
 * Printing the join makes both directions visible: a register with weight and
 * no scenario is a GAP, and a scenario for a register no recording ever touched
 * is source-only coverage (fine, but worth knowing).
 */
static void raster_axis(void)
{
    unsigned int i, b, n, gaps = 0;

    for (i = 0; i < CAT_RASTER_N; i++) {
        for (b = 0, n = 0; b < CAT_APP_N; b++)
            if ((CAT_RASTER[i].apps >> b) & 1UL) n++;

        say(TAG); say("raster "); say(CAT_RASTER[i].name);
        say("  hits="); hex(CAT_RASTER[i].hits, 8);
        say("  n="); hex(n, 2);
        if (CAT_RASTER[i].effect) {
            say("  effect="); say(CAT_RASTER[i].effect);
        } else if (CAT_RASTER[i].hits == 0UL) {
            /* Every recording lists it and not one recorded a write: the
             * detector fires on this register, the apps do not use it. */
            say("  (0 hits in every recording — detector artifact, not a gap)");
        } else {
            say("  GAP — no scenario reproduces it");
            gaps++;
        }
        nl();
    }
    say(TAG); say("raster gaps="); hex(gaps, 2);
    say(" of "); hex(CAT_RASTER_N, 2); nl();
}

/* ---- scenarios ----------------------------------------------------------- */

/* S1 — mode 13h baseline (chain-4 linear).  Every later 256-colour scenario is
 * a deviation from this one, so a mismatch here localises to the plain path. */
static void s_mode13(void)
{
    int10_set_mode(0x13);
    surface(320u, 200u, 320u, PAT_PACKED8);
    fill_all(0);
    report("mode13 chain4 linear", RB_LINEAR);
}

/* S2 — Mode X unchain, exactly the sequence GLENZ/tweak320x200 and
 * VISU/tweak640x400 share: chain-4 off + odd/even off in SR04, odd/even off in
 * GR05, chain off in GR06.  Then one write per plane through SR02, which is
 * the access class every Mode X app spends its whole runtime in. */
static void s_modex(void)
{
    unsigned char v;
    int10_set_mode(0x13);
    surface(320u, 200u, 320u, PAT_PACKED8);
    v = seq_r(0x04); seq_w(0x04, (unsigned char)((v & ~0x08u) | 0x04u));
    v = gr_r(0x05);  gr_w(0x05, (unsigned char)(v & ~0x10u));
    v = gr_r(0x06);  gr_w(0x06, (unsigned char)(v & ~0x02u));

    {   /* plane-cycled fill: the SR02 storm the trace sees in every Mode X app */
        unsigned int p, i;
        for (p = 0; p < 4u; p++) {
            seq_w(0x02, (unsigned char)(1u << p));
            for (i = 0; i < 8000u; i++)
                *(unsigned char far *)MK_FP(0xA000, i) =
                    (unsigned char)((i * 5u + p * 37u) | 1u);
        }
        seq_w(0x02, 0x0F);
    }
    report("modeX unchained, per-plane SR02 cycle", RB_PLANAR);
}

/* S3 — 320x240 tweak.  SR reaches it by rewriting the vertical timing chain
 * (GLENZ hseq tables); the point for us is that a mode whose geometry comes
 * from CRTC values rather than a BIOS mode number still scans out right. */
static void s_tweak240(void)
{
    crtc_w(0x11, (unsigned char)(crtc_r(0x11) & 0x7Fu));   /* unprotect CR0-7 */
    crtc_w(0x06, 0x0D);        /* vertical total */
    crtc_w(0x07, 0x3E);        /* overflow */
    crtc_w(0x10, 0xEA);        /* vretrace start */
    crtc_w(0x11, 0x8C);        /* vretrace end + protect */
    crtc_w(0x12, 0xDF);        /* vdisplay end */
    crtc_w(0x15, 0xE7);        /* vblank start */
    crtc_w(0x16, 0x06);        /* vblank end */
    report("tweaked 320x240 CRTC timing", RB_PLANAR);
}

/* S4 — split screen.  PLZPART/set_plzstart writes CR18 and then CR07 with
 * `or 0fh`, i.e. it rewrites the whole overflow register every frame, not just
 * the line-compare bit.  Reproduce that literally: if we only honoured the
 * line-compare bit, this is where it shows. */
static void s_linecompare(void)
{
    unsigned int start;
    int10_set_mode(0x13);
    surface(320u, 200u, 320u, PAT_PACKED8);
    fill_all(0);
    for (start = 60; start <= 180; start += 60) {
        crtc_w(0x18, (unsigned char)(start & 0xFF));
        crtc_w(0x07, (unsigned char)((((start >> 8) & 1u) << 4) | 0x0Fu));
        report("line compare split (CR18 + CR07|0f)", RB_LINEAR);
    }
}

/* S5 — start address + pel panning, the smooth-scroll pair (ALKU / TECHNO /
 * PLZPART).  Both halves matter: CR0C/0D moves by characters, AR13 by pixels,
 * and an app that uses one without the other jitters. */
static void s_scroll(void)
{
    unsigned int sa;
    int10_set_mode(0x13);
    surface(320u, 200u, 320u, PAT_PACKED8);
    fill_all(0);
    for (sa = 0; sa <= 320u; sa += 160u) {
        crtc_w(0x0C, (unsigned char)(sa >> 8));
        crtc_w(0x0D, (unsigned char)(sa & 0xFF));
        ar_w(0x13, (unsigned char)((sa >> 4) & 0x07u));
        report("start addr + pel pan", RB_LINEAR);
    }
}

/* S5b — CRTC offset (CR13), the logical line width.
 *
 * The raster axis flagged this as a gap: five recordings rewrite CR13 while the
 * beam is in the visible area, and no scenario reproduced it.  It did not come
 * out of reading Second Reality because SR does not use it — which is the whole
 * argument for joining the two sources.
 *
 * CR13 is how far the CRTC advances between scanlines.  Halve it and each row
 * starts where the previous row's middle was, so the image shears; double it
 * and every other row's worth of memory is skipped.  Either way the SCREEN
 * changes while VRAM does not, which is why `rb=` has to stay identical across
 * these rows — if it moves, something wrote memory and the test is wrong.
 *
 * Static values, not a mid-frame write.  Reproducing the recordings' timing
 * would mean landing the write on a chosen scanline, and this harness cannot
 * make that deterministic — the CRC would move run to run and we would be
 * measuring jitter.  What IS deterministic is what the offset does to
 * scan-out addressing, and the self-labelling pattern reads it directly: each
 * screen row states which source block it came from.
 */
static void s_offset(void)
{
    static const unsigned char OFF[] = { 0x28, 0x14, 0x50, 0x29 };
    unsigned int i;
    unsigned char base;

    int10_set_mode(0x13);
    surface(320u, 200u, 320u, PAT_PACKED8);
    fill_all(0);
    base = crtc_r(0x13);

    for (i = 0; i < sizeof OFF / sizeof OFF[0]; i++) {
        /* 0x28 is mode 13h's own value, so the first row is the baseline and a
         * difference there means the scenario itself is wrong.  0x29 is odd on
         * purpose: an implementation that quietly rounds the pitch to a
         * multiple of anything shows up there and nowhere else. */
        crtc_w(0x13, OFF[i]);
        report("CR13 offset (logical line width)", RB_LINEAR);
    }
    crtc_w(0x13, base);
}

/* S6 — palette.  Fades are the single most common thing in the demo (the trace
 * counted 26,636 DAC bursts); what a scenario must pin down is that a written
 * DAC entry reaches the screen with the same 6-bit-to-8-bit expansion on both
 * axes. */
static void s_palette(void)
{
    unsigned int i;
    int10_set_mode(0x13);
    surface(320u, 200u, 320u, PAT_PACKED8);
    fill_all(0);
    out_byte(0x3C8, 0);
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, (unsigned char)(i & 0x3Fu));
        out_byte(0x3C9, (unsigned char)((i * 3u) & 0x3Fu));
        out_byte(0x3C9, (unsigned char)((63u - (i & 0x3Fu))));
    }
    report("DAC ramp (6-bit entries)", RB_LINEAR);
}

/* S7/S8 — the planar modes SR also uses: 12h (640x480x16) and 0Dh
 * (320x200x16).  Written through the plane mask, which is a different datapath
 * from both chain-4 and Mode X. */
static void s_planar(unsigned char mode, const char *name)
{
    unsigned int p;
    int10_set_mode(mode);
    if (mode == 0x12) surface(640u, 480u, 80u, PAT_PLANAR4);
    else              surface(320u, 200u, 40u, PAT_PLANAR4);
    for (p = 0; p < 4u; p++) {
        seq_w(0x02, (unsigned char)(1u << p));
        fill_all(p);
    }
    seq_w(0x02, 0x0F);
    report(name, RB_PLANAR);
}

/* S9 — write mode 1 (latch copy) and write mode 2, the VRAM->VRAM paths Keen /
 * Cosmo / SR's own blitters use.  Load the latches with a read, then store. */
static void s_writemodes(void)
{
    unsigned int i;
    unsigned char v;
    int10_set_mode(0x0D);
    surface(320u, 200u, 40u, PAT_PLANAR4);
    seq_w(0x02, 0x0F);
    fill_all(0);

    gr_w(0x05, (unsigned char)((gr_r(0x05) & ~0x03u) | 1u));   /* write mode 1 */
    for (i = 0; i < 4000u; i++) {
        v = *(volatile unsigned char far *)MK_FP(0xA000, i);   /* fill latches */
        (void)v;
        *(unsigned char far *)MK_FP(0xA000, 8000u + i) = 0;    /* latch store */
    }
    gr_w(0x05, (unsigned char)(gr_r(0x05) & ~0x03u));
    report("write mode 1 latch copy", RB_PLANAR);

    gr_w(0x05, (unsigned char)((gr_r(0x05) & ~0x03u) | 2u));   /* write mode 2 */
    gr_w(0x08, 0xFF);
    for (i = 0; i < 2000u; i++)
        *(unsigned char far *)MK_FP(0xA000, i) = (unsigned char)(i & 0x0Fu);
    gr_w(0x05, (unsigned char)(gr_r(0x05) & ~0x03u));
    report("write mode 2 colour store", RB_PLANAR);
}

/* S10 — unsupported extension ports.  SR's high-resolution parts (VISU/GLENZ)
 * drive a Tseng ET4000: banking through port 0x3CD and an extended CRTC index
 * 0x33.  Our card is a Cirrus, so those writes go nowhere — the scenario is
 * that they must go nowhere HARMLESSLY, leaving the screen intact. */
static void s_unsupported_ext(void)
{
    int10_set_mode(0x13);
    surface(320u, 200u, 320u, PAT_PACKED8);
    fill_all(0);
    out_byte(0x3CD, 0x11);              /* ET4000 segment select */
    crtc_w(0x33, 0x03);                 /* ET4000 extended start address */
    out_byte(0x3CD, 0x00);
    report("writes to foreign ET4000 ports must not disturb", RB_LINEAR);
}

int main(void)
{
    say(TAG); say("begin"); nl();
    g_ut = ut_arm();
    if (!g_ut) { say(TAG); say("unit tester absent — CRCs skipped"); nl(); }

    s_mode13();
    s_modex();
    s_tweak240();
    s_linecompare();
    s_scroll();
    s_offset();
    s_palette();
    s_planar(0x12, "mode 12h planar 640x480x16");
    s_planar(0x0D, "mode 0Dh planar 320x200x16");
    s_writemodes();
    s_unsupported_ext();

    raster_axis();
    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);   /* the channel the table is built from */
    flush_screen();
    return 0;
}
