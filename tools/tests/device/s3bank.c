/*
 * tools/tests/device/s3bank.c
 *
 * OS Adapter — S3 "0xA0000 window stuck after enhanced mode" repro.
 *
 * Reproduces the Duke3D-quit corruption WITHOUT Duke3D or Korean DOS: the
 * hypothesis is that leaving an S3 enhanced VESA mode leaves the 0xA0000
 * bank window displaced (s3_update_bank only remaps on a CR6A write and is
 * gated on chain-4, so it never resets to bank 0 when enhanced mode ends).
 * A subsequent graphics mode that uses 0xA0000 (like the Korean DOS Hangul
 * screen) then writes into the wrong VRAM bank.
 *
 * Sequence:
 *   1. VBE mode 0x101 (640x480x8 enhanced)          — the "Duke3D" mode.
 *   2. 4F05 window -> a high bank; write a marker    — displaces 0xA0000.
 *   3. INT 10h mode 0x13 (320x200x8, uses 0xA0000)   — the "restore".
 *   4. palette + draw a diagonal block pattern to 0xA0000; spin.
 *
 * Verdict by screenshot:
 *   - clean 16x16 block pattern -> window reset to bank 0 (bug NOT repro'd)
 *   - garbage / no pattern       -> window stuck in the high bank (bug repro'd)
 *
 * Reports via 0xE9 LOG.  TESTTAG "[S3BANK]".
 */

#include <i86.h>            /* MK_FP */
#include <conio.h>          /* outp */
#include "test_lib.h"

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = \
    "mov ax, 4F05h" "xor bx, bx" "int 10h" parm [dx] value [ax] modify [bx];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = \
    "xor ah, ah" "int 10h" parm [al] modify [ax];

#define TAG "[S3BANK] "

/* Control toggle: 1 = skip the enhanced-mode + high-bank step (pure mode-13h
 * draw, should always show the pattern) to prove mode-13h render works. */
#define SKIP_BANK 0

int main(void)
{
    unsigned int rc, i, x, y;
    unsigned char far *fb;

    log_str(TAG); log_str("begin\n");

#if !SKIP_BANK
    /* 1. Enter enhanced VESA mode 0x101 (the "Duke3D" mode). */
    rc = vbe_set_mode(0x101);
    log_str(TAG); log_str("set_0101=rc="); log_hex16(rc); log_nl();

    /* 2. Displace the 0xA0000 window to a high bank (bank 4 = VRAM 256KB)
     *    and fill it — this is what a banked game leaves behind. */
    vbe_set_window(4);
    fb = (unsigned char far *)MK_FP(0xA000, 0);
    for (i = 0; i < 0x8000u; i++) fb[i] = 0x14;
    log_str(TAG); log_str("banked_hi\n");
#else
    (void)rc; (void)fb;
    log_str(TAG); log_str("control: no bank step\n");
#endif

    /* 3. Restore to a graphics mode that uses 0xA0000 (mode 13h). */
    int10_set_mode(0x13);
    log_str(TAG); log_str("mode13\n");

    /* 4. Palette + draw a diagonal block pattern into the mode-13h buffer. */
    outp(0x3C8, 0);
    for (i = 0; i < 256; i++) {
        outp(0x3C9, (unsigned char)((i & 0xE0) >> 2));
        outp(0x3C9, (unsigned char)((i & 0x1C) << 1));
        outp(0x3C9, (unsigned char)((i & 0x03) << 4));
    }
    fb = (unsigned char far *)MK_FP(0xA000, 0);
    for (y = 0; y < 200; y++) {
        for (x = 0; x < 320; x++)
            fb[y * 320 + x] = (unsigned char)(((x >> 4) + (y >> 4)) & 0xFF);
    }
    log_str(TAG); log_str("drawn_mode13 staying\n");

    for (;;) { /* spin so the render keeps scanning */ }

    return 0;
}
