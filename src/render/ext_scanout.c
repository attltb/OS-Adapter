/*
 * ext_scanout.c — the external (host GPU) scanout board between the virgl thread and the presenter (§v3d).
 * See ext_scanout.h.
 */
#include "render/ext_scanout.h"
#include "tools/tsc.h"
#include <pthread.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static ext_scanout_t   g_s = { .fd = -1 };
static ext_cursor_t    g_c;
static UINT32          g_gen;
static volatile UINT64 g_shown_tsc;          /* last frame the presenter drew from the buffer */
static volatile UINT64 g_live_tsc;           /* last guest frame rendered from this scanout */

void ext_scanout_note_rendered(void) { __atomic_store_n(&g_live_tsc, tsc_rdtsc(), __ATOMIC_RELAXED); }

void ext_scanout_set(const ext_scanout_t *s)
{
    pthread_mutex_lock(&g_mx);
    if (g_s.fd >= 0) close(g_s.fd);
    if (s && s->fd >= 0) { g_s = *s; g_s.gen = ++g_gen; }
    else { memset(&g_s, 0, sizeof g_s); g_s.fd = -1; g_s.gen = ++g_gen; }
    pthread_mutex_unlock(&g_mx);
    if (!s || s->fd < 0) __atomic_store_n(&g_shown_tsc, 0, __ATOMIC_RELAXED);
}

void ext_scanout_cursor(const UINT32 *argb64, UINT32 hx, UINT32 hy, INT32 x, INT32 y, BOOLEAN update, BOOLEAN on)
{
    pthread_mutex_lock(&g_mx);
    g_c.x = x; g_c.y = y;
    if (update) {
        g_c.on = on && argb64 != NULL; g_c.hx = hx; g_c.hy = hy; g_c.gen++;
        if (argb64) memcpy(g_c.argb, argb64, sizeof g_c.argb);
    }
    pthread_mutex_unlock(&g_mx);
}

BOOLEAN ext_scanout_get(UINT32 have_gen, ext_scanout_t *s)
{
    BOOLEAN ok;
    UINT64 live = __atomic_load_n(&g_live_tsc, __ATOMIC_RELAXED);
    if (!live || tsc_to_us(tsc_rdtsc() - live) >= 100000u) return FALSE;
    pthread_mutex_lock(&g_mx);
    ok = g_s.fd >= 0;
    if (ok) {
        *s = g_s;
        s->fd = (g_s.gen != have_gen) ? dup(g_s.fd) : -1;
        if (g_s.gen != have_gen && s->fd < 0) ok = FALSE;
    }
    pthread_mutex_unlock(&g_mx);
    return ok;
}

BOOLEAN ext_scanout_get_cursor(UINT32 have_gen, ext_cursor_t *c)
{
    BOOLEAN changed;
    pthread_mutex_lock(&g_mx);
    changed = g_c.gen != have_gen;
    if (changed) *c = g_c;
    else { c->x = g_c.x; c->y = g_c.y; c->on = g_c.on; c->hx = g_c.hx; c->hy = g_c.hy; }
    pthread_mutex_unlock(&g_mx);
    return changed;
}

void ext_scanout_mark_shown(void) { __atomic_store_n(&g_shown_tsc, tsc_rdtsc(), __ATOMIC_RELAXED); }
void ext_scanout_mark_unshown(void) { __atomic_store_n(&g_shown_tsc, 0, __ATOMIC_RELAXED); }

BOOLEAN ext_scanout_shown(void)
{
    UINT64 t = __atomic_load_n(&g_shown_tsc, __ATOMIC_RELAXED);
    return t && tsc_to_us(tsc_rdtsc() - t) < 100000u;
}

#include "tools/vidcap.h"
#include "render/gl_postfx.h"
BOOLEAN ext_scanout_cpu_full(void) { return vidcap_active() || gl_postfx_verify_enabled(); }
