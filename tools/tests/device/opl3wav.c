/*
 * tools/tests/opl3wav.c
 *
 * OS Adapter Layer 2 scenario S34 — OPL3 waveform sweep + percussion BD.
 * Filename `opl3wav` = 7 chars, FAT 8.3 fit.
 *
 * Plays five back-to-back ~0.85 s segments into the audio_capture
 * 5-second ring, then dumps via iodebug 0x8AE2.  tools/audio-analyze.py
 * is invoked once per segment via --window-start / --window-duration.
 *
 *   t = 0.00 .. 0.85 s — WSEL 0 (sine)         f ≈ 999.7 Hz
 *   t = 0.85 .. 1.70 s — WSEL 1 (half-sine)
 *   t = 1.70 .. 2.55 s — WSEL 2 (full-rectified sine)
 *   t = 2.55 .. 3.40 s — WSEL 3 (quarter-pulse / "abs sine")
 *   t = 3.40 .. 4.25 s — Percussion BD (Bass Drum) trigger
 *
 * Verifies (S33 extends):
 *   - OPL3 waveform select register 0xE0/0xE3 dispatch (WSEL bits 1:0)
 *   - WSEL > 0 changes spectral shape: WSEL 2 (full-rectified) has
 *     no zero-crossings → analyzer reports peak_hz ≈ 0; WSEL 3 is
 *     all-positive too.  WSEL 1 (half-sine) crosses zero per cycle
 *     half (silenced) → zero-crossing freq same as input.
 *   - Percussion mode enable (reg 0xBD bit 5) + BD trigger (bit 4)
 *     produces audible output (non-silent RMS for the duration).
 *
 * audio_capture mirrors the audio_mixer output after sb16_render /
 * opl3_render mix.  Channel 0 alone is used; other OPL channels stay
 * silent (full TL).
 */

#include <i86.h>
#include "test_lib.h"

#define OPL_INDEX  0x388
#define OPL_DATA   0x389

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[OPL3WAV] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

static void opl_w(unsigned char reg, unsigned char val)
{
    unsigned int i;
    out_byte(OPL_INDEX, reg);
    for (i = 0; i < 6; i++) (void)in_byte(OPL_INDEX);
    out_byte(OPL_DATA, val);
    for (i = 0; i < 36; i++) (void)in_byte(OPL_INDEX);
}

static void coarse_spin(unsigned long iters)
{
    unsigned long i;
    for (i = 0; i < iters; i++) (void)in_byte(0x80);
}

/* Program channel 0 carrier + modulator for additive sine at
 * block=5/fnum=659 (≈999.7 Hz) with the given waveform select on
 * both operators.  Modulator silenced via TL=63, carrier full
 * (TL=0).  Caller is responsible for key-on/off via reg 0xB0. */
static void program_chan0(unsigned char wsel)
{
    opl_w(0x20, 0x21);          /* op0 mult=1, sustain */
    opl_w(0x40, 0x3F);          /* op0 TL=63 (silent) */
    opl_w(0x60, 0xF0);          /* op0 AR=15 DR=0 */
    opl_w(0x80, 0x00);          /* op0 SL=0 RR=0 */
    opl_w(0xE0, wsel);          /* op0 WSEL */
    opl_w(0x23, 0x21);          /* op3 mult=1 */
    opl_w(0x43, 0x00);          /* op3 TL=0 (full) */
    opl_w(0x63, 0xF0);          /* op3 AR=15 DR=0 */
    opl_w(0x83, 0x00);          /* op3 SL=0 RR=0 */
    opl_w(0xE3, wsel);          /* op3 WSEL */
    opl_w(0xC0, 0x01);          /* ch0 additive */
    opl_w(0xA0, 659 & 0xFF);    /* fnum low */
}

static void key_on_chan0(void)
{
    /* KON=1 + block=5 + fnum_high=2 → B0 = 0x36 */
    opl_w(0xB0, 0x20 | (5 << 2) | ((659 >> 8) & 3));
}

static void key_off_chan0(void)
{
    opl_w(0xB0, (5 << 2) | ((659 >> 8) & 3));   /* same minus KON */
}

/* Per-segment spin.  Empirically 150 k in_byte loops on KVM runs
 * ~0.6 s of real wall time once IRQ/audio_tick/render overhead is
 * accounted for.  5 segments × 0.6 s = 3 s, comfortably inside the
 * 5 s audio_capture ring with margin for ring-fill startup. */
#define SEGMENT_SPIN  150000UL

int main(void)
{
    unsigned char wsel;

    log_str(TAG); log_str("begin\n");

    /* IRQ reset (cosmetic). */
    opl_w(0x04, 0x80);

    /* ----- Segments 1..4: WSEL 0/1/2/3 ----- */
    for (wsel = 0; wsel < 4; wsel++) {
        program_chan0(wsel);
        key_on_chan0();
        log_tag("seg_wsel"); log_hex8(wsel); log_str(" key_on\n");
        coarse_spin(SEGMENT_SPIN);
        key_off_chan0();
    }

    /* ----- Segment 5: Percussion mode + BD (Bass Drum) -----
     *
     * BD uses channels 6 (operators 12 + 15) when reg 0xBD bit 5 = 1.
     * Program operators with default loud envelope, then enable PERC
     * (bit 5) plus BD (bit 4) in reg 0xBD.  BD freq comes from channel
     * 6's A6/B6 registers — pick fnum=900 block=4 (≈ 686 Hz).
     */
    opl_w(0xBD, 0x00);          /* disable percussion to start clean */

    /* Channel 6 operators: 12 (offset 0x10) modulator, 15 (offset 0x13) carrier. */
    opl_w(0x30, 0x01);          /* op12 mult=1 */
    opl_w(0x50, 0x3F);          /* op12 TL=63 silent (BD uses op15 only) */
    opl_w(0x70, 0xF0);          /* op12 AR=15 */
    opl_w(0x90, 0x00);
    opl_w(0xF0, 0x00);

    opl_w(0x33, 0x01);          /* op15 mult=1 */
    opl_w(0x53, 0x00);          /* op15 TL=0 full */
    opl_w(0x73, 0xF0);          /* op15 AR=15 */
    opl_w(0x93, 0x00);
    opl_w(0xF3, 0x00);

    opl_w(0xC6, 0x01);          /* ch6 additive */

    /* ch6 freq: fnum=900, block=4 → f = 900 * 49716 / 2^16 ≈ 683 Hz */
    opl_w(0xA6, 900 & 0xFF);
    opl_w(0xB6, (4 << 2) | ((900 >> 8) & 3));   /* KON stays 0 — PERC controls BD */

    /* Enable percussion mode (bit 5) + BD trigger (bit 4). */
    opl_w(0xBD, 0x20 | 0x10);
    log_tag("seg_perc_bd"); log_str("key_on\n");
    coarse_spin(SEGMENT_SPIN);
    opl_w(0xBD, 0x00);          /* disable percussion (releases BD) */

    /* Dump the 5-second ring. */
    out_word(0x8A00, 0x8AE2);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
