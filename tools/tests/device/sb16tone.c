/*
 * tools/tests/sb16tone.c
 *
 * OS Adapter Layer 2 scenario S32 — SB16 PCM audio synthesis check.
 * Filename `sb16tone` = 8 chars, FAT 8.3 fit.
 *
 * Plays a 1 kHz sine wave via 8-bit auto-init DMA on channel 1 for
 * ~1.2 s, then dumps the audio_capture ring via iodebug 0x8AE2.
 * tools/audio-analyze.py asserts the captured fundamental matches
 * within 5%.
 *
 * Design:
 *   - 22-byte buffer holds one cycle of a sine at 22050 Hz sample
 *     rate: 22050 Hz / 1000 Hz = 22.05 samples per cycle → 22 bytes
 *     gives 22050/22 ≈ 1002 Hz (close enough for the 5% tolerance).
 *   - DMA CH1 mode 0x59 (single transfer + auto-init + addr-up +
 *     read-mem + ch1) reloads the address/count on terminal-count
 *     so the same 22-byte buffer plays continuously.
 *   - DSP cmd 0x41 sets the SB16 output sample rate directly
 *     (more precise than the legacy 0x40 time-constant).
 *   - DSP cmd 0x48 sets the block length used by auto-init
 *     command 0x1C.
 *
 * audio_capture (DEBUG_MODE) mirrors the audio mixer's INT16 output
 * after sb16_render upsamples our 22050 Hz 8-bit unsigned source to
 * the mixer's 48 kHz INT16.  The fundamental survives the upsample.
 *
 * ours-only — the iodebug hypercall is a OS Adapter extension.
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
#define DSP_OUT_RATE      0x41   /* 2-byte arg: rate hi, rate lo */
#define DSP_BLOCK_LEN     0x48   /* 2-byte arg: count-1 lo, count-1 hi */
#define DSP_SC8_AI        0x1C   /* 8-bit auto-init DMA out — uses block_length */

#define DMA1_CH1_ADDR     0x02
#define DMA1_CH1_COUNT    0x03
#define DMA1_CH1_PAGE     0x83
#define DMA1_MODE         0x0B
#define DMA1_FLIPFLOP     0x0C
#define DMA1_MASK_SINGLE  0x0A
#define DMA_MODE_CH1_AI   0x59   /* single + autoinit + addr-up + read-mem + ch1 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define TAG "[SB16TONE] "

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

/* One sine cycle, 22 samples, 8-bit unsigned centered at 128, peak ±126. */
static const unsigned char sine22[22] = {
    128, 164, 197, 224, 244, 254, 254, 244, 224, 197, 164,
    128,  91,  58,  31,  11,   1,   1,  11,  31,  58,  91
};

static void coarse_spin(unsigned long iters)
{
    unsigned long i;
    for (i = 0; i < iters; i++) (void)in_byte(0x80);
}

int main(void)
{
    unsigned long lin;
    unsigned int  addr_lo, count_minus_1 = 21;  /* 22-byte cycle */
    unsigned char page;

    log_str(TAG); log_str("begin\n");

    if (!dsp_reset()) {
        log_tag("dsp_reset"); log_str("FAIL\n");
        halt_guest();
        return 0;
    }
    log_tag("dsp_reset"); log_str("PASS\n");

    /* Compute linear address of sine22 in the .COM image (DS = CS,
     * tiny model). */
    lin = ((unsigned long)read_ds() << 4) + (unsigned long)(unsigned int)sine22;
    addr_lo = (unsigned int)(lin & 0xFFFF);
    page    = (unsigned char)((lin >> 16) & 0xFF);
    log_tag("buf_linear"); log_hex32(lin); log_nl();

    /* Program DMA CH1 for auto-init read-from-memory. */
    _disable();
    out_byte(DMA1_MASK_SINGLE, 0x05);            /* mask ch1 */
    out_byte(DMA1_FLIPFLOP, 0x00);               /* reset flip-flop */
    out_byte(DMA1_MODE, DMA_MODE_CH1_AI);
    out_byte(DMA1_CH1_ADDR, (unsigned char)(addr_lo & 0xFF));
    out_byte(DMA1_CH1_ADDR, (unsigned char)((addr_lo >> 8) & 0xFF));
    out_byte(DMA1_CH1_PAGE, page);
    out_byte(DMA1_CH1_COUNT, (unsigned char)(count_minus_1 & 0xFF));
    out_byte(DMA1_CH1_COUNT, (unsigned char)((count_minus_1 >> 8) & 0xFF));
    out_byte(DMA1_MASK_SINGLE, 0x01);            /* unmask ch1 */
    _enable();
    log_tag("dma_programmed"); log_str("OK\n");

    /* Speaker on. */
    dsp_cmd(DSP_SPEAKER_ON);

    /* Set output sample rate = 22050 Hz (cmd 0x41, big-endian). */
    dsp_cmd(DSP_OUT_RATE);
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)((22050U >> 8) & 0xFF));
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)( 22050U       & 0xFF));

    /* Set block length = count-1 (cmd 0x48, little-endian for the
     * legacy 8-bit command set per Creative's SB16 reference). */
    dsp_cmd(DSP_BLOCK_LEN);
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)(count_minus_1 & 0xFF));
    dsp_wait_write(); out_byte(SB16_WRITE_CMD, (unsigned char)((count_minus_1 >> 8) & 0xFF));

    /* Kick off 8-bit auto-init DMA out. */
    dsp_cmd(DSP_SC8_AI);
    log_tag("dma_started"); log_str("OK\n");

    /* Spin for a while so audio_capture's BSP-timer tick collects
     * enough samples.  300k POST-port reads is well under a second
     * of real time on KVM but yields plenty of 22050 Hz mono cycles
     * (each in_byte triggers a VMEXIT, but audio_tick runs from a
     * separate BSP timer regardless of guest spin pace). */
    coarse_spin(300000UL);

    log_tag("dma_wait_done"); log_str("OK\n");

    /* Dump audio_capture ring. */
    out_word(0x8A00, 0x8AE2);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
