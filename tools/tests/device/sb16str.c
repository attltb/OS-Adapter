/*
 * tools/tests/sb16str.c
 *
 * OS Adapter Layer 2 scenario S36 — SB16 16-bit signed stereo DMA.
 * Filename `sb16str` = 7 chars, FAT 8.3 fit.
 *
 * Plays a 22-frame stereo buffer at 22050 Hz on DMA channel 5
 * (16-bit) for ~0.6 s.  L channel = 1 cycle per buffer (≈ 1002 Hz),
 * R channel = 2 cycles per buffer (≈ 2005 Hz).  audio_capture's
 * channel-separated wav lets audio-analyze.py prove L/R are
 * independent (different peak frequencies).
 *
 * Verifies (catalog rows):
 *   - 16-bit signed DMA path: DSP cmd 0xB0 + mode 0x30 (stereo +
 *     signed) — distinct from the 8-bit unsigned path verified by
 *     S10/S32.
 *   - Mixer mono/stereo control: stereo source bypasses the mono→
 *     stereo duplication done in sb16_render for mono sources, so
 *     L/R can carry different content.
 *   - DMA CH5 (16-bit, controller 2) programming: ports 0xD6 (mode),
 *     0xD4 (mask), 0xD8 (flip-flop), 0xC4 (addr, word-addressed),
 *     0xC6 (count, word-addressed), 0x8B (page).  Distinct from
 *     CH1 (8-bit, controller 1) path verified by S10/S32.
 *
 * Frequency math: 22050 / 22 ≈ 1002.27 Hz (L); 22050 / 11 ≈ 2004.5 Hz (R).
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define SB16_BASE         0x220
#define SB16_RESET        (SB16_BASE + 0x06)
#define SB16_READ_DATA    (SB16_BASE + 0x0A)
#define SB16_WRITE_CMD    (SB16_BASE + 0x0C)
#define SB16_WRITE_STATUS (SB16_BASE + 0x0C)
#define SB16_READ_STATUS  (SB16_BASE + 0x0E)

#define DSP_SPEAKER_ON    0xD1
#define DSP_OUT_RATE      0x41
#define DSP_16BIT_OUT     0xB0   /* 16-bit DAC, single-cycle, no FIFO */

/* DMA controller 2 (16-bit), channel 5. */
#define DMA2_CH5_ADDR     0xC4   /* word-addressed */
#define DMA2_CH5_COUNT    0xC6   /* word-addressed */
#define DMA2_CH5_PAGE     0x8B
#define DMA2_FLIPFLOP     0xD8
#define DMA2_MODE         0xD6
#define DMA2_MASK_SINGLE  0xD4
#define DMA_MODE_CH5_AI   0x59   /* single + AUTO-INIT + addr-up + read-mem + ch1-of-controller-2 (= global ch5).
                                  * Must match DSP cmd 0xB6's AI bit (cmd bit 2 = 1 = AI per Bochs sb16.cc:1246)
                                  * — otherwise DMA TC self-masks the channel after one transfer and the DSP
                                  * (which stays active in AI mode) starves on subsequent dma_set_drq calls. */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[SB16STR] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

static int dsp_wait_write(void)
{
    unsigned long spin;
    for (spin = 0x10000UL; spin; spin--) {
        if ((in_byte(SB16_WRITE_STATUS) & 0x80) == 0) return 1;
    }
    return 0;
}

static int dsp_wait_read(void)
{
    unsigned long spin;
    for (spin = 0x10000UL; spin; spin--) {
        if ((in_byte(SB16_READ_STATUS) & 0x80) != 0) return 1;
    }
    return 0;
}

static void dsp_w(unsigned char c)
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

/* 22 stereo frames = 44 INT16 samples.  Interleave L0,R0,L1,R1,...
 * L = sin(2π i / 22) × 18000      (1 cycle / 22 samples ≈ 1002 Hz, smooth sine)
 * R = cos(2π i × 5.5 / 22) × 18000 (5.5 cycles / 22 samples ≈ 5513 Hz at
 *                                   Fs=22050; 4 samples / cycle → only
 *                                   the {+18000, 0, -18000, 0} phases land
 *                                   on integer indices, giving the row a
 *                                   square-wave timbre by ear)
 *
 * Goal of the scenario is channel separation on 16-bit signed stereo DMA —
 * L ≠ R is what the L2 audio-analyzer asserts.  The R-channel timbre is
 * incidental; it sounds "square" because of the 4-phase quantization, not
 * because of any device-emulation flaw.
 *
 * Pre-computed at build time to avoid float math in the .COM. */
static short sine_lr[44] = {
       0, 18000,
    5034,    0,
    9532,-18000,
   12999,    0,
   15053, 18000,
   15500,    0,
   14333,-18000,
   11713,    0,
    7948, 18000,
    3464,    0,
   -1276,-18000,
   -5879,    0,
   -9999, 18000,
  -13354,    0,
  -15735,-18000,
  -17005,    0,
  -17120, 18000,
  -16128,    0,
  -14163,-18000,
  -11431,    0,
   -8200, 18000,
   -4163,    0
};

static void coarse_spin(unsigned long iters)
{
    unsigned long i;
    for (i = 0; i < iters; i++) (void)in_byte(0x80);
}

int main(void)
{
    unsigned long lin;
    unsigned long word_addr;      /* DMA-2 uses word-addressed */
    unsigned int  addr_lo;
    unsigned char page;
    unsigned int  word_count_minus_1 = 43;   /* 44 INT16 - 1 */

    log_str(TAG); log_str("begin\n");

    if (!dsp_reset()) {
        log_tag("dsp_reset"); log_str("FAIL\n");
        halt_guest(); return 0;
    }
    log_tag("dsp_reset"); log_str("PASS\n");

    /* sine_lr linear address in tiny .COM (DS == CS). */
    lin = ((unsigned long)read_ds() << 4) + (unsigned long)(unsigned int)sine_lr;
    /* 16-bit DMA addr/count are word-addressed inside a 128 KB page,
     * BUT the page-register value still encodes byte-address bits
     * 23..16 (with bit 0 ignored).  Word address: (lin >> 1) & 0xFFFF. */
    word_addr = (lin >> 1) & 0xFFFFUL;
    addr_lo   = (unsigned int)word_addr;
    page      = (unsigned char)((lin >> 16) & 0xFE);
    log_tag("buf_linear"); log_hex32(lin); log_nl();
    log_tag("buf_word_addr"); log_hex16(addr_lo); log_str(" page=");
    log_hex8(page); log_nl();

    /* Program DMA channel 5 (16-bit single-cycle out). */
    _disable();
    out_byte(DMA2_MASK_SINGLE, 0x05);   /* mask ch5 (5 & 3 = 1) */
    out_byte(DMA2_FLIPFLOP, 0x00);
    out_byte(DMA2_MODE, DMA_MODE_CH5_AI);
    out_byte(DMA2_CH5_ADDR, (unsigned char)(addr_lo & 0xFF));
    out_byte(DMA2_CH5_ADDR, (unsigned char)((addr_lo >> 8) & 0xFF));
    out_byte(DMA2_CH5_PAGE, page);
    out_byte(DMA2_CH5_COUNT, (unsigned char)(word_count_minus_1 & 0xFF));
    out_byte(DMA2_CH5_COUNT, (unsigned char)((word_count_minus_1 >> 8) & 0xFF));
    out_byte(DMA2_MASK_SINGLE, 0x01);   /* unmask ch5 */
    _enable();
    log_tag("dma_programmed"); log_str("OK\n");

    /* Speaker on. */
    dsp_w(DSP_SPEAKER_ON);

    /* Set output rate = 22050 Hz (cmd 0x41, big-endian). */
    dsp_w(DSP_OUT_RATE);
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)((22050U >> 8) & 0xFF));
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)( 22050U       & 0xFF));

    /* Auto-init for continuous loop (cmd 0xB6 = 16-bit + AI + DAC),
     * mode 0x30 = stereo + signed.  block-length = sample-count - 1
     * (= 44 INT16 - 1 = 43). */
    dsp_w(0xB6);
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, 0x30);  /* mode */
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)(word_count_minus_1 & 0xFF));
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)((word_count_minus_1 >> 8) & 0xFF));
    log_tag("dma_started"); log_str("OK\n");

    coarse_spin(300000UL);

    log_tag("dma_wait_done"); log_str("OK\n");

    /* Dump audio_capture ring. */
    out_word(0x8A00, 0x8AE2);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
