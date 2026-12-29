/*
 * scale_geom.c — display policy → dst rect + CRT dim factors.
 *
 * postfx.c 에서 뽑아낸 것.  근거 주석은 scale_geom.h 참조.
 */

#include "render/scale_geom.h"

static UINT32 cap_max_factor(scale_cap_t c)
{
    switch (c) {
    case SCALE_CAP_1X: return 1;
    case SCALE_CAP_2X: return 2;
    case SCALE_CAP_3X: return 3;
    case SCALE_CAP_4X: return 4;
    case SCALE_CAP_AUTO:
    default:           return 0;   /* 0 = no cap */
    }
}

void scale_geom_dst_rect(stretch_mode_t mode, scale_cap_t cap,
                         UINT32 uw, UINT32 uh,
                         UINT32 fbw, UINT32 fbh,
                         UINT32 *off_x, UINT32 *off_y,
                         UINT32 *dw, UINT32 *dh)
{
    switch (mode) {
    case STRETCH_MODE_STRETCH:
        *dw = fbw; *dh = fbh; *off_x = 0; *off_y = 0;
        return;
    case STRETCH_MODE_FIT: {
        UINT64 by_w = (UINT64)fbw * uh;
        UINT64 by_h = (UINT64)fbh * uw;
        if (by_w <= by_h) {
            *dw = fbw;
            *dh = (UINT32)((UINT64)fbw * uh / uw);
        } else {
            *dh = fbh;
            *dw = (UINT32)((UINT64)fbh * uw / uh);
        }
        if (*dw > fbw) *dw = fbw;
        if (*dh > fbh) *dh = fbh;
        *off_x = (fbw - *dw) / 2;
        *off_y = (fbh - *dh) / 2;
        return;
    }
    case STRETCH_MODE_INTEGER:
    default: {
        UINT32 sx = fbw / uw;
        UINT32 sy = fbh / uh;
        UINT32 s  = (sx < sy) ? sx : sy;
        if (s < 1) {
            /* Guest exceeds the display in at least one axis (e.g. a
             * 1280x1024 guest on a 1280x800 panel) — integer *up*scaling is
             * impossible.  Fall back to FIT (aspect-preserving downscale).
             * Forcing s=1 here would set dw/dh larger than the fb and then
             * underflow off_x/off_y = (fb - dst)/2 in UINT32 to a huge value,
             * making the blit write far out of bounds → host VMM crash. */
            scale_geom_dst_rect(STRETCH_MODE_FIT, cap, uw, uh, fbw, fbh,
                                off_x, off_y, dw, dh);
            return;
        }
        UINT32 cm = cap_max_factor(cap);
        if (cm && s > cm) s = cm;
        *dw = uw * s;
        *dh = uh * s;
        *off_x = (fbw - *dw) / 2;
        *off_y = (fbh - *dh) / 2;
        return;
    }
    }
}

UINT16 scale_geom_scanline_dim(crt_strength_t s)
{
    switch (s) {
    case CRT_STRENGTH_LIGHT:  return 224;
    case CRT_STRENGTH_MEDIUM: return 192;
    case CRT_STRENGTH_STRONG: return 160;
    case CRT_STRENGTH_OFF:
    default:                  return 256;
    }
}

UINT16 scale_geom_mask_dim(crt_strength_t s)
{
    switch (s) {
    case CRT_STRENGTH_LIGHT:  return 232;
    case CRT_STRENGTH_MEDIUM: return 208;
    case CRT_STRENGTH_STRONG: return 184;
    case CRT_STRENGTH_OFF:
    default:                  return 256;
    }
}

/* §mouse-host — one 64-bit word per axis (used << 32 | drawn) so a reader never mixes two frames' halves of an axis. */
static volatile UINT64 g_view_x, g_view_y;
void scale_geom_publish_view(UINT32 uw, UINT32 uh, UINT32 dw, UINT32 dh)
{
    __atomic_store_n(&g_view_x, (UINT64)uw << 32 | dw, __ATOMIC_RELAXED);
    __atomic_store_n(&g_view_y, (UINT64)uh << 32 | dh, __ATOMIC_RELAXED);
}
BOOLEAN scale_geom_view(UINT32 *uw, UINT32 *uh, UINT32 *dw, UINT32 *dh)
{
    UINT64 x = __atomic_load_n(&g_view_x, __ATOMIC_RELAXED), y = __atomic_load_n(&g_view_y, __ATOMIC_RELAXED);
    *uw = (UINT32)(x >> 32); *dw = (UINT32)x; *uh = (UINT32)(y >> 32); *dh = (UINT32)y;
    return *uw && *dw && *uh && *dh;
}
