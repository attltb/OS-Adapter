/*
 * tools/tests/acpis5.c
 *
 * OS Adapter Layer 2 scenario S45 — guest ACPI soft power-off (S5).
 *
 * An ACPI OS shuts the machine down by writing PM1_CNT with SLP_EN set and
 * SLP_TYP = the board's S5 value (0 on PIIX4).  This COM does exactly that from
 * DOS, so it exercises the guest→host power-off path without needing a full ACPI
 * OS: piix4_acpi sees SUS_EN + SLP_TYP=0 → host_power_off() → the host cuts power
 * (on the pivot the VMM process exits = the emulated machine is off).
 *
 *   A. PCI BIOS find  — PIIX4 ACPI function (vendor 0x8086, device 0x7113).
 *   B. PMBA           — read PCI config 0x40, base = value & 0xFFC0 (the ACPI
 *                       PM I/O block; SeaBIOS programs it to 0x600).
 *   C. Soft off       — out PM1_CNT (base + 4) = SLP_EN(0x2000) | SLP_TYP(0<<10).
 *
 * If power-off works the guest never returns from the OUT; the "post_out" log
 * line should NOT appear (its presence = the write did not reach the handler).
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
#define SLP_EN      0x2000     /* SUS_EN, PM1_CNT bit 13 */
/* S5 SLP_TYP value on PIIX4 = 0, so the control word is just SLP_EN. */
#define S5_CNT      (SLP_EN | (0 << 10))

#define TAG "[ACPIS5] "
static void log_tag(const char *key) { log_str(TAG); log_str(key); log_char('='); }

int main(void)
{
    unsigned int bdf, pmba, base;

    log_str(TAG); log_str("begin\n");

    bdf = pci_find(0x8086, 0x7113);          /* PIIX4 ACPI/PM function */
    log_tag("pci_find"); log_str("bdf="); log_hex16(bdf);
    log_str(" "); log_pass(bdf != 0xFFFF); log_nl();
    if (bdf == 0xFFFF) goto done;

    pmba = pci_read16(bdf, 0x40);            /* PMBA (ACPI PM I/O base) */
    base = pmba & 0xFFC0;
    log_tag("pmba"); log_str("raw="); log_hex16(pmba);
    log_str(" base="); log_hex16(base);
    log_str(" "); log_pass(base != 0); log_nl();
    if (base == 0) goto done;

    log_tag("soft_off"); log_str("writing PM1_CNT(");
    log_hex16(base + PM_CNT); log_str(")=");
    log_hex16(S5_CNT); log_str(" — host should power off now\n");

    out_word(base + PM_CNT, S5_CNT);         /* S5: does not return if it worked */

    /* Reaching here means the write did NOT power off (handler missing/unwired). */
    log_tag("post_out"); log_str(" FAIL — guest still running after S5 write\n");

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
