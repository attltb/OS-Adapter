/*
 * tools/tests/device/sb16cmd.c
 *
 * SB16 DSP command rows from docs/device/CONFORMANCE-SB16.md that a game can
 * trip over without any audio being compared.  Built as DOS .COM like
 * sb16rate.c (same fixture rule).
 *
 *   f2_irq8    F2h raises the 8-bit source (82h bit 0) and leaves NO byte in
 *              the read buffer (22Eh bit 7 = 0) — X13.  22Eh read acks it.
 *   f3_irq16   F3h raises the 16-bit source (82h bit 1), 22Fh acks it — X14.
 *   uart_midi  34h UART mode: 90h 3Ch 7Fh written to 22Ch are MIDI bytes, so
 *              the 8237 channel must not move (90h would start a transfer);
 *              a reset leaves UART mode with 0xAA and E1h answers again — D12.
 *   blk256_rate 256-sample auto-init blocks at 22050: block IRQs at the
 *              sample clock, 38 in 8 BIOS ticks — A5 (small blocks).
 *   pause_keep 80h during an auto-init stream: one 8-bit IRQ for the pause,
 *              then the stream's own block IRQs carry on — D27.
 *
 * Rows print as  [SB16CMD] <name>=... PASS|FAIL  for the 3-way diff.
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
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) ; }

static int dsp_w(unsigned char v)
{
    unsigned long n = 0x10000UL;
    while (n--) if (!(in_byte(SB_WRITE) & 0x80)) { out_byte(SB_WRITE, v); return 1; }
    return 0;
}

static int dsp_r(void)
{
    unsigned long n = 0x10000UL;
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

static unsigned char mix_r(unsigned char i) { out_byte(SB_MIXI, i); return in_byte(SB_MIXD); }

/* 16 KB: an 8 KB window inside it never crosses a 64 KB line. */
static unsigned char pool[16384];
static unsigned long buf_lin;
#define BUF_BYTES 8192u

static void pick_buf(void)
{
    unsigned long a = ((unsigned long)read_ds() << 4) + (unsigned int)pool;
    if ((a >> 16) != ((a + BUF_BYTES - 1) >> 16)) a = (a + 0xFFFFUL) & ~0xFFFFUL;
    buf_lin = a;
}

static void fill8(void)
{
    unsigned char __far *p = MK_FP((unsigned int)(buf_lin >> 4), (unsigned int)(buf_lin & 15));
    unsigned int i;
    for (i = 0; i < BUF_BYTES; i++) p[i] = 0x80;
}

/* 8237 ch1 auto-init read over the whole buffer. */
static void dma8_auto(void)
{
    unsigned int a = (unsigned int)(buf_lin & 0xFFFF), c = BUF_BYTES - 1;
    _disable();
    out_byte(0x0A, 0x05); out_byte(0x0C, 0); out_byte(0x0B, 0x59);
    out_byte(0x02, a & 0xFF); out_byte(0x02, a >> 8); out_byte(0x83, (unsigned char)(buf_lin >> 16));
    out_byte(0x03, c & 0xFF); out_byte(0x03, c >> 8); out_byte(0x0A, 0x01);
    _enable();
}

static unsigned int dma8_count(void)
{
    unsigned int lo, hi;
    _disable();
    out_byte(0x0C, 0);
    lo = in_byte(0x03); hi = in_byte(0x03);
    _enable();
    return lo | (hi << 8);
}

#define TAG "[SB16CMD] "

static void row(const char *name) { log_str(TAG); log_str(name); log_char('='); }

int main(void)
{
    unsigned long saved;
    unsigned int  i0, c0, c1;
    unsigned char r82a, r82b, st;
    int           v;

    log_str(TAG); log_str("begin\n");
    if (!dsp_reset()) { log_str(TAG); log_str("reset=FAIL\n"); goto done; }
    pick_buf();
    *(unsigned int __far *)MK_FP(CNT_SEG, CNT_OFF) = 0;
    saved = install_ivt_cs(IRQ5_VECTOR, (unsigned int)sb_isr);

    /* ===== F2h / F3h — polled, IRQ5 masked at the PIC ===== */
    out_byte(0x21, in_byte(0x21) | 0x20);
    dsp_reset();
    dsp_w(0xF2);
    wait_ticks(1);
    r82a = mix_r(0x82);
    st   = in_byte(SB_RSTAT);                         /* reads bit 7 AND acks the 8-bit source */
    r82b = mix_r(0x82);
    dsp_w(0xE1);
    v = dsp_r();
    row("f2_irq8"); log_str("r82="); log_hex8(r82a); log_str(" rstat="); log_hex8(st);
    log_str(" after_ack="); log_hex8(r82b); log_str(" e1="); log_hex8((unsigned char)v); log_char(' ');
    log_pass((r82a & 0x01) && !(st & 0x80) && !(r82b & 0x01) && v == 0x04); log_nl();
    (void)dsp_r();                                    /* E1h minor byte */

    dsp_reset();
    dsp_w(0xF3);
    wait_ticks(1);
    r82a = mix_r(0x82);
    (void)in_byte(SB_ACK16);
    r82b = mix_r(0x82);
    row("f3_irq16"); log_str("r82="); log_hex8(r82a); log_str(" after_ack="); log_hex8(r82b); log_char(' ');
    log_pass((r82a & 0x02) && !(r82b & 0x02)); log_nl();

    /* ===== 34h UART: written bytes are MIDI, not commands ===== */
    fill8();
    dsp_reset();
    dma8_auto();
    dsp_w(0x41); dsp_w(0x56); dsp_w(0x22);           /* 22050, in case 90h starts anything */
    dsp_w(0x34);
    dsp_w(0x90); dsp_w(0x3C); dsp_w(0x7F);           /* note on — 90h is also «high-speed DMA» */
    c0 = dma8_count();
    wait_ticks(4);                                    /* ~220 ms */
    c1 = dma8_count();
    dsp_w(0x80); dsp_w(0x3C); dsp_w(0x00);           /* note off */
    v = dsp_reset();
    dsp_w(0xE1);
    row("uart_midi"); log_str("count0="); log_hex16(c0); log_str(" count1="); log_hex16(c1);
    log_str(" reset_aa="); log_dec((unsigned int)v);
    i0 = (unsigned int)dsp_r();
    log_str(" e1="); log_hex8((unsigned char)i0); log_char(' ');
    log_pass(c0 == c1 && v == 1 && i0 == 0x04); log_nl();
    (void)dsp_r();
    out_byte(0x0A, 0x05);                             /* mask ch1 */

    /* ===== A5: 256-sample blocks at 22050 = one IRQ per 11.6 ms ===== */
    out_byte(0x21, in_byte(0x21) & ~0x20);
    fill8();
    dsp_reset();
    dma8_auto();
    dsp_w(0xD1);
    dsp_w(0x41); dsp_w(0x56); dsp_w(0x22);
    dsp_w(0xC6); dsp_w(0x00); dsp_w(0xFF); dsp_w(0x00);
    i0 = irqs();
    { unsigned long t0 = ticks(); while ((unsigned int)(irqs() - i0) < 2 && ticks() - t0 < 18) ; }
    i0 = irqs();
    wait_ticks(8);
    c0 = irqs() - i0;
    dsp_w(0xDA);
    dsp_reset();
    out_byte(0x0A, 0x05);
    row("blk256_rate"); log_str("irqs="); log_dec(c0); log_str(" exp=38 "); log_char(' ');
    log_pass(c0 >= 33 && c0 <= 43); log_nl();

    /* ===== 80h pause inside an auto-init stream ===== */
    fill8();
    dsp_reset();
    dma8_auto();
    dsp_w(0xD1);
    dsp_w(0x41); dsp_w(0x56); dsp_w(0x22);           /* 22050 */
    dsp_w(0xC6); dsp_w(0x00); dsp_w(0xFF); dsp_w(0x07);   /* 2048-sample blocks, ~93 ms (big: A5 apart) */
    i0 = irqs();
    { unsigned long t0 = ticks(); while ((unsigned int)(irqs() - i0) < 2 && ticks() - t0 < 18) ; }
    dsp_w(0x80); dsp_w(0x99); dsp_w(0x08);           /* 0x899+1 = 2202 samples ≈ 100 ms */
    i0 = irqs();
    wait_ticks(8);                                    /* ~440 ms: pause IRQ + ~3-4 blocks (old code: pause IRQ only) */
    c0 = irqs() - i0;
    dsp_w(0xDA);
    dsp_reset();
    out_byte(0x0A, 0x05);
    row("pause_keep"); log_str("irqs_after="); log_dec(c0); log_char(' ');
    log_pass(c0 >= 3); log_nl();

    out_byte(0x21, in_byte(0x21) | 0x20);
    restore_ivt(IRQ5_VECTOR, saved);
done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
