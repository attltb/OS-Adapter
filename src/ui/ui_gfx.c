/*
 * ui_gfx.c — free-pixel drawing (ui_gfx.h): blend · frame · gradient · shadowed
 * text · PNG images.  Glyphs come from ui_draw (ui_glyph_bits), so the Manager
 * speaks the same fonts as the rest of the UI.
 */

#include "ui/ui_gfx.h"
#include "ui/ui_draw.h"
#include "tools/png.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- helpers ---------------------------------------------------------- */

/* Clip (x, y, w, h) to s; FALSE when nothing is left. */
static BOOLEAN clip(const surface_t *s, INT32 *x, INT32 *y, INT32 *w, INT32 *h)
{
    if (!s || !s->pixels || *w <= 0 || *h <= 0) return FALSE;
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > (INT32)s->w) *w = (INT32)s->w - *x;
    if (*y + *h > (INT32)s->h) *h = (INT32)s->h - *y;
    return *w > 0 && *h > 0;
}

/* (v + 128) / 255 without a divide, exact for v in 0..255*255. */
static inline UINT32 div255(UINT32 v) { v += 128; return (v + (v >> 8)) >> 8; }

/* rgb over dst at alpha a (0..255).  dst's sentinel byte is dropped. */
static inline UINT32 blend(UINT32 dst, UINT32 rgb, UINT32 a)
{
    if (a >= 255) return rgb & 0xFFFFFFu;
    if (a == 0)   return dst & 0xFFFFFFu;
    UINT32 na = 255 - a;
    UINT32 r = div255(((rgb >> 16) & 0xFF) * a + ((dst >> 16) & 0xFF) * na);
    UINT32 g = div255(((rgb >>  8) & 0xFF) * a + ((dst >>  8) & 0xFF) * na);
    UINT32 b = div255(( rgb        & 0xFF) * a + ( dst        & 0xFF) * na);
    return (r << 16) | (g << 8) | b;
}

/* ---- fills ------------------------------------------------------------ */

void ui_gfx_blend_rect(surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
                       UINT32 rgb, UINT32 alpha)
{
    if (!clip(s, &x, &y, &w, &h) || alpha == 0) return;
    for (INT32 r = 0; r < h; r++) {
        UINT32 *row = s->pixels + (UINTN)(y + r) * s->stride + x;
        if (alpha >= 255) for (INT32 c = 0; c < w; c++) row[c] = rgb & 0xFFFFFFu;
        else              for (INT32 c = 0; c < w; c++) row[c] = blend(row[c], rgb, alpha);
    }
}

void ui_gfx_frame(surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h, UINT32 t,
                  UINT32 rgb, UINT32 alpha)
{
    INT32 k = (INT32)t;
    if (k <= 0 || w <= 0 || h <= 0) return;
    if (2 * k >= w || 2 * k >= h) { ui_gfx_blend_rect(s, x, y, w, h, rgb, alpha); return; }
    ui_gfx_blend_rect(s, x, y, w, k, rgb, alpha);                 /* top */
    ui_gfx_blend_rect(s, x, y + h - k, w, k, rgb, alpha);         /* bottom */
    ui_gfx_blend_rect(s, x, y + k, k, h - 2 * k, rgb, alpha);     /* left */
    ui_gfx_blend_rect(s, x + w - k, y + k, k, h - 2 * k, rgb, alpha); /* right */
}

void ui_gfx_vgradient(surface_t *s, INT32 x, INT32 y, INT32 w, INT32 h,
                      UINT32 top, UINT32 bottom)
{
    INT32 y0 = y, h0 = h;
    if (!clip(s, &x, &y, &w, &h)) return;
    for (INT32 r = 0; r < h; r++) {
        UINT32 a = h0 > 1 ? (UINT32)((y + r - y0) * 255 / (h0 - 1)) : 0;
        UINT32 c = blend(top, bottom, a);
        UINT32 *row = s->pixels + (UINTN)(y + r) * s->stride + x;
        for (INT32 i = 0; i < w; i++) row[i] = c;
    }
}

/* ---- text ------------------------------------------------------------- */

/* One glyph's set pixels as scale×scale blocks. */
static void plot_glyph(surface_t *s, INT32 x, INT32 y, UINT32 cp, UINT32 scale,
                       UINT32 rgb, UINT32 alpha)
{
    UINT32 gw;
    const UINT8 *g = ui_glyph_bits(cp, &gw);
    INT32 k = (INT32)scale;
    for (UINT32 row = 0; row < UI_GFX_GLYPH_H; row++) {
        UINT32 bits = gw == 16 ? ((UINT32)g[row * 2] << 8) | g[row * 2 + 1] : g[row];
        if (!bits) continue;
        for (UINT32 col = 0; col < gw; col++) {
            if (!((bits >> (gw - 1 - col)) & 1)) continue;
            /* run of set pixels → one rect */
            UINT32 end = col;
            while (end + 1 < gw && ((bits >> (gw - 2 - end)) & 1)) end++;
            ui_gfx_blend_rect(s, x + (INT32)col * k, y + (INT32)row * k,
                              (INT32)(end - col + 1) * k, k, rgb, alpha);
            col = end;
        }
    }
}

static UINT32 text_pass(surface_t *s, INT32 x, INT32 y, const char *str, UINT32 scale,
                        UINT32 rgb, UINT32 alpha)
{
    const unsigned char *p = (const unsigned char *)str;
    INT32 px = x, prev = x;
    while (*p) {
        UINT32 cp;
        p += ui_next_cp(p, &cp);
        if (ui_cp_is_combining(cp)) {
            if (s) plot_glyph(s, prev, y, cp, scale, rgb, alpha);
            continue;
        }
        if (cp == 0x2026) {                     /* … — three dots here, not the cell UI's one-cell · */
            UINT32 w3 = text_pass(s, px, y, "...", scale, rgb, alpha);
            prev = px;
            px += (INT32)w3;
            continue;
        }
        UINT32 gw;
        (void)ui_glyph_bits(cp, &gw);
        if (s) plot_glyph(s, px, y, cp, scale, rgb, alpha);
        prev = px;
        px += (INT32)(gw * scale);
    }
    return (UINT32)(px - x);
}

UINT32 ui_gfx_text_width(const char *str, UINT32 scale)
{
    return str ? text_pass(NULL, 0, 0, str, scale ? scale : 1, 0, 0) : 0;
}

UINT32 ui_gfx_text(surface_t *s, INT32 x, INT32 y, const char *str,
                   const ui_text_style_t *st)
{
    if (!str || !st) return 0;
    UINT32 k = st->scale ? st->scale : 1;
    if (st->shadow_alpha) {
        INT32 dx = st->shadow_dx, dy = st->shadow_dy;
        if (!dx && !dy) dx = dy = 1;
        text_pass(s, x + dx * (INT32)k, y + dy * (INT32)k, str, k, st->shadow, st->shadow_alpha);
    }
    return text_pass(s, x, y, str, k, st->fg, st->alpha ? st->alpha : 255);
}

/* ---- images ----------------------------------------------------------- */

void ui_image_free(ui_image_t *im)
{
    if (!im) return;
    free(im->px);
    im->px = NULL;
    im->w = im->h = 0;
}

EFI_STATUS ui_image_load_png(const char *host_path, ui_image_t *out)
{
    if (!host_path || !out) return EFI_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    FILE *f = fopen(host_path, "rb");
    if (!f) return EFI_NOT_FOUND;
    EFI_STATUS st = EFI_LOAD_ERROR;
    UINT8 *raw = NULL;
    long n = (fseek(f, 0, SEEK_END) == 0) ? ftell(f) : -1;
    if (n > 0 && n <= 64L * 1024 * 1024 && fseek(f, 0, SEEK_SET) == 0
        && (raw = malloc((size_t)n)) && fread(raw, 1, (size_t)n, f) == (size_t)n) {
        void *rgba = NULL;
        UINT32 w = 0, h = 0;
        png_release();
        if (!EFI_ERROR(png_decode_rgba(raw, (UINTN)n, &rgba, &w, &h)) && w && h
            && (out->px = malloc((size_t)w * h * 4))) {
            const UINT8 *q = rgba;
            for (UINTN i = 0; i < (UINTN)w * h; i++, q += 4)
                out->px[i] = ((UINT32)q[3] << 24) | ((UINT32)q[0] << 16) | ((UINT32)q[1] << 8) | q[2];
            out->w = w; out->h = h;
            st = EFI_SUCCESS;
        }
        png_release();
    }
    free(raw);
    fclose(f);
    return st;
}

/* Bilinear sample of src at 16.16 fixed (fx, fy), channels incl. alpha. */
static UINT32 sample(const ui_image_t *src, UINT32 fx, UINT32 fy)
{
    UINT32 x0 = fx >> 16, y0 = fy >> 16;
    UINT32 x1 = x0 + 1 < src->w ? x0 + 1 : x0, y1 = y0 + 1 < src->h ? y0 + 1 : y0;
    UINT32 ax = (fx >> 8) & 0xFF, ay = (fy >> 8) & 0xFF;
    UINT32 p00 = src->px[(UINTN)y0 * src->w + x0], p01 = src->px[(UINTN)y0 * src->w + x1];
    UINT32 p10 = src->px[(UINTN)y1 * src->w + x0], p11 = src->px[(UINTN)y1 * src->w + x1];
    UINT32 out = 0;
    for (UINT32 sh = 0; sh < 32; sh += 8) {
        UINT32 a = (p00 >> sh) & 0xFF, b = (p01 >> sh) & 0xFF;
        UINT32 c = (p10 >> sh) & 0xFF, d = (p11 >> sh) & 0xFF;
        UINT32 top = a * (256 - ax) + b * ax, bot = c * (256 - ax) + d * ax;
        out |= (((top * (256 - ay) + bot * ay) >> 16) & 0xFF) << sh;
    }
    return out;
}

EFI_STATUS ui_image_resample_cover(const ui_image_t *src, UINT32 w, UINT32 h,
                                   ui_image_t *out)
{
    if (!src || !src->px || !src->w || !src->h || !w || !h || !out)
        return EFI_INVALID_PARAMETER;
    memset(out, 0, sizeof *out);
    if (!(out->px = malloc((size_t)w * h * 4))) return EFI_OUT_OF_RESOURCES;
    out->w = w; out->h = h;
    /* The source window that keeps the aspect: crop whichever side overflows. */
    UINT64 cw = src->w, ch = src->h;
    if ((UINT64)src->w * h > (UINT64)src->h * w) cw = (UINT64)src->h * w / h;
    else                                          ch = (UINT64)src->w * h / w;
    if (!cw) cw = 1;
    if (!ch) ch = 1;
    UINT64 ox = (src->w - cw) / 2, oy = (src->h - ch) / 2;
    /* Pixel centres: src = o + (d + 0.5) * c / dim - 0.5, in 16.16. */
    for (UINT32 dy = 0; dy < h; dy++) {
        INT64 fy = (INT64)(((oy << 16) + (((UINT64)dy * 2 + 1) * ch << 16) / (2 * h))) - 0x8000;
        if (fy < 0) fy = 0;
        if (fy > (INT64)(src->h - 1) << 16) fy = (INT64)(src->h - 1) << 16;
        for (UINT32 dx = 0; dx < w; dx++) {
            INT64 fx = (INT64)(((ox << 16) + (((UINT64)dx * 2 + 1) * cw << 16) / (2 * w))) - 0x8000;
            if (fx < 0) fx = 0;
            if (fx > (INT64)(src->w - 1) << 16) fx = (INT64)(src->w - 1) << 16;
            out->px[(UINTN)dy * w + dx] = sample(src, (UINT32)fx, (UINT32)fy);
        }
    }
    return EFI_SUCCESS;
}

void ui_gfx_image(surface_t *s, INT32 x, INT32 y, const ui_image_t *src, UINT32 alpha)
{
    if (!src || !src->px || alpha == 0) return;
    INT32 cx = x, cy = y, w = (INT32)src->w, h = (INT32)src->h;
    if (!clip(s, &cx, &cy, &w, &h)) return;
    for (INT32 r = 0; r < h; r++) {
        const UINT32 *sp = src->px + (UINTN)(cy - y + r) * src->w + (cx - x);
        UINT32 *dp = s->pixels + (UINTN)(cy + r) * s->stride + cx;
        for (INT32 c = 0; c < w; c++) {
            UINT32 a = sp[c] >> 24;
            if (alpha < 255) a = div255(a * alpha);
            dp[c] = blend(dp[c], sp[c], a);
        }
    }
}
