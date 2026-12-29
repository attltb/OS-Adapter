/*
 * tools/tests/device/clhires.c
 *
 * Cirrus 8bpp modes that are scanned out at the 16bpp dot rate — 1152x864
 * (VESA 0x7C) and 1600x1200 (0x7B).  Sets the mode, paints a ruler, and HOLDS,
 * so both axes can be photographed at the same point.
 *
 * WHY A FIXTURE AND NOT WINDOWS.  The defect was found through the Win3.1
 * Cirrus driver at 1152x864x256, which means booting Windows, opening WinMode,
 * choosing a resolution and restarting — a GUI dance that cannot be driven
 * blind and that bakes the answer into a saved master.  The mode is reachable
 * from DOS with two INT 10h calls, and that is all the defect needs.
 *
 * WHAT TO LOOK AT.  The captured image's own WIDTH is the measurement: 86Box
 * sizes its window to (hdisp x dispend), so a correct 0x7C run is 1152 wide and
 * a broken one is 576.  The ruler makes the failure legible without measuring —
 * bars are 16 pixels wide, so if the scan-out doubles pixels they come out 32
 * wide and only half the pattern fits.  The last bar before the right edge is
 * solid white: if it is missing, the right half of the line is not being
 * scanned at all.
 *
 * Background: the card reaches 1152 dots from 72 character clocks by emitting
 * TWO pixels per clock — SR07 says BPP_16 while the hidden DAC stays out of a
 * hicolour mode (measured on the real GD5446 ROM: SR07=0x07, HDR=0x4a, against
 * HDR=0xc1 for a genuine 800x600x16).  Emulators that derive the width from the
 * character count alone land on half of it.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[CLHIRES] "

/* Mode under test.  0x7C = 1152x864x8; rebuild with 0x7B for 1600x1200x8,
 * which is the same defect one resolution up. */
#ifndef CLHIRES_MODE
#define CLHIRES_MODE 0x007Cu
#endif
#ifndef CLHIRES_WIDTH
#define CLHIRES_WIDTH 1152u
#endif

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

/* Cirrus bank register: GR09 selects the 64KB granule visible at 0xA0000.
 * The mode set leaves 4KB granularity (GR0B bit5 clear) on a framebuffer this
 * size, so one bank step is 4KB — but only the first rows are painted here, so
 * bank 0 alone is enough and the granularity does not matter. */
static void put_row(unsigned int y, unsigned int pitch)
{
    unsigned char far *fb = (unsigned char far *)MK_FP(0xA000, 0);
    unsigned long off = (unsigned long)y * pitch;
    unsigned int  x;

    if (off + CLHIRES_WIDTH > 0xFFFFuL)     /* stay inside bank 0 */
        return;
    for (x = 0; x < CLHIRES_WIDTH; x++) {
        unsigned char c;
        if (x >= CLHIRES_WIDTH - 16u)
            c = 0x0F;                        /* right-edge marker: solid white */
        else
            c = (unsigned char)(((x >> 4) & 7u) + 1u);   /* 16px bars, 7 colours */
        fb[(unsigned int)(off + x)] = c;
    }
}

int main(void)
{
    unsigned int rc, y;

    log_str(TAG); log_str("set mode="); log_hex16(CLHIRES_MODE); log_nl();
    rc = vbe_set_mode(CLHIRES_MODE);
    log_str(TAG); log_str("rc="); log_hex16(rc); log_nl();
    if (rc != 0x004Fu) {
        log_str(TAG); log_str("mode refused — nothing to see"); log_nl();
        return 1;
    }

    /* Pitch = width for these 8bpp modes (the ROM programs CR13 to match).
     * Painting only the top rows keeps everything inside bank 0. */
    for (y = 0; y < 48u; y++)
        put_row(y, CLHIRES_WIDTH);

    log_str(TAG); log_str("held — capture now"); log_nl();
    for (;;) { }                              /* hold the frame for both axes */
}
