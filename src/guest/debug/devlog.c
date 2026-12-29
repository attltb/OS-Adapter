/*
 * devlog.c — unified device-event ring (see devlog.h).  Lock-free MPSC: an
 * atomic counter hands each writer a unique slot, so concurrent device threads
 * (BSP vmexit handlers, AP audio_tick, etc.) never tear an entry.  DEBUG_MODE
 * only; compiled to nothing in production via the header's inline stubs.
 */
#include "guest/debug/devlog.h"

#if DEBUG_MODE >= 1 && DEBUG_DEVLOG
#include "tools/tsc.h"

#define DEVLOG_SZ 8192          /* records; 16 B each = 128 KB.  ~30 s at the
                                 * bug's IRQ-driven event rate. */

typedef struct __attribute__((packed)) {
    UINT64 tsc;
    UINT8  src;
    UINT8  type;
    UINT16 a;
    UINT32 b;
} devlog_ent_t;

static devlog_ent_t   g_log[DEVLOG_SZ];
static volatile UINT32 g_log_n;     /* lifetime count; index = (n-1) % SZ */

void devlog_rec(UINT8 src, UINT8 type, UINT16 a, UINT32 b)
{
    UINT32 i = __atomic_fetch_add(&g_log_n, 1u, __ATOMIC_RELAXED) % DEVLOG_SZ;
    g_log[i].tsc  = tsc_rdtsc();
    g_log[i].src  = src;
    g_log[i].type = type;
    g_log[i].a    = a;
    g_log[i].b    = b;
}

UINT32 devlog_copy(void *dst, UINT32 cap, UINT32 *out_total)
{
    if (out_total) *out_total = g_log_n;
    UINT32 n = (UINT32)sizeof(g_log);
    if (n > cap) n = cap;
    for (UINT32 i = 0; i < n; i++)
        ((UINT8 *)dst)[i] = ((const UINT8 *)g_log)[i];
    return n;
}

#include "tools/serial.h"
#include "fs/meta.h"            /* meta_write_file — standalone /DEVLOG.BIN dump */

/* Serial dump of the event ring — for the BSP's own use when the host has hung
 * (deadlocked) and the Ctrl+Alt+A meta-file path is unreachable.  Prints the
 * IRQ1(kbd)/IRQ5(SB16) lifecycle counts (where the IRQ stranded) + the last
 * events.  Lock-free reads; safe from the spinning vCPU thread. */
void devlog_dump_summary(void)
{
    UINT32 total = g_log_n;
    UINT32 cap   = DEVLOG_SZ;
    UINT32 valid = total < cap ? total : cap;
    /* lifecycle counts */
    UINT32 kr=0,ki=0,ke=0,ksp=0,krd=0, sirq=0,sack=0,i5inj=0,i5eoi=0;
    for (UINT32 k = 0; k < valid; k++) {
        UINT32 idx = (total - valid + k) % cap;
        devlog_ent_t *e = &g_log[idx];
        if (e->src==DEVLOG_PIC && e->a==1) { if(e->type==0)kr++; else if(e->type==1)ki++; else if(e->type==2)ke++; }
        if (e->src==DEVLOG_PIC && e->a==5) { if(e->type==1)i5inj++; else if(e->type==2)i5eoi++; }
        if (e->src==DEVLOG_KBD) { if(e->type==KBDEV_SPARK)ksp++; else if(e->type==KBDEV_READ60)krd++; }
        if (e->src==DEVLOG_SB16){ if(e->type==SB16EV_IRQ)sirq++; else if(e->type==SB16EV_ACK)sack++; }
    }
    serial_printf("[devlog] === ring summary (total=%lu) ===\n", (UINT64)total);
    serial_printf("[devlog] IRQ1(kbd): i8042 spark=%lu  PIC raise=%lu inject=%lu eoi=%lu  guest read0x60=%lu\n",
                  (UINT64)ksp,(UINT64)kr,(UINT64)ki,(UINT64)ke,(UINT64)krd);
    if (ki>ke) serial_printf("[devlog]  >> %lu IRQ1 injected but never EOI'd = STRANDED kbd ISR (the wedge)\n",(UINT64)(ki-ke));
    if (ki>krd) serial_printf("[devlog]  >> %lu IRQ1 injected but guest didn't read 0x60 = ISR not running\n",(UINT64)(ki-krd));
    serial_printf("[devlog] IRQ5(sb16): raise=%lu inject=%lu eoi=%lu ack=%lu\n",(UINT64)sirq,(UINT64)i5inj,(UINT64)i5eoi,(UINT64)sack);
    /* last 24 events */
    UINT32 show = valid < 24 ? valid : 24;
    serial_printf("[devlog] last %lu events (src/type a b):\n",(UINT64)show);
    for (UINT32 k = valid - show; k < valid; k++) {
        UINT32 idx = (total - valid + k) % cap;
        devlog_ent_t *e = &g_log[idx];
        serial_printf("[devlog]   src=%d type=%d a=%x b=%x\n",(UINT64)e->src,(UINT64)e->type,(UINT64)e->a,(UINT64)e->b);
    }
}

/* Self-describing file header (decode with tools/decode-devlog.py).  The whole
 * ring dumps to a META file so a general device-event timeline survives a host
 * freeze and can be analyzed offline — devlog is a standalone instrument, the
 * Ctrl+Alt+A audio diag is just ONE consumer (via devlog_copy). */
typedef struct __attribute__((packed)) {
    char   magic[4];      /* "DVLG" */
    UINT32 version;       /* 1 */
    UINT32 rec_size;      /* sizeof(devlog_ent_t) = 16 */
    UINT32 ring_size;     /* DEVLOG_SZ */
    UINT32 total;         /* lifetime count (for wrap) */
    UINT64 tsc_per_us;
} devlog_hdr_t;

static UINT8 g_devlog_dumpbuf[sizeof(devlog_hdr_t) + sizeof(g_log)];

void devlog_dump_file_path(const char *path)
{
    devlog_hdr_t h;
    h.magic[0]='D'; h.magic[1]='V'; h.magic[2]='L'; h.magic[3]='G';
    h.version    = 1;
    h.rec_size   = (UINT32)sizeof(devlog_ent_t);
    h.ring_size  = DEVLOG_SZ;
    h.total      = g_log_n;
    h.tsc_per_us = tsc_per_us;

    UINT32 off = 0;
    for (UINT32 i = 0; i < sizeof h;     i++) g_devlog_dumpbuf[off++] = ((UINT8 *)&h)[i];
    for (UINT32 i = 0; i < sizeof g_log; i++) g_devlog_dumpbuf[off++] = ((UINT8 *)g_log)[i];

    EFI_STATUS st = meta_write_file(path, g_devlog_dumpbuf, off);
    serial_printf("[devlog] dumped %lu events (%u bytes) -> %a st=%lx\n",
                  (UINT64)h.total, off, path, (UINT64)st);
}

void devlog_dump_file(void) { devlog_dump_file_path("/DEVLOG.BIN"); }
#endif /* DEBUG_MODE >= 1 && DEBUG_DEVLOG */
