/*
 * tsc.c — TSC default rate + pause-aware virtual clock.
 *
 * tsc_set_default() picks a coarse rate so early boot can use tsc_now()
 * / tsc_wait_us() before precise calibration runs.  Precise calibration
 * is orchestrated externally (host.c::clock_calibrate) which writes the
 * refined value into tsc_per_us directly.
 *
 * tsc_pause_begin/end track accumulated pause time so tsc_now() returns
 * a virtual TSC that freezes during checkpoint pauses.
 */

#include "tools/hist.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "lock.h"

UINT64  tsc_per_us;
UINT64  tsc_pause_offset;
UINT64  tsc_pause_start;
BOOLEAN tsc_paused;

/* Reentrancy refcount.  tsc_pause_begin / tsc_pause_end can nest —
 * Setup UI holds a pause across the whole session, but debug_printf
 * (which itself wraps in tsc_pause_begin/end) fires from inside that
 * window.  Without refcount, the inner end would clear the outer's
 * pause flag, leaking real wall time into tsc_now() and waking guest-
 * clock timers (vga_render, PIT) that the UI thinks it has frozen. */
static UINT32 tsc_pause_depth;

/* Coarse default used before precise calibration runs.  3000 ticks/us
 * ≈ 3 GHz, middle of the likely range for any x86 machine we'd run on.
 * Everything downstream uses tsc_per_us as a scale factor for delta
 * math, so any positive value keeps the system functional — timing
 * accuracy is off by the ratio of real to assumed frequency. */
#define TSC_PER_US_DEFAULT    3000ULL

void tsc_set_default(void)
{
    tsc_per_us = TSC_PER_US_DEFAULT;
    serial_print("[TSC] Default rate: ");
    serial_print_dec(tsc_per_us);
    serial_print(" ticks/us (precise calibration deferred)\n");
}

/* ================================================================== */
/* Pause tracking                                                      */
/* ================================================================== */

void tsc_pause_begin(void)
{
    lock_t saved;
    lock_acquire(&saved);
    if (tsc_pause_depth == 0) {
        /* Outer pause — snapshot the rdtsc value all readers will
         * collapse to.  Inner nested begins are no-ops; their matching
         * end just decrements the refcount. */
        tsc_pause_start = tsc_rdtsc();
        __asm__ volatile("" ::: "memory");
        tsc_paused = TRUE;
    }
    tsc_pause_depth++;
    lock_release(&saved);
}

void tsc_pause_end(void)
{
    lock_t saved;
    lock_acquire(&saved);
    if (tsc_pause_depth == 0) {
        /* Unbalanced end — caller mismatch.  Silently no-op rather
         * than underflow into a giant refcount that locks out future
         * unpause.  Could log here once we have a debug channel that
         * doesn't itself wrap in tsc_pause. */
        lock_release(&saved);
        return;
    }
    tsc_pause_depth--;
    if (tsc_pause_depth == 0) {
        /* Outermost end — accumulate elapsed wall time into offset and
         * clear the flag so tsc_now() resumes following rdtsc. */
        tsc_paused = FALSE;
        __asm__ volatile("" ::: "memory");
        const UINT64 held = tsc_rdtsc() - tsc_pause_start;
        tsc_pause_offset += held;
        if (tsc_per_us && held > 20000u * tsc_per_us) hist_ev(HIST_STATE, HIST_ST_PAUSE, 0, (UINT32)(tsc_to_us(held) / 1000u), 0);
    }
    lock_release(&saved);
}

/* ---- Boot-path timing stamps (see tsc.h) --------------------------------- */
#ifndef EFI_BUILD_NO_POSIX
#include <fcntl.h>
#include <unistd.h>
#include "tools/serial.h"

#ifdef _WIN32
/* Windows has no /proc/uptime — every [boot-t] line read t=-1 there (12-01).  GetTickCount64 = ms since the host
 * booted, the same meaning (its ~15.6 ms steps are fine for these stamps). */
UINT64 host_uptime_ms(void)
{
    extern unsigned long long __stdcall GetTickCount64(void);
    return (UINT64)GetTickCount64();
}
#else
UINT64 host_uptime_ms(void)
{
    int fd = open("/proc/uptime", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return (UINT64)-1;
    char b[64];
    long n = (long)read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return (UINT64)-1;
    b[n] = 0;
    UINT64 sec = 0, cs = 0;
    int i = 0;
    for (; b[i] >= '0' && b[i] <= '9'; i++) sec = sec * 10 + (UINT64)(b[i] - '0');
    if (b[i] == '.') {                       /* two fractional digits = centiseconds */
        i++;
        for (int k = 0; k < 2; k++, i++)
            cs = cs * 10 + (UINT64)((b[i] >= '0' && b[i] <= '9') ? b[i] - '0' : 0);
    }
    return sec * 1000 + cs * 10;
}
#endif

static UINT64 g_vmm_origin_ms = (UINT64)-1;

void host_boot_stamp_start(void) { g_vmm_origin_ms = host_uptime_ms(); }

UINT64 host_vmm_elapsed_ms(void)
{
    UINT64 now = host_uptime_ms();
    if (now == (UINT64)-1) return (UINT64)-1;
    if (g_vmm_origin_ms == (UINT64)-1) g_vmm_origin_ms = now;
    return now - g_vmm_origin_ms;
}

void host_boot_stamp(const char *label)
{
    serial_printf("[boot-t] %a: t=%d ms (vmm+%d ms)\n",
                  label ? label : "?",
                  (UINT64)host_uptime_ms(), (UINT64)host_vmm_elapsed_ms());
}
#endif
