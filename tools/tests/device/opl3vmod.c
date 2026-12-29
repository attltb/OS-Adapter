/*
 * tools/tests/opl3vmod.c
 *
 * OS Adapter Layer 2 scenario S35 — OPL3 tremolo / vibrato / feedback
 * modulation check.  Filename `opl3vmod` = 8 chars, FAT 8.3 fit.
 *
 * Four 0.7-s segments, all driving channel 0 carrier at block=5/
 * fnum=659 (≈ 999.7 Hz, same baseline as S33/S34):
 *
 *   seg 1  baseline      — clean sine, AM/VIB off, feedback 0
 *   seg 2  +tremolo (AM) — op0+op3 reg 0x20 bit 7 set, reg 0xBD bit 7 = 1
 *   seg 3  +vibrato (FM) — op0+op3 reg 0x20 bit 6 set, reg 0xBD bit 6 = 1
 *   seg 4  +feedback 7   — reg 0xC0 bits 3:1 = 7 (max self-modulation)
 *
 * Each segment writes a distinct OPL3 register configuration, audio_
 * capture's 8-s ring catches all four, run-audio-test.sh extracts
 * /AUDIO.WAV, audio-analyze.py walks per-segment windows.
 *
 * Verifies (catalog row "Tremolo / vibrato / feedback"):
 *   - reg 0xBD top two bits (AM/VIB depth) reach the Nuked OPL3 chip
 *   - reg 0x20 top two bits (per-operator AM/VIB enable) reach
 *   - reg 0xC0 bits 3:1 (feedback level) reach
 *
 * Each modulator should produce a measurable spectral / amplitude
 * signature change vs the baseline.  Precise modulation-depth FFT
 * verification (3.7 Hz AM sidebands, 6.1 Hz FM sidebands, integer
 * harmonics from feedback) is out of reach for the zero-crossing
 * analyzer — separate scipy/numpy round.  This test only confirms
 * dispatch (non-identical baseline-vs-modulated stats).
 */

#include <i86.h>
#include "test_lib.h"

#define OPL_INDEX  0x388
#define OPL_DATA   0x389

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[OPL3VMOD] "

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

/* op_flags packs AM (bit 7) + VIB (bit 6) for reg 0x20-style bytes.
 * MULT bits 3:0 stay 1; sustain bit 5 set.  KSR bit 4 = 0. */
static unsigned char op20_byte(unsigned char am, unsigned char vib)
{
    unsigned char b = 0x21;             /* mult=1, sustain */
    if (am)  b |= 0x80;
    if (vib) b |= 0x40;
    return b;
}

/* Program channel 0 carrier sine with the given AM/VIB enables and
 * feedback level (0..7).  block=5/fnum=659 → ~999.7 Hz.  Caller
 * handles key-on/off via reg 0xB0. */
static void program(unsigned char am, unsigned char vib,
                    unsigned char feedback /* 0..7 */)
{
    unsigned char op20 = op20_byte(am, vib);

    opl_w(0x20, op20);
    opl_w(0x40, 0x3F);              /* op0 silenced (TL=63) */
    opl_w(0x60, 0xF0);
    opl_w(0x80, 0x00);
    opl_w(0xE0, 0x00);              /* WSEL=0 sine */

    opl_w(0x23, op20);
    opl_w(0x43, 0x00);              /* op3 full TL=0 */
    opl_w(0x63, 0xF0);
    opl_w(0x83, 0x00);
    opl_w(0xE3, 0x00);

    /* reg 0xC0: bits 3:1 = feedback, bit 0 = CNT (additive).
     * OPL3 NEW=0 (default) so bits 4-7 = 0. */
    opl_w(0xC0, (unsigned char)((feedback & 7) << 1) | 0x01);

    opl_w(0xA0, 659 & 0xFF);
}

static void key_on(void)
{
    opl_w(0xB0, 0x20 | (5 << 2) | ((659 >> 8) & 3));
}

static void key_off(void)
{
    opl_w(0xB0, (5 << 2) | ((659 >> 8) & 3));
}

#define SEGMENT_SPIN 100000UL   /* spin tuned to land 4 segments inside the
                                 * audio_capture 8-s ring + run-audio-test.sh
                                 * 60-s timeout, accounting for OPL writes
                                 * + audio_tick overhead on KVM. */

int main(void)
{
    log_str(TAG); log_str("begin\n");

    opl_w(0x04, 0x80);              /* IRQ reset (cosmetic) */

    /* ----- Segment 1: baseline (no modulation, feedback 0) ----- */
    opl_w(0xBD, 0x00);              /* AM/VIB depth = 0 (low) + perc off */
    program(0 /*am*/, 0 /*vib*/, 0 /*fb*/);
    key_on();
    log_tag("seg1_baseline"); log_str("on\n");
    coarse_spin(SEGMENT_SPIN);
    key_off();

    /* ----- Segment 2: + Tremolo (AM) ----- */
    opl_w(0xBD, 0x80);              /* AM depth = 1 (4.8 dB) */
    program(1 /*am*/, 0 /*vib*/, 0 /*fb*/);
    key_on();
    log_tag("seg2_tremolo"); log_str("on\n");
    coarse_spin(SEGMENT_SPIN);
    key_off();

    /* ----- Segment 3: + Vibrato (FM) ----- */
    opl_w(0xBD, 0x40);              /* VIB depth = 1 (14 cents) */
    program(0 /*am*/, 1 /*vib*/, 0 /*fb*/);
    key_on();
    log_tag("seg3_vibrato"); log_str("on\n");
    coarse_spin(SEGMENT_SPIN);
    key_off();

    /* ----- Segment 4: + Feedback 7 (max self-modulation) ----- */
    opl_w(0xBD, 0x00);              /* AM/VIB off again */
    program(0 /*am*/, 0 /*vib*/, 7 /*fb*/);
    key_on();
    log_tag("seg4_feedback7"); log_str("on\n");
    coarse_spin(SEGMENT_SPIN);
    key_off();

    /* Dump audio_capture 8-s ring. */
    out_word(0x8A00, 0x8AE2);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
