/*
 * Intel 82371AB (PIIX4) ACPI Controller — Device 0:1.3
 *
 * References:
 *   Intel 82371AB (PIIX4) datasheet, Section 7.2
 *   Bochs iodev/acpi.cc
 */

#include "guest/pci/piix4_acpi.h"
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/pci/pci_emu.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */     /* SCI goes straight to the PIC, not via PIRQ */
#include "guest/ioport.h"
#include "guest/pm/s3.h"
#include "guest/pm/s4.h"
#include "driver/acpi_pm.h"
#include "tools/timer.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "tools/snapshot.h"

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t piix4_acpi_snap_ops;

/* ================================================================== */
/* PM timer frequency: 3.579545 MHz (ACPI spec)                        */
/* ================================================================== */

#define PM_FREQ  3579545U

/* ================================================================== */
/* PM register offsets within PM I/O base                              */
/* ================================================================== */

#define PM_STS   0x00   /* PM1a Status (16-bit, R/W1C) */
#define PM_EN    0x02   /* PM1a Enable (16-bit, R/W) */
#define PM_CNT   0x04   /* PM1a Control (16-bit, R/W) */
#define PM_TMR   0x08   /* PM Timer (32-bit, R/O — only 24 bits valid) */

/* PM Status bits */
#define TMROF_STS   (1U << 0)
#define GBL_STS     (1U << 5)
#define PWRBTN_STS  (1U << 8)
#define RSM_STS     (1U << 15)

/* PM Enable bits */
#define TMROF_EN    (1U << 0)
#define GBL_EN      (1U << 5)
#define PWRBTN_EN   (1U << 8)
#define RTC_EN      (1U << 10)

/* PM Control bits */
#define SCI_EN      (1U << 0)
#define SUS_EN      (1U << 13)
#define SLP_TYP_SHIFT  10
#define SLP_TYP_MASK   (7U << SLP_TYP_SHIFT)

/* APM commands for ACPI enable/disable */
#define ACPI_ENABLE   0xF1
#define ACPI_DISABLE  0xF0

/* ================================================================== */
/* SMBus register offsets within SM I/O base                           */
/* ================================================================== */

#define SM_STAT    0x00
#define SM_PRE_CMD 0x01   /* (not used by PIIX4, reserved) */
#define SM_CTL     0x02
#define SM_CMD     0x03
#define SM_ADDR    0x04
#define SM_DATA0   0x05
#define SM_DATA1   0x06
#define SM_BLKDATA 0x07

/* SM_CTL bits (PIIX4 datasheet Section 7.2.4) */
#define SM_CTL_START    (1U << 6)  /* Start/Execute */
#define SM_CTL_PROTO_MASK  0x1C    /* bits 4:2 = protocol */
#define SM_CTL_PROTO_SHIFT 2
#define SM_CTL_KILL     (1U << 1)  /* Kill current transaction */

/* SM_CTL protocol types */
#define SM_PROTO_QUICK    0   /* Quick command */
#define SM_PROTO_BYTE     1   /* Send/Receive Byte */
#define SM_PROTO_BYTE_DATA 2  /* Read/Write Byte Data */
#define SM_PROTO_WORD_DATA 3  /* Read/Write Word Data */
#define SM_PROTO_BLOCK    5   /* Block Read/Write */

/* SM_STAT bits */
#define SM_STAT_HOST_BUSY (1U << 0)
#define SM_STAT_INTR      (1U << 1)  /* Completed successfully */
#define SM_STAT_DEV_ERR   (1U << 2)  /* Device error (no ACK) */
#define SM_STAT_BUS_ERR   (1U << 3)
#define SM_STAT_FAILED    (1U << 4)

/* SM_ADDR bit 0: R/W direction */
#define SM_ADDR_READ  1
#define SM_ADDR_WRITE 0

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

static pci_device_t *acpi_dev;
/* P2 — the ICH2 flavour (DESIGN-P4-CLASS §7): acpi_dev is then the SMBus function 00:1F.3 (2443h), and
 * the PM block's base / enable / SCI come from the LPC bridge (ich2_lpc()).  ICH2 PM I/O = 128 bytes:
 * PM1 at 00-0Bh as PIIX4, then PROC_CNT 10h · GPE0 28h/2Ah · GPE1 2Ch/2Eh · SMI_EN 30h · SMI_STS 34h ·
 * MON_SMI 40h · DEVACT 44h · DEVTRAP 48h · TCO 60-7Fh — kept as storage, SMI_EN / SMI_STS acted on. */
#include "guest/pci/piix3.h"   /* ich2_lpc */
static BOOLEAN g_ich2;
static UINT8   ich2_pm[128];                 /* PMBASE+0x10..0x7F storage (index = offset) */
#define ICH2_SMI_EN   0x30
#define ICH2_SMI_STS  0x34
#define ICH2_APMC_EN  0x20u                  /* SMI_EN b5 */
#define ICH2_GBL_SMI_EN 0x01u                /* SMI_EN b0 */
#define ICH2_APM_STS  0x20u                  /* SMI_STS b5 */
static BOOLEAN pm_io_on(void)
{
    if (g_ich2) { pci_device_t *l = ich2_lpc(); return l && (l->config[0x44] & 0x10); }
    return acpi_dev && (acpi_dev->config[0x80] & 0x01);
}
static UINT8 sci_irq(void)
{
    if (g_ich2) {                            /* ACPI_CNTL SCI_IRQ_SEL: 000 IRQ9 · 001 IRQ10 · 010 IRQ11 · 1xx = APIC 20-23 */
        pci_device_t *l = ich2_lpc();
        UINT8 sel = l ? (l->config[0x44] & 0x07) : 0;
        return sel == 1 ? 10 : sel == 2 ? 11 : 9;
    }
    return PIIX4_SCI_IRQ;
}
static UINT16 pm_io_len(void) { return g_ich2 ? 128 : 64; }

/* PM registers (not in config space — separate I/O mapped state) */
static UINT16 pm_sts;
static UINT16 pm_en;
static UINT16 pm_cntrl;

/* PM timer: TSC snapshot at an arbitrary epoch to compute PM_TMR.
 * We record the TSC at init and compute elapsed ticks from there. */
static UINT64 pm_tmr_epoch_tsc;

/* TMR overflow tracking: next PM_TMR value at which bit 23 toggles */
static UINT64 tmr_overflow_time;

/* Current SCI level (to avoid redundant assert/deassert) */
static BOOLEAN sci_level;

/* PWRBTN# fallback deadline.  Armed by piix4_acpi_pwrbtn_press() in
 * SCI_EN=1 mode when we forward a host power-button press into the
 * guest; cleared either by guest W1C of PWRBTN_STS (OS acknowledged
 * the press) or by reaching S5 soft-off (SLP_TYP=0 in our DSDT;
 * host_power_off does not return).
 * If the deadline fires the guest never responded — treat as a hung
 * OS and force shutdown ourselves, mirroring the ATX PWRBTN_OR# 4 s
 * hardware override.  TSC is pause-aware so the deadline freezes
 * with the guest. */
static UINT64 pwrbtn_timeout_tsc;
#define PWRBTN_TIMEOUT_US  4000000ULL

/* Current I/O base addresses (cached from config space) */
static UINT16 cur_pm_base;
static UINT16 cur_sm_base;

/* SMBus registers */
static UINT8 smbus_stat;
static UINT8 smbus_ctl;
static UINT8 smbus_cmd;
static UINT8 smbus_addr;
static UINT8 smbus_data0;
static UINT8 smbus_data1;
static UINT8 smbus_index;
static UINT8 smbus_data[32];

/* ================================================================== */
/* SMBus slaves: SPD EEPROM                                            */
/*                                                                     */
/* JEDEC SPD for 128MB SDR SDRAM DIMM (PC133, non-ECC, 64-bit).       */
/* Two identical 64MB sides.                                           */
/* Slave addresses: 0x50 (DIMM slot 0).  0x51-0x57 = no device.       */
/* ================================================================== */

static const UINT8 spd_eeprom[128] = {
    /* 0x00 */ 0x80,  /* bytes used: 128 */
    /* 0x01 */ 0x08,  /* total SPD size: 2^8 = 256 bytes */
    /* 0x02 */ 0x04,  /* memory type: SDR SDRAM */
    /* 0x03 */ 0x0C,  /* row address bits: 12 */
    /* 0x04 */ 0x09,  /* column address bits: 9 */
    /* 0x05 */ 0x02,  /* number of sides (banks on module): 2 */
    /* 0x06 */ 0x40,  /* module data width low: 64 bits */
    /* 0x07 */ 0x00,  /* module data width high: 0 */
    /* 0x08 */ 0x01,  /* voltage interface: LVTTL */
    /* 0x09 */ 0x75,  /* SDRAM cycle time (max CAS): 7.5ns = 133MHz */
    /* 0x0A */ 0x54,  /* SDRAM access time (max CAS): 5.4ns */
    /* 0x0B */ 0x00,  /* module config type: non-parity (non-ECC) */
    /* 0x0C */ 0x82,  /* refresh: self-refresh, 7.8us normal */
    /* 0x0D */ 0x08,  /* primary SDRAM width: 8 bits */
    /* 0x0E */ 0x00,  /* error checking SDRAM width: 0 (non-ECC) */
    /* 0x0F */ 0x01,  /* min clock delay for back-to-back: 1 */
    /* 0x10 */ 0x0E,  /* burst lengths supported: 1,2,4,8 */
    /* 0x11 */ 0x04,  /* number of banks per SDRAM device: 4 */
    /* 0x12 */ 0x0C,  /* CAS latency supported: CL2, CL3 */
    /* 0x13 */ 0x01,  /* CS latency supported */
    /* 0x14 */ 0x02,  /* write latency supported */
    /* 0x15 */ 0x20,  /* SDRAM module attributes: buffered addr/ctl */
    /* 0x16 */ 0x00,  /* SDRAM device attributes: general */
    /* 0x17 */ 0x75,  /* min cycle time at CL-1 (CL2): 7.5ns */
    /* 0x18 */ 0x54,  /* max access time at CL-1: 5.4ns */
    /* 0x19 */ 0xA0,  /* min cycle time at CL-2 (CL1): 10.0ns */
    /* 0x1A */ 0x64,  /* max access time at CL-2: 6.4ns */
    /* 0x1B */ 0x2D,  /* min tRAS: 45ns */
    /* 0x1C */ 0x0F,  /* min tRP: 15ns */
    /* 0x1D */ 0x0F,  /* min tRCD: 15ns */
    /* 0x1E */ 0x2D,  /* min tRC: 45ns (=tRAS, relaxed) */
    /* 0x1F */ 0x40,  /* module bank density: 64MB per side */
    /* 0x20-0x7F: remaining bytes zero (checksum, mfr data, etc.) */
};

/*
 * Read a byte from a virtual SMBus slave device.
 * Returns TRUE if a device exists at the given address, FALSE otherwise.
 */
static BOOLEAN smbus_slave_read_byte(UINT8 slave_addr, UINT8 cmd_reg,
                                     UINT8 *out)
{
    /* SPD EEPROM: DIMM slot 0 at address 0x50 */
    if (slave_addr == 0x50) {
        *out = (cmd_reg < 128) ? spd_eeprom[cmd_reg] : 0x00;
        return TRUE;
    }
    /* No device at other addresses */
    return FALSE;
}

/*
 * Execute the SMBus transaction described by the current register state.
 * Called when SM_CTL START bit is written.
 */
static void smbus_execute(void)
{
    UINT8 slave_addr = smbus_addr >> 1;  /* bits 7:1 = address */
    BOOLEAN is_read  = (smbus_addr & SM_ADDR_READ) != 0;
    UINT8 proto      = (smbus_ctl & SM_CTL_PROTO_MASK) >> SM_CTL_PROTO_SHIFT;

    switch (proto) {
    case SM_PROTO_QUICK:
        /* Quick command: just check if device exists */
        if (slave_addr == 0x50)
            smbus_stat = SM_STAT_INTR;  /* success */
        else
            smbus_stat = SM_STAT_DEV_ERR;
        break;

    case SM_PROTO_BYTE:
        /* Send/Receive Byte: send cmd byte or receive one byte */
        if (is_read) {
            UINT8 val;
            if (smbus_slave_read_byte(slave_addr, 0, &val)) {
                smbus_data0 = val;
                smbus_stat = SM_STAT_INTR;
            } else {
                smbus_stat = SM_STAT_DEV_ERR;
            }
        } else {
            /* Send Byte: write cmd to device (SPD is read-only, just ACK) */
            if (slave_addr == 0x50)
                smbus_stat = SM_STAT_INTR;
            else
                smbus_stat = SM_STAT_DEV_ERR;
        }
        break;

    case SM_PROTO_BYTE_DATA:
        /* Read/Write Byte Data: cmd is register index, data in DATA0 */
        if (is_read) {
            UINT8 val;
            if (smbus_slave_read_byte(slave_addr, smbus_cmd, &val)) {
                smbus_data0 = val;
                smbus_stat = SM_STAT_INTR;
            } else {
                smbus_stat = SM_STAT_DEV_ERR;
            }
        } else {
            /* Write: SPD is read-only, accept but ignore data */
            if (slave_addr == 0x50)
                smbus_stat = SM_STAT_INTR;
            else
                smbus_stat = SM_STAT_DEV_ERR;
        }
        break;

    case SM_PROTO_WORD_DATA:
        /* Read/Write Word Data: 2 bytes in DATA0 + DATA1 */
        if (is_read) {
            UINT8 lo, hi;
            BOOLEAN ok = smbus_slave_read_byte(slave_addr, smbus_cmd, &lo);
            if (ok) {
                smbus_slave_read_byte(slave_addr, smbus_cmd + 1, &hi);
                smbus_data0 = lo;
                smbus_data1 = hi;
                smbus_stat = SM_STAT_INTR;
            } else {
                smbus_stat = SM_STAT_DEV_ERR;
            }
        } else {
            if (slave_addr == 0x50)
                smbus_stat = SM_STAT_INTR;
            else
                smbus_stat = SM_STAT_DEV_ERR;
        }
        break;

    case SM_PROTO_BLOCK:
        /* Block Read: read up to 32 bytes starting at cmd offset */
        if (is_read) {
            if (slave_addr == 0x50) {
                UINT8 start = smbus_cmd;
                UINT8 count = 0;
                for (int i = 0; i < 32 && (start + i) < 128; i++) {
                    smbus_data[i] = spd_eeprom[start + i];
                    count++;
                }
                smbus_data0 = count;  /* byte count */
                smbus_index = 0;
                smbus_stat = SM_STAT_INTR;
            } else {
                smbus_stat = SM_STAT_DEV_ERR;
            }
        } else {
            if (slave_addr == 0x50)
                smbus_stat = SM_STAT_INTR;
            else
                smbus_stat = SM_STAT_DEV_ERR;
        }
        break;

    default:
        smbus_stat = SM_STAT_DEV_ERR;
        break;
    }

    smbus_ctl = 0;  /* START clears after execution (hardware behavior) */
}

/* ================================================================== */
/* PM Timer                                                            */
/* ================================================================== */

/*
 * Current 24-bit PM timer value: G (TSC units) since the epoch at PM_FREQ (3,579,545 Hz),
 * only the low 24 bits valid (ACPI spec) — pm_ticks_now() below (§pmtmr-res).
 */
/* §pmtmr-res — PM timer ticks since the epoch at the clock's own resolution (one tick = 279 ns).
 * It used to go through whole microseconds, so the value moved in steps of 3-4 ticks once a µs and
 * two reads inside one µs returned the same count.  A real PM timer never repeats on back-to-back
 * reads (an LPC port read takes about as long as a tick), and XP's ACPI HAL counts repeats while it
 * calibrates the TSC and the local APIC timer against it (hal 8070d918: > 1000 equal reads = a stuck
 * timer) — on the JIT engine, where a port read is fast, it hit 1001 and fell back to timing two RTC
 * second edges: 3 s of black screen with a blinking cursor before the XP logo (12-15 · HYBRID). */
static UINT64 pm_ticks_now(void)
{
    UINT64 elapsed_tsc = guest_now() - pm_tmr_epoch_tsc;
    if (!tsc_per_us) return 0;
    return (UINT64)((unsigned __int128)elapsed_tsc * PM_FREQ / ((UINT64)tsc_per_us * 1000000ULL));
}

static UINT32 get_pmtmr(void)
{
    return (UINT32)(pm_ticks_now() & 0xFFFFFF);
}

/* ================================================================== */
/* SCI interrupt management                                            */
/* ================================================================== */

/*
 * Read PM status with timer overflow check.
 */
static UINT16 get_pmsts(void)
{
    UINT64 pm_ticks = pm_ticks_now();

    if (pm_ticks >= tmr_overflow_time)
        pm_sts |= TMROF_STS;

    return pm_sts;
}

/*
 * Update SCI interrupt level based on current status and enable bits.
 * SCI is asserted when any enabled status bit is set.
 */
static void pm_update_sci(void);
/* §s3-carry — the wake event is a power-button press: what the user does to wake the machine (the dev box wakes at once
 * in its place; on the appliance the host's own wake stands for it).  The hardware latches it in PWRBTN_STS across S3,
 * and PM1_EN's PWRBTN_EN · RTC_EN sit in the resume / RTC well (standby power — ICH2 82801BA · PIIX4), so they outlive
 * S3 as the status bits do; TMROF_EN · GBL_EN are core well and come back at 0.  The OS reads PWRBTN_STS ∧ PWRBTN_EN as
 * its wake source — XP then takes the wake as user-present and turns the display on.  Without it (WAK_STS alone · or
 * PWRBTN_EN lost) XP saw an unattended wake: display off until the first input (~60 s black · p4/xp-hd 12-08 — XP
 * cleared WAK_STS and left PWRBTN_STS; FADT PWR_BUTTON also had to go, see acpi_build.c). */
UINT16 piix4_acpi_pm1_en(void) { return pm_en; }
void piix4_acpi_s3_woke(UINT16 en_before)
{
    pm_en |= (UINT16)(en_before & (PWRBTN_EN | RTC_EN));
    pm_sts |= RSM_STS | PWRBTN_STS;
    serial_printf("[S3] PM1_EN before sleep %x → resume-well bits kept: %x\n", (UINT64)en_before, (UINT64)pm_en);
    pm_update_sci();
}

static void pm_update_sci(void)
{
    UINT16 sts = get_pmsts();
    BOOLEAN new_level = ((sts & pm_en) &
                         (TMROF_EN | GBL_EN | PWRBTN_EN | RTC_EN)) != 0;

    if (new_level != sci_level) {
        sci_level = new_level;
        /* Straight to the PIC on the SCI line -- see PIIX4_SCI_IRQ.  Going
         * through pci_irq_assert() put this on PIRQ A (IRQ 10) while the FADT
         * told the guest to listen on 9. */
        if (sci_level)
            gsi_raise(sci_irq());
        else
            gsi_lower(sci_irq());
    }

    /* Update timer overflow time for next overflow event */
    if ((pm_en & TMROF_EN) && !(sts & TMROF_STS)) {
        /* Next overflow at the next 0x800000 boundary */
        UINT64 cur_ticks = pm_ticks_now();
        tmr_overflow_time = (cur_ticks + 0x800000ULL) & ~0x7FFFFFULL;
    }
}

/* ================================================================== */
/* PM I/O read/write handlers                                          */
/* ================================================================== */

static UINT8 pm_read(UINT16 port)
{
    /* Check PM I/O decode enable (config 0x80 bit 0) */
    if (!pm_io_on())
        return 0xFF;

    UINT16 offset = port - cur_pm_base;

    switch (offset) {
    case PM_STS:
        return (UINT8)get_pmsts();
    case PM_STS + 1:
        return (UINT8)(get_pmsts() >> 8);

    case PM_EN:
        return (UINT8)pm_en;
    case PM_EN + 1:
        return (UINT8)(pm_en >> 8);

    case PM_CNT:
        return (UINT8)pm_cntrl;
    case PM_CNT + 1:
        return (UINT8)(pm_cntrl >> 8);

    case PM_TMR:
        return (UINT8)get_pmtmr();
    case PM_TMR + 1:
        return (UINT8)(get_pmtmr() >> 8);
    case PM_TMR + 2:
        return (UINT8)(get_pmtmr() >> 16);
    case PM_TMR + 3:
        return 0;  /* bits 31:24 always 0 */

    default:
        return (g_ich2 && offset >= 0x10 && offset < 128) ? ich2_pm[offset] : 0;
    }
}

static void pm_write(UINT16 port, UINT8 val)
{
    if (!pm_io_on())
        return;

    UINT16 offset = port - cur_pm_base;

    switch (offset) {
    case PM_STS: {
        /* W1C: writing 1 to a status bit clears it */
        UINT16 clear_mask = (UINT16)val;
        if (pm_sts & clear_mask & TMROF_STS) {
            /* Timer status cleared — recompute next overflow time */
            UINT64 cur_ticks = pm_ticks_now();
            tmr_overflow_time = (cur_ticks + 0x800000ULL) & ~0x7FFFFFULL;
        }
        pm_sts &= ~clear_mask;
        pm_update_sci();
        break;
    }
    case PM_STS + 1: {
        UINT16 clear_mask = (UINT16)val << 8;
        UINT16 prev_sts = pm_sts;
        pm_sts &= ~clear_mask;
        pm_update_sci();

        /* Guest acknowledged the host power button (e.g. shutdown
         * dialog dismissed without an S5 follow-through, or OS
         * is staging its own shutdown).  Either way, the user no
         * longer wants the override, so cancel the fallback timeout. */
        if ((prev_sts & PWRBTN_STS) && !(pm_sts & PWRBTN_STS))
            pwrbtn_timeout_tsc = 0;
        break;
    }

    case PM_EN:
        pm_en = (pm_en & 0xFF00) | val;
        pm_update_sci();
        break;
    case PM_EN + 1:
        pm_en = (pm_en & 0x00FF) | ((UINT16)val << 8);
        pm_update_sci();
        break;

    case PM_CNT: {
        pm_cntrl = (pm_cntrl & 0xFF00) | val;
        pm_cntrl &= ~SUS_EN;  /* SUS_EN is write-only, not stored */
        if (val & (UINT8)SUS_EN) {
            /* This byte doesn't contain SUS_EN (bit 13 is in high byte) */
        }
        break;
    }
    case PM_CNT + 1: {
        UINT16 new_cntrl = (pm_cntrl & 0x00FF) | ((UINT16)val << 8);
        pm_cntrl = new_cntrl & ~SUS_EN;

        if (new_cntrl & SUS_EN) {
            UINT16 slp_typ = (new_cntrl & SLP_TYP_MASK) >> SLP_TYP_SHIFT;
            switch (slp_typ) {
            case 0:
                /* Soft power off (S5) */
                serial_print("[ACPI] Soft power off (SLP_TYP=0, SUS_EN=1)\n");
                host_power_off();  /* does not return */
                break;
            case 1:
                /* Suspend to RAM (S3) — R-PM-3 entry point.  pm_s3_enter
                 * does the FACS walk + FWV vCPU redirect (and the host
                 * suspend on the appliance, host_enter_s3); RSM_STS marks
                 * the wake cause so the guest OS's _WAK path sees the
                 * expected surface on the instruction after the OUT. */
                pm_s3_enter();
                pm_sts |= RSM_STS | PWRBTN_STS;
                break;
            case 2:
                /* Hibernate (S4) — R-PM-4.  Saves the full snapshot
                 * to /SNAPSHOT/SNAP003.BIN and powers off; the next
                 * cold boot finds the hibernate slot at VMM startup and
                 * resumes from this instruction.  RSM_STS is set so
                 * the guest OS recognises the wake cause. */
                pm_sts |= RSM_STS | PWRBTN_STS;
                pm_s4_enter();
                /* If pm_s4_enter returns, the snapshot save failed
                 * and the guest stays awake — fall through. */
                break;
            default:
                serial_print("[ACPI] Sleep type ");
                serial_print_hex(slp_typ);
                serial_print(" ignored\n");
                break;
            }
        }
        break;
    }

    /* PM_TMR is read-only */
    default:
        if (g_ich2 && offset >= 0x10 && offset < 128) {
            if (offset >= ICH2_SMI_STS && offset < ICH2_SMI_STS + 4)
                ich2_pm[offset] &= (UINT8)~val;            /* SMI_STS: write 1 to clear */
            else
                ich2_pm[offset] = val;
        }
        break;
    }
}

/* ================================================================== */
/* SMBus I/O read/write handlers                                       */
/* ================================================================== */

static UINT8 sm_read(UINT16 port)
{
    /* Check SMBus I/O decode: config 0x04 bit 0 (I/O Space Enable)
     * or config 0xD2 bit 0 (SMBus Host Enable) */
    if (((acpi_dev->config[0x04] & 0x01) == 0) &&
        ((acpi_dev->config[0xD2] & 0x01) == 0))
        return 0xFF;

    UINT16 offset = port - cur_sm_base;

    switch (offset) {
    case SM_STAT:    return smbus_stat;
    case SM_CTL:     smbus_index = 0; return smbus_ctl & 0x1F;
    case SM_CMD:     return smbus_cmd;
    case SM_ADDR:    return smbus_addr;
    case SM_DATA0:   return smbus_data0;
    case SM_DATA1:   return smbus_data1;
    case SM_BLKDATA: {
        UINT8 val = smbus_data[smbus_index];
        smbus_index = (smbus_index + 1) & 31;
        return val;
    }
    default:
        return 0;
    }
}

static void sm_write(UINT16 port, UINT8 val)
{
    if (((acpi_dev->config[0x04] & 0x01) == 0) &&
        ((acpi_dev->config[0xD2] & 0x01) == 0))
        return;

    UINT16 offset = port - cur_sm_base;

    switch (offset) {
    case SM_STAT:
        smbus_stat = 0;
        smbus_index = 0;
        break;
    case SM_CTL:
        smbus_ctl = val;
        if (val & SM_CTL_START)
            smbus_execute();
        break;
    case SM_CMD:     smbus_cmd = val;   break;
    case SM_ADDR:    smbus_addr = val;  break;
    case SM_DATA0:   smbus_data0 = val; break;
    case SM_DATA1:   smbus_data1 = val; break;
    case SM_BLKDATA:
        smbus_data[smbus_index] = val;
        smbus_index = (smbus_index + 1) & 31;
        break;
    default:
        break;
    }
}

/* ================================================================== */
/* I/O base address management                                         */
/* ================================================================== */

/*
 * Read the PM base address from config space (0x40-0x43).
 * Bit 0 is hardwired to 1 (I/O space indicator).
 * Bits 5:1 are reserved.  Effective base = value & ~0x3F.
 */
static UINT16 read_pm_base(void)
{
    if (g_ich2) { pci_device_t *l = ich2_lpc(); return l ? (UINT16)(pci_cfg_read32(l->config, 0x40) & 0xFF80u) : 0; }
    UINT32 val = pci_cfg_read32(acpi_dev->config, 0x40);
    return (UINT16)(val & ~0x3FU);
}

/*
 * Read the SM base address from config space (0x90-0x93).
 * Bit 0 is hardwired to 1.  Bits 3:1 reserved.
 * Effective base = value & ~0x0F.
 */
static UINT16 read_sm_base(void)
{
    if (g_ich2)   /* 1F.3: I/O BAR 20h (16 bytes), decoded when PCICMD I/O and HOSTC.HST_EN are on */
        return ((acpi_dev->config[PCI_COMMAND] & 0x01) && (acpi_dev->config[0x40] & 0x01))
               ? (UINT16)(pci_cfg_read32(acpi_dev->config, 0x20) & 0xFFF0u) : 0;
    UINT32 val = pci_cfg_read32(acpi_dev->config, 0x90);
    return (UINT16)(val & ~0x0FU);
}

/* PM block uses natural 16-bit accesses on PM1_STS/EN/CNT/TMR per
 * ACPI 2.0 spec — ACPICA/SeaBIOS commonly issue inw/outw on 4-byte-
 * aligned registers.  Wrap the byte handlers to expose the word
 * surface without letting the dispatch layer silently decompose. */
static UINT16 pm_read16(UINT16 port)
{
    /* PM_TMR is a free-running counter: one bus access = ONE sample.
     * The chained-byte path below samples it once per byte and can
     * assemble a torn value that overshoots the real count; SeaBIOS's
     * 24-bit wrap extension (timer_adjust_bits) then takes the next
     * honest (smaller) read for an overflow and advances its clock by
     * 2^24 ticks (+4.69 s) — every in-flight timeout shorter than that
     * expires instantly (intermittent "Timeout at ps2_recvbyte" +
     * dead keyboard from the never-read ACK plugging OBF). */
    if (pm_io_on()) {
        UINT16 offset = (UINT16)(port - cur_pm_base);
        if (offset == PM_TMR)
            return (UINT16)get_pmtmr();
        if (offset == PM_TMR + 2)
            return (UINT16)(get_pmtmr() >> 16);   /* bits 23:16, top byte 0 */
    }
    return (UINT16)pm_read(port) | ((UINT16)pm_read((UINT16)(port + 1)) << 8);
}

static void pm_write16(UINT16 port, UINT16 val)
{
    pm_write(port,              (UINT8)val);
    pm_write((UINT16)(port + 1),(UINT8)(val >> 8));
}

static UINT32 pm_read32(UINT16 port)
{
    /* Single-sample rule — see pm_read16.  This is the path SeaBIOS
     * actually takes (inl on PM_TMR). */
    if (pm_io_on()
        && (UINT16)(port - cur_pm_base) == PM_TMR)
        return get_pmtmr();   /* 24-bit value, bits 31:24 zero */
    return (UINT32)pm_read16(port)
         | ((UINT32)pm_read16((UINT16)(port + 2)) << 16);
}

static void pm_write32(UINT16 port, UINT32 val)
{
    pm_write16(port,              (UINT16)val);
    pm_write16((UINT16)(port + 2),(UINT16)(val >> 16));
}

/* §pm-awe — SeaBIOS moves the PM block to 0x600-0x63F when it finds our etc/table-loader, and an
 * AWE's first EMU8000 window sits at 0x620-0x623, inside it.  Those four are the PM block's GLBEN,
 * which neither SeaBIOS (GLBCTL at 28h) nor an ACPI OS (PM1, GPE) goes near, so the card keeps them.
 * Moving the block instead would change what every installed master's ACPI has seen. */
static UINT16 g_isa_first, g_isa_count;

void piix4_acpi_leave_ports(UINT16 first, UINT16 count)
{
    g_isa_first = first;
    g_isa_count = count;
}

/*
 * (Re-)register I/O handlers at the given PM base address.
 * Clears handlers at the old base first if it was nonzero.
 */
static void update_pm_io(UINT16 new_base)
{
    if (new_base == cur_pm_base)
        return;

    if (cur_pm_base != 0) {
        for (UINT16 i = 0; i < pm_io_len(); i++) {
            UINT16 p = (UINT16)(cur_pm_base + i);
            if (p >= g_isa_first && p < g_isa_first + g_isa_count)
                continue;                /* §pm-awe */
            ioport_set_read8 (p, NULL); ioport_set_write8(p, NULL);
            ioport_set_read16(p, NULL); ioport_set_write16(p, NULL);
            ioport_set_read32(p, NULL); ioport_set_write32(p, NULL);
        }
        ioport_set_bus(cur_pm_base, pm_io_len(), FALSE);
    }

    cur_pm_base = new_base;

    if (cur_pm_base != 0) {
        for (UINT16 i = 0; i < pm_io_len(); i++) {
            UINT16 p = (UINT16)(cur_pm_base + i);
            if (p >= g_isa_first && p < g_isa_first + g_isa_count)
                continue;                /* §pm-awe */
            ioport_set_read8 (p, pm_read);
            ioport_set_write8(p, pm_write);
            ioport_set_read16 (p, pm_read16);
            ioport_set_write16(p, pm_write16);
            ioport_set_read32 (p, pm_read32);
            ioport_set_write32(p, pm_write32);
        }
        /* PIIX4 function-3 internal registers — chipset-paced. */
        ioport_set_bus(cur_pm_base, pm_io_len(), TRUE);
        serial_print("[ACPI] PM base: 0x");
        serial_print_hex(cur_pm_base);
        serial_print("\n");
    }
}

static void update_sm_io(UINT16 new_base)
{
    if (new_base == cur_sm_base)
        return;

    if (cur_sm_base != 0) {
        for (UINT16 i = 0; i < 16; i++) {
            UINT16 p = (UINT16)(cur_sm_base + i);
            ioport_set_read8 (p, NULL); ioport_set_write8(p, NULL);
        }
        ioport_set_bus(cur_sm_base, 16, FALSE);
    }

    cur_sm_base = new_base;

    if (cur_sm_base != 0) {
        /* SMBus host I/F (PIIX4 4.2): all byte registers. */
        for (UINT16 i = 0; i < 16; i++) {
            UINT16 p = (UINT16)(cur_sm_base + i);
            ioport_set_read8 (p, sm_read);
            ioport_set_write8(p, sm_write);
        }
        /* PIIX4 function-3 internal registers — chipset-paced. */
        ioport_set_bus(cur_sm_base, 16, TRUE);
        serial_print("[ACPI] SM base: 0x");
        serial_print_hex(cur_sm_base);
        serial_print("\n");
    }
}

/* ================================================================== */
/* Config write callback                                               */
/* ================================================================== */

static void piix4_acpi_config_write(pci_device_t *dev, UINT8 reg,
                                    UINT8 old_val, UINT8 new_val)
{
    (void)dev;
    (void)old_val;
    (void)new_val;

    if (g_ich2) {                                  /* 1F.3: BAR 20h · PCICMD · HOSTC */
        if ((reg >= 0x20 && reg <= 0x23) || reg == PCI_COMMAND || reg == 0x40)
            update_sm_io(read_sm_base());
        return;
    }

    /* PM base address registers: 0x40-0x43 */
    if (reg >= 0x40 && reg <= 0x43)
        update_pm_io(read_pm_base());

    /* SM base address registers: 0x90-0x93 */
    if (reg >= 0x90 && reg <= 0x93)
        update_sm_io(read_sm_base());
}

/* ================================================================== */
/* ACPI enable/disable (called from PIIX3 APM handler)                 */
/* ================================================================== */

/* DEVACTB (config 0x58-0x5B) bit 25 — APMC_EN.
 *
 * This is the gate a QEMU-targeted SeaBIOS arms before it uses SMI: see
 * third_party/seabios/src/fw/smm.c::piix4_apmc_smm_setup(), which writes
 * `PIIX_DEVACTB | (1 << 25)` on the device it found by matching 8086:7113.
 * Measured on our machine 2026-08-12: `rdl cfg[58] = 00000000` then
 * `wrl cfg[58] = 02000000`.
 *
 * ★It is a SECOND, independent SMI gate next to the PIIX3 pair — this machine
 *   carries a PIIX3 ISA bridge AND a PIIX4 ACPI function, and the two firmwares
 *   we run arm different ones.  piix3.c consults both. */
/* LPC PMBASE 40h / ACPI_CNTL 44h changed (piix3.c ICH2 LPC) */
void piix4_acpi_ich2_lpc_changed(void)
{
    if (!g_ich2) return;
    update_pm_io(pm_io_on() ? read_pm_base() : 0);
    pm_update_sci();
}

BOOLEAN piix4_acpi_apmc_smi_enabled(void)
{
    if (g_ich2)   /* ICH2: SMI_EN APMC_EN (b5) with GBL_SMI_EN (b0) */
        return (ich2_pm[ICH2_SMI_EN] & (ICH2_APMC_EN | ICH2_GBL_SMI_EN)) == (ICH2_APMC_EN | ICH2_GBL_SMI_EN);
    return acpi_dev && (acpi_dev->config[0x5B] & 0x02) ? TRUE : FALSE;
}

void piix4_acpi_generate_smi(UINT8 value)
{
    /* Not every machine carries this function (machine.h::has_piix4_acpi).  On
     * one that does not, an APM_CNT write is just an APM command — there is no
     * SCI_EN to move, and the SMI it raises goes through the PIIX3 gate. */
    if (!acpi_dev) return;
    if (g_ich2) ich2_pm[ICH2_SMI_STS] |= ICH2_APM_STS;   /* SMI_STS APM_STS */

    /* ACPI spec 3.0, Section 4.7.2.5 */
    if (value == ACPI_ENABLE) {
        pm_cntrl |= SCI_EN;
        serial_print("[ACPI] ACPI enabled (SCI_EN=1)\n");
    } else if (value == ACPI_DISABLE) {
        pm_cntrl &= ~SCI_EN;
        serial_print("[ACPI] ACPI disabled (SCI_EN=0)\n");
    }
}

/* ================================================================== */
/* Power button relay (called from host SCI ISR)                       */
/* ================================================================== */

/* An OS here listens to the button (else pressing it cuts the power). */
BOOLEAN piix4_acpi_button_known(void) { return acpi_dev && (pm_cntrl & SCI_EN) ? TRUE : FALSE; }

void piix4_acpi_pwrbtn_press(void)
{
    if (!acpi_dev) {
        /* No ACPI on this machine at all — the button is wired the period way:
         * PWRBTN# straight to the supply.  Same outcome as the legacy branch
         * below, said out loud so a silent no-op is never mistaken for one. */
        serial_print("[PWRBTN] no ACPI on this machine — cutting power\n");
        host_power_off();
        return;
    }

    if (!(pm_cntrl & SCI_EN)) {
        /*
         * Legacy mode (ACPI not enabled): no OS to handle the SCI.
         * Real hardware would cut power directly via PWRBTN_OR#.
         */
        serial_print("[ACPI] Power button in legacy mode — powering off\n");
        host_power_off();
        return;
    }

    /* ACPI mode: set status and let the OS handle it via SCI. */
    pm_sts |= PWRBTN_STS;
    pm_update_sci();

    /* Arm the fallback for hung guests (Win98 freeze etc.).  Idempotent —
     * a second press while already armed keeps the original deadline,
     * matching real ATX where the override is a fixed time from the
     * first edge.  tsc_now() is pause-aware so the countdown freezes
     * if the guest is paused (UI menu open) and resumes on continue. */
    if (pwrbtn_timeout_tsc == 0)
        pwrbtn_timeout_tsc = guest_now() + PWRBTN_TIMEOUT_US * tsc_per_us;
}

/* ================================================================== */
/* Periodic tick — PWRBTN# fallback deadline check                     */
/* ================================================================== */

/*
 * Called on the GUEST clock domain so the deadline pauses with the
 * guest.  The check is cheap (one compare per tick) and fires at most
 * once per session — host_power_off does not return.
 */
static void piix4_acpi_tick(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;
    /* §pm-tmrof — the timer-overflow SCI must come by itself when PM_TMR bit 23 flips.  TMROF_STS used to be set only
     * lazily (when the guest read PM1_STS or wrote a PM register), so nothing raised the SCI: Windows' acpi.sys never
     * got the carry, and its PM-timer QueryPerformanceCounter fell back by 2^24 ticks every 4.69 s — XP's 3D screen
     * savers (time-based) jumped back to their start every ~4.7 s on every engine (12-01).  Bit 23 flips every 2.34 s;
     * Windows tolerates a late carry well inside that, so the 100 ms tick is enough. */
    if ((pm_en & TMROF_EN) && !(pm_sts & TMROF_STS)) {
        static UINT32 said;
        pm_update_sci();
        if ((pm_sts & TMROF_STS) && said < 2)
            serial_printf("[ACPI] §pm-tmrof: PM 타이머 오버플로 SCI (#%u)\n", (UINT64)++said);
    }
    if (pwrbtn_timeout_tsc != 0 && guest_now() >= pwrbtn_timeout_tsc) {
        serial_print("[ACPI] PWRBTN# fallback timeout — guest unresponsive, "
                     "forcing host shutdown\n");
        pwrbtn_timeout_tsc = 0;   /* defensive; host_power_off does not return */
        host_power_off();
    }
}

/* ================================================================== */
/* Reset                                                               */
/* ================================================================== */

static void piix4_acpi_reset_state(void)
{
    /* PM register state */
    pm_sts = 0;
    pm_en = 0;
    pm_cntrl = 0;
    tmr_overflow_time = 0xFFFFFF;
    sci_level = FALSE;
    pm_tmr_epoch_tsc = guest_now();
    pwrbtn_timeout_tsc = 0;

    /* SMBus register state */
    smbus_stat = 0;
    smbus_ctl = 0;
    smbus_cmd = 0;
    smbus_addr = 0;
    smbus_data0 = 0;
    smbus_data1 = 0;
    smbus_index = 0;
    for (int i = 0; i < 32; i++)
        smbus_data[i] = 0;

    /* I/O bases start at 0 (disabled) */
    cur_pm_base = 0;
    cur_sm_base = 0;
    for (int i = 0; i < 128; i++) ich2_pm[i] = 0;

    /* Config-space fields that real PIIX4 returns to reset defaults.
     * PMBA (0x40) / SMBA (0x90) back to disabled, decode-enable bits
     * cleared.  SeaBIOS POST will re-enable them via its own writes. */
    if (acpi_dev && g_ich2) {                      /* 1F.3 */
        UINT8 *c = acpi_dev->config;
        pci_cfg_write16(c, PCI_COMMAND, 0x0000);
        pci_cfg_write32(c, 0x20, 0x00000001u);
        c[0x40] = 0x00;
    } else if (acpi_dev) {
        UINT8 *c = acpi_dev->config;
        pci_cfg_write16(c, PCI_COMMAND, 0x0000);
        c[0x40] = 0x01; c[0x41] = 0x00; c[0x42] = 0x00; c[0x43] = 0x00;
        c[0x58] = 0x00; c[0x59] = 0x00;
        c[0x80] = 0x00;
        c[0x90] = 0x01; c[0x91] = 0x00; c[0x92] = 0x00; c[0x93] = 0x00;
    }
}

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

void piix4_acpi_init(void)
{
    pci_device_t *d = pci_add_device(0, 1, 3);
    if (!d) return;
    acpi_dev = d;

    UINT8 *c = d->config;

    /* ---- PCI config space header ---- */
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x8086);       /* Intel */
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x7113);       /* PIIX4 ACPI */
    c[PCI_REVISION_ID] = 0x03;
    c[PCI_CLASS_PROG]  = 0x00;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0680);     /* Bridge / Other */
    c[PCI_HEADER_TYPE] = 0x00;

    /* Command / Status — reset defaults (Bochs) */
    pci_cfg_write16(c, PCI_COMMAND, 0x0000);
    pci_cfg_write16(c, PCI_STATUS, 0x0280);           /* DEVSEL medium */

    /* Interrupt pin: INTA# */
    c[PCI_INTERRUPT_PIN] = PCI_PIN_INTA;

    /* ---- PM base (config 0x40-0x43) ---- */
    /* Bit 0 hardwired to 1 (I/O space). Initial base = 0x0000 (disabled). */
    c[0x40] = 0x01;  /* I/O indicator, base = 0 */

    /* ---- DEVACTB (config 0x58-0x59) ---- */
    c[0x58] = 0x00;
    c[0x59] = 0x00;

    /* ---- Device resource registers (Bochs reset values) ---- */
    c[0x5A] = 0x00;
    c[0x5B] = 0x00;
    c[0x5F] = 0x90;
    c[0x63] = 0x60;
    c[0x67] = 0x98;

    /* ---- PM I/O decode enable (config 0x80) ---- */
    /* Bit 0: ACPI I/O decode enable.  Default off. */
    c[0x80] = 0x00;

    /* ---- SM base (config 0x90-0x93) ---- */
    c[0x90] = 0x01;  /* I/O indicator, base = 0 */

    /* ---- Writable masks ---- */
    /* Command register */
    pci_set_writable_range(d, PCI_COMMAND, 2, 0xFF);
    /* Interrupt line */
    pci_set_writable(d, PCI_INTERRUPT_LINE, 0xFF);
    /* PM base: 0x40 bits 7:6 writable (low bits hardwired), 0x41-0x43 fully writable */
    pci_set_writable(d, 0x40, 0xC0);
    pci_set_writable_range(d, 0x41, 3, 0xFF);
    /* DEVACTB */
    pci_set_writable_range(d, 0x58, 2, 0xFF);
    /* Device resources */
    pci_set_writable_range(d, 0x5A, 2, 0xFF);
    pci_set_writable(d, 0x5F, 0xFF);
    pci_set_writable(d, 0x63, 0xFF);
    pci_set_writable(d, 0x67, 0xFF);
    /* PM I/O decode enable */
    pci_set_writable(d, 0x80, 0xFF);
    /* SM base: 0x90 bits 7:4 writable, 0x91-0x93 fully writable */
    pci_set_writable(d, 0x90, 0xF0);
    pci_set_writable_range(d, 0x91, 3, 0xFF);
    /* SMBus host config (0xD2) */
    pci_set_writable(d, 0xD2, 0xFF);

    /* Config write callback */
    d->write_cb = piix4_acpi_config_write;

    piix4_acpi_reset_state();

    /* PWRBTN# fallback deadline check — runs only when armed.  100 ms
     * cadence gives 4 s ± 100 ms granularity, well within the spirit
     * of the ATX HW override. */
    timer_register_bsp(piix4_acpi_tick, NULL, 100000);

    snapshot_register(&piix4_acpi_snap_ops);

    serial_print("[ACPI] PIIX4 ACPI controller initialized (0:1.3)\n");
}

/* P2 — the ICH2 flavour: SMBus controller 00:1F.3 (82801BA 2443h · ICH2 datasheet §15: SMB_BASE 20h I/O
 * 16 bytes · HOSTC 40h b0 HST_EN · INTB#) carries the same SMBus engine; the PM block follows the LPC. */
void piix4_acpi_init_ich2(void)
{
    pci_device_t *d = pci_add_device(0, 0x1F, 3);
    if (!d) return;
    acpi_dev = d;
    g_ich2 = TRUE;
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x8086);
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x2443);
    c[PCI_REVISION_ID] = 0x05;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0C05);     /* serial bus / SMBus */
    pci_cfg_write16(c, PCI_STATUS, 0x0280);
    c[PCI_INTERRUPT_PIN] = PCI_PIN_INTB;
    pci_set_writable(d, PCI_COMMAND, 0x01);           /* I/O space */
    pci_set_writable(d, 0x20, 0xF0); pci_set_writable(d, 0x21, 0xFF);   /* SMB_BASE 15:4 */
    pci_set_writable(d, 0x22, 0xFF); pci_set_writable(d, 0x23, 0xFF);   /* 31:16 — a sizing probe must read its 1s back */
    pci_set_writable(d, PCI_INTERRUPT_LINE, 0xFF);
    pci_set_writable(d, 0x40, 0x07);                  /* HOSTC: HST_EN · SMB_SMI_EN · I2C_EN */
    d->write_cb = piix4_acpi_config_write;
    piix4_acpi_reset_state();
    timer_register_bsp(piix4_acpi_tick, NULL, 100000);
    snapshot_register(&piix4_acpi_snap_ops);
    serial_print("[ACPI] ICH2 PM block (PMBASE from 00:1F.0) + SMBus 00:1F.3 (2443h)\n");
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* PM_TMR is anchored to pm_tmr_epoch_tsc — saved as elapsed TSC since */
/* the epoch and re-anchored on load so the timer reading at load      */
/* matches save (frozen-time semantics).  pwrbtn_timeout_tsc is also   */
/* TSC-anchored; saved as remaining TSC if armed.  Cached I/O bases   */
/* (cur_pm_base / cur_sm_base) come from config space — pci_emu's     */
/* config restore + i440fx_config_write would re-derive them, but we  */
/* don't run the config-write callback at load, so save them too.     */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    UINT16 pm_sts;
    UINT16 pm_en;
    UINT16 pm_cntrl;
    UINT16 cur_pm_base;
    UINT16 cur_sm_base;
    UINT8  sci_level;            /* BOOLEAN */
    UINT8  pwrbtn_armed;         /* BOOLEAN: pwrbtn_timeout_tsc valid */
    UINT64 pm_tmr_elapsed_tsc;   /* now_save - pm_tmr_epoch_tsc */
    UINT64 pwrbtn_remaining_tsc; /* pwrbtn_timeout_tsc - now_save (only if armed) */
    UINT64 tmr_overflow_time;    /* re-anchored along with epoch on load */
    UINT8  smbus_stat;
    UINT8  smbus_ctl;
    UINT8  smbus_cmd;
    UINT8  smbus_addr;
    UINT8  smbus_data0;
    UINT8  smbus_data1;
    UINT8  smbus_index;
    UINT8  reserved;
    UINT8  smbus_data[32];
} piix4_acpi_snap_v1_t;

/* P2 — on an ICH2 machine the payload carries ich2_pm[] after the v1 record (an older / PIIX4 payload is v1 alone). */
static UINT32 piix4_acpi_snap_size_fn(void)
{
    return (UINT32)sizeof(piix4_acpi_snap_v1_t) + (g_ich2 ? (UINT32)sizeof ich2_pm : 0u);
}

static void piix4_acpi_snap_save(void *buf)
{
    piix4_acpi_snap_v1_t *s = (piix4_acpi_snap_v1_t *)buf;
    UINT64 now = guest_now();

    s->pm_sts        = pm_sts;
    s->pm_en         = pm_en;
    s->pm_cntrl      = pm_cntrl;
    s->cur_pm_base   = cur_pm_base;
    s->cur_sm_base   = cur_sm_base;
    s->sci_level     = sci_level ? 1 : 0;

    s->pm_tmr_elapsed_tsc = (now > pm_tmr_epoch_tsc)
                            ? (now - pm_tmr_epoch_tsc) : 0;
    s->tmr_overflow_time  = tmr_overflow_time;

    s->pwrbtn_armed         = (pwrbtn_timeout_tsc != 0) ? 1 : 0;
    s->pwrbtn_remaining_tsc =
        (pwrbtn_timeout_tsc > now) ? (pwrbtn_timeout_tsc - now) : 0;

    s->smbus_stat  = smbus_stat;
    s->smbus_ctl   = smbus_ctl;
    s->smbus_cmd   = smbus_cmd;
    s->smbus_addr  = smbus_addr;
    s->smbus_data0 = smbus_data0;
    s->smbus_data1 = smbus_data1;
    s->smbus_index = smbus_index;
    s->reserved    = 0;
    for (UINTN i = 0; i < 32; i++) s->smbus_data[i] = smbus_data[i];
    if (g_ich2) {
        UINT8 *t = (UINT8 *)buf + sizeof(piix4_acpi_snap_v1_t);
        for (UINTN i = 0; i < sizeof ich2_pm; i++) t[i] = ich2_pm[i];
    }
}

static EFI_STATUS piix4_acpi_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(piix4_acpi_snap_v1_t)
        && !(g_ich2 && size == sizeof(piix4_acpi_snap_v1_t) + sizeof ich2_pm)) return EFI_COMPROMISED_DATA;
    const piix4_acpi_snap_v1_t *s = (const piix4_acpi_snap_v1_t *)buf;
    if (g_ich2) {
        const UINT8 *t = (const UINT8 *)buf + sizeof(piix4_acpi_snap_v1_t);
        for (UINTN i = 0; i < sizeof ich2_pm; i++) ich2_pm[i] = size > sizeof(piix4_acpi_snap_v1_t) ? t[i] : 0;
    }
    UINT64 now = guest_now();

    pm_sts      = s->pm_sts;
    pm_en       = s->pm_en;
    pm_cntrl    = s->pm_cntrl;
    sci_level   = s->sci_level ? TRUE : FALSE;

    /* Re-register PM/SMBus I/O port handlers at the saved base.  Cross-
     * boot loads a fresh-init state (cur_pm_base=0 / cur_sm_base=0, no
     * ioport handlers registered) — direct assignment of cur_*_base
     * would skip update_*_io's no-op short-circuit and leave 0x600+ /
     * 0x900+ unregistered, so guest reads of PM_TMR return 0xFF stuck
     * and any wait-on-timer in BIOS hangs.  Force a 0 → saved transition. */
    UINT16 saved_pm_base = s->cur_pm_base;
    UINT16 saved_sm_base = s->cur_sm_base;
    cur_pm_base = 0;
    cur_sm_base = 0;
    update_pm_io(saved_pm_base);
    update_sm_io(saved_sm_base);

    /* Re-anchor PM_TMR so reads return the same count as at save. */
    pm_tmr_epoch_tsc =
        (s->pm_tmr_elapsed_tsc <= now) ? (now - s->pm_tmr_elapsed_tsc) : now;
    tmr_overflow_time = s->tmr_overflow_time;

    pwrbtn_timeout_tsc =
        s->pwrbtn_armed ? (now + s->pwrbtn_remaining_tsc) : 0;

    smbus_stat  = s->smbus_stat;
    smbus_ctl   = s->smbus_ctl;
    smbus_cmd   = s->smbus_cmd;
    smbus_addr  = s->smbus_addr;
    smbus_data0 = s->smbus_data0;
    smbus_data1 = s->smbus_data1;
    smbus_index = s->smbus_index;
    for (UINTN i = 0; i < 32; i++) smbus_data[i] = s->smbus_data[i];
    return EFI_SUCCESS;
}

static snapshot_device_ops_t piix4_acpi_snap_ops = {
    .name        = "piix4_acpi",
    .magic       = 0x49504341U,    /* 'ACPI' */
    .version     = 1,
    .size        = piix4_acpi_snap_size_fn,
    .fingerprint = NULL,
    .save        = piix4_acpi_snap_save,
    .load        = piix4_acpi_snap_load,
};
