/*
 * tools/tests/device/textimg.c
 *
 * Hold one deterministic TEXT screen so the two axes can be compared as
 * pictures instead of hashes.
 *
 * a_tb35's biggest class — arbitrary bytes written into character cells at
 * B8000 — still differs after everything else was ruled out: same VRAM (the
 * read-back channel agrees), same geometry, same font (plane-2 read-back
 * 180EA7DD on both), and now the same firmware (ini video_bios = real).  What
 * is left is how the two renderers turn a cell into pixels, and a CRC cannot
 * say which part of that differs.  A frame can.
 *
 * The screen is laid out so the answer is readable:
 *   rows 0-15   every character code 0x00-0xFF at attribute 0x07
 *               -> a glyph-shape difference shows as specific cells
 *   rows 16-19  one character (0xDB, full block) across all 256 attributes
 *               -> a colour/blink/intensity difference shows as bands
 *   rows 20-22  the line-drawing range 0xB3-0xDA at 0x07
 *               -> the 9th-column rule (those codes replicate column 8)
 *               shows as broken/continuous box lines
 *
 *   tools/verify-vga.sh textimg     # then compare the two PNGs
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_stab.h"
#include "vga_rep.h"

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

static void cell(unsigned int row, unsigned int col,
                 unsigned char ch, unsigned char attr)
{
    unsigned int off = (row * 80u + col) * 2u;
    *(unsigned char far *)MK_FP(0xB800, off)     = ch;
    *(unsigned char far *)MK_FP(0xB800, off + 1) = attr;
}

int main(void)
{
    unsigned int r, c, i;

    int10_set_mode(0x03);

    for (r = 0; r < 25u; r++)
        for (c = 0; c < 80u; c++)
            cell(r, c, ' ', 0x07);

    /* Every code, 16 per row. */
    for (i = 0; i < 256u; i++)
        cell(i / 16u, (i % 16u) * 2u, (unsigned char)i, 0x07);

    /* Every attribute against one solid glyph. */
    for (i = 0; i < 256u; i++)
        cell(16u + i / 64u, i % 64u, 0xDB, (unsigned char)i);

    /* The line-drawing range, where the 9th column is replicated. */
    for (i = 0xB3u; i <= 0xDAu; i++)
        cell(20u + (i - 0xB3u) / 40u, (i - 0xB3u) % 40u, (unsigned char)i, 0x07);

    /* Freeze cursor + character blink so the frame is a function of the
     * scenario and not of when it was captured (vga_stab.h). */
    vga_freeze_blink();

    /* Take the unit tester's CRC of the very frame that is on screen.  The
     * screenshots of this binary are pixel-identical across the two axes, so if
     * these two numbers differ, the disagreement is in what the two Unit
     * Testers HASH — not in what either emulator draws.  That would be the
     * second instance of the same thing (packed SVGA was the first), and it
     * decides whether the crc column can be a verdict at all. */
    {
        unsigned long crc = 0;
        unsigned int dims[8];
        if (ut_arm()) {
            ut_settle(3);
            if (ut_capture(0x01, dims) && ut_crc(dims[0], dims[1], 0, 0, &crc)) {
                unsigned int i;
                static char line[64];
                static const char H[] = "0123456789ABCDEF";
                unsigned int n = 0;
                const char *tag = "[TEXTIMG] crc=";
                while (tag[n]) { line[n] = tag[n]; n++; }
                for (i = 0; i < 8u; i++)
                    line[n++] = H[(unsigned int)((crc >> ((7u - i) * 4u)) & 0xF)];
                line[n++] = '\n'; line[n] = 0;
                for (i = 0; i < n; i++) log_char(line[i]);
                report_to_file("VGAREP.TXT", line, n);
            }
        }
    }

    for (;;) ;      /* hold the frame */
    return 0;
}
