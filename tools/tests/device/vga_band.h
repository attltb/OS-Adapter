/*
 * tools/tests/device/vga_band.h — localize a screen mismatch instead of just
 * detecting it.
 *
 * WHY.  One CRC per scenario is a good DETECTOR — it is the only scalar that
 * compares across two emulators — but it is a terrible witness.  It says "these
 * screens differ" and nothing else, so every diagnosis this cycle had to leave
 * the verifier and hand-build something: a byte probe, a frame-hold binary, a
 * register bisect.  The failures themselves were never scalar; they were
 * spatial (a half-filled screen, a sheared row, a wrong stripe period).
 *
 * So take the CRC of BANDS as well as the whole frame: four horizontal quarters
 * and four vertical quarters.  The extra cost is eight more device-side CRC
 * commands per scenario (the guest only issues them; the hashing is the unit
 * tester's), and what comes back is the shape of the failure:
 *
 *   all eight differ            -> global: geometry, scale, palette
 *   only some row bands         -> vertical locality (the half-fill signature)
 *   only some column bands      -> horizontal locality (pitch, panning)
 *   none differ but full does   -> not the pixels: the hash is seeing something
 *                                  else (out-of-range padding, buffer geometry)
 *
 * That last line is not hypothetical — packed SVGA turned out to be exactly it.
 *
 * The origin is passed in because a rectangle is relative to the SNAPSHOT
 * buffer, which includes the overscan border on the reference implementation
 * and not on ours.  The capture response reports where the image starts; the
 * caller passes that, and then both axes address the same picture. */

#ifndef VGA_BAND_H
#define VGA_BAND_H

#define VGA_BANDS 8u    /* 4 row quarters, then 4 column quarters */

/* Fills out[0..3] with the row quarters (top to bottom) and out[4..7] with the
 * column quarters (left to right).  A band that the unit tester refuses is left
 * at zero, which reads as "no answer" rather than a false match. */
static void vga_band_crcs(unsigned int w, unsigned int h,
                          int x0, int y0, unsigned long *out)
{
    unsigned int i;
    unsigned int bh = h / 4u;
    unsigned int bw = w / 4u;

    for (i = 0; i < VGA_BANDS; i++) out[i] = 0;
    if (!bh || !bw) return;

    for (i = 0; i < 4u; i++)
        if (!ut_crc(w, bh, x0, y0 + (int)(i * bh), &out[i]))
            out[i] = 0;

    for (i = 0; i < 4u; i++)
        if (!ut_crc(bw, h, x0 + (int)(i * bw), y0, &out[4 + i]))
            out[4 + i] = 0;
}

#endif /* VGA_BAND_H */
