/*
 * tools/tests/device/gustest.c
 *
 * Gravis UltraSound at 0x240, IRQ 7, DMA 3 (docs/device/DESIGN-DEVICE-OPTIONS.md §1.1.2).
 * The program sets the latches itself: a real card comes up without them (ULTRINIT's job).
 *
 * Register half (printed, diffed between the axes):
 *   detection · DRAM size · 3X6h · voice register read-back · PIO through 3X7h · word OUT on
 *   3X4h · DMA upload 8-bit, inverted, 16-bit on channel 6 · TC flag · 2X8h timer status ·
 *   timer IRQ rate · voice and ramp IRQ rate and the reg 8Fh source byte.
 *
 * Sound half (host side, 48 kHz taps, one tone per segment; 64-sample tables):
 *   l8 r8 c8     8-bit triangle, 689 Hz, pan 0 · 15 · 7
 *   s16          16-bit triangle in bank 1, 1378 Hz
 *   interp       8-bit, 344.5 Hz: the only one that interpolates
 *   v32          32 voices: same register as l8 drops to 301 Hz (19293 Hz chip rate)
 *   half         volume index −256 (−6 dB)
 *   tremolo      looping bidirectional volume ramp
 *   bidi         sawtooth, bidirectional loop
 *   chord        three voices
 *   mixer        rev 3.7 only: the ICS2101's GF1 channel at −12 dB
 *
 * Built as DOS .COM (same fixture rule as sb16lvl.c).
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[GUS] "
#define B 0x240
#define P_MIX   (B + 0x000)
#define P_STAT  (B + 0x006)
#define P_ADCMD (B + 0x008)
#define P_ADDAT (B + 0x009)
#define P_LATCH (B + 0x00B)
#define P_VOICE (B + 0x102)
#define P_REG   (B + 0x103)
#define P_LO    (B + 0x104)
#define P_HI    (B + 0x105)
#define P_MIXD  (B + 0x106)
#define P_DRAM  (B + 0x107)

extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs =       \
    "xor bh, bh" "shl bx, 1" "shl bx, 1" "cli" "push ds" "xor cx, cx" "mov ds, cx" \
    "mov si, [bx]" "mov di, [bx+2]" "mov [bx], ax" "mov [bx+2], cs" "pop ds" "sti" \
    parm [bl] [ax] value [di si] modify [bx cx si di];

/* DS = 0 inside an __interrupt in our .COMs: state lives in the BDA. */
#define BDA_W(off) (*(volatile unsigned int __far *)MK_FP(0x0040, (off)))
#define C_ALL  BDA_W(0x00F0)
#define C_T1   BDA_W(0x00F2)
#define C_T2   BDA_W(0x00F4)
#define C_WAVE BDA_W(0x00F6)
#define C_RAMP BDA_W(0x00F8)
#define C_TC   BDA_W(0x00FA)
#define C_LAST BDA_W(0x00FC)

void __interrupt __far isr7(void)
{
    unsigned char st, src;
    unsigned int  guard = 64;

    C_ALL++;
    while (guard-- && ((st = in_byte(P_STAT)) & 0xEC)) {
        if (st & 0x60) {
            out_byte(P_REG, 0x8F);
            src = in_byte(P_HI);
            C_LAST = src;
            if (!(src & 0x80)) C_WAVE++;
            if (!(src & 0x40)) C_RAMP++;
        }
        if (st & 0x0C) {
            unsigned char tc;
            out_byte(P_REG, 0xC5); tc = 0;
            out_byte(P_REG, 0x45); tc = in_byte(P_HI);
            if (st & 0x04) C_T1++;
            if (st & 0x08) C_T2++;
            out_byte(P_HI, tc & (unsigned char)~(st & 0x0C));
            out_byte(P_HI, tc);
        }
        if (st & 0x80) {
            out_byte(P_REG, 0x41);
            (void)in_byte(P_HI);
            C_TC++;
        }
    }
    out_byte(0x20, 0x20);
}

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) { } }

static void kv(const char *k, unsigned int v)
{
    log_str(TAG); log_str(k); log_str("="); log_hex16(v); log_nl();
}

static void w8(unsigned char r, unsigned char v)  { out_byte(P_REG, r); out_byte(P_HI, v); }
static void w16(unsigned char r, unsigned int v)  { out_byte(P_REG, r); out_word(P_LO, v); }
static unsigned char r8(unsigned char r)          { out_byte(P_REG, r); return in_byte(P_HI); }
static unsigned int  r16(unsigned char r)
{
    unsigned int lo;
    out_byte(P_REG, r);
    lo = in_byte(P_LO);
    return lo | ((unsigned int)in_byte(P_HI) << 8);
}

static void settle(void)
{
    unsigned int i;
    for (i = 0; i < 64; i++) (void)in_byte(P_STAT);
}

static void poke(unsigned long a, unsigned char v)
{
    w16(0x43, (unsigned int)a);
    w8(0x44, (unsigned char)(a >> 16));
    out_byte(P_DRAM, v);
}

static unsigned char peek(unsigned long a)
{
    w16(0x43, (unsigned int)a);
    w8(0x44, (unsigned char)(a >> 16));
    return in_byte(P_DRAM);
}

static void addr_w(unsigned char reg_hi, unsigned long a)
{
    w16(reg_hi, (unsigned int)(a >> 7));
    w16((unsigned char)(reg_hi + 1), (unsigned int)((a & 0x7F) << 9));
}

static void stop_voice(unsigned char v)
{
    out_byte(P_VOICE, v);
    w8(0x00, 3);
    w8(0x0D, 3);
    settle();
    w8(0x00, 3);
    w8(0x0D, 3);
    w16(0x09, 0);
}

static void all_stop(void)
{
    unsigned char v;
    for (v = 0; v < 32; v++) stop_voice(v);
}

static void voice(unsigned char v, unsigned long start, unsigned long end, unsigned int fc,
                  unsigned char pan, unsigned int volidx, unsigned char mode)
{
    out_byte(P_VOICE, v);
    w8(0x00, 3);
    w8(0x0D, 3);
    w16(0x01, fc);
    addr_w(0x02, start);
    addr_w(0x04, end);
    addr_w(0x0A, start);
    w8(0x0C, pan);
    w16(0x09, volidx << 4);
    settle();
    w8(0x00, mode);
    settle();
    w8(0x00, mode);
}

#define T_TRI  0x0000UL
#define T_SAW  0x0100UL
#define T_DMA  0x0200UL
#define T_16B  0x40000UL     /* bytes; the word address is 0x40000 + i too */
#define T_D16  0x60000UL     /* DMA 16-bit target, byte address */

static signed char tri(unsigned int i)
{
    i &= 63;
    if (i < 16) return (signed char)(i * 7);
    if (i < 48) return (signed char)((32 - (int)i) * 7);
    return (signed char)(((int)i - 64) * 7);
}

static void tables(void)
{
    unsigned int i;
    for (i = 0; i < 64; i++) {
        int s16 = (int)tri(i) * 256 + (int)(i * 3);   /* low byte nonzero: 16 bits are heard */
        poke(T_TRI + i, (unsigned char)tri(i));
        poke(T_SAW + i, (unsigned char)((int)i * 3 - 96));
        poke(T_16B + i * 2UL, (unsigned char)s16);
        poke(T_16B + i * 2UL + 1, (unsigned char)(s16 >> 8));
    }
}

static unsigned char g_raw[1024];
static unsigned long buf_lin;

static void pick_buf(void)
{
    unsigned long lin = ((unsigned long)FP_SEG((void __far *)g_raw) << 4) + FP_OFF((void __far *)g_raw);
    if ((lin & 0xFFFFUL) + 256UL > 0x10000UL)
        lin = (lin + 0xFFFFUL) & ~0xFFFFUL;
    buf_lin = lin;
}

static unsigned char __far *buf_ptr(void)
{
    return MK_FP((unsigned int)(buf_lin >> 4), (unsigned int)(buf_lin & 15));
}

static void wait_tc(const char *k)
{
    unsigned long t0 = ticks();
    unsigned char v = 0;
    while (ticks() - t0 < 4 && !((v = r8(0x41)) & 0x40)) { }
    kv(k, v);
}

static void dma_upload(void)
{
    unsigned char __far *p = buf_ptr();
    unsigned int i, a = (unsigned int)(buf_lin & 0xFFFF), c;

    /* 8-bit, DMA 3, as unsigned samples: inverted to signed on the way in. */
    for (i = 0; i < 64; i++) p[i] = (unsigned char)(0x10 + i);
    c = 63;
    _disable();
    out_byte(0x0A, 0x07); out_byte(0x0C, 0); out_byte(0x0B, 0x4B);
    out_byte(0x06, a & 0xFF); out_byte(0x06, a >> 8); out_byte(0x82, (unsigned char)(buf_lin >> 16));
    out_byte(0x07, c & 0xFF); out_byte(0x07, c >> 8); out_byte(0x0A, 0x03);
    _enable();
    w16(0x42, (unsigned int)(T_DMA >> 4));
    w8(0x41, 0x81);
    wait_tc("dma8_ctrl");
    kv("dma8_b0",  peek(T_DMA));
    kv("dma8_b63", peek(T_DMA + 63));
    kv("dma8_next", peek(T_DMA + 64));

    /* 8-bit, no inversion, with the TC interrupt. */
    C_TC = 0;
    _disable();
    out_byte(0x0A, 0x07); out_byte(0x0C, 0); out_byte(0x0B, 0x4B);
    out_byte(0x06, a & 0xFF); out_byte(0x06, a >> 8); out_byte(0x82, (unsigned char)(buf_lin >> 16));
    out_byte(0x07, c & 0xFF); out_byte(0x07, c >> 8); out_byte(0x0A, 0x03);
    _enable();
    w16(0x42, (unsigned int)((T_DMA + 0x100) >> 4));
    w8(0x41, 0x21);
    wait_ticks(2);
    kv("dma8i_irqs", C_TC);
    kv("dma8i_b0", peek(T_DMA + 0x100));
    w8(0x41, 0);

    /* 16-bit, DMA 6: move the latch, word addressing, high bit of each word inverted. */
    out_byte(P_MIX, 0x0B);                    /* select DMA latch */
    out_byte(P_LATCH, 0x04 | 0x40);           /* selector 4 = DMA 6, shared */
    for (i = 0; i < 16; i++) { p[i * 2] = (unsigned char)i; p[i * 2 + 1] = (unsigned char)(0x40 + i); }
    {
        unsigned long w = (buf_lin >> 1) & 0xFFFFUL;
        _disable();
        out_byte(0xD4, 0x06); out_byte(0xD8, 0); out_byte(0xD6, 0x4A);
        out_byte(0xC8, (unsigned char)w); out_byte(0xC8, (unsigned char)(w >> 8));
        out_byte(0x89, (unsigned char)((buf_lin >> 16) & 0xFE));
        out_byte(0xCA, 15); out_byte(0xCA, 0); out_byte(0xD4, 0x02);
        _enable();
    }
    /* byte 0x60000 = bank 1 | word 0x10000 → DMA address 0x50000 */
    w16(0x42, 0x5000);
    w8(0x41, 0x01 | 0x04 | 0x40 | 0x80);
    wait_tc("dma16_ctrl");
    kv("dma16_b0", peek(T_D16));
    kv("dma16_b1", peek(T_D16 + 1));
    kv("dma16_b30", peek(T_D16 + 30));
    kv("dma16_b31", peek(T_D16 + 31));
    kv("dma16_b32", peek(T_D16 + 32));
    out_byte(P_MIX, 0x0B);
    out_byte(P_LATCH, 0x02 | 0x40);           /* back to DMA 3 */
    w8(0x41, 0);
}

static void timers(void)
{
    /* status through 2X8h/2X9h, IRQ off */
    w8(0x45, 0);
    out_byte(P_ADCMD, 4); out_byte(P_ADDAT, 0x80);
    kv("ad_idle", in_byte(P_ADCMD));
    w8(0x46, 0xFF);
    out_byte(P_ADCMD, 4); out_byte(P_ADDAT, 0x01);
    wait_ticks(1);
    kv("ad_t1_run", in_byte(P_ADCMD));
    out_byte(P_ADCMD, 4); out_byte(P_ADDAT, 0x41);
    kv("ad_t1_mask", in_byte(P_ADCMD));
    out_byte(P_ADCMD, 4); out_byte(P_ADDAT, 0x80);
    kv("ad_t1_rst", in_byte(P_ADCMD));
    out_byte(P_ADCMD, 4); out_byte(P_ADDAT, 0x00);

    /* T1 10 ms · T2 40 ms for 18 ticks (989 ms): 98 and 24 (±2 for the window edges) */
    C_T1 = 0; C_T2 = 0;
    w8(0x46, 256 - 125);
    w8(0x47, 256 - 125);
    w8(0x45, 0x0C);
    out_byte(P_ADCMD, 4); out_byte(P_ADDAT, 0x03);
    wait_ticks(18);
    out_byte(P_ADCMD, 4); out_byte(P_ADDAT, 0x00);
    w8(0x45, 0);
    kv("t1_in_range", C_T1 >= 94 && C_T1 <= 104);
    kv("t2_in_range", C_T2 >= 22 && C_T2 <= 27);
    log_str(TAG); log_str("note t1_irqs="); log_hex16(C_T1); log_str(" t2_irqs="); log_hex16(C_T2); log_nl();
}

static void voice_irqs(void)
{
    unsigned int n;

    /* looping voice 3, wave IRQ each 64 samples at 44100/… : 689 per second */
    C_WAVE = 0; C_LAST = 0xFFFF;
    voice(3, T_TRI, T_TRI + 64, 1024, 7, 0, 0x08 | 0x20);
    wait_ticks(18);
    out_byte(P_VOICE, 3); w8(0x00, 3); settle(); w8(0x00, 3);
    n = C_WAVE;
    kv("wave_last", C_LAST);
    kv("wave_in_range", n >= 600 && n <= 720);
    log_str(TAG); log_str("note wave_irqs="); log_hex16(n); log_nl();

    /* looping ramp on voice 9 */
    C_RAMP = 0; C_LAST = 0xFFFF;
    out_byte(P_VOICE, 9);
    w16(0x09, 0x4000);
    w8(0x07, 0x40); w8(0x08, 0xC0);
    w8(0x06, 0x3F);                           /* 63 per sample: 2048 units in ~33 samples */
    settle();
    w8(0x0D, 0x08 | 0x10 | 0x20);
    wait_ticks(9);
    out_byte(P_VOICE, 9); w8(0x0D, 3); settle(); w8(0x0D, 3);
    n = C_RAMP;
    kv("ramp_last", C_LAST);
    kv("ramp_many", n > 100);
    log_str(TAG); log_str("note ramp_irqs="); log_hex16(n); log_nl();

    /* one-shot: voice stops at the end and reports it */
    voice(4, T_TRI, T_TRI + 16, 1024, 7, 0, 0x00);
    wait_ticks(1);
    out_byte(P_VOICE, 4);
    kv("oneshot_ctrl", r8(0x80));
    kv("oneshot_cur_hi", r16(0x8A));
    kv("oneshot_cur_lo", r16(0x8B));
}

static void regs(void)
{
    out_byte(P_VOICE, 5);
    addr_w(0x02, 0x12345UL);
    addr_w(0x04, 0x6789AUL);
    addr_w(0x0A, 0x54321UL);
    w8(0x0C, 0x0B);
    w16(0x09, 0xABC0);
    w8(0x07, 0x12); w8(0x08, 0xE4);
    kv("r_voice", in_byte(P_VOICE));
    kv("r_start_hi", r16(0x82));
    kv("r_start_lo", r16(0x83));
    kv("r_cur_hi", r16(0x8A));
    kv("r_cur_lo", r16(0x8B));
    kv("r_vol", r16(0x89));
    kv("r_pan", r8(0x8C));
    kv("r_ctrl", r8(0x80));
    kv("r_rctrl", r8(0x8D));
    kv("r_src_idle", r8(0x8F));
    kv("r_tctrl", r8(0x45));
    kv("r_samp", r8(0x49));
    kv("r_joy", r8(0x4B));
    kv("r_stat", in_byte(P_STAT));
    kv("r_mix", in_byte(P_MIXD));
    kv("r_2x0", in_byte(P_MIX));
    kv("r_2xf", in_byte(B + 0xF));
    kv("r_30x", in_byte(B + 0x109));
}

#define SEG_TICKS 27
#define GAP_TICKS 18

static void mark(const char *name) { log_str(TAG); log_str("seg "); log_str(name); log_nl(); }
static void seg_end(void) { wait_ticks(SEG_TICKS); all_stop(); wait_ticks(GAP_TICKS); }

int main(void)
{
    unsigned long n;

    log_str(TAG); log_str("begin\n");
    C_ALL = C_T1 = C_T2 = C_WAVE = C_RAMP = C_TC = 0;

    w8(0x4C, 0);
    wait_ticks(1);
    w8(0x4C, 1);
    settle();

    poke(0, 0x55); poke(1, 0xAA);
    kv("detect", (peek(0) == 0x55) && (peek(1) == 0xAA));
    {
        unsigned long a = 0x40000UL;
        unsigned int kb = 256;
        poke(0, 0);
        while (a < 0x100000UL) {
            poke(a, 0xA5);
            if (peek(a) != 0xA5 || peek(0) == 0xA5) break;
            a += 0x40000UL;
            kb += 256;
        }
        kv("dram_kb", kb);
    }

    out_byte(P_MIX, 0x0B);                    /* DMA latch: 3, shared */
    out_byte(P_LATCH, 0x02 | 0x40);
    out_byte(P_MIX, 0x4B);                    /* IRQ latch: 7, shared */
    out_byte(P_LATCH, 0x04 | 0x40);
    out_byte(P_MIX, 0x0B);

    (void)install_ivt_cs(0x0F, (unsigned int)isr7);
    out_byte(0x21, in_byte(0x21) & ~0x80);

    w8(0x4C, 0x07);                           /* run · DAC · master IRQ */
    all_stop();
    w8(0x0E, 13);                             /* 14 voices */
    tables();

    regs();
    pick_buf();
    dma_upload();
    timers();
    voice_irqs();
    all_stop();
    kv("irqs_some", C_ALL != 0);
    wait_ticks(GAP_TICKS);

    mark("l8");   voice(0, T_TRI, T_TRI + 64, 1024,  0, 0xFFF, 0x08); seg_end();
    mark("r8");   voice(0, T_TRI, T_TRI + 64, 1024, 15, 0xFFF, 0x08); seg_end();
    mark("c8");   voice(0, T_TRI, T_TRI + 64, 1024,  7, 0xFFF, 0x08); seg_end();
    mark("s16");  voice(0, T_16B, T_16B + 64, 2048,  7, 0xFFF, 0x08 | 0x04); seg_end();
    mark("interp"); voice(0, T_TRI, T_TRI + 64, 512, 7, 0xFFF, 0x08); seg_end();
    w8(0x0E, 31);
    mark("v32");  voice(0, T_TRI, T_TRI + 64, 1024,  7, 0xFFF, 0x08); seg_end();
    w8(0x0E, 13);
    mark("half"); voice(0, T_TRI, T_TRI + 64, 1024,  7, 0xFFF - 256, 0x08); seg_end();
    mark("tremolo");
    voice(0, T_TRI, T_TRI + 64, 1024, 7, 0xC00, 0x08);
    w8(0x07, 0xC0); w8(0x08, 0xFF);
    w8(0x06, 0xC1);                           /* 1/512 per sample: about 2.9 Hz sweep */
    settle();
    w8(0x0D, 0x08 | 0x10);
    seg_end();
    mark("bidi"); voice(0, T_SAW, T_SAW + 64, 1024, 7, 0xFFF, 0x08 | 0x10); seg_end();
    mark("chord");
    voice(0, T_TRI, T_TRI + 64,  512, 7, 0xFFF, 0x08);
    voice(1, T_TRI, T_TRI + 64, 1024, 7, 0xFFF, 0x08);
    voice(2, T_TRI, T_TRI + 64, 2048, 7, 0xFFF, 0x08);
    seg_end();

    if (in_byte(P_MIXD) == 0x06) {            /* rev 3.7: GF1 channel to −12 dB, both sides */
        out_byte(B + 0x506, 0x1A); out_byte(P_MIXD, 127 - 24);
        out_byte(B + 0x506, 0x1B); out_byte(P_MIXD, 127 - 24);
        mark("mixer"); voice(0, T_TRI, T_TRI + 64, 1024, 7, 0xFFF, 0x08); seg_end();
    }

    n = 0;
    w8(0x4C, 0);
    log_str(TAG); log_str("end\n");
    (void)n;
    return 0;
}
