/* host/audio_mix.c — one sound card for several machines (audio_mix.h).  Per joined machine a ring with one producer (its
 * audio tick) and one consumer (the owner's); free-running frame counters.  A slot is its process's while that lives. */
#include "host/audio_mix.h"
#include "host/seat.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define FRAMES 16384u
#define SLOTS  16
typedef struct {
    UINT32 pid;
    INT32  key, have;                   /* joined to · plays on (each + 1; 0 = none) */
    UINT32 w, r;
    UINT32 on;                          /* the owner takes from it (a cushion was there) */
    INT16  pcm[FRAMES * 2];
} slot_t;
static slot_t *g_all, *g_me;

static slot_t *mine(void)
{
    static int tried;
    if (g_me || !seat_on()) return g_me;
    if (!tried) {
        tried = 1;
        int fd = open("/run/os-adapter/mix", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            void *p = ftruncate(fd, sizeof(slot_t) * SLOTS) == 0 ? mmap(NULL, sizeof(slot_t) * SLOTS, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
            if (p != MAP_FAILED) g_all = p;
            close(fd);
        }
    }
    const UINT32 me = (UINT32)getpid();
    for (int i = 0; g_all && i < SLOTS && !g_me; i++) if (g_all[i].pid == me) g_me = &g_all[i];       /* (after a reset) */
    for (int i = 0; g_all && i < SLOTS && !g_me; i++) {
        UINT32 p = __atomic_load_n(&g_all[i].pid, __ATOMIC_ACQUIRE);
        if (p && (kill((pid_t)p, 0) == 0 || errno != ESRCH)) continue;
        if (__atomic_compare_exchange_n(&g_all[i].pid, &p, me, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) g_me = &g_all[i];
    }
    if (g_me) { g_me->key = g_me->have = 0; g_me->w = g_me->r = g_me->on = 0; }
    return g_me;
}
static BOOLEAN runs(const slot_t *s)
{
    const UINT32 p = __atomic_load_n(&s->pid, __ATOMIC_ACQUIRE);
    return p && kill((pid_t)p, 0) == 0;
}

BOOLEAN mix_join(int key)
{
    slot_t *s = mine();
    BOOLEAN there = FALSE;
    for (int i = 0; s && i < SLOTS; i++) there |= &g_all[i] != s && g_all[i].have == key + 1 && runs(&g_all[i]);
    if (!there) return FALSE;
    s->have = 0;
    s->w = s->r = s->on = 0;
    __atomic_store_n(&s->key, key + 1, __ATOMIC_RELEASE);
    return TRUE;
}
void   mix_leave(void)  { if (g_me) __atomic_store_n(&g_me->key, 0, __ATOMIC_RELEASE); }
UINT32 mix_queued(void) { return g_me ? g_me->w - __atomic_load_n(&g_me->r, __ATOMIC_ACQUIRE) : 0; }
void   mix_drop(void)
{
    if (!g_me) return;
    __atomic_store_n(&g_me->on, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_me->w, __atomic_load_n(&g_me->r, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}
UINT32 mix_put(const INT16 *lr, UINT32 n, UINT32 cap)
{
    if (!g_me) return 0;
    const UINT32 q = mix_queued();
    if (cap > FRAMES) cap = FRAMES;
    if (q >= cap) return 0;
    if (n > cap - q) n = cap - q;
    for (UINT32 i = 0; i < n; i++) {
        const UINT32 o = (g_me->w + i) % FRAMES;
        g_me->pcm[2 * o] = lr[2 * i];
        g_me->pcm[2 * o + 1] = lr[2 * i + 1];
    }
    __atomic_store_n(&g_me->w, g_me->w + n, __ATOMIC_RELEASE);
    if (q + n >= cap / 2) __atomic_store_n(&g_me->on, 1, __ATOMIC_RELEASE);
    return n;
}

void mix_have(int key) { slot_t *s = mine(); if (s) { s->key = 0; __atomic_store_n(&s->have, key + 1, __ATOMIC_RELEASE); } }
static inline INT16 sat(INT32 v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (INT16)v; }
void mix_add(int key, INT16 *lr, UINT32 n)
{
    for (int k = 0; g_me && k < SLOTS; k++) {
        slot_t *s = &g_all[k];
        if (s == g_me || __atomic_load_n(&s->key, __ATOMIC_ACQUIRE) != key + 1 || !__atomic_load_n(&s->on, __ATOMIC_ACQUIRE)) continue;
        const UINT32 r = s->r, have = __atomic_load_n(&s->w, __ATOMIC_ACQUIRE) - r, m = have < n ? have : n;
        if (have > FRAMES) continue;
        for (UINT32 i = 0; i < m; i++) {
            const UINT32 o = (r + i) % FRAMES;
            lr[2 * i]     = sat((INT32)lr[2 * i] + s->pcm[2 * o]);
            lr[2 * i + 1] = sat((INT32)lr[2 * i + 1] + s->pcm[2 * o + 1]);
        }
        if (m < n) __atomic_store_n(&s->on, 0, __ATOMIC_RELEASE);      /* ran dry: its cushion again first */
        __atomic_store_n(&s->r, r + m, __ATOMIC_RELEASE);
    }
}
