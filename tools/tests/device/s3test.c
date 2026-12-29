/*
 * tools/tests/s3test.c
 *
 * OS Adapter Layer 2 scenario S22 — ACPI S3 (suspend-to-RAM) dispatch.
 * Minimal scope: writes SLP_TYP=1 + SLP_EN to PM1A_CNT and verifies
 * the guest CPU continues execution after the OUT.  No FACS/FWV
 * setup, no real wake-vector resume — that's R-PM-3 design-doc
 * territory and out of scope for this round.
 *
 * Filename `s3test` is 6 chars — FAT 8.3 fit.
 *
 * What we DO verify here:
 *   - SLP_TYP=1 + SLP_EN write reaches our piix4_acpi.c PM1A_CNT
 *     handler and dispatches into the S3 path (ours-axis: `[S3] enter`
 *     + `[S3] FACS not found; stub return` in the host log).
 *   - Guest CPU resumes the next instruction after the OUT (none of
 *     the axes hang or shut down the system when neither FACS nor
 *     a real wake source is configured).
 *
 * What we DON'T verify (R-PM-3 / future round):
 *   - FACS walking (RSDP → RSDT → FADT → FACS pointer)
 *   - FACS.FirmwareWakingVector install + redirect verification
 *   - Real-host-sleep gate (OS_ADAPTER_REAL_HOST_SLEEP — only the appliance sets it)
 *
 * Inverted PASS semantics differ from S21:
 *   S21 PASS = process exits (S5 → shutdown).
 *   S22 PASS = `[S3TEST] s3_returned` appears (guest continues — S3
 *              stub-return when no FACS is configured).  A FAIL
 *              would mean the OUT never returned or the host
 *              actually entered sleep without a wake source.
 */

#include <i86.h>
#include "test_lib.h"

#define PIIX4_ACPI_VID 0x8086
#define PIIX4_ACPI_DID 0x7113
#define PMBA_CFG_LO    0x40
#define PMBA_ADDR_MASK 0xFFC0u
#define PM1A_CNT_OFF   0x04

#define PM_CNT_SLP_EN     0x2000u   /* bit 13 */
#define PM_CNT_SLP_TYP_S3 0x0400u   /* SLP_TYP=1, bits 12:10 = 001 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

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

#define TAG "[S3TEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

int main(void)
{
    unsigned int bdf;
    unsigned int pmba_lo;
    unsigned int pmbase, pm1a_cnt_port;
    unsigned int cnt_before, cnt_after;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — locate PM1A_CNT ===== */

    bdf = pci_find(PIIX4_ACPI_VID, PIIX4_ACPI_DID);
    log_tag("pci_acpi"); log_str("bdf=");
    if (bdf == 0xFFFF) { log_str("none FAIL\n"); goto end; }
    log_hex16(bdf); log_str(" PASS\n");

    pmba_lo = pci_read16(bdf, PMBA_CFG_LO);
    pmbase  = pmba_lo & PMBA_ADDR_MASK;
    pm1a_cnt_port = pmbase + PM1A_CNT_OFF;
    log_tag("pmbase"); log_hex16(pmbase);
    log_str(" pm1a_cnt="); log_hex16(pm1a_cnt_port); log_nl();
    if (pmbase == 0) goto end;

    /* ===== Phase B — read current PM1A_CNT (informational) ===== */
    cnt_before = in_word(pm1a_cnt_port);
    log_tag("pm1a_cnt_before"); log_hex16(cnt_before); log_nl();

    /* ===== Phase C — announce intent ===== */
    log_tag("s3_triggered");
    log_str("writing SLP_TYP=1|SLP_EN to PM1A_CNT\n");

    /* ===== Phase D — write SLP_EN with SLP_TYP=1 (= S3) =====
     *
     * Without a configured FACS+FWV (which our R-PM-3 design doc
     * leaves to a separate round), the device-emul S3 path stubs
     * out with "guest resumes after OUT" — no real suspend, just
     * the dispatcher acknowledgement.  Bochs and native QEMU
     * behave the same here (no wake source configured = nothing
     * actually sleeps; SLP_EN write returns normally).
     *
     * Preserve any sticky bits (SCI_EN etc.) that were set, clear
     * old SLP_TYP, set SLP_TYP=1 + SLP_EN. */
    out_word(pm1a_cnt_port,
             (cnt_before & ~0x3C00u)
             | PM_CNT_SLP_TYP_S3
             | PM_CNT_SLP_EN);

    /* ===== Phase E — confirm guest CPU resumed execution ===== */
    log_tag("s3_returned");
    log_str("OUT returned, guest CPU continued PASS\n");

    /* Re-read PM1A_CNT after S3 dispatch — SLP_EN is write-only so
     * the bit reads back as 0; SCI_EN and other sticky bits stay. */
    cnt_after = in_word(pm1a_cnt_port);
    log_tag("pm1a_cnt_after"); log_hex16(cnt_after);
    log_str(" slp_en_zero="); log_dec((cnt_after & 0x2000u) == 0);
    log_str(" "); log_pass((cnt_after & 0x2000u) == 0); log_nl();

end:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
