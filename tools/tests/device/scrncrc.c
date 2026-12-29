/*
 * tools/tests/device/scrncrc.c
 *
 * Screen-content oracle probe — the first user of the 86Box Unit Tester
 * device (tools/tests/test_lib.h ut_*, src/guest/debug/unittester.c).
 *
 * Draws a deterministic pattern in a known video mode, asks the EMULATOR
 * for the dimensions it is displaying and a CRC-32 of the image, and
 * reports both.  Run it on our VMM and on 86Box and the numbers either
 * match or they do not -- no screenshots, no eyeballing.
 *
 * A CRC mismatch is a finding, not a broken test: it means the two axes are
 * putting different pixels on screen for identical guest writes.  The usual
 * suspects, in order, are DAC 6-bit -> 8-bit expansion, palette defaults,
 * and the mode's real pixel dimensions.  That is why the test reports the
 * geometry and a few probe CRCs separately rather than one whole-screen
 * number -- a single number tells you it differs, these tell you where.
 *
 * Output goes to BOTH channels: 0xE9 LOG (ours/Bochs/QEMU, machine-readable)
 * and INT 21h screen (86Box, which has no port-0xE9 console).
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[SCRNCRC] "

/* ---- DOS screen output, for the 86Box axis ---- */

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void wait_key(void);
#pragma aux wait_key = "xor ah, ah" "int 16h" modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* Attribute controller write.  0x3DA read resets the address/data flip-flop
 * (the ATC has one port for both), then index, then value. */
static void atc_write(unsigned char index, unsigned char value)
{
    (void)in_byte(0x3DA);
    out_byte(0x3C0, index);
    out_byte(0x3C0, value);
    (void)in_byte(0x3DA);
    out_byte(0x3C0, 0x20);      /* re-enable video (PAS) */
}

/* The report goes to 0xE9 as it is produced, but the screen copy is held
 * back: everything interesting happens in mode 13h, and the mode 03h switch
 * at the end would wipe anything printed before it.  So buffer it and dump
 * once we are back in text -- that is the only copy the 86Box axis gets. */
static char rep[8192];   /* band lines tripled the report; 3K silently truncated the FILE copy (the oracle channel) while our log kept everything, so the two axes disagreed on row COUNT */
static unsigned int rep_n;

static void emit(char c)
{
    log_char(c);
    if (rep_n < sizeof(rep) - 1) rep[rep_n++] = c;
}

static void say(const char *s)
{
    while (*s) emit(*s++);
}

static void say_nl(void)
{
    emit('\n');
}

static void say_hex(unsigned long v, unsigned int digits)
{
    static const char hex[] = "0123456789ABCDEF";
    while (digits--)
        emit(hex[(unsigned int)((v >> (digits * 4)) & 0x0F)]);
}

static void say_dec(unsigned int v)
{
    char buf[8];
    int  n = 0;
    if (v == 0) { emit('0'); return; }
    while (v) { buf[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n--) emit(buf[n]);
}

/* Replay the buffered report to the DOS console. */
static void flush_screen(void)
{
    unsigned int i;
    for (i = 0; i < rep_n; i++) {
        if (rep[i] == '\n') dos_putch('\r');
        dos_putch(rep[i]);
    }
}

/* ---- The palette ----
 *
 * The test programs all 256 DAC entries itself rather than trusting whatever
 * the VGA BIOS loaded.  Two different ROMs are in play across the axes we
 * compare (SeaVGABIOS here, the real Cirrus VBIOS under 86Box), and their
 * default mode-13h palettes are not something either of them promises to
 * agree on.  Leaving that as a variable made every cross-axis comparison
 * meaningless -- a colour difference could always be blamed on the ROM.
 *
 * The component values come from DAC_SAFE, and the choice is deliberate.
 * A 6-bit DAC value has to be expanded to 8 bits, and the two axes disagree
 * about how: we use bit replication, (v<<2)|(v>>4), while 86Box computes
 * (int)((v/63.0)*255).  Those agree on exactly 34 of the 64 values and are
 * one count apart on the other 30 (ours always the higher).  Building the
 * comparison palette out of the 34 keeps that sub-LSB disagreement from
 * colouring every pixel on screen, so a CRC difference means something real.
 *
 * The disagreement is not swept under the rug: index 0xFF is deliberately
 * programmed with a value from the *other* set, painted as its own strip,
 * and CRC'd separately.  If every band matches across axes and only the
 * dacdiff strip differs, that is the expansion rounding and nothing else --
 * which is exactly the reading we want to be able to make.
 */
static const unsigned char DAC_SAFE[34] = {
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15,
    21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    42, 43, 44, 45, 46, 47, 63
};
#define DAC_DIFFER 32            /* ours -> 130, 86Box -> 129 */

/* Overscan colour: DAC index 1, which set_palette gives a value from the
 * agreeing set, so the border is comparable across axes like the image is.
 * Without this the border is index 0 = black and indistinguishable from an
 * unpainted surface -- the test would pass whether or not it works. */
#define BORDER_INDEX 1

static void set_palette(void)
{
    unsigned int i;

    out_byte(0x3C8, 0);          /* auto-incrementing write index */
    for (i = 0; i < 256; i++) {
        if (i == 255) {
            out_byte(0x3C9, DAC_DIFFER);
            out_byte(0x3C9, DAC_DIFFER);
            out_byte(0x3C9, DAC_DIFFER);
        } else {
            out_byte(0x3C9, DAC_SAFE[i % 34]);
            out_byte(0x3C9, DAC_SAFE[(i / 3) % 34]);
            out_byte(0x3C9, DAC_SAFE[(i * 5 + 1) % 34]);
        }
    }
}

/* ---- The pattern ----
 *
 * Written straight to A000:0000 -- no BIOS drawing calls, whose glyph data
 * would drag font ROM differences into the comparison.  Laid out in the
 * mode's own 320x200 logical pixels; the display raster is 640x400 (the dot
 * clock is divided and every line is scanned twice), which is what the CRC
 * rectangles below are expressed in.
 *
 *   rows   0..99  : x^y -- touches all 256 palette entries, sensitive to
 *                   per-pixel addressing
 *   rows 100..179 : solid 20px runs of 16 colours -- stays readable when
 *                   only some colours are wrong
 *   rows 180..199 : index 0xFF, the deliberate DAC-rounding probe
 */
static void draw_pattern(void)
{
    unsigned char __far *vram = (unsigned char __far *)MK_FP(0xA000, 0x0000);
    unsigned int y, x;

    for (y = 0; y < 100; y++)
        for (x = 0; x < 320; x++) {
            /* x^y reaches 255, which is the deliberate DAC-rounding entry.
             * Keep it out of this band so bandA stays a clean cross-axis
             * check -- 0xFF belongs only to its own strip below. */
            unsigned char c = (unsigned char)(x ^ y);
            vram[y * 320u + x] = (c == 0xFF) ? 0xFE : c;
        }

    for (y = 100; y < 180; y++)
        for (x = 0; x < 320; x++)
            vram[y * 320u + x] = (unsigned char)((x / 20u) & 0x0F);

    for (y = 180; y < 200; y++)
        for (x = 0; x < 320; x++)
            vram[y * 320u + x] = 0xFF;
}

int main(void)
{
    unsigned int  dims[6];
    unsigned long crc;

    say(TAG "begin"); say_nl();

    if (!ut_arm()) {
        /* Not a failure: the device is opt-in on our axis and off by
         * default on 86Box.  Say so loudly enough that a silent skip is
         * never mistaken for a pass. */
        say(TAG "SKIP unit tester absent at IOBASE "); say_hex(UT_IOBASE, 4);
        say(" - enable [debug] unittester=on (ours) / unittester_enabled=1 (86Box)");
        say_nl();
        flush_screen();
        wait_key();
        return 0;
    }
    say(TAG "armed"); say_nl();

    int10_set_mode(0x13);
    set_palette();
    atc_write(0x11, BORDER_INDEX);      /* overscan colour */
    draw_pattern();
    /* Let the emulator's renderer catch up.  Our renderer runs on its own
     * timer that is not locked to the guest's retrace, and the present stage
     * is another hop after it, so a couple of frames is not enough -- with
     * ut_settle(2) the CRC of a band nobody had touched changed between
     * runs, which is the capture racing the renderer, not the screen. */
    ut_settle(10);

    if (!ut_capture(0x01, dims)) {
        say(TAG "FAIL capture"); say_nl();
        int10_set_mode(0x03);
        flush_screen();
        wait_key();
        return 1;
    }

    say(TAG "geom img=");    say_dec(dims[0]); say("x"); say_dec(dims[1]);
    say(" over=");           say_dec(dims[2]); say("x"); say_dec(dims[3]);
    say(" off=");            say_dec(dims[4]); say(","); say_dec(dims[5]);
    say_nl();

    /* Rectangles are in RASTER units -- the geometry reported above, not the
     * mode's logical 320x200.  Whole image first, then each band on its own:
     * if full differs but bandA matches, the difference is localised to a
     * band, which separates a palette problem from a geometry problem
     * without needing another run.
     *
     * dacdiff is the strip painted in index 0xFF, the one entry programmed
     * with a value the two axes expand differently.  Expect it to differ
     * across axes even when everything else matches; if it matches too,
     * either the axes have converged on an expansion or the strip is not
     * being sampled. */
    if (ut_crc(640, 400, 0, 0, &crc)) {
        say(TAG "crc full    = "); say_hex(crc, 8); say_nl();
    }
    if (ut_crc(640, 200, 0, 0, &crc)) {
        say(TAG "crc bandA   = "); say_hex(crc, 8); say_nl();
    }
    if (ut_crc(640, 160, 0, 200, &crc)) {
        say(TAG "crc bandB   = "); say_hex(crc, 8); say_nl();
    }
    if (ut_crc(640, 40, 0, 360, &crc)) {
        say(TAG "crc dacdiff = "); say_hex(crc, 8); say_nl();
    }
    if (ut_crc(32, 32, 0, 0, &crc)) {
        say(TAG "crc tile    = "); say_hex(crc, 8); say_nl();
    }
    /* The border itself.  Rect offsets are image-relative and signed, so a
     * negative origin reaches into the overscan.  Two probes: a strip of
     * pure border above the image, and the whole overscanned area.
     *
     * The strip widths are judged by vgabord (per mode, per edge); on a Cirrus
     * 86Box adds one dot on the right (its CR01 odd compensation), so the
     * overall CRC differs there. */
    if (dims[4] || dims[5]) {
        if (ut_crc(dims[0], dims[5], 0, -(int)dims[5], &crc)) {
            say(TAG "crc btop    = "); say_hex(crc, 8); say_nl();
        }
        if (ut_crc(dims[2], dims[3], -(int)dims[4], -(int)dims[5], &crc)) {
            say(TAG "crc overall = "); say_hex(crc, 8); say_nl();
        }
    } else {
        say(TAG "crc btop    = (no border)"); say_nl();
    }

    say(TAG "end - press a key"); say_nl();

    /* Back to text, then replay the whole report for the 86Box axis. */
    int10_set_mode(0x03);
    flush_screen();
    wait_key();
    return 0;
}
