/*
 * tools/tests/device/vga_mset_replay.h — replay one recorded mode-set stream.
 *
 * Extracted from vgamset.c verbatim, for the same reason vga_regsch.h was: a
 * second scenario needs to reach the SAME device state before it can measure
 * anything, and two copies of this would drift.  vgarendv.c replays the
 * identical streams and then paints, so if this body diverged between them the
 * render axis would be measuring a different mode than the mode-set axis named.
 *
 * The three "re-enable" writes at the end are not tidying — each one was paid
 * for by rows that measured a blanked or held card instead of the mode the
 * stream was issued to reach.  Their history is in the comments below; do not
 * drop them when reading this as "just a loop over writes".
 *
 * Requires: CAT_MSET (a catalogue), out_byte/in_byte.
 */
#ifndef VGA_MSET_REPLAY_H
#define VGA_MSET_REPLAY_H


/*
 * Replay one stream.
 *
 * The index-port write is folded away in the trace — the data write carries its
 * own index — so each record is (data port, index, value) and the index write
 * has to be reissued here.  The attribute controller is the exception: it has
 * one port for both, and a stray read of the input status register is what
 * resets its flip-flop, so the address is written first and then the data to
 * the SAME port.
 */
static void replay(unsigned int first, unsigned int n)
{
    unsigned int i;

    for (i = 0; i < n; i++) {
        unsigned char port = CAT_MSET[first + i].port;
        unsigned char idx  = CAT_MSET[first + i].idx;
        unsigned char val  = CAT_MSET[first + i].val;

        switch (port) {
        case 0xC5: out_byte(0x3C4, idx); out_byte(0x3C5, val); break;  /* SR */
        case 0xCF: out_byte(0x3CE, idx); out_byte(0x3CF, val); break;  /* GR */
        case 0xD5: out_byte(0x3D4, idx); out_byte(0x3D5, val); break;  /* CR */
        case 0xB5: out_byte(0x3B4, idx); out_byte(0x3B5, val); break;  /* CR mono */
        case 0xC0:                                                     /* AR */
            (void)in_byte(0x3DA);            /* reset the flip-flop first */
            out_byte(0x3C0, idx);
            out_byte(0x3C0, val);
            break;
        case 0xC2: out_byte(0x3C2, val); break;                        /* misc */
        case 0xC6: out_byte(0x3C6, val); break;                        /* pel mask */
        case 0xC8: out_byte(0x3C8, val); break;                        /* pel write idx */
        case 0xC9: out_byte(0x3C9, val); break;                        /* pel data */
        default:   break;      /* a port we do not drive; skipping is honest */
        }
    }

    /* Re-enable video.  Every real mode set ends by writing 0x20 to 0x3C0 — the
     * palette-address-source bit — and the trace CANNOT carry it: that is an
     * index write with no data byte after it, and the recorder folds writes into
     * (port, index, value) triples.  Measured: the recorded streams use AR
     * indices 0x00-0x14 and not one has bit 5 set.
     *
     * Without this the replay leaves the display blanked, which our device
     * reports faithfully — every mismatching row came back as 1600x1200, the
     * HOST surface, because no render path had resolved.  The row then measures
     * "screen off" rather than the mode the stream was issued to reach. */
    (void)in_byte(0x3DA);
    out_byte(0x3C0, 0x20);

    /* The OTHER half of "re-enable video", and the same argument.  SR01 bit 5 is
     * the sequencer's screen-off bit, which a BIOS sets BEFORE reprogramming the
     * timing chain and clears after — and the recorder captures the set (it is a
     * (port, index, value) triple like any other) while the clear is folded away
     * or never issued inside the traced window.  Six streams therefore end with
     * the screen still off, and a blanked card is not the mode the stream was
     * issued to reach.
     *
     * MEASURED before this line existed: those six rows (00, 01, 09, 0C, 0D, 0E)
     * were the ones whose GEOMETRY disagreed with the oracle — it reported
     * 0050x0190, i.e. CR01+1 = 80 CHARACTERS by 400, a geometry that never got
     * multiplied by the character width because a blanked card resolves no
     * render mode.  Correlation was 25 of 26 streams: every stream ending
     * screen-off differed, and the only differing stream that does not end
     * screen-off is 0A, which is a separate question and stays open.
     *
     * Read-modify-write, not a blind store: everything else in SR01 (the 8/9-dot
     * character clock in bit 0 above all) is part of what the stream was
     * measuring, and clobbering it would change the very geometry this row
     * reports. */
    out_byte(0x3C4, 0x01);
    out_byte(0x3C5, (unsigned char)(in_byte(0x3C5) & 0xDF));

    /* And the third: CR17 bit 7, the CRTC's hardware reset.  A BIOS holds the
     * timing generators in reset while it rewrites the chain and releases them
     * at the end; stream 0A is recorded with the hold (CR17 = 0x01) and without
     * the release, where every other stream ends at 0xA3.
     *
     * A card left in reset does not merely look wrong — it makes the row STOP
     * BEING A TEST.  86Box gates its screen-size update on this bit
     * (vid_svga.c: `if ((svga->crtc[0x17] & 0x80) && ...)`), so with it clear the
     * geometry it reports is whatever the value happened to be when the bit went
     * away MID-STREAM: measured 0050x0190, i.e. 80 by 400, a width that is the
     * character count caught before the dot-width multiply.  That is a function
     * of where the replay froze, not of the mode set the row is named after.
     *
     * OR, not a store: every other stream already ends with bit 7 set, so this
     * is a no-op for 25 of the 26 and cannot perturb rows that already agree. */
    out_byte(0x3D4, 0x17);
    out_byte(0x3D5, (unsigned char)(in_byte(0x3D5) | 0x80));
}

#endif /* VGA_MSET_REPLAY_H */
