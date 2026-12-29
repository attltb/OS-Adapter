#ifndef PIT_H
#define PIT_H

#include <efi.h>

/*
 * Virtual 8254 PIT (Programmable Interval Timer).
 *
 * Emulates 3 timer channels as a guest device:
 *   Channel 0: System timer (IRQ0 via PIC)
 *   Channel 1: DRAM refresh (legacy, read-only toggle)
 *   Channel 2: Speaker / software timing
 *
 * I/O ports 0x40-0x43 are registered with the ioport framework.
 * A periodic APIC timer callback checks channel 0 and raises IRQ0
 * via pic_raise_irq(0) when the count expires.
 */

#include "tools/tsc.h"         /* tsc_per_us — pit_ticks_in */
#include "guest/pit_spec.h"    /* PIT_FREQ */

/* Initialize virtual PIT and register I/O ports + timer callback. */
void pit_dev_init(void);

/* Port 0x61 bit 4 (0x10) — the DRAM-refresh toggle, derived from PIT CH1's
 * OUT pulses.  pcspk.c composes the port byte and asks for this bit; the
 * counter that generates it lives here.  See pit.c's file header for why a
 * flip-per-read fake was not good enough. */
UINT8 pit_ch1_refresh_bit(void);

/* §mode3-read — what a mode 3 (square wave) counter READS `p` CLKs into a
 * `period`-CLK cycle (decrements by two, reloads every half).  CH0 (here) and
 * CH2 (pcspk.c) share it. */
UINT16 pit_mode3_count(UINT32 period, UINT32 p);

/* §pit-tsc — PIT CLKs in a guest-time span (TSC-tick units), at TSC precision.
 * The ONE conversion for every channel: an earlier µs truncation counted any
 * span under 1 µs as zero CLKs (2026-11-19, Volfied's OPL wait in max mode). */
static inline UINT64 pit_ticks_in(UINT64 span_tsc)
{
    if (!tsc_per_us) return 0;
    return (UINT64)(((unsigned __int128)span_tsc * PIT_FREQ) / ((UINT64)tsc_per_us * 1000000ULL));
}

#endif /* PIT_H */
