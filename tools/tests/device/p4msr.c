/*
 * tools/tests/device/p4msr.c — the Pentium 4 MSR table (DESIGN-P4-CLASS §5.2 C5 · msr_emu.c g_stored_p4).
 *
 * Machine i845 + pentium4 (2.40 GHz / 100 MHz bus), real mode (CPL 0).  A #GP from RDMSR/WRMSR in real mode
 * vectors through IVT 0Dh: the handler skips the 2-byte instruction and counts (IRQ5, which shares the
 * vector, is masked for the run).
 *
 * Rows (SDM vol 3C Table 35-41):
 *   2Ch EBC_FREQUENCY_ID = ratio 24 << 24 · bus 000b · read-only here ·  2Ah EBC_HARD_POWERON = 0 (straps) ·
 *   2Bh EBC_SOFT_POWERON bits 6:0 R/W ·  17h PLATFORM_ID = 0 ·  1A0h MISC_ENABLE = 1801h, R/W mask 0188275Dh ·
 *   8Bh BIOS_SIGN_ID R/W ·  the P6 L2 block (88h · 116h · 11Eh) · 1E0h · 33h · 50h → #GP.
 *
 * Reports via 0xE9 LOG + 0x8A00 BREAK (test_lib).  TESTTAG "[P4MSR]".
 */
#include <i86.h>
#include <conio.h>
#include "test_lib.h"

unsigned long g_idx, g_lo, g_hi;
extern void rdmsr_(void);
#pragma aux rdmsr_ = "mov ecx, g_idx" "xor eax, eax" "xor edx, edx" 0x0F 0x32 "mov g_lo, eax" "mov g_hi, edx" \
    modify [ax cx dx];
extern void wrmsr_(void);
#pragma aux wrmsr_ = "mov ecx, g_idx" "mov eax, g_lo" "mov edx, g_hi" 0x0F 0x30 modify [ax cx dx];

static volatile unsigned g_gp;
static unsigned char h_gp[16];
static unsigned long old_0d;

/* push bp · mov bp,sp · add word [bp+2],2 · inc word cs:[g_gp] · pop bp · iret */
static void make_gp_handler(void)
{
    int n = 0;
    h_gp[n++] = 0x55; h_gp[n++] = 0x89; h_gp[n++] = 0xE5;
    h_gp[n++] = 0x83; h_gp[n++] = 0x46; h_gp[n++] = 0x02; h_gp[n++] = 0x02;
    h_gp[n++] = 0x2E; h_gp[n++] = 0xFF; h_gp[n++] = 0x06;
    h_gp[n++] = (unsigned char)(unsigned)&g_gp; h_gp[n++] = (unsigned char)((unsigned)&g_gp >> 8);
    h_gp[n++] = 0x5D; h_gp[n++] = 0xCF;
}

#define TAG "[P4MSR] "
static int g_fail;
static void row(const char *k, unsigned long got, unsigned long want)
{
    log_str(TAG); log_str(k); log_str(" got="); log_hex32(got); log_str(" want="); log_hex32(want);
    log_char(' '); log_pass(got == want); log_nl();
    if (got != want) g_fail++;
}

static unsigned rd(unsigned long idx) { unsigned g0 = g_gp; g_idx = idx; rdmsr_(); return g_gp - g0; }
static unsigned wr(unsigned long idx, unsigned long lo, unsigned long hi)
{ unsigned g0 = g_gp; g_idx = idx; g_lo = lo; g_hi = hi; wrmsr_(); return g_gp - g0; }

static void gp_row(const char *k, unsigned long idx)
{
    unsigned r = rd(idx), w = wr(idx, 0, 0);
    row(k, (unsigned long)(r * 16u + w), 0x11);      /* read #GP · write #GP */
}

int main(void)
{
    volatile unsigned long far *ivt = (volatile unsigned long far *)MK_FP(0, 0);
    unsigned char imr = (unsigned char)inp(0x21);

    log_str(TAG); log_str("begin\n");
    make_gp_handler();
    outp(0x21, (unsigned char)(imr | 0x20));          /* IRQ5 off — vector 0Dh is #GP for this run */
    _disable(); old_0d = ivt[0x0D]; ivt[0x0D] = ((unsigned long)read_ds() << 16) | (unsigned)h_gp; _enable();

    row("2c.gp", rd(0x2C), 0);
    row("2c.lo", g_lo, 0x18000000UL);                /* 2.40 GHz / 100 MHz = 24 · bus 000b */
    row("2c.hi", g_hi, 0);
    wr(0x2C, 0x00010000UL, 0); rd(0x2C);
    row("2c.ro", g_lo, 0x18000000UL);

    row("2a.gp", rd(0x2A), 0);
    row("2a", g_lo | g_hi, 0);
    row("17.gp", rd(0x17), 0);
    row("17", g_lo | g_hi, 0);

    row("2b.gp", rd(0x2B), 0);
    row("2b.reset", g_lo, 0);
    wr(0x2B, 0xFFFFFFFFUL, 0xFFFFFFFFUL); rd(0x2B);
    row("2b.rw", g_lo, 0x7F);
    row("2b.rw.hi", g_hi, 0);
    wr(0x2B, 0, 0);

    row("1a0.gp", rd(0x1A0), 0);
    row("1a0.reset", g_lo, 0x1801);
    row("1a0.reset.hi", g_hi, 0);
    wr(0x1A0, 0xFFFFFFFFUL, 0xFFFFFFFFUL); rd(0x1A0);
    row("1a0.rw", g_lo, 0x01883F5DUL);              /* RW 0188275Dh | RO 1800h */
    row("1a0.rw.hi", g_hi, 0);
    wr(0x1A0, 0x1801, 0);

    row("8b.wr.gp", wr(0x8B, 0, 0), 0);
    rd(0x8B);
    row("8b.lo", g_lo, 0);

    gp_row("88.gp", 0x88);
    gp_row("116.gp", 0x116);
    gp_row("11e.gp", 0x11E);
    gp_row("1e0.gp", 0x1E0);
    gp_row("33.gp", 0x33);
    gp_row("50.gp", 0x50);

    _disable(); ivt[0x0D] = old_0d; _enable();
    outp(0x21, imr);
    log_str(TAG); log_str("end fail="); log_dec(g_fail); log_nl();
    halt_guest();
    return 0;
}
