#ifndef CMOS_SPEC_H
#define CMOS_SPEC_H

/*
 * MC146818 RTC/CMOS hardware register specification.
 *
 * Pure constants only — no functions, no framework dependencies.
 * Includes both I/O port addresses and CMOS register indices.
 */

/* ================================================================== */
/* I/O ports                                                           */
/* ================================================================== */

#define PORT_CMOS_INDEX             0x0070  /* CMOS address (bit 7 = NMI mask) */
#define PORT_CMOS_DATA              0x0071  /* CMOS data */

#define NMI_DISABLE_BIT             0x80

/* ================================================================== */
/* RTC time/date registers                                             */
/* ================================================================== */

#define CMOS_RTC_SECONDS            0x00
#define CMOS_RTC_SECONDS_ALARM      0x01
#define CMOS_RTC_MINUTES            0x02
#define CMOS_RTC_MINUTES_ALARM      0x03
#define CMOS_RTC_HOURS              0x04
#define CMOS_RTC_HOURS_ALARM        0x05
#define CMOS_RTC_WEEKDAY            0x06
#define CMOS_RTC_DAY                0x07
#define CMOS_RTC_MONTH              0x08
#define CMOS_RTC_YEAR               0x09
#define CMOS_RTC_CENTURY            0x32

/* ================================================================== */
/* Status registers                                                    */
/* ================================================================== */

#define CMOS_STATUS_A               0x0A
#define CMOS_STATUS_B               0x0B
#define CMOS_STATUS_C               0x0C
#define CMOS_STATUS_D               0x0D

/* Status Register B bits */
#define RTC_B_SET                   0x80    /* Halt clock updates */
#define RTC_B_PIE                   0x40    /* Periodic interrupt enable */
#define RTC_B_AIE                   0x20    /* Alarm interrupt enable */
#define RTC_B_UIE                   0x10    /* Update-ended interrupt enable */
#define RTC_B_SQWE                  0x08    /* Square-wave output enable */
#define RTC_B_DM                    0x04    /* 1 = binary, 0 = BCD */
#define RTC_B_24HR                  0x02    /* 24-hour mode */
#define RTC_B_DSE                   0x01    /* Daylight savings enable */

/* Status Register C bits (all read-to-clear) */
#define RTC_C_IRQF                  0x80    /* Any enabled source pending */
#define RTC_C_PF                    0x40    /* Periodic fired */
#define RTC_C_AF                    0x20    /* Alarm matched */
#define RTC_C_UF                    0x10    /* Update-ended fired */

/* ================================================================== */
/* BIOS configuration registers (from SeaBIOS)                         */
/* ================================================================== */

#define CMOS_RESET_CODE             0x0F
#define CMOS_FLOPPY_DRIVE_TYPE      0x10
#define CMOS_DISK_DATA              0x12
#define CMOS_EQUIPMENT_INFO         0x14
#define CMOS_DISK_DRIVE1_TYPE       0x19
#define CMOS_DISK_DRIVE2_TYPE       0x1A
#define CMOS_DISK_DRIVE1_CYL        0x1B
#define CMOS_DISK_DRIVE2_CYL        0x24
#define CMOS_MEM_EXTMEM_LOW         0x30
#define CMOS_MEM_EXTMEM_HIGH        0x31
#define CMOS_CENTURY                0x32
#define CMOS_MEM_EXTMEM2_LOW        0x34
#define CMOS_MEM_EXTMEM2_HIGH       0x35
#define CMOS_BIOS_BOOTFLAG1         0x38
#define CMOS_BIOS_DISKTRANSFLAG     0x39
#define CMOS_BIOS_BOOTFLAG2         0x3D
#define CMOS_MEM_HIGHMEM_LOW        0x5B
#define CMOS_MEM_HIGHMEM_MID        0x5C
#define CMOS_MEM_HIGHMEM_HIGH       0x5D
#define CMOS_BIOS_SMP_COUNT         0x5F

#endif /* CMOS_SPEC_H */
