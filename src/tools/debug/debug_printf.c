/*
 * tools/debug/debug_printf.c — implementation of class-gated debug printf.
 *
 * Output funnels through the serial_* primitives, but the whole call is
 * bracketed by lock_acquire/release (interrupt atomicity) and
 * tsc_pause_begin/end (virtual-time freeze) so emitting a debug line
 * does not perturb guest-visible timing.
 */

#include "tools/debug/debug_printf.h"

#if DEBUG_MODE >= 1

#include "tools/serial.h"
#include "tools/tsc.h"
#include "lock.h"

/* ================================================================== */
/* Per-class enable + name tables                                     */
/* ================================================================== */

UINT8 dbg_class_enabled[DBG_CLS_COUNT] = {
    /* Most classes default OFF — opt-in per-session via
     * `qctl --name <sess> chk-cmd log-class <name> on`.  Classes that
     * fire on every interrupt (PIC EOI, PIT tick) otherwise swamp the
     * serial link and — because every debug_printf wraps in tsc_pause —
     * stretch real-time guest execution noticeably.
     *
     * (I8042 PS/2 traffic used to default ON; turned off — it mixes into
     * and clutters other traces.  Re-enable per-session with
     * `... chk-cmd log-class 042 on` when chasing input.) */
};

static const char *dbg_class_name[DBG_CLS_COUNT] = {
    [DBG_CLS_GENERIC] = "DBG",
    [DBG_CLS_KBD]     = "KBD",
    [DBG_CLS_VGA]     = "VGA",
    [DBG_CLS_DISK]    = "DSK",
    [DBG_CLS_PIT]     = "PIT",
    [DBG_CLS_PCI]     = "PCI",
    [DBG_CLS_USB]     = "USB",
    [DBG_CLS_BIOS]    = "BIO",
    [DBG_CLS_VCPU]    = "CPU",
    [DBG_CLS_PIC]     = "PIC",
    [DBG_CLS_CMOS]    = "CMO",
    [DBG_CLS_DMA]     = "DMA",
    [DBG_CLS_I8042]   = "042",
    [DBG_CLS_SB16]    = "SB ",
    [DBG_CLS_DAC]     = "DAC",
    [DBG_CLS_OPL]     = "OPL",
    [DBG_CLS_VR]      = "VR ",
    [DBG_CLS_GEOM]    = "GEOM",
    [DBG_CLS_IO]      = "IO ",
    [DBG_CLS_PORT]    = "PORT",
    [DBG_CLS_DRM]     = "DRM",
    [DBG_CLS_EVDEV]   = "EVDEV",
    [DBG_CLS_ALSA]    = "ALSA",
    [DBG_CLS_NET]     = "NET",
    [DBG_CLS_IPX]     = "IPX",
    [DBG_CLS_OVL]     = "OVL",
    [DBG_CLS_S3D]     = "S3D",
    [DBG_CLS_RASTER]  = "RASTER",
    [DBG_CLS_RETUNE]  = "RETUNE",
    [DBG_CLS_SCROLL]  = "SCROLL",
    [DBG_CLS_MPU]     = "MPU",
    [DBG_CLS_MPURATE] = "MPURATE",
    [DBG_CLS_KWEDGE]  = "KWEDGE",
    [DBG_CLS_IRQ0]    = "IRQ0",
    [DBG_CLS_PITPHASE] = "PITPHASE",
    [DBG_CLS_KMSG]    = "KMSG",
    [DBG_CLS_MSR]     = "MSR",
    [DBG_CLS_PGFLT]   = "PGFLT",
    [DBG_CLS_KIRQ]    = "KIRQ",
    [DBG_CLS_KDELIV]  = "KDELIV",
};

void debug_class_set(dbg_class_t cls, BOOLEAN on)
{
    if ((unsigned)cls >= DBG_CLS_COUNT) return;
    dbg_class_enabled[cls] = on ? 1 : 0;
}

int debug_class_by_name(const char *name)
{
    if (!name) return -1;
    for (int i = 0; i < DBG_CLS_COUNT; i++) {
        const char *t = dbg_class_name[i];
        if (!t) continue;
        int j = 0; BOOLEAN ok = TRUE;
        for (; name[j] && t[j] && t[j] != ' '; j++) {
            char a = name[j], b = t[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) { ok = FALSE; break; }
        }
        if (ok && name[j] == 0 && (t[j] == 0 || t[j] == ' ')) return i;
    }
    return -1;
}

const char *debug_class_name(int idx)
{
    if ((unsigned)idx >= DBG_CLS_COUNT) return (const char *)0;
    return dbg_class_name[idx];
}

int debug_class_is_on(int idx)
{
    if ((unsigned)idx >= DBG_CLS_COUNT) return 0;
    return dbg_class_enabled[idx] ? 1 : 0;
}

/* ================================================================== */
/* printf body — mirrors serial_printf format set: %s %d %x %c %%     */
/* ================================================================== */

void _debug_printf_impl(dbg_class_t cls, const char *fmt, ...)
{
    /* Both wrappers are essential, not redundant:
     *   lock_acquire — keeps an IRQ from preempting mid-line, so log
     *                  entries from ISR + mainline don't interleave.
     *   tsc_pause_*  — freezes tsc_now() so anything driven by virtual
     *                  time (PIT, RTC, device emulation) does not jump
     *                  forward by the serial-drain duration. */
    lock_t saved;
    lock_acquire(&saved);
    /* The bracket above guards guest DEVICE state and is always off (the
     * per-device locks replaced it) — so on its own it left this line unserialized against the
     * worker threads, and traces from two threads spliced into single records that
     * a port histogram then read as accesses nobody made (serial.h §line-assembly
     * lock, measured 2026-08-13).  The log gets its own always-on lock, held for
     * the whole line so no other writer can land inside it. */
    serial_log_lock();
    tsc_pause_begin();
    /* Everything between here and bulk_end is instrumentation, and goes to the
     * bulk sink when a backend installed one instead of competing with the
     * console for the serial link (serial.h §BULK). */
    serial_bulk_begin();

    serial_putc('[');
    serial_print(dbg_class_name[cls] ? dbg_class_name[cls] : "?");
    serial_print("] ");

    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    serial_vprintf(fmt, ap);
    __builtin_va_end(ap);

    serial_bulk_end();
    tsc_pause_end();
    serial_log_unlock();
    lock_release(&saved);
}

#endif /* DEBUG_MODE >= 1 */
