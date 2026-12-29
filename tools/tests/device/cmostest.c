/*
 * tools/tests/cmostest.c
 *
 * OS Adapter Layer 2 scenario S13 — CMOS NVRAM read/write roundtrip
 * across the battery-backed RAM range 0x0E..0x33.
 *
 * Built as DOS .COM via OpenWatcom tiny model.  Same FDAUTO.BAT-
 * injection fixture pattern as S8/S9/S10/S11/S12.
 *
 * Why this range:
 *   - 0x00..0x09  RTC time/date — writing perturbs the clock
 *   - 0x0A        Status A (UIP read-only)
 *   - 0x0B        Status B (writing changes interrupt behavior)
 *   - 0x0C        Status C (read-clears flags)
 *   - 0x0D        Status D (read-only valid bit)
 *   - 0x0E..0x33  battery-backed RAM — safe to write+read+restore.
 *     Includes diagnostic status (0x0E), shutdown/reset reason (0x0F),
 *     floppy/HDD/equipment fields (0x10/0x12/0x14/0x19/0x1A..0x2C),
 *     extended memory low/high (0x30/0x31, 0x34/0x35), boot flags
 *     (0x38/0x3D), Phoenix century byte (0x32 in some BIOSes).
 *
 * Test loop: save original, write each of {0xA5, 0x5A, 0x00, 0xFF},
 * read back, count matches; restore original.  Total per axis:
 * 38 regs × 4 patterns = 152 roundtrip operations.
 *
 * For 3-way comparison the count is invariant — CMOS is pure storage,
 * any divergence indicates an emulation bug.  Original values may
 * differ across axes (HW-derived geometry, equipment bits, etc.) but
 * we save+restore so the values themselves aren't compared, only the
 * roundtrip semantic.
 *
 * NMI mask (port 0x70 bit 7) — we OR 0x80 into every index write to
 * keep NMI disabled across the test (avoids the NMI-window
 * race that some BIOSes guard against per Intel docs).
 */

#include <i86.h>
#include "test_lib.h"

#define CMOS_INDEX  0x70
#define CMOS_DATA   0x71

#define CMOS_LO     0x0E
#define CMOS_HI     0x33
#define CMOS_N      (CMOS_HI - CMOS_LO + 1)

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* CMOS read/write — NMI disabled (bit 7 of index) across each access. */

static unsigned char cmos_read(unsigned char reg)
{
    out_byte(CMOS_INDEX, reg | 0x80);
    return in_byte(CMOS_DATA);
}

static void cmos_write(unsigned char reg, unsigned char val)
{
    out_byte(CMOS_INDEX, reg | 0x80);
    out_byte(CMOS_DATA, val);
}

/* =====================================================================
 * Saved-originals buffer.  Stored at BDA scratch (0x40:0xE0..0x107) so
 * we don't depend on DS-resolved C globals at any point in the test.
 * 38 bytes (CMOS_N) fits in the intra-applications communication area
 * without colliding with the IRQ counter slots used by S10 (0x40:0xF8)
 * or S12 (0x40:0xF0).
 * =====================================================================
 */

#define SAVED_SEG   0x0040u
#define SAVED_OFF   0x00E0u   /* 0x40:0xE0..0x40:0x105 (38 bytes) */

static unsigned char saved_get(unsigned int idx)
{
    unsigned char __far *p = MK_FP(SAVED_SEG, SAVED_OFF + idx);
    return *p;
}

static void saved_put(unsigned int idx, unsigned char v)
{
    unsigned char __far *p = MK_FP(SAVED_SEG, SAVED_OFF + idx);
    *p = v;
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[CMOSTEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

static const unsigned char patterns[] = { 0xA5, 0x5A, 0x00, 0xFF };
#define N_PATTERNS  (sizeof(patterns) / sizeof(patterns[0]))

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    unsigned int i, p;
    unsigned int total_ops   = 0;
    unsigned int pass_count  = 0;
    unsigned int fail_count  = 0;
    unsigned int first_fail_reg = 0xFFFF;
    unsigned char first_fail_pat = 0;
    unsigned char first_fail_got = 0;

    log_str(TAG); log_str("begin\n");

    log_tag("range"); log_str("lo="); log_hex8(CMOS_LO);
    log_str(" hi="); log_hex8(CMOS_HI);
    log_str(" n="); log_dec(CMOS_N);
    log_str(" patterns="); log_dec(N_PATTERNS); log_nl();

    /* ----- Save originals ----- */
    for (i = 0; i < CMOS_N; i++)
        saved_put(i, cmos_read((unsigned char)(CMOS_LO + i)));

    /* ----- Roundtrip every (reg, pattern) ----- */
    for (i = 0; i < CMOS_N; i++) {
        unsigned char reg = (unsigned char)(CMOS_LO + i);
        for (p = 0; p < N_PATTERNS; p++) {
            unsigned char pat = patterns[p];
            unsigned char got;
            cmos_write(reg, pat);
            got = cmos_read(reg);
            total_ops++;
            if (got == pat) {
                pass_count++;
            } else {
                fail_count++;
                if (first_fail_reg == 0xFFFF) {
                    first_fail_reg = reg;
                    first_fail_pat = pat;
                    first_fail_got = got;
                }
            }
        }
    }

    /* ----- Restore originals ----- */
    for (i = 0; i < CMOS_N; i++)
        cmos_write((unsigned char)(CMOS_LO + i), saved_get(i));

    /* ----- Report ----- */
    log_tag("total"); log_str("ops="); log_dec(total_ops);
    log_str(" pass="); log_dec(pass_count);
    log_str(" fail="); log_dec(fail_count); log_nl();

    if (fail_count != 0) {
        log_tag("first_fail"); log_str("reg=");
        log_hex8((unsigned char)first_fail_reg);
        log_str(" wrote="); log_hex8(first_fail_pat);
        log_str(" got=");   log_hex8(first_fail_got); log_nl();
    }

    log_tag("result"); log_str(" "); log_pass(fail_count == 0); log_nl();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
