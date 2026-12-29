/*
 * tools/tests/device/vlayout.c
 *
 * VRAM LAYOUT probe — prints BYTES, not a CRC.
 *
 * WHY.  The interleave migration rests on a claim about chain-4: that a byte
 * written at aperture offset `a` belongs to plane `a&3` at plane-offset `a>>2`,
 * which makes the plane-interleaved store vram[(off<<2)|plane] the identity for
 * chain-4 and so lets mode 13h keep its direct mapping.  The canonical
 * implementation says otherwise — 86Box writes chain-4 at ((a & 0xfffc) << 2)
 * with plane a&3, i.e. plane-offset `a & ~3`, and its renderer compensates with
 * the doubleword address remap.  Under that model three quarters of each plane
 * go unused in mode 13h, which is the well-known "mode 13h wastes 3/4 of VGA
 * memory" and the reason Mode X exists at all.
 *
 * A CRC cannot separate those two models; the bytes can.  So: fill chain-4 with
 * values that identify their own address, unchain WITHOUT a mode set (contents
 * survive), and print what each plane holds at the first few offsets.
 *
 *   plane-offset = a>>2  (identity)   plane 0: A0 A4 A8 AC ...
 *   plane-offset = a&~3  (86Box/HW)   plane 0: A0 00 00 00 A4 ...
 *
 * Run on both axes and read the two tables side by side:
 *   tools/prun.sh  start experiments/ini/video/vlayout.ini
 *   tools/86run.sh --config experiments/ini/video/vlayout.ini --headless
 *
 * The oracle's table is what the migration has to reproduce; ours is where we
 * are now.  Whatever they say, the answer decides whether chain-4 can stay
 * directly mapped — the two cannot both be true.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[VLAYOUT] "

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

static void seq_w(unsigned char idx, unsigned char val)
{ out_byte(0x3C4, idx); out_byte(0x3C5, val); }
static unsigned char seq_r(unsigned char idx)
{ out_byte(0x3C4, idx); return in_byte(0x3C5); }
static void gr_w(unsigned char idx, unsigned char val)
{ out_byte(0x3CE, idx); out_byte(0x3CF, val); }
static unsigned char gr_r(unsigned char idx)
{ out_byte(0x3CE, idx); return in_byte(0x3CF); }

/* Read 16 bytes of one plane and print them.  Read mode 0, GR04 = plane. */
static void dump_plane(unsigned int plane)
{
    unsigned int i;
    gr_w(0x04, (unsigned char)plane);
    gr_w(0x05, (unsigned char)(gr_r(0x05) & ~0x08u));      /* read mode 0 */
    say(TAG); say("plane "); hex(plane, 1); say(":");
    for (i = 0; i < 16u; i++) {
        say(" ");
        hex(*(volatile unsigned char far *)MK_FP(0xA000, i), 2);
    }
    nl();
}

int main(void)
{
    unsigned int i;
    unsigned char v;

    say(TAG); say("begin"); nl();

    /* Chain-4 (mode 13h).  Each byte says where it was written: A0+a. */
    int10_set_mode(0x13);
    for (i = 0; i < 32u; i++)
        *(unsigned char far *)MK_FP(0xA000, i) = (unsigned char)(0xA0u + i);

    say(TAG); say("wrote A000:00..1F = A0..BF in chain-4 (mode 13h)"); nl();

    /* Unchain in place — no mode set, so nothing is cleared and the bytes just
     * written are now addressed plane by plane. */
    v = seq_r(0x04); seq_w(0x04, (unsigned char)((v & ~0x08u) | 0x04u));
    v = gr_r(0x05);  gr_w(0x05, (unsigned char)(v & ~0x10u));
    v = gr_r(0x06);  gr_w(0x06, (unsigned char)(v & ~0x02u));

    say(TAG); say("unchained; reading planes at offsets 00..0F"); nl();
    say(TAG); say("identity model => plane0: A0 A4 A8 AC ..."); nl();
    say(TAG); say("hardware model => plane0: A0 00 00 00 A4 ..."); nl();

    for (i = 0; i < 4u; i++)
        dump_plane(i);

    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    flush_screen();
    return 0;
}
