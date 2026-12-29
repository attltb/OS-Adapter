/* §disp-t — see disp_t.h. */
#include "render/disp_t.h"
#include "tools/tsc.h"
#include "tools/serial.h"

enum { DT_PUB, DT_WIN };
enum { DT_PIC, DT_BIG };
static volatile UINT64 g_t0;                  /* tsc at the take-over · 0 = not yet */
static volatile UINT64 g_at[2][2];            /* [side][stage] tsc · 0 = not yet */
static volatile UINT32 g_done;                /* 4 bits */

void disp_t_takeover(void)
{
    if (g_t0) return;
    g_t0 = tsc_rdtsc();
    serial_printf("[disp-t] take-over · the guest's picture is timed from here (ms)\n");
}

/* lit fraction ×1000 of the used area, every 8th row / pixel — a «lit» point has a channel above 0x18 */
static UINT32 lit_permille(const surface_t *s)
{
    if (!s || !s->pixels) return 0;
    UINT32 w = s->used.w ? s->used.w : s->w, h = s->used.h ? s->used.h : s->h;
    UINT32 x0 = s->used.w ? (UINT32)s->used.x : 0, y0 = s->used.h ? (UINT32)s->used.y : 0;
    if (!w || !h) return 0;
    UINT64 n = 0, lit = 0;
    for (UINT32 y = 0; y < h; y += 8) {
        const UINT32 *row = s->pixels + (UINTN)(y0 + y) * s->stride + x0;
        for (UINT32 x = 0; x < w; x += 8) {
            UINT32 p = row[x]; n++;
            if (((p >> 16) & 0xFF) > 0x18 || ((p >> 8) & 0xFF) > 0x18 || (p & 0xFF) > 0x18) lit++;
        }
    }
    return n ? (UINT32)(lit * 1000u / n) : 0;
}

/* Black stretches: for 2 min after the take-over, a run of black frames ≥ 1 s that ends in a picture is one line with its
 * length (the first picture is often SeaBIOS' text — the user's «long blank» can come after it, e.g. XP's logo → GUI). */
#define DT_WATCH_US   120000000ull
#define DT_GAP_MIN_US 1000000ull
static void gaps(int side, UINT32 pm, UINT64 now, const surface_t *s)
{
    static UINT64 black_since[2]; static UINT32 said[2];
    if (said[side] >= 16 || tsc_to_us(now - g_t0) > DT_WATCH_US) return;
    if (!pm) { if (!black_since[side]) black_since[side] = now; return; }
    if (black_since[side]) {
        UINT64 len = tsc_to_us(now - black_since[side]);
        if (len >= DT_GAP_MIN_US) {
            said[side]++;
            serial_printf("[disp-t] %a black for %lu ms, then a picture at +%lu ms (%ux%u · %u‰ lit)\n",
                          side == DT_PUB ? "guest" : "window", len / 1000, tsc_to_us(now - g_t0) / 1000,
                          (UINT64)(s->used.w ? s->used.w : s->w), (UINT64)(s->used.h ? s->used.h : s->h), (UINT64)pm);
        }
        black_since[side] = 0;
    }
}

static void note(int side, const surface_t *s)
{
    if (!g_t0) return;
    UINT64 now0 = tsc_rdtsc();
    if (tsc_to_us(now0 - g_t0) > DT_WATCH_US && (g_done & (3u << (side * 2))) == (3u << (side * 2))) return;
    UINT32 pm = lit_permille(s);
    gaps(side, pm, now0, s);
    if (!pm || (g_done & (3u << (side * 2))) == (3u << (side * 2))) return;
    UINT64 now = now0;
    static const char *const who[2] = { "guest published", "window shows" };
    static const char *const what[2] = { "a picture", "a big picture (≥ 30 %)" };
    for (int st = DT_PIC; st <= DT_BIG; st++) {
        UINT32 bit = 1u << (side * 2 + st);
        if (g_done & bit) continue;
        if (st == DT_BIG && pm < 300) continue;
        if (__atomic_fetch_or(&g_done, bit, __ATOMIC_ACQ_REL) & bit) continue;
        g_at[side][st] = now;
        UINT64 ms = tsc_to_us(now - g_t0) / 1000;
        UINT64 lag = 0;
        if (side == DT_WIN && g_at[DT_PUB][st]) lag = tsc_to_us(now - g_at[DT_PUB][st]) / 1000;
        serial_printf("[disp-t] %a %a: +%lu ms (%ux%u · %u‰ lit)%a\n", who[side], what[st], ms,
                      (UINT64)(s->used.w ? s->used.w : s->w), (UINT64)(s->used.h ? s->used.h : s->h), (UINT64)pm,
                      lag > 500 ? " ★ the window trails the guest" : "");
        if (side == DT_WIN && lag > 500) serial_printf("[disp-t]   ★ %lu ms after the guest published it\n", lag);
    }
}

void disp_t_publish(const surface_t *s) { note(DT_PUB, s); }
void disp_t_flush(const surface_t *s)   { note(DT_WIN, s); }
