/*
 * tools/tests/device/vgacase.c — walk the verification catalogue.
 *
 * The unit of verification is the MODE and the ACCESS PATH, not the app.  The
 * recordings found them; scen_catalog.h holds the deduplicated set with its
 * provenance; this runs it.
 *
 * What that buys, against the 18 per-app verifiers this replaces:
 *
 *   - No duplication.  Modes were 78% duplicated across the recordings and
 *     access classes 66%, so most of what those 18 binaries did was re-test
 *     each other in a different order.
 *   - A result that names the defect.  A row here reads "13h packed8, wm0
 *     chain4 mask=f" — the failing thing is in the row.  "a_pop 03 differs"
 *     never was.
 *   - Coverage that is a property of the catalogue rather than of whatever an
 *     app happened to do the day it was recorded.
 *
 * A case runs in a mode it was ACTUALLY OBSERVED IN (CAT_CLASS[].modes, which
 * the recorder now supplies), not in a canonical mode picked from its format.
 * When no observed mode can be entered the case is REPORTED AS SKIPPED — a
 * verifier that quietly substitutes a mode it hopes is close enough is worse
 * than one with a visible gap.
 *
 * The pattern is not one size for everything (vga_pat.h, and CAT_CLASS[].pat):
 * a full-screen path gets the self-labelling field, a localized path — a HUD, a
 * status bar, a sprite — gets a known item on a known background, and text has
 * no pixels of its own for a grid to land on.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_stab.h"
#include "vga_rb.h"
#include "vga_rep.h"
#include "vga_dump.h"
#include "vga_pat.h"
/* §dgroup-budget — this scenario walks CLASSES and MODES; the mode-set STREAMS
 * are vgamset's axis and they are the heaviest table in the catalog.  Asking for
 * them here costs a table we never index and it is what pushed this .COM over
 * its 64 KB DGROUP when the catalog merged on 07-30 (`4830a7b`): the link failed
 * with "exceeds 64k by 192 bytes" and the axis was dead for three days.
 * See scen-catalog-gen.py §DGROUP BUDGET. */
#define SCEN_CAT_NO_MSET
#include "scen_catalog.h"

#define TAG "[VGACASE] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
/* BX without bit 15 = "clear display memory", which is what makes an SVGA case
 * comparable: the window paints 64 KB of a 300 KB surface and the VBIOS having
 * zeroed the rest is the only reason the pixels below are the same on both
 * axes. */
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

/* 78 cases at ~130 chars each overflows 8 KB, and the truncation is silent —
 * the FILE copy loses rows the log still has, so the two axes disagree on row
 * count for a reason that has nothing to do with the device. */
static char rep[16384];
static unsigned int rep_n;
static void emit(char c) { log_char(c); if (rep_n < sizeof rep - 1) rep[rep_n++] = c; }
static void say(const char *s) { while (*s) emit(*s++); }
static void nl(void) { emit('\n'); }
static void hex(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}
static void dec(unsigned int v)
{
    char b[6]; int n = 0;
    if (!v) { emit('0'); return; }
    while (v) { b[n++] = (char)('0' + v % 10u); v /= 10u; }
    while (n--) emit(b[n]);
}
static void flush_screen(void)
{
    unsigned int i;
    for (i = 0; i < rep_n; i++) { if (rep[i] == '\n') dos_putch('\r'); dos_putch(rep[i]); }
}

/* AFTER the report primitives above: this header uses emit()/hex(), which each
 * scenario defines locally, and Watcom takes an implicit int prototype if it
 * sees the calls first. */
#include "vga_regsch.h"

static void seq_w(unsigned char i, unsigned char v)
{ out_byte(0x3C4, i); out_byte(0x3C5, v); }
static unsigned char seq_r(unsigned char i)
{ out_byte(0x3C4, i); return in_byte(0x3C5); }
static void gr_w(unsigned char i, unsigned char v)
{ out_byte(0x3CE, i); out_byte(0x3CF, v); }

static int g_ut;


/* The surface the current case paints into. */
static unsigned int s_seg, s_w, s_h, s_stride, s_fmt, s_bytes;

/*
 * Enter a mode and describe the surface it produced.  Returns 0 when the
 * catalogue does not know how to reach it — the caller reports that rather than
 * substituting something.
 *
 * The geometry here is the GUEST's, not the raster the device reports: mode 13h
 * scans out at 640x400 but the guest addresses 320x200, and the pattern is a
 * function of guest pixel position.  Taking the device's numbers would also make
 * the two axes paint different patterns exactly where they disagree about
 * geometry, which is where the comparison matters most.
 */
static int enter_mode(unsigned int mi)
{
    unsigned char k = CAT_MODE[mi].entry_kind;
    unsigned int  v = CAT_MODE[mi].entry_val;

    if (k == CAT_ENTRY_BIOS && v == 0x03) {
        int10_set_mode(0x03);
        s_seg = 0xB800; s_w = 80; s_h = 25; s_stride = 160;
        s_fmt = PAT_TEXT; s_bytes = 160u * 25u;
    } else if (k == CAT_ENTRY_BIOS && v == 0x13) {
        int10_set_mode(0x13);
        s_seg = 0xA000; s_w = 320; s_h = 200; s_stride = 320;
        s_fmt = PAT_PACKED8; s_bytes = 64000u;
    } else if (k == CAT_ENTRY_BIOS && v == 0x12) {
        int10_set_mode(0x12);
        s_seg = 0xA000; s_w = 640; s_h = 480; s_stride = 80;
        s_fmt = PAT_PLANAR4; s_bytes = 80u * 480u;
    } else if (k == CAT_ENTRY_BIOS && v == 0x0E) {
        /* 640x200 planar, line-doubled to the 400 scan lines the catalogue row
         * reports.  The GUEST surface is the 200 rows it addresses — the same
         * distinction mode 13h makes, for the same reason. */
        int10_set_mode(0x0E);
        s_seg = 0xA000; s_w = 640; s_h = 200; s_stride = 80;
        s_fmt = PAT_PLANAR4; s_bytes = 80u * 200u;
    } else if (k == CAT_ENTRY_VBE) {
        /* The pattern is a function of position in the WHOLE surface, so the
         * surface is declared full size; only the first window's worth is
         * painted because that is all a 16-bit offset can reach and banking
         * would put a second variable (the bank register) inside every SVGA
         * row.  s_bytes must stay under 64 KB for the same reason — 640x480
         * does not fit in the unsigned int this code counts bytes in. */
        if (vbe_set_mode(v) != 0x004Fu) return 0;   /* AL=4F AH=00 = supported */
        s_seg = 0xA000; s_w = CAT_MODE[mi].w; s_h = CAT_MODE[mi].h;
        /* Byte stride, which is not the pixel width once the depth is not 8.
         * The catalogue key cannot carry bpp — the trace's `bpp` is vs.vbe.bpp
         * and stays 0 on the Cirrus native path — so read it off the VESA mode
         * number we are about to set, which is the one place it is stated. */
        s_stride = (v == 0x112u || v == 0x115u || v == 0x118u)
                 ? CAT_MODE[mi].w * 3u : CAT_MODE[mi].w;
        s_fmt = PAT_PACKED8; s_bytes = 64000u;
    } else if (k == CAT_ENTRY_MODEX) {
        /* 13h then unchain: the same 320x200 pixels, four planes, quarter
         * stride.  This is the path Doom / Wolf3D / Hocus draw through. */
        int10_set_mode(0x13);
        seq_w(0x04, (unsigned char)(seq_r(0x04) & ~0x08u));   /* chain4 off */
        s_seg = 0xA000; s_w = 320; s_h = 200; s_stride = 80;
        s_fmt = PAT_PLANAR4; s_bytes = 80u * 200u;
    } else {
        return 0;                       /* VBE and the unmapped ones */
    }
    pat_setup(s_w, s_h, 0);
    return 1;
}

/* Program the card into one recorded access class.  Every field maps to exactly
 * one register field — that correspondence is why the class was the unit. */
static void apply_class(unsigned int i)
{
    unsigned char s4, g5;

    s4 = (unsigned char)(seq_r(0x04) & ~0x0Cu);
    if (CAT_CLASS[i].chain4) s4 |= 0x08u;
    if (CAT_CLASS[i].oe)     s4 |= 0x04u;
    seq_w(0x04, s4);
    seq_w(0x02, CAT_CLASS[i].mask);

    g5 = (unsigned char)((CAT_CLASS[i].wm & 3u) |
                         ((CAT_CLASS[i].shift & 3u) << 5));
    if (CAT_CLASS[i].rdmode) g5 |= 0x08u;
    if (!CAT_CLASS[i].oe)    g5 |= 0x10u;
    gr_w(0x05, g5);
    /* GR06 bit 0 comes from the CLASS now, not from a constant.  It used to be
     * hard-wired to 1, so every class ran in graphics mode — including the ones
     * the recorder saw an app use WITHOUT leaving text (TB35 loads a font into
     * plane 2 that way, and the point of that path is that the text scan-out
     * then consumes the glyphs).  The catalogue carries the bit since the class
     * key gained it, and the six rows that reported MODE!=cat were this. */
    gr_w(0x06, (unsigned char)(((CAT_CLASS[i].mapmode & 3u) << 2)
                               | (CAT_CLASS[i].alpha ? 1u : 0u)));
    gr_w(0x00, CAT_CLASS[i].sr);
    gr_w(0x01, CAT_CLASS[i].esr);
    gr_w(0x03, (unsigned char)((CAT_CLASS[i].rot & 7u) |
                               ((CAT_CLASS[i].rop & 3u) << 3)));
    gr_w(0x08, CAT_CLASS[i].bm);
}

/*
 * Draw for this case.  Three kinds, because one does not fit:
 *
 *   FIELD — the whole surface carries the self-labelling pattern.
 *   ITEM  — a known background, then the class's own span drawn over it with a
 *           different value so its extent and placement are readable.  This is
 *           the shape the Hocus HUD bug had: the localized path came out right
 *           while the screen around it was wrong, and a full-screen fill cannot
 *           show that because it never draws the two separately.
 *   TEXT  — cells and edge rulers; there are no pixels of the mode's own for a
 *           block grid to land on.
 */
static void paint_case(unsigned int i)
{
    unsigned long span = CAT_CLASS[i].span_min;
    unsigned int  at, n;

    if (CAT_CLASS[i].pat == CAT_PAT_TEXT || s_fmt == PAT_TEXT) {
        pat_span(s_seg, 0, s_bytes, s_stride, PAT_TEXT, 0u);
        return;
    }

    if (CAT_CLASS[i].pat != CAT_PAT_ITEM) {
        if (s_fmt == PAT_PLANAR4) {
            pat_fill_planar4(s_seg, s_stride, s_h);
            seq_w(0x02, CAT_CLASS[i].mask);
        } else {
            pat_span(s_seg, 0, s_bytes, s_stride, s_fmt, 0u);
        }
        return;
    }

    /* Background first, through a plain path, so what the CLASS draws is the
     * only thing its registers touched. */
    if (s_fmt == PAT_PLANAR4) {
        seq_w(0x04, (unsigned char)(seq_r(0x04) & ~0x08u));
        pat_fill_planar4(s_seg, s_stride, s_h);
    } else {
        pat_span(s_seg, 0, s_bytes, s_stride, s_fmt, 0u);
    }

    /* Then the item, at a fixed inset so its placement is a constant of the
     * test and any displacement is the device's doing.  Its EXTENT is the
     * class's own smallest observed span — that is what makes it this class's
     * item and not a generic rectangle. */
    apply_class(i);
    n  = (span > (unsigned long)s_bytes / 2u) ? (unsigned int)(s_bytes / 2u)
                                              : (unsigned int)span;
    at = s_bytes / 4u;
    pat_span(s_seg, at, n, s_stride, s_fmt, 0u);
}

/* Does the entry recipe reach the mode the catalogue names?
 *
 * This check used to live on every CLASS row, and there it asked the wrong
 * question.  The recipe is a claim about the MODE — "INT 10h 03h reaches the
 * row the recordings called 720x400 text" — but a row is measured AFTER its
 * class has been programmed, and a class is free to re-time the raster: a
 * graphics class recorded inside a text-mode session puts GR06 bit 0 back up,
 * the character clock goes 9 dots to 8, and 720x400 becomes 640x400.  Six rows
 * reported MODE!=cat for exactly that, which is the class doing its job.
 *
 * So ask it once, where the claim is made, before any class runs. */
static unsigned int s_entry_w, s_entry_h;

static void check_entry(unsigned int mi)
{
    unsigned int d[8];

    s_entry_w = s_entry_h = 0;
    if (!g_ut) return;
    ut_settle(12);
    if (!ut_capture(0x01, d)) return;
    s_entry_w = d[0];
    s_entry_h = d[1];

    say(TAG); say("mode "); hex(mi, 2); say(" ");
    dec(CAT_MODE[mi].w); say("x"); dec(CAT_MODE[mi].h);
    say(" entry -> "); hex(d[0], 4); say("x"); hex(d[1], 4);
    if (d[0] != CAT_MODE[mi].w || d[1] != CAT_MODE[mi].h) say("  ENTRY!=cat");
    nl();
}

/* One row per MODE: what scan-out makes of a deterministic fill.  Named apart
 * from the class rows (`M<nn>`) so a diff says which axis moved. */
static void report_mode(unsigned int mi, int ran)
{
    unsigned long crc = 0;
    unsigned int  dims[8];

    vga_freeze_blink();
    say(TAG); say("M"); hex(mi, 2); say(" ");
    dec(CAT_MODE[mi].w); say("x"); dec(CAT_MODE[mi].h); say(" ");
    say(CAT_MODE[mi].path);
    if (!ran)   { say("  SKIP (not enterable)"); nl(); return; }
    if (!g_ut)  { say("  (no unit tester)");     nl(); return; }

    ut_settle(12);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say("  "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    if (dims[0] != CAT_MODE[mi].w || dims[1] != CAT_MODE[mi].h) say(" ENTRY!=cat");
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");
    /* The register state this mode set LANDED ON — the one channel these rows
     * were missing, and the only one that can see a VBIOS divergence.
     *
     * These rows ask for a mode by number, so each axis's own firmware decides
     * what to program: ours is SeaVGABIOS/clext, the oracle's is the real GD5446
     * ROM.  Every other column here describes the RESULT (dims, crc, rb), and a
     * firmware difference in a field our device does not yet consume produces an
     * identical result — so it stayed invisible until the device started
     * consuming it, at which point it surfaced as a broken app instead of a
     * failing row.  That happened twice in a row (the 24bpp row offset, then
     * SR07's aperture nibble).  Comparing the inputs catches it at the moment it
     * is introduced.  vga_regsch.h has the full argument.
     *
     * After the capture on purpose: the index-port writes must not perturb the
     * frame the CRC was taken from. */
    say(" regs="); report_regs();
    nl();
    /* Frame numbers for mode rows live above the class indices (0x00-0x54), so
     * `vga-frames.sh vgacase "C2"` and a class step can never mean each other. */
    vga_dump_frame(0xC0u + mi, dims);
}

static void report_case(unsigned int i, unsigned int mi, int ran)
{
    unsigned long crc = 0;
    unsigned int  dims[8], apps, b;

    vga_freeze_blink();
    say(TAG); hex(i, 2); say(" ");

    if (!ran) {
        /* Two different gaps wear the same word, and they are fixed in
         * different places.  "no mode observed" is a RECORDER gap — the
         * recording never resolved a mode for these writes, so the catalogue
         * cannot say where to run them.  "mode not enterable" is an ENTRY gap —
         * the mode is known, and what is missing is a recipe for reaching it in
         * scen-catalog-gen.py's MODE_ENTRY.  Counting them together hid that
         * nine of the thirteen were the second kind. */
        say("SKIP  ");
        say(CAT_CLASS[i].label);
        say(CAT_MODES_ANY(CAT_CLASS[i]) ? "   (mode not enterable)"
                               : "   (no mode observed)");
        nl();
        return;
    }

    /* Name the case by what it IS.  A row has to be readable on its own or the
     * whole point of moving off per-app verifiers is lost. */
    dec(CAT_MODE[mi].w); say("x"); dec(CAT_MODE[mi].h); say(" ");
    say(CAT_MODE[mi].path); say("  ");
    say(CAT_CLASS[i].label);
    say("  pat=");
    say(CAT_CLASS[i].pat == CAT_PAT_ITEM ? "item"
        : (CAT_CLASS[i].pat == CAT_PAT_TEXT ? "text" : "field"));

    say("  rb=");
    hex(rb_crc(s_fmt == PAT_PACKED8 ? RB_LINEAR : RB_PLANAR, RB_LEN), 8);

    apps = 0;
    for (b = 0; b < CAT_APP_N; b++)
        if ((CAT_CLASS[i].apps >> b) & 1UL) apps++;
    say("  n="); dec(apps);

    if (!g_ut) { say("  (no unit tester)"); nl(); return; }
    /* 12 — see clsbisec.c: a mode or GR06 change re-times the raster and the
     * first frames after it are transients that both axes render differently. */
    ut_settle(12);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say("  "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    /* The entry recipe is a CLAIM — "INT 10h 0Eh reaches the row the recordings
     * called 640x400 planar16".  Here is where it is checked.  Without this a
     * wrong recipe verifies a real mode against a real oracle and reports a
     * clean row for a case that never ran where it says it did. */
    /* Not a verdict — a fact about this class.  It says the class re-timed the
     * raster away from what the mode entry produced (almost always GR06 bit 0
     * taking the 9-dot character clock down to 8). */
    if (s_entry_w && (dims[0] != s_entry_w || dims[1] != s_entry_h))
        say(" raster!=entry");
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");
    nl();
    vga_dump_frame(i, dims);
}

int main(void)
{
    static unsigned char done[CAT_CLASS_N];
    unsigned int i, mi;
    int entered;

    say(TAG); say("begin  cases="); dec(CAT_CLASS_N);
    say(" modes="); dec(CAT_MODE_N); nl();
    g_ut = ut_arm();

    /* Mode-major, not class-major.  A BIOS mode set is expensive — it writes
     * every CRTC/SR/GR/AR register, and on our axis each one traps — so doing
     * it per class cost about four seconds a case and the run did not finish.
     * Grouping by mode enters each mode once: 9 mode sets instead of 78.
     *
     * A class runs in the FIRST of its observed modes we can enter, and once
     * only; `done` keeps a second mode from re-running it.
     *
     * Modes run in catalogue order, SVGA included.  They did not always: an
     * extra pass used to hold the VBE modes back until every legacy mode had
     * run, because entering one VBE mode moved 56 later legacy rows off the
     * oracle — one defect, none of it those rows' own fault, and 56 rows
     * differing for a reason that is not theirs is exactly what stops a golden
     * from being able to say "this started differing today".
     *
     * That defect is fixed (two devices held an 0xA0000 MMIO registration and
     * the loser's layout was being scanned out; cirrus_gd54xx.c §layout-SSOT),
     * so the workaround is gone.  Removing it was the test of the fix, not a
     * tidy-up: with the ordering dropped the run still differs from the golden
     * in exactly ONE row, the packed-SVGA row itself, and every mode label is
     * unchanged — so no row moved to a different mode and the 56 stayed green
     * through a mid-run SVGA visit.  Keeping the workaround would now cost
     * coverage: in catalogue order this scenario exercises the SVGA -> legacy
     * transition itself, instead of leaving it to svgaback.c alone. */
    for (mi = 0; mi < CAT_MODE_N; mi++) {
        if (CAT_MODE[mi].entry_kind == CAT_ENTRY_NONE) continue;

        entered = 0;
        for (i = 0; i < CAT_CLASS_N; i++) {
            if (done[i]) continue;
            if (!CAT_MODES_HAS(CAT_CLASS[i], mi)) continue;

            if (!entered) {
                if (!enter_mode(mi)) break;     /* should not happen */
                entered = 1;
                check_entry(mi);
            }
            done[i] = 1;
            apply_class(i);
            paint_case(i);
            report_case(i, mi, 1);
        }
    }

    /* Whatever is left could not be reached: no observed mode, or none of its
     * observed modes has a known entry.  Say so per case — a gap that is
     * reported is a gap; a gap that is quietly filled with a substitute mode is
     * a wrong answer. */
    for (i = 0; i < CAT_CLASS_N; i++)
        if (!done[i]) report_case(i, 0u, 0);

    /* THE MODE AXIS, run on its own.
     *
     * The loop above is class-major-inside-mode-major, so a mode is entered
     * only when it still owns an unclaimed class — and a mode whose classes are
     * all shared with an earlier mode is never entered at all.  That is fine for
     * covering write paths and useless for covering SCAN-OUT, which is a
     * property of the mode and not of any class.
     *
     * It is not hypothetical.  Win3.1 at 16M colour renders correctly at
     * 1024x768 and comes out as shredded scanlines at 800x600 and 640x480; the
     * classes those two recordings use are the same ones 1024x768 already
     * claimed, so adding the modes to the catalogue changed nothing until this
     * pass existed.  A pitch/geometry defect has no class to hang on.
     *
     * Each row is self-contained — enter the mode fresh, paint the field, one
     * CRC — so it does not depend on whatever the class pass left behind. */
    for (mi = 0; mi < CAT_MODE_N; mi++) {
        if (CAT_MODE[mi].entry_kind == CAT_ENTRY_NONE) continue;
        if (!enter_mode(mi)) { report_mode(mi, 0); continue; }
        if (s_fmt == PAT_PLANAR4) pat_fill_planar4(s_seg, s_stride, s_h);
        else                      pat_span(s_seg, 0, s_bytes, s_stride, s_fmt, 0u);
        report_mode(mi, 1);
    }

    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
