/*
 * tools/tests/device/vga_rb.h — guest read-back CRC, the verifier's SECOND
 * judging channel.
 *
 * WHY THIS EXISTS.  The contract is the screen: two axes agree if a guest sees
 * the same pixels, whatever the emulator keeps internally
 * (docs/device/DESIGN-VGA-VERIFIER.md).  That is not the whole contract for modes
 * whose aperture is mapped straight into guest address space, because there the
 * guest also READS VRAM back and computes with what it gets — blitters that
 * latch-copy, code that saves and restores a region, an app that unchains a
 * mode it already filled.  For those, "same screen" can hide a different byte
 * layout that the next read exposes.
 *
 * So a change of internal VRAM representation is licensed by two equalities,
 * not one: screen CRC AND read-back CRC, on both axes.  That is exactly what
 * the interleave migration needs before it starts.
 *
 * WHAT THIS IS NOT.  It is not a VRAM dump comparison.  We never hold our
 * internal array against 86Box's — that is a diagnostic, and it is meaningless
 * across two legitimate layouts.  This reads through the MODE'S OWN ADDRESSING,
 * i.e. only bytes an app could ever observe, which is the same reason the
 * screen is the primary channel.
 *
 * The CRC-32 is the bitwise (table-free) form clhicol.c already uses, so the
 * two probes' numbers are produced the same way.
 */

#ifndef VGA_RB_H
#define VGA_RB_H

#include <i86.h>

/* Which addressing the read-back walks.  Pick the one the WRITE used: the
 * question being asked is "does what the guest wrote come back to the guest
 * the same way on both axes", and a mismatched pair asks a blurrier question. */
#define RB_LINEAR  0u   /* A000:0 flat — chain-4, packed SVGA, any direct map */
#define RB_PLANAR  1u   /* A000:0 through GR04 read-map select, planes 0..3    */
#define RB_TEXT    2u   /* B800:0 char/attr pairs                              */
#define RB_CGAB8   3u   /* B800:0 flat — CGA graphics banks (not char cells)   */
#define RB_PLANE2  4u   /* A000:0 plane 2 ONLY — the font, nothing else        */

/* Bounded on purpose.  The point is to catch a layout divergence, and a
 * divergence that exists at all shows up in the first pages; scanning the whole
 * aperture four times over would dominate a run that has ~80 scenarios in it. */
#define RB_LEN     8192u

static unsigned long rb_step(unsigned long crc, unsigned char b)
{
    unsigned int k;
    crc ^= b;
    for (k = 0; k < 8u; k++)
        crc = (crc >> 1) ^ ((crc & 1ul) ? 0xEDB88320UL : 0ul);
    return crc;
}

static unsigned long rb_span(unsigned long crc, unsigned int seg,
                             unsigned int len)
{
    unsigned int i;
    for (i = 0; i < len; i++)
        crc = rb_step(crc, *(volatile unsigned char far *)MK_FP(seg, i));
    return crc;
}

/* One number per scenario.  Planar walks all four planes so a plane-order or
 * plane-stride difference cannot cancel out; the read map select is restored
 * afterwards because callers keep drawing after this returns. */
static unsigned long rb_crc(unsigned int kind, unsigned int len)
{
    unsigned long crc = 0xFFFFFFFFUL;

    if (len > RB_LEN) len = RB_LEN;

    /* Text stops at one 80x25 page.  Past 4000 bytes lies memory no scenario
     * wrote and no BIOS is obliged to have touched, so including it would make
     * the number depend on what each axis's VBIOS happened to leave during
     * POST — a difference that says nothing about our emulation. */
    if (kind == RB_TEXT && len > 4000u) len = 4000u;

    if (kind == RB_TEXT || kind == RB_CGAB8) {
        /* Same window, different meaning: text reads char/attribute cells,
         * CGA graphics reads pixel bytes out of the two interleaved banks. */
        crc = rb_span(crc, 0xB800u, len);
    } else if (kind == RB_PLANE2) {
        /* Plane 2 alone.  RB_PLANAR walks all four planes, so it mixes the FONT
         * with planes 0/1 — the character cells, i.e. whatever POST text each
         * machine happened to print.  Reading that and calling the difference a
         * font difference is a mistake this file has already caused once. */
        unsigned char g4, g5;
        out_byte(0x3CE, 0x04); g4 = in_byte(0x3CF);
        out_byte(0x3CE, 0x05); g5 = in_byte(0x3CF);
        out_byte(0x3CE, 0x05); out_byte(0x3CF, (unsigned char)(g5 & ~0x08u));
        out_byte(0x3CE, 0x04); out_byte(0x3CF, 2);
        crc = rb_span(crc, 0xA000u, len);
        out_byte(0x3CE, 0x04); out_byte(0x3CF, g4);
        out_byte(0x3CE, 0x05); out_byte(0x3CF, g5);
    } else if (kind == RB_PLANAR) {
        unsigned char g4, g5;
        unsigned int  p;

        out_byte(0x3CE, 0x04); g4 = in_byte(0x3CF);
        out_byte(0x3CE, 0x05); g5 = in_byte(0x3CF);
        /* Read mode 0 — mode 1 returns a colour-compare bitmap, not stored
         * bytes, and would make this a probe of GR02/GR07 instead. */
        out_byte(0x3CE, 0x05); out_byte(0x3CF, (unsigned char)(g5 & ~0x08u));

        for (p = 0; p < 4u; p++) {
            out_byte(0x3CE, 0x04); out_byte(0x3CF, (unsigned char)p);
            crc = rb_span(crc, 0xA000u, len);
        }

        out_byte(0x3CE, 0x04); out_byte(0x3CF, g4);
        out_byte(0x3CE, 0x05); out_byte(0x3CF, g5);
    } else {
        crc = rb_span(crc, 0xA000u, len);
    }

    return ~crc;
}

#endif /* VGA_RB_H */
