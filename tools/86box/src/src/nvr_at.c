/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Implement a more-or-less defacto-standard RTC/NVRAM.
 *
 *          When IBM released the PC/AT machine, it came standard with a
 *          battery-backed RTC chip to keep the time of day, something
 *          that was optional on standard PC's with a myriad variants
 *          being put on the market, often on cheap multi-I/O cards.
 *
 *          The PC/AT had an on-board DS12885-series chip ("the black
 *          block") which was an RTC/clock chip with onboard oscillator
 *          and a backup battery (hence the big size.) The chip also had
 *          a small amount of RAM bytes available to the user, which was
 *          used by IBM's ROM BIOS to store machine configuration data.
 *          Later versions and clones used the 12886 and/or 1288(C)7
 *          series, or the MC146818 series, all with an external battery.
 *          Many of those batteries would create corrosion issues later
 *          on in mainboard life...
 *
 *          Since then, pretty much any PC has an implementation of that
 *          device, which became known as the "nvr" or "cmos".
 *
 * NOTES    Info extracted from the data sheets:
 *
 *          * The century register at location 32h is a BCD register
 *            designed to automatically load the BCD value 20 as the
 *            year register changes from 99 to 00.  The MSB of this
 *            register is not affected when the load of 20 occurs,
 *            and remains at the value written by the user.
 *
 *          * Rate Selector (RS3:RS0)
 *            These four rate-selection bits select one of the 13
 *            taps on the 15-stage divider or disable the divider
 *            output.  The tap selected can be used to generate an
 *            output square wave (SQW pin) and/or a periodic interrupt.
 *
 *            The user can do one of the following:
 *             - enable the interrupt with the PIE bit;
 *             - enable the SQW output pin with the SQWE bit;
 *             - enable both at the same time and the same rate; or
 *             - enable neither.
 *
 *            Table 3 lists the periodic interrupt rates and the square
 *            wave frequencies that can be chosen with the RS bits.
 *            These four read/write bits are not affected by !RESET.
 *
 *          * Oscillator (DV2:DV0)
 *            These three bits are used to turn the oscillator on or
 *            off and to reset the countdown chain.  A pattern of 010
 *            is the only combination of bits that turn the oscillator
 *            on and allow the RTC to keep time.  A pattern of 11x
 *            enables the oscillator but holds the countdown chain in
 *            reset.  The next update occurs at 500ms after a pattern
 *            of 010 is written to DV0, DV1, and DV2.
 *
 *          * Update-In-Progress (UIP)
 *            This bit is a status flag that can be monitored. When the
 *            UIP bit is a 1, the update transfer occurs soon.  When
 *            UIP is a 0, the update transfer does not occur for at
 *            least 244us.  The time, calendar, and alarm information
 *            in RAM is fully available for access when the UIP bit
 *            is 0.  The UIP bit is read-only and is not affected by
 *            !RESET.  Writing the SET bit in Register B to a 1
 *            inhibits any update transfer and clears the UIP status bit.
 *
 *          * Daylight Saving Enable (DSE)
 *            This bit is a read/write bit that enables two daylight
 *            saving adjustments when DSE is set to 1.  On the first
 *            Sunday in April (or the last Sunday in April in the
 *            MC146818A), the time increments from 1:59:59 AM to
 *            3:00:00 AM.  On the last Sunday in October when the time
 *            first reaches 1:59:59 AM, it changes to 1:00:00 AM.
 *
 *            When DSE is enabled, the internal logic test for the
 *            first/last Sunday condition at midnight.  If the DSE bit
 *            is not set when the test occurs, the daylight saving
 *            function does not operate correctly.  These adjustments
 *            do not occur when the DSE bit is 0. This bit is not
 *            affected by internal functions or !RESET.
 *
 *          * 24/12
 *            The 24/12 control bit establishes the format of the hours
 *            byte. A 1 indicates the 24-hour mode and a 0 indicates
 *            the 12-hour mode.  This bit is read/write and is not
 *            affected by internal functions or !RESET.
 *
 *          * Data Mode (DM)
 *            This bit indicates whether time and calendar information
 *            is in binary or BCD format.  The DM bit is set by the
 *            program to the appropriate format and can be read as
 *            required.  This bit is not modified by internal functions
 *            or !RESET. A 1 in DM signifies binary data, while a 0 in
 *            DM specifies BCD data.
 *
 *          * Square-Wave Enable (SQWE)
 *            When this bit is set to 1, a square-wave signal at the
 *            frequency set by the rate-selection bits RS3-RS0 is driven
 *            out on the SQW pin.  When the SQWE bit is set to 0, the
 *            SQW pin is held low. SQWE is a read/write bit and is
 *            cleared by !RESET.  SQWE is low if disabled, and is high
 *            impedance when VCC is below VPF. SQWE is cleared to 0 on
 *            !RESET.
 *
 *          * Update-Ended Interrupt Enable (UIE)
 *            This bit is a read/write bit that enables the update-end
 *            flag (UF) bit in Register C to assert !IRQ.  The !RESET
 *            pin going low or the SET bit going high clears the UIE bit.
 *            The internal functions of the device do not affect the UIE
 *            bit, but is cleared to 0 on !RESET.
 *
 *          * Alarm Interrupt Enable (AIE)
 *            This bit is a read/write bit that, when set to 1, permits
 *            the alarm flag (AF) bit in Register C to assert !IRQ.  An
 *            alarm interrupt occurs for each second that the three time
 *            bytes equal the three alarm bytes, including a don't-care
 *            alarm code of binary 11XXXXXX.  The AF bit does not
 *            initiate the !IRQ signal when the AIE bit is set to 0.
 *            The internal functions of the device do not affect the AIE
 *            bit, but is cleared to 0 on !RESET.
 *
 *          * Periodic Interrupt Enable (PIE)
 *            The PIE bit is a read/write bit that allows the periodic
 *            interrupt flag (PF) bit in Register C to drive the !IRQ pin
 *            low.  When the PIE bit is set to 1, periodic interrupts are
 *            generated by driving the !IRQ pin low at a rate specified
 *            by the RS3-RS0 bits of Register A.  A 0 in the PIE bit
 *            blocks the !IRQ output from being driven by a periodic
 *            interrupt, but the PF bit is still set at the periodic
 *            rate.  PIE is not modified b any internal device functions,
 *            but is cleared to 0 on !RESET.
 *
 *          * SET
 *            When the SET bit is 0, the update transfer functions
 *            normally by advancing the counts once per second.  When
 *            the SET bit is written to 1, any update transfer is
 *            inhibited, and the program can initialize the time and
 *            calendar bytes without an update occurring in the midst of
 *            initializing. Read cycles can be executed in a similar
 *            manner. SET is a read/write bit and is not affected by
 *            !RESET or internal functions of the device.
 *
 *          * Update-Ended Interrupt Flag (UF)
 *            This bit is set after each update cycle. When the UIE
 *            bit is set to 1, the 1 in UF causes the IRQF bit to be
 *            a 1, which asserts the !IRQ pin.  This bit can be
 *            cleared by reading Register C or with a !RESET.
 *
 *          * Alarm Interrupt Flag (AF)
 *            A 1 in the AF bit indicates that the current time has
 *            matched the alarm time.  If the AIE bit is also 1, the
 *            !IRQ pin goes low and a 1 appears in the IRQF bit. This
 *            bit can be cleared by reading Register C or with a
 *            !RESET.
 *
 *          * Periodic Interrupt Flag (PF)
 *            This bit is read-only and is set to 1 when an edge is
 *            detected on the selected tap of the divider chain.  The
 *            RS3 through RS0 bits establish the periodic rate. PF is
 *            set to 1 independent of the state of the PIE bit.  When
 *            both PF and PIE are 1s, the !IRQ signal is active and
 *            sets the IRQF bit. This bit can be cleared by reading
 *            Register C or with a !RESET.
 *
 *          * Interrupt Request Flag (IRQF)
 *            The interrupt request flag (IRQF) is set to a 1 when one
 *            or more of the following are true:
 *             - PF == PIE == 1
 *             - AF == AIE == 1
 *             - UF == UIE == 1
 *            Any time the IRQF bit is a 1, the !IRQ pin is driven low.
 *            All flag bits are cleared after Register C is read by the
 *            program or when the !RESET pin is low.
 *
 *          * Valid RAM and Time (VRT)
 *            This bit indicates the condition of the battery connected
 *            to the VBAT pin. This bit is not writeable and should
 *            always be 1 when read.  If a 0 is ever present, an
 *            exhausted internal lithium energy source is indicated and
 *            both the contents of the RTC data and RAM data are
 *            questionable.  This bit is unaffected by !RESET.
 *
 *          This file implements a generic version of the RTC/NVRAM chip,
 *          including the later update (DS12887A) which implemented a
 *          "century" register to be compatible with Y2K.
 *
 *
 *
 * Authors: Fred N. van Kempen, <decwiz@yahoo.com>
 *          Miran Grca, <mgrca8@gmail.com>
 *          Mahod,
 *
 *          Copyright 2017-2020 Fred N. van Kempen.
 *          Copyright 2016-2020 Miran Grca.
 *          Copyright 2016-2020 Mahod.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free  Software  Foundation; either  version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is  distributed in the hope that it will be useful, but
 * WITHOUT   ANY  WARRANTY;  without  even   the  implied  warranty  of
 * MERCHANTABILITY  or FITNESS  FOR A PARTICULAR  PURPOSE. See  the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the:
 *
 *   Free Software Foundation, Inc.
 *   59 Temple Place - Suite 330
 *   Boston, MA 02111-1307
 *   USA.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#include <time.h>
#include <86box/86box.h>
#include "cpu.h"
#include <86box/machine.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/nmi.h>
#include <86box/pic.h>
#include <86box/timer.h>
#include <86box/pit.h>
#include <86box/rom.h>
#include <86box/device.h>
#include <86box/nvr.h>
#include <86box/osa_snap.h>

/* RTC registers and bit definitions. */
#define RTC_SECONDS                  0
#define RTC_ALSECONDS                1
/* Alarm time is not set. */
#define AL_DONTCARE               0xc0
#define RTC_MINUTES                  2
#define RTC_ALMINUTES                3
#define RTC_HOURS                    4
/* PM flag if 12h format in use. */
#define RTC_AMPM                  0x80
#define RTC_ALHOURS                  5
#define RTC_DOW                      6
#define RTC_DOM                      7
#define RTC_MONTH                    8
#define RTC_YEAR                     9
#define RTC_REGA                    10
#define REGA_UIP                  0x80
#define REGA_DV2                  0x40
#define REGA_DV1                  0x20
#define REGA_DV0                  0x10
#define REGA_DV                   0x70
#define REGA_RS3                  0x08
#define REGA_RS2                  0x04
#define REGA_RS1                  0x02
#define REGA_RS0                  0x01
#define REGA_RS                   0x0f
#define RTC_REGB                    11
#define REGB_SET                  0x80
#define REGB_PIE                  0x40
#define REGB_AIE                  0x20
#define REGB_UIE                  0x10
#define REGB_SQWE                 0x08
#define REGB_DM                   0x04
#define REGB_2412                 0x02
#define REGB_DSE                  0x01
#define RTC_REGC                    12
#define REGC_IRQF                 0x80
#define REGC_PF                   0x40
#define REGC_AF                   0x20
#define REGC_UF                   0x10
#define RTC_REGD                    13
#define REGD_VRT                  0x80
/* VIA VT82C586B - alarm day. */
#define RTC_ALDAY                 0x7d
/* VIA VT82C586B - alarm month. */
#define RTC_ALMONTH               0x7e

/* Day of Month Alarm for SiS. */
#define RTC_ALDAY_SIS             0x7e
/* Month Alarm for SiS. */
#define RTC_ALMONTH_SIS           0x7f

/* Number of registers. */
#define RTC_REGS                    14

typedef struct local_t {
    int8_t stat;

    uint8_t cent;
    uint8_t def;
    uint8_t read_addr;
    uint8_t wp_0d;
    uint8_t wp_32;
    uint8_t irq_state;
    uint8_t smi_status;

    uint8_t  wp[2];
    uint8_t  bank[8];
    uint8_t *lock;

    int16_t count;
    int16_t state;

    uint16_t  flags;
    uint16_t  default_addr;

    uint16_t  addr[8];

    int32_t smi_enable;

    uint64_t   ecount;
    uint64_t   rtc_time;
    pc_timer_t update_timer;
    pc_timer_t rtc_timer;
} local_t;

static uint8_t nvr_at_inited = 0;

/* Get the current NVR time. */
static void
time_get(nvr_t *nvr, struct tm *tm)
{
    const local_t *local = (local_t *) nvr->data;
    int8_t         temp;

    if (nvr->regs[RTC_REGB] & REGB_DM) {
        /* NVR is in Binary data mode. */
        tm->tm_sec  = nvr->regs[RTC_SECONDS];
        tm->tm_min  = nvr->regs[RTC_MINUTES];
        temp        = nvr->regs[RTC_HOURS];
        tm->tm_wday = (nvr->regs[RTC_DOW] - 1);
        tm->tm_mday = nvr->regs[RTC_DOM];
        tm->tm_mon  = (nvr->regs[RTC_MONTH] - 1);
        tm->tm_year = nvr->regs[RTC_YEAR];
        if (local->cent != 0xFF)
            tm->tm_year += (nvr->regs[local->cent] * 100) - 1900;
    } else {
        /* NVR is in BCD data mode. */
        tm->tm_sec  = RTC_DCB(nvr->regs[RTC_SECONDS]);
        tm->tm_min  = RTC_DCB(nvr->regs[RTC_MINUTES]);
        temp        = RTC_DCB(nvr->regs[RTC_HOURS]);
        tm->tm_wday = (RTC_DCB(nvr->regs[RTC_DOW]) - 1);
        tm->tm_mday = RTC_DCB(nvr->regs[RTC_DOM]);
        tm->tm_mon  = (RTC_DCB(nvr->regs[RTC_MONTH]) - 1);
        tm->tm_year = RTC_DCB(nvr->regs[RTC_YEAR]);
        if (local->cent != 0xFF)
            tm->tm_year += (RTC_DCB(nvr->regs[local->cent]) * 100) - 1900;
    }

    /* Adjust for 12/24 hour mode. */
    if (nvr->regs[RTC_REGB] & REGB_2412)
        tm->tm_hour = temp;
    else
        tm->tm_hour = ((temp & ~RTC_AMPM) % 12) + ((temp & RTC_AMPM) ? 12 : 0);
}

/* Set the current NVR time. */
static void
time_set(nvr_t *nvr, struct tm *tm)
{
    const local_t *local = (local_t *) nvr->data;
    int            year  = (tm->tm_year + 1900);

    if (nvr->regs[RTC_REGB] & REGB_DM) {
        /* NVR is in Binary data mode. */
        nvr->regs[RTC_SECONDS] = tm->tm_sec;
        nvr->regs[RTC_MINUTES] = tm->tm_min;
        nvr->regs[RTC_DOW]     = (tm->tm_wday + 1);
        nvr->regs[RTC_DOM]     = tm->tm_mday;
        nvr->regs[RTC_MONTH]   = (tm->tm_mon + 1);
        nvr->regs[RTC_YEAR]    = (year % 100);
        if (local->cent != 0xFF)
            nvr->regs[local->cent] = (year / 100);

        if (nvr->regs[RTC_REGB] & REGB_2412) {
            /* NVR is in 24h mode. */
            nvr->regs[RTC_HOURS] = tm->tm_hour;
        } else {
            /* NVR is in 12h mode. */
            nvr->regs[RTC_HOURS] = (tm->tm_hour % 12) ? (tm->tm_hour % 12) : 12;
            if (tm->tm_hour > 11)
                nvr->regs[RTC_HOURS] |= RTC_AMPM;
        }
    } else {
        /* NVR is in BCD data mode. */
        nvr->regs[RTC_SECONDS] = RTC_BCD(tm->tm_sec);
        nvr->regs[RTC_MINUTES] = RTC_BCD(tm->tm_min);
        nvr->regs[RTC_DOW]     = RTC_BCD(tm->tm_wday + 1);
        nvr->regs[RTC_DOM]     = RTC_BCD(tm->tm_mday);
        nvr->regs[RTC_MONTH]   = RTC_BCD(tm->tm_mon + 1);
        nvr->regs[RTC_YEAR]    = RTC_BCD(year % 100);
        if (local->cent != 0xFF)
            nvr->regs[local->cent] = RTC_BCD(year / 100);

        if (nvr->regs[RTC_REGB] & REGB_2412) {
            /* NVR is in 24h mode. */
            nvr->regs[RTC_HOURS] = RTC_BCD(tm->tm_hour);
        } else {
            /* NVR is in 12h mode. */
            nvr->regs[RTC_HOURS] = (tm->tm_hour % 12)
                ? RTC_BCD(tm->tm_hour % 12)
                : RTC_BCD(12);
            if (tm->tm_hour > 11)
                nvr->regs[RTC_HOURS] |= RTC_AMPM;
        }
    }
}

/* Check if the current time matches a set alarm time. */
static int8_t
check_alarm(nvr_t *nvr, int8_t addr)
{
    return ((nvr->regs[addr + 1] == nvr->regs[addr]) || ((nvr->regs[addr + 1] & AL_DONTCARE) == AL_DONTCARE));
}

/* Check for VIA stuff. */
static int8_t
check_alarm_via(nvr_t *nvr, int8_t addr, int8_t addr_2)
{
    const local_t *local = (local_t *) nvr->data;

    if (local->cent == RTC_CENTURY_VIA) {
        return ((nvr->regs[addr_2] == nvr->regs[addr]) || ((nvr->regs[addr_2] & AL_DONTCARE) == AL_DONTCARE));
    } else
        return 1;
}

static void
timer_update_irq(nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;
    uint8_t irq = (nvr->regs[RTC_REGB] & nvr->regs[RTC_REGC]) & (REGB_UIE | REGB_AIE | REGB_PIE);

    if (irq || (local->irq_state != !!irq)) {
        if (irq) {
            nvr->regs[RTC_REGC] |= REGC_IRQF;
            picintlevel(1 << nvr->irq, &local->irq_state);
            if (local->smi_enable) {
                smi_raise();
                local->smi_status = 1;
            }
        } else {
            nvr->regs[RTC_REGC] &= ~REGC_IRQF;
            picintclevel(1 << nvr->irq, &local->irq_state);
        }
    }
}

/* Update the NVR registers from the internal clock. */
static void
timer_update(void *priv)
{
    nvr_t    *nvr   = (nvr_t *) priv;
    local_t  *local = (local_t *) nvr->data;
    struct tm tm;

    if (local->ecount == (244ULL * TIMER_USEC)) {
        rtc_tick();

        /* Get the current time from the internal clock. */
        nvr_time_get(&tm);

        /* Update registers with current time. */
        time_set(nvr, &tm);

        /* Check for any alarms we need to handle. */
        if (check_alarm(nvr, RTC_SECONDS) && check_alarm(nvr, RTC_MINUTES) && check_alarm(nvr, RTC_HOURS) &&
            check_alarm_via(nvr, RTC_DOM, RTC_ALDAY) && check_alarm_via(nvr, RTC_MONTH, RTC_ALMONTH) /* &&
            check_alarm_via(nvr, RTC_DOM, RTC_ALDAY_SIS) && check_alarm_via(nvr, RTC_MONTH, RTC_ALMONTH_SIS) */) {
            nvr->regs[RTC_REGC] |= REGC_AF;
            timer_update_irq(nvr);
        }

        /* Schedule the end of the update. */
        local->ecount = 1984ULL * TIMER_USEC;
        timer_set_delay_u64(&local->update_timer, local->ecount);
    } else {
        /*
         * The flag and interrupt should be issued
         * on update ended, not started.
         */
        nvr->regs[RTC_REGC] |= REGC_UF;
        timer_update_irq(nvr);

        /* Clear update status. */
        local->stat = 0x00;

        local->ecount = 0LL;
    }
}

static void
timer_load_count(nvr_t *nvr)
{
    int      c     = nvr->regs[RTC_REGA] & REGA_RS;
    local_t *local = (local_t *) nvr->data;

    timer_disable(&local->rtc_timer);

    if ((nvr->regs[RTC_REGA] & 0x70) != 0x20) {
        local->state = 0;
        return;
    }

    local->state = 1;

    switch (c) {
        case 0:
            local->state = 0;
            break;
        case 1:
        case 2:
            local->count = 1 << (c + 6);
            timer_set_delay_u64(&local->rtc_timer, (local->count) * RTCCONST);
            break;
        default:
            local->count = 1 << (c - 1);
            timer_set_delay_u64(&local->rtc_timer, (local->count) * RTCCONST);
            break;
    }
}

static void
timer_intr(void *priv)
{
    nvr_t         *nvr   = (nvr_t *) priv;
    const local_t *local = (local_t *) nvr->data;

    if (local->state == 1) {
        timer_load_count(nvr);

        nvr->regs[RTC_REGC] |= REGC_PF;
        timer_update_irq(nvr);
    }
}

/* Callback from internal clock, another second passed. */
static void
timer_tick(nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;

    /* Only update it there is no SET in progress.
       Also avoid updating it is DV2-DV0 are not set to 0, 1, 0. */
    if (((nvr->regs[RTC_REGA] & 0x70) == 0x20) && !(nvr->regs[RTC_REGB] & REGB_SET)) {
        /* Set the UIP bit, announcing the update. */
        local->stat = REGA_UIP;

        /* Schedule the actual update. */
        local->ecount = 244ULL * TIMER_USEC;
        timer_set_delay_u64(&local->update_timer, local->ecount);
    }
}

static void
nvr_reg_common_write(uint16_t reg, uint8_t val, nvr_t *nvr, local_t *local)
{
    if (local->lock[reg])
        return;
    if ((reg == 0x2c) && (local->flags & FLAG_AMI_1994_HACK))
        nvr->is_new = 0;
    if ((reg == 0x2d) && (local->flags & FLAG_AMI_1992_HACK))
        nvr->is_new = 0;
    if ((reg == 0x52) && (local->flags & FLAG_AMI_1995_HACK))
        nvr->is_new = 0;
    if ((reg == 0x54) && (local->flags & FLAG_AMI_1999_HACK))
        nvr->is_new = 0;
    if ((reg == 0x55) && (local->flags & FLAG_AMI_1999J_HACK))
        nvr->is_new = 0;
    if ((reg >= 0x38) && (reg <= 0x3f) && local->wp[0])
        return;
    if ((reg >= 0xb8) && (reg <= 0xbf) && local->wp[1])
        return;
    if (nvr->regs[reg] != val) {
        nvr->regs[reg] = val;
        if ((reg >= 0x0d) && ((local->cent == 0xff) || (reg != local->cent)))
            nvr_dosave     = 1;
    }
}

/* This must be exposed because ACPI uses it. */
void
nvr_reg_write(uint16_t reg, uint8_t val, void *priv)
{
    nvr_t    *nvr   = (nvr_t *) priv;
    local_t  *local = (local_t *) nvr->data;
    struct tm tm;
    uint8_t   old;

    old = nvr->regs[reg];
    switch (reg) {
        case RTC_SECONDS: /* bit 7 of seconds is read-only */
            nvr_reg_common_write(reg, val & 0x7f, nvr, local);
            break;

        case RTC_REGA:
            if ((val & nvr->regs[RTC_REGA]) & ~REGA_UIP) {
                nvr->regs[RTC_REGA] = (nvr->regs[RTC_REGA] & REGA_UIP) | (val & ~REGA_UIP);
                timer_load_count(nvr);
            }
            break;

        case RTC_REGB:
            if (((old ^ val) & REGB_SET) && (val & REGB_SET)) {
                /* According to the datasheet... */
                val &= ~REGB_UIE;
                local->stat &= ~REGA_UIP;
            }

            nvr->regs[RTC_REGB] = val;
            timer_update_irq(nvr);
            break;

        case RTC_REGC: /* R/O */
            break;

        case RTC_REGD: /* R/O */
            /* This is needed for VIA, where writing to this register changes a write-only
               bit whose value is read from power management register 42. */
            nvr->regs[RTC_REGD] = val & 0x80;
            break;

        case 0x32:
            if ((reg == 0x32) && (local->cent == RTC_CENTURY_VIA) && local->wp_32)
                break;
            nvr_reg_common_write(reg, val, nvr, local);
            break;

        case 0x39:
            if (machines[machine].init == machine_at_bx6_init)
                nvr_reg_common_write(reg, val | 0x08, nvr, local);
            else
                nvr_reg_common_write(reg, val, nvr, local);
            break;

        default: /* non-RTC registers are just NVRAM */
            nvr_reg_common_write(reg, val, nvr, local);
            break;
    }

    if ((reg < RTC_REGA) || ((local->cent != 0xff) && (reg == local->cent))) {
        if ((reg != 1) && (reg != 3) && (reg != 5)) {
            if ((old != val) && !(time_sync & TIME_SYNC_ENABLED)) {
                /* Update internal clock. */
                time_get(nvr, &tm);
                nvr_time_set(&tm);
                // nvr_dosave = 1;
            }
        }
    }
}

/* Write to one of the NVR registers. */
static void
nvr_write(uint16_t addr, uint8_t val, void *priv)
{
    nvr_t   *nvr     = (nvr_t *) priv;
    local_t *local   = (local_t *) nvr->data;
    uint8_t  addr_id = (addr & 0x0e) >> 1;

    cycles -= ISA_CYCLES(8);

    if (local->bank[addr_id] == 0xff)
        return;

    if (addr & 1) {
#if 0
        if (local->bank[addr_id] == 0xff)
            return;
#endif
        nvr_reg_write(local->addr[addr_id], val, priv);
    } else {
        local->addr[addr_id] = (val & (nvr->size - 1));
        /* Some chipsets use a 256 byte NVRAM but ports 70h and 71h always access only 128 bytes. */
        if (addr_id == 0x0) {
            local->addr[addr_id] &= 0x7f;
            /* Needed for OPTi 82C601/82C602 and NSC PC87306. */
            if (local->flags & FLAG_MULTI_BANK)
                local->addr[addr_id] |= (0x80 * local->bank[addr_id]);
        } else if ((addr_id == 0x1) && (local->flags & FLAG_PIIX4))
            local->addr[addr_id] = (local->addr[addr_id] & 0x7f) | 0x80;
        if (local->bank[addr_id] > 0)
            local->addr[addr_id] = (local->addr[addr_id] & 0x7f) | (0x80 * local->bank[addr_id]);
        if (!(local->flags & FLAG_NO_NMI))
            nmi_mask = (~val & 0x80);
    }
}

/* Get the NVR register index (used for APC). */
uint8_t
nvr_get_index(void *priv, uint8_t addr_id)
{
    nvr_t   *nvr     = (nvr_t *) priv;
    local_t *local   = (local_t *) nvr->data;
    uint8_t  ret;

    ret = local->addr[addr_id];

    return ret;
}

/* Read from one of the NVR registers. */
static uint8_t
nvr_read(uint16_t addr, void *priv)
{
    nvr_t         *nvr   = (nvr_t *) priv;
    const local_t *local = (local_t *) nvr->data;
    uint8_t        ret = 0xff;
    uint8_t        addr_id = (addr & 0x0e) >> 1;
    uint16_t       i;
    uint16_t       checksum = 0x0000;

    cycles -= ISA_CYCLES(8);

    if (local->bank[addr_id] == 0xff)
        ret = 0xff;
    else if (addr & 1)
        switch (local->addr[addr_id]) {
            case RTC_REGA:
                ret = (nvr->regs[RTC_REGA] & 0x7f) | local->stat;
                break;

            case RTC_REGC:
                ret = nvr->regs[RTC_REGC] & (REGC_IRQF | REGC_PF | REGC_AF | REGC_UF);
                nvr->regs[RTC_REGC] &= ~(REGC_IRQF | REGC_PF | REGC_AF | REGC_UF);
                timer_update_irq(nvr);
                break;

            case RTC_REGD:
                /* Bits 6-0 of this register always read 0. Bit 7 is battery state,
                   we should always return it set, as that means the battery is OK. */
                ret = REGD_VRT;
                break;

            case 0x11:
                if (local->flags & FLAG_MARTIN_HACK)
                    ret = nvr->regs[local->addr[addr_id]] | 0x02;
                else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            case 0x2c:
                if (!nvr->is_new && (local->flags & FLAG_AMI_1994_HACK))
                    ret = nvr->regs[local->addr[addr_id]] & 0x7f;
                else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            case 0x2d:
                if (!nvr->is_new && (local->flags & FLAG_AMI_1992_HACK))
                    ret = nvr->regs[local->addr[addr_id]] & 0xf7;
                else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            case 0x2e:
            case 0x2f:
                if (!nvr->is_new && (local->flags & FLAG_AMI_1992_HACK)) {
                    for (i = 0x10; i <= 0x2d; i++) {
                        if (i == 0x2d)
                            checksum += (nvr->regs[i] & 0xf7);
                        else
                            checksum += nvr->regs[i];
                    }
                    if (local->addr[addr_id] == 0x2e)
                        ret = checksum >> 8;
                    else
                        ret = checksum & 0xff;
                } else if (!nvr->is_new && (local->flags & FLAG_AMI_1994_HACK)) {
                    for (i = 0x10; i <= 0x2d; i++) {
                        if (i == 0x2c)
                            checksum += (nvr->regs[i] & 0x7f);
                        else
                            checksum += nvr->regs[i];
                    }
                    if (local->addr[addr_id] == 0x2e)
                        ret = checksum >> 8;
                    else
                        ret = checksum & 0xff;
                } else if (!nvr->is_new && (local->flags & FLAG_MARTIN_HACK)) {
                    for (i = 0x10; i <= 0x2d; i++) {
                        if (i == 0x11)
                            checksum += (nvr->regs[i] | 0x02);
                        else
                            checksum += nvr->regs[i];
                    }
                    if (local->addr[addr_id] == 0x2e)
                        ret = checksum >> 8;
                    else
                        ret = checksum & 0xff;
                } else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            case 0x39:
                if (!(local->lock[local->addr[addr_id]] & 0x02)) {
                    ret = nvr->regs[local->addr[addr_id]];
                    if (machines[machine].init == machine_at_bx6_init)
                        ret |= 0x08;
                }
                break;

            case 0x3e:
            case 0x3f:
                if (!nvr->is_new && (local->flags & FLAG_AMI_1995_HACK)) {
                    /* The checksum at 3E-3F is for 37-3D and 40-7F. */
                    for (i = 0x37; i <= 0x3d; i++)
                        checksum += nvr->regs[i];
                    for (i = 0x40; i <= 0x7f; i++) {
                        if (i == 0x52)
                            checksum += (nvr->regs[i] & 0xf3);
                        else
                            checksum += nvr->regs[i];
                    }
                    if (local->addr[addr_id] == 0x3e)
                        ret = checksum >> 8;
                    else
                        ret = checksum & 0xff;
                } else if (!nvr->is_new && (local->flags & FLAG_AMI_1999_HACK)) {
                    /* The checksum at 3E-3F is for 37-3D and 40-73. */
                    for (i = 0x37; i <= 0x3d; i++)
                        checksum += nvr->regs[i];
                    for (i = 0x40; i <= 0x73; i++) {
                        if (i == 0x54)
                            checksum += (nvr->regs[i] & 0x3f);
                        else
                            checksum += nvr->regs[i];
                    }
                    if (local->addr[addr_id] == 0x3e)
                        ret = checksum >> 8;
                    else
                        ret = checksum & 0xff;
                } else if (!nvr->is_new && (local->flags & FLAG_AMI_1999J_HACK)) {
                    /* The checksum at 3E-3F is for 37-3D and 40-73. */
                    for (i = 0x37; i <= 0x3d; i++)
                        checksum += nvr->regs[i];
                    for (i = 0x40; i <= 0x73; i++) {
                        if (i == 0x55)
                            checksum += (nvr->regs[i] & 0xfc);
                        else
                            checksum += nvr->regs[i];
                    }
                    if (local->addr[addr_id] == 0x3e)
                        ret = checksum >> 8;
                    else
                        ret = checksum & 0xff;
                } else if (!nvr->is_new && (local->flags & FLAG_P6RP4_HACK)) {
                    /* The checksum at 3E-3F is for 37-3D and 40-51. */
                    for (i = 0x37; i <= 0x3d; i++)
                        checksum += nvr->regs[i];
                    for (i = 0x40; i <= 0x51; i++) {
                        if (i == 0x43)
                            checksum += (nvr->regs[i] | 0x02);
                        else
                            checksum += nvr->regs[i];
                    }
                    if (local->addr[addr_id] == 0x3e)
                        ret = checksum >> 8;
                    else
                        ret = checksum & 0xff;
                } else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            case 0x43:
                if (!nvr->is_new && (local->flags & FLAG_P6RP4_HACK))
                    ret = nvr->regs[local->addr[addr_id]] | 0x02;
                else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            case 0x52:
                if (!nvr->is_new && (local->flags & FLAG_AMI_1995_HACK))
                    ret = nvr->regs[local->addr[addr_id]] & 0xf3;
                else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            case 0x54:
                if (!nvr->is_new && (local->flags & FLAG_AMI_1999_HACK))
                    ret = nvr->regs[local->addr[addr_id]] & 0x3f;
                else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            case 0x55:
                if (!nvr->is_new && (local->flags & FLAG_AMI_1999J_HACK))
                    ret = nvr->regs[local->addr[addr_id]] & 0xfc;
                else
                    ret = nvr->regs[local->addr[addr_id]];
                break;

            default:
                if (!(local->lock[local->addr[addr_id]] & 0x02))
                    ret = nvr->regs[local->addr[addr_id]];
                break;
        }
    else {
        ret = local->addr[addr_id];
        if (!local->read_addr)
            ret &= 0x80;
        if (alt_access)
            ret = (ret & 0x7f) | (nmi_mask ? 0x00 : 0x80);
    }

    return ret;
}

/* Secondary NVR write - used by SMC. */
static void
nvr_sec_write(uint16_t addr, uint8_t val, void *priv)
{
    nvr_write(0x72 + (addr & 1), val, priv);
}

/* Secondary NVR read - used by SMC. */
static uint8_t
nvr_sec_read(uint16_t addr, void *priv)
{
    return nvr_read(0x72 + (addr & 1), priv);
}

/* Reset the RTC state to 1980/01/01 00:00. */
static void
nvr_reset(nvr_t *nvr)
{
    const local_t *local = (local_t *) nvr->data;

#if 0
    memset(nvr->regs, local->def, RTC_REGS);
#endif
    memset(nvr->regs, local->def, nvr->size);
    nvr->regs[RTC_DOM]   = 1;
    nvr->regs[RTC_MONTH] = 1;
    nvr->regs[RTC_YEAR]  = RTC_BCD(80);
    if (local->cent != 0xFF)
        nvr->regs[local->cent] = RTC_BCD(19);

    nvr->regs[RTC_REGD] = REGD_VRT;
}

/* Process after loading from file. */
static void
nvr_start(nvr_t *nvr)
{
    const local_t *local = (local_t *) nvr->data;

    struct tm tm;
    int       default_found = 0;

    for (uint16_t i = 0; i < nvr->size; i++) {
        if (nvr->regs[i] == local->def)
            default_found++;
    }

    if (default_found == nvr->size)
        nvr->regs[0x0e] = 0xff; /* If load failed or it loaded an uninitialized NVR,
                                   mark everything as bad. */

    /* Initialize the internal and chip times. */
    if (time_sync & TIME_SYNC_ENABLED) {
        /* Use the internal clock's time. */
        nvr_time_get(&tm);
        time_set(nvr, &tm);
    } else {
        /* Set the internal clock from the chip time. */
        time_get(nvr, &tm);
        nvr_time_set(&tm);
    }

    /* Start the RTC. */
    nvr->regs[RTC_REGA] = (REGA_RS2 | REGA_RS1);
    nvr->regs[RTC_REGB] = REGB_2412;
}

static void
nvr_at_speed_changed(void *priv)
{
    nvr_t   *nvr   = (nvr_t *) priv;
    local_t *local = (local_t *) nvr->data;

    timer_load_count(nvr);

    timer_disable(&local->update_timer);
    if (local->ecount > 0ULL)
        timer_set_delay_u64(&local->update_timer, local->ecount);

    timer_disable(&nvr->onesec_time);
    timer_set_delay_u64(&nvr->onesec_time, (10000ULL * TIMER_USEC));
}

void
nvr_at_handler(int set, uint16_t base, nvr_t *nvr)
{
    io_handler(set, base, 2,
               nvr_read, NULL, NULL, nvr_write, NULL, NULL, nvr);
}

void
nvr_at_index_read_handler(int set, uint16_t base, nvr_t *nvr)
{
    io_handler(0, base, 1,
               NULL, NULL, NULL, nvr_write, NULL, NULL, nvr);
    nvr_at_handler(0, base, nvr);

    if (set)
        nvr_at_handler(1, base, nvr);
    else {
        io_handler(1, base, 1,
                   NULL, NULL, NULL, nvr_write, NULL, NULL, nvr);
        io_handler(1, base + 1, 1,
                   nvr_read, NULL, NULL, nvr_write, NULL, NULL, nvr);
    }
}

void
nvr_at_data_port(int set, nvr_t *nvr)
{
    io_handler(0, 0x71, 1,
               nvr_read, NULL, NULL, nvr_write, NULL, NULL, nvr);

    if (set)
        io_handler(1, 0x71, 1,
                   nvr_read, NULL, NULL, nvr_write, NULL, NULL, nvr);
}

void
nvr_at_sec_handler(int set, uint16_t base, nvr_t *nvr)
{
    io_handler(set, base, 2,
               nvr_sec_read, NULL, NULL, nvr_sec_write, NULL, NULL, nvr);
}

void
nvr_read_addr_set(int set, nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;

    local->read_addr = set;
}

void
nvr_wp_set(int set, int h, nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;

    local->wp[h] = set;
}

void
nvr_via_wp_set(int set, int reg, nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;

    if (reg == 0x0d)
        local->wp_0d = set;
    else
        local->wp_32 = set;
}

void
nvr_bank_set(int base, uint8_t bank, nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;

    local->bank[base] = bank;
}

void
nvr_lock_set(int base, int size, int lock, nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;

    for (int i = 0; i < size; i++)
        local->lock[base + i] = lock;
}

void
nvr_irq_set(int irq, nvr_t *nvr)
{
    nvr->irq = irq;
}

void
nvr_smi_enable(int enable, nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;

    local->smi_enable = enable;

    if (!enable)
        local->smi_status = 0;
}

uint8_t
nvr_smi_status(nvr_t *nvr)
{
    const local_t *local = (local_t *) nvr->data;

    return local->smi_status;
}

void
nvr_smi_status_clear(nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;

    local->smi_status = 0;
}

static void
nvr_at_reset(void *priv)
{
    nvr_t *nvr = (nvr_t *) priv;

    /* These bits are reset on reset. */
    nvr->regs[RTC_REGB] &= ~(REGB_PIE | REGB_AIE | REGB_UIE | REGB_SQWE);
    nvr->regs[RTC_REGC] &= ~(REGC_PF | REGC_AF | REGC_UF | REGC_IRQF);
}

static void *
nvr_at_init(const device_t *info)
{
    local_t *local;
    nvr_t   *nvr;

    /* Allocate an NVR for this machine. */
    nvr = (nvr_t *) calloc(1, sizeof(nvr_t));
    if (nvr == NULL)
        return (NULL);

    local = (local_t *) calloc(1, sizeof(local_t));

    nvr->data           = local;

    /* This is machine specific. */
    nvr->size           = (info->local & FLAG_FIXED_SIZE) ? 128 :
                              (machines[machine].nvrmask + 1);
    local->lock         = (uint8_t *) calloc(1, nvr->size);

    local->flags        = info->local & 0xffff;
    local->cent         = (info->local >> 16) & 0xff;
    local->default_addr = (info->local >> 24) & 0xffff;
    local->def          = (local->flags & FLAG_ZERO_DEFAULT) ? 0x00 : 0xff;
    nvr->irq            = (info->local >> 40) & 0xff;

    if (nvr->irq == 0x7f)
        nvr->irq = -1;
    else if (nvr->irq == 0x7e)
        nvr->irq = device_get_config_int("irq");

    if (local->default_addr == 0xfffe)
        local->default_addr = device_get_config_hex16("base");

    if (nvr->is_new && (machines[machine].init == machine_at_spitfire_init))
        local->flags |= FLAG_SPITFIRE_HACK;

    if (nvr->is_new && (machines[machine].init == machine_at_bx6_init))
        local->flags |= FLAG_BX6_HACK;

    local->read_addr = 1;

    /* Set up any local handlers here. */
    nvr->reset = nvr_reset;
    nvr->start = nvr_start;
    nvr->tick  = timer_tick;

    /* Initialize the generic NVR. */
    nvr_init(nvr);

    if (nvr->is_new && (local->flags & FLAG_MARTIN_HACK))
        nvr->regs[0x11] = nvr->regs[0x2f] = 0x02;

    if (nvr_at_inited == 0) {
        /* Start the timers. */
        timer_add(&local->update_timer, timer_update, nvr, 0);

        timer_add(&local->rtc_timer, timer_intr, nvr, 0);
        /* On power on, if the oscillator is disabled, it's reenabled. */
        if ((nvr->regs[RTC_REGA] & 0x70) == 0x00)
            nvr->regs[RTC_REGA] = (nvr->regs[RTC_REGA] & 0x8f) | 0x20;
        nvr_at_reset(nvr);
        timer_load_count(nvr);

        /* Set up the I/O handler for this device. */
        io_sethandler(local->default_addr, 2,
                      nvr_read, NULL, NULL, nvr_write, NULL, NULL, nvr);

        if (local->flags & FLAG_MULTI_ADDRESS)
            io_sethandler(local->default_addr + 2, 2,
                          nvr_read, NULL, NULL, nvr_write, NULL, NULL, nvr);

        nvr_at_inited = 1;
    }

    /* This is a hack but it is required for the machine to boot properly, no idea why. */
    if (nvr->is_new && (local->flags & FLAG_SPITFIRE_HACK))
        nvr->regs[0x33] = nvr->regs[0x34] = 0xff;

    if (nvr->is_new && (local->flags & FLAG_BX6_HACK))
        nvr->regs[0x39] = 0x09;

    {
        extern void osa_snap_nvr_bind(void *priv);
        osa_snap_nvr_bind(nvr);
    }

    return nvr;
}

static void
nvr_at_close(void *priv)
{
    nvr_t   *nvr   = (nvr_t *) priv;
    local_t *local = (local_t *) nvr->data;

    nvr_close();

    timer_disable(&local->rtc_timer);
    timer_disable(&local->update_timer);
    timer_disable(&nvr->onesec_time);

    if (nvr != NULL) {
        if (nvr->fn != NULL)
            free(nvr->fn);

        if (nvr->data != NULL)
            free(nvr->data);

        free(nvr);
    }

    if (nvr_at_inited == 1)
        nvr_at_inited = 0;
}

const device_t nvr_at_device = {
    .name          = "PC/AT NVRAM",
    .internal_name = "at_nvr_old",
    .flags         = DEVICE_ISA16,
    .local         = 0,
    .init          = nvr_at_init,
    .close         = nvr_at_close,
    .reset         = nvr_at_reset,
    .available     = NULL,
    .speed_changed = nvr_at_speed_changed,
    .force_redraw  = NULL,
    .config        = NULL
};

/* ==================================================================== */
/* osa_snap — MC146818 을 «OS Adapter 페이로드 레이아웃» 으로            */
/*                                                                      */
/* 정본 레이아웃 = OS-Adapter/src/guest/cmos/cmos.c cmos_snap_v3_t.      */
/*   0   INT64 vcmos_wall_secs    게스트가 보는 벽시계 (epoch 초)        */
/*   8   u32   vcmos_wall_frac_us 그 초 안의 위상 (0..999999)           */
/*  12   u8    cmos_addr          0x70 에 마지막으로 쓴 값 (NMI 비트 포함)*/
/*  13   u8    reserved[3]                                              */
/*  16   u8    rtc_reg[0x0E]      RTC 레지스터 0x00..0x0D               */
/*  30   u8    cmos_ram[128]      NVRAM 0x00..0x7F (0x00..0x0D 는 미사용)*/
/* 총 158 바이트.                                                        */
/*                                                                      */
/* ★시간은 «단일 앵커» 로 옮긴다.  86Box 의 진짜 시계는 nvr.c 의 파일    */
/* static `intclk` 이고 regs[0..9] 는 매초 거기서 렌더된 사본이다.  우리   */
/* 쪽도 rtc.base_* + TSC 가 진짜고 rtc_reg[0..9] 는 안 쓴다.  그래서 양쪽 */
/* 다 «벽시계» 하나만 싣고, 로드에서 각자의 시계에 심은 뒤 레지스터를     */
/* 다시 렌더한다.  이렇게 해야 교차 로드(M4)도 그대로 성립한다.           */
/*                                                                      */
/* ★초 안의 위상(frac_us)이 왜 필요한가.                                */
/* 초 경계는 MC146818 이 실제로 일을 하는 지점이다(레지스터 갱신, 244 μs  */
/* UIP 창, update-ended 플래그).  «몇 시 몇 분 몇 초» 만으로는 그 경계가   */
/* 어디인지 복원할 수 없어서, 로드마다 초 경계가 최대 1초 움직인다.        */
/* 86Box 는 그 위상을 nvr->onesec_cnt(10 ms 단위 0..99) + onesec_time     */
/* 타이머 잔여로 들고, 우리 쪽은 rtc.base_tsc 로 든다 — 서로 표현이        */
/* 다르므로 교환 스키마는 «그 초 안의 μs» 라는 중립 표현으로 잡았다        */
/* (D1 대로 우리 페이로드를 v3 로 넓혔다).                                */
/*                                                                      */
/* 갱신 사이클(UIP)은 따로 안 싣는다 — 위상에서 정확히 유도된다.          */
/* 86Box 스케줄: 초 경계에 stat=UIP + 244 μs 뒤 갱신, 갱신에서 다시       */
/* 1984 μs 뒤 종료.  즉 UIP 창 = [0, 2228 μs).                          */
/* ==================================================================== */

#define OSA_RTC_UIP_START_US 244ULL  /* 초 경계 → 레지스터 갱신 */
#define OSA_RTC_UIP_END_US   2228ULL /* 레지스터 갱신 → 갱신 종료 (244 + 1984) */

static nvr_t *osa_nvr = NULL; /* nvr_at_init 이 채운다 */

void
osa_snap_nvr_bind(void *priv)
{
    osa_nvr = (nvr_t *) priv;
}

#pragma pack(push, 1)
typedef struct {
    int64_t  vcmos_wall_secs;
    uint32_t vcmos_wall_frac_us;
    uint8_t  cmos_addr;
    uint8_t  reserved[3];
    uint8_t  rtc_reg[0x0e];
    uint8_t  cmos_ram[128];
} osa_cmos_t;
#pragma pack(pop)

_Static_assert(sizeof(osa_cmos_t) == 158, "CMOS payload must be 158 bytes");

static uint32_t
osa_cmos_size(void)
{
    return (uint32_t) sizeof(osa_cmos_t);
}

/* 우리 쪽 cmos.c 의 datetime_to_epoch_secs / epoch_secs_to_datetime 과
 * 같은 산술 — 순수 그레고리력, TZ 없음, 1970-01-01 기준. */
static int
osa_leap(int y)
{
    return (((y % 4) == 0) && ((y % 100) != 0)) || ((y % 400) == 0);
}

static int
osa_mdays(int m, int y)
{
    static const int t[13] = { 0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

    if ((m == 2) && osa_leap(y))
        return 29;
    return t[m];
}

static int64_t
osa_civil_to_epoch(int year, int mon, int day, int hour, int min, int sec)
{
    int64_t days = 0;

    if (year >= 1970) {
        for (int y = 1970; y < year; y++)
            days += osa_leap(y) ? 366 : 365;
    } else {
        for (int y = year; y < 1970; y++)
            days -= osa_leap(y) ? 366 : 365;
    }
    for (int m = 1; m < mon; m++)
        days += osa_mdays(m, year);
    days += day - 1;

    return (days * 86400LL) + (hour * 3600LL) + (min * 60LL) + sec;
}

static void
osa_epoch_to_civil(int64_t epoch, int *year, int *mon, int *day,
                   int *hour, int *min, int *sec)
{
    int64_t days = epoch / 86400;
    int64_t sod  = epoch % 86400;

    if (sod < 0) {
        sod += 86400;
        days--;
    }

    int y = 1970;
    if (days >= 0) {
        for (;;) {
            int dy = osa_leap(y) ? 366 : 365;
            if (days < dy)
                break;
            days -= dy;
            y++;
        }
    } else {
        while (days < 0) {
            y--;
            days += osa_leap(y) ? 366 : 365;
        }
    }

    int m = 1;
    while (m <= 12) {
        int dm = osa_mdays(m, y);
        if (days < dm)
            break;
        days -= dm;
        m++;
    }

    *year = y;
    *mon  = m;
    *day  = (int) days + 1;
    *hour = (int) (sod / 3600);
    *min  = (int) ((sod / 60) % 60);
    *sec  = (int) (sod % 60);
}

/* 초 안의 위상 (0..999999 μs).  86Box 의 1 Hz 는 10 ms × 100 이라
 * onesec_cnt 가 상위 자리, onesec_time 의 잔여가 하위 자리다. */
static uint32_t
osa_cmos_phase_us(const nvr_t *nvr)
{
    uint64_t rem = timer_get_remaining_us((pc_timer_t *) &nvr->onesec_time);

    if (rem > 10000ULL)
        rem = 10000ULL;
    return (uint32_t) ((nvr->onesec_cnt * 10000ULL) + (10000ULL - rem));
}

/* RegA 로부터 주기 인터럽트 분주 상태를 되유도한다 — timer_load_count 와
 * 같은 산술이되 타이머를 건드리지 않는 판.  로드 시점의 local->state/count 는
 * «지금» 값이라 저장 시점 값이 아니다 (설계 D2: 살아 있는 머신 위에 덮어쓴다). */
static void
osa_cmos_rederive_periodic(nvr_t *nvr)
{
    local_t *local = (local_t *) nvr->data;
    int      c     = nvr->regs[RTC_REGA] & REGA_RS;

    if (((nvr->regs[RTC_REGA] & 0x70) != 0x20) || (c == 0)) {
        local->state = 0;
        return;
    }

    local->state = 1;
    local->count = (c <= 2) ? (1 << (c + 6)) : (1 << (c - 1));
}

/* 초 안의 위상에서 갱신 사이클(UIP 창)을 되유도한다.  timer_tick →
 * timer_update 두 단계가 초 경계로부터 고정 오프셋에 있으므로 위상만 알면
 * 어느 단계 어디쯤인지가 정해진다. */
static void
osa_cmos_rederive_update_cycle(nvr_t *nvr, uint32_t phase_us)
{
    local_t *local = (local_t *) nvr->data;

    /* 오실레이터가 꺼져 있거나 SET 중이면 timer_tick 이 아예 안 건다. */
    int running = ((nvr->regs[RTC_REGA] & 0x70) == 0x20) && !(nvr->regs[RTC_REGB] & REGB_SET);

    if (!running || (phase_us >= OSA_RTC_UIP_END_US)) {
        timer_disable(&local->update_timer);
        local->stat   = 0x00;
        local->ecount = 0ULL;
        return;
    }

    local->stat = REGA_UIP;
    if (phase_us < OSA_RTC_UIP_START_US) {
        /* 아직 레지스터 갱신 전 — 남은 시간 뒤에 timer_update 1단계. */
        local->ecount = OSA_RTC_UIP_START_US * TIMER_USEC;
        timer_set_delay_u64(&local->update_timer,
                            (OSA_RTC_UIP_START_US - phase_us) * TIMER_USEC);
    } else {
        /* 갱신은 끝났고 «갱신 종료» 를 기다리는 중 — 2단계. */
        local->ecount = (OSA_RTC_UIP_END_US - OSA_RTC_UIP_START_US) * TIMER_USEC;
        timer_set_delay_u64(&local->update_timer,
                            (OSA_RTC_UIP_END_US - phase_us) * TIMER_USEC);
    }
}

static void
osa_cmos_save(void *buf)
{
    osa_cmos_t *s = (osa_cmos_t *) buf;
    memset(s, 0, sizeof(*s));

    if (!osa_nvr) {
        pclog("[osa_snap] ★ CMOS: nvr 가 없다 — 비운 채 저장한다\n");
        return;
    }
    const local_t *local = (const local_t *) osa_nvr->data;

    /* 시간 앵커: 86Box 의 내부 시계(intclk).  regs[0..9] 는 여기서 파생된
     * 사본이라 앵커로 쓰지 않는다 — SET 비트가 서 있는 동안엔 갱신이 멈춰
     * 있어서 실제 시각보다 뒤처져 있을 수 있다. */
    struct tm tm;
    nvr_time_get(&tm);
    s->vcmos_wall_secs    = osa_civil_to_epoch(tm.tm_year + 1900, tm.tm_mon + 1,
                                               tm.tm_mday, tm.tm_hour, tm.tm_min,
                                               tm.tm_sec);
    s->vcmos_wall_frac_us = osa_cmos_phase_us(osa_nvr);

    /* 0x70 인덱스.  86Box 는 인덱스(하위 7비트)와 NMI 마스크(비트 7)를 따로
     * 두지만 — nmi_mask 는 전역 — 우리 페이로드는 쓴 바이트 그대로 한 칸이다.
     * 86Box nmi_mask = (~val & 0x80) 이므로 되돌리면 비트 7 이 나온다. */
    s->cmos_addr = (uint8_t) ((local->addr[0] & 0x7f) | (nmi_mask ? 0x00 : 0x80));

    /* RTC 레지스터 0x00..0x0D.  UIP(RegA 비트 7)는 86Box 도 regs 에 두지 않고
     * local->stat 에 따로 든다 — 우리도 읽을 때 OR 하므로 그대로 복사한다. */
    for (int i = 0; i < 0x0e; i++)
        s->rtc_reg[i] = osa_nvr->regs[i];

    /* NVRAM.  0x00..0x0D 는 우리 쪽에서 rtc_reg 가 담당하는 구간이라 늘 0 이다
     * — 여기서도 0 으로 둬야 두 축의 스냅샷이 바이트로 비교된다. */
    for (int i = 0x0e; i < 128; i++)
        s->cmos_ram[i] = osa_nvr->regs[i];
}

static int
osa_cmos_load(const void *buf, uint32_t size)
{
    if (size != sizeof(osa_cmos_t))
        return -1;
    if (!osa_nvr) {
        pclog("[osa_snap] ★ CMOS: nvr 가 없다 — 로드를 건너뛴다\n");
        return 0;
    }

    const osa_cmos_t *s     = (const osa_cmos_t *) buf;
    local_t          *local = (local_t *) osa_nvr->data;

    /* 1. 레지스터 면.  RegB 를 먼저 세워야 아래 time_set 이 BCD/24h 를 맞게
     *    렌더한다. */
    for (int i = 0; i < 0x0e; i++)
        osa_nvr->regs[i] = s->rtc_reg[i];
    for (int i = 0x0e; i < 128; i++)
        osa_nvr->regs[i] = s->cmos_ram[i];

    /* 2. 인덱스 + NMI 마스크. */
    local->addr[0] = (uint8_t) (s->cmos_addr & 0x7f);
    if (!(local->flags & FLAG_NO_NMI))
        nmi_mask = (~s->cmos_addr) & 0x80;

    /* 3. 시간 앵커를 내부 시계에 심고, 거기서 regs[0..9] + 세기 레지스터를
     *    다시 렌더한다.  ★교차 로드에서 이게 핵심이다 — 우리 쪽 페이로드의
     *    rtc_reg[0,2,4,6..9] 는 늘 0 이므로(우리는 시각을 레지스터에 안 둔다)
     *    거기서 시간을 읽으면 1970년으로 떨어진다. */
    int       t_year;
    int       t_mon;
    int       t_day;
    int       t_hour;
    int       t_min;
    int       t_sec;
    struct tm tm;
    osa_epoch_to_civil(s->vcmos_wall_secs, &t_year, &t_mon, &t_day,
                       &t_hour, &t_min, &t_sec);
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = t_year - 1900;
    tm.tm_mon  = t_mon - 1;
    tm.tm_mday = t_day;
    tm.tm_hour = t_hour;
    tm.tm_min  = t_min;
    tm.tm_sec  = t_sec;
    /* 요일은 nvr_time_get 이 쓰는 것과 같은 식으로 — intclk 자체는 요일을
     * 굴리지 않고 매번 날짜에서 다시 만든다. */
    {
        int cent   = ((t_year - (t_year % 100)) / 100) % 4;
        int sum    = t_day + t_mon + (t_year % 100) + cent;
        tm.tm_wday = (sum + 6) % 7;
    }
    nvr_time_set(&tm);
    time_set(osa_nvr, &tm);

    /* 4. 분주 상태(state/count)는 RegA 에서 되유도한다 — 타이머가 아니라
     *    평범한 필드라 로드 시점 값이 저장 시점 값이 아니다. */
    osa_cmos_rederive_periodic(osa_nvr);

    /* 5. ★타이머 위상은 «시간축이 남의 것일 때만» 우리가 세운다.
     *
     * 엔진 규약이다 (osa_snap.h osa_snap_timers_rebased): 같은 부팅 안의
     * 로드면 목록 전체를 같은 delta 로 옮겨 놨으므로 이 장치 타이머도
     * 나머지와 정합한 위상에 있다.  거기다 이 장치만 저장 시점 위상으로
     * 다시 걸면 혼자 다른 시간축에 놓이고, 86Box 의 슬라이스 길이가
     * (timer_target - tsc) + 1 이라 실행 분할 자체가 달라진다.
     * PIT 모듈이 같은 이유로 같은 판단을 이미 하고 있다
     * (osa_snap_pit.c 의 «위상 그대로 둔다»).
     *
     * ★재생 게이트는 이 선택을 판정해 주지 못했다 — 이 시나리오에서 게이트
     * 자체가 부팅마다 BDA 0x46C 를 ±1 틱 흔든다(CMOS 모듈을 아예 뺀 채로도
     * 어떤 부팅은 5회 중 4회 갈리고 어떤 부팅은 0회다).  그래서 판단 근거는
     * 게이트 결과가 아니라 위 규약이다.
     *
     * 교차 로드(M4)에서는 반대다 — 타이머들이 남의 시간축에 있으므로
     * 페이로드의 위상이 유일한 근거다. */
    if (!osa_snap_timers_rebased()) {
        uint32_t phase = s->vcmos_wall_frac_us;
        if (phase > 999999u)
            phase = 999999u;

        /* 1 Hz 분주기 = 10 ms × 100. */
        osa_nvr->onesec_cnt = (uint8_t) (phase / 10000u);
        timer_set_delay_u64(&osa_nvr->onesec_time,
                            (10000ULL - (phase % 10000u)) * TIMER_USEC);

        /* 갱신 사이클(UIP 창)은 그 위상에서 정확히 유도된다. */
        osa_cmos_rederive_update_cycle(osa_nvr, phase);

        if (local->state == 0)
            timer_disable(&local->rtc_timer);
        else
            timer_set_delay_u64(&local->rtc_timer, local->count * RTCCONST);
    }

    /* 6. IRQ8 래치.  picintlevel/picintclevel 을 부르면 방금 PIC 모듈이
     *    되돌린 라인 상태를 다시 건드리므로, 래치 변수만 맞춰 둔다. */
    local->irq_state = !!((osa_nvr->regs[RTC_REGB] & osa_nvr->regs[RTC_REGC])
                          & (REGB_UIE | REGB_AIE | REGB_PIE));

    return 0;
}

static osa_snap_ops_t osa_cmos_ops = {
    .name    = "cmos",
    .magic   = 0x534f4d43u, /* 'CMOS' */
    .version = 3,           /* OS Adapter cmos_snap_v3_t 와 맞춤 */
    .size    = osa_cmos_size,
    .save    = osa_cmos_save,
    .load    = osa_cmos_load,
};

void
osa_snap_cmos_register(void)
{
    osa_snap_register(&osa_cmos_ops);
}
