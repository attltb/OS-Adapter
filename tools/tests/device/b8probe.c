/*
 * tools/tests/device/b8probe.c
 *
 * Does a plain write to the text page reach OUR screen?
 *
 * WHY THIS BINARY EXISTS.  vgatrans 01 turned up something that is not about
 * transitions at all: a loop inserted before the first scenario that filled
 * B800:0 with 4000 bytes changed nothing in our screen CRC — spaces or 'X',
 * the number stayed put — while the oracle's screen cleared.  That row is
 * flaky on our axis, so it could not judge anything, and the change was
 * reverted.  (docs/device/DESIGN-VGA-VERIFIER.md «그 밖의 시나리오·프로브» lists
 * this probe.)
 *
 * This is the dedicated minimal repro that row asked for.  It does the write
 * and nothing else, and it prints BOTH channels at every step so the three
 * standing hypotheses separate on one run:
 *
 *   1. the write was dropped in the aperture decode (GR06 map != 3).  Then the
 *      read-back does NOT show what we wrote — it shows the banner, or 0xFF.
 *      GR06 is printed at every step, so this needs no second run.
 *   2. the write landed in a layout the renderer does not read.  Then the
 *      read-back DOES show what we wrote and the screen does not follow.
 *   3. the capture ran ahead of the renderer (our renderer is on a host ~60 Hz
 *      timer while the guest's only clock is the emulated 0x3DA).  Then a
 *      second capture, taken after another settle with nothing written in
 *      between, differs from the first — which is what crc2 is for.
 *
 * Flakiness comes first (feedback_check_flakiness_before_snapshot): every step
 * is done twice with the same content, so a value that moves between two
 * identical steps of ONE run says "this cannot judge" before any cross-axis
 * comparison is attempted.
 *
 *   tools/prun.sh start experiments/ini/video/b8probe.ini      # ours
 *   tools/verify-vga.sh b8probe                                # both axes
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rb.h"
#include "vga_stab.h"
#include "vga_rep.h"
#include "vga_dump.h"

#define TAG "[B8PROBE] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

/* ---- buffered report (86Box has no 0xE9 console; the screen is the output) */

static char rep[4096];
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

static unsigned char gr_r(unsigned char idx)
{ out_byte(0x3CE, idx); return in_byte(0x3CF); }
static unsigned char seq_r(unsigned char idx)
{ out_byte(0x3C4, idx); return in_byte(0x3C5); }
static void gr_w(unsigned char idx, unsigned char val)
{ out_byte(0x3CE, idx); out_byte(0x3CF, val); }
static void seq_w(unsigned char idx, unsigned char val)
{ out_byte(0x3C4, idx); out_byte(0x3C5, val); }

static int g_ut;
static unsigned int g_n;

/* One step = optional fill, then both channels.
 *
 * The register line is printed BEFORE the fill and read back AFTER it, because
 * hypothesis 1 is about the state the write saw, and a step that changed it
 * would otherwise be indistinguishable from one that never had it. */
static void step(const char *what, int do_fill, unsigned char ch, unsigned char at)
{
    unsigned long crc = 0, crc2 = 0;
    unsigned int dims[8];
    unsigned char g6, g5, g4, s2, s4;

    g6 = gr_r(0x06); g5 = gr_r(0x05); g4 = gr_r(0x04);
    s2 = seq_r(0x02); s4 = seq_r(0x04);

    if (do_fill) {
        volatile unsigned char far *p = (volatile unsigned char far *)MK_FP(0xB800u, 0);
        unsigned int i;
        for (i = 0; i < 2000u; i++) { p[i * 2u] = ch; p[i * 2u + 1u] = at; }
    }

    vga_freeze_blink();

    say(TAG); hex(++g_n, 2); say(" "); say(what);
    say(" gr06="); hex(g6, 2);
    say(" gr05="); hex(g5, 2);
    say(" gr04="); hex(g4, 2);
    say(" sr02="); hex(s2, 2);
    say(" sr04="); hex(s4, 2);

    /* The two bytes the guest can point at, beside the hash of all 4000.  A CRC
     * that fails to move says only "not what I wrote"; these say what IS there,
     * and that is the whole discriminator between hypothesis 1 and 2. */
    {
        volatile unsigned char far *p = (volatile unsigned char far *)MK_FP(0xB800u, 0);
        say(" b0="); hex(p[0], 2); hex(p[1], 2);
    }
    say(" rb="); hex(rb_crc(RB_TEXT, RB_LEN), 8);

    if (!g_ut) { say("  (no unit tester)"); nl(); return; }

    ut_settle(12);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say(" "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");

    /* Second capture, nothing written in between.  If it differs from the
     * first, the frame the first one hashed was not yet the frame the guest
     * had drawn — hypothesis 3, and every CRC in this file is then a race. */
    ut_settle(12);
    if (ut_capture(0x01, dims) && ut_crc(dims[0], dims[1], 0, 0, &crc2)) {
        say(" crc2="); hex(crc2, 8);
        if (crc2 != crc) say(" *RACE*");
    }
    nl();
    /* The frame the SECOND capture hashed — vga_dump.h does not re-capture, so
     * the picture and the number beside it always show the same screen. */
    vga_dump_frame(g_n, dims);
}

int main(void)
{
    say(TAG); say("begin"); nl();
    g_ut = ut_arm();
    if (!g_ut) { say(TAG); say("no unit tester — screen CRCs skipped"); nl(); }

    /* No mode set anywhere in this file.  The point is the state DOS leaves —
     * the same state vgatrans 01 was in when the loop did nothing. */
    step("as DOS left it ", 0, 0, 0);
    step("as DOS left it ", 0, 0, 0);   /* flakiness of the untouched screen */

    step("fill 'X' at 07 ", 1, 'X', 0x07);
    step("fill 'X' at 07 ", 1, 'X', 0x07);   /* identical content, twice */

    step("fill ' ' at 07 ", 1, ' ', 0x07);
    step("fill ' ' at 07 ", 1, ' ', 0x07);

    step("fill 'Y' at 1F ", 1, 'Y', 0x1F);
    step("no write again ", 0, 0, 0);

    /* ---- the state vgatrans 01 captures in -------------------------------
     *
     * The steps above answer the question as asked and the answer is "yes, the
     * write reaches the screen".  So whatever made the same loop invisible in
     * vgatrans is NOT the write — it is the register state the report is taken
     * under.  vgatrans 01 is t_boot_font()'s report, and that function puts the
     * card in the plane-2 FONT WINDOW first:
     *
     *   SR00=01 (sync reset) SR02=04 (map mask plane 2) SR04=06 (odd/even chain
     *   off, extended memory) SR00=03  GR04=02 (read map 2) GR05=00 GR06=04
     *   (map 1 = A0000-AFFFF, i.e. the text window is not even decoded)
     *
     * None of that should change what a TEXT scan-out draws — the CRTC is still
     * in mode 03h and the characters are where they were.  If our screen goes
     * back to showing the banner here, the renderer is consulting write-path
     * state (SR04's odd/even chain, GR06's window) when it fetches, and the
     * fill from the step before is still sitting in VRAM untouched.
     *
     * Applied ONE REGISTER PER STEP, as clsbisec does, so the step that moves
     * the CRC names the register instead of the sequence. */
    step("fill 'Z' at 07 ", 1, 'Z', 0x07);

    seq_w(0x00, 0x01);  step("  SR00=01 syncrst", 0, 0, 0);
    seq_w(0x02, 0x04);  step("  SR02=04 mask=p2", 0, 0, 0);
    seq_w(0x04, 0x06);  step("  SR04=06 oe off ", 0, 0, 0);
    seq_w(0x00, 0x03);  step("  SR00=03 run    ", 0, 0, 0);
    gr_w(0x04, 0x02);   step("  GR04=02 rdmap2 ", 0, 0, 0);
    gr_w(0x05, 0x00);   step("  GR05=00        ", 0, 0, 0);
    gr_w(0x06, 0x04);   step("  GR06=04 map1   ", 0, 0, 0);

    /* t_boot_font's restore, same order.  If the CRC comes back to the 'Z'
     * screen, nothing was lost — the fetch was just looking elsewhere. */
    seq_w(0x00, 0x01); seq_w(0x02, 0x03); seq_w(0x04, 0x03); seq_w(0x00, 0x03);
    gr_w(0x04, 0x00);  gr_w(0x05, 0x10);  gr_w(0x06, 0x0E);
    step("restored text  ", 0, 0, 0);

    say(TAG); say("end"); nl();
    {
        unsigned int h = report_to_file("VGAREP.TXT", rep, rep_n);
        say(TAG); say("report file h="); hex(h, 4); nl();
    }
    flush_screen();
    return 0;
}
