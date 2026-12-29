/*
 * tools/tests/device/vga_regsch.h — the REGISTER-STATE channel, shared.
 *
 * WHY THIS IS A SHARED HEADER AND NOT A vgamset-LOCAL HELPER.
 *
 * A scenario can reach a mode two ways, and they compare different things:
 *
 *   - by REPLAY (vgamset): the scenario writes a recorded register stream, so
 *     both axes are HANDED the same register values.  What is under test is the
 *     device's interpretation of them.
 *   - through the BIOS (vgacase's mode rows, vgatrans): the scenario asks for a
 *     mode by number and each axis's own VBIOS decides what to program — ours is
 *     SeaVGABIOS/clext, the oracle's is the real GD5446 ROM.  What is under test
 *     includes the FIRMWARE.
 *
 * Only the second kind can see a BIOS table divergence, and until now only the
 * first kind reported registers at all.  So the register state after a BIOS
 * mode set was never compared against the oracle anywhere in the suite, and two
 * real divergences sat in our clext tables unseen: the 24bpp row offset (tight
 * where the real ROM pads) and SR07's linear-aperture nibble (set where the real
 * ROM leaves it clear).  Neither was visible while our device happened to ignore
 * the diverging field — a latent firmware difference with no consumer produces
 * no wrong pixel.  Both surfaced only when the device started honouring the
 * field, i.e. as an app-level regression instead of a verifier row.
 *
 * That is the gap this header closes.  Comparing the registers a mode set lands
 * on does not depend on our device consuming them today, so it catches the
 * divergence at the moment it is INTRODUCED rather than at the moment something
 * later starts depending on it.
 *
 * Read back BY THE GUEST, so both axes are compared at the same instruction
 * point and the oracle needs no patch — the method idxprobe established.
 *
 * Chosen registers are plain storage with no reserved-bit reconstruction (SR04
 * is deliberately absent: our read-back drops its bit 0 and that divergence is
 * already judged and left alone).  Call it AFTER the frame capture so the
 * index-port writes it does cannot perturb the frame the CRC was taken from.
 * The attribute controller is left out on purpose: reading it means touching a
 * flip-flop that a stray 0x3DA read resets, and idxprobe was bitten by exactly
 * that (an odd toggle left AR13 poisoned).
 */

#ifndef VGA_REGSCH_H
#define VGA_REGSCH_H

static void report_regs(void)
{
    static const struct { unsigned int iport, dport; unsigned char idx; } R[] = {
        { 0x3C4, 0x3C5, 0x07 },   /* SR07 — pixel format + linear-aperture nibble */
        { 0x3C4, 0x3C5, 0x01 },   /* SR01 — dot clock /2 = character clock width */
        { 0x3C4, 0x3C5, 0x06 },   /* SR06 — extension lock latch                */
        { 0x3CE, 0x3CF, 0x05 },   /* GR05 — shift register / 256-colour shift    */
        { 0x3CE, 0x3CF, 0x06 },   /* GR06 — alpha vs graphics, memory map        */
        { 0x3CE, 0x3CF, 0x09 },   /* GR09 — bank 0 (the driver's clear loop walks
                                   *        this; it decides WHICH VRAM the
                                   *        0xA0000 window shows)               */
        { 0x3CE, 0x3CF, 0x0A },   /* GR0A — bank 1 (dual-bank mode)             */
        { 0x3CE, 0x3CF, 0x0B },   /* GR0B — bank granularity + dual-bank enable */
        { 0x3D4, 0x3D5, 0x13 },   /* CR13 — offset (pitch), low 8 bits           */
        { 0x3D4, 0x3D5, 0x14 },   /* CR14 — underline/DWORD.  A DATAPATH bit, not
                                   *        timing: bit6 says the address counter
                                   *        counts dwords.  It sat outside every
                                   *        judged column until the full CRTC blob
                                   *        exposed it (ours 0x40 vs the real
                                   *        ROM's 0x00 on every SVGA mode).      */
        { 0x3D4, 0x3D5, 0x1B },   /* CR1B — Cirrus: offset bit 8, start bits     */
        { 0x3D4, 0x3D5, 0x17 },   /* CR17 — byte/word/dword, address wrap        */
#ifdef VGA_REGSCH_S3
        { 0x3D4, 0x3D5, 0x51 },   /* CR51 — S3 family: offset bits 9:8 (+ start
                                   *        bits, bank bits).  CR1B above is the
                                   *        CIRRUS pitch extension; the S3 parts
                                   *        put the same high bits HERE, so on an
                                   *        S3 this list reported CR13 and nothing
                                   *        that says which multiple of 256 it
                                   *        belongs to — a hole in this axis's own
                                   *        stated contract ("the kept register
                                   *        state", vgamsetv.c).
                                   *
                                   *        ★S3-ONLY, AND THAT IS MEASURED, NOT
                                   *        TIDINESS.  2026-08-11, both axes, this
                                   *        entry unguarded:
                                   *            vgamset       (Cirrus) 28/28 rows
                                   *                DIVERGE — oracle 00, ours
                                   *                80/88/8C/8E
                                   *            vgamset-virge (ViRGE)   0/43 rows
                                   *                diverge — 00 and 10, agreed
                                   *        0x51 is not an index a GD5446 has, so
                                   *        on Cirrus this reads our CRTC index
                                   *        DECODE (0x51 folding onto CR11, whose
                                   *        protect bit is that 0x80) rather than
                                   *        a pitch — the same folding class as
                                   *        [[project_s3_virge_video_exit_cr13]].
                                   *        That divergence may well be real, but
                                   *        `regs` outranks `crc` in the authority
                                   *        order, so leaving it in would mask
                                   *        every downstream column on a currently
                                   *        clean 30-row axis.  A register gets
                                   *        into this list on the card that HAS it.
                                   *
                                   *        NO UNLOCK is issued, same reasoning as
                                   *        vgarendv.c cr_read(): the replayed
                                   *        stream already unlocked whatever it
                                   *        needed, and unlocking from the test
                                   *        would make this file DECIDE the lock
                                   *        state instead of measuring it.
                                   *        APPENDED rather than placed next to
                                   *        CR13: the field POSITIONS of this list
                                   *        are quoted in records already written.
                                   *
                                   *        Trio64 axes (vbregt64) have not been
                                   *        measured for this column yet — define
                                   *        VGA_REGSCH_S3 there once they are. */
#endif
    };
    unsigned int i;
    for (i = 0; i < sizeof R / sizeof R[0]; i++) {
        if (i) emit('/');
        out_byte(R[i].iport, R[i].idx);
        hex(in_byte(R[i].dport), 2);
    }

    /* The hidden DAC (RAMDAC control), which is NOT an indexed register and is
     * the last input to the pixel depth that the list above cannot show.  Both
     * implementations read it to decide bpp from the same SR07, so when every
     * indexed register agrees and the picture still differs, this is what is
     * left — and it is precisely the state a replayed stream cannot set, since
     * arming it means READING 0x3C6 and the recorder folds reads away.
     *
     * Arming is four consecutive reads of 0x3C6; the fourth returns the control
     * byte (86Box gd54xx_in, vid_cl54xx.c:1462).  On a 5446 that fourth read
     * also clears the state, so this probe leaves nothing armed behind it — and
     * it only reads, so the pel mask it shares a port with is untouched.
     *
     * ★AND THAT UNREACHABILITY HAS ALREADY COST A CORRECT RULE (2026-07-29).
     * In a REPLAYED scenario (vgamset) `hdr` is therefore always 0x00 no matter
     * what the recorded driver really did.  Streams 1C/1D are the Windows
     * 64K-colour driver at 800x600 — genuinely 16bpp, hidden DAC 0xc1 on real
     * hardware — but replayed they present as "SR07 says BPP_16, DAC says
     * 8bpp", which is exactly the signature of the Cirrus 8bpp-at-double-dot-
     * rate mode.  A implementation handed that state is RIGHT to double the
     * width, and both axes now do.
     *
     * `ecb4484` removed the width-doubling rule because 1C/1D "came out 1600
     * wide against the oracle's 800".  Those two rows could not have decided
     * it: the register that separates the two cases is unreachable in that
     * scenario, so the wrong rule (SR07 alone) and the right one (SR07 + hidden
     * DAC) behave identically there.  ★A scenario that cannot express the
     * discriminator is not evidence about it — before letting a row overturn a
     * rule, ask what that row can SET. */
    emit(' '); emit('h'); emit('d'); emit('r'); emit('=');
    (void)in_byte(0x3C6);
    (void)in_byte(0x3C6);
    (void)in_byte(0x3C6);
    hex(in_byte(0x3C6), 2);
}

#endif /* VGA_REGSCH_H */
