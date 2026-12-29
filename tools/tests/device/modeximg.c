/*
 * tools/tests/device/modeximg.c
 *
 * Hold one unchained-256 (Mode X) frame on the screen so the two axes can be
 * compared as PICTURES.
 *
 * The app sweep leaves 24 rows where the two axes report different geometry —
 * ours 320x240, the oracle 640x400 — and every one of them also fails the CRC,
 * which is expected: a hash over a different rectangle cannot match even when
 * the pixels agree.  So the question is not "which number" but "is the image
 * the same".  svgaimg settled exactly that question for packed SVGA (identical
 * frames, differing CRC); this is its Mode X twin.
 *
 * The pattern is built so geometry is readable at a glance rather than hashed:
 *   - a 1-pixel grid every 16 px both ways: a wrong pitch shears it, a wrong
 *     width repeats or truncates it
 *   - a diagonal: any horizontal stretch changes its slope
 *   - a solid marker block in the top-left corner: fixes the origin
 *
 *   tools/verify-vga.sh modeximg     # then compare the two PNGs
 */

#include <i86.h>
#include "test_lib.h"

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

static void seq_w(unsigned char idx, unsigned char val)
{ out_byte(0x3C4, idx); out_byte(0x3C5, val); }
static unsigned char seq_r(unsigned char idx)
{ out_byte(0x3C4, idx); return in_byte(0x3C5); }
static void gr_w(unsigned char idx, unsigned char val)
{ out_byte(0x3CE, idx); out_byte(0x3CF, val); }
static unsigned char gr_r(unsigned char idx)
{ out_byte(0x3CE, idx); return in_byte(0x3CF); }
static void crtc_w(unsigned char idx, unsigned char val)
{ out_byte(0x3D4, idx); out_byte(0x3D5, val); }
static unsigned char crtc_r(unsigned char idx)
{ out_byte(0x3D4, idx); return in_byte(0x3D5); }

#define W 320u
#define H 240u

/* Mode X pixel (x,y): plane x&3, offset (y * W/4) + (x >> 2). */
static void px(unsigned int x, unsigned int y, unsigned char c)
{
    seq_w(0x02, (unsigned char)(1u << (x & 3u)));
    *(unsigned char far *)MK_FP(0xA000, (unsigned int)(y * (W / 4u) + (x >> 2))) = c;
}

int main(void)
{
    unsigned int x, y;
    unsigned char v;

    int10_set_mode(0x13);

    /* Unchain, then the standard 320x240 vertical timing (Abrash's Mode X). */
    v = seq_r(0x04); seq_w(0x04, (unsigned char)((v & ~0x08u) | 0x04u));
    v = gr_r(0x05);  gr_w(0x05, (unsigned char)(v & ~0x10u));
    v = gr_r(0x06);  gr_w(0x06, (unsigned char)(v & ~0x02u));

    crtc_w(0x11, (unsigned char)(crtc_r(0x11) & 0x7Fu));   /* unprotect CR0-7 */
    crtc_w(0x06, 0x0D);        /* vertical total */
    crtc_w(0x07, 0x3E);        /* overflow */
    crtc_w(0x10, 0xEA);        /* vretrace start */
    crtc_w(0x11, 0x8C);        /* vretrace end + protect */
    crtc_w(0x12, 0xDF);        /* vdisplay end = 239 */
    crtc_w(0x15, 0xE7);        /* vblank start */
    crtc_w(0x16, 0x06);        /* vblank end */

    /* Background + grid + diagonal + origin marker. */
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            unsigned char c = 0x01;                       /* background      */
            if ((x % 16u) == 0u || (y % 16u) == 0u) c = 0x0F;  /* grid        */
            if (x == y) c = 0x0C;                          /* diagonal       */
            if (x < 16u && y < 16u) c = 0x2A;              /* origin block   */
            px(x, y, c);
        }

    seq_w(0x02, 0x0F);
    for (;;) ;      /* hold the frame */
    return 0;
}
