/*
 * tools/tests/avsync.c — A/V sync of a video recording (§vidcap · DESIGN-VIDEO-CAPTURE §5.5).
 * Filename `avsync` = 6 chars, FAT 8.3 fit.
 *
 * Mode 13h, a black screen.  Every 20 BIOS ticks (~1.1 s of guest time), at the START of a
 * vertical retrace: palette entry 0 → white (the next frame scanned out is white) and, in the
 * same instant, a sound starts.  Three frames later the screen goes back to black; the sound
 * stops ~50 ms after it started.  The sources take turns, so one recording measures each path
 * of the G mix:
 *      event 0, 3, 6 … PC speaker  (PIT ch2 square 1000 Hz)
 *      event 1, 4, 7 … OPL3        (carrier sine 1047 Hz, attack rate 15)
 *      event 2, 5, 8 … SB16        (8-bit single-cycle DMA, 22050 Hz, a 1 kHz square)
 * 8 rounds = 24 events.  tools/avsync-analyze.py pairs each white frame in the video with the
 * sound onset after it and reports the offset per source.
 *
 * The program does not halt the guest — the recording is stopped from outside first.
 * ours-only — logs through the debug port.
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[AVSYNC] "

/* ---- VGA ---- */
static void wait_retrace_start(void)
{
    while (in_byte(0x3DA) & 8) ;                 /* finish a retrace in progress */
    while (!(in_byte(0x3DA) & 8)) ;              /* the next one starts */
}
static void pal0(unsigned char v)
{
    out_byte(0x3C8, 0);
    out_byte(0x3C9, v); out_byte(0x3C9, v); out_byte(0x3C9, v);
}

/* ---- PC speaker ---- */
static void spk_on(void)
{
    out_byte(0x43, 0xB6);
    out_byte(0x42, (unsigned char)(1193 & 0xFF));
    out_byte(0x42, (unsigned char)(1193 >> 8));
    out_byte(0x61, (unsigned char)(in_byte(0x61) | 3));
}
static void spk_off(void) { out_byte(0x61, (unsigned char)(in_byte(0x61) & ~3)); }

/* ---- OPL3 ---- */
static void opl_w(unsigned char reg, unsigned char val)
{
    unsigned int i;
    out_byte(0x388, reg);
    for (i = 0; i < 6; i++) (void)in_byte(0x388);
    out_byte(0x389, val);
    for (i = 0; i < 36; i++) (void)in_byte(0x388);
}
static void opl_init(void)
{
    opl_w(0x04, 0x80);
    opl_w(0x20, 0x21); opl_w(0x40, 0x3F); opl_w(0x60, 0xF0); opl_w(0x80, 0x00); opl_w(0xE0, 0x00);
    opl_w(0x23, 0x21); opl_w(0x43, 0x00); opl_w(0x63, 0xF0); opl_w(0x83, 0x0F); opl_w(0xE3, 0x00);
    opl_w(0xC0, 0x01);
    opl_w(0xA0, (unsigned char)(690 & 0xFF));
}
static void opl_on(void)  { opl_w(0xB0, (unsigned char)(0x20 | (5 << 2) | (690 >> 8))); }
static void opl_off(void) { opl_w(0xB0, (unsigned char)((5 << 2) | (690 >> 8))); }

/* ---- SB16 ---- */
#define SB 0x220
static int dsp_wait_write(void)
{
    unsigned long n;
    for (n = 0x10000UL; n; n--) if (!(in_byte(SB + 0x0C) & 0x80)) return 1;
    return 0;
}
static void dsp(unsigned char c) { dsp_wait_write(); out_byte(SB + 0x0C, c); }
static int dsp_reset(void)
{
    unsigned long n;
    out_byte(SB + 6, 1);
    for (n = 0; n < 100; n++) (void)in_byte(SB + 0x0E);
    out_byte(SB + 6, 0);
    for (n = 0x10000UL; n; n--) if (in_byte(SB + 0x0E) & 0x80) return in_byte(SB + 0x0A) == 0xAA;
    return 0;
}
#define SB_LEN 1103u                              /* 50 ms at 22050 Hz */
static unsigned char sbraw[2 * SB_LEN + 16];
static unsigned char *sbbuf;                      /* SB_LEN bytes not crossing a 64 KB page */
static unsigned long sblin;

static void sb_prepare(void)
{
    unsigned int i;
    unsigned long lin = ((unsigned long)read_ds() << 4) + (unsigned long)(unsigned int)sbraw;
    /* a 64 KB DMA page boundary inside the first half → use the second half */
    if ((lin & 0xFFFF0000UL) != ((lin + SB_LEN - 1) & 0xFFFF0000UL)) {
        sbbuf = sbraw + SB_LEN + 8; lin += SB_LEN + 8;
    } else sbbuf = sbraw;
    sblin = lin;
    for (i = 0; i < SB_LEN; i++) sbbuf[i] = (unsigned char)(((i * 2u) / 22u) & 1 ? 30 : 226);  /* ~1002 Hz square */
    dsp(0xD1);                                    /* speaker on */
    dsp(0x41); dsp((unsigned char)(22050u >> 8)); dsp((unsigned char)(22050u & 0xFF));
}
static void sb_play(void)
{
    unsigned int c = SB_LEN - 1;
    (void)in_byte(SB + 0x0E);                     /* ack a previous IRQ */
    _disable();
    out_byte(0x0A, 0x05);                         /* mask ch1 */
    out_byte(0x0C, 0x00);
    out_byte(0x0B, 0x49);                         /* single · no autoinit · read · ch1 */
    out_byte(0x02, (unsigned char)(sblin & 0xFF));
    out_byte(0x02, (unsigned char)((sblin >> 8) & 0xFF));
    out_byte(0x83, (unsigned char)((sblin >> 16) & 0xFF));
    out_byte(0x03, (unsigned char)(c & 0xFF));
    out_byte(0x03, (unsigned char)(c >> 8));
    out_byte(0x0A, 0x01);                         /* unmask */
    _enable();
    dsp(0x14); dsp((unsigned char)(c & 0xFF)); dsp((unsigned char)(c >> 8));
}

int main(void)
{
    volatile unsigned long __far *ticks = (volatile unsigned long __far *)MK_FP(0x40, 0x6C);
    union REGS r;
    unsigned int ev;
    unsigned long next;

    log_str(TAG); log_str("begin\n");
    if (!dsp_reset()) { log_str(TAG); log_str("dsp_reset FAIL\n"); }
    opl_init();
    sb_prepare();

    r.w.ax = 0x0013; int86(0x10, &r, &r);
    pal0(0);

    next = *ticks + 36;                           /* 2 s to settle (mode set · the recorder) */
    for (ev = 0; ev < 24; ev++) {
        unsigned int k = ev % 3, f;
        while (*ticks < next) ;
        next += 20;
        wait_retrace_start();
        pal0(63);
        if (k == 0) spk_on(); else if (k == 1) opl_on(); else sb_play();
        for (f = 0; f < 3; f++) wait_retrace_start();     /* 3 white frames ≈ 43 ms */
        pal0(0);
        while (in_byte(0x3DA) & 8) ;
        wait_retrace_start();                             /* ~57 ms — the sound stops */
        if (k == 0) spk_off(); else if (k == 1) opl_off();
        log_str(TAG); log_str("event "); log_dec(ev); log_nl();
    }
    log_str(TAG); log_str("end\n");
    for (;;) ;                                    /* stay on the black screen */
    return 0;
}
