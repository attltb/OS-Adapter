/*
 * tools/tests/device/sb16lvl.c
 *
 * Output LEVEL reference — known tones from each sound source, one after the
 * other, so the two axes' audio taps (ours AUDIO_WAV, 86Box OSA86_AUDIO_WAV,
 * both 48 kHz s16le stereo) can be compared segment by segment.  The guest
 * cannot hear itself, so this test prints only its schedule; the verdict is
 * the host-side RMS of each segment (tools/audio-level.py).
 *
 * Segments, each ~1.5 s with ~1 s of silence before it:
 *   1 pcm31   SB16 8-bit DMA, full-scale ~1 kHz square, voice 31 · master 31
 *   2 pcm24   the same at voice 24                (guide: −14 dB vs 1)
 *   3 fm31    OPL channel 0, carrier sine TL 0 at 440 Hz, FM 31 · master 31
 *   4 fm24    the same at FM 24                   (−14 dB vs 3)
 *   5 spk     PC speaker, PIT ch2 square ~1 kHz
 *
 * Built as DOS .COM like sb16rate.c (same fixture rule).
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define SB_BASE   0x220
#define SB_RESET  (SB_BASE + 0x06)
#define SB_READ   (SB_BASE + 0x0A)
#define SB_WRITE  (SB_BASE + 0x0C)
#define SB_RSTAT  (SB_BASE + 0x0E)
#define SB_ACK16  (SB_BASE + 0x0F)
#define SB_MIXI   (SB_BASE + 0x04)
#define SB_MIXD   (SB_BASE + 0x05)
#define FM_ADDR   0x388
#define FM_DATA   0x389

#define IRQ5_VECTOR 0x0D

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs =       \
    "xor bh, bh" "shl bx, 1" "shl bx, 1" "cli" "push ds" "xor cx, cx" "mov ds, cx" \
    "mov si, [bx]" "mov di, [bx+2]" "mov [bx], ax" "mov [bx+2], cs" "pop ds" "sti" \
    parm [bl] [ax] value [di si] modify [bx cx si di];

extern void restore_ivt(unsigned char vec, unsigned long saved);
#pragma aux restore_ivt =          \
    "xor bh, bh" "shl bx, 1" "shl bx, 1" "cli" "push ds" "xor cx, cx" "mov ds, cx" \
    "mov [bx], ax" "mov [bx+2], dx" "pop ds" "sti" \
    parm [bl] [dx ax] modify [bx cx];

void __interrupt __far sb_isr(void)
{
    (void)in_byte(SB_RSTAT);
    (void)in_byte(SB_ACK16);
    out_byte(0x20, 0x20);
}

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) ; }

static int dsp_w(unsigned char v)
{
    unsigned long n = 0x10000UL;
    while (n--) if (!(in_byte(SB_WRITE) & 0x80)) { out_byte(SB_WRITE, v); return 1; }
    return 0;
}

static int dsp_reset(void)
{
    unsigned long n;
    out_byte(SB_RESET, 1);
    for (n = 0; n < 100; n++) (void)in_byte(SB_RSTAT);
    out_byte(SB_RESET, 0);
    n = 0x10000UL;
    while (n--) if (in_byte(SB_RSTAT) & 0x80) return in_byte(SB_READ) == 0xAA;
    return 0;
}

static void mix_w(unsigned char i, unsigned char v) { out_byte(SB_MIXI, i); out_byte(SB_MIXD, v); }

static void fm_w(unsigned char r, unsigned char v)
{
    int i;
    out_byte(FM_ADDR, r);
    for (i = 0; i < 6; i++) (void)in_byte(FM_ADDR);
    out_byte(FM_DATA, v);
    for (i = 0; i < 35; i++) (void)in_byte(FM_ADDR);
}

/* Levels as register bytes: 5-bit value in bits 7:3. */
#define LV(v) ((unsigned char)((v) << 3))

static void levels(unsigned char master, unsigned char voice, unsigned char fm)
{
    mix_w(0x30, LV(master)); mix_w(0x31, LV(master));
    mix_w(0x32, LV(voice));  mix_w(0x33, LV(voice));
    mix_w(0x34, LV(fm));     mix_w(0x35, LV(fm));
}

static unsigned char pool[16384];
static unsigned long buf_lin;
#define BUF_BYTES 8192u

static void pick_buf(void)
{
    unsigned long a = ((unsigned long)read_ds() << 4) + (unsigned int)pool;
    if ((a >> 16) != ((a + BUF_BYTES - 1) >> 16)) a = (a + 0xFFFFUL) & ~0xFFFFUL;
    buf_lin = a;
}

/* 22 samples per period at 22050 Hz ≈ 1002 Hz; 8192 = 372 periods + 8. */
static void fill_square(void)
{
    unsigned char __far *p = MK_FP((unsigned int)(buf_lin >> 4), (unsigned int)(buf_lin & 15));
    unsigned int i;
    for (i = 0; i < BUF_BYTES; i++) p[i] = ((i % 22) < 11) ? 0xF0 : 0x10;
}

static void dma8_auto(void)
{
    unsigned int a = (unsigned int)(buf_lin & 0xFFFF), c = BUF_BYTES - 1;
    _disable();
    out_byte(0x0A, 0x05); out_byte(0x0C, 0); out_byte(0x0B, 0x59);
    out_byte(0x02, a & 0xFF); out_byte(0x02, a >> 8); out_byte(0x83, (unsigned char)(buf_lin >> 16));
    out_byte(0x03, c & 0xFF); out_byte(0x03, c >> 8); out_byte(0x0A, 0x01);
    _enable();
}

#define TAG "[SB16LVL] "
#define SEG_TICKS 27     /* ~1.5 s */
#define GAP_TICKS 18     /* ~1 s */

static void mark(const char *name) { log_str(TAG); log_str("seg "); log_str(name); log_nl(); }

static void seg_pcm(const char *name)
{
    wait_ticks(GAP_TICKS);
    mark(name);
    dsp_reset();
    dma8_auto();
    dsp_w(0xD1);
    dsp_w(0x41); dsp_w(0x56); dsp_w(0x22);               /* 22050 */
    dsp_w(0xC6); dsp_w(0x00); dsp_w(0xFF); dsp_w(0x0F);  /* 4096-sample blocks */
    wait_ticks(SEG_TICKS);
    dsp_w(0xD0);
    dsp_w(0xDA);
    dsp_reset();
    out_byte(0x0A, 0x05);
}

static void seg_fm(const char *name)
{
    wait_ticks(GAP_TICKS);
    mark(name);
    fm_w(0xB0, 0x32);                                    /* key on, block 4, fnum 580 ≈ 440 Hz */
    wait_ticks(SEG_TICKS);
    fm_w(0xB0, 0x12);                                    /* key off */
}

int main(void)
{
    unsigned long saved;
    unsigned int  r;

    log_str(TAG); log_str("begin\n");
    if (!dsp_reset()) { log_str(TAG); log_str("reset=FAIL\n"); goto done; }
    pick_buf();
    fill_square();
    saved = install_ivt_cs(IRQ5_VECTOR, (unsigned int)sb_isr);
    out_byte(0x21, in_byte(0x21) & ~0x20);

    /* OPL2-mode voice, channel 0: modulator silent, carrier sine at full level,
     * instant attack, sustain at 0 dB, fast release.  C0h = additive. */
    for (r = 0x20; r <= 0xF5; r++) fm_w((unsigned char)r, 0);
    fm_w(0x01, 0x20);                                    /* waveform select enable */
    fm_w(0x20, 0x01); fm_w(0x23, 0x21);                  /* MULT 1, carrier EG sustain */
    fm_w(0x40, 0x3F); fm_w(0x43, 0x00);                  /* modulator TL 63 · carrier TL 0 */
    fm_w(0x60, 0xF0); fm_w(0x63, 0xF0);                  /* AR 15, DR 0 */
    fm_w(0x80, 0x0F); fm_w(0x83, 0x0F);                  /* SL 0, RR 15 */
    fm_w(0xE0, 0x00); fm_w(0xE3, 0x00);                  /* sine */
    fm_w(0xC0, 0x31);                                    /* additive · L+R (OPL3 bits, ignored in OPL2 mode) */
    fm_w(0xA0, 0x44);

    levels(31, 31, 31); seg_pcm("pcm31");
    levels(31, 24, 31); seg_pcm("pcm24");
    levels(31, 31, 31); seg_fm("fm31");
    levels(31, 31, 24); seg_fm("fm24");

    wait_ticks(GAP_TICKS);
    mark("spk");
    out_byte(0x43, 0xB6); out_byte(0x42, 0xA9); out_byte(0x42, 0x04);   /* 1193 ≈ 1000 Hz */
    out_byte(0x61, in_byte(0x61) | 0x03);
    wait_ticks(SEG_TICKS);
    out_byte(0x61, in_byte(0x61) & ~0x03);
    wait_ticks(GAP_TICKS);

    out_byte(0x21, in_byte(0x21) | 0x20);
    restore_ivt(IRQ5_VECTOR, saved);
done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
