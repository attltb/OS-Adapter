/*
 * ui_toast.c — Non-modal transient notification.  See ui_toast.h.
 */

#include "ui/ui_toast.h"
#include "ui/ui_draw.h"
#include "ui/ui_gfx.h"
#include "render/surface.h"
#include "tools/timer.h"
#include <string.h>

#define TOAST_MAX_LEN     200         /* wraps at the screen width */
#define TOAST_MAX_ROWS    4
#define TOAST_TTL_US      3000000ULL  /* 3 seconds */

static struct {
    BOOLEAN visible;
    char    message[TOAST_MAX_LEN + 1];
    UINT32  length;
    int     timer_handle;    /* host timer, one-shot (콜백이 자기 해지) */
} toast = { .timer_handle = -1 };

static UINT32 copy_ascii(char *dst, UINT32 dst_cap, const char *src)
{
    UINT32 n = 0;
    for (const char *p = src; *p && n < dst_cap; p++)
        dst[n++] = *p;
    dst[n] = 0;
    return n;
}

/* TTL 만료 콜백.  host clock 이라 pause 중에도 정상 fire. */
static void toast_expire_cb(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;
    toast.visible = FALSE;
    if (toast.timer_handle >= 0) {
        timer_unregister(toast.timer_handle);
        toast.timer_handle = -1;
    }
}

void ui_toast_show(const char *msg)
{
    if (!msg) return;

    toast.length = copy_ascii(toast.message, TOAST_MAX_LEN, msg);
    if (toast.length == 0) {
        toast.visible = FALSE;
        return;
    }

    toast.visible = TRUE;

    /* 재-show 시 이전 타이머 리셋 — TTL 을 새로 시작. */
    if (toast.timer_handle >= 0) {
        timer_unregister(toast.timer_handle);
        toast.timer_handle = -1;
    }
    toast.timer_handle = timer_register_host(toast_expire_cb, NULL,
                                             TOAST_TTL_US);
}

void ui_toast_tick(void)
{
    /* 호환용 no-op — 만료는 host 타이머 콜백으로 처리한다.
     * present_tick 이 매 프레임 호출해도 문제없다. */
}

/* The next row of p, at most max cells, cut at a space when there is one: its length; *next = where the row after it starts. */
static UINT32 toast_row(const char *p, UINT32 max, const char **next)
{
    UINT32 n = ui_utf8_fit(p, max, NULL);
    if (p[n]) {
        UINT32 s = n;
        while (s > 0 && p[s] != ' ') s--;
        if (s > 0) n = s;
    }
    *next = p + n;
    while (**next == ' ') (*next)++;
    return n;
}

BOOLEAN ui_toast_is_visible(void)
{
    return toast.visible;
}

rect_t ui_toast_draw_onto(surface_t *out)
{
    rect_t empty = {0, 0, 0, 0};
    if (!toast.visible || !out || !out->pixels || toast.length == 0)
        return empty;
    if (out->used.w == 0 || out->used.h == 0) return empty;

    /* Layout: 하단 좌측.  내부 폭 = length + 2 (좌우 1 cell padding).
     * 높이 = 줄 수 (화면 폭에서 나눔).  하단 shadow 를 위해 바닥에서 한 cell 위 여유. */
    const UINT32 rows = out->used.h / UI_CELL_H, cols = out->used.w / UI_CELL_W;
    if (rows < 2 || cols < 12) return empty;
    char line[TOAST_MAX_ROWS][TOAST_MAX_LEN + 1];
    UINT32 cw = 0, ch = 0;
    for (const char *p = toast.message, *next; *p && ch < TOAST_MAX_ROWS && ch + 1 < rows; p = next) {
        const UINT32 n = toast_row(p, cols - 4, &next);          /* the margin, a cell of padding on both sides, the shadow */
        if (n == 0) break;
        memcpy(line[ch], p, n);
        line[ch][n] = 0;
        const UINT32 w = ui_strwidth_cells(line[ch]) + 2;
        if (w > cw) cw = w;
        ch++;
    }
    if (ch == 0) return empty;

    UINT32 cx = 1;                 /* 좌측 margin 한 cell */
    UINT32 cy = rows - ch - 1;     /* 바닥에서 shadow 만큼 위 */

    UINT32 px = cx * UI_CELL_W;
    UINT32 py = cy * UI_CELL_H;
    UINT32 pw = cw * UI_CELL_W;
    UINT32 ph = ch * UI_CELL_H;

    /* Drop shadow: 박스 우측 + 하단에 darker 블록. */
    ui_fill_rect(out, px + UI_CELL_W / 2, py + ph,
                 pw, UI_CELL_H / 2, CGA_DARK_GRAY);
    ui_fill_rect(out, px + pw, py + UI_CELL_H / 2,
                 UI_CELL_W / 2, ph, CGA_DARK_GRAY);

    /* 본체 파란 배경 */
    ui_fill_rect(out, px, py, pw, ph, CGA_BLUE);

    /* 텍스트 — 좌측 1 cell padding 이후부터 */
    for (UINT32 i = 0; i < ch; i++) ui_draw_string(out, cx + 1, cy + i, line[i], CGA_WHITE, CGA_BLUE);

    /* 그린 영역 (본체 + shadow). */
    rect_t r = { px, py, pw + UI_CELL_W / 2, ph + UI_CELL_H / 2 };
    return r;
}

/* §post-overlay-token — see ui_modal_state_token().  The toast is the one
 * post-compositor element that changes on its OWN, without input: the TTL timer
 * flips it invisible.  So a gate that only watched input events would leave a
 * dismissed toast burned on the screen. */
UINT64 ui_toast_state_token(void)
{
    if (!toast.visible)
        return 0;
    UINT64 t = 1 + (UINT64)toast.length;
    for (UINT32 i = 0; i < toast.length && i < TOAST_MAX_LEN; i++)
        t = t * 131 + (UINT64)(UINT8)toast.message[i];
    return t;
}

/* ---- Volume bar (ui_toast.h) ---- */
#define VOLBAR_TTL_US  1500000ULL
#define VOLBAR_SEGS    20            /* one = HOST_VOL_STEP (5 %) */

static struct {
    UINT32 state;                    /* 0 = hidden · else 1 + percent + (muted ? 256 : 0) — one word: the input
                                      * thread writes it, the presenter reads it */
    int    timer;
} volbar = { .timer = -1 };

static void volbar_expire_cb(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    __atomic_store_n(&volbar.state, 0, __ATOMIC_RELEASE);
    if (volbar.timer >= 0) { timer_unregister(volbar.timer); volbar.timer = -1; }
}

void ui_volbar_show(UINT32 percent, BOOLEAN muted)
{
    if (percent > 100) percent = 100;
    __atomic_store_n(&volbar.state, 1 + percent + (muted ? 256u : 0u), __ATOMIC_RELEASE);
    if (volbar.timer >= 0) timer_unregister(volbar.timer);
    volbar.timer = timer_register_host(volbar_expire_cb, NULL, VOLBAR_TTL_US);
}

UINT64 ui_volbar_state_token(void) { return __atomic_load_n(&volbar.state, __ATOMIC_ACQUIRE); }

rect_t ui_volbar_draw_onto(surface_t *out)
{
    rect_t empty = {0, 0, 0, 0};
    const UINT32 st = __atomic_load_n(&volbar.state, __ATOMIC_ACQUIRE);
    if (!st || !out || !out->pixels) return empty;
    const BOOLEAN muted = (st - 1) >= 256;
    const UINT32  pct   = (st - 1) & 255;

    /* 280 px wide at scale 1 — a 320-pixel mode holds it; larger pictures get it in whole multiples, about a third
     * of the width, so it looks the same size on the monitor whatever mode the guest is in. */
    const UINT32 W = 280, H = 28;
    UINT32 k = out->used.w / 640;
    if (k < 1) k = 1;
    if (out->used.w < W * k + 4 || out->used.h < 2 * H * k) return empty;
    const INT32 kk = (INT32)k;
    const INT32 x = (INT32)(out->used.w - W * k) / 2;
    const INT32 y = (INT32)(out->used.h - H * k) - (INT32)(out->used.h / 12);

    ui_gfx_blend_rect(out, x, y, (INT32)W * kk, (INT32)H * kk, CGA_BLUE, 255);
    ui_gfx_frame(out, x, y, (INT32)W * kk, (INT32)H * kk, k, CGA_WHITE, 255);
    ui_text_style_t t = { .fg = muted ? CGA_YELLOW : CGA_WHITE, .scale = k };
    ui_gfx_text(out, x + 10 * kk, y + 6 * kk, muted ? "Muted" : "Volume", &t);
    /* muted: the bar keeps the place the sound comes back to, unlit */
    const UINT32 lit = (pct * VOLBAR_SEGS + 50) / 100;
    for (UINT32 i = 0; i < VOLBAR_SEGS; i++)
        ui_gfx_blend_rect(out, x + (68 + 8 * (INT32)i) * kk, y + 8 * kk, 7 * kk, 12 * kk,
                          i >= lit ? CGA_DARK_GRAY : muted ? CGA_LIGHT_GRAY : CGA_LIGHT_CYAN, 255);
    char n[8]; UINT32 c = 0;                                   /* right-aligned «  5 %» */
    n[c++] = pct >= 100 ? '1' : ' ';
    n[c++] = pct >= 10 ? (char)('0' + pct / 10 % 10) : ' ';
    n[c++] = (char)('0' + pct % 10);
    n[c++] = '%'; n[c] = 0;
    ui_gfx_text(out, x + 238 * kk, y + 6 * kk, n, &t);

    rect_t r = { (UINT32)x, (UINT32)y, W * k, H * k };
    return r;
}
