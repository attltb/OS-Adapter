/*
 * voodoo_host.c — what the 86Box Voodoo core asks of its host, on this machine.  See voodoo.h.
 *
 * Threads, events and mutexes are pthreads.  86Box's two timers run on one host thread, which
 * follows G: the per-scanline callback (retrace, swap, scan-out to a private line buffer), and the
 * short delay before the FIFO thread is woken.  The core's register state was never guarded
 * against its FIFO thread; adding a timer thread beside it adds no new kind of sharing.
 */

#include "host/mono_wait.h"
#include "tools/serial.h"
#include "guest/command.h"
#include "guest/pci/i845.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>
#include <86box/osa_voodoo_shim.h>
#include <86box/vid_voodoo_common.h>
#include <86box/vid_voodoo_fifo.h>
#include <86box/vid_voodoo_render.h>

/* Our side, declared by hand: the core's headers and the VMM's do not mix. */
typedef unsigned long long u64_t;
extern u64_t voodoo_host_now_us(void);
extern int   voodoo_host_mmio_map(uint32_t base, uint32_t size, void *ctx);
extern void  voodoo_host_mmio_unmap(int handle);
extern void  voodoo_host_pci_add(uint8_t (*rd)(int, int, int, void *),
                                 void (*wr)(int, int, int, uint8_t, void *), void *priv);
extern void  voodoo_host_log(const char *s);
extern int   voodoo_host_option(const char *name);

struct thread_s { pthread_t t; void (*fn)(void *); void *arg; };
struct event_s  { pthread_mutex_t m; pthread_cond_t c; int set; };
struct mutex_s  { pthread_mutex_t m; };

static void *tramp(void *p) { thread_t *t = p; t->fn(t->arg); return NULL; }

thread_t *thread_create(void (*fn)(void *), void *arg)
{
    thread_t *t = calloc(1, sizeof *t);
    t->fn = fn; t->arg = arg;
    pthread_create(&t->t, NULL, tramp, t);
    return t;
}
int thread_wait(thread_t *t) { pthread_join(t->t, NULL); free(t); return 0; }

event_t *thread_create_event(void)
{
    event_t *e = calloc(1, sizeof *e);
    pthread_mutex_init(&e->m, NULL);
    pthread_cond_init(&e->c, NULL);
    return e;
}
void thread_set_event(event_t *e)
{
    pthread_mutex_lock(&e->m);
    e->set = 1;
    pthread_cond_broadcast(&e->c);
    pthread_mutex_unlock(&e->m);
}
int voodoo_host_event_is_set(event_t *e) { return __atomic_load_n(&e->set, __ATOMIC_ACQUIRE); }   /* §fifo-wake-now */
void thread_reset_event(event_t *e)
{
    pthread_mutex_lock(&e->m);
    e->set = 0;
    pthread_mutex_unlock(&e->m);
}
int thread_wait_event(event_t *e, int timeout_ms)
{
    int r = 0;
    pthread_mutex_lock(&e->m);
    if (timeout_ms < 0) {
        while (!e->set)
            pthread_cond_wait(&e->c, &e->m);
    } else if (!e->set) {
        struct timespec ts = mono_deadline(timeout_ms);
        while (!e->set && r == 0)
            r = cond_wait_until(&e->c, &e->m, &ts);
    }
    pthread_mutex_unlock(&e->m);
    return r ? 1 : 0;
}
void thread_destroy_event(event_t *e) { free(e); }
mutex_t *thread_create_mutex(void) { mutex_t *m = calloc(1, sizeof *m); pthread_mutex_init(&m->m, NULL); return m; }
int  thread_wait_mutex(mutex_t *m)    { return pthread_mutex_lock(&m->m); }
int  thread_release_mutex(mutex_t *m) { return pthread_mutex_unlock(&m->m); }
void thread_close_mutex(mutex_t *m)   { free(m); }

/* ---- time ---- */
double   cpuclock = 1000000.0;
uint64_t tsc;
int      cycles;
int      pci_burst_time, pci_nonburst_time;

#define MAX_TIMERS 8
static pc_timer_t *g_timers[MAX_TIMERS];
static int         g_ntimers;

void timer_add(pc_timer_t *t, void (*cb)(void *), void *priv, int start)
{
    t->cb = cb; t->priv = priv;
    t->enabled = start;
    t->due = (voodoo_host_now_us() + 32) << 32;
    if (g_ntimers < MAX_TIMERS)
        g_timers[g_ntimers++] = t;
}
void timer_advance_u64(pc_timer_t *t, uint64_t d) { t->due += d; t->enabled = 1; }
void timer_set_delay_u64(pc_timer_t *t, uint64_t d)
{
    t->due = (voodoo_host_now_us() << 32) + d;
    __atomic_store_n(&t->enabled, 1, __ATOMIC_RELEASE);
}
void timer_disable(pc_timer_t *t)   { t->enabled = 0; }
int  timer_is_enabled(pc_timer_t *t) { return __atomic_load_n(&t->enabled, __ATOMIC_ACQUIRE); }
/* µs << 32 keeps only the low 32 bits of the µs count, and G is that long past 71 minutes of host
 * uptime: a time stored this way is only ever compared by the signed distance to now. */
static inline int64_t until_due(const pc_timer_t *t, uint64_t now)
{
    return (int64_t)(t->due - (now << 32));
}
uint64_t timer_get_ts_int(pc_timer_t *t)
{
    const uint64_t now = tsc;
    const int64_t  d   = until_due(t, now);
    return d > 0 ? now + (uint64_t)(d >> 32) : now;
}

/* OSA_VOODOO_STATS=1: one line a second of what the card did.  An application that falls back to
 * software draws the same picture; only these numbers say whether the card is being used. */
volatile unsigned long voodoo_host_swaps;
extern void voodoo_callback(void *p);
extern void voodoo_recalcmapping(voodoo_set_t *set);
int voodoo_host_stats_on = -1;
/* What one LFB write costs the guest: the time 4096 of them took, stretches with a stop in them (> 10 ms) left out. */
static volatile unsigned long g_lfb_n, g_lfb_ns, g_lfb_win;
void voodoo_host_lfb_note(void)
{
    static uint64_t t0;
    if (++g_lfb_n & 4095)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t t = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    if (t0 && t - t0 < 10000000u) { g_lfb_ns += (unsigned long)(t - t0); g_lfb_win++; }
    t0 = t;
}
static void stats_tick(uint64_t now)
{
#define on voodoo_host_stats_on
    static unsigned long l_n, l_ns, l_win;
    static uint64_t next;
    static unsigned long last_swaps;
    static int last_tris;
    static uint32_t last_pixels;
    if (on < 0) {
        on = getenv("OSA_VOODOO_STATS") != NULL;
        next = now + 1000000;
    }
    if (!on || now < next)
        return;
    next = now + 1000000;
    for (int i = 0; i < g_ntimers; i++) {
        if (g_timers[i]->cb != voodoo_callback)
            continue;
        voodoo_t *v = g_timers[i]->priv;
        const unsigned long swaps = voodoo_host_swaps;
        const int tris = v->tri_count;
        const uint32_t pixels = (uint32_t)v->pixel_count[0] + (uint32_t)v->pixel_count[1];
        char b[160];
        const unsigned long ln = g_lfb_n, lt = g_lfb_ns, lw = g_lfb_win;
        snprintf(b, sizeof b, "stats: %lu swaps/s  %d triangles/s  %llu Kpix/s  LFB %lu K writes/s  %lu ns each",
                 swaps - last_swaps, tris - last_tris,
                 (unsigned long long)((uint32_t)(pixels - last_pixels) / 1000),
                 (ln - l_n) / 1000, lw != l_win ? (lt - l_ns) / ((lw - l_win) * 4096) : 0);
        l_n = ln; l_ns = lt; l_win = lw;
        voodoo_host_log(b);
        last_swaps = swaps; last_tris = tris; last_pixels = pixels;
        break;
    }
#undef on
}

/* Lines come in small batches: nothing outside the guest's own reads can tell. */
static volatile int g_timer_park, g_timer_parked;

static void *timer_thread(void *arg)
{
    (void)arg;
    for (;;) {
        if (__atomic_load_n(&g_timer_park, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_timer_parked, 1, __ATOMIC_RELEASE);
            while (__atomic_load_n(&g_timer_park, __ATOMIC_ACQUIRE))
                usleep(100);
            __atomic_store_n(&g_timer_parked, 0, __ATOMIC_RELEASE);
        }
        const uint64_t now = voodoo_host_now_us();
        tsc = now;
        stats_tick(now);
        for (int i = 0; i < g_ntimers; i++) {
            pc_timer_t *t = g_timers[i];
            int guard = 4000;           /* G may leap: past that, drop the lines */
            if (!__atomic_load_n(&t->enabled, __ATOMIC_ACQUIRE))
                continue;
            while (t->enabled && until_due(t, now) <= 0 && guard--) {
                t->enabled = 0;         /* one-shot unless the callback advances it */
                t->cb(t->priv);
            }
            if (guard <= 0)
                t->due = (now + 32) << 32;
        }
        {   extern void voodoo_host_sr_refresh(void);   /* §vd-status-ram — 바퀴마다 사본을 새로 (guest/vga/voodoo.c) */
            voodoo_host_sr_refresh(); }
        usleep(200);
    }
    return NULL;
}

void voodoo_host_start_timers(void)
{
    static pthread_t th;
    pthread_create(&th, NULL, timer_thread, NULL);
    pthread_detach(th);
}

/* ---- memory and PCI ---- */
void mem_mapping_add(mem_mapping_t *m, uint32_t base, uint32_t size,
                     uint8_t (*rb)(uint32_t, void *), uint16_t (*rw)(uint32_t, void *), uint32_t (*rl)(uint32_t, void *),
                     void (*wb)(uint32_t, uint8_t, void *), void (*ww)(uint32_t, uint16_t, void *), void (*wl)(uint32_t, uint32_t, void *),
                     uint8_t *exec, uint32_t flags, void *priv)
{
    (void)base; (void)size; (void)rb; (void)wb; (void)exec; (void)flags;
    m->rw = rw; m->rl = rl; m->ww = ww; m->wl = wl; m->priv = priv;
    m->handle = -1;
}
void mem_mapping_disable(mem_mapping_t *m)
{
    if (m->handle >= 0) {
        voodoo_host_mmio_unmap(m->handle);
        m->handle = -1;
    }
}
void mem_mapping_set_addr(mem_mapping_t *m, uint32_t base, uint32_t size)
{
    mem_mapping_disable(m);
    m->base = base;
    m->handle = voodoo_host_mmio_map(base, size, m);
}

void pci_add_card(int kind, uint8_t (*rd)(int, int, int, void *), void (*wr)(int, int, int, uint8_t, void *), void *priv, uint8_t *slot)
{
    (void)kind;
    *slot = 0;
    voodoo_host_pci_add(rd, wr, priv);
}

int device_get_config_int(const char *name) { return voodoo_host_option(name); }

/* ---- the scan-out target ---- */
#define FB_W 2048
#define FB_H 1280
static uint32_t *g_pixels;
static uint32_t *g_lines[FB_H];
static bitmap_t  g_bitmap = { g_lines };
monitor_t monitors[1] = { { 0, 0, &g_bitmap, 0 } };
static svga_t g_svga = { 0, &monitors[0] };
static volatile int g_w, g_h;
static volatile unsigned g_frames;

svga_t *svga_get_pri(void)
{
    if (!g_pixels) {
        g_pixels = calloc(FB_W * FB_H, 4);
        for (int i = 0; i < FB_H; i++)
            g_lines[i] = g_pixels + (size_t)i * FB_W;
    }
    return &g_svga;
}
void svga_set_override(svga_t *s, int on) { s->override = on; }
void svga_recalctimings(svga_t *s) { (void)s; }
void svga_doblit(int w, int h, svga_t *s)
{
    (void)s;
    g_w = w & ~1;                 /* h_disp is register + 1 (641 for a 640 mode) */
    g_h = h + 1;
    __atomic_add_fetch(&g_frames, 1, __ATOMIC_RELEASE);
}
void video_wait_for_buffer_monitor(int i) { (void)i; }

int voodoo_host_scanout(uint32_t **pix, int *stride, int *w, int *h, unsigned *frame)
{
    if (!g_svga.override || !g_pixels || !g_w || !g_h)
        return 0;
    *pix = g_pixels;
    *stride = FB_W;
    *w = g_w; *h = g_h;
    *frame = __atomic_load_n(&g_frames, __ATOMIC_ACQUIRE);
    return 1;
}

/* ---- snapshot ----
 * The image of a card is its voodoo_t with everything belonging to this process blanked, then the
 * frame buffer and texture memory.  Left out as host-side or derived: the render queues (empty by
 * then), the texture cache (rebuilt from texture memory) and the recompiler's blocks.
 *
 * Saving first brings the card to rest with the core's own flush, which stops waiting for retrace
 * as an LFB read does: a swap due at the next retrace happens now, and G, which is stopped, need
 * not move.  The guest being stopped too, a CMDFIFO packet can be half written, the parser waiting
 * for its other half on the FIFO thread's stack.  That position cannot be saved, so the image goes
 * back to where the packet began and the words are parsed again after a load.  What is repeated
 * is that packet's first part: at worst a triangle drawn twice. */
#define FB_MEM_BYTES (4u * 1024u * 1024u)    /* as voodoo_card_init allocates */

#define MAX_CARDS 2
static int snap_cards(voodoo_t **out)
{
    int n = 0;
    for (int i = 0; i < g_ntimers && n < MAX_CARDS; i++)
        if (g_timers[i]->cb == voodoo_callback)
            out[n++] = g_timers[i]->priv;
    return n;
}

static void timers_park(void)
{
    __atomic_store_n(&g_timer_park, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_timer_parked, __ATOMIC_ACQUIRE))
        usleep(50);
}
static void timers_unpark(void) { __atomic_store_n(&g_timer_park, 0, __ATOMIC_RELEASE); }

static void card_to_rest(voodoo_t *v)
{
    voodoo_t *voodoo = v;              /* FIFO_EMPTY names it */
    v->flush = 1;
    for (;;) {
        const int cmd_idle = (!v->cmdfifo_enabled
                              || (v->cmdfifo_depth_rd == v->cmdfifo_depth_wr && !v->cmdfifo_in_sub))
                             && (!v->cmdfifo_enabled_2      /* Banshee / Voodoo3 second CMDFIFO */
                              || (v->cmdfifo_depth_rd_2 == v->cmdfifo_depth_wr_2 && !v->cmdfifo_in_sub_2));
        if (FIFO_EMPTY && cmd_idle
            && (!__atomic_load_n(&v->voodoo_busy, __ATOMIC_ACQUIRE) || v->osa_cmd_waiting))
            break;
        thread_set_event(v->wake_fifo_thread);
        usleep(50);
    }
    voodoo_wait_for_render_thread_idle(v);
    v->flush = 0;
}

static uint32_t tex_bytes(const voodoo_t *v) { return (uint32_t)v->texture_size << 20; }

/* The saved image of a card at rest: everything belonging to this process blanked, a half-parsed CMDFIFO
 * packet taken back to where it began (either FIFO), the timers as the time they had left. */
static void card_image(voodoo_t *img, voodoo_t *v, uint64_t now)
{
    memcpy(img, v, sizeof *img);
    memset(&img->mapping, 0, sizeof img->mapping);
    img->fb_mem = NULL;
    memset(img->tex_mem, 0, sizeof img->tex_mem);
    memset(img->tex_mem_w, 0, sizeof img->tex_mem_w);
    img->swap_mutex = NULL;
    img->svga = NULL;
    img->fifo_thread = NULL;
    memset(img->render_thread, 0, sizeof img->render_thread);
    img->wake_fifo_thread = img->wake_main_thread = img->fifo_not_full_event = img->fifo_empty_event = NULL;
    memset(img->render_not_full_event, 0, sizeof img->render_not_full_event);
    memset(img->wake_render_thread, 0, sizeof img->wake_render_thread);
    memset(img->fifo, 0, sizeof img->fifo);
    memset(img->params_buffer, 0, sizeof img->params_buffer);
    memset(img->texture_cache, 0, sizeof img->texture_cache);
    memset(img->texture_present, 0, sizeof img->texture_present);
    img->time = 0;
    memset(img->render_time, 0, sizeof img->render_time);
    img->force_blit_mutex = NULL;
    img->codegen_data = NULL;
    memset(img->jit_last_block, 0, sizeof img->jit_last_block);
    memset(img->jit_generation, 0, sizeof img->jit_generation);
    img->set = NULL;
    img->vram = img->changedvram = NULL;
    img->priv = NULL;
    img->voodoo_busy = 0;
    img->osa_cmd_waiting = 0;
    if (v->osa_pkt_active) {
        img->cmdfifo_rp       = (int)v->osa_pkt_rp;
        img->cmdfifo_depth_rd = v->osa_pkt_depth_rd;
        img->cmdfifo_in_sub   = v->osa_pkt_in_sub;
        img->cmdfifo_ret_addr = v->osa_pkt_ret_addr;
    }
    img->osa_pkt_active = 0;
    if (v->osa_pkt2_active) {
        img->cmdfifo_rp_2       = (int)v->osa_pkt2_rp;
        img->cmdfifo_depth_rd_2 = v->osa_pkt2_depth_rd;
        img->cmdfifo_in_sub_2   = v->osa_pkt2_in_sub;
        img->cmdfifo_ret_addr_2 = v->osa_pkt2_ret_addr;
    }
    img->osa_pkt2_active = 0;
    /* A timer leaves as the time it had left: G need not be the same after a load. */
    img->timer.cb = NULL;      img->timer.priv = NULL;
    img->wake_timer.cb = NULL; img->wake_timer.priv = NULL;
    img->timer.due      = (uint64_t)until_due(&v->timer, now);
    img->wake_timer.due = (uint64_t)until_due(&v->wake_timer, now);

}

unsigned long long voodoo_host_snap_size(void)
{
    voodoo_t *c[MAX_CARDS];
    const int n = snap_cards(c);
    unsigned long long b = 24;
    for (int i = 0; i < n; i++)
        b += sizeof(voodoo_t) + FB_MEM_BYTES + (unsigned long long)tex_bytes(c[i]) * (c[i]->dual_tmus ? 2 : 1);
    return b;
}

/* §whpx-ramfifo (vid_voodoo_banshee_core.c) — no-ops unless the Banshee CMDFIFO is RAM */
void bcore_ramfifo_sync(void);
void osa_rf_snap_undo(voodoo_t *v, int put_back);
void osa_rf_after_load(voodoo_t *v);

int voodoo_host_snap_save(int (*put)(void *, const void *, uint32_t), void *ctx)
{
    static voodoo_t *img;
    voodoo_t *c[MAX_CARDS];
    const int n = snap_cards(c);
    const uint64_t now = voodoo_host_now_us();
    uint32_t hdr[6] = { 0x4F4F4456u, (uint32_t)sizeof(voodoo_t), (uint32_t)n, (uint32_t)g_w, (uint32_t)g_h, 0 };
    int bad;

    if (!img && !(img = malloc(sizeof *img)))
        return -1;
    bcore_ramfifo_sync();                                       /* §whpx-ramfifo — what the guest stored, to the engine */
    timers_park();
    for (int i = 0; i < n; i++)
        card_to_rest(c[i]);
    bad = put(ctx, hdr, sizeof hdr);
    for (int i = 0; i < n && !bad; i++) {
        voodoo_t *v = c[i];
        card_image(img, v, now);
        bad = put(ctx, img, sizeof *img);
        osa_rf_snap_undo(v, 1);                                 /* §whpx-ramfifo — the half-parsed packet's words back */
        if (!bad) bad = put(ctx, v->fb_mem, FB_MEM_BYTES);
        osa_rf_snap_undo(v, 0);
        if (!bad) bad = put(ctx, v->tex_mem[0], tex_bytes(v));
        if (!bad && v->dual_tmus) bad = put(ctx, v->tex_mem[1], tex_bytes(v));
    }
    timers_unpark();
    return bad;
}

/* The guest is stopped but the parser may be inside a packet of the world being left, and only
 * the thread's end clears that.  Its last words are garbage into state about to be replaced. */
static void fifo_thread_stop(voodoo_t *v)
{
    if (!v->fifo_thread)
        return;                                                 /* stopped already (voodoo_host_card_load_begin) */
    v->flush = 1;
    v->cmdfifo_enabled = 0;
    v->fifo_thread_run = 0;
    thread_set_event(v->wake_fifo_thread);
    thread_wait(v->fifo_thread);
    v->fifo_thread = NULL;
    voodoo_wait_for_render_thread_idle(v);
}

/* A loaded image into the live card: the host's half (threads · events · memory · caches) stays, the
 * queues come back empty, the texture cache is rebuilt from texture memory. */
static void card_adopt(voodoo_t *v, const voodoo_t *img, voodoo_t *keep, uint64_t now)
{
    memcpy(keep, v, sizeof *keep);
    memcpy(v, img, sizeof *v);
    v->mapping = keep->mapping;
    v->fb_mem = keep->fb_mem;
    memcpy(v->tex_mem, keep->tex_mem, sizeof v->tex_mem);
    memcpy(v->tex_mem_w, keep->tex_mem_w, sizeof v->tex_mem_w);
    v->swap_mutex = keep->swap_mutex;
    v->svga = keep->svga;
    memcpy(v->render_thread, keep->render_thread, sizeof v->render_thread);
    v->wake_fifo_thread = keep->wake_fifo_thread;
    v->wake_main_thread = keep->wake_main_thread;
    v->fifo_not_full_event = keep->fifo_not_full_event;
    v->fifo_empty_event = keep->fifo_empty_event;
    memcpy(v->render_not_full_event, keep->render_not_full_event, sizeof v->render_not_full_event);
    memcpy(v->wake_render_thread, keep->wake_render_thread, sizeof v->wake_render_thread);
    memcpy((void *)v->fifo, (const void *)keep->fifo, sizeof v->fifo);
    memcpy((void *)v->params_buffer, (const void *)keep->params_buffer, sizeof v->params_buffer);
    memcpy(v->texture_cache, keep->texture_cache, sizeof v->texture_cache);
    v->force_blit_mutex = keep->force_blit_mutex;
    v->codegen_data = keep->codegen_data;
    memcpy(v->jit_last_block, keep->jit_last_block, sizeof v->jit_last_block);
    memcpy(v->jit_generation, keep->jit_generation, sizeof v->jit_generation);
    v->set = keep->set;
    v->vram = keep->vram;
    v->changedvram = keep->changedvram;
    v->priv = keep->priv;
    memcpy(v->render_thread_run, keep->render_thread_run, sizeof v->render_thread_run);
    v->render_threads = keep->render_threads;      /* a host choice, free to differ */
    v->odd_even_mask = keep->odd_even_mask;

    /* The queues are empty here; so they stay, whatever the number of render threads. */
    v->fifo_read_idx = v->fifo_write_idx;
    for (int t = 0; t < 4; t++) {
        PARAMS_READ_IDX(v, t) = PARAMS_WRITE_IDX(v);
        RENDER_VOODOO_BUSY(v, t) = 0;
    }
    for (int m = 0; m < 2; m++)
        for (int e = 0; e < TEX_CACHE_MAX; e++) {
            texture_t *t = &v->texture_cache[m][e];
            t->base = (uint32_t)-1;
            t->refcount = 0;
            memset((void *)t->refcount_r, 0, sizeof t->refcount_r);
        }
    v->timer.cb = keep->timer.cb;           v->timer.priv = keep->timer.priv;
    v->wake_timer.cb = keep->wake_timer.cb; v->wake_timer.priv = keep->wake_timer.priv;
    v->timer.due      = (now << 32) + img->timer.due;
    v->wake_timer.due = (now << 32) + img->wake_timer.due;
    memset(v->dirty_line, 1, sizeof v->dirty_line);
    thread_set_event(v->fifo_empty_event);
    thread_set_event(v->fifo_not_full_event);
    v->fifo_empty_signaled = 1;
}

/* Why the last load said no, for the [SNAP] Reject line. */
const char *voodoo_host_snap_why = "";

int voodoo_host_snap_load(int (*get)(void *, void *, uint32_t), void *ctx)
{
    static voodoo_t *img, *keep;
    voodoo_t *c[MAX_CARDS];
    const int n = snap_cards(c);
    uint32_t hdr[6];
    int bad = -1;

    if ((!img && !(img = malloc(sizeof *img))) || (!keep && !(keep = malloc(sizeof *keep))))
        return -1;
    if (get(ctx, hdr, sizeof hdr)) {
        voodoo_host_snap_why = "short header";
        return -1;
    }
    if (hdr[0] != 0x4F4F4456u) { voodoo_host_snap_why = "magic"; return -1; }
    if (hdr[1] != sizeof(voodoo_t)) { voodoo_host_snap_why = "voodoo_t size (another build)"; return -1; }
    if (hdr[2] != (uint32_t)n) { voodoo_host_snap_why = "card count"; return -1; }

    timers_park();
    for (int i = 0; i < n; i++)
        fifo_thread_stop(c[i]);
    for (int i = 0; i < n; i++) {
        voodoo_t *v = c[i];
        const uint64_t now = voodoo_host_now_us();

        bad = get(ctx, img, sizeof *img);
        if (!bad) bad = get(ctx, v->fb_mem, FB_MEM_BYTES);
        if (!bad) bad = get(ctx, v->tex_mem[0], tex_bytes(v));
        if (!bad && v->dual_tmus) bad = get(ctx, v->tex_mem[1], tex_bytes(v));
        if (bad)
            voodoo_host_snap_why = "short card image";
        if (!bad && (img->dual_tmus != v->dual_tmus || img->texture_size != v->texture_size || img->type != v->type)) {
            voodoo_host_snap_why = "card model differs";
            bad = -1;
        }
        if (bad)
            break;

        card_adopt(v, img, keep, now);
    }
    for (int i = 0; i < n; i++) {
        voodoo_t *v = c[i];
        if (!bad) {
            if (n == 2)
                g_svga.override = (c[0]->fbiInit0 | c[1]->fbiInit0) & 1;
            else
                g_svga.override = v->fbiInit0 & 1;
        }
        if (!bad)
            osa_rf_after_load(v);                               /* §whpx-ramfifo — the free slots poisoned */
        v->fifo_thread_run = 1;
        v->flush = 0;
        v->fifo_thread = thread_create(voodoo_fifo_thread, v);
        thread_set_event(v->wake_fifo_thread);
    }
    if (!bad) {
        /* From the card's restored registers: nothing says the PCI module's load came first. */
        if (n)
            voodoo_recalcmapping(c[0]->set);
        g_w = (int)hdr[3];
        g_h = (int)hdr[4];
        if (g_pixels)
            memset(g_pixels, 0, (size_t)FB_W * FB_H * 4);
    }
    timers_unpark();
    return bad;
}

/* ---- one card whose memory is the graphics card's VRAM (Banshee / Voodoo3 — DESIGN-P4-CLASS V6) ----
 * The VRAM travels in the VGA module; here is the card image alone, the same as above. */
unsigned long long voodoo_host_card_snap_size(void) { return sizeof(voodoo_t); }
int voodoo_host_card_save(voodoo_t *v, int (*put)(void *, const void *, uint32_t), void *ctx)
{
    static voodoo_t *img;
    if (!img && !(img = malloc(sizeof *img)))
        return -1;
    timers_park();
    card_to_rest(v);
    card_image(img, v, voodoo_host_now_us());
    const int bad = put(ctx, img, sizeof *img);
    timers_unpark();
    return bad;
}
/* Around the VGA module's VRAM write (the VRAM goes out before this card's block): before = 1 brings the engine
 * to rest — the packets still queued run, and render, into the VRAM about to be saved; under §whpx-ramfifo what the
 * guest stored goes to the engine first and the half-parsed packet's consumed words are put back — before = 0
 * poisons them again.  card_to_rest in voodoo_host_card_save then finds nothing to do. */
void voodoo_host_card_vram(voodoo_t *v, int before)
{
    if (before) {
        timers_park();
        bcore_ramfifo_sync();
        card_to_rest(v);
        timers_unpark();
    }
    osa_rf_snap_undo(v, before);
}
/* Before the VGA module loads the VRAM (it comes before this card's block): the engine of the world being left
 * must not run on into the VRAM coming in — its render threads would draw into it, and under §whpx-ramfifo its
 * FIFO thread, still inside the old world's packets, would poison the words it takes from the new ring (a load
 * over a running Q2: «bad packet» → the game's ICD faults · 12-08).  voodoo_host_card_load starts it again;
 * end = 1 (the VGA load's end, whatever happened) starts it if the card's block never came. */
void voodoo_host_card_load_fence(voodoo_t *v, int end)
{
    timers_park();
    if (!end) {
        fifo_thread_stop(v);
    } else if (!v->fifo_thread) {
        v->fifo_thread_run = 1;
        v->flush = 0;
        v->fifo_thread = thread_create(voodoo_fifo_thread, v);
        thread_set_event(v->wake_fifo_thread);
    }
    timers_unpark();
}
int voodoo_host_card_load(voodoo_t *v, int (*get)(void *, void *, uint32_t), void *ctx)
{
    static voodoo_t *img, *keep;
    if ((!img && !(img = malloc(sizeof *img))) || (!keep && !(keep = malloc(sizeof *keep))))
        return -1;
    timers_park();
    fifo_thread_stop(v);
    int bad = get(ctx, img, sizeof *img);
    if (bad) voodoo_host_snap_why = "short card image";
    if (!bad && (img->dual_tmus != v->dual_tmus || img->type != v->type)) { voodoo_host_snap_why = "card model differs"; bad = -1; }
    if (!bad) card_adopt(v, img, keep, voodoo_host_now_us());
    if (!bad) osa_rf_after_load(v);                            /* §whpx-ramfifo — VRAM came back before this block */
    v->fifo_thread_run = 1;
    v->flush = 0;
    v->fifo_thread = thread_create(voodoo_fifo_thread, v);
    thread_set_event(v->wake_fifo_thread);
    timers_unpark();
    return bad;
}

/* ---- odds and ends ---- */
/* For the recompiler's block store only. */
void *plat_mmap(size_t size, uint8_t executable)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | (executable ? PROT_EXEC : 0),
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
void plat_munmap(void *ptr, size_t size) { munmap(ptr, size); }
uint64_t plat_timer_read(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
void plat_delay_ms(uint32_t ms) { usleep(ms * 1000); }
void pclog_ex(const char *f, va_list ap) { (void)f; (void)ap; }
void pclog(const char *f, ...) { (void)f; }
void fatal(const char *f, ...)
{
    char b[256];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    voodoo_host_log(b);
}

/* ---- Banshee / Voodoo3 (vid_voodoo_banshee_core.c · _blitter.c) — still not here: ----
 * the VB screen filter (dacfilter is off). */
void     voodoo_generate_vb_filters(voodoo_t *v, int a, int b) { (void)v; (void)a; (void)b; }

/* V7 (DESIGN-P4-CLASS §4) — the card's AGP master reads: the CMDFIFO in AGP memory (`mem_readl_phys`) and the
 * agpMoveCMD host-to-card copy (`dma_bm_read`).  An AGP address inside the 82845's graphics aperture goes
 * through its GART (i845_agp_translate · GTT at ATTBASE); anything else is a system-memory address as is.
 * Guest RAM only — a read that lands outside RAM (or on an invalid GTT entry) gives 0s: the master reads
 * memory, never a device.  Runs on the FIFO thread; RAM contents are the guest's own (no locking, as with
 * the bus-master IDE copy). */
static const uint8_t *agp_ptr(uint32_t a, uint32_t *room)
{
    UINT32 p = a;
    if (i845_agp_bridge()) {
        UINT32 t;
        if (i845_agp_translate(a, &t)) p = t;
    }
    *room = 0x1000u - (p & 0xFFFu);                            /* to the end of this 4 KB page (GART granule) */
    if (!gpa_in_ram(p, 1)) return NULL;
    return guest_pages[p >> GUEST_PAGE_SHIFT] + (p & 0xFFFu);
}

/* First-use markers (one line each — V7 checks which AGP paths a driver really takes). */
static void agp_first(const char *what, uint32_t a)
{
    static volatile int said[3];
    int k = what[0] == 'C' ? 0 : what[0] == 'M' ? 1 : 2;
    if (said[k]) return;
    said[k] = 1;
    UINT32 t = a;
    BOOLEAN g = i845_agp_bridge() && i845_agp_translate(a, &t);
    serial_printf("[V3-AGP] first %a @%x%a%x\n", (UINT64)(UINTN)what, (UINT64)a,
                  (UINT64)(UINTN)(g ? " → GART → " : " (not in the aperture) = "), (UINT64)t);
}
void voodoo_host_agp_bump_seen(void) { agp_first("bump (cmdBump)", 0); }

uint32_t mem_readl_phys(uint32_t a)
{
    uint32_t room, v = 0;
    agp_first("CMDFIFO read", a);
    const uint8_t *s = agp_ptr(a, &room);
    if (s && room >= 4) { memcpy(&v, s, 4); return v; }
    for (int i = 0; i < 4; i++) {                              /* straddles a page: byte by byte */
        s = agp_ptr(a + (uint32_t)i, &room);
        v |= (uint32_t)(s ? *s : 0) << (8 * i);
    }
    return v;
}

void dma_bm_read(uint32_t a, uint8_t *d, uint32_t n, int s)
{
    (void)s;
    agp_first("Move (agpMoveCMD)", a);
    while (n) {
        uint32_t room;
        const uint8_t *src = agp_ptr(a, &room);
        uint32_t k = n < room ? n : room;
        if (src) memcpy(d, src, k); else memset(d, 0, k);
        a += k; d += k; n -= k;
    }
}

