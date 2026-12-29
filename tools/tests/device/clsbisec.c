/*
 * tools/tests/device/clsbisec.c
 *
 * Bisect a_tb35's class 00 — apply its registers ONE AT A TIME and take a CRC
 * after each, so the first step that diverges names the register.
 *
 * That class (`wm0 chainOE map=3 mask=3 bm=ff`, span B8000..BFFFF) is the last
 * text-side gap against the oracle, and everything around it has been cleared:
 *   - the text renderer      — textimg is PIXEL-identical on both axes
 *   - the font               — plane-2 read-back 180EA7DD on both
 *   - the firmware           — same ROM now (ini video_bios = real)
 *   - the unit tester        — same CRC for that identical frame
 *   - VRAM                   — the read-back channel already agrees
 * What is left is the register state appscen puts the card in before it paints,
 * so this walks that state in the same order apply_class() does.
 *
 * Note what step 4 does: appscen writes GR06 as ((mapmode & 3) << 2) | 0x01 —
 * bit 0 is GRAPHICS mode.  So a "text" class is actually painted with the card
 * in graphics mode over the B8000 window, which is a state no real text app
 * produces.  If the split is there, that is the finding.
 *
 *   tools/verify-vga.sh clsbisec
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_stab.h"
#include "vga_rep.h"
#include "vga_dump.h"
#include "vga_pat.h"

#define TAG "[CLSBISEC] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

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

static void seq_w(unsigned char i, unsigned char v)
{ out_byte(0x3C4, i); out_byte(0x3C5, v); }
static unsigned char seq_r(unsigned char i)
{ out_byte(0x3C4, i); return in_byte(0x3C5); }
static void gr_w(unsigned char i, unsigned char v)
{ out_byte(0x3CE, i); out_byte(0x3CF, v); }

static int g_ut;
static unsigned int g_n;

static void step(const char *what)
{
    unsigned long crc = 0;
    unsigned int dims[8];

    vga_freeze_blink();
    say(TAG); hex(++g_n, 2); say(" "); say(what);
    if (!g_ut) { say("  (no unit tester)"); nl(); return; }
    /* 12, not 3.  A register write that changes the timing chain — GR06 bit0
     * here — leaves the next frames drawn against a raster still settling, and
     * BOTH axes show it: the oracle reported one value at step 05 and a
     * different, stable one from step 06 on with no scan-out register changed
     * in between.  Three retraces caught the transient and froze it into the
     * golden.  vgamset learned the same number the same way. */
    ut_settle(12);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say(" "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");
    nl();
    /* Same capture the CRC above was taken from — see vga_dump.h. */
    vga_dump_frame(g_n, dims);
}

/* Fill the text page with position-derived cells.
 *
 * This used to write spaces everywhere and a 16x16 block of the 256 code points
 * in the corner — so 3/4 of the screen was blank and carried no test signal at
 * all, and the part that did was the same 256 bytes wherever it landed.  Now
 * every cell's character and attribute come from its position, with rulers down
 * column 0 and along row 0 that a human reads directly (vga_pat.h).
 *
 * The classes below then reinterpret this same page as graphics, which is the
 * whole point of the scenario: identical content, different interpretation. */
static void paint_cells(void)
{
    pat_setup(80u, 25u, 1u);
    pat_span(0xB800, 0, 160u * 25u, 160u, PAT_TEXT, 0u);
}

int main(void)
{
    say(TAG); say("begin"); nl();
    g_ut = ut_arm();

    int10_set_mode(0x03);
    paint_cells();
    step("baseline text 03h      ");

    /* a_tb35 class 00: chain4=0 oe=0 wm=0 shift=0 rdmode=0 mapmode=3
     *                  mask=3 sr=0 esr=0 rot=0 rop=0 bm=ff
     * applied in apply_class()'s order, one register per step. */
    seq_w(0x04, (unsigned char)(seq_r(0x04) & ~0x0Cu));   /* chain4=0, oe=0 */
    step("SR04 chain4=0 oe=0     ");

    seq_w(0x02, 0x03);
    step("SR02 map mask = 3      ");

    gr_w(0x05, 0x10);            /* wm0, shift0, rdmode0, oe off => bit4 set */
    step("GR05 = 0x10            ");

    gr_w(0x06, (unsigned char)((3u << 2) | 0x01u));
    step("GR06 = 0x0D (map3+GFX!)");

    gr_w(0x00, 0x00); gr_w(0x01, 0x00);
    step("GR00/GR01 set-reset = 0");

    gr_w(0x03, 0x00);
    step("GR03 rotate/rop = 0    ");

    gr_w(0x08, 0xFF);
    step("GR08 bitmask = FF      ");

    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    report_to_file("VGAREP.TXT", rep, rep_n);
    flush_screen();
    return 0;
}
