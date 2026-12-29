/*
 * tools/tests/opl3tone.c
 *
 * OS Adapter Layer 2 scenario S33 — OPL3 single-channel sine wave check.
 * Filename `opl3tone` = 8 chars, FAT 8.3 fit.
 *
 * Programs OPL3 channel 0 as a pure sine source on the carrier with
 * the modulator silenced, picks block=5 / F-num=659 for f ≈ 999.7 Hz,
 * key-on, then spins ~0.5 s, dumps audio_capture via iodebug 0x8AE2.
 *
 * Channel 0 operator layout (OPL2-compat addressing, also valid for
 * OPL3 chan 0 with NEW=0 default):
 *   - operator 0 (modulator) at register offset 0x00
 *   - operator 3 (carrier)   at register offset 0x03
 *
 * Frequency derivation (Yamaha YMF262 datasheet §4):
 *   f = F-num * 49716 / 2^(20 - block)
 *
 *   block=5, F-num=659  →  f = 659 * 49716 / 32768 = 999.7 Hz
 *
 * Verifies the nuked-OPL3 wrapper's register dispatch + audio_register
 * _source chain (`opl3_render` from audio_tick) end-to-end.
 *
 * ours-only — iodebug 0x8AE2 is a OS Adapter extension.
 */

#include <i86.h>
#include "test_lib.h"

#define OPL_INDEX  0x388
#define OPL_DATA   0x389

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[OPL3TONE] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Indexed OPL register write at the Adlib primary base.  Datasheet
 * recommends a settling delay (35 reads for AR/DR/SR settings on
 * real silicon); emulated decode is synchronous so any small spin
 * (or none) works. */
static void opl_w(unsigned char reg, unsigned char val)
{
    unsigned int i;
    out_byte(OPL_INDEX, reg);
    for (i = 0; i < 6; i++) (void)in_byte(OPL_INDEX);  /* tiny settle */
    out_byte(OPL_DATA, val);
    for (i = 0; i < 36; i++) (void)in_byte(OPL_INDEX);
}

static void coarse_spin(unsigned long iters)
{
    unsigned long i;
    for (i = 0; i < iters; i++) (void)in_byte(0x80);
}

int main(void)
{
    /* Channel 0 frequency: block=5, F-num=659 → 999.7 Hz */
    unsigned int  fnum  = 659;
    unsigned char block = 5;
    unsigned char b0_byte;

    log_str(TAG); log_str("begin\n");

    /* Silence: reset reg 0x04 (timer ctrl) — IRQ reset. */
    opl_w(0x04, 0x80);

    /* --- Operator 0 (modulator of channel 0) ----------------------
     *   0x20: AM=0, VIB=0, EG-type=1 (sustain), KSR=0, MULT=1
     *   0x40: KSL=0, TL=63 (silenced — we use additive mode and
     *         want only the carrier audible.  TL is 6-bit
     *         attenuation in 0.75 dB steps; 63 = -47 dB ≈ silent)
     *   0x60: AR=15 (immediate), DR=0
     *   0x80: SL=0, RR=0
     *   0xE0: WSEL=0 (sine)
     */
    opl_w(0x20, 0x21);
    opl_w(0x40, 0x3F);
    opl_w(0x60, 0xF0);
    opl_w(0x80, 0x00);
    opl_w(0xE0, 0x00);

    /* --- Operator 3 (carrier of channel 0) ------------------------
     *   Same envelope/waveform, but TL=0 (full volume).
     */
    opl_w(0x23, 0x21);
    opl_w(0x43, 0x00);
    opl_w(0x63, 0xF0);
    opl_w(0x83, 0x00);
    opl_w(0xE3, 0x00);

    /* --- Channel 0 connection -------------------------------------
     *   0xC0 bit 0 = CNT (1 = additive — both ops sum into output)
     *   Feedback = 0 (bits 3:1).
     */
    opl_w(0xC0, 0x01);

    /* --- F-number low byte ---------------------------------------- */
    opl_w(0xA0, (unsigned char)(fnum & 0xFF));

    /* --- Block + F-num high + KEY-ON ------------------------------
     *   0xB0 = (KON << 5) | (block << 2) | (fnum_high & 3)
     */
    b0_byte = (unsigned char)(0x20 | (block << 2) | ((fnum >> 8) & 0x03));
    opl_w(0xB0, b0_byte);

    log_tag("key_on"); log_str("OK B0=");
    log_hex8(b0_byte); log_nl();

    /* Spin so audio_capture collects ~0.3 s of synthesized samples. */
    coarse_spin(300000UL);

    /* Key off (release). */
    opl_w(0xB0, (unsigned char)(b0_byte & ~0x20));

    log_tag("key_off"); log_str("OK\n");

    /* Dump audio_capture ring. */
    out_word(0x8A00, 0x8AE2);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
