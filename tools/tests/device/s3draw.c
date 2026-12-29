/*
 * tools/tests/device/s3draw.c
 *
 * OS Adapter — S3 SVGA 8bpp render verification vehicle.
 *
 * Sets VBE mode 0x101 (640x480x8, banked) via the VBIOS, loads a known
 * 3-3-2 palette, and paints a 16x16 diagonal colour-block pattern into the
 * first bank (0xA000:0000, ~102 scanlines) — NO bank switching, so the fill
 * always lands correctly regardless of whether S3 banking is emulated yet.
 * Then it stays in the mode forever (no mode-3 restore) so a host screenshot
 * shows the scan-out.
 *
 * Verifies the S3 8bpp scan-out path:
 *   - correct dimensions / palette  → blocks are the right colours
 *   - correct byte stride (640)     → the diagonal blocks stay square;
 *                                     a wrong stride shears them.
 *
 * On the S3 card, mode 0x101 is serviced by the real S3 VBIOS (programs S3
 * hardware).  Until the S3 8bpp render lands, the screen is black — that is
 * this vehicle's job: re-run after each render increment to eyeball progress.
 *
 * Reports via 0xE9 LOG (test_lib).  TESTTAG "[S3DRAW]".  Does NOT halt — it
 * spins so the render keeps scanning; the operator screenshots then stops.
 */

#include <i86.h>            /* MK_FP */
#include <conio.h>          /* outp */
#include "test_lib.h"

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

/* AX=4F05h BH=0 (set) BL=0 (window A) DX=window# (64KB units for mode 0x101). */
extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = \
    "mov ax, 4F05h" "xor bx, bx" "int 10h" parm [dx] value [ax] modify [bx];

#define TAG "[S3DRAW] "

/* Mode under test — flip these to verify a resolution.
 *   0x101 = 640x480x8   0x103 = 800x600x8   0x105 = 1024x768x8 */
#define S3_MODE  0x101u
#define FBW      640u
#define FBH      480u

int main(void)
{
    unsigned int rc, x, y;
    unsigned char far *fb;
    unsigned int off;

    log_str(TAG); log_str("begin\n");

    /* 1. Set the VBE mode under test (banked, no LFB). */
    rc = vbe_set_mode(S3_MODE);
    log_str(TAG); log_str("set_mode="); log_hex16(S3_MODE);
    log_str(" rc="); log_hex16(rc); log_nl();

    /* 2. Load a 3-3-2 RGB palette (6-bit DAC) so pixel value -> distinct
     *    colour: bits 7:5 = R, 4:2 = G, 1:0 = B. */
    outp(0x3C8, 0);
    for (x = 0; x < 256; x++) {
        outp(0x3C9, (unsigned char)((x & 0xE0) >> 2));   /* R (0..56) */
        outp(0x3C9, (unsigned char)((x & 0x1C) << 1));   /* G (0..56) */
        outp(0x3C9, (unsigned char)((x & 0x03) << 4));   /* B (0..48) */
    }

    /* 3. Paint the whole 640x480 framebuffer via 4F05 bank switching.
     *    Pattern = ((x>>4)+(y>>4)) → 16x16 diagonal colour blocks.  The
     *    64KB window (0xA000:0) is remapped per bank by the S3 CR6A hook. */
    fb = (unsigned char far *)MK_FP(0xA000, 0);
    {
        unsigned long abs = 0;
        int cur_bank = -1;
        for (y = 0; y < FBH; y++) {
            for (x = 0; x < FBW; x++) {
                unsigned int bank = (unsigned int)(abs >> 16);
                if ((int)bank != cur_bank) { vbe_set_window(bank); cur_bank = (int)bank; }
                off = (unsigned int)(abs & 0xFFFF);
                fb[off] = (unsigned char)(((x >> 4) + (y >> 4)) & 0xFF);
                abs++;
            }
        }
    }

    log_str(TAG); log_str("drawn_full staying\n");

    /* 4. Stay in the mode so the host render keeps scanning the pattern. */
    for (;;) { /* spin */ }

    return 0;
}
