/*
 * tools/tests/tscrate.c — TSCRATE.COM: the guest TSC rate, measured by the guest.
 *
 * Counts RDTSC across 91 BIOS ticks (0040:006C, 18.2065 Hz ≈ 5 s) starting on a
 * tick edge, and reports the rate in kHz on 0xE9 and on DOS stdout:
 *
 *   [TSCRATE] ticks=91 tsc=000000003B9ACA00 khz=200000
 *
 * The guest TSC is scaled to the modelled part's clock (docs/cpu/DESIGN-GUEST-TSC.md),
 * so on either engine this must print that clock (PPro 200 → ~200000), not the
 * host's.  Needs a TSC (Pentium+) and CR4.TSD clear — true under DOS and EMM386.
 */
#include "test_lib.h"

extern unsigned int peek_bda16(unsigned int off);
#pragma aux peek_bda16 =  \
    "push es"             \
    "mov  ax, 0x40"       \
    "mov  es, ax"         \
    "mov  ax, es:[bx]"    \
    "pop  es"             \
    parm [bx] value [ax] modify exact [ax];

/* rdtsc ; mov [bx],eax ; mov [bx+4],edx — Watcom 16-bit has no 32-bit registers,
 * so the 64-bit result goes straight to memory. */
extern void rdtsc_to(unsigned long *out);
#pragma aux rdtsc_to =                  \
    "db 0x0F, 0x31"                     \
    "db 0x66, 0x89, 0x07"               \
    "db 0x66, 0x89, 0x57, 0x04"         \
    parm [bx] modify exact [ax dx];

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

static void both(char c) { log_char(c); dos_putch(c); }
static void both_str(const char *s) { while (*s) both(*s++); }
static void both_hex32(unsigned long v)
{ int sh; for (sh = 28; sh >= 0; sh -= 4) both("0123456789ABCDEF"[(unsigned int)((v >> sh) & 0xFu)]); }
static void both_dec(unsigned long v)
{ char t[12]; int k = 0; do { t[k++] = (char)('0' + v % 10ul); v /= 10ul; } while (v);
  while (k) both(t[--k]); }

#define TICKS 91u

int main(void)
{
    unsigned long a[2], b[2], dlo, dhi, khz;
    unsigned int t0, t;

    t0 = peek_bda16(0x6c);
    while ((t = peek_bda16(0x6c)) == t0) ;          /* align to a tick edge */
    rdtsc_to(a);
    while ((unsigned int)(peek_bda16(0x6c) - t) < TICKS) ;
    rdtsc_to(b);

    dlo = b[0] - a[0];
    dhi = b[1] - a[1] - (b[0] < a[0] ? 1ul : 0ul);
    /* kHz = delta / (TICKS × 65536 / 1193182 s) / 1000 = delta × 1193182 / (TICKS × 65536 × 1000).
     * delta < 2^32 for any clock under ~850 MHz over 5 s; above that report 0. */
    khz = 0;
    if (dhi == 0) {
        unsigned long q = dlo / (TICKS * 65536ul / 64ul);      /* dlo / 93184           */
        khz = q * 18643ul / 1000ul;                            /* × 1193182/64000 ≈ 18.643 (32-bit safe) */
    }

    both_str("[TSCRATE] ticks="); both_dec(TICKS);
    both_str(" tsc="); both_hex32(dhi); both_hex32(dlo);
    both_str(" khz="); both_dec(khz);
    log_nl(); dos_putch('\r'); dos_putch('\n');
    return 0;
}
