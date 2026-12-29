#ifndef GTIME_H
#define GTIME_H
/*
 * G — the one source of guest-visible time (docs/cpu/DESIGN-PACER.md §4.1 · §9).
 *
 * Everything the guest can observe as time — PIT/PC-speaker/OPL counters and flags,
 * the RTC's advance, the ACPI PM timer, raster position, i8042 wire timing, guest
 * timer deadlines — reads it HERE and nowhere else.  Units: TSC ticks (tsc_per_us
 * per µs), pause-aware, so every existing conversion keeps working.
 *
 * Today G is tsc_now() (host TSC − checkpoint pauses).  Option 2's step 2 changes
 * the SOURCE for the paced JIT to the executed model cycles — that change lands in
 * this one function, which is the reason it exists.  A device that reads tsc_now()
 * directly for guest-visible state is a second copy of G and breaks I1 the moment
 * the source changes: tools/gtime-audit.py fails on it.
 *
 * Instrumentation, logs and host-side work (audio output pacing, host wall clock)
 * keep tsc_now()/tsc_rdtsc() — they measure the host, not the guest.
 */
#include "tools/tsc.h"

/* §9 step 2 — `JIT_PACE=4`: while the paced JIT owns the vCPU, G is the ledger (executed model
 * cycles → TSC-tick units, DESIGN-PACER §9.2).  The vCPU thread reads it live (mid-block — the
 * ledger in memory); every other thread reads the value the vCPU last published at a pace point.
 * Off (every other knob value / engine): G = tsc_now() as before (I4). */
extern volatile int g_gtime_cyc;
UINT64 gtime_cyc_now(void);   /* jit/jit_plan_run.inc */

/* §turbo (DESIGN-PACER §10) — the guest (CPU and devices) runs free of the wall clock; host-domain
 * timers (mixer, presenter) stay on it.  Set only by the vCPU at a pace point. */
extern volatile int g_turbo;
UINT64 gtime_wall_lead(void);  /* how far past tsc_now() the pacer's wall clock sits after a turbo */

/* §audio-lag-debt — how far G may trail the wall clock (the JIT_PACE=4 debt cap, us; 0 while G = W).
 * Every audio source that renders G-stamped input on a wall-clock consumer (a cursor some ms behind G,
 * SB16's DMA cushion) adds this to its lag, so a G that falls behind by up to the cap never leaves the
 * consumer past what the guest has produced.  Set once by the vCPU when G switches to the ledger. */
extern volatile UINT32 g_gtime_lag_us;
static inline UINT64 gtime_lag_tsc(UINT32 base_us)
{
    return (UINT64)(base_us + __atomic_load_n(&g_gtime_lag_us, __ATOMIC_RELAXED)) * tsc_per_us;
}

/* Fast Forward on the HV engine (and any run whose G is not the JIT ledger) —
 * docs/host/DESIGN-SETUP-LAYOUT.md §3.6.  G = base + n·(tsc_now − t0): n = 1 is
 * plain time (base − t0 = how far G is ahead of tsc_now after an earlier fast
 * forward), n = 2/4/8 runs the guest's clocks n times the wall.  The set is
 * swapped as a whole (gtime_ff_set) so a reader never mixes two of them. */
typedef struct { UINT64 base, t0; UINT64 n; } gtime_ff_t;
extern const gtime_ff_t *volatile g_gtime_ff;
int    gtime_ff_set(UINT32 n);       /* tools/timer.c — 1 off · 2/4/8 · returns n */
UINT32 gtime_ff_rate(void);          /* the n in effect */
/* §gt-leave — the paced JIT hands the vCPU to another engine: G stops being the ledger and
 * continues from g on the clock (×1).  vCPU thread only (jit_plan_run.inc gt_leave). */
void   gtime_clock_resume(UINT64 g);

static inline UINT64 guest_now(void)
{
    if (__builtin_expect(g_gtime_cyc, 0)) return gtime_cyc_now();
    const gtime_ff_t *f = __atomic_load_n(&g_gtime_ff, __ATOMIC_ACQUIRE);
    return f->base + (tsc_now() - f->t0) * f->n;
}

/* A guest-clock span → the host wait it takes (÷ n while fast-forwarding). */
static inline UINT64 gtime_to_host_delta(UINT64 d)
{
    UINT64 n = __atomic_load_n(&g_gtime_ff, __ATOMIC_ACQUIRE)->n;
    return n > 1 ? (d + n - 1) / n : d;
}

#endif
