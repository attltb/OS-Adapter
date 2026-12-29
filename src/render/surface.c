/*
 * surface.c — 32bpp RGB888 surface primitive.
 *
 * surface 의 픽셀 포맷은 0x00RRGGBB 고정. GOP 의 swap_rb 변환은
 * postfx 가 blit 단계에서 수행하므로 surface 에 쓸 때는 변환이 없다.
 */

#include "render/surface.h"

static inline UINT32 rect_right(const rect_t *r) { return r->x + r->w; }
static inline UINT32 rect_bottom(const rect_t *r) { return r->y + r->h; }

static void rect_union(rect_t *dst, UINT32 x, UINT32 y, UINT32 w, UINT32 h)
{
    if (w == 0 || h == 0) return;

    if (dst->w == 0 || dst->h == 0) {
        dst->x = x;
        dst->y = y;
        dst->w = w;
        dst->h = h;
        return;
    }

    UINT32 x0 = (dst->x < x) ? dst->x : x;
    UINT32 y0 = (dst->y < y) ? dst->y : y;
    UINT32 x1 = (rect_right(dst)  > x + w) ? rect_right(dst)  : x + w;
    UINT32 y1 = (rect_bottom(dst) > y + h) ? rect_bottom(dst) : y + h;
    dst->x = x0;
    dst->y = y0;
    dst->w = x1 - x0;
    dst->h = y1 - y0;
}

void surface_clear(surface_t *s, UINT32 color)
{
    if (!s || !s->pixels) return;
    for (UINT32 y = 0; y < s->h; y++) {
        UINT32 *row = s->pixels + y * s->stride;
        for (UINT32 x = 0; x < s->w; x++)
            row[x] = color;
    }
    s->dirty.x = 0;
    s->dirty.y = 0;
    s->dirty.w = s->w;
    s->dirty.h = s->h;
}

void surface_dirty_mark(surface_t *s, UINT32 y, UINT32 h)
{
    if (!s) return;
    /* 전체 가로 폭을 포함하도록 union (현재 렌더러들의 관례와 동치) */
    rect_union(&s->dirty, 0, y, s->w, h);
}

void surface_dirty_mark_rect(surface_t *s, UINT32 x, UINT32 y,
                             UINT32 w, UINT32 h)
{
    if (!s || w == 0 || h == 0) return;
    /* Clip to surface bounds first to avoid pathological rect overflow. */
    if (x >= s->w || y >= s->h) return;
    if (x + w > s->w) w = s->w - x;
    if (y + h > s->h) h = s->h - y;
    rect_union(&s->dirty, x, y, w, h);
}

void surface_set_used(surface_t *s, UINT32 w, UINT32 h)
{
    if (!s) return;
    s->used.x = 0;
    s->used.y = 0;
    s->used.w = (w > s->w) ? s->w : w;
    s->used.h = (h > s->h) ? s->h : h;
}

void surface_dirty_reset(surface_t *s)
{
    if (!s) return;
    s->dirty.x = 0;
    s->dirty.y = 0;
    s->dirty.w = 0;
    s->dirty.h = 0;
}
