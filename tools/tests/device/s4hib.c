/*
 * tools/tests/s4hib.c
 *
 * OS Adapter Layer 2 scenario S55 — ACPI S4 hibernate 2-launch
 * round-trip.  Exercises pm_s4_enter (snapshot save + host_power_off)
 * and the boot-time auto-resume path in vc_run that loads slot 3.
 *
 * Flow:
 *   1st launch (qrun.sh fresh test.img):
 *     - log "iter1_before_s4" marker
 *     - read PMBA from PIIX4 ACPI cfg 0x40
 *     - write SLP_TYP=2 + SLP_EN (= 0x2800) to PM1A_CNT
 *     - piix4_acpi dispatches case 2 → pm_s4_enter → snapshot_save(3)
 *       + host_power_off → QEMU exits (process death)
 *     - control NEVER returns from the OUT in this launch
 *
 *   2nd launch (qrun.sh --base 1st_session_test.img):
 *     - vc_run finds SNAPSHOT_HIBERNATE_SLOT (=3), loads it, deletes it
 *     - vmrun resumes at the instruction after the OUT
 *     - log "iter2_resumed_after_s4" marker
 *     - halt cleanly
 *
 * 3-way is N/A here per [[feedback_power_hibernate_no_3way]] — Bochs
 * and native QEMU don't have an equivalent real-machine-off+on cycle
 * with our snapshot engine.  Verification axis is single-axis (ours)
 * observability: log markers + slot 3 lifecycle.
 *
 * Filename `s4hib` = 5 chars, FAT 8.3 fit.
 */

#include <i86.h>
#include "test_lib.h"

#define PIIX4_ACPI_VID 0x8086
#define PIIX4_ACPI_DID 0x7113
#define PMBA_CFG_LO    0x40
#define PMBA_ADDR_MASK 0xFFC0u
#define PM1A_CNT_OFF   0x04

#define PM_CNT_SLP_EN     0x2000u   /* bit 13 */
#define PM_CNT_SLP_TYP_S4 0x0800u   /* SLP_TYP=2 → S4 hibernate (bits 12:10 = 010) */

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

extern unsigned int pci_find(unsigned int vendor, unsigned int device);
#pragma aux pci_find = "xor si, si" "mov ax, 0B102h" "int 1Ah" \
                       "jc pnf" "mov ax, bx" "jmp ppd" "pnf:" \
                       "mov ax, 0FFFFh" "ppd:" \
                       parm [dx] [cx] value [ax] modify [bx cx si];

extern unsigned int pci_read16(unsigned int bdf, unsigned int reg);
#pragma aux pci_read16 = "mov ax, 0B109h" "int 1Ah" "mov ax, cx" \
                         parm [bx] [di] value [ax] modify [bx cx];

#define TAG "[S4HIB] "

int main(void)
{
    unsigned int bdf;
    unsigned int pmba_lo, pmbase, pm1a_cnt_port;
    unsigned int cnt_before;

    log_str(TAG); log_str("begin\n");

    /* Phase A — locate PM1A_CNT (same pattern as S21/S22). */
    bdf = pci_find(PIIX4_ACPI_VID, PIIX4_ACPI_DID);
    log_str(TAG); log_str("piix4_bdf="); log_hex16(bdf); log_nl();
    if (bdf == 0xFFFF) {
        log_str(TAG); log_str("piix4_not_found FAIL\n");
        halt_guest();
        return 1;
    }

    pmba_lo = pci_read16(bdf, PMBA_CFG_LO);
    pmbase  = pmba_lo & PMBA_ADDR_MASK;
    pm1a_cnt_port = pmbase + PM1A_CNT_OFF;
    log_str(TAG); log_str("pmbase="); log_hex16(pmbase);
    log_str(" pm1a_cnt="); log_hex16(pm1a_cnt_port); log_nl();

    cnt_before = in_word(pm1a_cnt_port);
    log_str(TAG); log_str("pm1a_cnt_before="); log_hex16(cnt_before); log_nl();

    /* Phase B — last log line on the 1st-launch path. */
    log_str(TAG); log_str("iter1_before_s4 PASS\n");

    /* Phase C — trigger S4.  In the 1st launch this OUT enters
     * pm_s4_enter and never returns (snapshot save + host_power_off).
     * In the 2nd launch (post-resume), control "returns" from this
     * OUT at the next instruction — the snapshot capture point is
     * inside the I/O VMEXIT handler, so vmrun resumes past the OUT. */
    out_word(pm1a_cnt_port,
             (cnt_before & ~0x3C00u)         /* clear old SLP_TYP */
             | PM_CNT_SLP_TYP_S4
             | PM_CNT_SLP_EN);

    /* Phase D — reached only in 2nd launch after resume. */
    log_str(TAG); log_str("iter2_resumed_after_s4 PASS\n");

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
