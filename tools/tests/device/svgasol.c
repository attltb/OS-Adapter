/*
 * tools/tests/device/svgasol.c
 *
 * Reproduce vgatrans step 0E exactly and HOLD it: VBE 101h, our own DAC ramp,
 * a pattern fill, then a SOLID index-0x2A fill over the same 50 rows.
 *
 * The band CRCs say that step differs only in row band 0 — the top quarter of
 * the 50-row rectangle — with every column band differing.  A uniform field
 * cannot differ locally unless something about WHERE it lands differs, so this
 * puts the frame itself side by side.
 *
 * svgaimg (a grid pattern in the same mode) came out pixel-identical, so
 * whatever this is, it is not "packed SVGA renders differently" in general —
 * it is something this sequence does.  That is the point of reproducing the
 * sequence rather than the mode.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_stab.h"

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

int main(void)
{
    unsigned int i;

    int10_set_mode(0x03);
    if (vbe_set_mode(0x101) != 0x004Fu) { for (;;) ; }

    /* Our own palette, as the scenario does. */
    out_byte(0x3C8, 0);
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, (unsigned char)(i & 0x3Fu));
        out_byte(0x3C9, (unsigned char)((i * 3u) & 0x3Fu));
        out_byte(0x3C9, (unsigned char)(63u - (i & 0x3Fu)));
    }

    /* Step 0D's pattern fill … */
    for (i = 0; i < 32000u; i++)
        *(unsigned char far *)MK_FP(0xA000, i) =
            (unsigned char)((i * 13u + (i >> 6) * 7u + 0x99u) | 1u);

    /* … then step 0E's solid fill over the same span. */
    for (i = 0; i < 32000u; i++)
        *(unsigned char far *)MK_FP(0xA000, i) = 0x2A;

    /* What the real step does between the fill and the capture, added one at a
     * time: the blink freeze first.  It decides "is this text?" from GR06 bit0,
     * and a VBE mode may leave that bit clear — in which case it writes CRTC
     * 0x0A and AR10 while the card is in a graphics mode. */
    vga_freeze_blink();

    /* …and the read-back the report takes (8 KB out of the window). */
    {
        unsigned int i; volatile unsigned char far *p;
        unsigned long acc = 0;
        for (i = 0; i < 8192u; i++) {
            p = (volatile unsigned char far *)MK_FP(0xA000, i);
            acc += *p;
        }
        (void)acc;
    }

    for (;;) ;
    return 0;
}
