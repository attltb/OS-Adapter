/*
 * tools/tests/device/vga_pat_hi.h — deterministic hi-colour / true-colour fills
 * for a card left in whatever mode a replayed mode-set stream reached.
 *
 * vga_pat.h stops at PACKED8 / PLANAR4 / CGA2 / TEXT.  Those are the formats the
 * DOS-app recordings reach; the Windows driver modes are not among them, and
 * 15/16/24bpp is precisely where this tree's last two render defects lived.
 *
 * ── WHY THE BANK REGISTER AND NOT THE VBE WINDOW ─────────────────────────────
 * s3hicol.c pages the aperture with vbe_set_window(), which is correct there: it
 * SET the mode through VBE, so the BIOS knows the granularity and the current
 * window.  A replayed stream is raw register writes — the VBIOS never saw the
 * mode change and its window state describes something else entirely.  So this
 * pages with the card's own register, S3 CR6A, which is true whatever set the
 * mode.  The stream itself has already issued the CR38/CR39 unlock (the driver
 * cannot program extended CRTC without it), so no unlock is repeated here —
 * repeating it would be this file deciding the card's lock state instead of
 * measuring what the stream left.
 *
 * ── WHY THERE IS NO SCREEN CRC AT 15/16bpp ───────────────────────────────────
 * ★A displayed-RGB CRC is NOT a usable channel for the 5-bit formats, and the
 * reason is not our device: the two axes expand 5-bit fields to 8 bits by
 * different rules — we truncate (like Bochs), 86Box rounds — so every pixel
 * disagrees in the low bits and every row would come back differing.  s3hicol.c
 * measured this and routed around it the same way.
 *
 * That leaves each format judged on the channel that is actually defined for it:
 *
 *     8bpp   palette lookup, exact on both axes      -> screen CRC + VRAM CRC
 *     15bpp  5-bit expansion differs by construction -> VRAM CRC only
 *     16bpp  ditto (5-6-5)                           -> VRAM CRC only
 *     24bpp  8 bits per channel, no expansion at all -> screen CRC + VRAM CRC
 *
 * The VRAM CRC is the strong channel regardless: raw bytes are hardware-defined,
 * so it must agree bit-for-bit, and it is what catches a packing, stride, or
 * bank bug — which is the class both 16.7M defects belonged to.  A row that
 * reports "vcrc differs" has found something; a row that reports "scrc differs"
 * at 15bpp has found rounding.
 */
#ifndef VGA_PAT_HI_H
#define VGA_PAT_HI_H

/* Rows painted, per mode.  Bounded on purpose: a byte-at-a-time paint of a full
 * 1600x1200x24 frame through a 64 KB window is minutes of guest time per stream,
 * and there are seventeen of them.  A band is enough to catch the defect class
 * this axis exists for — packing, stride, and bank arithmetic are all visible in
 * the first rows, and a stride bug shows up FASTER in a band than in a full
 * frame because the band's last row lands where the bug puts it. */
#define PATHI_ROWS   48u

/* S3 aperture paging.  CR6A is the linear-window page in 64 KB units for the
 * ViRGE family; the window itself is the 64 KB at 0xA0000. */
static unsigned int pathi_cur_bank;

static void pathi_bank(unsigned int bank)
{
    if (bank == pathi_cur_bank) return;
    out_byte(0x3D4, 0x6A);
    out_byte(0x3D5, (unsigned char)bank);
    pathi_cur_bank = bank;
}

static void pathi_bank_reset(void)
{
    pathi_cur_bank = 0xFFFFu;      /* unknown — force the next set to issue */
}

static void pathi_put(unsigned long off, unsigned char v)
{
    unsigned char __far *p;
    pathi_bank((unsigned int)(off >> 16));
    p = (unsigned char __far *)(0xA0000000UL | (off & 0xFFFFuL));
    *p = v;
}

static unsigned char pathi_get(unsigned long off)
{
    unsigned char __far *p;
    pathi_bank((unsigned int)(off >> 16));
    p = (unsigned char __far *)(0xA0000000UL | (off & 0xFFFFuL));
    return *p;
}

/* Bit-rich and coordinate-dependent, so that a pixel landing at the wrong x, the
 * wrong y, or the wrong byte inside its pixel all produce different bytes.  A
 * constant or a low-entropy ramp would let a stride error alias onto itself —
 * and a stride error is the single most likely thing this axis will catch, so
 * the pattern must not be able to hide one.
 *
 * `c` is the byte index WITHIN the pixel (0..2 at 24bpp).  It is mixed in with
 * its own prime rather than merely added, so a renderer that swaps R and B —
 * the classic 24bpp defect, and what a BGR/RGB mixup looks like — moves the
 * bytes to different values instead of permuting equal ones. */
static unsigned char pathi_val(unsigned int x, unsigned int y, unsigned int c)
{
    return (unsigned char)((x * 2543u + y * 8191u + c * 12289u + 0x5A5Au) & 0xFFu);
}

/* Bytes per pixel for a bpp the caller read out of CR67.  15 and 16 are both two
 * bytes; 24 is three.  Returns 0 for a bpp this file has no packing for, which
 * the caller must report rather than paint something arbitrary. */
static unsigned int pathi_bpp_bytes(unsigned int bpp)
{
    switch (bpp) {
    case 8:  return 1u;
    case 15: return 2u;
    case 16: return 2u;
    case 24: return 3u;
    default: return 0u;
    }
}

/* Paint a LINEAR run from offset 0, not a row-by-row band.
 *
 * ★WHY THE TEST DOES NOT COMPUTE A STRIDE.  The obvious shape — walk rows at the
 * mode's byte pitch — needs the guest to know that pitch, and on this card the
 * guest CANNOT know it from the CRTC.  24bpp resolves into STREAMS mode
 * (CR67 = 0xdc, i.e. (CR67 & 0x0c) == 0x0c, measured on all three resolutions
 * that reach it), and the streams path takes its pitch from the streams
 * processor's own primary-stride register, not from CR13 | CR51[5:4]<<4.  A test
 * that read the CRTC pair and called the result "stride" would print a
 * confidently wrong number for exactly the modes this axis was built for.
 *
 * Writing linearly sidesteps it entirely and loses nothing: a stride the two
 * axes disagree about still shows up, in the SCREEN CRC, because the same bytes
 * then land on different rows.  The write side stays a statement about the
 * aperture and the bank register alone, which is what vcrc is for.
 *
 * Returns the number of bytes painted. */
static unsigned long pathi_fill(unsigned int bpp, unsigned long len)
{
    unsigned int  bytes = pathi_bpp_bytes(bpp);
    unsigned long off;

    if (!bytes || !len) return 0uL;
    if (len > 0x20000UL) len = 0x20000UL;   /* two windows — enough to prove paging */
    pathi_bank_reset();
    for (off = 0; off < len; off++) {
        /* Coordinates synthesised from the linear offset so the value still
         * varies per pixel AND per byte-within-pixel: a renderer that swaps R
         * and B moves bytes to different values rather than permuting equal
         * ones, and a bank that fails to switch repeats a window instead of
         * continuing the sequence. */
        unsigned long px = off / bytes;
        pathi_put(off, pathi_val((unsigned int)(px & 0xFFFFu),
                                 (unsigned int)((px >> 16) & 0xFFFFu),
                                 (unsigned int)(off % bytes)));
    }
    return len;
}

/* CRC-32 (poly 0xEDB88320) of the band we just painted, read back through the
 * same window.  Raw VRAM bytes are hardware-defined, so this number has to be
 * identical on both axes — unlike a displayed-RGB CRC at 15/16bpp.
 *
 * Read back rather than computed from the pattern: a CRC of what we MEANT to
 * write would pass while the card stored it somewhere else, which is exactly the
 * bug class (chain-4 landing one plane over, a bank that did not switch). */
static unsigned long pathi_vram_crc(unsigned long len)
{
    unsigned long crc = 0xFFFFFFFFUL;
    unsigned long off;
    unsigned int  k;

    if (len > 0x20000UL) len = 0x20000UL;   /* two windows is plenty of evidence */
    pathi_bank_reset();
    for (off = 0; off < len; off++) {
        crc ^= pathi_get(off);
        for (k = 0; k < 8u; k++)
            crc = (crc >> 1) ^ ((crc & 1uL) ? 0xEDB88320UL : 0uL);
    }
    return ~crc;
}

/* The bpp the CARD resolved to, read from S3 CR67's high nibble.  Measured on
 * the ViRGE master across all 17 modes the driver accepts (2026-08-02):
 *
 *     0x00 -> 8bpp      0x30 -> 15bpp     0x50 -> 16bpp     0xd0 -> 24bpp
 *     0x10 -> 8bpp at 1280x1024 and 1600x1200
 *
 * ★0x10 is why this reads the nibble instead of comparing the whole byte: the
 * high-resolution 256-colour modes do not use the same CR67 value as the low
 * ones, and a table keyed on the full byte would call them unknown.
 *
 * Returns 0 when the nibble is not one this axis knows, so the row reports the
 * raw value instead of guessing a packing. */
static unsigned int pathi_bpp_from_cr67(unsigned char cr67)
{
    switch (cr67 & 0xF0u) {
    case 0x00: return 8u;
    case 0x10: return 8u;
    case 0x30: return 15u;
    case 0x50: return 16u;
    case 0xD0: return 24u;
    default:   return 0u;
    }
}

#endif /* VGA_PAT_HI_H */
