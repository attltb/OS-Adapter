/*
 * tools/tests/acpis4.c
 *
 * OS Adapter Layer 2 scenario S46 — guest ACPI S4 (Hibernate) trigger → power off.
 *
 * On the pivot S4 is treated minimally: SLP_TYP=S4 is just a power-off (the guest
 * OS already wrote its own hiberfil and resumes itself on the next normal boot —
 * we do NOT snapshot).  So from the guest's PM1_CNT write the observable result is
 * identical to S5: piix4_acpi → pm_s4_enter → host_power_off → the VMM exits.
 *
 *   A. PCI BIOS find  — PIIX4 ACPI function (8086:7113).
 *   B. PMBA           — read PCI config 0x40, base = value & 0xFFC0 (= 0x600).
 *   C. Hibernate      — out PM1_CNT(base+4) = SLP_EN(0x2000) | SLP_TYP(2<<10).
 *
 * If power-off works the guest never returns from the OUT; the "post_out" line
 * should NOT appear.
 */

#include <i86.h>
#include "test_lib.h"

extern unsigned int pci_find(unsigned int vendor, unsigned int device);
#pragma aux pci_find =      \
    "xor si, si"            \
    "mov ax, 0B102h"        \
    "int 1Ah"               \
    "jc nf"                 \
    "mov ax, bx"            \
    "jmp pd"                \
"nf:"                       \
    "mov ax, 0FFFFh"        \
"pd:"                       \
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

#define PM_CNT      0x04
#define SLP_EN      0x2000              /* SUS_EN, PM1_CNT bit 13 */
#define S4_CNT      (SLP_EN | (2 << 10))  /* S4 SLP_TYP = 2 on PIIX4 → 0x2800 */

#define TAG "[ACPIS4] "
static void log_tag(const char *key) { log_str(TAG); log_str(key); log_char('='); }

int main(void)
{
    unsigned int bdf, pmba, base;

    log_str(TAG); log_str("begin\n");

    bdf = pci_find(0x8086, 0x7113);
    log_tag("pci_find"); log_str("bdf="); log_hex16(bdf);
    log_str(" "); log_pass(bdf != 0xFFFF); log_nl();
    if (bdf == 0xFFFF) goto done;

    pmba = pci_read16(bdf, 0x40);
    base = pmba & 0xFFC0;
    log_tag("pmba"); log_str("base="); log_hex16(base);
    log_str(" "); log_pass(base != 0); log_nl();
    if (base == 0) goto done;

    log_tag("hibernate"); log_str("writing PM1_CNT(");
    log_hex16(base + PM_CNT); log_str(")=");
    log_hex16(S4_CNT); log_str(" (SLP_TYP=2) — host should power off now\n");

    out_word(base + PM_CNT, S4_CNT);     /* S4: does not return if it worked */

    log_tag("post_out"); log_str(" FAIL — guest still running after S4 write\n");

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
