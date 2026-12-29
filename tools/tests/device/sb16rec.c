/*
 * tools/tests/device/sb16rec.c
 *
 * SB16 RECORDING (ADC) — §audio-in.  The host plays a known tone into the
 * input the VMM captures (tools/sb16rec-run.sh: a PipeWire null sink's monitor,
 * 1 kHz sine at −6 dBFS); the guest records it through the DSP and the 8237
 * write cycle and measures what landed in memory itself:
 *
 *   1 rec8      DSP 24h  8-bit mono unsigned, single-cycle, TC 83h (8 kHz), 4000 samples
 *   2 rec16     DSP B8h 16-bit mono signed,   single-cycle, 42h 22050 Hz, 4096 samples (ch5)
 *   3 auto8     DSP CEh  8-bit mono unsigned, auto-init, 22050 Hz, 2048-sample blocks, ~2 s
 *   3b auto16s  DSP BEh 16-bit stereo signed, auto-init, 22050 Hz, 1024-frame blocks (ch5)
 *   5 line16s   Line In only (3Dh=10h · 3Eh=08h), 16-bit stereo — tone in L and R
 *   6 both16    Mic In + Line In on one host device — sum peaks above one tone (both reach the ADC)
 *   4 micoff    rec8 with the mic input switches (3Dh/3Eh bit 0) off → silence
 *
 * Each case logs: irq (block-end interrupt status bits seen in 82h) · ticks (BIOS 55 ms) · min/max/mean
 * · hz (zero crossings after the lead, with hysteresis) · lead_ms (first
 * non-silent sample).  play8 = the same auto-init transfer as playback, for
 * the block count on the same clock.  Expected with the
 * tone: hz ≈ 1000, 8-bit peak ≈ ±64 around 128, 16-bit peak ≈ ±16384;
 * micoff: max − min ≤ 1.  Mixer: mic 3Ah = 31 (0 dB), input gain ×1.
 *
 * Built as DOS .COM like sb16lvl.c (same fixture rule).
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"
#include "vga_rep.h"     /* dos_creat / dos_write — the recordings go to C: for a host-side look */

#define SB_BASE   0x220
#define SB_RESET  (SB_BASE + 0x06)
#define SB_READ   (SB_BASE + 0x0A)
#define SB_WRITE  (SB_BASE + 0x0C)
#define SB_RSTAT  (SB_BASE + 0x0E)
#define SB_ACK16  (SB_BASE + 0x0F)
#define SB_MIXI   (SB_BASE + 0x04)
#define SB_MIXD   (SB_BASE + 0x05)

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* Block ends are counted by polling the card's interrupt status (mixer 82h) with
 * IRQ 5 masked at the PIC: an ISR that touches a global needs a DGROUP
 * relocation a .COM cannot carry (wlink W1019).  The status latches whether or
 * not the line reaches the CPU. */
static unsigned int g_irq;

static void poll_irq(void)
{
    unsigned char st;
    out_byte(SB_MIXI, 0x82);
    st = in_byte(SB_MIXD);
    if (st & 1) { (void)in_byte(SB_RSTAT); g_irq++; }
    if (st & 2) { (void)in_byte(SB_ACK16); g_irq++; }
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

/* 8192 bytes that neither cross a 64 KB page (8-bit channel) nor a 128 KB one
 * (16-bit channel); word aligned. */
static unsigned char pool[16400];
static unsigned long buf_lin;
#define BUF_BYTES 8192u

static void pick_buf(void)
{
    unsigned long a = ((unsigned long)read_ds() << 4) + (unsigned int)pool;
    a = (a + 1) & ~1UL;
    if ((a >> 17) != ((a + BUF_BYTES - 1) >> 17) || (a >> 16) != ((a + BUF_BYTES - 1) >> 16))
        a = (a + 0xFFFFUL) & ~0xFFFFUL;
    buf_lin = a;
}

static unsigned char __far *buf8(void)
{
    return MK_FP((unsigned int)(buf_lin >> 4), (unsigned int)(buf_lin & 15));
}

static void fill(unsigned char v)
{
    unsigned char __far *p = buf8();
    unsigned int i;
    for (i = 0; i < BUF_BYTES; i++) p[i] = v;
}

/* 8237 ch1, device → memory (write transfer): mode 45h single / 55h auto-init. */
static void dma8(unsigned int bytes, unsigned char mode)
{
    unsigned int a = (unsigned int)(buf_lin & 0xFFFF), c = bytes - 1;
    _disable();
    out_byte(0x0A, 0x05); out_byte(0x0C, 0); out_byte(0x0B, mode);
    out_byte(0x02, a & 0xFF); out_byte(0x02, a >> 8); out_byte(0x83, (unsigned char)(buf_lin >> 16));
    out_byte(0x03, c & 0xFF); out_byte(0x03, c >> 8); out_byte(0x0A, 0x01);
    _enable();
}

/* 8237 ch5, device → memory: word address and count. */
static void dma16(unsigned int words, unsigned char mode)
{
    unsigned int a = (unsigned int)((buf_lin >> 1) & 0xFFFF), c = words - 1;
    _disable();
    out_byte(0xD4, 0x05); out_byte(0xD8, 0); out_byte(0xD6, mode);
    out_byte(0xC4, a & 0xFF); out_byte(0xC4, a >> 8); out_byte(0x8B, (unsigned char)((buf_lin >> 16) & 0xFE));
    out_byte(0xC6, c & 0xFF); out_byte(0xC6, c >> 8); out_byte(0xD4, 0x01);
    _enable();
}

#define TAG "[SB16REC] "

static void kv(const char *k, unsigned int v) { log_str(" "); log_str(k); log_str("="); log_dec(v); }

/* Signed analysis on 16-bit values (8-bit samples are centred first). */
static void analyse(const char *name, unsigned int n, int wide, unsigned int rate,
                    unsigned int irq, unsigned long dt)
{
    unsigned char __far *p8 = buf8();
    int __far *p16 = (int __far *)p8;
    long sum = 0;
    int mn = 32767, mx = -32767, mean, hyst, s, state = 0;
    unsigned int i, cross = 0, lead = n;
    unsigned long hz;

    for (i = 0; i < n; i++) {
        s = wide ? p16[i] : (int)p8[i];
        sum += s;
        if (s < mn) mn = s;
        if (s > mx) mx = s;
    }
    mean = (int)(sum / (long)n);
    hyst = wide ? 2048 : 8;
    /* lead = the first sample that is not silence: how long the jack took to
     * reach the recording (the host opens its input device on the first pull). */
    for (i = 0; i < n; i++) {
        s = (wide ? p16[i] : (int)p8[i]) - mean;
        if (s > hyst || s < -hyst) { lead = i; break; }
    }
    for (i = lead; i < n; i++) {
        s = (wide ? p16[i] : (int)p8[i]) - mean;
        if (state <= 0 && s > hyst)       { if (state < 0) cross++; state = 1; }
        else if (state >= 0 && s < -hyst) { if (state > 0) cross++; state = -1; }
    }
    hz = (lead < n) ? (unsigned long)cross * rate / (2UL * (n - lead)) : 0;

    log_str(TAG); log_str(name);
    kv("irq", irq); kv("ticks", (unsigned int)dt);
    log_str(" min="); if (mn < 0) { log_str("-"); log_dec((unsigned int)-mn); } else log_dec((unsigned int)mn);
    log_str(" max="); if (mx < 0) { log_str("-"); log_dec((unsigned int)-mx); } else log_dec((unsigned int)mx);
    log_str(" mean="); if (mean < 0) { log_str("-"); log_dec((unsigned int)-mean); } else log_dec((unsigned int)mean);
    kv("hz", (unsigned int)hz);
    kv("lead_ms", lead < n ? (unsigned int)((unsigned long)lead * 1000UL / rate) : 0xFFFF);
    log_nl();
}

/* The raw buffer as C:\<name> (8192 bytes) — tools/read-guest-report.sh pulls it out. */
static void save(const char __near *path)
{
    unsigned int off = (unsigned int)(buf_lin - ((unsigned long)read_ds() << 4));
    report_to_file(path, (const char __near *)off, BUF_BYTES);
}

static unsigned long wait_irq(unsigned int want, unsigned int limit_ticks)
{
    unsigned long t0 = ticks();
    while (g_irq < want && ticks() - t0 < limit_ticks) poll_irq();
    return ticks() - t0;
}

static void mic_on(int on)
{
    mix_w(0x3A, 0xF8);                       /* mic 31 = 0 dB */
    mix_w(0x3D, on ? 0x01 : 0x00);           /* input L: mic only */
    mix_w(0x3E, on ? 0x01 : 0x00);           /* input R: mic only */
    mix_w(0x3F, 0x00); mix_w(0x40, 0x00);    /* input gain ×1 */
}

static void rec8_single(const char *name)
{
    unsigned long dt;
    unsigned int n = 4000;
    dsp_reset();
    fill(0x55);
    dma8(n, 0x45);
    g_irq = 0;
    dsp_w(0x40); dsp_w(0x83);                          /* TC 131 → 8000 Hz */
    dsp_w(0x24); dsp_w((n - 1) & 0xFF); dsp_w((n - 1) >> 8);
    dt = wait_irq(1, 36);
    analyse(name, n, 0, 8000, g_irq, dt);
    if (name[0] == 'r') save("C:\\REC8.RAW");
}

int main(void)
{
    unsigned long dt;

    log_str(TAG); log_str("begin\n");
    if (!dsp_reset()) { log_str(TAG); log_str("reset=FAIL\n"); goto done; }
    pick_buf();
    out_byte(0x21, in_byte(0x21) | 0x20);              /* IRQ 5 masked — see poll_irq */
    mix_w(0x80, 0x02); mix_w(0x81, 0x22);              /* IRQ 5 · DMA 1 + HDMA 5 */
    mic_on(1);
    wait_ticks(9);                                     /* let the host jack settle */

    /* 1 — 8-bit single-cycle */
    rec8_single("rec8");

    /* 2 — 16-bit signed mono single-cycle, ch5 */
    dsp_reset();
    fill(0x55);
    dma16(4096, 0x45);
    g_irq = 0;
    dsp_w(0x42); dsp_w(0x56); dsp_w(0x22);             /* 22050 */
    dsp_w(0xB8); dsp_w(0x10); dsp_w(0xFF); dsp_w(0x0F); /* 16-bit input single · signed mono · 4096 */
    dt = wait_irq(1, 36);
    analyse("rec16", 4096, 1, 22050, g_irq, dt);
    save("C:\\REC16.RAW");

    /* 3a — reference: the same transfer as PLAYBACK (8237 read, DSP C6h), so the
     * block count below is compared with the DAC's on the same clock. */
    dsp_reset();
    fill(0x80);
    dma8(4096, 0x59);
    g_irq = 0;
    dsp_w(0x41); dsp_w(0x56); dsp_w(0x22);
    dsp_w(0xC6); dsp_w(0x00); dsp_w(0xFF); dsp_w(0x07);
    { unsigned long t0 = ticks(); while (ticks() - t0 < 36) poll_irq(); }
    dt = g_irq;
    dsp_w(0xD0); dsp_w(0xDA);
    dsp_reset();
    out_byte(0x0A, 0x05);
    log_str(TAG); log_str("play8"); kv("irq_per_36ticks", (unsigned int)dt); log_nl();

    /* 3 — 8-bit auto-init, 2048-sample blocks over a 4096-byte ring, ~2 s */
    dsp_reset();
    fill(0x55);
    dma8(4096, 0x55);
    g_irq = 0;
    dsp_w(0x42); dsp_w(0x56); dsp_w(0x22);             /* 22050 */
    dsp_w(0xCE); dsp_w(0x00); dsp_w(0xFF); dsp_w(0x07); /* 8-bit input auto · unsigned mono · 2048 */
    { unsigned long t0 = ticks(); while (ticks() - t0 < 36) poll_irq(); }
    dt = g_irq;
    dsp_w(0xD0); dsp_w(0xDA);
    dsp_reset();
    out_byte(0x0A, 0x05);
    log_str(TAG); log_str("auto8"); kv("irq_per_36ticks", (unsigned int)dt);
    log_str(" (expect ~"); log_dec((unsigned int)(22050UL * 36UL * 55UL / 1000UL / 2048UL)); log_str(")");
    log_nl();
    analyse("auto8-ring", 4096, 0, 22050, (unsigned int)dt, 36);

    /* 3b — 16-bit signed STEREO auto-init over ch5 (the Win9x wave-in shape),
     * 1024-frame blocks over a 4096-word ring, ~1 s.  L and R both carry the mic. */
    dsp_reset();
    fill(0x55);
    dma16(4096, 0x55);
    g_irq = 0;
    dsp_w(0x42); dsp_w(0x56); dsp_w(0x22);             /* 22050 */
    dsp_w(0xBE); dsp_w(0x30); dsp_w(0xFF); dsp_w(0x07); /* 16-bit input auto · signed stereo · 2048 samples */
    { unsigned long t0 = ticks(); while (ticks() - t0 < 18) poll_irq(); }
    dt = g_irq;
    dsp_w(0xD5); dsp_w(0xD9);
    dsp_reset();
    out_byte(0xD4, 0x05);
    log_str(TAG); log_str("auto16s"); kv("irq_per_18ticks", (unsigned int)dt);
    log_str(" (expect ~"); log_dec((unsigned int)(22050UL * 18UL * 55UL / 1000UL / 1024UL)); log_str(")");
    log_nl();
    analyse("auto16s-ring", 4096, 1, 44100, (unsigned int)dt, 18);   /* interleaved L,R: 2 × rate */
    save("C:\\AUTO16S.RAW");
    {
        int __far *w = (int __far *)buf8();
        unsigned int i, diff = 0;
        for (i = 0; i < 4096; i += 2) if (w[i] - w[i + 1] > 4 || w[i + 1] - w[i] > 4) diff++;   /* the host feed rounds L and R apart by 1-2 LSB */
        log_str(TAG); log_str("auto16s"); kv("lr_differ", diff); log_nl();
    }

    /* 5 — Line In only (mic switches off, line switches on, line 31 = 0 dB): the tone
     * in both channels, 16-bit stereo single-cycle, 2048 frames. */
    mix_w(0x3D, 0x10); mix_w(0x3E, 0x08);              /* L ADC ← Line.L · R ADC ← Line.R */
    mix_w(0x38, 0xF8); mix_w(0x39, 0xF8);
    dsp_reset();
    fill(0x55);
    dma16(4096, 0x45);
    g_irq = 0;
    dsp_w(0x42); dsp_w(0x56); dsp_w(0x22);
    dsp_w(0xB8); dsp_w(0x30); dsp_w(0xFF); dsp_w(0x0F); /* 16-bit input single · signed stereo · 4096 samples */
    dt = wait_irq(1, 36);
    analyse("line16s", 4096, 1, 44100, g_irq, dt);
    save("C:\\LINE16S.RAW");
    {
        int __far *w = (int __far *)buf8();
        unsigned int i, diff = 0;
        for (i = 0; i < 4096; i += 2) if (w[i] - w[i + 1] > 4 || w[i + 1] - w[i] > 4) diff++;   /* the host feed rounds L and R apart by 1-2 LSB */
        log_str(TAG); log_str("line16s"); kv("lr_differ", diff); log_nl();
    }

    /* 6 — Mic In + Line In on the same host device (the test plugs both into one
     * source): both must reach the ADC, so the sum peaks above one tone (16314).
     * Not twice it: each jack's device opens when its switch turns on, and the two
     * rings keep their own 30-90 ms cushion, so the jacks are not sample-aligned
     * (measured 25886 — two paths a few ms apart).  16-bit mono single-cycle. */
    mix_w(0x3D, 0x11); mix_w(0x3E, 0x09);
    dsp_reset();
    fill(0x55);
    dma16(4096, 0x45);
    g_irq = 0;
    dsp_w(0x42); dsp_w(0x56); dsp_w(0x22);
    dsp_w(0xB8); dsp_w(0x10); dsp_w(0xFF); dsp_w(0x0F);
    dt = wait_irq(1, 36);
    analyse("both16", 4096, 1, 22050, g_irq, dt);
    save("C:\\BOTH16.RAW");
    mix_w(0x3D, 0x01); mix_w(0x3E, 0x01);

    /* 4 — mic switches off: silence */
    mic_on(0);
    rec8_single("micoff");
    mic_on(1);

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
