/*
 * tools/tests/pmttest.c
 *
 * OS Adapter Layer 2 scenario S15 — ACPI PM Timer (PIIX4 ACPI fn 3,
 * 24-bit counter, nominal 3.579545 MHz).
 *
 * Built as DOS .COM via OpenWatcom tiny model.  Same FDAUTO.BAT-
 * injection fixture pattern as S8..S14.  Canonical backend per
 * docs/device/DESIGN-DISK-BACKEND.md.
 *
 * Name fits FAT 8.3 (pmttest = 7 chars).  pmtmrtest (9 chars) would
 * route through an LFN short alias (PMTMRT~1.COM) that FreeDOS 1.4
 * command.com can't execute from the long-name path FDAUTO.BAT injects.
 *
 * What's verified:
 *   Phase A — PCI BIOS find 8086:7113 (PIIX4 ACPI fn 3) → PMBA at
 *             config 0x40, low 16 bits, mask ~0x3F.  PM_TMR I/O port
 *             = PMBA + 0x08.
 *   Phase B — Monotonicity over 64 rapid samples.  Bin pairwise
 *             transitions into strict-inc / equal / wrap (high-side
 *             rollover) / backward (impossible).  Expected: backward=0.
 *   Phase C — Frequency cross-checked against CMOS RTC seconds: align
 *             to an RTC second edge, sample PM_TMR, wait exactly one
 *             RTC second, sample again.  Delta computed with 24-bit
 *             modular subtraction so a wrap mid-window doesn't poison
 *             the result.  Tolerance ±5% around 3,579,545.
 *
 * 3-way comparison notes:
 *   PMBA value differs across axes (SeaBIOS picks 0x600 on ours, QEMU
 *   reports its own assignment, Bochs another).  Normalize the
 *   `pmbase=`/`port=` line in the diff.  Raw sample values also differ
 *   (TSC base + boot duration vary).  The PASS/FAIL verdicts and the
 *   transition-bin counts (Phase B) + delta-vs-tolerance (Phase C) are
 *   what's directly comparable.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * Port + register constants.
 * =====================================================================
 */

#define CMOS_INDEX     0x70
#define CMOS_DATA      0x71

#define PIIX4_ACPI_VID 0x8086
#define PIIX4_ACPI_DID 0x7113
#define PMBA_CFG_LO    0x40        /* low half of 32-bit PMBA register */
#define PMBA_CFG_HI    0x42        /* high half (mostly reserved on PIIX4) */
#define PMBA_ADDR_MASK 0xFFC0u     /* ~0x3F per PIIX4 datasheet */
#define PMREGMISC_CFG  0x80        /* PIIX_PMREGMISC: bit 0 = PM I/O decode en */
#define PM_TMR_OFFSET  0x08

/* =====================================================================
 * Port I/O — in_byte / in_word (test_lib provides out_byte / out_word).
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

/* 32-bit IN — required for Bochs's PIIX4 ACPI PM_TMR which decodes
 * 32-bit access only (acpi_pm_iomask[8] = 4 in tools/bochs/iodev/acpi.cc).
 * Our + native QEMU emulations are more lenient (byte/word OK).  Hand-
 * assembled because OpenWatcom 16-bit pragma aux can't name 32-bit
 * regs directly; raw opcodes carry the 66h operand-size prefix:
 *   66 ED            in  eax, dx
 *   66 89 C2         mov edx, eax       (copy full 32 bits to EDX)
 *   66 C1 EA 10      shr edx, 16        (DX now = high 16 of EAX)
 * Return convention `unsigned long → DX:AX` then lands: AX still has
 * low 16 of EAX, DX has high 16.  Upper-half of EAX is clobbered but
 * not used. */
extern unsigned long in_dword(unsigned int port);
#pragma aux in_dword =                                  \
    "db 66h, 0EDh"          /* in eax, dx */            \
    "db 66h, 089h, 0C2h"    /* mov edx, eax */          \
    "db 66h, 0C1h, 0EAh, 010h" /* shr edx, 16 */        \
    parm [dx]                                           \
    value [dx ax]                                       \
    modify [ax dx];

/* =====================================================================
 * PCI BIOS — INT 1Ah AH=B1h.  Same B102h/B109h calls as ne2ktest.
 * Avoids the 32-bit B10Ah variant: PIIX4's PMBA is at config 0x40
 * (low half) — the high half at 0x42 is reserved zeros for the
 * address field, so the I/O base fits inside a single 16-bit fetch.
 * =====================================================================
 */

extern unsigned int pci_find(unsigned int vendor, unsigned int device);
#pragma aux pci_find =      \
    "xor si, si"            \
    "mov ax, 0B102h"        \
    "int 1Ah"               \
    "jc pnf"                \
    "mov ax, bx"            \
    "jmp ppd"               \
"pnf:"                       \
    "mov ax, 0FFFFh"        \
"ppd:"                       \
    parm [dx] [cx]          \
    value [ax]              \
    modify [bx cx si];

extern unsigned int pci_read16(unsigned int bdf, unsigned int reg);
#pragma aux pci_read16 =    \
    "mov ax, 0B109h"        \
    "int 1Ah"               \
    "mov ax, cx"            \
    parm [bx] [di]          \
    value [ax]              \
    modify [bx cx];

/* B10Bh = Write Configuration Byte.  BX=bdf, DI=reg, CL=value. */
extern void pci_write8(unsigned int bdf, unsigned int reg, unsigned char val);
#pragma aux pci_write8 =    \
    "mov ax, 0B10Bh"        \
    "int 1Ah"               \
    parm [bx] [di] [cl]     \
    modify [ax bx];

/* =====================================================================
 * PM Timer read — single 32-bit IN.  Atomic by construction, so the
 * high-side latch retry that a 2×16-bit pattern would need is gone.
 * Only the low 24 bits are valid per ACPI spec; bits 31:24 are zero
 * on PIIX4 and we don't mask them here (caller pairwise comparisons
 * see them too — same on every axis).
 * =====================================================================
 */

static unsigned long pmtmr_read(unsigned int port)
{
    return in_dword(port);
}

/* =====================================================================
 * CMOS RTC seconds — same UIP-poll pattern as S12 pittest.
 * =====================================================================
 */

static unsigned char cmos_read(unsigned char reg)
{
    out_byte(CMOS_INDEX, reg | 0x80);
    return in_byte(CMOS_DATA);
}

static unsigned char rtc_seconds(void)
{
    while (cmos_read(0x0A) & 0x80) { /* spin UIP */ }
    return cmos_read(0x00);
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[PMTTEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * main
 * =====================================================================
 */

#define MONO_SAMPLES   64

int main(void)
{
    unsigned int  bdf;
    unsigned int  pmba_lo;
    unsigned int  pmbase, pm_tmr_port;
    unsigned long samples[MONO_SAMPLES];
    unsigned int  i;
    unsigned int  inc_strict = 0, equal = 0, wrap = 0, backward = 0;
    unsigned char s0, s1, s2;
    unsigned long pm_start, pm_end, delta;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — discover PIIX4 ACPI fn 3 + PMBA ===== */

    bdf = pci_find(PIIX4_ACPI_VID, PIIX4_ACPI_DID);
    log_tag("pci_acpi"); log_str("bdf=");
    if (bdf == 0xFFFF) {
        log_str("none FAIL\n");
        goto cleanup;
    }
    log_hex16(bdf);
    log_str(" vid_did="); log_hex16(PIIX4_ACPI_VID);
    log_char(':');        log_hex16(PIIX4_ACPI_DID);
    log_str(" PASS\n");

    pmba_lo = pci_read16(bdf, PMBA_CFG_LO);
    pmbase  = pmba_lo & PMBA_ADDR_MASK;
    pm_tmr_port = pmbase + PM_TMR_OFFSET;
    log_tag("pmba_lo"); log_str("="); log_hex16(pmba_lo); log_nl();
    log_tag("pmbase");  log_str("=");  log_hex16(pmbase);
    log_str(" pm_tmr_port="); log_hex16(pm_tmr_port);
    log_str(" "); log_pass(pmbase != 0 && pmbase != 0xFFC0); log_nl();

    if (pmbase == 0 || pmbase == 0xFFC0) goto cleanup;

    /* Enable PM I/O decode (PIIX_PMREGMISC bit 0).  Idempotent — SeaBIOS
     * sets this on our + native axes during pci_setup, but BIOS-bochs
     * doesn't (Bochs uses its own BIOS, not SeaBIOS), so PM_TMR reads
     * fall through to 0xFFFFFFFF without this poke.  Writing 0x01 directly
     * keeps the test BIOS-agnostic — we're testing the PIIX4 PM Timer
     * emulation, not the BIOS init sequence.  Log the read-back so a
     * stuck enable bit (BIOS variant that intercepts cfg writes) shows
     * up explicitly in the 3-way diff. */
    {
        unsigned int rb_before, rb_after;
        rb_before = pci_read16(bdf, PMREGMISC_CFG) & 0xFF;
        pci_write8(bdf, PMREGMISC_CFG, 0x01);
        rb_after  = pci_read16(bdf, PMREGMISC_CFG) & 0xFF;
        log_tag("pmregmisc"); log_str("before=");
        log_hex8((unsigned char)rb_before);
        log_str(" after="); log_hex8((unsigned char)rb_after);
        log_str(" "); log_pass(rb_after & 0x01); log_nl();
    }

    /* ===== Phase B — monotonicity over MONO_SAMPLES rapid reads ===== */

    for (i = 0; i < MONO_SAMPLES; i++)
        samples[i] = pmtmr_read(pm_tmr_port);

    /* Pairwise transition binning.  Wrap = curr < prev AND prev was
     * near the top of 24-bit range (within last 1M ticks).  Backward
     * = curr < prev without near-top — that should never happen on a
     * spec-conforming PM Timer. */
    for (i = 1; i < MONO_SAMPLES; i++) {
        unsigned long p = samples[i - 1];
        unsigned long c = samples[i];
        if (c > p)        inc_strict++;
        else if (c == p)  equal++;
        else if (p >= 0xF00000UL) wrap++;   /* high end of 24-bit range */
        else              backward++;
    }
    log_tag("samples_first"); log_str("="); log_hex32(samples[0]); log_nl();
    log_tag("samples_last");  log_str("="); log_hex32(samples[MONO_SAMPLES - 1]); log_nl();
    log_tag("transitions"); log_str("inc=");  log_dec(inc_strict);
    log_str(" eq=");        log_dec(equal);
    log_str(" wrap=");      log_dec(wrap);
    log_str(" back=");      log_dec(backward);
    log_str(" "); log_pass(backward == 0);
    log_nl();

    /* ===== Phase C — frequency vs RTC 1-second window ===== */

    /* Align to an RTC second edge (same pattern as S12 pittest).
     * Edge detection bias is bounded by the polling latency in
     * rtc_seconds() / pmtmr_read() — at worst ~tens of microseconds,
     * well below the ±5% tolerance band. */
    s0 = rtc_seconds();
    while (rtc_seconds() == s0) { /* spin to edge */ }
    s1 = rtc_seconds();
    pm_start = pmtmr_read(pm_tmr_port);

    log_tag("freq_window_start"); log_str("rtc_s="); log_hex8(s1);
    log_str(" pm="); log_hex32(pm_start); log_nl();

    while (rtc_seconds() == s1) { /* spin one full second */ }
    s2 = rtc_seconds();
    pm_end = pmtmr_read(pm_tmr_port);

    /* 24-bit modular subtraction handles wrap mid-window. */
    delta = (pm_end - pm_start) & 0xFFFFFFUL;

    log_tag("freq_window_end"); log_str("rtc_s="); log_hex8(s2);
    log_str(" pm="); log_hex32(pm_end); log_nl();

    log_tag("freq_delta"); log_str("=");
    log_dec((unsigned int)(delta / 1000UL));  /* in thousands */
    log_str("k_ticks_per_sec\n");

    /* Nominal 3,579,545 ticks/sec.  Tolerance ±5% → [3,400,567, 3,758,522].
     * Use 1k-grain for the comparison so it lines up with the logged
     * `_ticks_per_sec` number for easier eyeballing. */
    log_tag("freq_check"); log_str("3.58M_nominal +/-5% ");
    log_pass(delta >= 3400567UL && delta <= 3758522UL);
    log_nl();

cleanup:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
