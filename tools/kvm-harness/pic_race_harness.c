/*
 * tools/kvm-harness/pic_race_harness.c — P2 gate (docs/device/DESIGN-GUEST-TIMER.md
 * §2.1 P2): does the PIC's single leaf lock hold when the IRQ EDGE is raised
 * from a thread that is not the vCPU?
 *
 * P3 moves the timer wheel off the BSP, so `ch0_fire` & friends will set IRR
 * from a dedicated timer thread while the vCPU thread is concurrently granting
 * (IRR->ISR) and EOIing.  `pic_mtx` (docs/device/DESIGN-DEVICE-LOCKING.md, leaf) is
 * supposed to make that safe.  "Supposed to" is not a measurement: the lock
 * covers a path nothing in the product drives at rate yet, and a path nothing
 * drives proves nothing.  This harness drives it.
 *
 * The REAL src/guest/pic/pic.c is linked in — no model, no mock.  Only the
 * things the PIC calls OUT to (serial, debug_printf, snapshot registry, the
 * vCPU kick, the ioport registry) are stubbed.
 *
 *   Test 1 — CONSERVATION (the verdict).  One raiser thread per IRQ line, each
 *            holding AT MOST ONE outstanding edge: spark, then wait until the
 *            consumer has granted that very line before sparking again.  With
 *            no second edge in flight there is no legitimate IRR merge, so the
 *            law is exact: grants[i] == sparks[i] for every line.  A torn
 *            `irr |= bit` (two threads, no lock) drops a bit -> that line's
 *            raiser waits forever -> reported as a STALL naming the line.
 *            Lines span master, slave and therefore the cascade (IR2) recompute.
 *
 *   Test 2 — COALESCE + GUEST PORT TRAFFIC (the shape P3 actually creates).
 *            A "timer" thread hammers pic_spark_irq_coalesce() on IRQ0/IRQ8
 *            (the PIT/RTC path) while a "vCPU" thread grants, EOIs through the
 *            REAL OCW2 port write, and churns the mask through OCW1 — the thing
 *            VPICD does constantly.  No exact law here (coalescing legitimately
 *            drops edges), so the invariants are structural: no IRR/ISR bit ever
 *            appears for a line nobody raises, no vector outside the programmed
 *            bases is ever handed out, and the machine quiesces to ISR == 0.
 *
 * ★NEGATIVE CONTROL.  A green harness only means something if the red case is
 * reachable: neuter pic.c's lock_acquire/lock_release to no-ops, rebuild, and
 * Test 1 must FAIL (stalled lines).  Test table: DESIGN-DEVICE-LOCKING «검증 — PIC 경쟁 하니스».
 *
 * Build & run:  make -f vmm.mk run-pic-race
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>

#include "vm.h"
#include "guest/ioport.h"
#include "guest/pic/pic.h"

/* ================================================================== */
/* Link-only stubs — everything pic.c calls out to                     */
/* ================================================================== */
vcpu_t *vcpu;                       /* only dereferenced under DBG_CLASSES=IRQ0 */
UINT64  tsc_pause_offset, tsc_pause_start, tsc_per_us = 1000;
BOOLEAN tsc_paused;
UINT8   dbg_class_enabled[256];     /* all zero -> debug_printf compiles out */

void serial_print(const char *s) { fputs(s, stdout); }
void serial_printf(const char *f, ...) { va_list ap; va_start(ap, f); vprintf(f, ap); va_end(ap); }
void _debug_printf_impl(int cls, const char *fmt, ...) { (void)cls; (void)fmt; }
void snapshot_register(void *ops) { (void)ops; }
UINT32 vga_debug_vtotal_usec(void) { return 0; }

/* The vCPU kick is a signal in the product; here it only has to be counted —
 * what matters for P2 is that the raise path calls it OUTSIDE the pic lock. */
static volatile UINT64 g_kicks;
void bsp_kick(void) { __atomic_fetch_add(&g_kicks, 1, __ATOMIC_RELAXED); }

/* Minimal ioport registry: capture the PIC's own handlers so the consumer can
 * EOI / mask through the REAL guest path (OCW1/OCW2), not a back door. */
static ioport_read8_fn  g_r8[0x100];
static ioport_write8_fn g_w8[0x100];
void ioport_set_read8 (UINT16 p, ioport_read8_fn  fn) { if (p < 0x100) g_r8[p] = fn; }
void ioport_set_write8(UINT16 p, ioport_write8_fn fn) { if (p < 0x100) g_w8[p] = fn; }
static void out8(UINT16 p, UINT8 v) { if (g_w8[p]) g_w8[p](p, v); }

/* ================================================================== */
/* Shared test state                                                   */
/* ================================================================== */
static UINT64 now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (UINT64)ts.tv_sec * 1000000ULL + (UINT64)ts.tv_nsec / 1000ULL;
}

static volatile UINT64 g_spark[16], g_grant[16];
static volatile int    g_stop_raise, g_stop_consume;
static volatile int    g_stalled[16];
static volatile UINT64 g_bad_vec;      /* vector outside both programmed bases */
static volatile UINT64 g_ghost;        /* IRR/ISR bit for a line nobody raises */

#define RAISE_TIMEOUT_US 1000000ULL    /* a lost edge never comes back */

/* ================================================================== */
/* Test 1 — conservation                                               */
/* ================================================================== */
/* Master 3-7 and slave 10,11: covers a plain master line, the cascade recompute
 * (pic_update_cascade) and the fully-nested block a slave grant puts on the
 * master.  IRQ2 is the cascade slot itself and is never sparked directly. */
static const UINT8 T1_LINES[] = { 3, 4, 5, 6, 7, 10, 11 };
#define T1_N ((int)(sizeof T1_LINES / sizeof T1_LINES[0]))

static void *t1_raiser(void *arg)
{
    UINT8 irq = T1_LINES[(int)(long)arg];
    while (!__atomic_load_n(&g_stop_raise, __ATOMIC_RELAXED)) {
        UINT64 before = __atomic_load_n(&g_grant[irq], __ATOMIC_ACQUIRE);
        pic_spark_irq(irq);
        __atomic_fetch_add(&g_spark[irq], 1, __ATOMIC_RELEASE);
        /* At most one outstanding edge on this line: without a second edge in
         * flight, an IRR merge cannot legitimately swallow one, so the count
         * law below is exact rather than an upper bound. */
        UINT64 t0 = now_us();
        while (__atomic_load_n(&g_grant[irq], __ATOMIC_ACQUIRE) == before) {
            if (now_us() - t0 > RAISE_TIMEOUT_US) {
                __atomic_store_n(&g_stalled[irq], 1, __ATOMIC_RELEASE);
                return NULL;           /* lost edge — the corruption signature */
            }
            sched_yield();
        }
    }
    return NULL;
}

static void *t1_consumer(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&g_stop_consume, __ATOMIC_RELAXED)) {
        int v = pic_get_pending_vector();          /* IRR -> ISR, under the lock */
        if (v < 0) { sched_yield(); continue; }
        int irq = pic_vector_to_irq((UINT8)v);
        if (irq < 0) { __atomic_fetch_add(&g_bad_vec, 1, __ATOMIC_RELAXED); continue; }
        __atomic_fetch_add(&g_grant[irq], 1, __ATOMIC_RELEASE);
        pic_eoi((UINT8)irq);
    }
    return NULL;
}

static int test1(UINT64 run_us)
{
    pthread_t raiser[T1_N], consumer;
    memset((void *)g_spark, 0, sizeof g_spark);
    memset((void *)g_grant, 0, sizeof g_grant);
    memset((void *)g_stalled, 0, sizeof g_stalled);
    g_stop_raise = g_stop_consume = 0;
    g_bad_vec = 0;

    pic_init();
    pic_ioport_init();

    pthread_create(&consumer, NULL, t1_consumer, NULL);
    for (int i = 0; i < T1_N; i++)
        pthread_create(&raiser[i], NULL, t1_raiser, (void *)(long)i);

    UINT64 t0 = now_us();
    while (now_us() - t0 < run_us) {
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    __atomic_store_n(&g_stop_raise, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < T1_N; i++) pthread_join(raiser[i], NULL);

    /* Drain: the consumer keeps granting until every spark is accounted for. */
    UINT64 td = now_us();
    for (;;) {
        int done = 1;
        for (int i = 0; i < T1_N; i++) {
            UINT8 irq = T1_LINES[i];
            if (__atomic_load_n(&g_grant[irq], __ATOMIC_ACQUIRE) !=
                __atomic_load_n(&g_spark[irq], __ATOMIC_ACQUIRE)) done = 0;
        }
        if (done || now_us() - td > RAISE_TIMEOUT_US) break;
        sched_yield();
    }
    __atomic_store_n(&g_stop_consume, 1, __ATOMIC_RELEASE);
    pthread_join(consumer, NULL);

    UINT8 st[6];
    pic_debug_state(st);

    int fail = 0;
    UINT64 tot_s = 0, tot_g = 0;
    printf("  line   sparked    granted   verdict\n");
    for (int i = 0; i < T1_N; i++) {
        UINT8 irq = T1_LINES[i];
        UINT64 s = g_spark[irq], g = g_grant[irq];
        tot_s += s; tot_g += g;
        const char *v = "ok";
        if (g_stalled[irq]) { v = "★STALLED (edge lost)"; fail = 1; }
        else if (s != g)    { v = "★MISMATCH";            fail = 1; }
        else if (s == 0)    { v = "★NEVER RAN";           fail = 1; }
        printf("  IRQ%-2u %9llu  %9llu   %s\n", irq,
               (unsigned long long)s, (unsigned long long)g, v);
    }
    printf("  total %9llu  %9llu   (kicks=%llu)\n",
           (unsigned long long)tot_s, (unsigned long long)tot_g,
           (unsigned long long)g_kicks);
    printf("  quiesced: master irr=%02x isr=%02x imr=%02x  slave irr=%02x isr=%02x imr=%02x\n",
           st[0], st[1], st[2], st[3], st[4], st[5]);
    if (st[0] || st[1] || st[3] || st[4]) {
        printf("  ★residual IRR/ISR after drain\n");
        fail = 1;
    }
    if (g_bad_vec) { printf("  ★%llu vectors outside both bases\n",
                            (unsigned long long)g_bad_vec); fail = 1; }
    return fail;
}

/* ================================================================== */
/* Test 2 — coalescing periodic sources + real guest port traffic      */
/* ================================================================== */
/* IRQ0 = PIT ch0_fire, IRQ8 = RTC periodic: both use the coalescing spark, and
 * both are edges P3 hands to the timer thread. */
static const UINT8 T2_LINES[] = { 0, 8 };
#define T2_N ((int)(sizeof T2_LINES / sizeof T2_LINES[0]))
#define T2_USED_MASTER 0x05u   /* IRQ0 + cascade IR2 (slave IRQ8) */
#define T2_USED_SLAVE  0x01u   /* IRQ8 */

static void *t2_timer(void *arg)
{
    UINT8 irq = T2_LINES[(int)(long)arg];
    while (!__atomic_load_n(&g_stop_raise, __ATOMIC_RELAXED)) {
        pic_spark_irq_coalesce(irq);
        __atomic_fetch_add(&g_spark[irq], 1, __ATOMIC_RELEASE);
        struct timespec ts = { 0, 50 * 1000 };     /* ~20 kHz — well above PIT */
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void *t2_vcpu(void *arg)
{
    (void)arg;
    UINT64 n = 0;
    while (!__atomic_load_n(&g_stop_consume, __ATOMIC_RELAXED)) {
        int v = pic_get_pending_vector();
        if (v >= 0) {
            int irq = pic_vector_to_irq((UINT8)v);
            if (irq < 0) { __atomic_fetch_add(&g_bad_vec, 1, __ATOMIC_RELAXED); continue; }
            __atomic_fetch_add(&g_grant[irq], 1, __ATOMIC_RELEASE);
            /* EOI the way the guest does: non-specific OCW2 through the port. */
            if (irq >= 8) out8(0xA0, 0x20);
            out8(0x20, 0x20);
        }
        /* Structural invariant: only the lines this test raises may ever appear
         * anywhere in IRR/ISR.  A torn read-modify-write shows up here as a bit
         * nobody set. */
        UINT8 st[6];
        pic_debug_state(st);
        if ((st[0] & ~T2_USED_MASTER) || (st[1] & ~T2_USED_MASTER) ||
            (st[3] & ~T2_USED_SLAVE)  || (st[4] & ~T2_USED_SLAVE))
            __atomic_fetch_add(&g_ghost, 1, __ATOMIC_RELAXED);
        /* VPICD masks and unmasks constantly; do the same through OCW1. */
        if ((++n & 0x3FF) == 0) out8(0x21, 0x01);
        else if ((n & 0x3FF) == 0x200) out8(0x21, 0x00);
        if (v < 0) sched_yield();
    }
    return NULL;
}

static int test2(UINT64 run_us)
{
    pthread_t timer[T2_N], vcpu_th;
    memset((void *)g_spark, 0, sizeof g_spark);
    memset((void *)g_grant, 0, sizeof g_grant);
    g_stop_raise = g_stop_consume = 0;
    g_bad_vec = g_ghost = 0;

    pic_init();
    pic_ioport_init();

    pthread_create(&vcpu_th, NULL, t2_vcpu, NULL);
    for (int i = 0; i < T2_N; i++)
        pthread_create(&timer[i], NULL, t2_timer, (void *)(long)i);

    UINT64 t0 = now_us();
    while (now_us() - t0 < run_us) {
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    __atomic_store_n(&g_stop_raise, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < T2_N; i++) pthread_join(timer[i], NULL);

    out8(0x21, 0x00);                       /* leave everything unmasked */
    struct timespec ts = { 0, 50 * 1000 * 1000 };
    nanosleep(&ts, NULL);                   /* let the vCPU drain */
    __atomic_store_n(&g_stop_consume, 1, __ATOMIC_RELEASE);
    pthread_join(vcpu_th, NULL);

    UINT8 st[6];
    pic_debug_state(st);

    int fail = 0;
    for (int i = 0; i < T2_N; i++) {
        UINT8 irq = T2_LINES[i];
        printf("  IRQ%-2u sparked=%llu granted=%llu%s\n", irq,
               (unsigned long long)g_spark[irq], (unsigned long long)g_grant[irq],
               (g_grant[irq] > g_spark[irq]) ? "  ★GRANTS > SPARKS" : "");
        if (g_grant[irq] > g_spark[irq]) fail = 1;
        if (g_grant[irq] == 0)           { printf("  ★IRQ%u never delivered\n", irq); fail = 1; }
    }
    printf("  quiesced: master irr=%02x isr=%02x  slave irr=%02x isr=%02x  ghost=%llu bad_vec=%llu\n",
           st[0], st[1], st[3], st[4],
           (unsigned long long)g_ghost, (unsigned long long)g_bad_vec);
    if (st[1] || st[4]) { printf("  ★ISR not empty after drain\n"); fail = 1; }
    if (g_ghost)   { printf("  ★IRR/ISR bit for an unraised line\n"); fail = 1; }
    if (g_bad_vec) { printf("  ★vector outside both bases\n");        fail = 1; }
    return fail;
}

int main(int argc, char **argv)
{
    UINT64 run_us = 2000000;
    if (argc > 1) run_us = (UINT64)strtoull(argv[1], NULL, 10) * 1000ULL;

    printf("== pic-race: cross-thread IRQ edge vs vCPU grant/EOI (P2 gate) ==\n");
    printf("Test 1 — conservation (one outstanding edge per line, %llu ms)\n",
           (unsigned long long)(run_us / 1000));
    int f1 = test1(run_us);
    printf("Test 1: %s\n\n", f1 ? "★FAIL" : "PASS");

    printf("Test 2 — coalescing periodic sources + OCW1/OCW2 port traffic (%llu ms)\n",
           (unsigned long long)(run_us / 1000));
    int f2 = test2(run_us);
    printf("Test 2: %s\n\n", f2 ? "★FAIL" : "PASS");

    printf("RESULT: %s\n", (f1 || f2) ? "FAIL" : "PASS");
    return (f1 || f2) ? 1 : 0;
}
