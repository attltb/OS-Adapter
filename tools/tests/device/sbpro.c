/*
 * tools/tests/device/sbpro.c
 *
 * Sound Blaster Pro 2 — the things only the Pro has, and the same probe on an SB16
 * to show the two cards differ (docs/device/DESIGN-DEVICE-OPTIONS.md §1.1).
 *
 * Register half (printed, diffed between the axes):
 *   the card's base (0x220 / 0x240) · IRQ actually raised by F2h · DSP version ·
 *   status port bytes · mixer read-back and register chaining · mixer index read ·
 *   port aliases · DSP commands that only 4.xx has.
 *
 * Sound half (host side, tools/audio-level.py + spectrum of the 48 kHz taps):
 *   1 st_nofilt   stereo through mixer 0Eh bit 1, filter off, by the guide's recipe
 *                 (one silent byte, then the block): first byte of each pair = 988 Hz,
 *                 second = 1976 Hz.  Time constant 233 ≈ 43478 samples/s = 21739 frames/s.
 *   2 st_filt     the same with the output filter on (the mixer's power-on state)
 *   2b st_odd · st_1k · st_257 · st_129 · st_65
 *                 stereo, filter off, single-cycle 91h re-armed from each block's IRQ with an ODD
 *                 byte count (4001 · 1001 · 257 · 129 · 65; Second Reality: 65001).  The byte stream
 *                 runs on across the blocks, so each channel must keep its one tone throughout.
 *   3 mono        0Eh bit 1 clear, 22 kHz 1 kHz square, filter off
 *   4 vol         mono at voice 3/7 (−16 dB) left, 7/7 right
 *   — D3h         speaker off, mono running: must stay silent (a gap, not a segment)
 *   5 fm          OPL channel 0, 440 Hz
 *
 * Built as DOS .COM like sb16lvl.c (same fixture rule).
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

static unsigned int g_base;
#define SB_RESET  (g_base + 0x06)
#define SB_READ   (g_base + 0x0A)
#define SB_WRITE  (g_base + 0x0C)
#define SB_RSTAT  (g_base + 0x0E)
#define SB_MIXI   (g_base + 0x04)
#define SB_MIXD   (g_base + 0x05)
#define FM_ADDR   0x388
#define FM_DATA   0x389

#define TAG "[SBPRO] "

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs =       \
    "xor bh, bh" "shl bx, 1" "shl bx, 1" "cli" "push ds" "xor cx, cx" "mov ds, cx" \
    "mov si, [bx]" "mov di, [bx+2]" "mov [bx], ax" "mov [bx+2], cs" "pop ds" "sti" \
    parm [bl] [ax] value [di si] modify [bx cx si di];

/* DS = 0 inside an __interrupt in our .COMs (feedback_watcom_isr_in_com): the ISRs keep
 * their state in the BDA's intra-application area. */
#define BDA_W(off) (*(volatile unsigned int __far *)MK_FP(0x0040, (off)))
#define BDA_BASE 0x00F0
#define BDA_IRQ5 0x00F8
#define BDA_IRQ7 0x00FA
#define g_irq5 BDA_W(BDA_IRQ5)
#define g_irq7 BDA_W(BDA_IRQ7)

void __interrupt __far isr5(void) { (void)in_byte(BDA_W(BDA_BASE) + 0x0E); BDA_W(BDA_IRQ5)++; out_byte(0x20, 0x20); }
void __interrupt __far isr7(void) { (void)in_byte(BDA_W(BDA_BASE) + 0x0E); BDA_W(BDA_IRQ7)++; out_byte(0x20, 0x20); }

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) ; }

static int dsp_w(unsigned char v)
{
    unsigned long n = 0x10000UL;
    while (n--) if (!(in_byte(SB_WRITE) & 0x80)) { out_byte(SB_WRITE, v); return 1; }
    return 0;
}

static int dsp_r(void)
{
    unsigned long n = 0x4000UL;
    while (n--) if (in_byte(SB_RSTAT) & 0x80) return in_byte(SB_READ);
    return -1;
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
static unsigned char mix_r(unsigned char i) { out_byte(SB_MIXI, i); return in_byte(SB_MIXD); }

static void fm_w(unsigned char r, unsigned char v)
{
    unsigned int i;
    out_byte(FM_ADDR, r); for (i = 0; i < 6; i++)  (void)in_byte(FM_ADDR);
    out_byte(FM_DATA, v); for (i = 0; i < 35; i++) (void)in_byte(FM_ADDR);
}

static void kv(const char *k, unsigned int v)
{
    log_str(TAG); log_str(k); log_str("="); log_hex16(v); log_nl();
}

#define BUF_BYTES 8184u          /* 186 pairs of periods: 44 bytes = 1 period of the low tone */
static unsigned char g_raw[BUF_BYTES * 2 + 16];
static unsigned long buf_lin;

static void pick_buf(void)
{
    unsigned long lin = ((unsigned long)FP_SEG((void __far *)g_raw) << 4) + FP_OFF((void __far *)g_raw);
    if ((lin & 0xFFFFUL) + BUF_BYTES > 0x10000UL)
        lin = (lin + 0xFFFFUL) & ~0xFFFFUL;
    buf_lin = lin;
}

static unsigned char __far *buf_ptr(void)
{
    return MK_FP((unsigned int)(buf_lin >> 4), (unsigned int)(buf_lin & 15));
}

/* Pair i: first byte = 22-frame square (988 Hz at 21739 frames/s), second = 11-frame. */
static void fill_stereo(void)
{
    unsigned char __far *p = buf_ptr();
    unsigned int i;
    for (i = 0; i < BUF_BYTES; i += 2) {
        unsigned int f = i / 2;
        p[i]     = ((f % 22) < 11) ? 0xF0 : 0x10;
        p[i + 1] = ((f % 11) < 6)  ? 0xF0 : 0x10;
    }
}

static void fill_mono(void)
{
    unsigned char __far *p = buf_ptr();
    unsigned int i;
    for (i = 0; i < BUF_BYTES; i++) p[i] = ((i % 22) < 11) ? 0xF0 : 0x10;
}

static void dma8(unsigned long lin, unsigned int bytes, unsigned char mode)
{
    unsigned int a = (unsigned int)(lin & 0xFFFF), c = bytes - 1;
    _disable();
    out_byte(0x0A, 0x05); out_byte(0x0C, 0); out_byte(0x0B, mode);
    out_byte(0x02, a & 0xFF); out_byte(0x02, a >> 8); out_byte(0x83, (unsigned char)(lin >> 16));
    out_byte(0x03, c & 0xFF); out_byte(0x03, c >> 8); out_byte(0x0A, 0x01);
    _enable();
}

#define SEG_TICKS 27     /* ~1.5 s */
#define GAP_TICKS 18     /* ~1 s */

static void mark(const char *name) { log_str(TAG); log_str("seg "); log_str(name); log_nl(); }

static void stop(void)
{
    dsp_w(0xD0);
    dsp_w(0xDA);
    dsp_reset();
    out_byte(0x0A, 0x05);
}

static void start_auto(unsigned char tc)
{
    dsp_w(0x40); dsp_w(tc);
    dsp_w(0x48); dsp_w(0xFF); dsp_w(0x0F);               /* 4096-sample blocks */
    dsp_w(0x1C);
}

/* The guide's stereo recipe: switch, then one silent byte through a single-cycle block. */
static void seg_stereo(const char *name, unsigned char filter_bit)
{
    static unsigned char silent[2];
    unsigned long lin;
    unsigned int n;
    wait_ticks(GAP_TICKS);
    mark(name);
    dsp_reset();
    dsp_w(0xD1);
    mix_w(0x0E, (unsigned char)(0x02 | filter_bit));
    silent[0] = 0x80;
    lin = ((unsigned long)FP_SEG((void __far *)silent) << 4) + FP_OFF((void __far *)silent);
    n = g_irq5 + g_irq7;
    dma8(lin, 1, 0x49);
    dsp_w(0x14); dsp_w(0); dsp_w(0);
    { unsigned long g = 0x40000UL; while (g-- && g_irq5 + g_irq7 == n) ; }
    if (g_irq5 + g_irq7 == n) { log_str(TAG); log_str("silent byte: no IRQ\n"); }
    fill_stereo();
    dma8(buf_lin, BUF_BYTES, 0x59);
    start_auto(233);
    wait_ticks(SEG_TICKS);
    stop();
    mix_w(0x0E, 0x20);                                    /* back to mono, filter off */
}

/* Single-cycle high-speed blocks over an auto-init 8237 channel, as STMIK does.  Each block is
 * re-armed from its own IRQ: the wait is in timer ticks, because a loop count is over in
 * microseconds under a JIT and re-arms mid-block. */
static void seg_odd(const char *name, unsigned int len)
{
    unsigned long t0;
    unsigned int blocks = 0, late = 0;
    wait_ticks(GAP_TICKS);
    mark(name);
    dsp_reset();
    dsp_w(0xD1);
    mix_w(0x0E, 0x22);
    fill_stereo();
    dma8(buf_lin, BUF_BYTES, 0x59);
    dsp_w(0x40); dsp_w(233);
    t0 = ticks();
    while (ticks() - t0 < SEG_TICKS) {
        unsigned int n = g_irq5 + g_irq7;
        unsigned long w0;
        dsp_w(0x48); dsp_w((unsigned char)len); dsp_w((unsigned char)(len >> 8));
        dsp_w(0x91);
        w0 = ticks();
        while (g_irq5 + g_irq7 == n && ticks() - w0 < 3) ;
        if (g_irq5 + g_irq7 == n) late++;
        blocks++;
    }
    kv("blocks", blocks); kv("no_irq", late);
    dsp_reset();
    out_byte(0x0A, 0x05);
    mix_w(0x0E, 0x20);
}

static void seg_mono(const char *name, unsigned char voice)
{
    wait_ticks(GAP_TICKS);
    mark(name);
    dsp_reset();
    dsp_w(0xD1);
    mix_w(0x0E, 0x20);
    mix_w(0x04, voice);
    fill_mono();
    dma8(buf_lin, BUF_BYTES, 0x59);
    start_auto(211);                                      /* 256 − 1e6/22222 */
    wait_ticks(SEG_TICKS);
    stop();
    mix_w(0x04, 0xEE);
}

int main(void)
{
    unsigned int r;
    int v;

    log_str(TAG); log_str("begin\n");
    g_base = 0x220;
    if (!dsp_reset()) { g_base = 0x240; if (!dsp_reset()) { log_str(TAG); log_str("no card\n"); goto done; } }
    kv("base", g_base);

    BDA_W(BDA_BASE) = g_base; g_irq5 = 0; g_irq7 = 0;
    (void)install_ivt_cs(0x0D, (unsigned int)isr5);
    (void)install_ivt_cs(0x0F, (unsigned int)isr7);
    out_byte(0x21, in_byte(0x21) & ~0xA0);
    pick_buf();

    dsp_w(0xE1); v = dsp_r(); kv("ver_major", (unsigned int)v); v = dsp_r(); kv("ver_minor", (unsigned int)v);
    kv("wstat_idle", in_byte(SB_WRITE));
    kv("rstat_idle", in_byte(SB_RSTAT));

    dsp_w(0xF2);
    wait_ticks(1);
    kv("irq5", g_irq5); kv("irq7", g_irq7);

    /* Mixer: power-on, reset, chaining, the index register, what is not there. */
    kv("mix_22", mix_r(0x22));
    mix_w(0x00, 0);
    kv("mix_04_reset", mix_r(0x04)); kv("mix_0E_reset", mix_r(0x0E));
    mix_w(0x22, 0x99); kv("mix_22_w99", mix_r(0x22)); kv("mix_02_chain", mix_r(0x02));
    mix_w(0x02, 0x0A); kv("mix_22_chain", mix_r(0x22));
    mix_w(0x32, 0x77); kv("mix_22_from32", mix_r(0x22));
    mix_w(0x22, 0xEE);
    out_byte(SB_MIXI, 0x26); kv("mix_index_rd", in_byte(SB_MIXI));
    kv("mix_30_read", mix_r(0x30)); kv("mix_80_read", mix_r(0x80)); kv("mix_82_read", mix_r(0x82));
    kv("mix_81_read", mix_r(0x81)); kv("mix_84_read", mix_r(0x84));
    mix_w(0x0E, 0x22); kv("mix_0E_w22", mix_r(0x0E)); mix_w(0x0E, 0x00);

    /* Aliases: base+D writes the DSP, base+7 resets, base+F reads status. */
    kv("rstat_alias_F", in_byte(g_base + 0x0F));
    out_byte(g_base + 0x0D, 0xE0); out_byte(g_base + 0x0D, 0x55);
    { unsigned long g = 0x4000UL; while (g-- && !(in_byte(SB_RSTAT) & 0x80)) ; }
    kv("e0_via_D", in_byte(SB_READ));

    /* Commands that only 4.xx has. */
    dsp_w(0xE3); kv("e3_answers", (unsigned int)dsp_r());
    while (in_byte(SB_RSTAT) & 0x80) (void)in_byte(SB_READ);
    dsp_w(0xF9); dsp_w(0x13); kv("f9_answers", (unsigned int)dsp_r());
    dsp_w(0x41); dsp_w(0x56); dsp_w(0x22);
    dsp_reset();

    /* Sound.  Levels at 0 dB so the segments compare between the axes. */
    mix_w(0x00, 0);
    mix_w(0x0E, 0x20);
    seg_stereo("st_nofilt", 0x20);
    seg_stereo("st_filt", 0x00);
    seg_odd("st_odd", 4000);
    seg_odd("st_1k", 1000);
    seg_odd("st_257", 256);
    seg_odd("st_129", 128);
    seg_odd("st_65", 64);
    seg_mono("mono", 0xEE);
    seg_mono("vol", 0x6E);

    /* Speaker off: the transfer runs and its IRQs come, the DAC says nothing. */
    wait_ticks(GAP_TICKS);
    dsp_reset();
    mix_w(0x0E, 0x20);
    fill_mono();
    dma8(buf_lin, BUF_BYTES, 0x59);
    r = g_irq5 + g_irq7;
    start_auto(211);
    dsp_w(0xD3);
    wait_ticks(SEG_TICKS);
    kv("spkoff_irqs_nonzero", (g_irq5 + g_irq7) != r);
    stop();

    wait_ticks(GAP_TICKS);
    mark("fm");
    for (r = 0x20; r <= 0xF5; r++) fm_w((unsigned char)r, 0);
    fm_w(0x01, 0x20); fm_w(0x20, 0x01); fm_w(0x23, 0x21);
    fm_w(0x40, 0x3F); fm_w(0x43, 0x00);
    fm_w(0x60, 0xF0); fm_w(0x63, 0xF0);
    fm_w(0x80, 0x0F); fm_w(0x83, 0x0F);
    fm_w(0xE0, 0x00); fm_w(0xE3, 0x00);
    fm_w(0xC0, 0x31);
    fm_w(0xA0, 0x44);
    fm_w(0xB0, 0x32);
    wait_ticks(SEG_TICKS);
    fm_w(0xB0, 0x12);
    wait_ticks(GAP_TICKS);

done:
    out_byte(0x21, in_byte(0x21) | 0xA0);
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
