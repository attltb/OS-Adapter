/*
 * tools/tests/device/m13bench.c
 *
 * Mode 13h write throughput — the number behind the migration's one cost.
 *
 * Standard-VGA chain-4 cannot keep a directly mapped aperture once VRAM is
 * stored the way the hardware stores it (see vlayout.c: the plane offset is
 * a&~3, not a>>2), so mode 13h writes now go through the trap into the
 * interleaved engine.  That is a real cost and the point of this file is to
 * say how large it is instead of guessing.
 *
 * Two phases, because they hit different paths:
 *   byte  — a C store loop, one guest write per pixel
 *   movsw — REP MOVSW, which the JIT can carry in bulk; this is what actual
 *           games use to blit a frame, so it is the number that matters most
 *
 * Timing is the BIOS tick at 0040:006C (18.2 Hz).  Ticks are coarse, so each
 * phase repeats until the count is worth reading.  Compare the same binary
 * across two builds — the absolute number means nothing on its own.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[M13BENCH] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

/* REP MOVSW into A000:0000 from a near buffer — the blit shape games use. */
extern void blit_words(void __near *src, unsigned int words);
#pragma aux blit_words =        \
    "push es"                   \
    "push di"                   \
    "mov ax, 0A000h"            \
    "mov es, ax"                \
    "xor di, di"                \
    "rep movsw"                 \
    "pop di"                    \
    "pop es"                    \
    parm [si] [cx] modify [si di cx ax es];

static char rep[8192];   /* band lines tripled the report; 3K silently truncated the FILE copy (the oracle channel) while our log kept everything, so the two axes disagreed on row COUNT */
static unsigned int rep_n;
static void emit(char c) { log_char(c); if (rep_n < sizeof rep - 1) rep[rep_n++] = c; }
static void say(const char *s) { while (*s) emit(*s++); }
static void nl(void) { emit('\n'); }
static void hex(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}
static void dec(unsigned long v)
{
    char b[12]; int n = 0;
    if (!v) { emit('0'); return; }
    while (v) { b[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n) emit(b[--n]);
}
static void flush_screen(void)
{
    unsigned int i;
    for (i = 0; i < rep_n; i++) { if (rep[i] == '\n') dos_putch('\r'); dos_putch(rep[i]); }
}

static unsigned long ticks(void)
{
    /* 0040:006C, incremented by INT 8 at 18.2 Hz.  Read the low dword; a
     * midnight rollover during a benchmark is not a case worth handling. */
    return *(volatile unsigned long far *)MK_FP(0x0040, 0x006C);
}

#define SCREEN_BYTES 64000u
#define FRAMES       200u

static unsigned char buf[1024];

int main(void)
{
    unsigned long t0, t1;
    unsigned int f, i, k;

    say(TAG); say("begin"); nl();

    for (i = 0; i < sizeof buf; i++)
        buf[i] = (unsigned char)((i * 7u) | 1u);

    int10_set_mode(0x13);

    /* Phase 1 — per-byte stores. */
    t0 = ticks();
    for (f = 0; f < FRAMES; f++)
        for (i = 0; i < SCREEN_BYTES; i++)
            *(unsigned char far *)MK_FP(0xA000, i) = (unsigned char)(i + f);
    t1 = ticks();
    say(TAG); say("byte  "); dec(FRAMES); say(" frames = ");
    dec(t1 - t0); say(" ticks"); nl();

    /* Phase 2 — REP MOVSW, 1 KB at a time to cover the whole screen. */
    t0 = ticks();
    for (f = 0; f < FRAMES; f++)
        for (k = 0; k < SCREEN_BYTES / sizeof buf; k++)
            blit_words(buf, sizeof buf / 2u);
    t1 = ticks();
    say(TAG); say("movsw "); dec(FRAMES); say(" frames = ");
    dec(t1 - t0); say(" ticks"); nl();

    say(TAG); say("end"); nl();
    int10_set_mode(0x03);
    flush_screen();
    return 0;
}
