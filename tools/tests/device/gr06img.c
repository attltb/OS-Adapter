/*
 * tools/tests/device/gr06img.c
 *
 * Hold the frame at the step where a_tb35's class 00 splits — GR06 bit 0, the
 * graphics-mode bit, applied over the B8000 window with text-mode CRTC timing.
 * Its twin clsbisec.c found the step; this one shows the picture.
 *
 * Originally: bisect a_tb35's class 00 — apply its registers ONE AT A TIME and take a CRC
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

#define TAG "[GR06IMG] "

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
    ut_settle(3);
    if (!ut_capture(0x01, dims)) { say("  FAIL capture"); nl(); return; }
    say(" "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
    if (ut_crc(dims[0], dims[1], 0, 0, &crc)) { say(" crc="); hex(crc, 8); }
    else                                       say("  FAIL crc");
    nl();
}

/* The same deterministic cells textimg paints, so a divergence here cannot be
 * "different content" — only different interpretation of it. */
static void paint_cells(void)
{
    unsigned int i, r, c;
    for (r = 0; r < 25u; r++)
        for (c = 0; c < 80u; c++) {
            unsigned int off = (r * 80u + c) * 2u;
            *(unsigned char far *)MK_FP(0xB800, off)     = ' ';
            *(unsigned char far *)MK_FP(0xB800, off + 1) = 0x07;
        }
    for (i = 0; i < 256u; i++) {
        unsigned int off = ((i / 16u) * 80u + (i % 16u) * 2u) * 2u;
        *(unsigned char far *)MK_FP(0xB800, off)     = (unsigned char)i;
        *(unsigned char far *)MK_FP(0xB800, off + 1) = 0x07;
    }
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

    /* Stop here and HOLD: this is the step where the two axes split
     * (ours 7CB72A75, oracle 6085C489, same reported geometry).  A CRC cannot
     * say whether that is different pixels or different out-of-range padding —
     * the unit tester hashes 4 bytes per pixel and feeds 00 00 00 FF for
     * coordinates outside the snapshot buffer, so buffer geometry enters the
     * number too.  Holding the frame lets the two PNGs answer it directly. */
    vga_freeze_blink();
    report_to_file("VGAREP.TXT", rep, rep_n);
    for (;;) ;
    return 0;
}
