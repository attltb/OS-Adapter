/*
 * tools/tests/exitrate.c — EXITRATE.COM: what one port read costs the guest, measured by the guest.
 *
 * For each port in the list, runs `in al, dx` in blocks of 1000 until 91 BIOS ticks (0040:006C,
 * ≈ 5 s) have passed, starting on a tick edge, and reports the reads per second and the
 * nanoseconds per read on 0xE9 and on DOS stdout:
 *
 *   [EXITRATE] port=06F0 reads=1234000 per_s=246800 ns=4052
 *
 * Under a hypervisor each read is one VM exit to wherever that port lives, so the same program on
 * two VMMs compares their exit round trip (docs/cpu/BENCH-COMPARISON.md §exit-cost).  06F0 is
 * unclaimed on our machines and QEMU's — the cheapest answer each VMM has (0xFF).  The BIOS tick is
 * the guest clock — check the run's clock first (bench-app.sh's tick ratio).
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

/* mov cx, 1000 ; l: in al, dx ; loop l */
extern void in_1000(unsigned int port);
#pragma aux in_1000 =                   \
    "db 0xB9, 0xE8, 0x03"               \
    "db 0xEC"                           \
    "db 0xE2, 0xFD"                     \
    parm [dx] modify exact [ax cx];

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

static void both(char c) { log_char(c); dos_putch(c); }
static void both_str(const char *s) { while (*s) both(*s++); }
static void both_hex16(unsigned int v)
{ int sh; for (sh = 12; sh >= 0; sh -= 4) both("0123456789ABCDEF"[(v >> sh) & 0xFu]); }
static void both_dec(unsigned long v)
{ char t[12]; int k = 0; do { t[k++] = (char)('0' + v % 10ul); v /= 10ul; } while (v);
  while (k) both(t[--k]); }

#define TICKS 91u                                   /* 91 × 65536 / 1193182 s = 4.998 s */

static void one(unsigned int port)
{
    unsigned long blocks = 0, per_s, ns;
    unsigned int t0, t;
    t0 = peek_bda16(0x6c);
    while ((t = peek_bda16(0x6c)) == t0) ;
    while ((unsigned int)(peek_bda16(0x6c) - t) < TICKS) { in_1000(port); blocks++; }
    per_s = blocks * 1000ul / 5ul;                  /* ≈ (4.998 s) */
    ns = blocks ? 4998000ul / blocks : 0;           /* 4.998e9 ns / (blocks × 1000) */
    both_str("[EXITRATE] port="); both_hex16(port);
    both_str(" reads="); both_dec(blocks * 1000ul);
    both_str(" per_s="); both_dec(per_s);
    both_str(" ns="); both_dec(ns);
    log_nl(); dos_putch('\r'); dos_putch('\n');
}

int main(void)
{
    one(0x6F0);
    one(0x608);
    one(0x6F0);
    return 0;
}
