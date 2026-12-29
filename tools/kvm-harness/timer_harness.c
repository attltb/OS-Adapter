/*
 * tools/kvm-harness/timer_harness.c — phase-4 timer layer increment (1a):
 * the virtual-time timer wheel (tools/timer.c) driven by a Linux timerfd
 * (src/timer_timerfd.c) instead of the LAPIC (DESIGN-LINUX-KVM-PIVOT §2.4).
 *
 * Proves the layer in isolation, like kvm-pio / kvm-hostdisk:
 *   Test 1 — a GUEST-clock and a HOST-clock periodic timer both fire at their
 *            cadence, driven by the timerfd through the host_event poll loop.
 *   Test 2 — under tsc_pause_begin(), the GUEST-clock timer FREEZES while the
 *            HOST-clock timer keeps ticking (the guest-virtual vs real TSC
 *            split that guest pause depends on); tsc_pause_end() resumes it.
 *
 * Build & run:  make -C the VMM build (vmm.mk) run-timer
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#include "tools/timer.h"
#include "tools/tsc.h"
#include "host/event.h"

/* timer.c / tsc.c serial diagnostics -> stdout. */
void serial_print(const char *s) { fputs(s, stdout); }
void serial_printf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); }
void serial_print_dec(UINT64 v) { printf("%llu", (unsigned long long)v); }
void serial_print_hex(UINT64 v) { printf("%llx", (unsigned long long)v); }

/* The guest-device serialization lock lives in kvm.c, which this harness does
 * not link — tsc.c's lock shim only takes/releases it, and OFF is the app's own
 * default (the global lock is always off).  Without these the link has been failing;
 * unrelated to what the harness tests. */
int kvm_lock_enabled = 0;
pthread_mutex_t kvm_guest_lock = PTHREAD_MUTEX_INITIALIZER;

static volatile UINT64 g_short_fires;
static void short_cb(void *a) { (void)a; g_short_fires++; }

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int g_fail;
#define CHECK(cond, msg) do { \
    if (cond) printf("  [PASS] %s\n", msg); \
    else    { printf("  [FAIL] %s\n", msg); g_fail = 1; } \
} while (0)

static volatile UINT64 g_guest_ticks, g_host_ticks;
static void guest_cb(void *a) { (void)a; g_guest_ticks++; }
static void host_cb (void *a) { (void)a; g_host_ticks++; }

/* Test 3: a heavy AP-eligible callback must run on a worker thread, NOT block
 * the wheel/BSP timers on the main thread. */
static pthread_t       g_main_tid;
static volatile UINT64 g_bsp_ticks, g_slow_runs, g_bsp_during_slow;
static volatile int    g_slow_off_main;
static void bsp_fast_cb(void *a) { (void)a; g_bsp_ticks++; }
static void slow_cb(void *a)
{
    (void)a;
    if (!pthread_equal(pthread_self(), g_main_tid)) g_slow_off_main = 1;
    /* The wheel (and its inline BSP timer) runs on the main thread.  If this
     * heavy callback is OFF that thread, the BSP timer keeps ticking during our
     * 40 ms — record how much it advanced.  Inline would advance 0 (the wheel
     * IS this call); off-thread advances several.  This tests the concurrency
     * invariant directly, robust to overall cadence jitter. */
    UINT64 b0 = g_bsp_ticks;
    usleep(40000);            /* 40 ms of "heavy" work */
    UINT64 adv = g_bsp_ticks - b0;
    if (adv > g_bsp_during_slow) g_bsp_during_slow = adv;
    g_slow_runs++;
}

/* Calibrate tsc_per_us against CLOCK_MONOTONIC (same as vmm_main). */
static void calibrate_tsc(void)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    UINT64 t0 = tsc_rdtsc(), ns;
    do {
        clock_gettime(CLOCK_MONOTONIC, &b);
        ns = (UINT64)(b.tv_sec - a.tv_sec) * 1000000000ULL + (UINT64)(b.tv_nsec - a.tv_nsec);
    } while (ns < 10000000ULL);
    tsc_per_us = (tsc_rdtsc() - t0) * 1000ULL / ns;
    if (!tsc_per_us) tsc_per_us = 1;
}

/* Pump the timer wheel for ~ms milliseconds of real time by servicing the
 * host_event poll set (the timerfd wakes it at the wheel's min deadline). */
static void pump(int ms)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (;;) {
        host_wait_for_event();
        clock_gettime(CLOCK_MONOTONIC, &b);
        UINT64 el = (UINT64)(b.tv_sec - a.tv_sec) * 1000ULL
                  + (UINT64)(b.tv_nsec - a.tv_nsec) / 1000000ULL;
        if (el >= (UINT64)ms) break;
    }
}

int main(void)
{
    g_main_tid = pthread_self();
    calibrate_tsc();
    timer_init();
    timer_register     (guest_cb, NULL, 10000);   /* GUEST clock, 10 ms */
    timer_register_host(host_cb,  NULL, 10000);    /* HOST  clock, 10 ms */

    /* Warm up past the first wheel fire: timer_init arms POLL_INTERVAL (100 ms)
     * and registration does not re-arm, so the first fire catches up the missed
     * intervals at once — and the worker dispatch COALESCES that backlog into a
     * single run (correct frame-drop semantics).  Measure steady state, where
     * each 10 ms dispatch finds the worker idle and runs once. */
    pump(150);
    g_guest_ticks = g_host_ticks = 0;

    /* Assertions are relational, not exact counts — wall-clock cadence jitters
     * on a loaded host, but the invariants (both clocks advance; pause freezes
     * GUEST while HOST keeps ticking; GUEST resumes) hold regardless. */
    printf("Test 1: both clocks tick (timerfd-driven wheel, ~200ms)\n");
    pump(200);
    printf("  guest=%llu host=%llu (expect ~20 each)\n",
           (unsigned long long)g_guest_ticks, (unsigned long long)g_host_ticks);
    CHECK(g_guest_ticks >= 5, "GUEST-clock timer fires");
    CHECK(g_host_ticks  >= 5, "HOST-clock timer fires");
    CHECK(g_guest_ticks * 2 >= g_host_ticks && g_host_ticks * 2 >= g_guest_ticks,
          "both clocks track the same wheel cadence");

    printf("Test 2: pause freezes GUEST clock, HOST keeps ticking (~150ms)\n");
    UINT64 g0 = g_guest_ticks, h0 = g_host_ticks;
    tsc_pause_begin();
    pump(150);
    UINT64 g_dp = g_guest_ticks - g0, h_dp = g_host_ticks - h0;
    printf("  during pause: guest+=%llu host+=%llu\n",
           (unsigned long long)g_dp, (unsigned long long)h_dp);
    CHECK(g_dp <= 1, "GUEST-clock frozen during pause (<=1 catch-up)");
    CHECK(h_dp >= 3, "HOST-clock keeps ticking during pause");
    CHECK(h_dp > g_dp + 2, "HOST advances while GUEST is frozen (the pause invariant)");

    UINT64 g1 = g_guest_ticks;
    tsc_pause_end();
    pump(150);
    printf("  after resume: guest+=%llu\n", (unsigned long long)(g_guest_ticks - g1));
    CHECK(g_guest_ticks - g1 >= 3, "GUEST-clock resumes after unpause");

    printf("Test 3: heavy AP-eligible callback runs on a worker, not the wheel (~600ms)\n");
    timer_register_bsp(bsp_fast_cb, NULL, 10000);   /* BSP-only: inline on wheel, 10 ms */
    timer_register    (slow_cb,     NULL, 80000);   /* AP-eligible: 40 ms work, 80 ms period */
    pump(600);
    printf("  slow_runs=%llu off-main=%d  bsp advanced %llu during a 40ms heavy run\n",
           (unsigned long long)g_slow_runs, g_slow_off_main,
           (unsigned long long)g_bsp_during_slow);
    CHECK(g_slow_runs >= 2, "heavy callback ran multiple times");
    CHECK(g_slow_off_main == 1, "heavy callback ran on a worker thread (not the wheel thread)");
    CHECK(g_bsp_during_slow >= 2, "wheel/BSP timer keeps ticking DURING the heavy callback (not blocked)");

    /* Test 4: a deadline registered BETWEEN ticks must pull the host wake
     * forward — the wheel used to re-arm only from timer_tick, so a short
     * one-shot waited for whatever was already armed.  That is fatal for the
     * thing one-shots exist for: the period Award BIOS arms PIT ch0 mode 0 with
     * count 8 (~7 us) and SPINS on IRQ0 (POST 0x18); a late IRQ halts POST at
     * `cli; jmp $`.  Measured before the fix, with a 14.285 ms entry owning the
     * wheel: 2.4-61 ms.  After: 20-30 us, ~1 ms under heavy host load — so the
     * gate is the MEDIAN of five, well clear of both. */
    printf("Test 4: a short deadline registered between ticks pulls the wake in (~50ms)\n");
    {
        double lat[5];
        for (int t = 0; t < 5; t++) {
            double s0 = now_ms(); while (now_ms() - s0 < 2.0 + t) host_poll_events();
            UINT64 before = g_short_fires;
            double arm = now_ms();
            int h = timer_register(short_cb, NULL, 7);      /* PIT ch0 mode 0 shape */
            while (g_short_fires == before && now_ms() - arm < 200.0) host_poll_events();
            lat[t] = now_ms() - arm;
            timer_unregister(h);
        }
        for (int i = 0; i < 4; i++)            /* tiny insertion sort → median */
            for (int j = i + 1; j < 5; j++)
                if (lat[j] < lat[i]) { double x = lat[i]; lat[i] = lat[j]; lat[j] = x; }
        printf("  7us entry fired after %.3f / %.3f / %.3f / %.3f / %.3f ms\n",
               lat[0], lat[1], lat[2], lat[3], lat[4]);
        CHECK(lat[2] < 2.0, "short deadline is served in ~its own period, not the armed one");
    }

    printf("\nRESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
