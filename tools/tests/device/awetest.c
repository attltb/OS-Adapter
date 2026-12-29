/*
 * tools/tests/device/awetest.c
 *
 * Sound Blaster AWE32: the EMU8000 at 0x620 (docs/device/DESIGN-DEVICE-OPTIONS.md §1.1.6).
 *
 * Register half (printed, diffed): DSP version · configuration words · the pointer register's
 * stable low byte and moving high byte · voice registers · RAM through SMALW/SMLD and back ·
 * RAM size by wrap.
 *
 * Sound half (host side, one tone per segment, 64-word triangle in RAM at 44.1 kHz = 689 Hz):
 *   c l r        pan centre · left · right
 *   atten        IFATN 0x10 (−6 dB)
 *   octave       IP 0xD000 (one octave down)
 *   filter       cutoff low, Q 0
 *   env          volume envelope on, attack then sustain
 *   rom          a stretch of the sample ROM
 *   fm12         CT1745 FM volume down 12 dB: the wavetable follows it
 *
 * Built as DOS .COM (same fixture rule as sb16lvl.c).
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[AWE] "
#define E0  0x620
#define E1  0xA20
#define E2  0xA22
#define E3  0xE20
#define PTR 0xE22
#define SB  0x220

extern void out_w(unsigned int port, unsigned int val);
#pragma aux out_w = "out dx, ax" parm [dx] [ax] modify exact [];
extern unsigned int in_w(unsigned int port);
#pragma aux in_w = "in ax, dx" parm [dx] value [ax] modify exact [ax];

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) { } }

static void kv(const char *k, unsigned int v)
{
    log_str(TAG); log_str(k); log_str("="); log_hex16(v); log_nl();
}

#define REG(r, v) out_w(PTR, ((r) << 5) | (v))
static void w16(unsigned int port, unsigned char r, unsigned char v, unsigned int val)
{
    REG(r, v);
    out_w(port, val);
}
static void w32(unsigned int port, unsigned char r, unsigned char v, unsigned long val)
{
    REG(r, v);
    out_w(port, (unsigned int)val);
    out_w(port + 2, (unsigned int)(val >> 16));
}
static unsigned int r16(unsigned int port, unsigned char r, unsigned char v)
{
    REG(r, v);
    return in_w(port);
}
static unsigned long r32(unsigned int port, unsigned char r, unsigned char v)
{
    unsigned long lo;
    REG(r, v);
    lo = in_w(port);
    return lo | ((unsigned long)in_w(port + 2) << 16);
}

static void voice_off(unsigned char v)
{
    w16(E1, 5, v, 0x0080);
    w32(E0, 3, v, 0);
    w32(E0, 2, v, 0);
    w32(E0, 1, v, 0);
    w32(E0, 0, v, 0);
}

static void all_off(void)
{
    unsigned char v;
    for (v = 0; v < 32; v++) voice_off(v);
}

static void play(unsigned char v, unsigned long start, unsigned long end, unsigned int ip,
                 unsigned char pan, unsigned int ifatn, int env)
{
    voice_off(v);
    w32(E0, 6, v, ((unsigned long)pan << 24) | (start - 1));
    w32(E0, 7, v, end - 1);
    w32(E1, 0, v, start - 1);
    w16(E3, 0, v, ip);
    if (env) {
        w16(E1, 4, v, 0x8000);        /* no delay */
        w16(E2, 4, v, 0x7F7F);        /* quick attack, no hold */
        w16(E3, 1, v, ifatn);
        w16(E1, 5, v, 0x0020);        /* engine on, sustain at full, slow decay */
    } else {
        w16(E3, 1, v, ifatn);
    }
}

static void sb_mix(unsigned char r, unsigned char v) { out_byte(SB + 4, r); out_byte(SB + 5, v); }
static unsigned char sb_rd(void)
{
    unsigned long n = 0x4000UL;
    while (n--) if (in_byte(SB + 0xE) & 0x80) return in_byte(SB + 0xA);
    return 0xFF;
}
static void sb_wr(unsigned char v)
{
    unsigned long n = 0x10000UL;
    while (n--) if (!(in_byte(SB + 0xC) & 0x80)) { out_byte(SB + 0xC, v); return; }
}

#define RAM0 0x200000UL
#define SEG 27
#define GAP 18
static void mark(const char *s) { log_str(TAG); log_str("seg "); log_str(s); log_nl(); }
static void seg_end(void) { wait_ticks(SEG); all_off(); wait_ticks(GAP); }

int main(void)
{
    unsigned int i, a, b;
    unsigned long kb;

    log_str(TAG); log_str("begin\n");
    out_byte(SB + 6, 1);
    for (i = 0; i < 100; i++) (void)in_byte(SB + 0xE);
    out_byte(SB + 6, 0);
    kv("dsp_reset", sb_rd());
    sb_wr(0xE1);
    a = sb_rd(); b = sb_rd();
    kv("dsp_maj", a); kv("dsp_min", b);

    REG(1, 29); kv("hwcf1", in_w(E1));
    REG(1, 30); kv("hwcf2", in_w(E1));
    REG(1, 31); kv("hwcf3", in_w(E1));
    w16(E1, 1, 29, 0x0059);
    w16(E1, 1, 30, 0x0020);
    w16(E1, 1, 31, 0x0004);
    REG(1, 31); kv("hwcf3_on", in_w(E1));

    out_w(PTR, 0x00A5);
    a = in_w(PTR); b = in_w(PTR);
    kv("ptr_lo", a & 0xFF);
    kv("ptr_hi_moves", (a & 0xFF00) != (b & 0xFF00));
    kv("id_e20_7", r16(E3, 7, 0));

    all_off();

    /* voice registers come back */
    w32(E0, 6, 5, 0x80123456UL);
    w32(E0, 7, 5, 0x40654321UL);
    kv("psst_hi", (unsigned int)(r32(E0, 6, 5) >> 16));
    kv("psst_lo", (unsigned int)r32(E0, 6, 5));
    kv("csl_hi", (unsigned int)(r32(E0, 7, 5) >> 16));
    w16(E3, 0, 5, 0xD123); kv("ip", r16(E3, 0, 5));
    w16(E3, 2, 5, 0x1234); kv("pefe", r16(E3, 2, 5));
    w16(E1, 7, 5, 0x7F11); kv("dcysus", r16(E1, 7, 5));
    w16(E2, 7, 5, 0x8123); kv("lfo2val", r16(E2, 7, 5));
    voice_off(5);

    /* RAM: a 64-word triangle, read back */
    w32(E1, 1, 22, RAM0);
    REG(1, 26);
    for (i = 0; i < 64; i++) {
        int t = (i < 16) ? (int)i * 1800 : (i < 48) ? (32 - (int)i) * 1800 : ((int)i - 64) * 1800;
        out_w(E1, (unsigned int)t);
    }
    w32(E1, 1, 20, RAM0);
    REG(1, 26);
    (void)in_w(E1);                    /* the read buffer lags one */
    kv("ram_0", in_w(E1));
    kv("ram_1", in_w(E1));
    kv("ram_2", in_w(E1));

    /* size by wrap: writing at +N comes back at +0 */
    kb = 0;
    {
        unsigned long words;
        for (words = 0x10000UL; words <= 0x1000000UL; words <<= 1) {
            w32(E1, 1, 22, RAM0 + words);
            REG(1, 26); out_w(E1, 0x5AA5);
            w32(E1, 1, 20, RAM0);
            REG(1, 26); (void)in_w(E1);
            if (in_w(E1) == 0x5AA5) { kb = words >> 9; break; }
        }
    }
    kv("ram_wrap_kb", (unsigned int)kb);
    /* put word 0 back */
    w32(E1, 1, 22, RAM0); REG(1, 26); out_w(E1, 0);

    wait_ticks(GAP);
#define TRI RAM0, RAM0 + 64
    mark("c");      play(0, TRI, 0xE000, 0x80, 0xFF00, 0); seg_end();
    mark("l");      play(0, TRI, 0xE000, 0xFF, 0xFF00, 0); seg_end();
    mark("r");      play(0, TRI, 0xE000, 0x00, 0xFF00, 0); seg_end();
    mark("atten");  play(0, TRI, 0xE000, 0x80, 0xFF10, 0); seg_end();
    mark("octave"); play(0, TRI, 0xD000, 0x80, 0xFF00, 0); seg_end();
    mark("filter"); play(0, TRI, 0xE000, 0x80, 0x2000, 0); seg_end();
    mark("env");    play(0, TRI, 0xE000, 0x80, 0xFF00, 1); seg_end();
    mark("rom");    play(0, 0x1000UL, 0x9000UL, 0xE000, 0x80, 0xFF00, 0); seg_end();
    sb_mix(0x34, 0xC0 - 0x30); sb_mix(0x35, 0xC0 - 0x30);
    mark("fm12");   play(0, TRI, 0xE000, 0x80, 0xFF00, 0); seg_end();
    log_str(TAG); log_str("end\n");
    return 0;
}
