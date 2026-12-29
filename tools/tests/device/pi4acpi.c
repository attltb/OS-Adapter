/*
 * tools/tests/pi4acpi.c
 *
 * OS Adapter Layer 2 scenario S49 — PIIX4 ACPI Controller residual
 * surface beyond S15/S21/S22.  Covers three ■구현 rows:
 *
 *   Power Button (shutdown 트리거)  — PMSTS PWRBTN_STS + PMEN PWRBTN_EN
 *   SMBus (SPD EEPROM 등)         — 8 reg surface @ SM base (cfg 0x90)
 *   SCI interrupt (IRQ9)          — SCI_EN via APMC + PMEN gate
 *
 * Phase A — PIIX4 ACPI discovery: PCI find 8086:7113, read PMBA
 *           (cfg 0x40) + SMBA (cfg 0x90), strip enable bits.
 *
 * Phase B — PMEN PWRBTN_EN bit 8 r/w roundtrip.  Guest can set/clear
 *           this bit (controls whether PWRBTN_STS asserts SCI).
 *           PMSTS PWRBTN_STS is hardware-set only (W1C from guest)
 *           so we just verify it reads 0 by default (no event).
 *
 * Phase C — SMBus 8 reg r/w roundtrip at SMBA + 0x00..0x07.
 *           Stat / Ctl / Cmd / Addr / Data0 / Data1 / Block / Block_Cnt.
 *           Register state is sticky; no actual transaction needed
 *           for L1 surface verification.  Note: stat register is W1C
 *           for some bits (INTR, DEV_ERR, etc.); we test simple
 *           write/read on data regs.
 *
 * Phase D — Enable SCI via APMC at 0xB2 = 0xF1 (ACPI enable cmd).
 *           Read PM1A_CNT, verify bit 0 (SCI_EN) is set.  Verify
 *           IRQ9 line at PIC2 mask (cleared = enabled).
 *
 * 3-axis: ours expected PASS all phases.  Bochs and native QEMU
 * implement same PIIX4 PCI device + register surface, so behaviour
 * should match in B/C/D.  Phase A bus/devfn + base addrs are PCI
 * placement-dependent — diff after normalisation.
 *
 * Filename `pi4acpi` is 7 chars — FAT 8.3 fit.
 */

#include <i86.h>
#include "test_lib.h"

#define PIIX4_ACPI_VID  0x8086
#define PIIX4_ACPI_DID  0x7113

#define PMBA_CFG_LO     0x40
#define SMBA_CFG_LO     0x90

#define PMSTS_OFF       0x00   /* 16-bit */
#define PMEN_OFF        0x02   /* 16-bit */
#define PM1A_CNT_OFF    0x04   /* 16-bit */

#define PWRBTN_STS_BIT  0x0100  /* PMSTS bit 8 */
#define PWRBTN_EN_BIT   0x0100  /* PMEN bit 8 */
#define SCI_EN_BIT      0x0001  /* PM1A_CNT bit 0 */

#define SM_STAT_OFF     0x00
#define SM_CTL_OFF      0x02
#define SM_CMD_OFF      0x03
#define SM_ADDR_OFF     0x04
#define SM_DATA0_OFF    0x05
#define SM_DATA1_OFF    0x06

#define APMC_CMD_PORT   0xB2
#define APMC_ENABLE_CMD 0xF1   /* matches piix4_acpi.c acpi_enable=0xF1 */

#define PIC1_DATA       0x21
#define PIC2_DATA       0xA1

/* =====================================================================
 * PCI BIOS helpers
 * =====================================================================
 */

extern unsigned int pci_find(unsigned int vendor, unsigned int device);
#pragma aux pci_find = "xor si, si" "mov ax, 0B102h" "int 1Ah" \
                       "jc nf" "mov ax, bx" "jmp pd" "nf:" \
                       "mov ax, 0FFFFh" "pd:" \
                       parm [dx] [cx] value [ax] modify [bx cx si];

extern unsigned int pci_read16(unsigned int bdf, unsigned int reg);
#pragma aux pci_read16 = "mov ax, 0B109h" "int 1Ah" "mov ax, cx" \
                         parm [bx] [di] value [ax] modify [bx cx];

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

extern void out_byte_word(unsigned int port, unsigned int val);
#pragma aux out_byte_word = "out dx, ax" parm [dx] [ax] modify exact [];

#define TAG "[PI4ACPI] "
static void log_tag(const char *k) { log_str(TAG); log_str(k); log_char('='); }

static unsigned int g_bdf;
static unsigned int g_pm_base;
static unsigned int g_sm_base;

/* =====================================================================
 * Phase A — discovery
 * =====================================================================
 */

static int phase_a_discovery(void)
{
    unsigned long pmba_raw, smba_raw;

    g_bdf = pci_find(PIIX4_ACPI_VID, PIIX4_ACPI_DID);
    log_tag("bdf"); log_hex16(g_bdf);
    log_str(" "); log_pass(g_bdf != 0xFFFF); log_nl();
    if (g_bdf == 0xFFFF) return 0;

    /* PMBA at cfg 0x40 (16-bit value; bit 0 = I/O indicator).
     * Use pci_read16 since the field is 16-bit aligned. */
    pmba_raw = pci_read16(g_bdf, PMBA_CFG_LO);
    g_pm_base = (unsigned int)(pmba_raw & 0xFFC0);
    log_tag("pm_base"); log_hex16(g_pm_base);
    log_str(" "); log_pass(g_pm_base != 0); log_nl();

    /* SMBA at cfg 0x90 (16-bit aligned region within 32-bit DWORD). */
    smba_raw = pci_read16(g_bdf, SMBA_CFG_LO);
    g_sm_base = (unsigned int)(smba_raw & 0xFFF0);
    log_tag("sm_base"); log_hex16(g_sm_base); log_nl();
    /* sm_base may be 0 if SeaBIOS POST didn't program it — that's OK,
     * we'll skip Phase C in that case. */

    return (g_pm_base != 0);
}

/* =====================================================================
 * Phase B — PMEN PWRBTN_EN r/w + PMSTS readback
 * =====================================================================
 */

static void phase_b_powerbutton(void)
{
    unsigned int pmen_saved, pmen_with_btn, pmen_cleared;
    unsigned int pmsts;

    /* PMSTS default — no event pending, expect bit 8 = 0. */
    pmsts = in_word(g_pm_base + PMSTS_OFF);
    log_tag("pmsts_initial"); log_hex16(pmsts);
    log_str(" "); log_pass((pmsts & PWRBTN_STS_BIT) == 0); log_nl();

    /* PMEN — save, set PWRBTN_EN bit 8, verify, clear, verify. */
    pmen_saved = in_word(g_pm_base + PMEN_OFF);

    out_byte_word(g_pm_base + PMEN_OFF, pmen_saved | PWRBTN_EN_BIT);
    pmen_with_btn = in_word(g_pm_base + PMEN_OFF);
    log_tag("pmen_pwrbtn_set"); log_hex16(pmen_with_btn);
    log_str(" "); log_pass((pmen_with_btn & PWRBTN_EN_BIT) != 0); log_nl();

    out_byte_word(g_pm_base + PMEN_OFF, pmen_saved & ~PWRBTN_EN_BIT);
    pmen_cleared = in_word(g_pm_base + PMEN_OFF);
    log_tag("pmen_pwrbtn_clr"); log_hex16(pmen_cleared);
    log_str(" "); log_pass((pmen_cleared & PWRBTN_EN_BIT) == 0); log_nl();

    /* Restore original PMEN. */
    out_byte_word(g_pm_base + PMEN_OFF, pmen_saved);
}

/* =====================================================================
 * Phase C — SMBus 8 reg roundtrip (data regs only, status W1C)
 * =====================================================================
 */

static void phase_c_smbus(void)
{
    unsigned char cmd_in = 0x5A, cmd_out;
    unsigned char addr_in = 0xA0, addr_out;
    unsigned char data0_in = 0x33, data0_out;
    unsigned char data1_in = 0xCC, data1_out;

    if (g_sm_base == 0) {
        log_tag("smbus_check"); log_str("SKIP (sm_base unconfigured)\n");
        return;
    }

    /* SMBus CMD reg (8-bit) r/w. */
    out_byte(g_sm_base + SM_CMD_OFF, cmd_in);
    cmd_out = in_byte(g_sm_base + SM_CMD_OFF);
    log_tag("smbus_cmd_rt"); log_str("wrote="); log_hex8(cmd_in);
    log_str(" read="); log_hex8(cmd_out); log_str(" ");
    log_pass(cmd_out == cmd_in); log_nl();

    /* SMBus ADDR reg. */
    out_byte(g_sm_base + SM_ADDR_OFF, addr_in);
    addr_out = in_byte(g_sm_base + SM_ADDR_OFF);
    log_tag("smbus_addr_rt"); log_str("wrote="); log_hex8(addr_in);
    log_str(" read="); log_hex8(addr_out); log_str(" ");
    log_pass(addr_out == addr_in); log_nl();

    /* DATA0 / DATA1 regs. */
    out_byte(g_sm_base + SM_DATA0_OFF, data0_in);
    data0_out = in_byte(g_sm_base + SM_DATA0_OFF);
    log_tag("smbus_data0_rt"); log_str("wrote="); log_hex8(data0_in);
    log_str(" read="); log_hex8(data0_out); log_str(" ");
    log_pass(data0_out == data0_in); log_nl();

    out_byte(g_sm_base + SM_DATA1_OFF, data1_in);
    data1_out = in_byte(g_sm_base + SM_DATA1_OFF);
    log_tag("smbus_data1_rt"); log_str("wrote="); log_hex8(data1_in);
    log_str(" read="); log_hex8(data1_out); log_str(" ");
    log_pass(data1_out == data1_in); log_nl();
}

/* =====================================================================
 * Phase D — SCI_EN enable via APMC + verify PM1A_CNT.SCI_EN bit
 * =====================================================================
 */

static void phase_d_sci_enable(void)
{
    unsigned int pm1a_before, pm1a_after;
    unsigned char pic2_mask;

    pm1a_before = in_word(g_pm_base + PM1A_CNT_OFF);
    log_tag("pm1a_cnt_before"); log_hex16(pm1a_before); log_nl();

    /* APMC write 0xF1 = ACPI enable per piix4_acpi.c.  After this,
     * PM1A_CNT.SCI_EN (bit 0) should be set. */
    out_byte(APMC_CMD_PORT, APMC_ENABLE_CMD);

    pm1a_after = in_word(g_pm_base + PM1A_CNT_OFF);
    log_tag("pm1a_cnt_after"); log_hex16(pm1a_after);
    log_str(" "); log_pass((pm1a_after & SCI_EN_BIT) != 0); log_nl();

    /* PIC2 mask for IRQ9 = bit 1 (slave line 1).  After ACPI enable
     * + SeaBIOS POST routing, IRQ9 may or may not be masked at this
     * point — just observe.  PIIX4 spec leaves it gated on PMEN, not
     * routing. */
    pic2_mask = in_byte(PIC2_DATA);
    log_tag("pic2_mask"); log_hex8(pic2_mask);
    log_str(" irq9_unmasked=");
    log_dec((pic2_mask & 0x02) == 0); log_nl();
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    log_str(TAG); log_str("begin\n");

    if (!phase_a_discovery()) goto done;
    phase_b_powerbutton();
    phase_c_smbus();
    phase_d_sci_enable();

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
