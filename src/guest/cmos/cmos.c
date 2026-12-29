#include <pthread.h>
#include "config/host_clock.h"   /* internet time after the start */
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/cmos/cmos.h"
#include "guest/command.h"
#include "guest/ioport.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "fs/meta.h"
#include "guest/bios/sysflash.h"   /* flash write-back shares the RTC settle tick */
#include "config/ini.h"
#include "guest/machine.h"     /* machine_get — who owns the NVRAM layout */
#include "tools/metadata.h"
#include "tools/debug/config.h"   /* DEBUG_FREEZE — 워치독 탐침 게이트 */
#include "tools/serial.h"
#include "tools/timer.h"
#include "vm.h"             /* g_guest_ram_mb */
#include "tools/tsc.h"
#include "tools/debug/debug_printf.h"
#include "tools/snapshot.h"
#include <stdio.h>           /* fprintf — CMOS_BOOT 오류 */
#include <stdlib.h>          /* getenv — CMOS_BOOT */
#include <string.h>

/* The period ROM's own authored NVRAM, embedded next to the ROM it belongs to
 * (Makefile $(SYSBIOS_NVRAM_INC), keyed by the same ROM basename):
 *   static const unsigned char sysbiosnvram_blob[512];   // a cmos_data_t
 *   static const unsigned int  sysbiosnvram_blob_len;    // 0 = none for this ROM
 * Empty when no seed exists for the selected ROM, which leaves the virgin-NVRAM
 * behaviour this axis had before (checksum error + F1 + a second boot). */
#include "../../../build/sysbiosnvram.inc"

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t cmos_snap_ops;

/* ================================================================== */
/* Host-side I/O — used only at cmos_init() to seed the virtual RTC   */
/* from host wall-clock.  Runtime CMOS reads never touch host HW.      */
/* ================================================================== */

#ifdef KVM_DEVBOX_EFI_SHIM_H
/* KVM-pivot userspace VMM (dev-box efi.h shim in scope): in/out are privileged
 * (#GP in ring 3) and would read the HOST's CMOS hardware — seed the virtual RTC
 * from the Linux wall clock instead.  Report 24-hour + binary mode (Status B) and
 * UIP-clear (Status A) so the seed block below reads the calendar fields raw.
 *
 * ★LOCAL time, not UTC: a PC's RTC held local time — DOS and Windows 3.x/9x
 * read it as the wall clock with no zone of their own, so a UTC seed showed a
 * Korean user a clock 9 hours slow (Win95 tray 07:25 at KST 16:25).  Every
 * later RTC figure (host_secs_at_init, the battery offset, snapshots) derives
 * from these fields, so the whole clock moves to the local frame together.
 * The zone is the host's (TZ / /etc/localtime); without one, libc answers UTC. */
#include <time.h>
static UINT8 host_rtc_read(UINT8 reg)
{
    struct timespec ts;
    struct tm tmv;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tmv);
    switch (reg) {
    case CMOS_STATUS_B:    return RTC_B_24HR | RTC_B_DM;      /* 24h, binary */
    case CMOS_STATUS_A:    return 0;                          /* UIP clear */
    case CMOS_RTC_SECONDS: return (UINT8)tmv.tm_sec;
    case CMOS_RTC_MINUTES: return (UINT8)tmv.tm_min;
    case CMOS_RTC_HOURS:   return (UINT8)tmv.tm_hour;
    case CMOS_RTC_WEEKDAY: return (UINT8)(tmv.tm_wday + 1);   /* 1 = Sunday */
    case CMOS_RTC_DAY:     return (UINT8)tmv.tm_mday;
    case CMOS_RTC_MONTH:   return (UINT8)(tmv.tm_mon + 1);
    case CMOS_RTC_YEAR:    return (UINT8)(tmv.tm_year % 100);
    case CMOS_RTC_CENTURY: return (UINT8)((tmv.tm_year + 1900) / 100);  /* 20 */
    default:               return 0;
    }
}
#else
static inline UINT8 host_inb(UINT16 port)
{
    UINT8 val;
    __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static inline void host_outb(UINT16 port, UINT8 val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static UINT8 host_rtc_read(UINT8 reg)
{
    host_outb(0x70, (UINT8)(reg | 0x80));   /* NMI disable during select */
    return host_inb(0x71);
}
#endif

/* ================================================================== */
/* Virtual RTC state                                                   */
/* ================================================================== */

/* All calendar fields kept as binary regardless of reg 0x0B DM bit.
 * Format conversion (BCD ↔ binary, 12h ↔ 24h) happens on read/write. */
static struct {
    UINT64 base_tsc;         /* guest_now() at last seed */
    UINT32 base_sec_of_day;  /* 0..86399 */
    UINT8  base_dow;         /* 1..7 (1 = Sunday per MC146818) */
    UINT8  base_day;         /* 1..31 */
    UINT8  base_month;       /* 1..12 */
    UINT8  base_year;        /* 0..99 year-in-century */
    UINT8  base_century;     /* e.g. 20 for 2025 */
} rtc;

/* Battery-backup model (see cmos_data_t v2 in metadata.h):                *
 *   vCMOS wall time  =  host wall time  +  rtc_offset_secs                *
 * Host wall time is computed live from raw TSC (pause-ignoring) so the    *
 * UI display ticks even while the guest is paused — `cmos_get_datetime()` *
 * reads it directly without going through the guest-facing `current_time`*
 * (which is base_*+TSC and freezes on pause, the correct semantics for    *
 * the guest).                                                              */
static UINT64 host_secs_at_init;   /* host wall, epoch seconds, at cmos_init */
static UINT64 raw_tsc_at_init;     /* raw rdtsc snapshot at cmos_init       */
static INT64  rtc_offset_secs;     /* persisted across reboots (CMOS.BIN)   */
static BOOLEAN rtc_own_time;       /* Setup set the clock, or a snapshot brought it, since the start */
static INT64  rtc_offset_start;    /* §clock-writeback — rtc_offset_secs as this start began */
#define RTC_WRITEBACK_SECS 5       /* a guest's write that leaves the offset this close to it did not set the clock */

/* Status/control registers 0x0A-0x0D + alarm values 0x01/0x03/0x05.
 * 0x00-0x09 time values are recomputed per read from `rtc` + elapsed TSC,
 * not cached here.  0x0C IRQ flags live here (read-to-clear).            */
static UINT8 rtc_reg[0x0E];

/* General CMOS RAM 0x0E-0x7F.  Slots 0x00-0x0D are kept zeroed and not
 * consulted — they exist only for save/load binary compatibility with
 * the on-disk cmos_data_t layout (CMOS_STD_SIZE == 128).                */
static UINT8 cmos_ram[128];

/* Battery-backup model, guest side (see cmos.h).
 *   g_cmos_restored : a saved NVRAM was loaded → this is NOT a first boot, so
 *                     the ini-driven seeders must keep their hands off.
 *   g_cmos_dirty    : the GUEST wrote NVRAM since the last flush. */
static BOOLEAN g_cmos_restored;
static BOOLEAN g_cmos_dirty;

/* Seconds left before a dirty NVRAM is written out; 0 = nothing pending.
 *
 * The battery used to be emptied only on the reset path (host/reset.c re-execs
 * the VMM and flushes just before), which made persistence depend on HOW the
 * machine went away.  A period BIOS that reboots out of its own Save & Exit hit
 * it; anything else did not — "DISK BOOT FAILURE ... PRESS ENTER" retries
 * through INT 19h without a chipset reset, and closing the window is not a
 * reset at all, so both silently threw the guest's Setup away.  A real battery
 * does not care how the machine stopped.
 *
 * Reloaded on every guest write so a burst (a BIOS writing its whole CMOS byte
 * by byte) coalesces into one 512-byte save once it goes quiet, instead of one
 * save per byte. */
static UINT8 g_cmos_flush_settle;
#define CMOS_FLUSH_SETTLE_SECS 2

/* A period BIOS is running (`system_bios = real`, or CMOS_BOOT=virgin for a
 * BIOS_ROM= build).  It owns the whole NVRAM layout, so every ini-driven seeder
 * stands down for the entire run — not just the 0x0E-0x7F fill in cmos_init.
 * Without this the fill is undone moments later: the floppy/HDD/boot-order
 * seeders run during the disk-attach pass, which is AFTER cmos_init, and would
 * put our bytes back into the NVRAM we had just handed over. */
static BOOLEAN g_cmos_foreign_bios;

/* A layout that period BIOS itself authored is present in cmos_ram — either
 * carried over by the battery (cmos_load_from_disk) or installed from the
 * embedded seed at init.  Distinct from g_cmos_restored, which means only "a
 * file was loaded": the two used to coincide because the seed arrived as a
 * staged file, and the 0x3C boot-order overlay keyed on it.  Now that the seed
 * is installed at run time, the overlay must ask the question it actually
 * meant — "is there a valid layout to patch?" — not "did a file exist?". */
static BOOLEAN g_cmos_authored;

static UINT8 cmos_addr;       /* Currently selected CMOS address */

/* §nvram-486 — the 486 board's ROM (vli486sv2g · Award 0402.001): what it keeps where.  Read off its own Setup (2026-12-19:
 * IDE HDD AUTO DETECTION with one drive at a time, Save & Exit, diff).  It has no «Auto» drive type — a drive is cylinders ·
 * heads · sectors written down — so the authored seed alone says «None» four times and POST ends in DISK BOOT FAILURE;
 * cmos_set_hdd_translation fills in the drives that are attached, as a person in that Setup would, on a machine's first boot. */
static const struct { UINT8 a, b, hi; } vli_sums[4] = {          /* 16-bit sum of a..b, high byte at hi, low at hi + 1 */
    { 0x10, 0x2D, 0x2E }, { 0x34, 0x38, 0x39 }, { 0x40, 0x5E, 0x5F }, { 0x67, 0x79, 0x7A },
};
static const struct { UINT8 type, geom, lba_reg, lba_bit; } vli_hdd[4] = {   /* by channel * 2 + slave */
    { 0x19, 0x26, 0x3B, 0x04 }, { 0x1A, 0x1E, 0x3C, 0x04 }, { 0x67, 0x68, 0x79, 0x01 }, { 0x70, 0x71, 0x79, 0x04 },
};
static UINT16 vli_sum(const UINT8 *r, int k)
{
    UINT16 s = 0;
    for (int i = vli_sums[k].a; i <= vli_sums[k].b; i++) s = (UINT16)(s + r[i]);
    return s;
}
static BOOLEAN vli_sums_ok(const UINT8 *r)
{
    for (int k = 0; k < 4; k++)
        if (vli_sum(r, k) != (UINT16)(r[vli_sums[k].hi] << 8 | r[vli_sums[k].hi + 1])) return FALSE;
    return TRUE;
}
static void vli_sums_write(void)
{
    for (int k = 0; k < 4; k++) {
        const UINT16 s = vli_sum(cmos_ram, k);
        cmos_ram[vli_sums[k].hi] = (UINT8)(s >> 8);
        cmos_ram[vli_sums[k].hi + 1] = (UINT8)s;
    }
}
static BOOLEAN vli_machine(void) { return machine_get()->id == MACHINE_VLI486SV2G; }
static BOOLEAN g_vli_seeded;                 /* this boot runs on our seed: the attach pass describes the hardware */

/* §cmos-boot — CMOS_BOOT=<정책>: 부팅이 어떤 CMOS 에서 시작하나.
 *
 *   (없음)   배터리 백업.  /CMOSREAL.BIN(또는 /CMOS.BIN)에 저장하고 다음 부팅에
 *            되살린다 — 우리 기본값.
 *   cold     매 부팅을 같은 CMOS 에서.  authored seed 는 그대로 깔되 «지난 부팅의
 *            잔재» 는 되살리지도 저장하지도 않는다 — 정본이 하는 것.
 *   virgin   미초기화 NVRAM(0x0E-0x7F = 0xFF).  시드까지 건너뛰고, 되살리지도
 *            않는다.  BIOS_ROM= 빌드처럼 실행 시점에 어느 펌웨어인지 모를 때
 *            «외래 BIOS 가 NVRAM 을 소유한다» 를 강제하는 탈출구.
 *
 * cold 가 있는 이유: 정본(86Box)은 배터리가 없다 — tools/86run.sh 가 실행마다
 * template-vm 의 «초기화된» nvr 을 세션으로 새로 복사하므로 오라클의 매 부팅은
 * 사실상 콜드다.  그 차이가 축 대조를 조용히 망가뜨린다: 실측 2026-08-18, 우리 쪽
 * 보존 CMOS 가 셧다운 상태 바이트(0x0F)에 0xAA 를 실어 날라 Award 가 첫 POST
 * 분기에서 웜부트 경로로 빠졌다.  그 결과 E 세그먼트 초기화 call 열에 진입하지
 * 않아 POST 비프(F000:EDF9)가 없었고, 두 축은 «같은 기계» 라는 전제 아래 서로
 * 다른 BIOS 경로를 비교하고 있었다.
 *
 * 모르는 값은 조용히 기본값으로 떨어뜨리지 않고 멈춘다 — 대조 판이 배터리 CMOS 로
 * 도는 걸 모르고 지나가는 게 바로 이 노브가 막으려는 실패다. */
typedef enum { CMOS_BOOT_BATTERY, CMOS_BOOT_COLD, CMOS_BOOT_VIRGIN } cmos_boot_t;

static cmos_boot_t cmos_boot_policy(void)
{
    static int pol = -1;
    if (pol < 0) {
        const char *e = getenv("CMOS_BOOT");
        if (!e || !*e)                    pol = CMOS_BOOT_BATTERY;
        else if (!strcmp(e, "battery"))   pol = CMOS_BOOT_BATTERY;
        else if (!strcmp(e, "cold"))      pol = CMOS_BOOT_COLD;
        else if (!strcmp(e, "virgin"))    pol = CMOS_BOOT_VIRGIN;
        else {
            serial_printf("CMOS: CMOS_BOOT='%a' — battery|cold|virgin 중 하나\n", e);
            fprintf(stderr, "CMOS_BOOT='%s' — expected battery|cold|virgin\n", e);
            exit(1);
        }
    }
    return (cmos_boot_t)pol;
}

/* ================================================================== */
/* BCD / binary conversion                                             */
/* ================================================================== */

static UINT8 bcd_to_bin(UINT8 v)
{
    return (UINT8)(((v >> 4) & 0x0F) * 10 + (v & 0x0F));
}

static UINT8 bin_to_bcd(UINT8 v)
{
    return (UINT8)(((v / 10) << 4) | (v % 10));
}

/* ================================================================== */
/* Calendar math                                                       */
/* ================================================================== */

static BOOLEAN is_leap_year(UINT32 full_year)
{
    return (full_year % 4 == 0 && full_year % 100 != 0) || (full_year % 400 == 0);
}

static UINT8 days_in_month(UINT8 month, UINT32 full_year)
{
    static const UINT8 tbl[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (month == 2 && is_leap_year(full_year)) return 29;
    return tbl[month - 1];
}

/* Zeller's congruence → MC146818 day-of-week (1=Sun .. 7=Sat).           *
 * Caller guarantees year≥1, month∈1..12, day∈1..days_in_month.           */
static UINT8 zeller_dow(UINT16 year, UINT8 month, UINT8 day)
{
    INT32 m = month;
    INT32 y = year;
    if (m < 3) { m += 12; y--; }
    INT32 K = y % 100;
    INT32 J = y / 100;
    INT32 h = ((INT32)day + (13 * (m + 1)) / 5 + K + K/4 + J/4 - 2*J) % 7;
    if (h < 0) h += 7;
    /* Zeller h: 0=Sat,1=Sun,...,6=Fri  →  MC146818: 1=Sun,...,7=Sat */
    return (UINT8)((h == 0) ? 7 : h);
}

/* (year, month, day, h, m, s) → seconds since 1970-01-01 00:00:00.       *
 * Uses INT64 to handle pre-1970 dates and the 2038 boundary cleanly.      */
static INT64 datetime_to_epoch_secs(UINT16 year, UINT8 month, UINT8 day,
                                    UINT8 hour, UINT8 minute, UINT8 second)
{
    INT64 days = 0;
    if (year >= 1970) {
        for (UINT16 y = 1970; y < year; y++)
            days += is_leap_year(y) ? 366 : 365;
    } else {
        for (UINT16 y = year; y < 1970; y++)
            days -= is_leap_year(y) ? 366 : 365;
    }
    for (UINT8 m = 1; m < month; m++)
        days += days_in_month(m, year);
    days += (INT64)(day - 1);
    return days * 86400LL + (INT64)hour * 3600 + (INT64)minute * 60 + (INT64)second;
}

/* Inverse — only the fields we need (no dow, computed by Zeller later).   */
static void epoch_secs_to_datetime(INT64 epoch, UINT16 *year, UINT8 *month,
                                   UINT8 *day, UINT8 *hour, UINT8 *minute,
                                   UINT8 *second)
{
    /* Floor-mod for sec_of_day so negative epochs (pre-1970) work. */
    INT64 days = epoch / 86400;
    INT64 sod  = epoch % 86400;
    if (sod < 0) { sod += 86400; days--; }

    /* Walk years from 1970, adding/subtracting full years. */
    UINT16 y = 1970;
    if (days >= 0) {
        while (1) {
            INT32 dy = is_leap_year(y) ? 366 : 365;
            if (days < dy) break;
            days -= dy;
            y++;
        }
    } else {
        while (days < 0) {
            y--;
            days += is_leap_year(y) ? 366 : 365;
        }
    }
    /* Walk months. */
    UINT8 m = 1;
    while (m <= 12) {
        UINT8 dm = days_in_month(m, y);
        if (days < dm) break;
        days -= dm;
        m++;
    }
    *year   = y;
    *month  = m;
    *day    = (UINT8)(days + 1);
    *hour   = (UINT8)(sod / 3600);
    *minute = (UINT8)((sod % 3600) / 60);
    *second = (UINT8)(sod % 60);
}

/* Advance (day, month, year, century, dow) by `ndays`.  All binary. */
static void advance_days(UINT8 *day, UINT8 *month, UINT8 *year,
                         UINT8 *century, UINT8 *dow, UINT32 ndays)
{
    while (ndays-- > 0) {
        UINT32 full_year = (UINT32)(*century) * 100 + (UINT32)(*year);
        UINT8  dim       = days_in_month(*month, full_year);

        (*day)++;
        if (*day > dim) {
            *day = 1;
            (*month)++;
            if (*month > 12) {
                *month = 1;
                (*year)++;
                if (*year > 99) {
                    *year = 0;
                    (*century)++;
                }
            }
        }
        *dow = (UINT8)((*dow % 7) + 1);
    }
}

/* Compute the current calendar moment from `rtc` + elapsed TSC.
 * `us_into_second` receives the 0..999999 sub-second offset used by
 * the UIP-bit overlay.                                                 */
static void current_time(UINT8 *sec, UINT8 *min, UINT8 *hour, UINT8 *dow,
                         UINT8 *day, UINT8 *month, UINT8 *year, UINT8 *century,
                         UINT32 *us_into_second)
{
    UINT64 delta_tsc  = guest_now() - rtc.base_tsc;
    UINT64 elapsed_us = tsc_to_us(delta_tsc);
    UINT64 elapsed_s  = elapsed_us / 1000000ULL;
    *us_into_second   = (UINT32)(elapsed_us % 1000000ULL);

    UINT32 sod   = rtc.base_sec_of_day + (UINT32)(elapsed_s % 86400ULL);
    UINT32 extra = (UINT32)(elapsed_s / 86400ULL);
    if (sod >= 86400U) {
        extra++;
        sod -= 86400U;
    }

    UINT8 d = rtc.base_day,   m = rtc.base_month;
    UINT8 y = rtc.base_year,  c = rtc.base_century;
    UINT8 w = rtc.base_dow;
    advance_days(&d, &m, &y, &c, &w, extra);

    *sec     = (UINT8)(sod % 60);
    *min     = (UINT8)((sod / 60) % 60);
    *hour    = (UINT8)(sod / 3600);
    *dow     = w;
    *day     = d;
    *month   = m;
    *year    = y;
    *century = c;
}

static void set_seed(UINT8 sec, UINT8 min, UINT8 hour,
                     UINT8 dow, UINT8 day, UINT8 month,
                     UINT8 year, UINT8 century)
{
    rtc.base_sec_of_day = (UINT32)hour * 3600 + (UINT32)min * 60 + sec;
    rtc.base_dow        = dow;
    rtc.base_day        = day;
    rtc.base_month      = month;
    rtc.base_year       = year;
    rtc.base_century    = century;
    rtc.base_tsc        = guest_now();
}

/* Move the clock by `d` seconds: the seed's date and time, not the moment it stands for (base_tsc). */
static void rtc_shift(INT64 d)
{
    UINT64 at = rtc.base_tsc;
    UINT16 yr = (UINT16)((UINT32)rtc.base_century * 100 + (UINT32)rtc.base_year);
    INT64 t = datetime_to_epoch_secs(yr, rtc.base_month, rtc.base_day, (UINT8)(rtc.base_sec_of_day / 3600),
                                     (UINT8)((rtc.base_sec_of_day / 60) % 60), (UINT8)(rtc.base_sec_of_day % 60)) + d;
    UINT8 mo, dy, hh, mm, ss;
    epoch_secs_to_datetime(t, &yr, &mo, &dy, &hh, &mm, &ss);
    set_seed(ss, mm, hh, zeller_dow(yr, mo, dy), dy, mo, (UINT8)(yr % 100), (UINT8)(yr / 100));
    rtc.base_tsc = at;
}

/* The GUEST set the clock (a time/date/century register write) — the
 * battery-backed ledger must follow, or the guest's setting lives only in
 * base_* and is gone at the next power cycle / reset re-exec, which reloads
 * the clock from host + rtc_offset_secs.  A BIOS Setup or DOS DATE/TIME
 * change used to come back as the host's time after a reboot.  Also arms the
 * NVRAM flush like any other guest write.  Called right after set_seed. */
static UINT64 host_wall_secs_now(void);
static void cmos_mark_dirty(void);
static void rtc_offset_follow_guest(void)
{
    UINT16 yr = (UINT16)((UINT32)rtc.base_century * 100 + (UINT32)rtc.base_year);
    INT64 guest_secs = datetime_to_epoch_secs(yr, rtc.base_month, rtc.base_day,
                                              (UINT8)(rtc.base_sec_of_day / 3600),
                                              (UINT8)((rtc.base_sec_of_day / 60) % 60),
                                              (UINT8)(rtc.base_sec_of_day % 60));
    rtc_offset_secs = guest_secs - (INT64)host_wall_secs_now();
    cmos_mark_dirty();
}

/* Was the clock set since the start?  §clock-writeback: a guest that writes back the time it has just read (FreeDOS as it
 * boots) did not set it — taken as set, every start whose internet time came late added the correction to the saved offset
 * (2026-12-29, real PC: 9 hours a start). */
static BOOLEAN rtc_was_set(void)
{
    const INT64 d = rtc_offset_secs - rtc_offset_start;
    return rtc_own_time || d > RTC_WRITEBACK_SECS || d < -RTC_WRITEBACK_SECS;
}

/* ================================================================== */
/* Format conversion honoring Status Register B (DM bit 2, 24HR bit 1) */
/* ================================================================== */

static UINT8 fmt_out(UINT8 reg, UINT8 bin_val)
{
    UINT8 sb   = rtc_reg[CMOS_STATUS_B];
    UINT8 is24 = (sb & RTC_B_24HR) ? 1 : 0;
    UINT8 dm   = (sb & RTC_B_DM)   ? 1 : 0;

    UINT8 out = bin_val;
    UINT8 pm  = 0;

    if (reg == CMOS_RTC_HOURS && !is24) {
        /* Convert 0..23 binary → 12-hour with PM flag (bit 7 of byte) */
        UINT8 h = bin_val;
        if (h == 0)       { out = 12;                }  /* midnight → 12 AM */
        else if (h == 12) { out = 12;      pm = 0x80; } /* noon     → 12 PM */
        else if (h > 12)  { out = (UINT8)(h - 12); pm = 0x80; }
        else              { out = h;                 }
    }

    if (!dm) out = bin_to_bcd(out);
    return (UINT8)(out | pm);
}

static UINT8 fmt_in(UINT8 reg, UINT8 raw)
{
    UINT8 sb   = rtc_reg[CMOS_STATUS_B];
    UINT8 is24 = (sb & RTC_B_24HR) ? 1 : 0;
    UINT8 dm   = (sb & RTC_B_DM)   ? 1 : 0;

    UINT8 pm = 0;
    if (reg == CMOS_RTC_HOURS && !is24) {
        pm   = raw & 0x80;
        raw &= 0x7F;
    }

    UINT8 bin = dm ? raw : bcd_to_bin(raw);

    if (reg == CMOS_RTC_HOURS && !is24) {
        if (pm)          { if (bin != 12) bin = (UINT8)(bin + 12); }
        else             { if (bin == 12) bin = 0;                 }
    }
    return bin;
}

/* ================================================================== */
/* IRQ8 scheduler — PIE (periodic), UIE (update-ended), AIE (alarm)   */
/*                                                                     */
/* Real HW generates IRQ8 on any enabled RTC interrupt source and      */
/* holds the line until Status C is read.  Our PIC path is edge-       */
/* triggered via gsi_spark(), so we re-spark on every new event —   */
/* equivalent as long as the guest ISR reads Status C before the next  */
/* event.  IRQF (Status C bit 7) OR-reflects any of PF/AF/UF, matching *
 * the datasheet: IRQF = PF&PIE | AF&AIE | UF&UIE (simplified: we only  *
 * set the flag when the corresponding enable bit is on, so IRQF =      *
 * PF | AF | UF at that point).                                         */
/* ================================================================== */

static int rtc_periodic_handle = -1;   /* timer handle or -1 */

/* §cmos-lock — CMOS/RTC 전용 락.
 *
 * 틱 콜백은 타이머 스레드에서, 포트 접근은 BSP 에서 오므로 BSP 직렬화에 기댈 수
 * 없다 — pcspk 가 자기 뮤텍스를 쓰는 것과 같은 이유로 이 장치도 자기 락을 든다.
 *
 * 지키는 것: rtc_reg[] (특히 read-to-clear 인 STATUS_C) 와 cmos_ram[] / cmos_addr.
 *
 * ★§lock-then-timer — 이 락을 쥔 채 타이머 API 를 부르지 않는다.  교착 때문이
 * 아니다 (timer_mtx → 장치락 간선은 timer_mtx → pic_mtx 하나뿐이고 pic 은 leaf);
 * 지연 위생이다 — 락을 쥔 채 timer_mtx · timerfd_settime 까지 잡으면 그동안 포트
 * I/O 가 막힌다.  그래서 write 경로의 재스케줄 요청은 플래그로 미뤄 락 밖에서
 * 처리한다 (docs/device/DESIGN-DEVICE-LOCKING.md §타이머 휠과의 순서). */
/* ★비재귀 — 설계 규율(docs/device/DESIGN-DEVICE-LOCKING.md §락 규율 4)이 비재귀 기본이고,
 * 확인해 보니 이 파일에 중첩이 없다: 락은 포트 읽기/쓰기와 두 틱 콜백 4곳에서만
 * 잡고, 그 안에서 불리는 cmos_read_data / cmos_write_data / rtc_raise_irq8 은
 * 다시 잡지 않는다.  i8042_mtx 와 같은 형태(정적 초기화 + 워치독 접근자). */
static pthread_mutex_t cmos_mtx = PTHREAD_MUTEX_INITIALIZER;
#define CMOS_LOCK()   pthread_mutex_lock(&cmos_mtx)
#define CMOS_UNLOCK() pthread_mutex_unlock(&cmos_mtx)
#if DEBUG_FREEZE
pthread_mutex_t *cmos_watchdog_mutex(void) { return &cmos_mtx; }  /* freeze.c 잠긴락 탐침 */
#endif

/* write 경로가 「PIE 스케줄을 다시 잡아야 한다」고 남기는 표시.  락 밖에서 소비. */
static volatile BOOLEAN g_rtc_resched_req;
static int rtc_second_handle   = -1;   /* 1 Hz UIE/AIE tick */

static void rtc_raise_irq8(UINT8 flag_bits)
{
    rtc_reg[CMOS_STATUS_C] |= (UINT8)(flag_bits | RTC_C_IRQF);
    /* RTC PIE/UIE/AIE are periodic — same catch-up concern as PIT. */
    gsi_spark_coalesce(8);
    /* vcpu_run's pre-VMRUN try_irq_dispatch handles injection. */
}

/* §rtc-owed (2026-12-20 · B3) — periodic ticks the guest could not take because WE held its CPU (a 3D pass-through call:
 * the doorbell runs on the vCPU thread for 2–3 ms a frame, the RTC ticks every 0.98 ms).  PF was still set at the next
 * tick, so the tick vanished and Windows' clock (RTC 1024 Hz on an APIC machine) ran at 92–95 %.  Such ticks are owed and
 * made up one by one at half the period — the 8254's §pit-reinject-space, for the RTC.  A tick lost while the guest ran
 * (its handler was late) stays lost, as on the real chip.  All under CMOS_LOCK but the two stall flags.
 * ★Ticks are counted by their DEADLINE, not by calls: this callback runs on a worker, and firings that arrive while the worker
 * is late are merged into one (timer_hw_dispatch).  Windows hosts hold a thread back 10–25 ms now and then — 8600 calls for
 * 10240 ticks in 10 s, XP's clock at 89–96 %.  The guest never saw a merged tick, so it is owed too. */
static volatile int g_rtc_stalled, g_rtc_stall_seen;   /* the CPU is held now · was held since Status C was last read */
static UINT32  g_rtc_owed;
static BOOLEAN g_rtc_fast, g_rtc_half;                 /* the timer runs at half the period · this tick is the extra one */
static UINT64  g_rtc_next_reg;                         /* deadline of the next regular tick (guest TSC · 0 = take the next call) */
void rtc_cpu_stall(BOOLEAN on)
{
    if (on) __atomic_store_n(&g_rtc_stall_seen, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_rtc_stalled, on, __ATOMIC_RELEASE);
}
static UINT32 rtc_periodic_interval_us(void);
static void rtc_periodic_tick(void *arg, UINT64 sched)
{
    (void)arg;
    CMOS_LOCK();
    const UINT32 iv = rtc_periodic_interval_us();
    const UINT64 ivt = (UINT64)iv * tsc_per_us;
    if (!ivt) { CMOS_UNLOCK(); return; }                /* switched off while this call was on its way */
    if (!g_rtc_next_reg || g_rtc_next_reg > sched + 2 * ivt) g_rtc_next_reg = sched;
    /* regular deadlines this call stands for: 0 = an extra one, > 1 = calls were merged */
    const UINT64 due = sched + ivt / 4 >= g_rtc_next_reg ? (sched + ivt / 4 - g_rtc_next_reg) / ivt + 1 : 0;
    if (due) {
        g_rtc_next_reg += due * ivt;
        const UINT64 last = g_rtc_next_reg - ivt;       /* half a period rounds down — follow the timer's own deadlines */
        if ((sched > last ? sched - last : last - sched) <= ivt / 4) g_rtc_next_reg = sched + ivt;
    }
    g_rtc_half = due == 0;
    const BOOLEAN pending = (rtc_reg[CMOS_STATUS_C] & RTC_C_PF) != 0;
    if (!due) {
        if (g_rtc_owed && !pending) { g_rtc_owed--; rtc_raise_irq8(RTC_C_PF); }
    } else {
        const UINT64 cap = 1000000u / iv, owed = g_rtc_owed + (due - 1) + (pending && g_rtc_stall_seen ? 1 : 0);
        g_rtc_owed = (UINT32)(owed < cap ? owed : cap);   /* at most 1 s */
        rtc_raise_irq8(RTC_C_PF);
    }
    CMOS_UNLOCK();
}
/* After Status C was read (vCPU · outside the lock — §lock-then-timer): the timer's pace follows the debt. */
static void rtc_owed_pace(void)
{
    const BOOLEAN want = g_rtc_owed != 0;
    if (want == g_rtc_fast || rtc_periodic_handle < 0) return;
    if (!want && !g_rtc_half) return;                   /* leave only after an extra tick: the next deadline is a regular one */
    const UINT32 iv = rtc_periodic_interval_us();
    if (!iv || iv < 244) return;                        /* 8 kHz: no room for half of it */
    g_rtc_half = TRUE; g_rtc_fast = want;               /* the deadline already set is a regular tick — the extra ones go between */
    timer_set_interval(rtc_periodic_handle, want ? iv / 2 : iv);
    static int said;
    if (want && !said) { said = 1; serial_printf("[rtc] §rtc-owed: making up periodic ticks the guest could not get (a host call held its CPU, or our timer thread ran late)\n"); }
}

/* The guest touched NVRAM — arm the settle countdown (see g_cmos_flush_settle). */
static void cmos_mark_dirty(void)
{
    g_cmos_dirty = TRUE;
    g_cmos_flush_settle = CMOS_FLUSH_SETTLE_SECS;
}

static void rtc_second_tick(void *arg, UINT64 sched)
{
    CMOS_LOCK();
    (void)sched;
    (void)arg;
    UINT8 b = rtc_reg[CMOS_STATUS_B];
    UINT8 flags = 0;

    /* Battery write-back.  This tick is a BSP timer, so it runs inline between
     * guest exits — the same context the port handlers run in, which is what
     * makes a 512-byte META write safe here rather than racing the guest.
     * Piggybacking on the 1 Hz tick that already exists also means the settle
     * needs no clock arithmetic: one decrement per second. */
    if (g_cmos_flush_settle && --g_cmos_flush_settle == 0)
        cmos_flush_if_dirty();

    /* Internet time after the start (config/host_clock.h): the Linux clock our starting value came from moved.  The guest's
     * clock moves with it, unless it was set since the start — then it stays and the offset takes the difference. */
    INT64 off;
    if (host_clock_arrived(&off)) {
        host_secs_at_init += (UINT64)off;
        if (rtc_was_set()) { rtc_offset_secs -= off; cmos_mark_dirty(); }
        else rtc_shift(off);
    }

    /* Same context, same reasoning, different battery: the BIOS flash part also
     * needs its writes settled and pushed to the META partition (ESCD/DMI). */
    sysflash_tick_1hz();

    /* UIE fires every second boundary (approx — our 1 Hz callback is   *
     * registered at cmos_init and drifts by at most ~1 real second from *
     * the actual UIP 1→0 edge).                                          */
    if (b & RTC_B_UIE)
        flags |= RTC_C_UF;

    /* AIE: compare current (sec,min,hour) against alarm registers.      *
     * A "don't care" alarm byte has either of the top 2 bits set        *
     * (value >= 0xC0) per MC146818 datasheet — matches any value.       */
    if (b & RTC_B_AIE) {
        UINT8 sec, min, hour, dow, day, month, year, century;
        UINT32 us;
        current_time(&sec, &min, &hour, &dow, &day, &month, &year, &century, &us);

        UINT8 asec = rtc_reg[CMOS_RTC_SECONDS_ALARM];
        UINT8 amin = rtc_reg[CMOS_RTC_MINUTES_ALARM];
        UINT8 ahr  = rtc_reg[CMOS_RTC_HOURS_ALARM];

        BOOLEAN m_s = ((asec & 0xC0) != 0) || (fmt_in(CMOS_RTC_SECONDS, asec) == sec);
        BOOLEAN m_m = ((amin & 0xC0) != 0) || (fmt_in(CMOS_RTC_MINUTES, amin) == min);
        BOOLEAN m_h = ((ahr  & 0xC0) != 0) || (fmt_in(CMOS_RTC_HOURS,   ahr)  == hour);

        if (m_s && m_m && m_h)
            flags |= RTC_C_AF;
    }

    if (flags)
        rtc_raise_irq8(flags);
    CMOS_UNLOCK();
}

/* Compute PIE interval in μs from Status A rate-select + divider,
 * matching Bochs cmos.cc periodic-timer setup.  Returns 0 when
 * periodic interrupts are disabled (rate=0 or oscillator off).       */
static UINT32 rtc_periodic_interval_us(void)
{
    UINT8 a      = rtc_reg[CMOS_STATUS_A];
    UINT8 nibble = a & 0x0F;
    UINT8 dcc    = (a >> 4) & 0x07;

    if (nibble == 0 || (dcc & 0x06) == 0)
        return 0;

    /* MC146818 oddity: rate-select codes 0001 and 0010 alias to 1000
     * and 1001 (same periods).                                        */
    UINT8 n = nibble;
    if (n <= 2) n = (UINT8)(n + 7);

    /* period = (1 << (n-1)) / 32768 seconds
     *        = (1 << (n-1)) * 1_000_000 / 32768 μs
     *        = (1 << (n-1)) * 15625 / 512   (exact)                   */
    return ((UINT32)1 << (n - 1)) * 15625U / 512U;
}

/* §lock-then-timer — 장치 상태를 읽는 구간과 타이머 API 를 부르는 구간을 **겹치지
 * 않게** 갈라 둔다.  지금은 CMOS 에 락이 없지만, 이 경계가 있어야 락을 붙일 수 있다.
 *
 * ★이유(실측 아닌 코드 사실): 휠은 `timer_mtx` 를 쥔 채 콜백을 부른다
 * (timer.c 의 `e->func(e->arg, sched)` 가 TIMER_LOCK 구간 안이다).  그래서
 * 타이머 스레드의 순서는 **timer_mtx → 장치 락** 으로 고정된다.  만약 장치 I/O
 * 경로가 **장치 락 → timer_mtx** 로 들어가면 그대로 ABBA 다.  `timer_set_edge`
 * 의 계약이 「PIC 만 만져라」로 좁혀진 이유가 같은 위험이다.
 *
 * 그래서 규칙: **장치 락을 쥔 채 타이머 API 를 부르지 않는다.**  상태는 락 안에서
 * 값으로 뽑고, 등록/해제는 락 밖에서 그 값으로 한다. */
static void rtc_periodic_desired(BOOLEAN *enable, UINT32 *interval_us)
{
    /* ── 여기부터 장치 상태 읽기 (앞으로 CMOS 락이 덮을 구간) ── */
    UINT32 iv = rtc_periodic_interval_us();
    *interval_us = iv;
    *enable      = (rtc_reg[CMOS_STATUS_B] & RTC_B_PIE) != 0 && iv > 0;
    /* ── 여기까지.  아래 타이머 호출은 반드시 이 구간 밖이다 ── */
}

static void rtc_update_periodic_timer(void)
{
    BOOLEAN enable; UINT32 interval;
    rtc_periodic_desired(&enable, &interval);
    g_rtc_owed = 0; g_rtc_next_reg = 0; g_rtc_fast = g_rtc_half = FALSE;    /* §rtc-owed — another rate: the old debt means nothing */

    if (rtc_periodic_handle >= 0) {
        timer_unregister(rtc_periodic_handle);
        rtc_periodic_handle = -1;
    }
    if (enable)
        rtc_periodic_handle = timer_register(rtc_periodic_tick, NULL, interval);   /* §rtc-off-bsp */
}

/* ================================================================== */
/* Init                                                               */
/* ================================================================== */

/* Extended-memory size bytes, derived from the resolved guest RAM size.
 * 0x30/0x31 (16-bit LE): KB above 1 MB, capped at 0xFC00 (63 MB) by the
 * Phoenix/AMI/Bochs convention.  0x34/0x35 (16-bit LE): MB above 16 MB in
 * 64 KB blocks.  SeaBIOS reads these to compute its RamSize; a mismatch with
 * our actual EPT/NPT mapping is an out-of-range write → NPF.
 *
 * Shared by the two seeders — our own defaults and the period-BIOS authored
 * blob, which describes the machine it was authored on and must be corrected
 * to THIS one.  One derivation, not two: a second copy is exactly how the two
 * would drift.  All four offsets sit outside the AT checksum range (0x10-0x2D),
 * so applying them over an authored NVRAM leaves its checksum valid. */
static void cmos_seed_extmem(void)
{
    UINT32 mb = g_guest_ram_mb;
    UINT32 ext_kb = (mb > 1) ? (mb - 1) * 1024U : 0;
    if (ext_kb > 0xFC00U) ext_kb = 0xFC00U;
    cmos_ram[0x30] = (UINT8)(ext_kb & 0xFF);
    cmos_ram[0x31] = (UINT8)((ext_kb >> 8) & 0xFF);
    UINT32 above_16 = (mb > 16) ? (mb - 16) * 16U : 0;
    cmos_ram[0x34] = (UINT8)(above_16 & 0xFF);
    cmos_ram[0x35] = (UINT8)((above_16 >> 8) & 0xFF);
}

void cmos_init(void)
{
    cmos_addr = 0;

    for (int i = 0; i < 128; i++)    cmos_ram[i] = 0;
    for (int i = 0; i < 0x0E; i++)   rtc_reg[i]  = 0;

    /* Seed virtual RTC from host hardware.
     *
     * The host RTC's own Status B tells us the host's BCD/binary and
     * 12/24-hour conventions so we can decode its registers correctly
     * before stashing in our (always-binary) base_* fields.
     *
     * We then pick our own Status B policy — 24-hour, binary mode —
     * for all subsequent virtual reads, matching the SeaBIOS / Bochs
     * convention that DOS-era code expects.  The host's format bits
     * are not mirrored into rtc_reg[CMOS_STATUS_B] so we don't inherit
     * whatever DST bit is on the host.                                 */
    UINT8 host_b = host_rtc_read(CMOS_STATUS_B);
    UINT8 host_a = host_rtc_read(CMOS_STATUS_A);

    /* Spin out UIP so the following field reads are atomic. */
    while (host_rtc_read(CMOS_STATUS_A) & 0x80) { /* spin */ }

    UINT8 rs = host_rtc_read(CMOS_RTC_SECONDS);
    UINT8 rm = host_rtc_read(CMOS_RTC_MINUTES);
    UINT8 rh = host_rtc_read(CMOS_RTC_HOURS);
    UINT8 rw = host_rtc_read(CMOS_RTC_WEEKDAY);
    UINT8 rd = host_rtc_read(CMOS_RTC_DAY);
    UINT8 rM = host_rtc_read(CMOS_RTC_MONTH);
    UINT8 ry = host_rtc_read(CMOS_RTC_YEAR);
    UINT8 rc = host_rtc_read(CMOS_RTC_CENTURY);

    UINT8 host_24 = (host_b & RTC_B_24HR) ? 1 : 0;
    UINT8 host_dm = (host_b & RTC_B_DM)   ? 1 : 0;

    UINT8 bin_sec = host_dm ? rs : bcd_to_bin(rs);
    UINT8 bin_min = host_dm ? rm : bcd_to_bin(rm);
    UINT8 bin_dow = host_dm ? rw : bcd_to_bin(rw);
    UINT8 bin_day = host_dm ? rd : bcd_to_bin(rd);
    UINT8 bin_mon = host_dm ? rM : bcd_to_bin(rM);
    UINT8 bin_yr  = host_dm ? ry : bcd_to_bin(ry);
    UINT8 bin_ct  = host_dm ? rc : bcd_to_bin(rc);

    UINT8 pm     = 0;
    UINT8 hr_raw = rh;
    if (!host_24) {
        pm     = hr_raw & 0x80;
        hr_raw = hr_raw & 0x7F;
    }
    UINT8 bin_hr = host_dm ? hr_raw : bcd_to_bin(hr_raw);
    if (!host_24) {
        if (pm) { if (bin_hr != 12) bin_hr = (UINT8)(bin_hr + 12); }
        else    { if (bin_hr == 12) bin_hr = 0;                    }
    }

    /* Sanity on century: many AT-era hosts don't populate reg 0x32.   *
     * If the value is obviously bogus, default to 20.                  */
    if (bin_ct < 19 || bin_ct > 22) bin_ct = 20;
    if (bin_mon < 1 || bin_mon > 12) bin_mon = 1;
    if (bin_day < 1 || bin_day > 31) bin_day = 1;
    if (bin_dow < 1 || bin_dow > 7)  bin_dow = 1;

    /* Anchor the battery-backup model.  cmos_load_from_disk may later     *
     * shift base_* by the persisted offset; if there's no saved file the  *
     * offset stays 0 and we behave just like the old "seed from host"     *
     * behaviour.                                                           */
    UINT16 init_yr = (UINT16)((UINT32)bin_ct * 100 + (UINT32)(bin_yr % 100));
    host_secs_at_init = (UINT64)datetime_to_epoch_secs(
        init_yr, bin_mon, bin_day, bin_hr, bin_min, bin_sec);
    raw_tsc_at_init   = tsc_rdtsc();
    rtc_offset_secs   = 0;
    rtc_offset_start  = 0;
    rtc_own_time      = FALSE;

    set_seed(bin_sec, bin_min, bin_hr,
             bin_dow, bin_day, bin_mon,
             (UINT8)(bin_yr % 100), bin_ct);

    /* Our own Status A/B defaults — 24-hour, binary, rate-select 6
     * (1024 Hz, the PC/AT BIOS default).  Copy the host's divider-
     * control bits 4:6 from its 0x0A only if they look sane, else
     * land on 0x26 (DV1 + rate=0110) which is the post-POST default. */
    UINT8 host_a_rate = host_a & 0x0F;
    UINT8 host_a_div  = (host_a >> 4) & 0x07;
    if (host_a_div == 0) host_a_div = 2;
    if (host_a_rate == 0) host_a_rate = 6;
    rtc_reg[CMOS_STATUS_A] = (UINT8)((host_a_div << 4) | host_a_rate);
    /* 24-hour + BCD — the PC/AT Bochs default, matches trace-diff axis. */
    rtc_reg[CMOS_STATUS_B] = RTC_B_24HR;
    rtc_reg[CMOS_STATUS_C] = 0x00;
    rtc_reg[CMOS_STATUS_D] = 0x80;                              /* VRT = 1 */

    /* ---- Hand a FOREIGN BIOS an uninitialised CMOS ----------------------
     *
     * Driven by the MACHINE (its firmware_owns_nvram, i.e. `machine = p65up5`)
     * and, for BIOS_ROM= builds where nothing at run time can tell which
     * firmware got embedded, by the CMOS_BOOT=virgin escape hatch below.
     *
     * Everything below seeds CMOS the way OUR firmware stack expects: SeaBIOS
     * conventions for the boot-order bytes, our derived extended-memory size,
     * our floppy/HDD type bytes.  A real period BIOS (BIOS_ROM=) owns those
     * same offsets for its OWN settings — Award keeps its setup there — so the
     * seed reads back as a third value that is neither virgin nor anything it
     * wrote, and it branches on the garbage.  Measured 2026-08-04: CMOS[0x3D]
     * read D1 on the 86Box oracle and 0x31 here, because 0x31 is our
     * BOOTFLAG2.
     *
     * With this set, only the RTC/status registers (0x00-0x0D, owned by the
     * clock and needed for time to work at all) are initialised; the rest of
     * the NVRAM reads 0xFF, which is what a dead-battery machine gives and what
     * 86Box's own virgin CMOS returns.  The foreign BIOS then does what it does
     * on real hardware: sees an invalid checksum, loads its defaults, and
     * writes the layout it wants.  86Box was verified to POST fully from that
     * state, so it is a legitimate starting point rather than a workaround.
     *
     * Our normal SeaBIOS path must keep the seed — SeaBIOS reads the extended
     * memory size and the boot flags out of these very bytes. */
    {
        BOOLEAN env_forced = (cmos_boot_policy() == CMOS_BOOT_VIRGIN);
        if (machine_get()->firmware_owns_nvram || env_forced) {
            for (int i = 0x0E; i < 0x80; i++)
                cmos_ram[i] = 0xFF;

            /* ...unless we carry the NVRAM that very ROM authored on our own
             * devices.  Virgin is a legitimate starting point (see above) but
             * it costs a boot: the BIOS reports the bad checksum, loads its
             * defaults, and only writes the layout it wants on the way out, so
             * our 0x3C boot order can first take effect one boot later.
             * Installing the authored blob makes boot #1 equal to that boot #2.
             *
             * ★Decided HERE, at run time, from setup_cfg — not staged into the
             * image at build time.  A real-BIOS ini and its SeaBIOS twin share
             * one disk on purpose, so the axis that builds the image is not
             * necessarily the axis that boots it; keying the decision on the
             * builder is how the Award ROM ended up being handed our
             * SeaBIOS-axis CMOS (see META_PATH_CMOS_REAL).
             *
             * CMOS_BOOT=virgin keeps meaning exactly what it says — it asks for
             * an uninitialised NVRAM, so it skips the seed too. */
            if (!env_forced && machine_get()->nvram_seed &&
                (vli_machine() ? sysbios486nvram_blob_len : sysbiosnvram_blob_len) == sizeof(cmos_data_t)) {
                const cmos_data_t *seed = (const cmos_data_t *)(const void *)
                                          (vli_machine() ? sysbios486nvram_blob : sysbiosnvram_blob);
                if (seed->magic == CMOS_MAGIC && seed->version >= 2) {
                    for (int i = 0x0E; i < CMOS_STD_SIZE; i++)
                        cmos_ram[i] = seed->standard[i];
                    /* Re-derive the bytes that describe THIS machine rather than
                     * the one the blob was authored on.  All four sit OUTSIDE the
                     * AT checksum range (0x10-0x2D), so the seed's own checksum —
                     * which we must not recompute, the layout being the BIOS's —
                     * stays valid.  0x32 (century) is restored right below by the
                     * live-clock rule that already applies to the virgin path. */
                    if (vli_machine()) {      /* 0x34/0x35 are inside one of its sums and not a memory size */
                        const UINT32 kb = g_guest_ram_mb > 1 ? (g_guest_ram_mb - 1) * 1024U : 0;
                        cmos_ram[0x17] = cmos_ram[0x30] = (UINT8)(kb > 0xFC00U ? 0 : kb);
                        cmos_ram[0x18] = cmos_ram[0x31] = (UINT8)((kb > 0xFC00U ? 0xFC00U : kb) >> 8);
                        vli_sums_write();
                        g_vli_seeded = TRUE;
                    } else
                        cmos_seed_extmem();
                    /* A layout that BIOS authored is now present, exactly as if a
                     * battery had carried it over — which is what the 0x3C boot
                     * order overlay waits for (see cmos_set_boot_sequence). */
                    g_cmos_authored = TRUE;
                }
            }

            /* ...except the century.  0x32 is the top half of the date the
             * clock in 0x00-0x09 is telling; it belongs to the RTC, not to the
             * BIOS's setup area, and it is only outside the 0x00-0x0D window
             * above by an accident of where the AT put it.  Blanking it does
             * not model a dead battery — a dead battery loses the whole date,
             * while this hands the BIOS a live, correct low half (year 0x26)
             * over a garbage high half.  Measured 2026-08-04 on the p65up5
             * Award ROM: it reads 00/02/04/07/08/09 as a valid 2026-08-04,
             * reads 0x32 = 0xFF, rejects the date as impossible and rewrites
             * the clock to 01/01/1997 — so every virgin boot on this axis threw
             * the wall clock away.  86Box's own BIOS-authored nvr for this
             * machine carries 0x32 = 0x20, i.e. the century is a populated byte
             * on the oracle too. */
            cmos_ram[CMOS_RTC_CENTURY] = bin_to_bcd(bin_ct);

            serial_printf("[CMOS] NVRAM %a (century 0x32 kept), foreign BIOS owns "
                          "the layout (%s)\n",
                          g_cmos_authored
                              ? "<- that ROM's own authored seed (embedded; its "
                                "checksum, ext-mem re-derived for this machine)"
                              : "0x0E-0x7F = FF",
                          env_forced ? "CMOS_BOOT=virgin"
                                     : machine_get()->name);
            g_cmos_foreign_bios = TRUE;
            goto cmos_defaults_done;
        }
    }

    /* Standard CMOS defaults (unchanged from previous cmos_init). */
    cmos_ram[0x0E] = 0x00;  /* Diagnostic status: no errors */
    cmos_ram[0x14] = 0x27;  /* 80x25 color + 1 floppy + coprocessor */
    cmos_ram[0x10] = 0x00;  /* Floppy drive types — see cmos_set_floppy */
    cmos_ram[0x12] = 0x00;  /* HDD type byte — see cmos_set_hdd */
    cmos_ram[0x3C] = 0x01;  /* Award boot sequence "C,A" — see cmos_set_boot_sequence */
    /* Phoenix century byte (BCD).  Now that cmos_read returns the raw
     * NVRAM byte (matching Bochs), seed it from the host century so
     * SeaBIOS POST sees the correct value on first read.  Default to
     * BCD (Status B starts with DM=0 above). */
    cmos_ram[CMOS_RTC_CENTURY] = bin_to_bcd(bin_ct);

    /* Extended memory derived from the resolved guest RAM size (see
     * cmos_seed_extmem — shared with the period-BIOS seed path). */
    {
        cmos_seed_extmem();

        /* ---- The AT pair, which we were leaving at zero ------------------
         *
         * 0x15/0x16 (base KB) and 0x17/0x18 (extended KB above 1 MB) are the
         * ORIGINAL PC/AT memory-size words.  0x30/0x31 above are the later
         * Phoenix/AMI duplicate of 0x17/0x18, and seeding only the duplicate
         * is what we were doing — SeaBIOS reads 0x30/0x31 (and 0x34/0x35), so
         * OUR firmware was satisfied and nothing upstream complained.
         *
         * Period software reads the AT pair directly, and it got 0.  Measured
         * 2026-08-06 in the Win95 setup trace: at «System Analysis» the only
         * device traffic is
         *     [CMO] read reg=17 val=0
         *     [CMO] read reg=18 val=0
         * and the next thing on screen is SU0152 «0 bytes of memory».  In the
         * same run 0x34/0x35 read back correctly (0x0100 → 32 MB) and nobody
         * touched 0x30/0x31 at all, so this was not a derivation bug — those
         * two bytes were simply never written.  It also explains why the
         * `system_bios = real` axis never showed SU0152: there our seeder
         * stands down entirely and the Award ROM fills the AT pair itself.
         *
         * Bochs (BX_CMOS_MEM_BASE_LOW / BX_CMOS_MEM_EXTMEM_LOW and their HI
         * halves) and 86Box both seed both pairs;
         * they carry the same value and the same 0xFC00 cap as 0x30/0x31 —
         * a 16-bit KB field cannot express more than 63 MB either way. */
        cmos_ram[0x15] = (UINT8)(640U & 0xFF);          /* base memory, KB */
        cmos_ram[0x16] = (UINT8)((640U >> 8) & 0xFF);
        cmos_ram[0x17] = cmos_ram[0x30];                /* = extended KB */
        cmos_ram[0x18] = cmos_ram[0x31];
    }

    /* Boot flags: Floppy → CD → HDD (see original cmos_init for decode). */
    cmos_ram[0x38] = 0x20;
    cmos_ram[0x3D] = 0x31;

cmos_defaults_done:

    /* 1 Hz UIE/AIE tick — always running so that Status B bit flips      *
     * take effect on the next whole-second boundary without needing a    *
     * separate register-hookup.                                           */
    /* §rtc-off-bsp — 타이머 스레드에서 돈다.  이 콜백이 만지는 것은 CMOS 자기 상태
     * (rtc_reg) 와 PIC 뿐이고, 둘 다 락으로 지켜진다(§cmos-lock).  게스트 RAM 을
     * 만지지 않으므로 vCPU 직렬화가 필요 없다 — 실기의 RTC 도 CPU 와 무관하게 자기
     * 시간에 돈다. */
    rtc_second_handle = timer_register(rtc_second_tick, NULL, 1000000ULL);

    /* PIE scheduler is registered lazily from rtc_update_periodic_timer;  *
     * no-op here because the default Status B has PIE=0.                  */
    rtc_update_periodic_timer();

    snapshot_register(&cmos_snap_ops);
}

/* ================================================================== */
/* Read / write                                                        */
/* ================================================================== */

static UINT8 cmos_read_data(void)
{
    UINT8 reg = cmos_addr & 0x7F;
    UINT8 val;

    if (reg <= CMOS_RTC_YEAR) {
        UINT8 sec, min, hour, dow, day, month, year, century;
        UINT32 us;
        current_time(&sec, &min, &hour, &dow, &day, &month, &year, &century, &us);

        UINT8 bin;
        switch (reg) {
            case CMOS_RTC_SECONDS:  bin = sec;   break;
            case CMOS_RTC_MINUTES:  bin = min;   break;
            case CMOS_RTC_HOURS:    bin = hour;  break;
            case CMOS_RTC_WEEKDAY:  bin = dow;   break;
            case CMOS_RTC_DAY:      bin = day;   break;
            case CMOS_RTC_MONTH:    bin = month; break;
            case CMOS_RTC_YEAR:     bin = year;  break;
            case CMOS_RTC_SECONDS_ALARM:
            case CMOS_RTC_MINUTES_ALARM:
            case CMOS_RTC_HOURS_ALARM:
                val = rtc_reg[reg];
                debug_printf(DBG_CLS_CMOS, "read reg=%x val=%x\n",
                             (UINT64)reg, (UINT64)val);
                return val;
            default:
                bin = 0; break;
        }
        val = fmt_out(reg, bin);
        debug_printf(DBG_CLS_CMOS, "read reg=%x val=%x\n",
                     (UINT64)reg, (UINT64)val);
        return val;
    }

    if (reg == CMOS_STATUS_A) {
        UINT8 sec, min, hour, dow, day, month, year, century;
        UINT32 us;
        current_time(&sec, &min, &hour, &dow, &day, &month, &year, &century, &us);
        /* UIP — the whole update cycle, as 86Box nvr_at.c schedules it: raised
         * 244 µs before the registers change (our seconds tick, us = 0) and held
         * for the 1984 µs the MC146818 takes to finish the update, i.e. a
         * 2228 µs window a second.  Only the 244 µs lead used to be modelled,
         * so software that polls for the UIP 1→0 edge to find a second boundary
         * had a ninth of the chance to see it.  SET (Status B bit 7) inhibits
         * updates and reads UIP as 0 (86Box: writing SET clears it). */
        UINT8 uip = ((us >= 999756U || us < 1984U) &&
                     !(rtc_reg[CMOS_STATUS_B] & 0x80)) ? 0x80 : 0x00;
        val = (UINT8)((rtc_reg[CMOS_STATUS_A] & 0x7F) | uip);
        debug_printf(DBG_CLS_CMOS, "read reg=%x val=%x\n",
                     (UINT64)reg, (UINT64)val);
        return val;
    }

    if (reg == CMOS_STATUS_C) {
        /* Read-to-clear: hand back the OR of PF/AF/UF/IRQF accumulated
         * since the last read, then reset so the next IRQ8 source
         * re-sets bits cleanly.                                       */
        val = rtc_reg[CMOS_STATUS_C];
        rtc_reg[CMOS_STATUS_C] = 0;
        if (!g_rtc_stalled) g_rtc_stall_seen = 0;       /* §rtc-owed */
        debug_printf(DBG_CLS_CMOS, "read reg=%x val=%x\n",
                     (UINT64)reg, (UINT64)val);
        return val;
    }

    if (reg == CMOS_STATUS_B || reg == CMOS_STATUS_D) {
        val = rtc_reg[reg];
        debug_printf(DBG_CLS_CMOS, "read reg=%x val=%x\n",
                     (UINT64)reg, (UINT64)val);
        return val;
    }

    if (reg == CMOS_RTC_CENTURY) {
        /* Read the raw NVRAM byte as Bochs does (cmos.cc:451-453 stores
         * the value verbatim on write).  Going through current_time() +
         * bin_to_bcd() round-trips invalid BCD inputs through binary
         * conversion and loses the original byte — visible when a
         * guest writes a non-BCD pattern (e.g. NVRAM r/w roundtrip
         * tests).  RTC century rollover refresh would require a
         * periodic write-back to cmos_ram[0x32]; skipped for now (no
         * test relies on a multi-century RTC run). */
        val = cmos_ram[reg];
        debug_printf(DBG_CLS_CMOS, "read reg=%x val=%x\n",
                     (UINT64)reg, (UINT64)val);
        return val;
    }

    /* General CMOS RAM. */
    val = cmos_ram[reg];
    debug_printf(DBG_CLS_CMOS, "read reg=%x val=%x\n",
                 (UINT64)reg, (UINT64)val);
    return val;
}

static void cmos_write_data(UINT8 val)
{
    UINT8 reg = cmos_addr & 0x7F;

    debug_printf(DBG_CLS_CMOS, "write reg=%x val=%x\n",
                 (UINT64)reg, (UINT64)val);

    if (reg <= CMOS_RTC_YEAR) {
        if (reg == CMOS_RTC_SECONDS_ALARM ||
            reg == CMOS_RTC_MINUTES_ALARM ||
            reg == CMOS_RTC_HOURS_ALARM) {
            rtc_reg[reg] = val;
            return;
        }
        UINT8 sec, min, hour, dow, day, month, year, century;
        UINT32 us;
        current_time(&sec, &min, &hour, &dow, &day, &month, &year, &century, &us);

        UINT8 bin = fmt_in(reg, val);
        switch (reg) {
            case CMOS_RTC_SECONDS:  sec   = bin; break;
            case CMOS_RTC_MINUTES:  min   = bin; break;
            case CMOS_RTC_HOURS:    hour  = bin; break;
            case CMOS_RTC_WEEKDAY:  dow   = bin; break;
            case CMOS_RTC_DAY:      day   = bin; break;
            case CMOS_RTC_MONTH:    month = bin; break;
            case CMOS_RTC_YEAR:     year  = bin; break;
            default: break;
        }
        set_seed(sec, min, hour, dow, day, month, year, century);
        rtc_offset_follow_guest();
        return;
    }

    if (reg == CMOS_STATUS_A) {
        /* UIP (bit 7) is read-only. */
        rtc_reg[CMOS_STATUS_A] = (UINT8)(val & 0x7F);
        g_rtc_resched_req = TRUE;       /* §lock-then-timer — 락 밖에서 처리 */
        return;
    }

    if (reg == CMOS_STATUS_B) {
        /* Format bits change presentation only; base_* stay binary.       *
         * PIE/UIE/AIE enable bits affect the IRQ8 scheduler.              */
        rtc_reg[CMOS_STATUS_B] = val;
        g_rtc_resched_req = TRUE;       /* §lock-then-timer */
        return;
    }

    if (reg == CMOS_STATUS_C) {
        /* Read-only per spec; writes ignored. */
        return;
    }

    if (reg == CMOS_STATUS_D) {
        /* VRT (bit 7) always reads 1 regardless of writes. */
        rtc_reg[CMOS_STATUS_D] = (UINT8)(val | 0x80);
        return;
    }

    if (reg == CMOS_RTC_CENTURY) {
        /* Store raw byte for read-back consistency (matches Bochs
         * cmos.cc:451-453).  Also update the binary base_century via
         * set_seed so RTC date math is correct when guest writes a
         * valid BCD value.  Invalid BCD writes still update set_seed
         * to whatever bcd_to_bin returns (matches "garbage in, garbage
         * out") but the raw byte is preserved for the next read. */
        UINT8 sec, min, hour, dow, day, month, year, century;
        UINT32 us;
        current_time(&sec, &min, &hour, &dow, &day, &month, &year, &century, &us);
        UINT8 dm = (rtc_reg[CMOS_STATUS_B] & RTC_B_DM) ? 1 : 0;
        UINT8 new_c = dm ? val : bcd_to_bin(val);
        set_seed(sec, min, hour, dow, day, month, year, new_c);
        rtc_offset_follow_guest();
        cmos_ram[reg] = val;
        return;
    }

    cmos_ram[reg] = val;
    cmos_mark_dirty();
}

/* ================================================================== */
/* I/O port callbacks                                                 */
/* ================================================================== */

static UINT8 cmos_io_read(UINT16 port)
{
    if (port != 0x71) return 0xFF;   /* port 0x70 is write-only */
    CMOS_LOCK();
    UINT8 v = cmos_read_data();
    CMOS_UNLOCK();
    rtc_owed_pace();                                    /* §rtc-owed */
    return v;
}

static void cmos_io_write(UINT16 port, UINT8 val)
{
    CMOS_LOCK();
    if (port == 0x70)
        cmos_addr = val;  /* NMI mask bit (bit 7) is stored but we ignore it */
    else if (port == 0x71)
        cmos_write_data(val);
    CMOS_UNLOCK();

    /* §lock-then-timer — 재스케줄은 반드시 락 밖에서. */
    if (g_rtc_resched_req) { g_rtc_resched_req = FALSE; rtc_update_periodic_timer(); }
}

void cmos_ioport_init(void)
{
    /* MC146818 / PIIX3 RTC.  0x70 is write-only index+NMI-mask;
     * 0x71 is the data register (byte RW). */
    ioport_set_write8(0x70, cmos_io_write);
    ioport_set_read8 (0x71, cmos_io_read);
    ioport_set_write8(0x71, cmos_io_write);
}

/* ================================================================== */
/* CMOS RAM accessors                                                  */
/* ================================================================== */

const UINT8 *cmos_get_ram(void)
{
    return cmos_ram;
}

void cmos_set_ram(const UINT8 *src)
{
    for (int i = 0; i < 128; i++)
        cmos_ram[i] = src[i];
}

/* Live host wall time (epoch seconds), pause-ignoring.  Computed from a   *
 * raw rdtsc snapshot at cmos_init plus the elapsed real wall time since   *
 * — never goes through tsc_now() so the returned value advances even      *
 * while the guest is paused (TSC frozen).  The deliberate UI-vs-guest    *
 * split: guest reads of CMOS go through `current_time` which IS pause-   *
 * aware (correct — a paused guest shouldn't see time advance).            */
/* Microseconds on the same anchor as host_wall_secs_now().  Split out so the
 * snapshot can carry the sub-second PHASE alongside the second: without it a
 * load lands the RTC second boundary wherever the reload happened to be, and
 * everything the boundary drives (register update, UIP window, UF/AF) shifts
 * by up to a full second.  Measured on the 86Box axis — see
 * cmos_snap_v3_t.  */
static UINT64 host_wall_us_now(void)
{
    if (tsc_per_us == 0) return host_secs_at_init * 1000000ULL;
    UINT64 elapsed_ticks = tsc_rdtsc() - raw_tsc_at_init;
    return host_secs_at_init * 1000000ULL + elapsed_ticks / tsc_per_us;
}

static UINT64 host_wall_secs_now(void)
{
    return host_wall_us_now() / 1000000ULL;
}

void cmos_get_datetime(UINT16 *year, UINT8 *month, UINT8 *day,
                       UINT8 *hour, UINT8 *minute, UINT8 *second)
{
    INT64 vcmos_secs = (INT64)host_wall_secs_now() + rtc_offset_secs;
    UINT16 yr; UINT8 mo, dy, hh, mm, ss;
    epoch_secs_to_datetime(vcmos_secs, &yr, &mo, &dy, &hh, &mm, &ss);
    if (year)   *year   = yr;
    if (month)  *month  = mo;
    if (day)    *day    = dy;
    if (hour)   *hour   = hh;
    if (minute) *minute = mm;
    if (second) *second = ss;
}

void cmos_set_datetime(UINT16 year, UINT8 month, UINT8 day,
                       UINT8 hour, UINT8 minute, UINT8 second)
{
    /* Recompute the wall-time offset against the LIVE host wall — not    *
     * tsc_now() — so a user editing time mid-pause (Setup) gets the      *
     * offset they intuitively typed (vs the pause-frozen TSC).  Both     *
     * sides of the subtraction are real wall seconds.                     */
    INT64 user_secs = datetime_to_epoch_secs(year, month, day,
                                             hour, minute, second);
    INT64 host_secs = (INT64)host_wall_secs_now();
    rtc_offset_secs = user_secs - host_secs;
    rtc_own_time = TRUE;

    /* Re-seed the guest-facing base_* — guest reads of vCMOS still go    *
     * through current_time (pause-aware).  set_seed uses tsc_now(); that *
     * may be the paused snapshot, but that's fine because the guest      *
     * isn't reading vCMOS during pause, and once unpaused tsc_now starts *
     * advancing from this snapshot.                                       */
    UINT8 century = (UINT8)(year / 100);
    UINT8 yic     = (UINT8)(year % 100);
    UINT8 dow     = zeller_dow(year, month, day);
    set_seed(second, minute, hour, dow, day, month, yic, century);
}

/* ================================================================== */
/* Factory datetime — /CMOS.DEFAULTS.INI                               */
/*                                                                     *
 * Stored as absolute date/time fields (NOT as offset), so Load Setup   *
 * Defaults can compute a fresh offset against whatever host wall is at  *
 * revert time.  The install-time offset would be stale — host wall     *
 * advances between install and revert.                                 *
 *                                                                     *
 * Format ([cmos] section, decimal fields):                             *
 *   year   = 1995                                                       *
 *   month  = 1                                                          *
 *   day    = 1                                                          *
 *   hour   = 0                                                          *
 *   minute = 0                                                          *
 *   second = 0                                                          *
 *                                                                     *
 * §class-clock (2026-12-27 user): `year` alone = that year with the     *
 * host's month · day · time of the moment.  `first_start = 1` (New      *
 * Machine writes it) = also applied when the machine has no saved CMOS. *
 *                                                                     *
 * Missing file → cmos_factory_get_datetime returns FALSE; caller       *
 * should fall back to a sensible policy (typically: leave RTC alone).  *
 * ================================================================== */

typedef struct {
    UINT16 year;
    UINT8  month, day, hour, minute, second;
    BOOLEAN have_year, have_month, have_day, have_hour, have_minute, have_second;
    BOOLEAN first_start;
} factory_dt_t;

static BOOLEAN parse_u32_dec(const char *s, UINT32 *out)
{
    if (!s || !*s) return FALSE;
    UINT32 v = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return FALSE;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (UINT32)(*s - '0');
        s++;
    }
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    if (*s) return FALSE;
    *out = v;
    return TRUE;
}

static EFI_STATUS factory_dt_cb(const char *section, const char *key,
                                const char *value, void *ctx)
{
    if (!ini_streq_ci(section, "cmos")) return EFI_SUCCESS;
    factory_dt_t *f = (factory_dt_t *)ctx;
    UINT32 v;
    if (!parse_u32_dec(value, &v)) {
        serial_printf("cmos_factory: bad %s value '%s'\n", key, value);
        return EFI_INVALID_PARAMETER;
    }
    if      (ini_streq_ci(key, "year"))   { f->year   = (UINT16)v; f->have_year   = TRUE; }
    else if (ini_streq_ci(key, "month"))  { f->month  = (UINT8)v;  f->have_month  = TRUE; }
    else if (ini_streq_ci(key, "day"))    { f->day    = (UINT8)v;  f->have_day    = TRUE; }
    else if (ini_streq_ci(key, "hour"))   { f->hour   = (UINT8)v;  f->have_hour   = TRUE; }
    else if (ini_streq_ci(key, "minute")) { f->minute = (UINT8)v;  f->have_minute = TRUE; }
    else if (ini_streq_ci(key, "second")) { f->second = (UINT8)v;  f->have_second = TRUE; }
    else if (ini_streq_ci(key, "first_start")) f->first_start = v != 0;
    return EFI_SUCCESS;
}

static BOOLEAN     g_factory_dt_tried;
static BOOLEAN     g_factory_dt_ok;
static factory_dt_t g_factory_dt;

BOOLEAN cmos_factory_get_datetime(UINT16 *year, UINT8 *month, UINT8 *day,
                                  UINT8 *hour, UINT8 *minute, UINT8 *second)
{
    if (!g_factory_dt_tried) {
        g_factory_dt_tried = TRUE;
        static char buf[512];
        UINTN n = 0;
        EFI_STATUS st = meta_read_file("/CMOS.DEFAULTS.INI", buf,
                                       sizeof(buf) - 1, &n);
        if (st == EFI_SUCCESS && n < sizeof(buf)) {
            buf[n] = '\0';
            factory_dt_t parsed = {0};
            if (ini_parse(buf, n, factory_dt_cb, &parsed) == EFI_SUCCESS &&
                parsed.have_year &&
                ((parsed.have_month && parsed.have_day && parsed.have_hour &&
                  parsed.have_minute && parsed.have_second) ||
                 !(parsed.have_month || parsed.have_day || parsed.have_hour ||
                   parsed.have_minute || parsed.have_second))) {
                g_factory_dt = parsed;
                g_factory_dt_ok = TRUE;
            } else {
                serial_print("cmos_factory: /CMOS.DEFAULTS.INI parse "
                             "incomplete — ignoring\n");
            }
        } else if (st != EFI_NOT_FOUND) {
            serial_printf("cmos_factory: /CMOS.DEFAULTS.INI read failed: %d\n",
                          (INT64)st);
        }
    }
    if (!g_factory_dt_ok) return FALSE;
    if (!g_factory_dt.have_month) {              /* the year alone: the rest is now's */
        factory_dt_t *f = &g_factory_dt;
        epoch_secs_to_datetime((INT64)host_wall_secs_now(), &(UINT16){0},
                               &f->month, &f->day, &f->hour, &f->minute, &f->second);
        const UINT8 last = days_in_month(f->month, f->year);     /* 29 February */
        if (f->day > last) f->day = last;
    }
    if (year)   *year   = g_factory_dt.year;
    if (month)  *month  = g_factory_dt.month;
    if (day)    *day    = g_factory_dt.day;
    if (hour)   *hour   = g_factory_dt.hour;
    if (minute) *minute = g_factory_dt.minute;
    if (second) *second = g_factory_dt.second;
    return TRUE;
}

/* ================================================================== */
/* CMOS persistence (metadata partition /CMOS.BIN)                     */
/* ================================================================== */

/* Which NVRAM file this boot owns.  Keyed on the MACHINE rather than on
 * g_cmos_foreign_bios so it answers the same before and after cmos_init
 * (ui_setup reads the file outside the machine-init order), and so the
 * CMOS_BOOT=virgin escape hatch — a "hand the firmware an uninitialised NVRAM"
 * knob, not an axis — does not silently redirect the axis's persistence.
 * See META_PATH_CMOS_REAL for why the two axes must not share one file. */
static const char *cmos_meta_path(void)
{
    return machine_get()->firmware_owns_nvram ? META_PATH_CMOS_REAL
                                              : META_PATH_CMOS;
}

/* §class-clock — no saved CMOS: the machine's first start.  The offset is written with the guest's first NVRAM save. */
static void cmos_first_start_clock(void)
{
    UINT16 y; UINT8 mo, d, h, mi, s;
    if (!cmos_factory_get_datetime(&y, &mo, &d, &h, &mi, &s) || !g_factory_dt.first_start) return;
    cmos_set_datetime(y, mo, d, h, mi, s);
    rtc_offset_start = rtc_offset_secs;
    if (!g_factory_dt.have_month) rtc_own_time = FALSE;     /* the time of day is this computer's: it follows a correction */
    cmos_ram[CMOS_RTC_CENTURY] = fmt_out(CMOS_RTC_CENTURY, rtc.base_century);
    serial_printf("CMOS: first start - the clock starts in %d\n", (UINT64)y);
}

BOOLEAN cmos_save_to_disk(void)
{
    if (!meta_is_mounted())
        return FALSE;
    if (cmos_boot_policy() == CMOS_BOOT_COLD) {   /* §cmos-boot — 저장도 하지 않는다 */
        serial_print("CMOS: save skipped (CMOS_BOOT=cold)\n");
        return TRUE;
    }

    static cmos_data_t buf __attribute__((aligned(512)));

    buf.magic   = CMOS_MAGIC;
    buf.version = CMOS_VERSION;

    /* Slots 0x00-0x0D are unused (RTC is virtualised on the TSC axis
     * and reseeds from host at each cmos_init); dumping them preserves
     * the on-disk layout but the values are always 0.                 */
    for (int i = 0; i < CMOS_STD_SIZE; i++)
        buf.standard[i] = cmos_ram[i];

    /* Extended CMOS: not emulated yet — zero-fill */
    for (int i = 0; i < CMOS_EXT_SIZE; i++)
        buf.extended[i] = 0;

    /* Battery-backup model: persist only the wall-time offset.  Survives  *
     * power-off + the host's own RTC continues to tick while we're off,   *
     * so on next boot vCMOS = host + offset gives the natural "clock kept *
     * going" behaviour.  No periodic disk writes needed.                  */
    buf.rtc_offset_secs = rtc_offset_secs;

    for (int i = 0; i < (int)sizeof(buf.reserved); i++)
        buf.reserved[i] = 0;

    if (EFI_ERROR(meta_write_file(cmos_meta_path(), &buf, sizeof(buf)))) {
        serial_print("CMOS: save to disk failed\n");
        return FALSE;
    }

    serial_print("CMOS: saved to metadata partition\n");
    return TRUE;
}

BOOLEAN cmos_load_from_disk(void)
{
    if (!meta_is_mounted())
        return FALSE;

    /* virgin 도 복원을 막는다 — 안 그러면 cmos_init 이 방금 깐 0xFF 위에
     * /CMOS.BIN 이 다시 써져 노브가 아무 일도 안 한다.  cold 는 시드는 살리고
     * «지난 부팅» 만 버린다.  (§cmos-boot) */
    switch (cmos_boot_policy()) {
    case CMOS_BOOT_VIRGIN:
        serial_print("CMOS: load skipped (CMOS_BOOT=virgin)\n");
        return FALSE;
    case CMOS_BOOT_COLD:
        serial_print("CMOS: restore skipped (CMOS_BOOT=cold) — authored seed only, "
                     "like the oracle's fresh nvr\n");
        return FALSE;
    case CMOS_BOOT_BATTERY:
        break;
    }

    static cmos_data_t buf __attribute__((aligned(512)));

    UINTN n = 0;
    EFI_STATUS st = meta_read_file(cmos_meta_path(), &buf, sizeof(buf), &n);
    if (st == EFI_NOT_FOUND) {
        serial_print("CMOS: no saved data (file missing)\n");
        cmos_first_start_clock();
        return FALSE;
    }
    if (EFI_ERROR(st) || n < sizeof(buf)) {
        serial_print("CMOS: read from disk failed\n");
        return FALSE;
    }

    if (buf.magic != CMOS_MAGIC) {
        serial_print("CMOS: no saved data (magic mismatch)\n");
        return FALSE;
    }

    /* §nvram-486 — sums this ROM would refuse («CMOS checksum error - Defaults loaded», then no hard disk): a C: master's NVRAM
     * from ANOTHER board (MSDOS-cirrus-real was installed on p65up5), or one switched off at that message.  The seed stays. */
    if (vli_machine() && g_vli_seeded && !vli_sums_ok(buf.standard)) {
        serial_print("CMOS: the saved NVRAM is not one this board's BIOS finished writing - starting from its seed\n");
        return FALSE;
    }
    g_vli_seeded = FALSE;

    /* From here the restore commits — mark it so the ini seeders stand down.
     * This is the whole point of a battery: what the guest's firmware wrote
     * last boot outranks what our config would seed. */
    g_cmos_restored = TRUE;
    /* A restored file on the period-BIOS axis IS that BIOS's own layout — it
     * wrote it and cmos_flush_if_dirty saved it.  (On the SeaBIOS axis the flag
     * is unused; the 0x3C overlay there gates on g_cmos_restored as before.) */
    g_cmos_authored = TRUE;

    /* Restore only 0x0E-0x7F.  0x00-0x0D (RTC + status) are owned by
     * the TSC-axis seed established in cmos_init; overwriting would
     * invalidate the current wall-clock anchor for zero benefit.
     * 0x30/0x31 + 0x34/0x35 (extended memory size) are derived each
     * boot from g_guest_ram_mb in cmos_init — loading the stale value
     * lies to SeaBIOS about RamSize and triggers NPF on ZoneHigh write.
     * ★Only on OUR firmware's axis.  Under a foreign BIOS nothing re-derives
     * them (its seeder stands down), so skipping left the virgin 0xFF there —
     * and the 486 board's Award ROM keeps a checksum over 0x34-0x38 at
     * 0x39/0x3A, so every boot after a Save & Exit read "CMOS checksum error"
     * (2026-11-20, vli486sv2g: the oracle's own NVRAM failed the same way).
     * The ROM that wrote the layout gets it back as written. */
    for (int i = 0x0E; i < CMOS_STD_SIZE; i++) {
        if (!g_cmos_foreign_bios && (i == 0x30 || i == 0x31 || i == 0x34 || i == 0x35))
            continue;
        cmos_ram[i] = buf.standard[i];
    }

    /* v2+: apply persisted wall-time offset.  Re-shift base_* so guest- *
     * facing reads (current_time) line up with the offset model from    *
     * here on.  v1 saves had no offset field — treat as 0.              */
    if (buf.version >= 2) {
        rtc_offset_secs = buf.rtc_offset_secs;
        rtc_offset_start = rtc_offset_secs;
        if (rtc_offset_secs != 0) {
            rtc_shift(rtc_offset_secs);
        }
    }

    /* ★0x32 is the clock's century, not free NVRAM — the byte copied back
     * above is whatever the last save held (a META-authored CMOS.BIN carries
     * 00), while the clock itself was just re-derived from host + offset.  Left
     * alone, INT 1Ah handed the guest CH=00: year 26 still passed MS-DOS as
     * 2026, but a guest-set 2001 came back after a reboot as 1980-01-04.
     * Re-derive it from the clock, in the format Status B says. */
    {
        UINT8 dm = (rtc_reg[CMOS_STATUS_B] & RTC_B_DM) ? 1 : 0;
        cmos_ram[CMOS_RTC_CENTURY] = dm ? rtc.base_century : bin_to_bcd(rtc.base_century);
    }

    serial_print("CMOS: loaded from metadata partition\n");
    return TRUE;
}

/* ================================================================== */
/* Floppy / HDD attach-time CMOS publication                           */
/* ================================================================== */

void cmos_reset_detected_hw(void)
{
    /* Clear ONLY when the attach pass is going to write these bytes back.
     *
     * This runs between cmos_load_from_disk() and the attach pass so that a
     * restored image cannot carry yesterday's hardware — but the seeders that
     * were supposed to re-derive it stand down on exactly the runs where a
     * saved image was loaded (§battery, cmos_set_floppy/cmos_set_hdd).  Clear
     * plus never-repopulate is not "re-derived", it is erased: the guest's own
     * BIOS Setup config came back from disk and was then zeroed in place, so
     * the next POST found no floppy and no fixed disk (BDA 40:75 = 0, which is
     * FDISK reporting "no fixed disks" on a machine whose POST had just
     * auto-detected the drive by name).  Same reasoning for a period BIOS,
     * which owns these bytes from its first boot. */
    if (g_cmos_restored || g_cmos_foreign_bios)
        return;

    /* Floppy types (both nibbles) */
    cmos_ram[0x10] = 0x00;
    /* HDD type + extended type */
    cmos_ram[0x12] = 0x00;
    cmos_ram[0x19] = 0x00;
    cmos_ram[0x1A] = 0x00;
    /* Per-drive geometry (9 bytes each) */
    for (UINT8 r = 0x1B; r <= 0x2C; r++)
        cmos_ram[r] = 0x00;
    /* Equipment byte bit 0 (boot floppy present) */
    cmos_ram[0x14] &= (UINT8)~0x01;
}

void cmos_set_floppy(UINT8 drv_idx, UINT8 type)
{
    /* Battery-backed CMOS already restored → the guest owns these bytes now.
     * Re-seeding would wipe what its BIOS Setup saved.  A period BIOS owns them
     * from the very first boot (§foreign-bios). */
    if (g_cmos_restored || g_cmos_foreign_bios) return;

    if (drv_idx > 1 || (type & 0x0F) != type)
        return;

    UINT8 b = cmos_ram[0x10];
    if (drv_idx == 0)
        b = (UINT8)((b & 0x0F) | (type << 4));
    else
        b = (UINT8)((b & 0xF0) | type);
    cmos_ram[0x10] = b;

    /* CMOS 0x14 (equipment byte): bit 0 = boot floppy installed.
     * Keep it in sync so BDA equipment word (0x410) reflects reality. */
    UINT8 any_floppy = (cmos_ram[0x10] != 0) ? 1 : 0;
    cmos_ram[0x14] = (UINT8)((cmos_ram[0x14] & ~0x01) | any_floppy);
    cmos_update_checksum();   /* keep 0x2E/0x2F in step — see cmos.h */
}

void cmos_set_hdd(UINT8 drv_idx, UINT16 cyls, UINT8 heads, UINT8 spt)
{
    /* Seeded on EVERY boot, battery or not — only a period BIOS, which owns the
     * whole layout from the first boot (§foreign-bios), keeps us out.  On the
     * SeaBIOS axis there is no Setup to write these bytes: we ARE the
     * auto-detect, and the type must follow the drives actually attached.
     * Gated on g_cmos_restored it froze at the drives the saved NVRAM had seen:
     * a slave added after the master was frozen (2026-10-26, doskit on
     * win95/cirrus/installed-kor.ini) kept drive-1 type "none" while SeaBIOS
     * still served it as INT 13h 0x81.  Win95 put that drive in MS-DOS
     * compatibility mode (IOS.LOG "Unit number 03 going through real mode
     * drivers") and every access to it spun SeaBIOS through a 32 s `await_ide`
     * timeout on ports ESDI_506 was trapping — My Computer hung on an
     * hourglass.  An unchanged drive re-seeds to the bytes it already had. */
    if (g_cmos_foreign_bios) return;

    if (drv_idx > 1)
        return;

    /* CMOS 0x12 (HDD type byte): mark the nibble for this drive as
     * "extended" (0xF) — hard_drive_post/POST then consults 0x19/0x1A
     * for the actual type and 0x1B+/0x24+ for geometry. */
    UINT8 type_byte = cmos_ram[0x12];
    if (drv_idx == 0)
        type_byte = (UINT8)((type_byte & 0x0F) | 0xF0);
    else
        type_byte = (UINT8)((type_byte & 0xF0) | 0x0F);
    cmos_ram[0x12] = type_byte;

    /* Extended type register: 47 = user-definable */
    UINT8 ext_reg          = (drv_idx == 0) ? 0x19 : 0x1A;
    UINT8 base             = (drv_idx == 0) ? 0x1B : 0x24;
    cmos_ram[ext_reg] = 47;

    /* Standard defaults for precomp / control / landing zone.
     * Matches Bochs cmos.cc setup for an ata-master entry:
     *   precomp  = 0xFFFF  (modern drives don't do write precomp)
     *   control  = 0xC8 if heads > 8, else 0x00 (heads-gt-8 flag is
     *              bit 3; Bochs always sets the "always C8" variant
     *              for user-definable disks, matching what our earlier
     *              3-way snapshot saw in Bochs's FDPT) */
    UINT16 precomp = 0xFFFF;
    UINT8  control = 0xC8;
    UINT16 landing = cyls;

    cmos_ram[base + 0x00] = (UINT8)(cyls & 0xFF);          /* 0x1B / 0x24 — cyl lo  */
    cmos_ram[base + 0x01] = (UINT8)((cyls >> 8) & 0xFF);   /* 0x1C / 0x25 — cyl hi  */
    cmos_ram[base + 0x02] = heads;                         /* 0x1D / 0x26 — heads   */
    cmos_ram[base + 0x03] = (UINT8)(precomp & 0xFF);       /* 0x1E / 0x27 — precomp lo */
    cmos_ram[base + 0x04] = (UINT8)((precomp >> 8) & 0xFF);/* 0x1F / 0x28 — precomp hi */
    cmos_ram[base + 0x05] = control;                       /* 0x20 / 0x29 — control  */
    cmos_ram[base + 0x06] = (UINT8)(landing & 0xFF);       /* 0x21 / 0x2A — land lo  */
    cmos_ram[base + 0x07] = (UINT8)((landing >> 8) & 0xFF);/* 0x22 / 0x2B — land hi  */
    cmos_ram[base + 0x08] = spt;                           /* 0x23 / 0x2C — sectors  */
    cmos_update_checksum();   /* keep 0x2E/0x2F in step — see cmos.h */
}

/* CMOS 0x39 (SeaBIOS CMOS_BIOS_DISKTRANSFLAG) — INT 13h geometry TRANSLATION,
 * 2 bits per ATA drive, keyed on SeaBIOS's cntl_id = channel*2 + slave
 * (ata.c:722).  0 = NONE, 1 = LBA, 2 = LARGE.
 *
 * ★SeaBIOS does NOT run its own heuristic for ATA drives.  block.c
 * get_translation() short-circuits on the very first branch —
 *
 *     if (CONFIG_QEMU && type == DTYPE_ATA) {
 *         // Emulators pass in the translation info via nvram.
 *         u8 translation = rtc_read(CMOS_BIOS_DISKTRANSFLAG + cntl_id/4);
 *
 * — so whatever we leave in this byte IS the answer.  We never wrote it, and a
 * zeroed CMOS reads back TRANSLATION_NONE: the device CHS goes to INT 13h
 * verbatim and fill_fdpt clamps the cylinder field at 1024.  On a 1 GB virtual
 * disk that is 2080/16/63 -> 1024*16*63 = 1 032 192 of 2 096 640 sectors, i.e.
 * INT 13h could reach HALF the drive.
 *
 * Measured 2026-08-21 (experiments/ini/win95/install-kor-firstboot.ini): Win95's
 * ESDI_506.PDR then never ran its per-drive BPB scan, so the page count for its
 * bus-master DMA buffer stayed 0; the allocate-retry loop is `dec eax / jnz`, so
 * 0 wrapped to 0xFFFFFFFF and the driver made ~4.29 billion failing
 * _PageAllocate calls.  The guest looked frozen at the first-boot splash with no
 * disk I/O at all.  The period Award ROM on the same disk reports 520/64/63 and
 * gets through — that A/B is what named this byte as the gap.
 *
 * The value mirrors SeaBIOS's own heuristic (block.c get_translation, the arm we
 * are standing in for), so a drive that would have been left alone still is. */
void cmos_set_hdd_translation(UINT8 ide_pos, UINT16 cyls, UINT8 heads, UINT8 spt)
{
    /* ★Only the foreign (period) BIOS gate — NOT the battery one (g_cmos_restored).  Unlike the drive-type
     * bytes cmos_set_hdd seeds, 0x39 is no Setup choice: on the SeaBIOS axis it is our channel to SeaBIOS
     * («translate this drive so»), and SeaBIOS has no Setup screen that writes it.  The value follows from the
     * drive's own geometry, so the same disk gets the same answer every boot — but a restored byte belongs to
     * whatever disk sat in that position when it was saved.  Measured 2026-11-25: a 7.6 GB passthrough disk put
     * in a Primary Slave that once held a small disk kept that disk's NONE — SeaBIOS «PCHS=15811/16/63
     * translation=none LCHS=1024/16/63», MS-DOS FDISK saw 504 MB.  A period BIOS keeps its own byte. */
    if (g_vli_seeded && ide_pos < 4 && cyls && heads && spt) {           /* §nvram-486: what its auto detection + Y writes */
        const UINT8 g = vli_hdd[ide_pos].geom;
        const UINT16 lz = (UINT16)(cyls - 1);
        if (ide_pos < 2) cmos_ram[0x12] |= ide_pos ? 0x0F : 0xF0;
        cmos_ram[vli_hdd[ide_pos].type] = 46;                              /* «User» */
        cmos_ram[g] = (UINT8)cyls; cmos_ram[g + 1] = (UINT8)(cyls >> 8); cmos_ram[g + 2] = heads;
        cmos_ram[g + 3] = cmos_ram[g + 4] = 0xFF;                          /* precompensation */
        cmos_ram[g + 5] = (UINT8)lz; cmos_ram[g + 6] = (UINT8)(lz >> 8); cmos_ram[g + 7] = spt;
        cmos_ram[vli_hdd[ide_pos].lba_reg] |= vli_hdd[ide_pos].lba_bit;
        cmos_ram[0x3D] |= 0x01;
        vli_sums_write();
        serial_printf("[CMOS] §nvram-486: IDE %d = %d/%d/%d, LBA\n", (INT64)ide_pos, (INT64)cyls, (INT64)heads, (INT64)spt);
        return;
    }
    if (g_cmos_foreign_bios) return;
    if (ide_pos > 7) return;

    UINT8 trans;
    if (!cyls || !heads || !spt)                        trans = 1;  /* LBA   */
    else if (cyls <= 1024 && heads <= 16 && spt <= 63)  trans = 0;  /* NONE  */
    else if ((UINT32)cyls * heads <= 131072)            trans = 2;  /* LARGE */
    else                                                trans = 1;  /* LBA   */

    UINT8 reg   = (UINT8)(0x39 + ide_pos / 4);
    UINT8 shift = (UINT8)(2 * (ide_pos % 4));
    cmos_ram[reg] = (UINT8)((cmos_ram[reg] & ~(0x03u << shift)) | (trans << shift));
    cmos_update_checksum();   /* 0x39 is outside the range, but keep the rule uniform */
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* Single time anchor: save the vCMOS wall time the guest sees at      */
/* save (= host_wall + rtc_offset_secs).  On load, decompose into a    */
/* datetime, run set_seed() (which plants base_* and base_tsc=now), and*/
/* derive new rtc_offset_secs as (saved_wall - host_wall_now).  This   */
/* covers both the guest-facing read path (rtc.base_* + TSC delta) and */
/* the UI/battery path (host_wall + offset) from a single saved value. */
/*                                                                     */
/* Periodic timer handle is reattached via rtc_update_periodic_timer().*/
/* The 1 Hz UIE/AIE handle is left alone (registered once at init,    */
/* always running).                                                    */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    /* The vCMOS wall time (epoch seconds) the guest saw at save.       *
     * Re-anchors both base_* and rtc_offset_secs on load.              */
    INT64  vcmos_wall_secs;

    /* Sub-second PHASE of that same wall clock, 0..999999 μs.          *
     * The second alone is not enough state: an MC146818 does real work *
     * at the second boundary (register update, the 244μs UIP window,   *
     * the update-ended flag), so where inside the second we resume is  *
     * guest-visible.  Kept adjacent to vcmos_wall_secs because both    *
     * ride raw rdtsc and both are skipped by the round-trip check.     */
    UINT32 vcmos_wall_frac_us;

    /* CMOS surface */
    UINT8  cmos_addr;
    UINT8  reserved[3];
    UINT8  rtc_reg[0x0E];
    UINT8  cmos_ram[128];
} cmos_snap_v3_t;

static UINT32 cmos_snap_size_fn(void) { return (UINT32)sizeof(cmos_snap_v3_t); }

static void cmos_snap_save(void *buf)
{
    cmos_snap_v3_t *s = (cmos_snap_v3_t *)buf;

    UINT64 wall_us = host_wall_us_now();
    s->vcmos_wall_secs    = (INT64)(wall_us / 1000000ULL) + rtc_offset_secs;
    s->vcmos_wall_frac_us = (UINT32)(wall_us % 1000000ULL);

    s->cmos_addr = cmos_addr;
    for (int i = 0; i < 3;     i++) s->reserved[i] = 0;
    for (int i = 0; i < 0x0E;  i++) s->rtc_reg[i]  = rtc_reg[i];
    for (int i = 0; i < 128;   i++) s->cmos_ram[i] = cmos_ram[i];
}

static EFI_STATUS cmos_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(cmos_snap_v3_t)) return EFI_COMPROMISED_DATA;
    const cmos_snap_v3_t *s = (const cmos_snap_v3_t *)buf;

    /* Drop existing periodic timer registration before mutating Status A.
     * rtc_update_periodic_timer() at the end re-registers from the new
     * Status A + B PIE state. */
    if (rtc_periodic_handle >= 0) {
        timer_unregister(rtc_periodic_handle);
        rtc_periodic_handle = -1;
    }

    /* Restore CMOS surface first so subsequent helpers see post-load state.*/
    cmos_addr = s->cmos_addr;
    for (int i = 0; i < 0x0E; i++) rtc_reg[i]  = s->rtc_reg[i];
    for (int i = 0; i < 128;  i++) cmos_ram[i] = s->cmos_ram[i];

    /* Re-anchor both time models from the saved guest-facing wall.        *
     *   set_seed() plants rtc.base_* (year/mon/day/h/m/s/dow) and         *
     *   rtc.base_tsc = tsc_now(), so reads at load+0 return saved wall.  *
     *   rtc_offset_secs derives from the same saved value so              *
     *   cmos_get_datetime() (UI/Setup) returns the same wall at load,     *
     *   then advances naturally with host_wall.                           */
    UINT16 yr; UINT8 mo, dy, hh, mm, ss;
    epoch_secs_to_datetime(s->vcmos_wall_secs, &yr, &mo, &dy, &hh, &mm, &ss);
    UINT8 dow     = zeller_dow(yr, mo, dy);
    UINT8 century = (UINT8)(yr / 100);
    UINT8 yy      = (UINT8)(yr % 100);
    set_seed(ss, mm, hh, dow, dy, mo, yy, century);

    /* set_seed() anchors base_tsc at "now", i.e. phase 0 of the second.
     * Wind it back by the saved phase so the guest resumes at the same
     * point inside the second it was saved at — otherwise the second
     * boundary (and the UIP window it opens) moves on every load.       */
    rtc.base_tsc -= (UINT64)s->vcmos_wall_frac_us * tsc_per_us;

    rtc_offset_secs = s->vcmos_wall_secs - (INT64)host_wall_secs_now();
    rtc_own_time = TRUE;

    rtc_update_periodic_timer();
    return EFI_SUCCESS;
}

static snapshot_device_ops_t cmos_snap_ops = {
    .name        = "cmos",
    .magic       = 0x534F4D43U,    /* 'CMOS' */
    .version     = 3,
    .size        = cmos_snap_size_fn,
    .fingerprint = NULL,
    .save        = cmos_snap_save,
    .load        = cmos_snap_load,
    /* vcmos_wall_secs + vcmos_wall_frac_us read raw rdtsc for the UI
     * wall-clock anchor (see host_wall_us_now), bypassing tsc_pause.
     * Two saves a few microseconds apart legitimately differ in these
     * fields; skip both in round-trip diff. */
    .self_check_skip_bytes = sizeof(INT64) + sizeof(UINT32),
};

/* See cmos.h for why this register and how it was found. */
void cmos_set_boot_sequence(UINT8 first)
{
    /* Under a period BIOS this byte is reachable only ONCE THAT BIOS HAS
     * AUTHORED A LAYOUT to patch it into.
     *
     * Seeding it on a virgin NVRAM does not work and it is worth writing down
     * why, because the register itself is right: measured 2026-08-04, a virgin
     * boot lands in "CMOS checksum error - Defaults loaded", and the defaults
     * that follow overwrite everything we put there — the disc never gets
     * tried, so a `priority = 0xE0` install scenario could not boot its CD
     * without hand-driving BIOS Setup on every fresh image.  On the boot AFTER
     * the BIOS has written its own CMOS (battery model, cmos_flush_if_dirty)
     * there is a valid layout, and patching the nibble in leaves the rest of
     * it — including whatever else the upper nibble carries, which that BIOS
     * had at 0x9 while a virgin seed makes it 0x0 — exactly as it wrote it.
     *
     * That is also why `priority` keeps being applied on restored boots here,
     * where the other seeders stand down: it is a DECLARED property of the
     * machine the ini describes, like ram_mb or video_card, and those are
     * re-applied every boot too.  Drive types are not — nothing in the ini
     * says what the BIOS should have auto-detected. */
    if (g_cmos_foreign_bios) {
        if (!machine_get()->cmos_bootseq_3c) {
            serial_printf("[CMOS] boot order: not patched — this ROM's (%a) layout is not "
                          "mapped; set it in its own Setup\n", machine_get()->name);
            return;
        }
        if (!g_cmos_authored) {
            serial_print("[CMOS] period BIOS: boot order deferred to the next "
                         "boot (no BIOS-authored NVRAM yet)\n");
            return;
        }
    } else if (g_cmos_restored) {
        return;   /* SeaBIOS axis: battery semantics, the guest owns it */
    }

    UINT8 nib;
    switch (first) {
    case 0x00: nib = 0; break;   /* floppy first  → A,C       */
    case 0xE0: nib = 3; break;   /* first CD      → CDROM,C,A */
    /* 2nd..4th hard disk → D,A / E,A / F,A.  Values 4..6 come from the ROM's
     * menu order (NDKN0218 main module: A,C · C,A · A,CDROM,C · CDROM,C,A ·
     * D,A · E,A · F,A · C only · LS/ZIP,C), which agrees with the two values
     * the Setup diff measured (1 and 3).  Before these cases 0x81 fell to C,A —
     * and since this runs every boot it also overwrote a D,A chosen by hand in
     * Setup (2026-10-23, install-stock.ini: installer on primary slave). */
    case 0x81: nib = 4; break;
    case 0x82: nib = 5; break;
    case 0x83: nib = 6; break;
    default:   nib = 1; break;   /* first HDD (or an id Award cannot express) → C,A */
    }
    /* The preserved upper nibble is 0xF, and that is measured, not assumed.
     * 86Box's BIOS-authored nvr for this machine (tools/86box/template-vm/nvr/
     * p65up5_cpknd.nvr) carries 0x3C = 0xF1, and the two-run Setup diff that
     * found the byte in the first place moved it 0xF1 -> 0xF3 (tools/86run.sh
     * §boot sequence) — the same 0xF the virgin fill leaves here.  The 0x91
     * seen once on a hand-driven Save & Exit was that operator's feature bits,
     * not the ROM's base. */
    cmos_ram[0x3C] = (UINT8)((cmos_ram[0x3C] & 0xF0) | nib);
    serial_printf("[CMOS] Award boot sequence <- %d (first=%x, CMOS 0x3C=%x)\n",
                  (UINT64)nib, (UINT64)first, (UINT64)cmos_ram[0x3C]);
    cmos_update_checksum();   /* 0x3C is outside the range, but keep the rule uniform */
}

/* See cmos.h.  Range and layout are the AT standard that Award inherited:
 * the sum of 0x10..0x2D, high byte at 0x2E, low byte at 0x2F.  0x3C (boot
 * sequence) sits outside the range, which is why the 86Box two-run nvr diff
 * that found it saw no checksum byte move. */
void cmos_update_checksum(void)
{
    /* Same rule as the seeders: under a period BIOS these bytes are its own,
     * and a checksum we compute over a layout we did not write is meaningless
     * to it.  Writing one would also un-virgin the NVRAM we deliberately left
     * at 0xFF, which is the state that BIOS is built to recover from. */
    if (g_cmos_restored || g_cmos_foreign_bios) return;

    UINT16 sum = 0;
    for (int i = 0x10; i <= 0x2D; i++) sum = (UINT16)(sum + cmos_ram[i]);
    cmos_ram[0x2E] = (UINT8)(sum >> 8);
    cmos_ram[0x2F] = (UINT8)(sum & 0xFF);
    serial_printf("[CMOS] checksum 0x10-0x2D = %x (0x2E/0x2F)\n", (UINT64)sum);
}

/* Flush guest NVRAM writes to /CMOS.BIN if the guest touched it.
 *
 * Called on the paths that end this boot (chipset reset = re-exec, shutdown).
 * Without it the battery model was one-way: we restored a saved image but never
 * saved what the guest wrote, so a period BIOS could store its Setup, reset,
 * and find its own CMOS gone — "CMOS checksum error, defaults loaded" on every
 * single boot, with the boot sequence pinned to the ROM default no matter what
 * the user (or we) put in 0x3C. */
void cmos_flush_if_dirty(void)
{
    if (!g_cmos_dirty) return;
    if (cmos_save_to_disk()) g_cmos_dirty = FALSE;
}
