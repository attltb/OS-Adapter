/*
 * tools/tests/device/vga_pat.h — a test screen that says what it is.
 *
 * WHY THE OLD FILL WAS NOT GOOD ENOUGH.  Every scenario used to paint
 *
 *     *p = (j * 11 + (j >> 5) * 3 + i * 29) | 1;
 *
 * where j is the VRAM BYTE OFFSET.  That is not random — it is a linear ramp —
 * and being a function of the address rather than of the position, it makes no
 * claim about the screen at all.  If scan-out reads the wrong place the result
 * is still a plausible-looking ramp, and nothing in the picture says "I came
 * from somewhere else".
 *
 * Worse, a ramp is periodic, so it leaks.  Measured on the real thing: sliding
 * the old pattern by (29,17) pixels leaves 89.7% of pixels IDENTICAL, because
 * dj = 17*320+29 = 5469 and 5469 * 11.09375 = 60672 = 237 * 256 exactly — the
 * value function is periodic under that displacement.  A screen shifted right
 * 29 and down 17 would have sailed through the CRC.  The old fill did not only
 * fail to diagnose; it failed to detect.
 *
 * WHAT THIS DRAWS INSTEAD.  Value = f(x, y), with f a hash.  That gives both
 * properties at once:
 *
 *   - Detection.  The field is statistically flat, so no displacement maps it
 *     onto itself.  Measured worst self-similarity over all (dx,dy) within 32:
 *     0.52%, against a 1/256 = 0.39% floor.  (The old ramp: 89.7%.)
 *   - Diagnosis.  f is cheap to evaluate, so a candidate transform is cheap to
 *     VERIFY even though it is hard to invert: sample k pixels, check whether
 *     observed(x,y) == f(T(x,y)).  A wrong T survives one sample with
 *     probability 2^-8, so four samples settle it.  Measured against 4245
 *     candidate transforms: translation, 2x scale, modulo repeat and shear all
 *     recovered uniquely from k=4 samples at 8bpp and k=8 at 2bpp.
 *
 * A hash field alone is illegible to a human, though, and not every bug is a
 * coordinate remapping — a wrong palette or a dropped plane leaves the geometry
 * intact and defeats the search.  So the hash is the BACKGROUND, and structure
 * is laid over it in the same block:
 *
 *   - a 1px block grid            — shear and scale deform it visibly
 *   - a two-glyph block label     — the picture states its own coordinates, so
 *                                   "block 47 is where 12 should be" is READ,
 *                                   not inferred.  2x repetition shows up as
 *                                   labels repeating.
 *   - asymmetric corner markers   — origin, flips, rotation
 *   - a non-periodic vernier      — measure a small offset by eye
 *
 * The layers fail independently, which is the point: if the palette breaks the
 * labels stay legible (they are high contrast) so position still reads; if the
 * geometry breaks the field still reports colour.
 *
 * WHY 51 x 37 AND NOT 32 x 32.  A diagnostic grid must not share periods with
 * the thing it measures, and VGA bugs live on powers of two: 4 planes, 8 pixels
 * to the byte, 4-byte latches, 64 KB banks.  A 32x32 grid shares a factor with
 * every one of them, and on 640x480 it tiles EXACTLY (20x15) — so a (32,32)
 * displacement maps the grid onto itself and the picture looks structurally
 * unchanged.  51 = 3*17 and 37 (prime) are coprime to 2,4,8,16,32,64 and to
 * every mode dimension we use, so no displacement can hide inside the grid.
 * A side effect worth having: the partial block at the edge comes out a
 * different size in every mode (14x15 at 320x200, 28x36 at 640x480), which
 * makes it a free mode fingerprint.
 *
 * The label sits at an odd offset (+3,+5) inside the block for the same reason:
 * at a byte-aligned position a byte-granular bug would move whole glyphs
 * cleanly and look tidy instead of broken.
 */

#ifndef VGA_PAT_H
#define VGA_PAT_H

#define PAT_BW      51u         /* block width  — coprime to 2,4,8,16,32,64 */
#define PAT_BH      37u         /* block height — prime                     */
/* Label offset inside the block.  Odd on both axes so a byte-granular bug
 * cannot move a glyph cleanly and leave it looking tidy.
 *
 * (3,5) put block (0,0)'s glyphs under the 6x6 top-left corner marker, and the
 * marker won: '00' was undetectable on BOTH axes, so the one block whose label
 * anchors every other reading was the one block that could not be read.  Found
 * by a decoder returning None for '00' on a frame where '01' and '10' were
 * fine.  (5,7) clears the marker with the glyph area intact. */
#define PAT_LBL_X    5u
#define PAT_LBL_Y    7u
#define PAT_SCALE    2u         /* glyphs at 1:1 (4x6) were unreadable — the  */
                                /* label is the layer a HUMAN reads, so it is */
                                /* drawn at 8x12 with a cleared margin.       */
#define PAT_LBL_W   (9u * PAT_SCALE)    /* two glyphs + a 1px gap, scaled */
#define PAT_LBL_H   (6u * PAT_SCALE)
#define PAT_MARGIN   2u

/* Reserved values.  The decoder knows where the furniture is, so these
 * colliding with hash values costs nothing. */
#define PAT_INK     15u         /* grid, glyphs, markers */
#define PAT_PAPER    0u         /* label backdrop        */

/* 4x6 glyphs, one nibble per row, bit 3 leftmost.  0-9 then A-L, which covers
 * a 22-column / 22-row grid — 1122x814 at this block size, past anything we
 * drive. */
static const unsigned char pat_font[22][6] = {
    { 6, 9, 9, 9, 9, 6 },  /* 0 */   { 2, 6, 2, 2, 2, 7 },  /* 1 */
    { 6, 9, 1, 2, 4,15 },  /* 2 */   {15, 2, 6, 1, 9, 6 },  /* 3 */
    { 3, 5, 9,15, 1, 1 },  /* 4 */   {15, 8,14, 1, 9, 6 },  /* 5 */
    { 6, 8,14, 9, 9, 6 },  /* 6 */   {15, 1, 2, 2, 4, 4 },  /* 7 */
    { 6, 9, 6, 9, 9, 6 },  /* 8 */   { 6, 9, 9, 7, 1, 6 },  /* 9 */
    { 6, 9, 9,15, 9, 9 },  /* A */   {14, 9,14, 9, 9,14 },  /* B */
    { 7, 8, 8, 8, 8, 7 },  /* C */   {14, 9, 9, 9, 9,14 },  /* D */
    {15, 8,14, 8, 8,15 },  /* E */   {15, 8,14, 8, 8, 8 },  /* F */
    { 7, 8,11, 9, 9, 7 },  /* G */   { 9, 9,15, 9, 9, 9 },  /* H */
    { 7, 2, 2, 2, 2, 7 },  /* I */   { 3, 1, 1, 1, 9, 6 },  /* J */
    { 9,10,12,12,10, 9 },  /* K */   { 8, 8, 8, 8, 8,15 },  /* L */
};

/* Vernier tick positions — deliberately NOT evenly spaced.  A ruler with a
 * period aliases against bugs with that period, and the common case is reading
 * a small offset, which this does better than a uniform scale anyway. */
static const unsigned char pat_vernier[10] = { 1, 2, 3, 5, 10, 15, 20, 30, 50, 75 };

/*
 * The coordinate hash.  Two 16-bit multiplies and two xorshifts; the shifts
 * fold the high bits down so the LOW bits are usable on their own, which is
 * what 4bpp and 2bpp modes take.  Constants and shift counts were chosen by
 * measuring self-similarity, not by taste: the (7,9) pair scored 0.52% worst
 * case where (8,5) scored 4.30%.
 */
static unsigned int pat_hash(unsigned int x, unsigned int y)
{
    unsigned int h;

    h  = (unsigned int)(x * 0x9E37u) ^ (unsigned int)(y * 0x85EBu + 0x2F1Bu);
    h ^= h >> 7;
    h  = (unsigned int)(h * 0x2545u);
    h ^= h >> 9;
    return h;
}

/* Screen size the current pattern is being drawn for.  Set by pat_fill before
 * it walks the surface; pat_pixel needs it for the border and the corners. */
static unsigned int pat_w, pat_h, pat_step;

static unsigned int pat_glyph_on(unsigned int g, unsigned int gx, unsigned int gy)
{
    if (g >= 22u || gx >= 4u || gy >= 6u) return 0;
    return (pat_font[g][gy] >> (3u - gx)) & 1u;
}

/* A scaled two-glyph label on a cleared backdrop, or -1 for "not here".
 * `hi`/`lo` are the two values to draw. */
static int pat_label(unsigned int ix, unsigned int iy, unsigned int x0, unsigned int y0,
                     unsigned int hi, unsigned int lo, unsigned int maxval)
{
    unsigned int gx, gy, g;

    if (ix + PAT_MARGIN < x0 || iy + PAT_MARGIN < y0) return -1;
    if (ix >= x0 + PAT_LBL_W + PAT_MARGIN || iy >= y0 + PAT_LBL_H + PAT_MARGIN)
        return -1;

    /* The margin is cleared, not hashed: a glyph over noise is not readable,
     * and readability is this layer's entire job. */
    if (ix < x0 || iy < y0 || ix >= x0 + PAT_LBL_W || iy >= y0 + PAT_LBL_H)
        return (int)(PAT_PAPER & maxval);

    gx = (ix - x0) / PAT_SCALE;
    gy = (iy - y0) / PAT_SCALE;
    if (gx == 4u) return (int)(PAT_PAPER & maxval);        /* gap between glyphs */
    g  = (gx < 4u) ? hi : lo;
    gx = (gx < 4u) ? gx : gx - 5u;
    return (int)((pat_glyph_on(g, gx, gy) ? PAT_INK : PAT_PAPER) & maxval);
}

/*
 * One pixel of the pattern.  Layer order matters: furniture wins over the hash
 * field, because furniture is what stays readable when the field does not.
 */
static unsigned char pat_pixel(unsigned int x, unsigned int y, unsigned int maxval)
{
    unsigned int bx, by, ix, iy, i, v;
    int          lbl;

    /* Image border — one pixel at the true edge.  Cropping and overscan errors
     * show against it immediately. */
    if (x == 0u || y == 0u || x + 1u == pat_w || y + 1u == pat_h)
        return (unsigned char)(PAT_INK & maxval);

    /* Asymmetric corner markers: a different shape in each corner, so a flip or
     * a rotation is not a symmetry of the picture. */
    if (x < 6u && y < 6u)                                   /* TL: solid */
        return (unsigned char)(PAT_INK & maxval);
    if (x + 6u > pat_w && y < 6u)                           /* TR: hollow */
        return (unsigned char)(((x + 3u > pat_w) || (y < 2u)) ? (PAT_INK & maxval)
                                                              : (PAT_PAPER & maxval));
    if (x < 3u && y + 6u > pat_h)                           /* BL: narrow bar */
        return (unsigned char)(PAT_INK & maxval);
    if (x + 6u > pat_w && y + 3u > pat_h)                   /* BR: wide bar */
        return (unsigned char)(PAT_INK & maxval);

    /* Vernier along the top edge — non-periodic, for measuring small shifts. */
    if (y < 4u) {
        for (i = 0; i < 10u; i++)
            if (x == (unsigned int)pat_vernier[i])
                return (unsigned char)(PAT_INK & maxval);
    }

    /* The FILL number, drawn once at a fixed screen position rather than inside
     * a block.  It is baked into VRAM when the surface is painted, so a
     * scenario that fills once and then reports several times (moving a start
     * address, say) shows the SAME number on every frame.  That is a feature,
     * not a mismatch to explain away: a frame whose number differs from its
     * report row is telling you the content was not repainted for that row. */
    if (pat_h > PAT_LBL_H + 16u) {
        lbl = pat_label(x, y, 8u, pat_h - PAT_LBL_H - 8u,
                        (pat_step >> 4) & 0xFu, pat_step & 0xFu, maxval);
        if (lbl >= 0) return (unsigned char)lbl;
    }

    /* Block coordinates without dividing.
     *
     * 51 and 37 are coprime to everything on purpose, which also means no shift
     * can replace the divide — and a planar case calls this 1.2 MILLION times
     * (8 pixels a byte, 38400 bytes, 4 planes), so two 16-bit divisions each
     * time is what made a full catalogue pass not finish.
     *
     * Callers walk in raster order, so the answer is almost always the previous
     * one stepped by one.  Memoize that and fall back to the divide only when
     * the walk jumps. */
    {
        static unsigned int lx = 0xFFFFu, lbx, lix, ly = 0xFFFFu, lby, liy;

        if (x == lx + 1u) {
            lix++;
            if (lix == PAT_BW) { lix = 0; lbx++; }
        } else if (x != lx) {
            lbx = x / PAT_BW;  lix = x - lbx * PAT_BW;
        }
        lx = x;  bx = lbx;  ix = lix;

        if (y == ly + 1u) {
            liy++;
            if (liy == PAT_BH) { liy = 0; lby++; }
        } else if (y != ly) {
            lby = y / PAT_BH;  liy = y - lby * PAT_BH;
        }
        ly = y;  by = lby;  iy = liy;
    }

    /* Block grid: the left and top edge of every block.  Shear turns these into
     * diagonals and the slope reads off the stride error directly. */
    if (ix == 0u || iy == 0u)
        return (unsigned char)(PAT_INK & maxval);

    /* Two glyphs naming the block's column and row — the picture states its own
     * coordinates, so "block 47 sits where 12 should be" is read, not inferred. */
    lbl = pat_label(ix, iy, PAT_LBL_X, PAT_LBL_Y, bx, by, maxval);
    if (lbl >= 0) return (unsigned char)lbl;

    /* Hash field.  PAPER and INK are steered away from so the furniture stays
     * unambiguous against the noise — at 4bpp a white grid line is otherwise
     * lost among white hash pixels.  Two values end up at double frequency,
     * which costs a hair of uniformity and introduces no periodicity, and
     * periodicity is the property that matters for detection. */
    v = pat_hash(x, y) & maxval;
    if (v == (PAT_PAPER & maxval)) v = 1u;
    else if (v == (PAT_INK & maxval)) v = maxval - 1u;
    return (unsigned char)v;
}


/* ---------------------------------------------------------------------
 * Writing the pattern into VRAM.
 *
 * The scenarios write RAW BYTES into a span through whatever device state they
 * have just programmed — that write path is a large part of what they test, so
 * the painter must not reprogram anything.  What changes is only WHAT VALUE a
 * byte gets: instead of a function of the byte's address, it is now the value
 * that address's PIXELS should carry, which is what makes the resulting screen
 * able to describe its own geometry.
 *
 * The caller therefore declares the surface (pat_setup) and the format, and the
 * byte value follows.  Nothing here touches a register.
 * --------------------------------------------------------------------- */

#define PAT_PACKED8  0u     /* one byte per pixel  (mode 13h, packed SVGA) */
#define PAT_PLANAR4  1u     /* one plane's bit for 8 pixels per byte       */
#define PAT_CGA2     2u     /* four 2-bit pixels per byte, banked rows     */
#define PAT_TEXT     3u     /* char/attribute cell pairs                   */

static void pat_setup(unsigned int w, unsigned int h, unsigned int step)
{
    pat_w = w; pat_h = h; pat_step = step;
}

/* Value for the VRAM byte at linear offset `i`, `stride` bytes per row. */
static unsigned char pat_byte(unsigned int i, unsigned int stride,
                              unsigned int fmt, unsigned int plane)
{
    unsigned int x, y, k;
    unsigned char b;

    if (!stride) return 0;

    switch (fmt) {
    case PAT_PLANAR4:
        y = i / stride;
        x = (i - y * stride) << 3;
        b = 0;
        for (k = 0; k < 8u; k++)
            if (pat_pixel(x + k, y, 15u) & (1u << plane))
                b |= (unsigned char)(0x80u >> k);
        return b;

    case PAT_CGA2:
        /* Even rows live at the start of the aperture, odd rows 8 KB in — the
         * classic CGA bank interleave.  Undoing it here means the picture is
         * upright on screen, so a bank bug shows as banding rather than as a
         * pattern that was never coherent to begin with. */
        y = ((i & 0x1FFFu) / stride) << 1;
        if (i >= 0x2000u) y |= 1u;
        x = ((i & 0x1FFFu) - (y >> 1) * stride) << 2;
        b = 0;
        for (k = 0; k < 4u; k++)
            b |= (unsigned char)((pat_pixel(x + k, y, 3u) & 3u) << (6u - k * 2u));
        return b;

    case PAT_TEXT: {
        /* Text has no pixels of its own — the glyphs come from the font — so
         * the block grid does not apply.  What carries over is the principle:
         * position-derived content, plus rulers along the two edges that a
         * human reads directly.  Row 0 counts columns, column 0 counts rows,
         * so a scrolled or shifted text screen states its own displacement. */
        unsigned int cell = i >> 1, cols = stride >> 1, c, r;

        if (!cols) return 0;
        r = cell / cols;
        c = cell - r * cols;

        if (i & 1u) {                                   /* attribute byte */
            if (!c || !r) return 0x0Fu;                 /* rulers: bright */
            return (unsigned char)(1u + (pat_hash(c, r) % 15u));
        }
        if (!c && !r) return (unsigned char)'+';
        if (!r)       return (unsigned char)('0' + c % 10u);
        if (!c)       return (unsigned char)('0' + r % 10u);
        return (unsigned char)(33u + (pat_hash(c, r) % 94u));
    }

    default:
        y = i / stride;
        x = i - y * stride;
        return pat_pixel(x, y, 255u);
    }
}

/* Paint a whole 4-plane surface with the PLANE LOOP INNERMOST.
 *
 * WHY.  Called per plane, pat_span recomputes every pixel four times: a byte
 * holds one plane's bit for 8 pixels, so a 640x480 planar surface is 38400
 * bytes x 8 pixels x 4 planes = 1.23 MILLION pat_pixel calls.  Measured with
 * the BIOS tick counter, that was 126 ticks — 7 seconds — per case, while
 * settle and CRC were under one tick each.  A full catalogue pass did not
 * finish.  (Two earlier guesses, that the BIOS mode set or the divisions in
 * the block lookup were to blame, both measured as no change.  The cost is the
 * CALL COUNT, not the cost of a call.)
 *
 * Computing the row once and letting all four planes read it drops that to one
 * call per pixel — 307200 instead of 1.23M.
 *
 * This is the one place the pattern code touches a register: the plane loop has
 * to be innermost for the row to be reused, and the map mask has to move with
 * it.  The byte values are identical to what the per-plane form produced. */
static unsigned char pat_rowbuf[1024];

static void pat_fill_planar4(unsigned int seg, unsigned int stride, unsigned int h)
{
    unsigned int y, p, xb, k, base, w = stride << 3;

    if (w > sizeof pat_rowbuf) w = (unsigned int)sizeof pat_rowbuf;
    if (stride && h > 65535u / stride) h = 65535u / stride;   /* 16-bit offset */

    for (y = 0; y < h; y++) {
        for (k = 0; k < w; k++)
            pat_rowbuf[k] = pat_pixel(k, y, 15u);
        for (p = 0; p < 4u; p++) {
            out_byte(0x3C4, 0x02);
            out_byte(0x3C5, (unsigned char)(1u << p));
            for (xb = 0; xb < stride; xb++) {
                unsigned char b = 0;
                base = xb << 3;
                if (base + 8u > w) break;
                for (k = 0; k < 8u; k++)
                    if (pat_rowbuf[base + k] & (1u << p))
                        b |= (unsigned char)(0x80u >> k);
                *(unsigned char far *)MK_FP(seg, (unsigned int)(y * stride + xb)) = b;
            }
        }
    }
}

/* Fill a span the way the old writers did — one byte at a time through the
 * current device state — but with position-derived values. */
static void pat_span(unsigned int seg, unsigned int off, unsigned int len,
                     unsigned int stride, unsigned int fmt, unsigned int plane)
{
    unsigned int i;

    for (i = 0; i < len; i++)
        *(unsigned char far *)MK_FP(seg, (unsigned int)(off + i)) =
            pat_byte(i, stride, fmt, plane);
}

#endif /* VGA_PAT_H */
