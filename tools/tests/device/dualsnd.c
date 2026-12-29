/*
 * tools/tests/device/dualsnd.c
 *
 * Two sound cards at once (docs/device/DESIGN-DEVICE-OPTIONS.md §1.1.1): whatever the ini put where,
 * this finds it, plays each source alone, then all together with interrupts running on both.
 * Host side reads the tones: SB DAC 505 Hz · GUS 689 Hz · OPL 440 Hz · EMU8000 1378 Hz.
 *
 * SB base by DSP reset (220 · 240 · 260 · 280), IRQ and DMA from mixer 80h/81h.  GUS base by a DRAM
 * poke (210 … 260), trying SB's base last; its latches are left as the machine's power-on (ours).
 * One ISR on IRQ 5 · 7 · 10 · 11 acks both cards and counts per line.
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[DUAL] "

extern void out_w(unsigned int port, unsigned int val);
#pragma aux out_w = "out dx, ax" parm [dx] [ax] modify exact [];
extern unsigned int in_w(unsigned int port);
#pragma aux in_w = "in ax, dx" parm [dx] value [ax] modify exact [ax];
extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs =       \
    "xor bh, bh" "shl bx, 1" "shl bx, 1" "cli" "push ds" "xor cx, cx" "mov ds, cx" \
    "mov si, [bx]" "mov di, [bx+2]" "mov [bx], ax" "mov [bx+2], cs" "pop ds" "sti" \
    parm [bl] [ax] value [di si] modify [bx cx si di];

#define BDA_W(off) (*(volatile unsigned int __far *)MK_FP(0x0040, (off)))
#define B_SB   BDA_W(0x00F0)
#define B_GUS  BDA_W(0x00F2)
#define C_5    BDA_W(0x00F4)
#define C_7    BDA_W(0x00F6)
#define C_10   BDA_W(0x00F8)
#define C_11   BDA_W(0x00FA)
#define C_GT   BDA_W(0x00FC)

static void ack(void)
{
    unsigned int g = B_GUS, s = B_SB;
    if (s) (void)in_byte(s + 0x0E);
    if (g) {
        unsigned char st = in_byte(g + 6), tc;
        if (st & 0x0C) {
            C_GT++;                  /* counted here: any ISR may be the one that acks it */
            out_byte(g + 0x103, 0x45);
            tc = 0x04;
            out_byte(g + 0x105, 0);
            out_byte(g + 0x105, tc);
        }
    }
}

void __interrupt __far i5(void)  { C_5++;  ack(); out_byte(0x20, 0x20); }
void __interrupt __far i7(void)  { C_7++;  ack(); out_byte(0x20, 0x20); }
void __interrupt __far i10(void) { C_10++; ack(); out_byte(0xA0, 0x20); out_byte(0x20, 0x20); }
void __interrupt __far i11(void) { C_11++; ack(); out_byte(0xA0, 0x20); out_byte(0x20, 0x20); }

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) { } }
static void kv(const char *k, unsigned int v) { log_str(TAG); log_str(k); log_str("="); log_hex16(v); log_nl(); }
static void mark(const char *s) { log_str(TAG); log_str("seg "); log_str(s); log_nl(); }

/* ---- SB ---- */
static unsigned int sb;
static int sb_reset(unsigned int b)
{
    unsigned long n; unsigned int i;
    out_byte(b + 6, 1);
    for (i = 0; i < 100; i++) (void)in_byte(b + 0xE);
    out_byte(b + 6, 0);
    n = 0x8000UL;
    while (n--) if (in_byte(b + 0xE) & 0x80) return in_byte(b + 0xA) == 0xAA;
    return 0;
}
static void sb_w(unsigned char v)
{
    unsigned long n = 0x10000UL;
    while (n--) if (!(in_byte(sb + 0xC) & 0x80)) { out_byte(sb + 0xC, v); return; }
}
static unsigned char g_raw[512];
static unsigned long buf_lin;
static unsigned char sb_dma;

static void sb_start(void)
{
    static const unsigned char pg[4] = { 0x87, 0x83, 0x81, 0x82 };
    unsigned int a = (unsigned int)(buf_lin & 0xFFFF);
    unsigned char ch = sb_dma;
    _disable();
    out_byte(0x0A, 0x04 | ch); out_byte(0x0C, 0); out_byte(0x0B, 0x58 | ch);
    out_byte(ch * 2, a & 0xFF); out_byte(ch * 2, a >> 8); out_byte(pg[ch], (unsigned char)(buf_lin >> 16));
    out_byte(ch * 2 + 1, 43); out_byte(ch * 2 + 1, 0); out_byte(0x0A, ch);
    _enable();
    sb_w(0xD1);
    sb_w(0x40); sb_w(211);          /* 22222 Hz, 44 bytes a period: 505 Hz */
    sb_w(0x48); sb_w(43); sb_w(0);
    sb_w(0x1C);
}
static void sb_stop(void) { sb_w(0xD0); sb_w(0xDA); sb_w(0xD3); }

/* ---- OPL ---- */
static void fm_w(unsigned char r, unsigned char v)
{
    unsigned int i;
    out_byte(0x388, r); for (i = 0; i < 8; i++) (void)in_byte(0x388);
    out_byte(0x389, v); for (i = 0; i < 40; i++) (void)in_byte(0x388);
}
static void fm_on(void)
{
    fm_w(0x20, 0x21); fm_w(0x23, 0x21); fm_w(0x40, 0x10); fm_w(0x43, 0x00);
    fm_w(0x60, 0xF0); fm_w(0x63, 0xF0); fm_w(0x80, 0x0F); fm_w(0x83, 0x0F);
    fm_w(0xC0, 0x31); fm_w(0xA0, 0x44); fm_w(0xB0, 0x32);
}
static void fm_off(void) { fm_w(0xB0, 0x12); }

/* ---- GUS ---- */
static unsigned int gus;
static void g8(unsigned char r, unsigned char v) { out_byte(gus + 0x103, r); out_byte(gus + 0x105, v); }
static void g16(unsigned char r, unsigned int v) { out_byte(gus + 0x103, r); out_w(gus + 0x104, v); }
static void gpoke(unsigned long a, unsigned char v)
{
    g16(0x43, (unsigned int)a); g8(0x44, (unsigned char)(a >> 16)); out_byte(gus + 0x107, v);
}
static unsigned char gpeek(unsigned long a)
{
    g16(0x43, (unsigned int)a); g8(0x44, (unsigned char)(a >> 16)); return in_byte(gus + 0x107);
}
static int gus_probe(unsigned int b)
{
    unsigned int i;
    gus = b;
    g8(0x4C, 0); for (i = 0; i < 2000; i++) (void)in_byte(gus + 6);
    g8(0x4C, 1); for (i = 0; i < 200; i++) (void)in_byte(gus + 6);
    gpoke(0, 0x55); gpoke(1, 0xAA);
    return gpeek(0) == 0x55 && gpeek(1) == 0xAA;
}
static void g_settle(void) { unsigned int i; for (i = 0; i < 64; i++) (void)in_byte(gus + 6); }
static void gus_tone(int on)
{
    out_byte(gus + 0x102, 0);
    g8(0x00, 3); g8(0x0D, 3); g_settle(); g8(0x00, 3); g8(0x0D, 3);
    if (!on) { g16(0x09, 0); return; }
    g16(0x01, 1024);
    g16(0x02, 0); g16(0x03, 0);
    g16(0x04, 0); g16(0x05, 64u << 9);
    g16(0x0A, 0); g16(0x0B, 0);
    g8(0x0C, 7);
    g16(0x09, 0xE000);
    g_settle(); g8(0x00, 0x08); g_settle(); g8(0x00, 0x08);
}
static void gus_timer(int on)
{
    g8(0x45, 0);
    if (!on) { out_byte(gus + 8, 4); out_byte(gus + 9, 0); return; }
    g8(0x46, 256 - 125);            /* 10 ms */
    g8(0x45, 0x04);
    out_byte(gus + 8, 4); out_byte(gus + 9, 0x01);
}

/* ---- EMU8000 ---- */
static int awe;
#define E_PTR 0xE22
static void ew16(unsigned int port, unsigned char r, unsigned char v, unsigned int val) { out_w(E_PTR, (r << 5) | v); out_w(port, val); }
static void ew32(unsigned int port, unsigned char r, unsigned char v, unsigned long val)
{
    out_w(E_PTR, (r << 5) | v); out_w(port, (unsigned int)val); out_w(port + 2, (unsigned int)(val >> 16));
}
static void awe_off(void) { ew16(0xA20, 5, 0, 0x0080); ew32(0x620, 3, 0, 0); ew32(0x620, 2, 0, 0); }
static void awe_on(void)
{
    awe_off();
    ew32(0x620, 6, 0, (0x80UL << 24) | (0x200000UL - 1));
    ew32(0x620, 7, 0, 0x200000UL + 64 - 1);
    ew32(0xA20, 0, 0, 0x200000UL - 1);
    ew16(0xE20, 0, 0, 0xF000);
    ew16(0xE20, 1, 0, 0xFF10);
}

#define SEG 27
#define GAP 18

int main(void)
{
    static const unsigned int sbs[4] = { 0x220, 0x240, 0x260, 0x280 };
    static const unsigned int gs[6] = { 0x240, 0x220, 0x210, 0x230, 0x250, 0x260 };
    unsigned int i;

    log_str(TAG); log_str("begin\n");
    B_SB = B_GUS = 0; C_5 = C_7 = C_10 = C_11 = C_GT = 0;
    sb = 0;
    for (i = 0; i < 4; i++) if (sb_reset(sbs[i])) { sb = sbs[i]; break; }
    kv("sb_base", sb);
    if (sb) {
        out_byte(sb + 4, 0x80); kv("sb_irq_reg", in_byte(sb + 5));
        out_byte(sb + 4, 0x81); i = in_byte(sb + 5); kv("sb_dma_reg", i);
        sb_dma = (i == 0xFF) ? 1 : (i & 8) ? 3 : (i & 2) ? 1 : 0;   /* FF: a Pro has no such register */
    }
    gus = 0;
    for (i = 0; i < 6; i++) if (gs[i] != sb && gus_probe(gs[i])) break;
    if (i == 6) { if (sb && gus_probe(sb)) i = 7; else gus = 0; }
    kv("gus_base", gus);
    if (gus) {
        gpoke(0x10UL, 0); 
        for (i = 0; i < 64; i++) {
            int t = (i < 16) ? (int)i * 7 : (i < 48) ? (32 - (int)i) * 7 : ((int)i - 64) * 7;
            gpoke((unsigned long)i, (unsigned char)t);
        }
        g8(0x4C, 0x07); g8(0x0E, 13);
    }
    /* EMU8000: the pointer's low byte comes back and the high byte moves */
    out_w(E_PTR, 0x00A5);
    { unsigned int a = in_w(E_PTR), b = in_w(E_PTR); awe = (a & 0xFF) == 0xA5 && (a & 0xFF00) != (b & 0xFF00); }
    kv("awe", awe);
    if (awe) {
        ew16(0xA20, 1, 31, 0x0004);
        ew32(0xA20, 1, 22, 0x200000UL);
        out_w(E_PTR, (1 << 5) | 26);
        for (i = 0; i < 64; i++) {
            int t = (i < 16) ? (int)i * 1800 : (i < 48) ? (32 - (int)i) * 1800 : ((int)i - 64) * 1800;
            out_w(0xA20, (unsigned int)t);
        }
    }

    B_SB = sb; B_GUS = gus;
    (void)install_ivt_cs(0x0D, (unsigned int)i5);
    (void)install_ivt_cs(0x0F, (unsigned int)i7);
    (void)install_ivt_cs(0x72, (unsigned int)i10);
    (void)install_ivt_cs(0x73, (unsigned int)i11);
    out_byte(0xA1, in_byte(0xA1) & ~0x0C);
    out_byte(0x21, in_byte(0x21) & ~0xA4);

    {
        unsigned char __far *p;
        unsigned long lin = ((unsigned long)FP_SEG((void __far *)g_raw) << 4) + FP_OFF((void __far *)g_raw);
        if ((lin & 0xFFFFUL) + 64UL > 0x10000UL) lin = (lin + 0xFFFFUL) & ~0xFFFFUL;
        buf_lin = lin;
        p = MK_FP((unsigned int)(lin >> 4), (unsigned int)(lin & 15));
        for (i = 0; i < 44; i++) p[i] = (i < 22) ? 0xC0 : 0x40;
    }

    wait_ticks(GAP);
    if (sb)  { mark("sb");  sb_start(); wait_ticks(SEG); sb_stop(); wait_ticks(GAP); }
    if (gus) { mark("gus"); gus_tone(1); wait_ticks(SEG); gus_tone(0); wait_ticks(GAP); }
    mark("fm");  fm_on(); wait_ticks(SEG); fm_off(); wait_ticks(GAP);
    if (awe) { mark("emu"); awe_on(); wait_ticks(SEG); awe_off(); wait_ticks(GAP); }

    C_5 = C_7 = C_10 = C_11 = C_GT = 0;
    mark("all");
    if (sb) sb_start();
    if (gus) { gus_tone(1); gus_timer(1); }
    fm_on();
    if (awe) awe_on();
    wait_ticks(SEG * 2);
    if (sb) sb_stop();
    if (gus) { gus_tone(0); gus_timer(0); }
    fm_off();
    if (awe) awe_off();
    kv("irq5", C_5); kv("irq7", C_7); kv("irq10", C_10); kv("irq11", C_11); kv("gus_timer", C_GT);
    wait_ticks(GAP);
    log_str(TAG); log_str("end\n");
    return 0;
}
