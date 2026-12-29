#ifndef TSC_H
#define TSC_H

#include <efi.h>

/*
 * TSC-based microsecond timer.
 *
 * Provides wall-clock timing independent of any emulated device.
 * Usable throughout the run (no UEFI dependencies).
 *
 * Requires tsc_calibrate() to set frequency before time-conversion use
 * (rdtsc itself works without calibration).
 */

/* Set tsc_per_us to a coarse default before precise calibration runs.
 * Call early so any subsequent code can use tsc_now() / tsc_wait_us()
 * with imprecise but functional
 * timing.  Refined later by tsc_calibrate.  Imprecision is ~0.5×~2× —
 * affects timeout windows but not correctness; the deadline is an
 * absolute TSC value, so a later tsc_calibrate refines future deadlines
 * without invalidating any currently-pending one. */
void tsc_set_default(void);

/* Read raw hardware TSC.  Use for busy-waits and calibration only. */
static inline UINT64 tsc_rdtsc(void)
{
    UINT32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((UINT64)hi << 32) | lo;
}

/* TSC ticks per microsecond (set by tsc_calibrate). */
extern UINT64 tsc_per_us;

/* Accumulated TSC ticks spent in checkpoint pauses.
 * Subtracted by tsc_now() so paused time is invisible to callers. */
extern UINT64 tsc_pause_offset;

/* Pause tracking — consulted by tsc_now() to freeze virtual time mid-pause.
 * Updated only by tsc_pause_begin/end; callers should not touch these. */
extern BOOLEAN tsc_paused;
extern UINT64  tsc_pause_start;

/* Virtual TSC: raw TSC minus accumulated pause time, frozen during pause.
 *
 * During a pause (tsc_paused==TRUE), returns the snapshot taken at
 * pause_begin, so virtual time is stationary from the moment the
 * pause begins to the moment it ends.  Outside a pause, returns the
 * live TSC minus accumulated pause offset.
 *
 * Use this for all time-tracking (timers, device emulation, etc.). */
static inline UINT64 tsc_now(void)
{
    if (tsc_paused)
        return tsc_pause_start - tsc_pause_offset;
    return tsc_rdtsc() - tsc_pause_offset;
}

/* Call at pause start/end to accumulate pause duration. */
void tsc_pause_begin(void);
void tsc_pause_end(void);

/* Convert a TSC delta to microseconds. */
static inline UINT64 tsc_to_us(UINT64 delta)
{
    if (tsc_per_us == 0) return 0;
    return delta / tsc_per_us;
}

/* Busy-wait for the specified number of microseconds. */
static inline void tsc_wait_us(UINT64 us)
{
    UINT64 target = tsc_rdtsc() + us * tsc_per_us;
    while (tsc_rdtsc() < target)
        ;
}

/* Milliseconds since KERNEL boot (/proc/uptime), and the same value relative to
 * this VMM process's first reading.
 *
 * Deliberately kernel-relative rather than process-relative: appliance-init
 * stamps its marks on this axis too, so kernel -> init -> VMM -> display reads
 * as ONE timeline in the exported Host Log.  Both are needed — the absolute
 * value shares that axis, the delta answers "how long did the VMM take", and
 * reading only the absolute one is a trap: it also counts every previous VMM
 * lifetime, and host_reset re-execs the VMM.  Returns -1 if unreadable.
 *
 * host_boot_stamp_start() latches the process origin; call it once, first thing
 * in main, so the delta is measured from VMM entry and not from whatever
 * happened to read the clock first. */
UINT64 host_uptime_ms(void);
UINT64 host_vmm_elapsed_ms(void);
void   host_boot_stamp_start(void);

/* Log "<label>: t=<kernel ms> (vmm+<ms>)" to the serial ring.  Boot-path
 * instrumentation; cheap enough to leave in (one /proc read per call). */
void   host_boot_stamp(const char *label);

#endif /* TSC_H */
