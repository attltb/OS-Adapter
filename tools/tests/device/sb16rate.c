/*
 * tools/tests/device/sb16rate.c
 *
 * SB16 playback RATE matrix + reset-during-DMA (docs/device/CONFORMANCE-SB16.md
 * «게스트 시험 후보»).  Built as DOS .COM like sb16test.c (same fixture rule).
 *
 * Phase R — for each (rate × 8/16-bit × mono/stereo) an auto-init Cx/Bx stream
 * (and two 40h/48h/1Ch time-constant streams) is played until about one
 * second of blocks has gone by; the block IRQs are timed against the BIOS tick
 * (0040:006C, 18.2 Hz).  PASS = measured/expected within ±12 %.  This is the
 * check that a stream running at half speed (2026-10-30: 44.1 kHz stereo,
 * PCM_BUF_SIZE) fails at once — the device's own IRQ timing carries the rate.
 *
 * Phase X — DSP reset while an auto-init stream runs: no IRQ may follow the
 * reset and mixer 82h b1-0 must read 0 (Creative guide: reset ends the transfer;
 * 86Box sb_dsp_reset clears sb_irq8/16 and lowers the line).
 *
 * Rows print as  [SB16RATE] <name>=... PASS|FAIL  for the 3-way diff.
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

#define IRQ5_VECTOR 0x0D

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* IVT install with CS (wlink `system com` drops the segment relocation on a
 * function-pointer literal — see sb16test.c). */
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

/* ISR state lives at a fixed far address (DS is not ours inside the ISR). */
#define CNT_SEG 0x0040u
#define CNT_OFF 0x00F8u

void __interrupt __far sb_isr(void)
{
    unsigned int __far *c = MK_FP(CNT_SEG, CNT_OFF);
    (void)in_byte(SB_RSTAT);
    (void)in_byte(SB_ACK16);
    out_byte(0x20, 0x20);
    (*c)++;
}

static unsigned int irqs(void) { return *(unsigned int __far *)MK_FP(CNT_SEG, CNT_OFF); }
static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }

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

static unsigned char mix_r(unsigned char i) { out_byte(SB_MIXI, i); return in_byte(SB_MIXD); }

/* 16 KB: an 8 KB window inside it never crosses a 64 KB (or 128 KB) line. */
static unsigned char pool[16384];
static unsigned long buf_lin;
#define BUF_BYTES 8192u

static void pick_buf(void)
{
    unsigned long a = ((unsigned long)read_ds() << 4) + (unsigned int)pool;
    a = (a + 1) & ~1UL;                                   /* word aligned for ch5 */
    if ((a >> 16) != ((a + BUF_BYTES - 1) >> 16)) a = (a + 0xFFFFUL) & ~0xFFFFUL;
    buf_lin = a;
}

/* Fill with silence for the width (8-bit unsigned 80h · 16-bit signed 0). */
static void fill(int bits)
{
    unsigned char __far *p = MK_FP((unsigned int)(buf_lin >> 4), (unsigned int)(buf_lin & 15));
    unsigned int i;
    for (i = 0; i < BUF_BYTES; i++) p[i] = (bits == 8) ? 0x80 : 0x00;
}

/* 8237 auto-init read for the whole buffer: ch1 (8-bit) or ch5 (16-bit). */
static void dma_auto(int bits)
{
    _disable();
    if (bits == 8) {
        unsigned int a = (unsigned int)(buf_lin & 0xFFFF), c = BUF_BYTES - 1;
        out_byte(0x0A, 0x05); out_byte(0x0C, 0); out_byte(0x0B, 0x59);
        out_byte(0x02, a & 0xFF); out_byte(0x02, a >> 8); out_byte(0x83, (unsigned char)(buf_lin >> 16));
        out_byte(0x03, c & 0xFF); out_byte(0x03, c >> 8); out_byte(0x0A, 0x01);
    } else {
        unsigned int a = (unsigned int)((buf_lin >> 1) & 0xFFFF), c = BUF_BYTES / 2 - 1;
        out_byte(0xD4, 0x05); out_byte(0xD8, 0); out_byte(0xD6, 0x59);
        out_byte(0xC4, a & 0xFF); out_byte(0xC4, a >> 8); out_byte(0x8B, (unsigned char)((buf_lin >> 16) & 0xFE));
        out_byte(0xC6, c & 0xFF); out_byte(0xC6, c >> 8); out_byte(0xD4, 0x01);
    }
    _enable();
}

#define TAG "[SB16RATE] "

/* Stream until ~1 s of blocks went by; frames = sample frames per block. */
static void measure(const char *name, unsigned int rate, unsigned long frames)
{
    unsigned long block_us = frames * 1000000UL / rate;
    unsigned int  k = (unsigned int)(1000000UL / block_us) + 1, i0;
    unsigned long t0, t1, exp_ms, got_ms, pct, limit;
    int timed_out;

    if (k < 4) k = 4;
    /* Every wait is bounded by the BIOS tick, not by a spin count: a spin budget is
     * a time that depends on the CPU's speed (2026-12-22 — on the HV engine 64 M spins
     * ran out in ~0.7 s, before the 1-1.5 s of blocks, and every row read 714 ms). */
    limit = (unsigned long)k * block_us / 1000UL * 3UL * 182UL / 10000UL + 18UL;   /* 3x the stream + 1 s */
    i0 = irqs();
    t0 = ticks();
    while (irqs() == i0 && ticks() - t0 < 36) ;          /* sync on the first block end (2 s) */
    t0 = ticks();
    while (ticks() == t0) ;                              /* … and on a tick edge */
    t0 = ticks(); i0 = irqs();
    while ((unsigned int)(irqs() - i0) < k && ticks() - t0 < limit) ;
    t1 = ticks();
    timed_out = (unsigned int)(irqs() - i0) < k;

    exp_ms = (unsigned long)k * block_us / 1000UL;
    got_ms = (t1 - t0) * 10000UL / 182UL;
    pct = exp_ms ? got_ms * 100UL / exp_ms : 0;
    log_str(TAG); log_str(name); log_char('=');
    log_str("blocks="); log_dec((unsigned int)(irqs() - i0));
    log_str(" exp_ms="); log_dec((unsigned int)exp_ms);
    log_str(" got_ms="); log_dec((unsigned int)got_ms);
    log_str(" pct="); log_dec((unsigned int)pct); log_char(' ');
    log_pass(!timed_out && pct >= 88 && pct <= 112); log_nl();
}

/* Cx/Bx auto-init: block = half the buffer. */
static void run_gen(const char *name, unsigned int rate, int bits, int stereo)
{
    unsigned int units = (bits == 8) ? BUF_BYTES / 2 : BUF_BYTES / 4;   /* bytes or words */
    fill(bits);
    dsp_reset();
    dma_auto(bits);
    dsp_w(0xD1);
    dsp_w(0x41); dsp_w((unsigned char)(rate >> 8)); dsp_w((unsigned char)rate);
    dsp_w(bits == 8 ? 0xC6 : 0xB6);
    dsp_w((unsigned char)((stereo ? 0x20 : 0) | (bits == 16 ? 0x10 : 0)));
    dsp_w((unsigned char)((units - 1) & 0xFF)); dsp_w((unsigned char)((units - 1) >> 8));
    measure(name, rate, stereo ? units / 2 : units);
    dsp_w(bits == 8 ? 0xDA : 0xD9);
    dsp_reset();
}

/* SB 2.0 path: 40h time constant + 48h block + 1Ch auto-init, mono. */
static void run_tc(const char *name, unsigned int rate)
{
    unsigned int  units = BUF_BYTES / 2;
    unsigned char tc = (unsigned char)(256 - (unsigned int)(1000000UL / rate));
    unsigned int  real = (unsigned int)(1000000UL / (256 - tc));
    fill(8);
    dsp_reset();
    dma_auto(8);
    dsp_w(0xD1);
    dsp_w(0x40); dsp_w(tc);
    dsp_w(0x48); dsp_w((unsigned char)((units - 1) & 0xFF)); dsp_w((unsigned char)((units - 1) >> 8));
    dsp_w(0x1C);
    measure(name, real, units);
    dsp_w(0xDA);
    dsp_reset();
}

int main(void)
{
    unsigned long saved;
    unsigned int  i0;
    unsigned long t0;
    unsigned char r82;

    log_str(TAG); log_str("begin\n");
    if (!dsp_reset()) { log_str(TAG); log_str("reset=FAIL\n"); goto done; }
    pick_buf();
    *(unsigned int __far *)MK_FP(CNT_SEG, CNT_OFF) = 0;
    saved = install_ivt_cs(IRQ5_VECTOR, (unsigned int)sb_isr);
    out_byte(0x21, in_byte(0x21) & ~0x20);

    /* ===== Phase R ===== */
    run_gen("g8m_11025",  11025, 8, 0);
    run_gen("g8m_22050",  22050, 8, 0);
    run_gen("g8m_44100",  44100, 8, 0);
    run_gen("g8s_22050",  22050, 8, 1);
    run_gen("g8s_44100",  44100, 8, 1);
    run_gen("g16m_11025", 11025, 16, 0);
    run_gen("g16m_22050", 22050, 16, 0);
    run_gen("g16m_44100", 44100, 16, 0);
    run_gen("g16s_22050", 22050, 16, 1);
    run_gen("g16s_44100", 44100, 16, 1);
    run_tc("tc8m_11025", 11025);
    run_tc("tc8m_22050", 22050);

    /* ===== Phase X — reset during an auto-init stream ===== */
    fill(8);
    dsp_reset();
    dma_auto(8);
    dsp_w(0x41); dsp_w(0x56); dsp_w(0x22);                /* 22050 */
    dsp_w(0xC6); dsp_w(0x00); dsp_w(0xFF); dsp_w(0x00);   /* 256-sample blocks */
    i0 = irqs();
    t0 = ticks();
    while ((unsigned int)(irqs() - i0) < 2 && ticks() - t0 < 18) ;
    /* IF stays set, as in a game: a block-end IRQ raised by the reset itself
     * arrives at the 0 write — before the 0xAA poll's 22Eh reads would ack it. */
    i0 = irqs();
    dsp_reset();
    r82 = mix_r(0x82);
    t0 = ticks();
    while (ticks() - t0 < 4) ;                            /* ~200 ms: 17 blocks' worth */
    log_str(TAG); log_str("reset_mid_dma=irqs_after="); log_dec(irqs() - i0);
    log_str(" r82="); log_hex8(r82); log_char(' ');
    log_pass(irqs() == i0 && (r82 & 0x03) == 0); log_nl();

    out_byte(0x21, in_byte(0x21) | 0x20);
    restore_ivt(IRQ5_VECTOR, saved);
done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
