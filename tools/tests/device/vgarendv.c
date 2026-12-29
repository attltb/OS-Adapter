/*
 * tools/tests/device/vgarendv.c — render verification at the S3 ViRGE
 * Windows driver's own mode sets.
 *
 * The companion to vgamsetv.c, and deliberately a SEPARATE axis rather than
 * one more column on that one.  They answer different questions and fail for
 * different reasons:
 *
 *     vgamset-virge   did the stream RESOLVE the same?   dims, kept registers
 *     vgarender-virge does the card then STORE the same?  written bytes
 *
 * vgamset has no write side at all — it says so itself: its CRC column measures
 * whatever mode 03 and each axis's VBIOS happened to leave in VRAM, which is
 * firmware rather than us.  That is fine for judging a mode set and useless for
 * judging a renderer, and merging the two would let a green mode-set row carry a
 * meaningless picture column that reads like coverage.
 *
 * ── WHAT IT MEASURES, per format ─────────────────────────────────────────────
 * ★A displayed-RGB CRC is NOT usable at 15/16bpp, and not because of us: the two
 * axes expand 5-bit fields to 8 bits by different rules — we truncate (like
 * Bochs), 86Box rounds — so every pixel disagrees in the low bits and every such
 * row would come back differing no matter what the device did.  s3hicol.c
 * measured this first and routed around it the same way.  So:
 *
 *     8bpp   palette lookup, exact       -> vcrc (VRAM) + scrc (screen)
 *     15bpp  5-bit expansion differs     -> vcrc only, scrc suppressed
 *     16bpp  5-6-5, ditto                -> vcrc only, scrc suppressed
 *     24bpp  8 bits per channel, exact   -> vcrc + scrc
 *
 * vcrc is the strong channel throughout: raw VRAM bytes are hardware-defined, so
 * it must agree bit-for-bit, and it is what catches a packing, stride, or bank
 * error — the class BOTH of this tree's 16.7M defects belonged to.  A differing
 * scrc at 24bpp says the renderer read those bytes wrong; a differing vcrc says
 * the write path put them somewhere else.  Splitting them is the point.
 *
 * ── WHY THE MODES COME FROM RECORDINGS, not from INT 10h ─────────────────────
 * Every Windows 3.1 recording in the tree was taken on CIRRUS, and a mode-set
 * stream carries the recorded card's extension registers verbatim — so no axis
 * anywhere had driven an S3 through a Windows mode set.  640x480 16.7M came out
 * broken on the ViRGE master while the 500-case differential fuzz stayed green:
 * the fuzz perturbs outward from legal modes, it does not synthesize a driver's
 * stream, and the mode it never reached is the mode that broke.
 *
 * Recorded by tools/virge-win31-record.sh (17 modes the driver accepts, the
 * other 3 in the OEM matrix being refused by the driver itself at 4 MB), folded
 * by scen-catalog-gen.py --card s3_virge.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_stab.h"
#include "vga_rep.h"
#include "vga_dump.h"
#include "vga_hold.h"
#include "vga_rb.h"
#include "cards/s3_virge/scen_catalog.h"

#define TAG "[VGARENDV] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* Same 16 KB and the same overflow report as vgamset: a verifier whose output
 * can be silently truncated is a verifier that can lose a finding. */
static char rep[16384];
static unsigned int rep_n;
static int rep_lost;
static void emit(char c)
{
    log_char(c);
    if (rep_n < sizeof rep - 1) rep[rep_n++] = c;
    else                        rep_lost = 1;
}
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

/* AFTER the report primitives: these headers call emit()/hex(), and Watcom takes
 * an implicit int prototype if it sees the calls first. */
#include "vga_regsch.h"
#include "vga_pat_hi.h"
#include "vga_mset_replay.h"

static int g_ut;

/* Read one extended CRTC register.  No unlock is issued here on purpose: the
 * replayed stream has already done it (the driver cannot program extended CRTC
 * otherwise), and unlocking from the test would be this file deciding the card's
 * lock state rather than measuring what the stream left. */
static unsigned char cr_read(unsigned char idx)
{
    out_byte(0x3D4, idx);
    return in_byte(0x3D5);
}

/* ★NO STRIDE COLUMN, on purpose.
 *
 * The obvious one — CR13 | CR51[5:4]<<4, times 8 — is what the CRTC path uses
 * and what 86Box computes (vid_s3_virge.c:910), and it is WRONG for the modes
 * this axis exists for: 24bpp resolves into streams mode (CR67 = 0xdc on every
 * resolution that reaches it, measured) and the streams path takes its pitch
 * from the streams processor's primary-stride register instead.  Printing the
 * CRTC pair under the name "stride" would put a confidently wrong number in the
 * report for exactly the rows that matter.
 *
 * So the raw registers are reported as raw registers.  They are still a real
 * comparison channel — both axes must keep the same bytes — and no inference is
 * made that the test cannot support. */

int main(void)
{
    unsigned int s, dims[8], bpp;
    unsigned char cr67, cr53;
    unsigned long painted, vcrc, scrc;

    say(TAG); say("begin  streams="); dec(CAT_MSET_N); nl();
    g_ut = ut_arm();

    for (s = 0; s < CAT_MSET_N; s++) {
        /* From a known mode every time — a stream writes absolute values but not
         * EVERY register, so the previous stream would otherwise leak in and the
         * row would describe two streams at once. */
        int10_set_mode(0x03);
        replay(CAT_MSET_AT[s].first, CAT_MSET_AT[s].n);
        vga_freeze_blink();

        say(TAG); hex(s, 2);
        say("  writes="); dec(CAT_MSET_AT[s].n);

        cr67 = cr_read(0x67);
        bpp  = pathi_bpp_from_cr67(cr67);
        say("  cr67="); hex(cr67, 2);
        say(" bpp="); dec(bpp);
        say(" cr13="); hex(cr_read(0x13), 2);
        say(" cr51="); hex(cr_read(0x51), 2);

        if (!g_ut) { say("  (no unit tester)"); nl(); continue; }

        /* 12 retraces, as vgamset: a mode set changes the timing chain and the
         * first frames after one are drawn against a raster still settling. */
        ut_settle(12);
        if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); continue; }
        say("  "); hex(dims[0], 4); say("x"); hex(dims[1], 4);

        /* A stream that landed somewhere this axis has no packing for reports
         * that and paints nothing.  Painting an arbitrary format would produce a
         * vcrc that agrees across axes while measuring neither mode. */
        if (!pathi_bpp_bytes(bpp)) {
            say("  no packing for this cr67 — not painted"); nl();
            vga_hold_if(s);
            continue;
        }

        /* ★A0000 IS NOT VRAM IN EVERY MODE.  CR53_4-3 = 10b or 11b with
         * CR53_5 = 0 puts the ViRGE's "old MMIO" window over A0000-AFFFFH
         * (databook DB019-B §15.1.1 + Table 15-1): A0000-A7FFF is the image
         * DATA TRANSFER port, write-only, and A8000-AFFFF is the REGISTER FILE
         * (PCI config at 8000, streams processor at 8180, the VGA 3C?/3D? ports
         * at 83C0/83D0, subsystem status at 8504, DMA at 8580, LPB at FF00).
         *
         * Painting through it therefore never touches VRAM: the fill feeds the
         * 2D engine and then scribbles the whole register file, and the readback
         * hashes registers — one of which, MMIO 83DA, is Input Status 1, whose
         * retrace bits are the raster's own clock.  So the crc is different on
         * every run BY CONSTRUCTION, on any correct implementation.  That is the
         * whole of the "step 14 vcrc moves while its scrc holds" report below:
         * measured 2026-08-11, the differing byte was 83DA and nothing else, and
         * row 14 is the ONLY stream in the catalogue that enables old MMIO
         * (cr53=18) — the same row, on both axes.
         *
         * Dropping the value rather than the row: dims and cr13/cr51/cr67 above
         * are still assertions about this mode, and the aperture dump still runs
         * under VDUMP.TXT — the register file is worth COMPARING, it is just not
         * hashable.  Same instrument as scrc=- below. */
        cr53 = cr_read(0x53);
        if (((cr53 >> 3) & 3u) >= 2u && !(cr53 & 0x20u)) {
            say(" vcrc=- (A0000 is the old MMIO window, cr53="); hex(cr53, 2);
            say(") scrc=-"); nl();
            pathi_bank(0);
            vga_dump_aperture(s, 0xFFFFu);
            pathi_bank(1);
            vga_dump_aperture(0x100u + s, 0xFFFFu);
            vga_hold_if(s);
            continue;
        }

        painted = pathi_fill(bpp, 0x20000uL);
        vcrc    = pathi_vram_crc(painted);
        say(" vcrc="); hex(vcrc, 8);

        /* The BYTES behind a vcrc, when something asks for them (VDUMP.TXT).
         * Silent otherwise, so the report — and every frozen golden — is
         * byte-identical without the gate.
         *
         * ★BANK 1 DELIBERATELY.  vcrc covers the 128 KB pathi_fill painted,
         * which is two windows; scrc covers dims[0] * PATHI_ROWS, so bank 0 and
         * the first ~11 KB of bank 1 are already pinned by a channel that has
         * proven stable.  If a vcrc moves while its own scrc holds, the bytes
         * that moved are the ones NO other channel sees — the tail of bank 1 —
         * and that is what this dump is for.  Measured 2026-08-11: step 14
         * (cr67=10, 1600x1200x8) returns a different vcrc on every run while
         * scrc stays 61B0E727 and every other row's vcrc is byte-identical
         * across three runs. */
        /* BOTH windows, under two step numbers: bank 0 as V<s>.RAW and bank 1
         * as V1<s>.RAW (the namer takes three hex digits, and VGA_DUMP_STEPS is
         * 512 so 0x100+s stays inside the gate's bitmap).  One bank cannot
         * answer "is the whole window dead in this mode or only the second
         * page of it", and that is the question. */
        pathi_bank(0);
        vga_dump_aperture(s, 0xFFFFu);
        pathi_bank(1);
        vga_dump_aperture(0x100u + s, 0xFFFFu);

        /* The screen channel, only where it is defined.  Suppressed rather than
         * printed-and-ignored: a column that is known-meaningless for a format
         * still reads as coverage in a report, and this tree has already lost
         * three days to an axis whose output looked like a verdict. */
        if (bpp == 8u || bpp == 24u) {
            ut_settle(2);
            scrc = 0;
            if (ut_crc(dims[0], PATHI_ROWS, 0, 0, &scrc)) { say(" scrc="); hex(scrc, 8); }
            else                                            say(" FAIL scrc");
        } else {
            say(" scrc=- (5-bit expansion differs by axis, not by device)");
        }

        nl();
        vga_dump_frame(s, dims);
        vga_hold_if(s);
    }

    if (rep_lost) { say(TAG); say("REPORT TRUNCATED — grow rep[]"); nl(); }
    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
