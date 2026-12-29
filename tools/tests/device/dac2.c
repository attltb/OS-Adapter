/*
 * tools/tests/dac2.c
 *
 * OS Adapter Layer 2 scenario S37 — SB16 DAC2 compatibility:
 * simultaneous SB16 PCM DAC + OPL3 FM synthesis sharing the audio
 * mixer.  Filename `dac2` = 4 chars, FAT 8.3 fit.
 *
 * Two segments captured into one audio_capture wav:
 *
 *   seg A  (0.0 .. 0.5 s)  SB16 PCM only (8-bit unsigned, 22050 Hz,
 *                          22-byte one-cycle sine ≈ 1002 Hz via auto-
 *                          init DMA on CH1) — OPL3 silent.
 *   seg B  (0.5 .. 1.0 s)  + OPL3 channel-0 carrier sine ~1999 Hz
 *                          (block=6, fnum=659).  SB16 PCM continues.
 *
 * Verifies the audio_mixer's INT32 summation path (audio.c::audio_tick
 * `mix_buf32[i] += src_buf[i]` over both registered render sources)
 * carries both DAC + FM outputs simultaneously.  audio-analyze sees:
 *   - seg A: RMS dominated by SB16 PCM, peak_hz near 1 kHz
 *   - seg B: RMS rises (two sources sum) + mixed spectral content
 *     (peak_hz pulled toward the louder/higher source, no longer pure
 *     1 kHz)
 *
 * ours-only — iodebug 0x8AE2 is a OS Adapter extension.
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

/* --- SB16 ports --- */
#define SB16_BASE         0x220
#define SB16_RESET        (SB16_BASE + 0x06)
#define SB16_READ_DATA    (SB16_BASE + 0x0A)
#define SB16_WRITE_CMD    (SB16_BASE + 0x0C)
#define SB16_WRITE_STATUS (SB16_BASE + 0x0C)
#define SB16_READ_STATUS  (SB16_BASE + 0x0E)

#define DSP_SPEAKER_ON    0xD1
#define DSP_OUT_RATE      0x41
#define DSP_BLOCK_LEN     0x48
#define DSP_SC8_AI        0x1C

#define DMA1_CH1_ADDR     0x02
#define DMA1_CH1_COUNT    0x03
#define DMA1_CH1_PAGE     0x83
#define DMA1_MODE         0x0B
#define DMA1_FLIPFLOP     0x0C
#define DMA1_MASK_SINGLE  0x0A
#define DMA_MODE_CH1_AI   0x59

/* --- OPL3 ports --- */
#define OPL_INDEX  0x388
#define OPL_DATA   0x389

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[DAC2] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* --- SB16 helpers (lifted from sb16tone.c) --- */

static int dsp_wait_write(void)
{
    unsigned long spin;
    for (spin = 0x10000UL; spin; spin--)
        if ((in_byte(SB16_WRITE_STATUS) & 0x80) == 0) return 1;
    return 0;
}

static int dsp_wait_read(void)
{
    unsigned long spin;
    for (spin = 0x10000UL; spin; spin--)
        if ((in_byte(SB16_READ_STATUS) & 0x80) != 0) return 1;
    return 0;
}

static void dsp_cmd(unsigned char c)
{
    dsp_wait_write();
    out_byte(SB16_WRITE_CMD, c);
}

static int dsp_reset(void)
{
    unsigned long spin;
    out_byte(SB16_RESET, 1);
    for (spin = 0; spin < 100; spin++) (void)in_byte(SB16_READ_STATUS);
    out_byte(SB16_RESET, 0);
    if (!dsp_wait_read()) return 0;
    return (in_byte(SB16_READ_DATA) == 0xAA);
}

static const unsigned char sine22[22] = {
    128, 164, 197, 224, 244, 254, 254, 244, 224, 197, 164,
    128,  91,  58,  31,  11,   1,   1,  11,  31,  58,  91
};

/* --- OPL3 helpers --- */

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

int main(void)
{
    unsigned long lin;
    unsigned int  addr_lo, count_minus_1 = 21;
    unsigned char page;
    unsigned int  fnum  = 659;
    unsigned char block = 6;       /* 659 * 49716 / 2^14 ≈ 1999 Hz */
    unsigned char b0_byte;

    log_str(TAG); log_str("begin\n");

    /* ===== SB16 PCM setup (mirrors S32 sb16tone) ===== */

    if (!dsp_reset()) {
        log_tag("dsp_reset"); log_str("FAIL\n");
        halt_guest(); return 0;
    }
    log_tag("dsp_reset"); log_str("PASS\n");

    lin = ((unsigned long)read_ds() << 4) + (unsigned long)(unsigned int)sine22;
    addr_lo = (unsigned int)(lin & 0xFFFF);
    page    = (unsigned char)((lin >> 16) & 0xFF);

    _disable();
    out_byte(DMA1_MASK_SINGLE, 0x05);
    out_byte(DMA1_FLIPFLOP, 0x00);
    out_byte(DMA1_MODE, DMA_MODE_CH1_AI);
    out_byte(DMA1_CH1_ADDR, (unsigned char)(addr_lo & 0xFF));
    out_byte(DMA1_CH1_ADDR, (unsigned char)((addr_lo >> 8) & 0xFF));
    out_byte(DMA1_CH1_PAGE, page);
    out_byte(DMA1_CH1_COUNT, (unsigned char)(count_minus_1 & 0xFF));
    out_byte(DMA1_CH1_COUNT, (unsigned char)((count_minus_1 >> 8) & 0xFF));
    out_byte(DMA1_MASK_SINGLE, 0x01);
    _enable();

    dsp_cmd(DSP_SPEAKER_ON);

    dsp_cmd(DSP_OUT_RATE);
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)((22050U >> 8) & 0xFF));
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)( 22050U       & 0xFF));

    dsp_cmd(DSP_BLOCK_LEN);
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)(count_minus_1 & 0xFF));
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)((count_minus_1 >> 8) & 0xFF));

    dsp_cmd(DSP_SC8_AI);
    log_tag("sb16_dma_started"); log_str("OK\n");

    /* ===== Segment A: SB16 PCM only (OPL3 silent) ===== */
    coarse_spin(150000UL);
    log_tag("seg_A_done"); log_str("OK\n");

    /* ===== OPL3 channel 0 carrier sine ~1999 Hz =====
     * Mirrors S33 opl3tone except block/fnum picks 2 kHz so spectra
     * are separable. */
    opl_w(0x04, 0x80);                          /* IRQ reset */
    opl_w(0x20, 0x21);                          /* op0 mult=1 */
    opl_w(0x40, 0x3F);                          /* op0 silenced */
    opl_w(0x60, 0xF0);
    opl_w(0x80, 0x00);
    opl_w(0xE0, 0x00);                          /* sine */
    opl_w(0x23, 0x21);                          /* op3 carrier */
    opl_w(0x43, 0x00);                          /* op3 full */
    opl_w(0x63, 0xF0);
    opl_w(0x83, 0x00);
    opl_w(0xE3, 0x00);
    opl_w(0xC0, 0x01);                          /* ch0 additive */
    opl_w(0xA0, (unsigned char)(fnum & 0xFF));
    b0_byte = (unsigned char)(0x20 | (block << 2) | ((fnum >> 8) & 3));
    opl_w(0xB0, b0_byte);
    log_tag("opl3_key_on"); log_str("OK B0=");
    log_hex8(b0_byte); log_nl();

    /* ===== Segment B: SB16 PCM + OPL3 FM 동시 ===== */
    coarse_spin(150000UL);
    log_tag("seg_B_done"); log_str("OK\n");

    /* Cleanup */
    opl_w(0xB0, (unsigned char)(b0_byte & ~0x20));   /* key off */

    /* Dump audio_capture ring (5 s by default). */
    out_word(0x8A00, 0x8AE2);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
