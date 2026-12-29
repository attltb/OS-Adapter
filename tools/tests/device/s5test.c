/*
 * tools/tests/s5test.c
 *
 * OS Adapter Layer 2 scenario S21 — ACPI S5 (soft power off) via
 * PIIX4 PM1A_CNT.  Writes SLP_TYP=0 + SLP_EN to PM1A_CNT and
 * verifies the host responds by terminating execution (qrun's QEMU
 * exits, Bochs exits, native QEMU exits).
 *
 * Filename `s5test` is 6 chars — FAT 8.3 fit.
 *
 * Inverted success semantics:
 *   Most L2 tests log `[TAG] end` at the bottom; the runner waits
 *   for that line to consider the test complete and PASS the gate.
 *
 *   S5 is different: a successful S5 entry causes the entire
 *   emulator/hypervisor process to exit before the .COM can reach
 *   any further code.  So success = `[S5TEST] end` NEVER appears
 *   in the log.  The test logs `s5_triggered` immediately before
 *   the OUT that writes SLP_EN; if the process is still alive
 *   beyond a short spin window, the test logs `s5_no_effect FAIL`
 *   and reaches `end` (the FAIL path).
 *
 *   Runner-side verdict: after seeing `s5_triggered`, wait a few
 *   seconds for the emulator process to exit.  If it does, S5 is
 *   working.  If `s5_no_effect` shows up, S5 trigger was ignored.
 *
 * PM1A_CNT layout (16-bit, BAR + 0x04):
 *   bits 12:10  SLP_TYP — sleep state type (0 = S5 on PIIX4 per FADT)
 *   bit  13     SLP_EN  — write-only, "1 = enter the sleep state"
 *   other bits  SCI_EN / GBL_RLS / etc. — preserved
 */

#include <i86.h>
#include "test_lib.h"

#define PIIX4_ACPI_VID 0x8086
#define PIIX4_ACPI_DID 0x7113
#define PMBA_CFG_LO    0x40
#define PMBA_ADDR_MASK 0xFFC0u
#define PM1A_CNT_OFF   0x04

#define PM_CNT_SLP_EN     0x2000u   /* bit 13 */
#define PM_CNT_SLP_TYP_S5 0x0000u   /* SLP_TYP=0 on PIIX4 = S5 */

/* =====================================================================
 * Port I/O — extras the helpers don't provide.
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

/* PCI BIOS — INT 1Ah B102h find + B109h read16 (same as S15 pmttest).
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

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[S5TEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Burn cycles to give the host time to actually halt before we
 * declare S5 ineffective.  ~50 ms wall-clock is plenty for any
 * sane host emulator to process an ACPI shutdown request. */
static void busy_wait_ms(unsigned int ms)
{
    volatile unsigned long i;
    /* Rough calibration: ~50,000 spin iterations per ms in typical
     * 16-bit DOS / KVM-accelerated QEMU.  Bochs is slower (~5,000/ms)
     * — we use the high estimate so all axes wait at least the
     * intended duration. */
    unsigned long target = 50000UL * (unsigned long)ms;
    for (i = 0; i < target; i++) { /* spin */ }
}

int main(void)
{
    unsigned int bdf;
    unsigned int pmba_lo;
    unsigned int pmbase, pm1a_cnt_port;
    unsigned int cnt_before;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — locate PM1A_CNT ===== */

    bdf = pci_find(PIIX4_ACPI_VID, PIIX4_ACPI_DID);
    log_tag("pci_acpi"); log_str("bdf=");
    if (bdf == 0xFFFF) {
        log_str("none FAIL\n");
        goto end;
    }
    log_hex16(bdf);
    log_str(" PASS\n");

    pmba_lo = pci_read16(bdf, PMBA_CFG_LO);
    pmbase  = pmba_lo & PMBA_ADDR_MASK;
    pm1a_cnt_port = pmbase + PM1A_CNT_OFF;
    log_tag("pmbase"); log_hex16(pmbase);
    log_str(" pm1a_cnt="); log_hex16(pm1a_cnt_port); log_nl();
    if (pmbase == 0) goto end;

    /* ===== Phase B — read current PM1A_CNT (informational) =====
     *
     * SCI_EN bit 0 is typically set after ACPI was enabled (SeaBIOS
     * does this).  Log for cross-axis visibility — value can differ
     * across BIOSes. */
    cnt_before = in_word(pm1a_cnt_port);
    log_tag("pm1a_cnt_before"); log_hex16(cnt_before);
    log_str(" sci_en="); log_dec((cnt_before & 0x01) != 0);
    log_nl();

    /* ===== Phase C — announce intent (last log line on the PASS path) ===== */

    log_tag("s5_triggered");
    log_str("writing SLP_TYP=0|SLP_EN to PM1A_CNT\n");

    /* ===== Phase D — write SLP_EN with SLP_TYP=0 (= S5) =====
     *
     * Preserve any sticky bits (SCI_EN, etc.) that were already set.
     * Per PIIX4 datasheet SLP_EN is write-only; SLP_TYP is R/W but
     * matters only when SLP_EN=1 is written.  The write should be
     * 16-bit (PM1A_CNT is a word register). */
    out_word(pm1a_cnt_port,
             (cnt_before & ~0x3C00u)        /* clear old SLP_TYP */
             | PM_CNT_SLP_TYP_S5
             | PM_CNT_SLP_EN);

    /* ===== Phase E — confirm halt by NOT reaching past this point =====
     *
     * If the host actually entered S5, the emulator/hypervisor process
     * is gone by now and these instructions never execute.  If we DO
     * reach the busy_wait + s5_no_effect log, the SLP_EN write was
     * dropped — that's a FAIL (the runner can grep for s5_no_effect
     * as the FAIL signal instead of waiting on process death). */
    busy_wait_ms(500);

    log_tag("s5_no_effect");
    log_str("system still alive 500ms after SLP_EN write FAIL\n");

end:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
