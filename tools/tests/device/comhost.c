/*
 * tools/tests/device/comhost.c
 *
 * COM1 wired to a serial port of the host (docs/device/DESIGN-SERIAL-LPT.md §9).  The other end of
 * the wire is tools/com-host-test.py: each phase starts with one letter from here, which asks the
 * peer for its part.  What the peer received it judges itself; what we received is judged here.
 *
 *   L  lines: the peer end holds CTS/DSR/DCD (a tty without lines counts as a cable with them tied)
 *   A  4096 bytes in, polled, FIFO on     B  4096 out, polled, 16 per THRE
 *   C  4096 in by interrupt, FIFO 14      D  1024 in by interrupt, no FIFO (8250 style)
 *   E  4096 out by THRE interrupt         F  2400 baud, 2 stop bits
 *   Z  done
 *
 * Bytes arrive in host-sized batches, far more than a FIFO: an overrun here is a passthrough that
 * does not wait for the guest.  Interrupt data goes to segment 7000h (free on a DOS with nothing loaded).
 */
#include <i86.h>
#include "test_lib.h"

#define TAG  "[COMHOST] "
#define BASE 0x3F8
#define VEC  0x0C
#define BUFSEG 0x7000u
/* control words above the data, in the same segment (the handler has no DS) */
#define W_N    0x4000u          /* bytes done */
#define W_WANT 0x4002u
#define W_LSR  0x4004u          /* error bits seen */
#define W_TX   0x4006u          /* 1 = this phase sends */
#define FW(o) (*(volatile unsigned int __far *)MK_FP(BUFSEG, (o)))
#define FB(o) (*(volatile unsigned char __far *)MK_FP(BUFSEG, (o)))

static int g_pass, g_fail;
static void chk(const char *what, unsigned int got, unsigned int want)
{
    log_str(TAG); log_str(what); log_str(" got="); log_hex16(got); log_str(" want="); log_hex16(want);
    log_str(" "); log_pass(got == want); log_nl();
    if (got == want) g_pass++; else g_fail++;
}
static unsigned char pat(unsigned int i) { return (unsigned char)(i * 7 + (i >> 8)); }
static unsigned int ticks(void) { return *(volatile unsigned int __far *)MK_FP(0x40, 0x6C); }

extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs =       \
    "xor bh, bh" "shl bx, 1" "shl bx, 1" "cli" "push ds" "xor cx, cx" "mov ds, cx" \
    "mov si, [bx]" "mov di, [bx+2]" "mov [bx], ax" "mov [bx+2], cs" "pop ds" "sti" \
    parm [bl] [ax] value [di si] modify [bx cx si di];

void __interrupt __far com_isr(void)
{
    unsigned char iir;
    unsigned int k;
    while (!((iir = in_byte(BASE + 2)) & 1)) {
        switch (iir & 0x0E) {
        case 0x06: FW(W_LSR) |= in_byte(BASE + 5) & 0x1E; break;
        case 0x0C:
        case 0x04:
            FB(FW(W_N) & 0x3FFF) = in_byte(BASE);
            FW(W_N)++;
            break;
        case 0x02:
            for (k = 0; k < 16 && FW(W_N) < FW(W_WANT); k++) {
                out_byte(BASE, (unsigned char)(FW(W_N) * 7 + (FW(W_N) >> 8)));
                FW(W_N)++;
            }
            if (FW(W_N) >= FW(W_WANT)) out_byte(BASE + 1, 0);
            break;
        default: (void)in_byte(BASE + 6);
        }
    }
    out_byte(0x20, 0x20);
}

static void setup(unsigned int div, unsigned char lcr, unsigned char fcr)
{
    out_byte(BASE + 1, 0);
    out_byte(BASE + 3, 0x80);
    out_byte(BASE + 0, (unsigned char)div);
    out_byte(BASE + 1, (unsigned char)(div >> 8));
    out_byte(BASE + 3, lcr);
    out_byte(BASE + 2, fcr);
    out_byte(BASE + 4, 0x0B);
}
static void put(unsigned char c) { while (!(in_byte(BASE + 5) & 0x20)) ; out_byte(BASE, c); }

static void isr_phase(const char *what, unsigned char letter, unsigned int want, unsigned char fcr, unsigned char ier)
{
    unsigned int t, i, bad = 0;
    char l[24];
    setup(1, 0x03, fcr);
    FW(W_N) = 0; FW(W_WANT) = want; FW(W_LSR) = 0;
    put(letter);
    while (!(in_byte(BASE + 5) & 0x40)) ;
    out_byte(BASE + 1, ier);
    for (t = ticks(); FW(W_N) < want && ticks() - t < 180; ) ;
    out_byte(BASE + 1, 0);
    if (ier & 1) for (i = 0; i < want; i++) if (FB(i) != pat(i)) bad++;
    for (i = 0; what[i] && i < 12; i++) l[i] = what[i];
    l[i] = '.'; l[i + 2] = 0;
    l[i + 1] = 'n'; chk(l, FW(W_N), want);
    l[i + 1] = 'e'; chk(l, FW(W_LSR), 0);
    l[i + 1] = 'b'; chk(l, bad, 0);
}

void main(void)
{
    unsigned int i, t, bad = 0, err = 0, low = 0;
    unsigned char s;

    log_str(TAG "begin"); log_nl();
    install_ivt_cs(VEC, (unsigned int)com_isr);
    out_byte(0x21, (unsigned char)(in_byte(0x21) & ~0x10));
    setup(1, 0x03, 0xC7);

    for (t = ticks(); (in_byte(BASE + 6) & 0xB0) != 0xB0 && ticks() - t < 91; ) ;
    chk("lines", in_byte(BASE + 6) & 0xB0, 0xB0);

    put('A');
    for (i = 0, t = ticks(); i < 4096 && ticks() - t < 180; ) {
        s = in_byte(BASE + 5);
        if (s & 0x1E) err++;
        if (s & 1) { if (in_byte(BASE) != pat(i)) bad++; i++; }
    }
    chk("poll.n", i, 4096); chk("poll.e", err, 0); chk("poll.b", bad, 0);

    put('B');
    for (i = 0; i < 4096; ) {
        while (!(in_byte(BASE + 5) & 0x20)) low++;
        for (s = 0; s < 16; s++, i++) out_byte(BASE, pat(i));
    }
    while (!(in_byte(BASE + 5) & 0x40)) ;
    log_str(TAG "thre.low="); log_hex16(low); log_nl();

    isr_phase("irq14", 'C', 4096, 0xC7, 0x05);
    isr_phase("irq1", 'D', 1024, 0x00, 0x05);
    isr_phase("irqtx", 'E', 4096, 0xC7, 0x02);

    while (!(in_byte(BASE + 5) & 0x40)) ;
    for (t = ticks(); ticks() - t < 9; ) ;
    setup(48, 0x07, 0xC7);
    put('F');
    while (!(in_byte(BASE + 5) & 0x40)) ;
    for (t = ticks(); ticks() - t < 9; ) ;
    setup(1, 0x03, 0xC7);
    put('Z');
    while (!(in_byte(BASE + 5) & 0x40)) ;

    log_str(TAG "pass="); log_hex16(g_pass); log_str(" fail="); log_hex16(g_fail); log_nl();
    log_str(TAG "end"); log_nl();
    out_word(0x8A00, 0x8AE0);
}
