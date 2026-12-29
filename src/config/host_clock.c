/*
 * host_clock.c — the appliance's time (host_clock.h).
 */

#include "config/host_clock.h"
#include "config/host_cfg.h"
#include "config/pref_cfg.h"
#include "tools/serial.h"

#ifndef __linux__
void    host_clock_start(void) { }
BOOLEAN host_clock_arrived(INT64 *delta) { (void)delta; return FALSE; }
#else
#include <errno.h>
#include <fcntl.h>
#include <linux/rtc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static BOOLEAN g_wait;      /* internet time may still come */

static INT64 ms_now(clockid_t c) { struct timespec t; clock_gettime(c, &t); return (INT64)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

/* The Linux clock to `utc_ms`; returns how far it moved (ms).  clock_settime leaves the kernel's clock
 * «unsynchronized», so the kernel never copies it into the chip (CONFIG_RTC_SYSTOHC). */
static INT64 set_clock(INT64 utc_ms)
{
    INT64 d = utc_ms - ms_now(CLOCK_REALTIME);
    if (d > -1000 && d < 1000) return 0;
    struct timespec t = { (time_t)(utc_ms / 1000), (long)(utc_ms % 1000) * 1000000L };
    if (clock_settime(CLOCK_REALTIME, &t) != 0) { serial_printf("[clock] ★cannot set the clock: %s\n", strerror(errno)); return 0; }
    return d;
}

/* osa-install clock-net's answer: «<UTC - CLOCK_BOOTTIME, ms> <utc|local|?>» → the time now.  What the chip was found
 * to hold is kept in this computer's settings, for a start without a network. */
static BOOLEAN net_time(INT64 *utc_ms)
{
    long long v;
    char chip[8];
    FILE *f = fopen(getenv("OSA_CLOCK"), "r");
    if (!f) return FALSE;
    int n = fscanf(f, "%lld %7s", &v, chip);
    fclose(f);
    if (n != 2) return FALSE;
    *utc_ms = v + ms_now(CLOCK_BOOTTIME);
    host_chip_t c = !strcmp(chip, "utc") ? HOST_CHIP_UTC : !strcmp(chip, "local") ? HOST_CHIP_LOCAL : HOST_CHIP_AUTO;
    if (c != HOST_CHIP_AUTO && host_cfg_get()->chip_seen != c) {
        host_cfg_t h = *host_cfg_get();
        h.chip_seen = c;
        (void)host_cfg_save(&h);
    }
    return TRUE;
}

/* The chip's digits (the Linux clock may have been set by an earlier start, so not from there). */
static BOOLEAN chip_read(struct tm *t)
{
    int fd = open("/dev/rtc0", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return FALSE;
    struct rtc_time r;
    int ok = ioctl(fd, RTC_RD_TIME, &r) == 0;
    close(fd);
    if (!ok) return FALSE;
    *t = (struct tm){ .tm_sec = r.tm_sec, .tm_min = r.tm_min, .tm_hour = r.tm_hour,
                      .tm_mday = r.tm_mday, .tm_mon = r.tm_mon, .tm_year = r.tm_year, .tm_isdst = -1 };
    return TRUE;
}

void host_clock_start(void)
{
    g_wait = FALSE;
    if (!getenv("OSA_CLOCK")) return;
    const pref_cfg_t *p = pref_cfg_get();
    if (!p->timezone[0]) { serial_printf("[clock] no time zone chosen: the computer's clock as it is\n"); return; }
    setenv("TZ", p->timezone, 1);
    tzset();
    INT64 utc;
    struct tm t;
    const char *from = "internet time";
    if (!p->net_time || !net_time(&utc)) {
        g_wait = p->net_time;
        if (!chip_read(&t)) { serial_printf("[clock] no clock chip\n"); return; }
        const host_cfg_t *h = host_cfg_get();
        host_chip_t c = h->chip != HOST_CHIP_AUTO ? h->chip : h->chip_seen;
        utc = (INT64)(c == HOST_CHIP_UTC ? timegm(&t) : mktime(&t)) * 1000;
        from = c == HOST_CHIP_UTC ? "the chip, UTC" : c == HOST_CHIP_LOCAL ? "the chip, local time" : "the chip, not known - taken as local time";
    }
    INT64 d = set_clock(utc);
    time_t now = time(NULL);
    localtime_r(&now, &t);
    char s[32];
    strftime(s, sizeof s, "%Y-%m-%d %H:%M:%S", &t);
    serial_printf("[clock] %s %s (%s; moved %lld s)\n", s, p->timezone, from, (long long)(d / 1000));
}

BOOLEAN host_clock_arrived(INT64 *delta)
{
    INT64 utc;
    if (!g_wait || !net_time(&utc)) return FALSE;
    g_wait = FALSE;
    INT64 d = set_clock(utc);
    *delta = (d + (d < 0 ? -500 : 500)) / 1000;
    serial_printf("[clock] internet time: moved %lld s\n", (long long)*delta);
    return *delta != 0;
}
#endif
