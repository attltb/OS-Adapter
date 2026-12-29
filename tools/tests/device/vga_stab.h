/*
 * tools/tests/device/vga_stab.h — make a captured frame a function of the
 * scenario and nothing else.
 *
 * WHY.  Text screens carry two things that change with TIME rather than with
 * what the scenario did: the hardware cursor blinks (CRTC 0x0A/0x0B) and
 * attribute bit 7 blinks the character (AR10 bit 3).  Both land in the screen
 * CRC, so the same binary on the same build produced two different numbers for
 * the same step on two runs — and a value that flips on its own cannot be a
 * verdict.  It nearly cost a false regression report: a run right after an
 * unrelated change happened to land on the other phase of the blink.
 *
 * Freezing them is not cheating.  These are display bits, no scenario here
 * tests them, and both axes get the same treatment — what is removed is the
 * clock, not the behaviour.  Doing it in one header keeps the three runners
 * (vgatrans / srfeat / appscen) from drifting apart on it.
 *
 * Call it right before capturing.  In graphics modes it does nothing.
 */

#ifndef VGA_STAB_H
#define VGA_STAB_H

/* §freeze-256 — "graphics has no blink" is wrong, and it kept one row open for
 * three sessions.
 *
 * ATC 0x10 bit 3 substitutes the BLINK signal for bit 3 of the pixel value in
 * the attribute-indexed GRAPHICS renderers too, so a graphics frame can be a
 * function of TIME exactly like a text one.  The 4bpp case survives by accident
 * of the data: with plane 3 enabled and its bytes zero — which is what a text
 * page is — bit 3 reads 1 in BOTH phases, so the value does not move.  That is
 * why the six rows the blink fix closed stay closed, and why freezing them here
 * would only throw that coverage away.  Leave them running.
 *
 * 256-colour shift has no such luck: an 8-bit pixel is two nibbles, so the
 * substitution lands on bits 3 AND 7 of the byte, and any byte with either bit
 * set renders differently per phase — phase A forces them to 1 (index >= 0x88,
 * which a text-mode palette draws BLACK), phase B inverts them.
 *
 * MEASURED, not inferred (three runs of vgacase 02 on our axis alone):
 *     9C344EA1 / D6F10A83 / 9C344EA1
 * The two values are the two phases, and D6F10A83 is bit-for-bit the oracle's
 * answer — the renderer is right and only the INSTANT of capture differs.  Two
 * emulators each free-running a 32-frame blink counter cannot be expected to
 * agree on that instant, so the channel has to stop depending on it.  Freeze it
 * where it is measurably time-dependent, and nowhere else. */
static void vga_freeze_blink(void)
{
    unsigned char v;
    unsigned char gfx, shift256;

    out_byte(0x3CE, 0x06);
    gfx = (unsigned char)(in_byte(0x3CF) & 0x01);
    out_byte(0x3CE, 0x05);
    shift256 = (unsigned char)((in_byte(0x3CF) & 0x40) ? 1u : 0u);
    /* §freeze-256, second term — GR05 bit 6 is not the only thing that makes a
     * pixel eight bits wide.  On this card SR07 bit 0 (extended packed SVGA)
     * OVERRIDES the shifter's format: gd54xx_recalctimings hangs
     * svga_render_8bpp_* on it regardless of GR05.  So a state with GR05 bit 6
     * CLEAR can still be 8bpp, and then it is a byte per pixel and the blink
     * substitution lands on bits 3 AND 7 — the "no such luck" case above.
     *
     * MEASURED on vgafuzz 06C and 188 (both GR06 bit 0 set, GR05 bit 6 clear,
     * SR07 bit 0 set): the skip fired, AR10 bit 3 stayed set from the mode-3
     * base, and the two axes captured OPPOSITE phases — 94% of pixels differed,
     * our frame carrying 57 distinct colours (the 64-value space phase A leaves)
     * against the oracle's 248 (the 256-value space phase B leaves).  Nothing
     * about the renderer was wrong; the case simply could not be judged. */
    out_byte(0x3C4, 0x07);
    if (in_byte(0x3C5) & 0x01) shift256 = 1u;
    if (gfx && !shift256) goto repaint;        /* 4bpp graphics — phase-stable */

    if (!gfx) {                                /* no text cursor in graphics */
        out_byte(0x3D4, 0x0A);
        out_byte(0x3D5, (unsigned char)(in_byte(0x3D5) | 0x20u));
    }

    (void)in_byte(0x3DA);                      /* reset the attribute flip-flop */
    out_byte(0x3C0, (unsigned char)(0x10u | 0x20u));
    v = in_byte(0x3C1);
    out_byte(0x3C0, (unsigned char)(v & ~0x08u));                  /* blink off */

repaint:
    /* §force-repaint — the other half of "a function of the scenario and
     * nothing else", and it is the ORACLE's half.
     *
     * 86Box redraws a scanline only when `changedvram || fullchange`, and a
     * state built out of register writes alone dirties neither: 3CF (GR05/GR06)
     * writes do not set fullchange.  So the oracle can hash the PREVIOUS case's
     * picture — measured on vgacase 02, where three oracle runs gave
     * 3D61EAC8 (the previous case's frame) / D6F10A83 / D6F10A83, and the golden
     * froze the stale one.
     *
     * A CRTC write does set fullchange, but only when the value CHANGES (86Box
     * ★WHAT DOES SET IT, checked in the source rather than assumed.  In
     * `svga_out` (vid_svga.c:302-330) an ATTRIBUTE data write sets
     * `fullchange = mon_changeframecount` when the index is < 0x10 (the palette
     * entries, via the egapal recompute at :329) — and the index write itself
     * carries bit 5, so the same two instructions also assert PAS, which is the
     * third term of the reference's blank rule (`!scrblank && CRTC17 bit7 &&
     * attr_palette_enable`, vid_svga.c:852).  Writing the value straight back
     * changes no state on either axis.
     *
     * What stood here was a CR0C toggle, on the reasoning that "a CRTC write sets
     * fullchange when the value changes".  It does not — no 0x3D5 case in
     * `svga_out` touches fullchange — so on every case that took the `goto
     * repaint` shortcut (4bpp graphics, which skips the AR10 write above) the
     * oracle was free not to repaint at all.  MEASURED on vgafuzz-trio64: 219
     * oracle rows were an all-black frame against 119 of ours, and of the 109
     * rows where only the oracle was black, 62 had the oracle's own first fetch
     * address INSIDE the 32 KB the case had just filled — a card that scanned
     * that out could not have produced black. */
    (void)in_byte(0x3DA);                      /* reset the attribute flip-flop */
    out_byte(0x3C0, (unsigned char)(0x00u | 0x20u));   /* AR00, PAS asserted */
    v = in_byte(0x3C1);
    out_byte(0x3C0, v);                        /* same value back = fullchange */
}

#endif /* VGA_STAB_H */
