/*
 * irqev.c — comprehensive IRQ/PIC/ISR event ring (see irqev.h).
 *
 * Lock-free MPSC: an atomic counter hands each writer a unique slot (BSP vmexit
 * path + AP device threads).  DEBUG_MODE only.
 */
#include "guest/debug/irqev.h"

#if DEBUG_MODE >= 1 && DEBUG_IRQEV
#include "tools/tsc.h"
#include "tools/serial.h"
#include "fs/meta.h"
#include "guest/pic/pic.h"     /* pic_debug_state */

/* 65536 records x 32 B = 2 MB.  With freeze-on-onset the ring only needs to hold
 * the pre-loop history, so this is ample; the dump file is 2 MB max (fits the
 * META partition alongside the audio-diag files). */
#define IRQEV_SZ   (1u << 16)
#define IRQEV_MASK (IRQEV_SZ - 1u)

typedef struct __attribute__((packed)) {
    UINT64 tsc;
    UINT8  kind, vec;
    UINT8  mirr, misr, mimr, sirr, sisr, simr;   /* PIC state at the event */
    UINT16 flags;                                 /* guest FLAGS low16 (IF=bit9) */
    UINT16 from_cs, to_cs;
    UINT32 count;                                 /* collapsed-repeat count (>=1) */
    UINT32 from_ip, to_ip;
} irqev_t;   /* 8 + 2 + 6 + 2 + 4 + 4 + 8 = 34 bytes */

static irqev_t         g_ev[IRQEV_SZ];
static volatile UINT64 g_ev_n;        /* lifetime count; newest index = (n-1)&MASK */
static volatile UINT64 g_inj;         /* lifetime INJECT count */
static volatile int    g_frozen;      /* 1 = stop appending (onset preserved) */

/* Recent-signature window — collapse a tight RECURRING event sequence (a
 * #UD/#GP fault cascade, a poll loop) into a per-slot COUNTER instead of
 * appending, so the flood can't wrap the ring and bury the pre-loop onset.
 * A fault loop is never legitimate; a game's own loop we don't want logged
 * over and over either — collapsing both is correct, and it sidesteps the
 * undecidable "bug-loop vs game-loop" question entirely.  Covers any loop of
 * period <= DEDUP_K.  Best-effort + BSP-local (the flood is single-threaded;
 * the rare cross-thread PIC events just append). */
#define DEDUP_K 64
static UINT64 g_sig[DEDUP_K];
static UINT64 g_sigidx[DEDUP_K];
static int    g_sign;        /* window entries filled (<= K) */
static int    g_sighead;     /* next window write slot */

static inline UINT64 ev_sig(const irqev_t *e)
{
    UINT64 h = 1469598103934665603ull;          /* FNV-1a over the identity fields */
    h = (h ^ e->kind)    * 1099511628211ull;
    h = (h ^ e->vec)     * 1099511628211ull;
    h = (h ^ e->from_cs) * 1099511628211ull;
    h = (h ^ e->from_ip) * 1099511628211ull;
    h = (h ^ e->to_cs)   * 1099511628211ull;
    h = (h ^ e->to_ip)   * 1099511628211ull;
    return h;
}

static inline void rec(const irqev_t *e)
{
    if (__atomic_load_n(&g_frozen, __ATOMIC_RELAXED)) return;

    UINT64 sig = ev_sig(e);
    for (int j = 0; j < g_sign; j++) {
        if (g_sig[j] != sig) continue;
        irqev_t *o = &g_ev[g_sigidx[j]];
        if (o->kind == e->kind && o->vec == e->vec &&        /* confirm (no hash collision) */
            o->from_cs == e->from_cs && o->from_ip == e->from_ip &&
            o->to_cs == e->to_cs && o->to_ip == e->to_ip) {
            if (o->count != 0xFFFFFFFFu) o->count++;          /* collapse the repeat */
            return;
        }
    }

    UINT64 i = __atomic_fetch_add(&g_ev_n, 1u, __ATOMIC_RELAXED) & IRQEV_MASK;
    g_ev[i] = *e;
    g_ev[i].count = 1;
    g_ev[i].tsc   = tsc_rdtsc();
    int hh = g_sighead;
    g_sig[hh] = sig; g_sigidx[hh] = i;
    g_sighead = (hh + 1) % DEDUP_K;
    if (g_sign < DEDUP_K) g_sign++;
}

void irqev_pic(UINT8 kind, UINT8 vec,
               UINT8 mirr, UINT8 misr, UINT8 mimr,
               UINT8 sirr, UINT8 sisr, UINT8 simr)
{
    if (kind == IRQEV_INJECT) __atomic_fetch_add(&g_inj, 1u, __ATOMIC_RELAXED);
    irqev_t e = (irqev_t){0};
    e.kind = kind; e.vec = vec;
    e.mirr = mirr; e.misr = misr; e.mimr = mimr;
    e.sirr = sirr; e.sisr = sisr; e.simr = simr;
    rec(&e);
}

void irqev_dlv(UINT8 kind, UINT8 vec, UINT16 flags,
               UINT16 from_cs, UINT32 from_ip, UINT16 to_cs, UINT32 to_ip)
{
    UINT8 ps[6];
    pic_debug_state(ps);
    irqev_t e = (irqev_t){0};
    e.kind = kind; e.vec = vec; e.flags = flags;
    e.mirr = ps[0]; e.misr = ps[1]; e.mimr = ps[2];
    e.sirr = ps[3]; e.sisr = ps[4]; e.simr = ps[5];
    e.from_cs = from_cs; e.from_ip = from_ip;
    e.to_cs   = to_cs;   e.to_ip   = to_ip;
    rec(&e);
}

UINT64 irqev_inject_count(void) { return g_inj; }

void irqev_set_frozen(BOOLEAN on) { __atomic_store_n(&g_frozen, on ? 1 : 0, __ATOMIC_RELAXED); }

/* File header — the decoder (tools/decode-irqev.py) reads this. */
typedef struct __attribute__((packed)) {
    char   magic[4];      /* "IRQE" */
    UINT32 version;       /* 1 */
    UINT32 rec_size;      /* sizeof(irqev_t) = 32 */
    UINT32 ring_size;     /* IRQEV_SZ */
    UINT64 total;         /* lifetime count (for wrap) */
    UINT64 tsc_per_us;
} irqev_hdr_t;

/* A static staging buffer so the dump needs no allocation while wedged. */
static UINT8 g_dumpbuf[sizeof(irqev_hdr_t) + sizeof(g_ev)];

void irqev_dump_file_path(const char *path)
{
    irqev_hdr_t h;
    h.magic[0]='I'; h.magic[1]='R'; h.magic[2]='Q'; h.magic[3]='E';
    h.version   = 2;   /* v2: 34-B record with collapsed-repeat count */
    h.rec_size  = (UINT32)sizeof(irqev_t);
    h.ring_size = IRQEV_SZ;
    h.total     = g_ev_n;
    h.tsc_per_us = tsc_per_us;

    UINT32 off = 0;
    for (UINT32 i = 0; i < sizeof h; i++) g_dumpbuf[off++] = ((UINT8 *)&h)[i];
    for (UINT32 i = 0; i < sizeof g_ev; i++) g_dumpbuf[off++] = ((UINT8 *)g_ev)[i];

    EFI_STATUS st = meta_write_file(path, g_dumpbuf, off);
    serial_printf("[irqev] dumped %lu events (%u bytes) -> %a st=%lx\n",
                  (UINT64)h.total, off, path, (UINT64)st);
}

void irqev_dump_file(void) { irqev_dump_file_path("/IRQEV.BIN"); }

#else
#include "guest/debug/irqev.h"
UINT64 g_irqev_inj;
#endif /* DEBUG_MODE >= 1 && DEBUG_IRQEV */
