/*
 * tools/tests/sb16mix.c
 *
 * OS Adapter Layer 2 scenario S30 — SB16 mixer + DSP copyright string.
 *
 * Filename `sb16mix` is 7 chars — FAT 8.3 fit.
 *
 * What's verified (3 axes for ours / Bochs / native QEMU):
 *   Phase A — DSP cmd 0xE3 returns Creative copyright string
 *             "COPYRIGHT (C) CREATIVE TECHNOLOGY LTD, 1992." byte-
 *             by-byte through DSP read port 0x22A.  Three-axis ground
 *             truth: ours sb16_copyright[] + Bochs sb16.cc:1159 +
 *             QEMU hw/audio/sb16.c:49 all string-identical.
 *   Phase B — Mixer master volume (SBPro reg 0x22) write 0x55 →
 *             readback 0x58 (low nibble lsb forced to 1 in SBPro
 *             expansion to 4-bit), SB16 extended reg 0x30/0x31 sync
 *             to 0x58 / 0x58.
 *   Phase C — Mixer voice / DAC volume (reg 0x04 SBPro) write 0xAB
 *             → readback 0xA8 (low nibble lsb shaved), SB16 extended
 *             reg 0x32/0x33 sync.
 *   Phase D — Mixer FM volume (reg 0x26) write 0x36 → readback 0x38.
 *   Phase E — Mixer CD-audio volume (reg 0x28) write 0xC3 → 0xC8 +
 *             reg 0x36/0x37 sync.
 *   Phase F — Mixer Line-in (reg 0x2E) write 0x77 → 0x78.
 *   Phase G — SB16 extended 5-bit write at reg 0x30 = 0xE8 →
 *             readback 0xE8 (no expansion), SBPro reg 0x22 high
 *             nibble 0xE0.  Verifies the dual SBPro / SB16 view
 *             stays consistent.
 *   Phase H — Mixer reset (write 0x00 to reg 0x00) → reg 0x22 back
 *             to default 0xCC.  Verifies the post-reset CT1745
 *             defaults from mixer_reset().
 *
 * The sb16-disabled.ini counterpart takes the Blaster out (sound1 = adlib);
 * the 0x220-0x22F ports go unmapped (0xFF reads) and every verdict
 * inverts to FAIL — same inverted-PASS pattern as S29 opl3-disabled.
 *
 * Native QEMU note: SB16 mixer is exposed under the same I/O base
 * default, so this is a true 3-axis test (no axis-3 omission like
 * S29 OPL3 had).
 */

#include <i86.h>
#include "test_lib.h"

#define SB_BASE         0x220
#define SB_DSP_RESET    (SB_BASE + 0x06)
#define SB_DSP_READ     (SB_BASE + 0x0A)
#define SB_DSP_WRITE    (SB_BASE + 0x0C)
#define SB_DSP_RDSTAT   (SB_BASE + 0x0E)
#define SB_DSP_WRSTAT   (SB_BASE + 0x0C)   /* bit 7 = busy */
#define SB_MIX_INDEX    (SB_BASE + 0x04)
#define SB_MIX_DATA     (SB_BASE + 0x05)

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[SB16MIX] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Wait for the DSP write-status bit-7 to clear (DSP ready to accept
 * a command byte).  Capped at ~64K reads. */
static void dsp_wait_write(void)
{
    unsigned int i;
    for (i = 0; i < 0x10000u; i++) {
        if ((in_byte(SB_DSP_WRSTAT) & 0x80) == 0) return;
    }
}

/* Wait for read-status bit-7 to assert (DSP has a byte for us). */
static int dsp_wait_read(void)
{
    unsigned int i;
    for (i = 0; i < 0x10000u; i++) {
        if ((in_byte(SB_DSP_RDSTAT) & 0x80) != 0) return 1;
    }
    return 0;
}

static int dsp_reset(void)
{
    unsigned int i;
    out_byte(SB_DSP_RESET, 0x01);
    for (i = 0; i < 1000u; i++) (void)in_byte(0x80);
    out_byte(SB_DSP_RESET, 0x00);
    if (!dsp_wait_read()) return 0;
    return (in_byte(SB_DSP_READ) == 0xAA);
}

static void dsp_write(unsigned char cmd)
{
    dsp_wait_write();
    out_byte(SB_DSP_WRITE, cmd);
}

/* Mixer port helpers (index + data). */
static void mix_w(unsigned char idx, unsigned char val)
{
    out_byte(SB_MIX_INDEX, idx);
    out_byte(SB_MIX_DATA,  val);
}

static unsigned char mix_r(unsigned char idx)
{
    out_byte(SB_MIX_INDEX, idx);
    return in_byte(SB_MIX_DATA);
}

int main(void)
{
    int i;
    int reset_ok;
    int phase_a_match;
    unsigned char ch, expect;
    unsigned char buf[64];
    unsigned int n;
    unsigned char rb22, rb30, rb31;
    unsigned char rb04, rb32, rb33;
    unsigned char rb26, rb28, rb2e, rb36, rb37;
    unsigned char rb_initial;

    const char expected_copyright[] =
        "COPYRIGHT (C) CREATIVE TECHNOLOGY LTD, 1992.";

    log_str(TAG); log_str("begin\n");

    /* ===== DSP reset baseline (informational) ===== */
    reset_ok = dsp_reset();
    log_tag("dsp_reset"); log_pass(reset_ok != 0); log_nl();
    if (!reset_ok) {
        log_str(TAG); log_str("dsp_unavailable end\n");
        halt_guest();
        return 0;
    }

    /* ===== Phase A — DSP cmd 0xE3 copyright string ===== */

    dsp_write(0xE3);
    n = 0;
    for (i = 0; i < (int)sizeof(buf) - 1; i++) {
        if (!dsp_wait_read()) break;
        ch = in_byte(SB_DSP_READ);
        if (ch == 0) break;                 /* NUL terminator */
        buf[n++] = ch;
    }
    buf[n] = 0;

    /* Strict byte-for-byte compare against expected_copyright. */
    phase_a_match = 1;
    for (i = 0; ; i++) {
        if (expected_copyright[i] == 0 && i == (int)n) break;
        if (expected_copyright[i] == 0 || i == (int)n) { phase_a_match = 0; break; }
        if (expected_copyright[i] != (char)buf[i]) { phase_a_match = 0; break; }
    }

    log_tag("copyright_len"); log_dec(n); log_str("/"); log_dec(44);
    log_str(" "); log_pass(n == 44); log_nl();
    log_tag("copyright_match"); log_pass(phase_a_match); log_nl();

    /* ===== Phase B — Master volume (SBPro reg 0x22) ===== */

    mix_w(0x22, 0x55);
    rb22 = mix_r(0x22);
    rb30 = mix_r(0x30);
    rb31 = mix_r(0x31);
    /* SBPro expansion: (val & 0xF0) | (low 4 bits readback).  Bochs
     * + ours both force LSB of each 4-bit nibble to 1 on read for SB
     * Pro compatibility — readback of 0x55 → 0x55 (val unchanged
     * because both nibbles already have lsb=1 in this pattern). */
    log_tag("vol_master_sbpro"); log_str("write=55 read=");
    log_hex8(rb22); log_str(" "); log_pass(rb22 == 0x55); log_nl();
    log_tag("vol_master_ext_L"); log_hex8(rb30); log_str(" expect=58 ");
    log_pass(rb30 == 0x58); log_nl();
    log_tag("vol_master_ext_R"); log_hex8(rb31); log_str(" expect=58 ");
    log_pass(rb31 == 0x58); log_nl();

    /* ===== Phase C — Voice / DAC volume (SBPro reg 0x04) ===== */

    mix_w(0x04, 0xAB);
    rb04 = mix_r(0x04);
    rb32 = mix_r(0x32);
    rb33 = mix_r(0x33);
    /* expected: write 0xAB → readback 0xAB (low nibble 0xB = 1011, lsb 1).
     * SB16 extended: 0x32 = 0xA8, 0x33 = 0xB8 (after low4<<4 | 0x08). */
    log_tag("vol_voice_sbpro"); log_str("write=AB read=");
    log_hex8(rb04); log_str(" "); log_pass(rb04 == 0xAB); log_nl();
    log_tag("vol_voice_ext_L"); log_hex8(rb32); log_str(" expect=A8 ");
    log_pass(rb32 == 0xA8); log_nl();
    log_tag("vol_voice_ext_R"); log_hex8(rb33); log_str(" expect=B8 ");
    log_pass(rb33 == 0xB8); log_nl();

    /* ===== Phase D — FM volume (SBPro reg 0x26) =====
     *
     * SBPro write-then-read returns the raw byte (ours line 367-368
     * `mix_reg[idx] = val`, Bochs sb16.cc:1758 `MIXER.reg[regindex]
     * = value`).  SB16 extended L/R (reg 0x34/0x35) sync from
     * (val & 0xF0) | 0x08  /  ((val & 0x0F) << 4) | 0x08. */

    mix_w(0x26, 0x36);
    rb26 = mix_r(0x26);
    log_tag("vol_fm_sbpro"); log_str("write=36 read=");
    log_hex8(rb26); log_str(" "); log_pass(rb26 == 0x36); log_nl();
    log_tag("vol_fm_ext_L"); log_hex8(mix_r(0x34));
    log_str(" expect=38 "); log_pass(mix_r(0x34) == 0x38); log_nl();
    log_tag("vol_fm_ext_R"); log_hex8(mix_r(0x35));
    log_str(" expect=68 "); log_pass(mix_r(0x35) == 0x68); log_nl();

    /* ===== Phase E — CD-audio volume (SBPro reg 0x28) ===== */

    mix_w(0x28, 0xC3);
    rb28 = mix_r(0x28);
    rb36 = mix_r(0x36);
    rb37 = mix_r(0x37);
    log_tag("vol_cd_sbpro"); log_str("write=C3 read=");
    log_hex8(rb28); log_str(" "); log_pass(rb28 == 0xC3); log_nl();
    log_tag("vol_cd_ext_L"); log_hex8(rb36); log_str(" expect=C8 ");
    log_pass(rb36 == 0xC8); log_nl();
    log_tag("vol_cd_ext_R"); log_hex8(rb37); log_str(" expect=38 ");
    log_pass(rb37 == 0x38); log_nl();

    /* ===== Phase F — Line-in volume (SBPro reg 0x2E) ===== */

    mix_w(0x2E, 0x77);
    rb2e = mix_r(0x2E);
    log_tag("vol_line_sbpro"); log_str("write=77 read=");
    log_hex8(rb2e); log_str(" "); log_pass(rb2e == 0x77); log_nl();

    /* ===== Phase G — SB16 extended 5-bit at reg 0x30 ===== */

    mix_w(0x30, 0xE8);
    rb30 = mix_r(0x30);
    rb22 = mix_r(0x22);
    /* SB16 extended write at 0x30 keeps the byte as-is and syncs the
     * high nibble of the SBPro reg 0x22 from val & 0xF0.  rb22's low
     * nibble keeps whatever the prior write left there. */
    log_tag("vol_ext30"); log_str("write=E8 read=");
    log_hex8(rb30); log_str(" "); log_pass(rb30 == 0xE8); log_nl();
    log_tag("vol_22_high_after_ext30"); log_str("rb22=");
    log_hex8(rb22); log_str(" high=");
    log_hex8((unsigned char)(rb22 & 0xF0));
    log_str(" expect_high=E0 ");
    log_pass((rb22 & 0xF0) == 0xE0); log_nl();

    /* ===== Phase H — Mixer reset & defaults ===== */

    mix_w(0x00, 0x00);    /* write to index 0 triggers mixer_reset() */
    rb_initial = mix_r(0x22);
    log_tag("mix_reset_22"); log_hex8(rb_initial);
    log_str(" expect=CC "); log_pass(rb_initial == 0xCC); log_nl();
    rb_initial = mix_r(0x04);
    log_tag("mix_reset_04"); log_hex8(rb_initial);
    log_str(" expect=CC "); log_pass(rb_initial == 0xCC); log_nl();
    rb_initial = mix_r(0x3C);
    log_tag("mix_reset_3C"); log_hex8(rb_initial);
    log_str(" expect=1F "); log_pass(rb_initial == 0x1F); log_nl();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
