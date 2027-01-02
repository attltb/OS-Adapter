/* hist.c — see hist.h */
#include "tools/hist.h"
#include "tools/tsc.h"
#include <stdio.h>
#include <string.h>

#define HIST_N 512u
typedef struct { UINT64 t, last; UINT32 a, b, c, d, n; } rec_t;
typedef struct { rec_t r[HIST_N]; volatile UINT32 n; UINT64 times; UINT32 dropped; volatile char lock; } ring_t;
static ring_t g_r[HIST_KINDS];
static UINT64 g_t0;
static const char *const g_name[HIST_KINDS] = { "video", "sound", "timer", "disk", "late", "state", "fault" };
static const char *const g_what[HIST_KINDS] = {
    "the size of the guest's picture changed", "the host's sound ran dry, or the guest started another kind of sound",
    "the guest changed its timer's rate", "a disk or CD request was slow or failed", "the host let OS Adapter run late",
    "pauses, snapshots, discs, speed", "the guest's program failed (seen by the JIT engine only)" };

void   hist_start(void) { g_t0 = tsc_now(); }
UINT64 hist_us(void)    { const UINT64 t = tsc_now(); return g_t0 && t > g_t0 ? tsc_to_us(t - g_t0) : 0; }

void hist_ev(hist_kind_t k, UINT32 a, UINT32 b, UINT32 c, UINT32 d)
{
    ring_t *q = &g_r[k];
    if (__atomic_test_and_set(&q->lock, __ATOMIC_ACQUIRE)) { __atomic_add_fetch(&q->dropped, 1u, __ATOMIC_RELAXED); return; }
    const UINT64 t = hist_us();
    rec_t *r = q->n ? &q->r[(q->n - 1u) % HIST_N] : NULL;
    q->times++;
    if (r && r->a == a && r->b == b && t - r->last < 2000000u) {
        r->n++; r->last = t; r->d = d; if (c > r->c) r->c = c;
    } else {
        r = &q->r[q->n % HIST_N];
        r->t = r->last = t; r->a = a; r->b = b; r->c = c; r->d = d; r->n = 1;
        __atomic_store_n(&q->n, q->n + 1u, __ATOMIC_RELEASE);
    }
    __atomic_clear(&q->lock, __ATOMIC_RELEASE);
}

void hist_timer_rate(UINT64 hz)
{
    static UINT64 was;
    const UINT64 df = hz > was ? hz - was : was - hz;
    if (!hz || df * 50u <= was) return;            /* within 2 % */
    was = hz;
    hist_ev(HIST_TIMER, (UINT32)hz, 0, 0, 0);
}

static void line(int k, const rec_t *r, char *o, size_t cap)
{
    char w[160] = "";
    switch (k) {
    case HIST_VIDEO: snprintf(w, sizeof w, "%u x %u", r->a, r->b); break;
    case HIST_SOUND:
        if (!r->a) snprintf(w, sizeof w, "the host's sound ran dry");
        else snprintf(w, sizeof w, "Sound Blaster: %s %u Hz, %u-bit %s", r->b >> 27 & 1u ? "records" : "plays", r->b & 0xFFFFFu, r->b >> 20 & 63u, r->b >> 26 & 1u ? "stereo" : "mono");
        break;
    case HIST_TIMER: snprintf(w, sizeof w, "IRQ0 %u per second", r->a); break;
    case HIST_DISK: {
        char d[12]; if (r->a & 0x100u) snprintf(d, sizeof d, "CD"); else snprintf(d, sizeof d, "drive %02X", r->a & 0xFFu);
        snprintf(w, sizeof w, "%s: %s of %u at %u %s %u ms", d, r->a >> 12 & 1u ? "write" : "read", r->d, r->b, r->a >> 13 & 1u ? "FAILED after" : "took", r->c);
        break; }
    case HIST_LATE: snprintf(w, sizeof w, "%s ran up to %u ms late", r->a ? "the virtual CPU" : "the timer thread", r->c); break;
    case HIST_STATE:
        switch (r->a) {
        case HIST_ST_PAUSE:  snprintf(w, sizeof w, "was paused %u.%03u s", r->c / 1000u, r->c % 1000u); break;
        case HIST_ST_SAVE:   snprintf(w, sizeof w, "snapshot saved (%u MB, %u ms)", r->b >> 10, r->c); break;
        case HIST_ST_LOAD:   snprintf(w, sizeof w, "snapshot loaded"); break;
        case HIST_ST_FLOPPY: case HIST_ST_CD:
            snprintf(w, sizeof w, "%s %u: disc %s", r->a == HIST_ST_CD ? "CD" : "floppy", r->b >> 1, r->b & 1u ? "in" : "out"); break;
        case HIST_ST_SPEED:  snprintf(w, sizeof w, "CPU speed %u MHz", r->b); break;
        case HIST_ST_FF:     snprintf(w, sizeof w, r->b > 1u ? "fast forward x%u" : "fast forward off", r->b); break;
        }
        break;
    case HIST_FAULT: {
        static const char *const mode[2] = { "real mode", "ring 3" };
        const UINT32 v = r->a & 0xFFu;
        const char *nm = v == 0 ? "divide error" : v == 6 ? "invalid instruction" : v == 12 ? "stack fault"
                       : v == 13 ? "general protection" : v == 14 ? "access near address 0" : "exception";
        int o_ = snprintf(w, sizeof w, "%s (%u) at %04X:%08X, %s", nm, v, r->c, r->b, mode[r->a >> 8 & 1u]);
        if (v == 14) snprintf(w + o_, sizeof w - (size_t)o_, ", address %X", r->d);
        else if (v >= 10 && v <= 13 && (r->a >> 8)) snprintf(w + o_, sizeof w - (size_t)o_, ", code %X", r->d);
        break; }
    }
    int p = snprintf(o, cap, "%6u.%03u s %-5s %s", (unsigned)(r->t / 1000000u), (unsigned)(r->t / 1000u % 1000u), g_name[k], w);
    if (r->n > 1u && p > 0 && (size_t)p < cap)
        snprintf(o + p, cap - (size_t)p, "   x%u until %u.%03u s", r->n, (unsigned)(r->last / 1000000u), (unsigned)(r->last / 1000u % 1000u));
}

void hist_events(void (*put)(const char *), int kind, UINT32 max)
{
    UINT32 lo[HIST_KINDS], at[HIST_KINDS], left = 0, all = 0;
    char l[320];
    for (int k = 0; k < HIST_KINDS; k++) {
        const UINT32 n = __atomic_load_n(&g_r[k].n, __ATOMIC_ACQUIRE);
        lo[k] = n > HIST_N ? n - HIST_N : 0; at[k] = n;
        if (kind >= 0 && k != kind) lo[k] = n;
        all += n - lo[k];
    }
    if (!all) { put("nothing recorded so far"); return; }
    /* step back from the newest, max entries, then forward */
    for (left = all < max ? all : max; left; left--) {
        int b = -1;
        for (int k = 0; k < HIST_KINDS; k++)
            if (at[k] > lo[k] && (b < 0 || g_r[k].r[(at[k] - 1u) % HIST_N].t > g_r[b].r[(at[b] - 1u) % HIST_N].t)) b = k;
        at[b]--;
    }
    snprintf(l, sizeof l, "events: the last %u of %u kept.  time = the machine's run time, pauses left out", all < max ? all : max, all); put(l);
    UINT32 end[HIST_KINDS]; for (int k = 0; k < HIST_KINDS; k++) end[k] = lo[k] + (kind < 0 || k == kind ? (g_r[k].n > HIST_N ? HIST_N : g_r[k].n) : 0);
    for (UINT32 i = all < max ? all : max; i; i--) {
        int b = -1;
        for (int k = 0; k < HIST_KINDS; k++)
            if (at[k] < end[k] && (b < 0 || g_r[k].r[at[k] % HIST_N].t < g_r[b].r[at[b] % HIST_N].t)) b = k;
        if (b < 0) break;
        line(b, &g_r[b].r[at[b] % HIST_N], l, sizeof l); put(l);
        at[b]++;
    }
}

void hist_events_sum(void (*put)(const char *))
{
    char l[200];
    const UINT64 t = hist_us();
    snprintf(l, sizeof l, "the machine has run %u.%u s (pauses left out).  times each thing happened:", (unsigned)(t / 1000000u), (unsigned)(t / 100000u % 10u)); put(l);
    for (int k = 0; k < HIST_KINDS; k++) {
        int p = snprintf(l, sizeof l, "%8llu  %-5s  %s", (unsigned long long)g_r[k].times, g_name[k], g_what[k]);
        if (g_r[k].dropped) snprintf(l + p, sizeof l - (size_t)p, " (%u more not kept)", g_r[k].dropped);
        put(l);
    }
}

int hist_kind_by_name(const char *s)
{
    for (int k = 0; k < HIST_KINDS; k++) if (!strcmp(s, g_name[k])) return k;
    return -1;
}
