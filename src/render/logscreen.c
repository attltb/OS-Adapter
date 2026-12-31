/* logscreen.c — the Host Log on the machine's own screen (logscreen.h). */
#include <stdlib.h>
#include <string.h>
#include "render/logscreen.h"
#include "render/logcon.h"
#include "render/fb.h"
#include "render/gl_postfx.h"
#include "tools/serial.h"

static volatile int g_open;
static volatile int g_scroll;            /* pages asked for since the last frame */
static volatile int g_live;              /* back to the newest line */
static volatile UINT32 g_scroll_gen;

/* presenter only */
static logcon_t *g_con;
static surface_t g_s;                    /* fb.width x fb.height */
static UINT32    g_y0, g_y1;             /* rows changed by this update */
static UINT32   *g_shown_in;             /* the framebuffer the whole picture was last copied into */

__attribute__((weak)) UINT32 fb_display_width_mm(void) { return 0; }

BOOLEAN logscreen_active(void) { return __atomic_load_n(&g_open, __ATOMIC_ACQUIRE) ? TRUE : FALSE; }
void logscreen_open(void)
{
    __atomic_store_n(&g_live, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_open, 1, __ATOMIC_RELEASE);
}
void logscreen_close(void) { __atomic_store_n(&g_open, 0, __ATOMIC_RELEASE); }

void logscreen_scroll(INT32 pages)
{
    __atomic_fetch_add(&g_scroll, pages, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&g_scroll_gen, 1, __ATOMIC_ACQ_REL);
}
void logscreen_live(void)
{
    __atomic_store_n(&g_scroll, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_live, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_scroll_gen, 1, __ATOMIC_ACQ_REL);
}

UINT64 logscreen_token(void)
{
    const char *b; const UINT8 *s; UINT32 head, used;
    serial_log_get(&b, &s, &head, &used);
    return (((UINT64)head << 32) ^ ((UINT64)used << 8)) + (UINT64)logcon_prompt_gen() * 1000003u
         + (UINT64)__atomic_load_n(&g_scroll_gen, __ATOMIC_ACQUIRE) * 7919u + 1u;
}

static void drop(void)
{
    if (g_con) logcon_free(g_con);
    free(g_s.pixels);
    memset(&g_s, 0, sizeof g_s);
    g_con = NULL; g_shown_in = NULL;
}

static void row_out(void *ctx, UINT32 y, const UINT32 *row, UINT32 w)
{
    (void)ctx;
    memcpy(g_s.pixels + (size_t)y * g_s.stride, row, (size_t)w * sizeof(UINT32));
    if (y < g_y0) g_y0 = y;
    if (y + 1 > g_y1) g_y1 = y + 1;
}

static void put_rows(const surface_t *from, UINT32 y0, UINT32 y1)
{
    for (UINT32 y = y0; y < y1; y++) {
        const UINT32 *s = from->pixels + (size_t)y * from->stride;
        UINT32 *d = fb.draw + (size_t)y * fb.draw_stride;
        if (!fb.swap_rb) memcpy(d, s, (size_t)fb.width * sizeof(UINT32));
        else for (UINT32 x = 0; x < fb.width; x++)
            d[x] = (s[x] & 0x00FF00u) | ((s[x] >> 16) & 0xFFu) | ((s[x] & 0xFFu) << 16);
    }
}
void logscreen_redraw(void) { g_shown_in = NULL; }
void logscreen_put(surface_t *s)
{
    g_shown_in = NULL;
    if (gl_postfx_active()) { gl_postfx_draw_plain(s, fb.width, fb.height); return; }
    put_rows(s, 0, fb.height);
    fb_dirty_mark(0, fb.height);
}

BOOLEAN logscreen_present(void)
{
    if (!fb.width || !fb.height) return FALSE;
    if (g_con && (g_s.w != fb.width || g_s.h != fb.height)) drop();       /* another monitor · the window's new size */
    if (!g_con) {
        g_con = logcon_new(fb.width, fb.height, fb_display_width_mm());
        g_s.pixels = calloc((size_t)fb.width * fb.height, sizeof(UINT32));
        if (!g_con || !g_s.pixels) { drop(); return FALSE; }
        g_s.w = g_s.stride = g_s.used.w = fb.width;
        g_s.h = g_s.used.h = fb.height;
    }
    if (__atomic_exchange_n(&g_live, 0, __ATOMIC_ACQ_REL)) logcon_scroll(g_con, 0);
    int pages = __atomic_exchange_n(&g_scroll, 0, __ATOMIC_ACQ_REL);
    if (pages) logcon_scroll(g_con, pages);

    g_y0 = fb.height; g_y1 = 0;
    logcon_update(g_con, row_out, NULL);

    if (gl_postfx_active()) {
        gl_postfx_draw_plain(&g_s, fb.width, fb.height);
        g_shown_in = NULL;
        return TRUE;
    }
    if (g_shown_in != fb.draw) { g_y0 = 0; g_y1 = fb.height; g_shown_in = fb.draw; }
    put_rows(&g_s, g_y0, g_y1);
    if (g_y1 > g_y0) fb_dirty_mark(g_y0, g_y1 - g_y0);
    return TRUE;
}

BOOLEAN logscreen_retire(void)
{
    if (!g_con) return FALSE;
    drop();
    return TRUE;
}

surface_t *logscreen_surface(void) { return logscreen_active() && g_con ? &g_s : NULL; }
