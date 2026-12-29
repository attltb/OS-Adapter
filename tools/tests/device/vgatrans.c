/*
 * tools/tests/device/vgatrans.c
 *
 * Mode TRANSITION scenarios — write under one mode, observe under another.
 *
 * WHY THIS BINARY EXISTS.  Every scenario the verifier had was static: set a
 * mode, draw, take a CRC, never leave.  Apps do leave.  POP fills chain-4 mode
 * 13h and returns to text on Ctrl+Q; Mode X apps unchain a mode the BIOS
 * already set and filled; a driver leaves packed SVGA for a legacy mode and
 * comes back; the BIOS writes glyphs through the graphics aperture and then
 * scans them out as text.
 *
 * That is where a per-mode VRAM layout hides.  While each mode writes and reads
 * through its own path, a layout difference is invisible — it surfaces the
 * moment bytes written under one addressing are observed under another.  The
 * POP Ctrl+Q regression and the Mode X dump mismatch are that one root, and
 * static scenarios cannot reach it by construction.
 *
 * Both channels are printed at every step, because a transition can preserve
 * one and lose the other:
 *   crc=  what the screen shows       (unit tester, ut_crc)
 *   rb=   what the guest reads back   (vga_rb.h, through the mode's addressing)
 *
 * Run on both axes and diff the two columns:
 *   tools/prun.sh  start experiments/ini/video/vgatrans.ini
 *   tools/86run.sh --config experiments/ini/video/vgatrans.ini --headless
 *
 * As everywhere in this verifier, a DIFFERING number is the point — scenarios
 * we currently get wrong belong in here, not out of it.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rb.h"
#include "vga_dump.h"
#include "vga_pat.h"
#include "vga_stab.h"
#include "vga_band.h"
#include "vga_hold.h"
#include "vga_rep.h"

#define TAG "[VGATRANS] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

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

/* ---- scenario scaffolding ------------------------------------------------ */

static int g_ut;
static unsigned int g_n;

/* Step mode (vgatstep.c): hold each step on screen until a key arrives, so the
 * two axes can be photographed at the same one.  A CRC says two screens differ;
 * only the picture says whether by a row or by everything. */
#ifdef STEP_MODE
extern unsigned int kb_wait(void);
#pragma aux kb_wait = "xor ax, ax" "int 16h" value [ax] modify [ax];
#define STEP() kb_wait()
#else
#define STEP() ((void)0)
#endif

/* Set for the next report() only: this row's SCREEN channel cannot be oracled,
 * and the row says so instead of standing red forever.  `rb=` is unaffected and
 * stays judged, which for both users below is the channel that carries the
 * answer.  A row that can never match is worse than useless in a golden — it is
 * a permanent red that hides the next real regression.
 *
 * Two rows use it, for two different reasons:
 *
 *   01 boot font — the screen at that instant is the FreeDOS boot console,
 *      which this scenario did not draw.  Measured, the ONLY pixels that ever
 *      differed were the free-UMB figure (141,232 against 108,464): a platform
 *      number, not a VGA one.  The step's real channel is rb=, the glyph bytes
 *      POST left in plane 2, and those agree byte for byte.
 *
 *   16 SR01 screen off — 86Box sets `dots_per_clock = 1` while blanked (the
 *      char-clock multiply sits inside `if (!svga->scrblank && ...)`, vid_svga.c),
 *      so the oracle reports an 80x400 image for a 720x400 text raster and
 *      hashes a slice of a frame it never repainted.  A blanked CRTC still runs
 *      720 dots to the line — only the pixels are blanked — so matching that
 *      number would mean modelling the emulator. */
static int g_noracle;

/* The name says WHERE the bytes came from and WHERE they are being seen from —
 * "13h -> text", not "step 4" — because that pair is the whole finding when the
 * line differs. */
static void report(const char *name, unsigned int rbkind)
{
    unsigned long crc = 0;
    unsigned int dims[8];

    vga_freeze_blink();

    say(TAG); hex(++g_n, 2); say(" "); say(name);
    if (g_noracle) { say(" noracle"); g_noracle = 0; }
    say(" rb="); hex(rb_crc(rbkind, RB_LEN), 8);
    if (!g_ut) { say("  (no unit tester)"); nl(); STEP(); return; }

    ut_settle(12);   /* 3 was not enough: the SVGA rows differed only in the
                     * top band, yet the same state held for 45s captured
                     * pixel-identical on both axes — i.e. the snapshot was
                     * being taken before the surface had settled, not after
                     * the two emulators disagreed. */
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say(" "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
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

/* Same report, but the screen CRC covers only the top `lines` rows.
 *
 * A CRC over the whole screen is a CRC over whatever the scenario did NOT write
 * too, and in a 640x480 mode a 32000-byte fill is 50 rows out of 480 — the other
 * 430 were each axis's history.  Bounding the rectangle to what we filled asks
 * the question we mean to ask.  (The alternative, filling all 300 KB through the
 * VBE window, would measure the same thing more slowly.) */
static void report_top(const char *name, unsigned int rbkind, unsigned int lines)
{
    unsigned long crc = 0;
    unsigned int dims[8];

    say(TAG); hex(++g_n, 2); say(" "); say(name);
    say(" rb="); hex(rb_crc(rbkind, RB_LEN), 8);
    if (!g_ut) { say("  (no unit tester)"); nl(); STEP(); return; }

    ut_settle(12);   /* 3 was not enough: the SVGA rows differed only in the
                     * top band, yet the same state held for 45s captured
                     * pixel-identical on both axes — i.e. the snapshot was
                     * being taken before the surface had settled, not after
                     * the two emulators disagreed. */
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say(" "); hex(dims[0], 4); say("x"); hex(lines, 4);
    if (ut_crc(dims[0], lines, 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
    else                                     say("  FAIL crc");
    nl();
    /* The full raster, not the bounded rectangle the CRC above used: a frame is
     * for looking at, and cropping it to what this row happens to measure would
     * hide whatever is below the fill. */
    vga_dump_frame(g_n, dims);

    /* Bands over the SAME bounded rectangle.  These rows are where the SVGA
     * "identical frames, different CRC" case lives, so they are exactly the
     * ones that should be able to say "the pixels agree". */
    {
        unsigned long bands[VGA_BANDS];
        unsigned int  bi;
        vga_band_crcs(dims[0], lines, 0, 0, bands);
        say(TAG); say("  bands=");
        for (bi = 0; bi < VGA_BANDS; bi++) { if (bi) say(","); hex(bands[bi], 8); }
        nl();
    }

    /* "Show me that step" costs one boot now, not a new binary (vga_hold.h). */
    vga_hold_if(g_n);
    STEP();
}

/* The surface the fills below write into.  The pattern is a function of PIXEL
 * position, so the writer must know how bytes map to pixels — and that must come
 * from the MODE WE ASKED FOR, never from what the device reports.  Asking the
 * device would make the two axes paint different patterns exactly where they
 * disagree about geometry, which is where the comparison matters most. */
static unsigned int vgt_stride = 320u, vgt_fmt = PAT_PACKED8, vgt_bytes = 64000u;

static void set_mode(unsigned char m)
{
    int10_set_mode(m);
    switch (m & 0x7Fu) {              /* bit 7 = do not clear; same geometry */
    case 0x12: vgt_stride = 80u;  vgt_fmt = PAT_PLANAR4; vgt_bytes = 80u * 480u;
               pat_setup(640u, 480u, g_n + 1u); break;
    case 0x03: vgt_stride = 160u; vgt_fmt = PAT_TEXT;    vgt_bytes = 160u * 25u;
               pat_setup(80u, 25u, g_n + 1u);  break;
    default:   vgt_stride = 320u; vgt_fmt = PAT_PACKED8; vgt_bytes = 64000u;
               pat_setup(320u, 200u, g_n + 1u); break;
    }
}

/* Position-derived bytes: the same source data through every path, so a
 * differing rb= is a layout difference and not a different pattern.  This used
 * to be a ramp in the byte offset, which said nothing about the screen and was
 * periodic enough to hide whole displacements (vga_pat.h). */
static void fill_linear(unsigned int len, unsigned int salt)
{
    (void)salt; (void)len;
    pat_span(0xA000, 0, vgt_bytes, vgt_stride, vgt_fmt, 0u);
}

static void fill_planes(unsigned int len, unsigned int salt)
{
    unsigned int p;
    (void)salt; (void)len;
    for (p = 0; p < 4u; p++) {
        seq_w(0x02, (unsigned char)(1u << p));
        pat_span(0xA000, 0, vgt_bytes, vgt_stride, PAT_PLANAR4, p);
    }
    seq_w(0x02, 0x0F);
}

/* Zero the ENTIRE 64 KB plane window through the planar path, all four planes at
 * once (map mask 0x0F).  Anything a later step reads or scans out is then a byte
 * this scenario wrote, not one an axis's VBIOS happened to leave.
 *
 * The counter is a long on purpose: `unsigned int i < 65536u` is always true at
 * 16 bits and loops forever.  Watcom says so (W124) and this file has already
 * been bitten by that shape once, in the retrace poll. */
static void scrub_planes(void)
{
    unsigned long i;
    seq_w(0x02, 0x0F);
    for (i = 0; i < 65536UL; i++)
        *(unsigned char far *)MK_FP(0xA000, (unsigned int)i) = 0;
}

/* Load a deterministic font into plane 2 through the standard font window
 * (SR02=4, SR04=6, GR04=2, GR05=0, GR06=4), then restore text addressing.
 *
 * Used by two steps for two different reasons: T9 tests the cross-mode write
 * itself, and T5 uses it to take the ROM out of the question — a text screen
 * drawn with glyphs WE wrote compares two renderers instead of two VBIOS fonts. */
static void load_font_plane2(unsigned int salt)
{
    unsigned int i;

    seq_w(0x00, 0x01); seq_w(0x02, 0x04); seq_w(0x04, 0x06); seq_w(0x00, 0x03);
    gr_w(0x04, 0x02);  gr_w(0x05, 0x00);  gr_w(0x06, 0x04);

    for (i = 0; i < RB_LEN; i++)
        *(unsigned char far *)MK_FP(0xA000, i) =
            (unsigned char)((i * 17u + (i >> 5) * 3u + salt) | 1u);

    seq_w(0x00, 0x01); seq_w(0x02, 0x03); seq_w(0x04, 0x03); seq_w(0x00, 0x03);
    gr_w(0x04, 0x00);  gr_w(0x05, 0x10);  gr_w(0x06, 0x0E);
}

/* Program all 256 DAC entries deterministically.  A mode set leaves a palette
 * chosen by whichever VBIOS ran, and the palette is what turns identical VRAM
 * into pixels — so a step that captures the screen right after a mode set is
 * partly measuring the ROM.  Writing our own removes that term. */
static void dac_ramp(void)
{
    unsigned int i;
    out_byte(0x3C8, 0);
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, (unsigned char)(i & 0x3Fu));
        out_byte(0x3C9, (unsigned char)((i * 3u) & 0x3Fu));
        out_byte(0x3C9, (unsigned char)(63u - (i & 0x3Fu)));
    }
}

/* Unchain in place — no BIOS mode set.  This is the Mode X entry sequence every
 * unchained app uses: chain-4 off in SR04, odd/even off in GR05, chain off in
 * GR06.  The mode's contents survive the switch, which is exactly the point. */
static void unchain(void)
{
    unsigned char v;
    v = seq_r(0x04); seq_w(0x04, (unsigned char)((v & ~0x08u) | 0x04u));
    v = gr_r(0x05);  gr_w(0x05, (unsigned char)(v & ~0x10u));
    v = gr_r(0x06);  gr_w(0x06, (unsigned char)(v & ~0x02u));
}

static void rechain(void)
{
    unsigned char v;
    v = seq_r(0x04); seq_w(0x04, (unsigned char)((v & ~0x04u) | 0x08u));
    v = gr_r(0x05);  gr_w(0x05, (unsigned char)(v | 0x10u));
    v = gr_r(0x06);  gr_w(0x06, (unsigned char)(v | 0x02u));
    seq_w(0x02, 0x0F);
}

/* ---- transitions --------------------------------------------------------- */

/* T1 — chain-4 fill, read back two ways without changing mode at all.
 *
 * The linear read is the baseline every later step is measured against.  The
 * planar read is not a mistake: in chain-4 the read map select still routes a
 * CPU read on real hardware, so the four planes are a defined answer — and it
 * is the one answer a directly-mapped aperture cannot give, because the guest's
 * load never reaches the card's read logic.  If this line differs while the
 * linear one agrees, that is what it means. */
static void t_chain4_readpaths(void)
{
    set_mode(0x13);
    fill_linear(32000u, 0x11);
    report("13h -> 13h linear      ", RB_LINEAR);
    report("13h -> 13h GR04 read-map", RB_PLANAR);
}

/* T0 — the font the firmware left in plane 2, before anything touches it.
 *
 * Both axes run the same disk on the same emulated card, but NOT the same
 * firmware: ours is SeaVGABIOS (clext), the oracle a real Cirrus GD5446 ROM.
 * The text font is exactly the thing firmware deposits at POST, so anything
 * that draws arbitrary bytes as glyphs inherits that difference — which is the
 * standing explanation for the text-mode CRC gaps.  Standing explanations
 * should be measured: read the font out and let the two numbers say. */
static void t_boot_font(void)
{
    seq_w(0x00, 0x01); seq_w(0x02, 0x04); seq_w(0x04, 0x06); seq_w(0x00, 0x03);
    gr_w(0x04, 0x02);  gr_w(0x05, 0x00);  gr_w(0x06, 0x04);
    g_noracle = 1;                       /* see g_noracle — the screen here is
                                          * the boot console, not our drawing */
    report("boot font plane2 (BIOS)  ", RB_PLANE2);
    seq_w(0x00, 0x01); seq_w(0x02, 0x03); seq_w(0x04, 0x03); seq_w(0x00, 0x03);
    gr_w(0x04, 0x00);  gr_w(0x05, 0x10);  gr_w(0x06, 0x0E);
}

/* T2 — chain-4 bytes read plane by plane after unchaining, with no mode set in
 * between.  This is the crossing that says where chain-4 really put them.
 *
 * The scrub matters.  Chain-4 only writes the plane offsets divisible by four —
 * that is the famous "mode 13h uses 64K of the 256K" — so a plane-by-plane read
 * also picks up offsets NOBODY in this scenario wrote, where each axis's VBIOS
 * left whatever it left.  Unchaining in place skips the BIOS mode set that would
 * have cleared them, so without a scrub this step compares two VBIOSes rather
 * than two emulations (T8 reads the same holes but gets a mode set, which is why
 * it agreed while this one did not).  So: zero the whole read window through the
 * planar path first, then chain up and fill. */
static void t_chain4_to_modex(void)
{
    set_mode(0x13);

    /* Whole window, not just the read window.  Scrubbing RB_LEN closed the
     * read-back channel and left the screen differing, because the scan-out
     * covers far more memory than the four 8 KB spans rb walks — the leftovers
     * outside it were still each axis's VBIOS. */
    unchain();
    scrub_planes();

    rechain();
    fill_linear(32000u, 0x22);
    unchain();
    report("13h -> modeX planar     ", RB_PLANAR);
}

/* T3 — the same crossing in reverse: per-plane writes, then rechained flat
 * reads.  A layout can be right in one direction and wrong in the other, so the
 * pair is not redundant. */
static void t_modex_to_chain4(void)
{
    set_mode(0x13);
    unchain();
    fill_planes(RB_LEN, 0x33);
    rechain();
    report("modeX -> 13h linear     ", RB_LINEAR);
}

/* T4 — POP Ctrl+Q, literally: graphics fill, then back to text.  The BIOS mode
 * set clears the text plane, so what is asked here is whether both axes come up
 * with the SAME text screen out of a card that was just holding a 256-colour
 * image — attribute planes, latches and font intact. */
static void t_graphics_to_text(void)
{
    set_mode(0x13);
    fill_linear(32000u, 0x44);
    set_mode(0x03);
    report("13h -> text 03h (clear) ", RB_TEXT);
}

/* T5 — the same return with the no-clear bit (AL bit 7), which is what an app
 * uses when it means to keep VRAM.  Now the text scanout decodes bytes that
 * were written as pixels: a pure cross-addressing read of the SAME memory. */
static void t_graphics_to_text_noclear(void)
{
    set_mode(0x13);
    fill_linear(32000u, 0x55);
    set_mode(0x83);
    /* The cells now hold arbitrary bytes, so every glyph in the font gets drawn
     * — which made this step a comparison of two ROM fonts.  Supply our own. */
    load_font_plane2(0x55u);
    report("13h -> text 03h no-clear", RB_TEXT);
}

/* T6 — round trip.  Text and back to graphics without clearing: does the
 * graphics content survive the excursion the same way on both axes?  This is
 * the shape of every app that pops up a text prompt mid-game. */
static void t_round_trip(void)
{
    set_mode(0x13);
    fill_linear(32000u, 0x66);
    set_mode(0x83);
    set_mode(0x93);
    report("13h -> text -> 13h      ", RB_LINEAR);
}

/* T7 — planar 16-colour written, packed 256-colour reading.  The two datapaths
 * that the engine ownership split treats differently, made to look at each
 * other's bytes. */
static void t_planar_to_packed(void)
{
    set_mode(0x12);
    fill_planes(RB_LEN, 0x77);
    set_mode(0x93);
    report("12h planar -> 13h linear", RB_LINEAR);
}

/* T8 — and the reverse. */
static void t_packed_to_planar(void)
{
    set_mode(0x13);
    fill_linear(32000u, 0x88);
    set_mode(0x92);
    report("13h -> 12h planar       ", RB_PLANAR);
}

/* T9 — font RAM: the BIOS's own cross-mode write.  Glyph bytes go into plane 2
 * through the graphics aperture with the sequencer re-pointed, then the text
 * scanout consumes them.  Character generator addressing is its own layout
 * question (it is not the pixel layout), and the HBIOS / 512-glyph paths that
 * have been buggy live here. */
static void t_font_ram(void)
{
    set_mode(0x03);
    load_font_plane2(0u);

    /* The channel that carries the answer here is the SCREEN: the glyphs just
     * written are what the text scanout now draws.  `rb` reads the character
     * cells, which this step did not touch — printed for completeness, and
     * expected to equal the plain text steps. */
    report("font pl2 -> text scanout", RB_TEXT);

    /* Re-enter the font window and read plane 2 back.  Same bytes, observed
     * from the other side of a full addressing round trip — text scanout
     * consumed them through the character generator, and the question is
     * whether they are still there byte for byte. */
    seq_w(0x00, 0x01); seq_w(0x02, 0x04); seq_w(0x04, 0x06); seq_w(0x00, 0x03);
    gr_w(0x04, 0x02);  gr_w(0x05, 0x00);  gr_w(0x06, 0x04);
    report("text -> font window pl2 ", RB_PLANAR);

    seq_w(0x00, 0x01); seq_w(0x02, 0x03); seq_w(0x04, 0x03); seq_w(0x00, 0x03);
    gr_w(0x04, 0x00);  gr_w(0x05, 0x10);  gr_w(0x06, 0x0E);
}

/* T10 — the Cirrus-specific crossing: packed SVGA (SR07 extension on) out to a
 * legacy VGA mode and back.  This is the boundary the current engine ownership
 * is drawn along, so it is the one a representation change is most likely to
 * move.  A card that rejects the VBE mode reports and skips — the line still
 * appears in the diff, saying so. */
static void t_svga_to_legacy(void)
{
    unsigned int rc;

    set_mode(0x03);
    rc = vbe_set_mode(0x101);            /* 640x480x256 packed */
    say(TAG); say("VBE 0101 rc="); hex(rc, 4); nl();
    if (rc != 0x004Fu) {
        say(TAG); say("packed SVGA unavailable — steps skipped"); nl();
        return;
    }
    /* The VBE mode set installs the ROM's default 256-colour palette, and the
     * palette is what turns identical VRAM into pixels — this step was reading
     * two ROMs' palettes, not two renderers. */
    dac_ramp();
    fill_linear(32000u, 0x99);
    /* 32000 bytes at 1 B/px = 50 rows of 640; the rest of the 480-row screen is
     * untouched VRAM and belongs to neither axis's emulation. */
    report_top("SVGA 101h -> window read", RB_LINEAR, 50u);

    /* Split the remaining SVGA difference in two.  0D proves the colour path is
     * innocent — the same VRAM and the same DAC ramp read back through mode 13h
     * agrees with the oracle — so what is left is either how ONE index becomes a
     * pixel in the packed renderer, or WHERE each pixel comes from.  A solid
     * fill answers that: if a single index over the same rows agrees, the colour
     * conversion is fine and the difference is spatial (pitch / start address);
     * if it still differs, it is the conversion. */
    {
        unsigned int i;
        for (i = 0; i < 32000u; i++)
            *(unsigned char far *)MK_FP(0xA000, i) = 0x2A;
        report_top("SVGA 101h solid index 2A", RB_LINEAR, 50u);
        /* Same screen, taller rectangle.  svgaimg proved the two axes render
         * this mode PIXEL-IDENTICALLY (307200 of 307200), so a CRC that still
         * differs is measuring differently, not drawing differently.  If one
         * axis honours the height and the other hashes the whole screen, these
         * two lines are equal on the second axis and unequal on the first —
         * which is the difference itself, printed. */
        report_top("SVGA 101h same frame h=100", RB_LINEAR, 100u);

        /* Same frame, same width — but the rectangle starts 16 rows DOWN.
         *
         * The presented frames for this exact state are pixel-identical on both
         * axes (svgasol, twice), yet the full-rect CRC differs and the bands put
         * that difference in row band 0 alone.  A top-band-only difference on an
         * identical picture is the signature of a rectangle ORIGIN that differs,
         * not of pixels: our unit tester shifts a request by the image origin
         * (img_yoffs) and 86Box by its own snapshot offsets, and if those两
         * conventions differ the top rows of the request land on different
         * source rows.  If this offset row agrees while y=0 does not, that is
         * the answer. */
        {
            unsigned long crc2 = 0;
            unsigned int  d2[8];
            ut_settle(4);
            if (ut_capture(0x01, d2) && ut_crc(d2[0], 32u, 0, 16, &crc2)) {
                say(TAG); hex(++g_n, 2);
                say(" SVGA rect y=16 h=32     ");
                say(" rb=00000000");
                say(" "); hex(d2[0], 4); say("x"); hex(32u, 4);
                say(" crc="); hex(crc2, 8); nl();
            }
        }
    }

    /* A uniform field cannot differ by pitch or start address — any spatial
     * mapping of a constant is the same constant — so the remaining SVGA
     * difference is the INDEX->COLOUR step.  Print the two things that step
     * depends on, straight from the card: the PEL mask and the DAC entry the
     * fill selects.  If both axes report the same numbers, the registers agree
     * and the conversion in our packed renderer is what differs; if they do
     * not, the difference is upstream in register state. */
    {
        unsigned char r, g, b;
        out_byte(0x3C7, 0x2A);
        r = in_byte(0x3C9); g = in_byte(0x3C9); b = in_byte(0x3C9);
        say(TAG); say("pelmask="); hex(in_byte(0x3C6), 2);
        say(" dac2A="); hex(r, 2); say(" "); hex(g, 2); say(" "); hex(b, 2);
        /* If the colour inputs match but the screen does not, what is left is
         * WHERE the 50 rows read from — start address and pitch, both of them
         * programmed by whichever VBIOS served the VBE mode set.  clhicol.c
         * already found exactly this at 24bpp (our clext packs tight, the real
         * ROM pads), so print them and see. */
        out_byte(0x3D4, 0x0C); say(" CR0C="); hex(in_byte(0x3D5), 2);
        out_byte(0x3D4, 0x0D); say(" CR0D="); hex(in_byte(0x3D5), 2);
        out_byte(0x3D4, 0x13); say(" CR13="); hex(in_byte(0x3D5), 2);
        out_byte(0x3D4, 0x1B); say(" CR1B="); hex(in_byte(0x3D5), 2);
        nl();
    }

    set_mode(0x93);                /* legacy 13h, no clear */
    report("SVGA 101h -> 13h linear ", RB_LINEAR);

    /* Bit 15 = do not clear.  A card that refuses it must refuse it on both
     * axes, so the return code is printed rather than turned into a silent
     * skip — an absent line reads as "nothing to see here", which is the one
     * thing a verifier must never say for itself. */
    rc = vbe_set_mode(0x4101);
    say(TAG); say("VBE 4101 (no-clear) rc="); hex(rc, 4); nl();
    if (rc == 0x004Fu)
        report("13h -> SVGA 101h no-clr ", RB_LINEAR);
}

/* T11 — CGA graphics (mode 04h, shift_reg==1), the last mode still living in the
 * legacy plane-separated store: the interleaved engine does not own it because
 * no interleaved reader exists for it yet.  Measuring it before writing that
 * reader is the point — these three steps say what the gap actually is, and they
 * are also what will say it is closed.
 *
 * The window is 0xB800 with the two scanline banks interleaved, so the read-back
 * walks it flat (RB_CGAB8); the crossings then look at the same bytes from a
 * 256-colour mode and back. */
static void t_cga(void)
{
    unsigned int i;

    set_mode(0x04);
    for (i = 0; i < RB_LEN; i++)
        *(unsigned char far *)MK_FP(0xB800, i) =
            (unsigned char)((i * 13u + (i >> 6) * 7u + 0xAAu) | 1u);
    report("04h CGA fill -> CGA read", RB_CGAB8);

    set_mode(0x93);            /* to 256-colour, keep memory */
    report("04h CGA -> 13h linear   ", RB_LINEAR);

    set_mode(0x13);
    fill_linear(32000u, 0xBBu);
    set_mode(0x84);            /* back to CGA, keep memory */
    report("13h -> 04h CGA read     ", RB_CGAB8);
}

/* T13 — turn the display off and bring it back.
 *
 * This is a transition like any other in this file, except that what crosses is
 * not the addressing but whether the scan-out is running at all.  Every legacy
 * mode set is bracketed by it: SR01 bit5 off, program, SR01 bit5 on; and the
 * register walks inside are themselves bracketed by SR00's sequencer reset.
 *
 * What it caught: our screen came back BLACK and stayed black.  Blanking zeroes
 * the surface, and the text renderer only repaints cells that differ from its
 * snapshot of the last frame — a snapshot describing the frame the blank had
 * just destroyed.  So after the blank lifted, every cell "matched" and nothing
 * was ever painted again (b8probe.c, step 0D: one stale glyph on black).  86Box
 * forces a full redraw at exactly this edge (fullchange = 3, vid_svga.c:328).
 *
 * The SR00 half is here for the other side of the same finding: we used to
 * count the sequencer resets as a blank signal, which neither reference does,
 * and a renderer sampling at 60 Hz turns a two-OUT window into a whole black
 * frame that no display ever shows. */
static void t_blank_cycle(void)
{
    set_mode(0x03);
    pat_span(0xB800, 0, 160u * 25u, 160u, PAT_TEXT, 0u);
    report("text, display on        ", RB_TEXT);

    seq_w(0x01, (unsigned char)(seq_r(0x01) | 0x20u));
    g_noracle = 1;                       /* see g_noracle — 86Box collapses the
                                          * raster to 80x400 while blanked */
    report("  SR01 b5 screen OFF    ", RB_TEXT);

    seq_w(0x01, (unsigned char)(seq_r(0x01) & ~0x20u));
    report("  SR01 b5 screen ON     ", RB_TEXT);

    seq_w(0x00, 0x01);
    report("  SR00 sequencer reset  ", RB_TEXT);

    seq_w(0x00, 0x03);
    report("  SR00 sequencer run    ", RB_TEXT);
}

/* T14 — the aperture WINDOW itself, crossed.
 *
 * GR06[3:2] does not merely relocate the window; it decides what the card
 * decodes AT ALL.  With the 64K window at A0000 selected, 0xB8000 is nobody's
 * memory: a read is 0xFF off an undriven bus and a write goes nowhere (86Box
 * gd543x_recalc_mapping maps only the selected range).
 *
 * We trap all 128K in one static region instead of re-mapping, so that rule has
 * to be enforced at the trap — and it was not.  gd54xx_read/write send the
 * map==1 case down the BANKED path, which never consults svga_decode_addr, so
 * the dead window folded into a bank and reached VRAM: b8probe step 10 read
 * 0x00 out of the text page where the oracle read 0xFF, and the write side of
 * the same hole was worse — silent VRAM writes at an address the guest believes
 * is dead.  The second report is the one that catches that half: the text page
 * must come back UNCHANGED after being written through the dead window. */
static void t_window_decode(void)
{
    unsigned int i;

    set_mode(0x03);
    pat_span(0xB800, 0, 160u * 25u, 160u, PAT_TEXT, 0u);

    gr_w(0x06, 0x04);                    /* 64K at A0000 — B8000 undecoded */
    for (i = 0; i < 4000u; i++)
        *(volatile unsigned char far *)MK_FP(0xB800, i) = 0x5A;
    report("map1: text page dead    ", RB_TEXT);

    gr_w(0x06, 0x0E);                    /* back to the 32K text window */
    report("map3: text page intact  ", RB_TEXT);
}

int main(void)
{
    say(TAG); say("begin"); nl();
    g_ut = ut_arm();
    if (!g_ut) { say(TAG); say("no unit tester — screen CRCs skipped"); nl(); }

    t_boot_font();
    t_chain4_readpaths();
    t_chain4_to_modex();
    t_modex_to_chain4();
    t_graphics_to_text();
    t_graphics_to_text_noclear();
    t_round_trip();
    t_planar_to_packed();
    t_packed_to_planar();
    t_font_ram();
    t_svga_to_legacy();
    t_cga();
    /* Appended last on purpose: the row numbers are the golden's row identity,
     * so a new transition goes at the END and leaves every existing row where
     * the frozen oracle has it. */
    t_blank_cycle();
    t_window_decode();

    say(TAG); say("end"); nl();
    set_mode(0x03);
    {   /* say what the file write did, on the screen and in the log */
        unsigned int h = report_to_file("VGAREP.TXT", rep, rep_n);
        say(TAG); say("report file h="); hex(h, 4); nl();
    }
    flush_screen();
    return 0;
}
