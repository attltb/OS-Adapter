/*
 * tools/tests/device/svgaimg.c
 *
 * Leave one packed-SVGA frame on the screen and stop, so the two axes can be
 * PHOTOGRAPHED instead of hashed.
 *
 * vgatrans 0C has resisted three rounds of CRC reasoning: VRAM is identical
 * (the read-back channel agrees), the palette and PEL mask read back the same
 * on both axes (2A 3E 15 / FF), the display start and pitch registers are the
 * same (CR0C/0D=00, CR13=50, CR1B=22), the reported geometry is the same — and
 * a SOLID field of one index still hashes differently.  A number cannot say
 * what that looks like; a frame can.  This binary exists to produce one.
 *
 * The screen is deliberately not a flat colour: a solid band would hide a
 * shifted or repeated read.  Top half = index 0x2A everywhere (any difference
 * here is colour), bottom half = a per-row index ramp with a marker column
 * (any difference here is WHERE each row samples).
 *
 * It never returns to text — the run ends with the image up, so whatever the
 * harness screenshots at the end IS the frame under test.
 *
 *   tools/verify-vga.sh svgaimg     # then compare the two PNGs by eye
 */

#include <i86.h>
#include "test_lib.h"

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

#define WIDTH  640u
#define ROWS    50u          /* what fits in one 64K window without banking */

int main(void)
{
    unsigned int i, x, y;

    int10_set_mode(0x03);
    if (vbe_set_mode(0x101) != 0x004Fu) {
        /* Say so in text and stop; an empty screen would look like a crash. */
        int10_set_mode(0x03);
        log_char('N'); log_char('O'); log_char('V'); log_char('B'); log_char('E');
        for (;;) ;
    }

    /* Our own palette, so the ROM's default table is not part of the picture. */
    out_byte(0x3C8, 0);
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, (unsigned char)(i & 0x3Fu));
        out_byte(0x3C9, (unsigned char)((i * 3u) & 0x3Fu));
        out_byte(0x3C9, (unsigned char)(63u - (i & 0x3Fu)));
    }

    /* Top half: one index, so a colour difference shows as a different shade. */
    for (y = 0; y < ROWS / 2u; y++)
        for (x = 0; x < WIDTH; x++)
            *(unsigned char far *)MK_FP(0xA000, y * WIDTH + x) = 0x2A;

    /* Bottom half: index = row number, plus a bright marker every 64 columns.
     * Rows that sample the wrong offset come out the wrong shade; a wrong pitch
     * shears the marker columns instead of leaving them vertical. */
    for (y = ROWS / 2u; y < ROWS; y++)
        for (x = 0; x < WIDTH; x++)
            *(unsigned char far *)MK_FP(0xA000, y * WIDTH + x) =
                (unsigned char)((x % 64u == 0u) ? 0xFFu : (y * 4u));

    for (;;) ;      /* hold the frame */
    return 0;
}
