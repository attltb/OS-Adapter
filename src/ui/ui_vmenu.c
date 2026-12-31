/*
 * ui_vmenu.c — the «vesamenu» screen grammar (ui_vmenu.h): geometry, colours and
 * drawing.  What the rows are and what they do is the caller's.
 */

#include "ui/ui_vmenu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

BOOLEAN ui_vmenu_theme_init(ui_vmenu_theme_t *t, UINT32 w, UINT32 h, const char *wallpaper_png)
{
    memset(t, 0, sizeof *t);
    t->w = w; t->h = h;
    /* About 500 screen lines per glyph line-pixel — 768 → 2 · 1080 → 2 · 1440 → 3 ·
     * 2160 → 4 (a vesamenu 800×600 screen on that monitor, roughly). */
    t->k = (h + 250) / 500;
    if (t->k < 1) t->k = 1;
    t->pal = (ui_vmenu_palette_t){
        .text = 0xE8E8E8u, .title = 0x7FC8FFu, .dim = 0x9AA4AEu, .off = 0x6A727Au,
        .hint = 0xFFD75Eu, .frame = 0xC8D0D8u, .err = 0xFF8A7Au,
    };
    if (!wallpaper_png) return FALSE;
    ui_image_t src = {0};
    EFI_STATUS st = ui_image_load_png(wallpaper_png, &src);
    if (!EFI_ERROR(st)) {
        st = ui_image_resample_cover(&src, w, h, &t->wall);
        ui_image_free(&src);
    }
    return !EFI_ERROR(st);
}

/* ---- pieces ---------------------------------------------------------------- */

static void text_sh(const ui_vmenu_theme_t *t, surface_t *s, INT32 x, INT32 y, const char *str, UINT32 fg,
                    UINT32 shadow_alpha)
{
    ui_text_style_t st = { .fg = fg, .scale = t->k, .shadow = 0x000000u, .shadow_alpha = shadow_alpha };
    ui_gfx_text(s, x, y, str, &st);
}

static void text(const ui_vmenu_theme_t *t, surface_t *s, INT32 x, INT32 y, const char *str, UINT32 fg)
{
    text_sh(t, s, x, y, str, fg, 200);
}

static void text_centered(const ui_vmenu_theme_t *t, surface_t *s, INT32 cx, INT32 y, const char *str, UINT32 fg)
{
    text(t, s, cx - (INT32)ui_gfx_text_width(str, t->k) / 2, y, str, fg);
}

static void placeholder_wallpaper(const ui_vmenu_theme_t *t, surface_t *s)
{
    ui_gfx_vgradient(s, 0, 0, (INT32)t->w, (INT32)t->h, 0x10243Cu, 0x04080Eu);
    for (UINT32 y = 0; y < t->h; y++) {
        INT32 x0 = (INT32)(t->w * 55 / 100) + (INT32)y / 2 - (INT32)(t->h / 4);
        ui_gfx_blend_rect(s, x0, (INT32)y, (INT32)(t->w / 5), 1, 0xE07A1Fu, 200);
    }
}

/* ---- row icons — shapes, drawn anti-aliased at the screen's resolution ----------
 *
 * Each icon is a test «is (u, v) ink?» over the unit square of the icon box (two text
 * cells wide, one high — 16 × 16 glyph pixels × the text scale).  Coverage = 4 × 4
 * samples per screen pixel, so the edges are smooth at any scale and every icon has
 * the same stroke (ST). */

#define ST 0.10                                     /* stroke width, of the box */
#define ICON_SCALE 0.8                              /* the shapes at 0.8 of the box (2026-11-19 user) */

static BOOLEAN in_box(double u, double v, double x0, double y0, double x1, double y1)
{
    return u >= x0 && u < x1 && v >= y0 && v < y1;
}

static BOOLEAN icon_ink(UINT8 icon, double u, double v)
{
    double dx = u - 0.5, dy, r;
    switch (icon) {
    case UI_VMENU_ICON_MACHINE:                     /* a monitor on a stand */
        if (in_box(u, v, 0.10, 0.14, 0.90, 0.68) && !in_box(u, v, 0.10 + ST, 0.14 + ST, 0.90 - ST, 0.68 - ST)) return TRUE;
        if (in_box(u, v, 0.5 - ST / 2, 0.68, 0.5 + ST / 2, 0.80)) return TRUE;
        return in_box(u, v, 0.30, 0.80, 0.70, 0.80 + ST);
    case UI_VMENU_ICON_PLUS:                        /* both bars the same stroke */
        return in_box(u, v, 0.20, 0.5 - ST / 2, 0.80, 0.5 + ST / 2) || in_box(u, v, 0.5 - ST / 2, 0.20, 0.5 + ST / 2, 0.80);
    case UI_VMENU_ICON_GEAR: {                      /* a ring with eight teeth */
        dy = v - 0.5; r = sqrt(dx * dx + dy * dy);
        if (r < 0.13) return FALSE;                 /* the hole */
        if (r < 0.27) return TRUE;                  /* the body */
        if (r > 0.38) return FALSE;
        double a = atan2(dy, dx) * 8.0 / (2.0 * 3.14159265358979);   /* teeth: 8 per turn */
        double f = a - floor(a);
        return f < 0.38;
    }
    case UI_VMENU_ICON_POWER: {                     /* an open ring and a bar through the gap */
        dy = v - 0.55; r = sqrt(dx * dx + dy * dy);
        if (in_box(u, v, 0.5 - ST / 2, 0.14, 0.5 + ST / 2, 0.52)) return TRUE;
        if (r < 0.31 - ST / 2 || r > 0.31 + ST / 2) return FALSE;
        return !(dy < 0 && fabs(dx) < 0.17);        /* the gap at the top */
    }
    case UI_VMENU_ICON_INSTALL:                     /* an arrow down into a tray */
        if (in_box(u, v, 0.5 - ST / 2, 0.14, 0.5 + ST / 2, 0.60)) return TRUE;
        if (v >= 0.40 && v <= 0.64 && fabs(dx) <= 0.64 - v && fabs(dx) >= 0.64 - v - ST * 1.5) return TRUE;
        return in_box(u, v, 0.16, 0.86 - ST, 0.84, 0.86) || in_box(u, v, 0.16, 0.62, 0.16 + ST, 0.86)
            || in_box(u, v, 0.84 - ST, 0.62, 0.84, 0.86);
    case UI_VMENU_ICON_FOLDER:                      /* a folder with its tab */
        if (in_box(u, v, 0.10, 0.18, 0.46, 0.32)) return TRUE;
        return in_box(u, v, 0.10, 0.28, 0.90, 0.82) && !in_box(u, v, 0.10 + ST, 0.28 + ST, 0.90 - ST, 0.82 - ST);
    case UI_VMENU_ICON_DRIVE:                       /* a drive: a flat box, its light */
        if (in_box(u, v, 0.66, 0.50, 0.76, 0.60)) return TRUE;
        return in_box(u, v, 0.08, 0.32, 0.92, 0.78) && !in_box(u, v, 0.08 + ST, 0.32 + ST, 0.92 - ST, 0.78 - ST);
    case UI_VMENU_ICON_FILE:                        /* a package: a box with its band */
        if (in_box(u, v, 0.5 - ST / 2, 0.16, 0.5 + ST / 2, 0.44)) return TRUE;
        if (in_box(u, v, 0.14, 0.38, 0.86, 0.38 + ST)) return TRUE;
        return in_box(u, v, 0.14, 0.16, 0.86, 0.86) && !in_box(u, v, 0.14 + ST, 0.16 + ST, 0.86 - ST, 0.86 - ST);
    case UI_VMENU_ICON_WRENCH: {                    /* a wrench at 45 degrees: p along the shaft (the open jaw at +), q across */
        const double p = ((u - 0.5) - (v - 0.5)) * 0.70710678, q = ((u - 0.5) + (v - 0.5)) * 0.70710678;
        const double hx = 0.27, dh = sqrt((p - hx) * (p - hx) + q * q);
        if (dh < 0.235 && !(p > hx - 0.06 && fabs(q) < 0.095)) return TRUE;
        if (p > -0.42 && p < hx - 0.1 && fabs(q) < 0.085) return TRUE;
        return sqrt((p + 0.42) * (p + 0.42) + q * q) < 0.085; }
    case UI_VMENU_ICON_UP:                          /* an arrow up */
        if (in_box(u, v, 0.5 - ST / 2, 0.24, 0.5 + ST / 2, 0.84)) return TRUE;
        return v >= 0.16 && v <= 0.46 && fabs(dx) <= v - 0.16 && fabs(dx) >= v - 0.16 - ST * 1.5;
    default:
        return FALSE;
    }
}

/* The icon in the two-cell column at (x, y) (the row's top-left), with the text's shadow. */
static void draw_icon(const ui_vmenu_theme_t *t, surface_t *s, UINT8 icon, INT32 x, INT32 y, UINT32 rgb,
                      UINT32 shadow_alpha)
{
    if (icon == 0 || icon >= UI_VMENU_ICON_COUNT) return;
    const INT32 k = (INT32)t->k, n = 16 * k;        /* the box: n × n, centred in 2 × 1 cells */
    const INT32 ox = x, oy = y;
    for (int pass = 0; pass < 2; pass++) {          /* 0 = shadow, 1 = ink */
        INT32 sx = pass ? 0 : k / 2 + 1, sy = sx;
        for (INT32 py = 0; py < n; py++)
            for (INT32 px = 0; px < n; px++) {
                int cov = 0;
                for (int j = 0; j < 4; j++)
                    for (int i = 0; i < 4; i++)
                        /* ICON_SCALE: the shape drawn smaller, about the box's centre */
                        cov += icon_ink(icon, 0.5 + ((px + (i + 0.5) / 4.0) / n - 0.5) / ICON_SCALE,
                                              0.5 + ((py + (j + 0.5) / 4.0) / n - 0.5) / ICON_SCALE);
                if (!cov) continue;
                ui_gfx_blend_rect(s, ox + px + sx, oy + py + sy, 1, 1, pass ? rgb : 0x000000u,
                                  (UINT32)(cov * (pass ? 255 : shadow_alpha) / 16));
            }
    }
}

/* ---- §vm-beat — a running machine: a heartbeat goes by on its monitor --------------
 *
 * (2027-01-01 user: the grey «Running» beside the class read as one of the specs · of the ideas drawn, this one.)
 * All lengths are in 1/32 of the icon box (= pixels at text scale 2, where it was chosen).  A straight line, one spike
 * every BEAT_GAP: less than the screen's width (15.4), so the screen is never flat.  The stroke is as wide on the slopes as
 * on the flat — the distance to the line, not its height, decides — and its edges are smooth: no steps. */
#define BEAT_GAP    14.0
#define BEAT_MS     909.0                           /* one gap: 66 a minute */
#define BEAT_STROKE 2.2
#define BEAT_MAX    32                              /* rows */
static struct { surface_t *s; int n; INT32 box; UINT32 rgb; UINT64 ms; struct { INT32 x, y; UINT32 *under; } at[BEAT_MAX]; } bt;

static UINT64 beat_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (UINT64)ts.tv_sec * 1000 + (UINT64)ts.tv_nsec / 1000000;
}

/* the monitor's inside (icon_ink's hole) in the box, 0..1 */
#define BEAT_IN(v) (0.5 + ((v) - 0.5) * ICON_SCALE)
static double beat_cover(INT32 i, double a, double b)
{
    const double lo = i > a ? i : a, hi = i + 1 < b ? i + 1 : b;
    return hi > lo ? hi - lo : 0;
}

static void beat_paint(int which, UINT64 ms)
{
    surface_t *s = bt.s;
    const INT32 n = bt.box;
    const double u = n / 32.0, x0 = BEAT_IN(0.10 + ST) * n, x1 = BEAT_IN(0.90 - ST) * n, y0 = BEAT_IN(0.14 + ST) * n, y1 = BEAT_IN(0.68 - ST) * n;
    const double w = BEAT_STROKE * u < 1.2 ? 1.2 : BEAT_STROKE * u, gap = BEAT_GAP * u, mid = 15.6 * u, base = 14.5 * u;
    const double px[6] = { -4.0 * n, mid - 3.6 * u, mid - 1.2 * u, mid + 1.68 * u, mid + 3.6 * u, 4.0 * n };
    const double py[6] = { base, base, y0 + w / 2 + 0.55 * u, y1 - w / 2 - 0.2 * u, base, base };
    const double left = mid - gap / 2, go = fmod((double)ms, BEAT_MS) / BEAT_MS * gap;
    for (INT32 j = (INT32)y0; j < y1; j++)
        for (INT32 i = (INT32)x0; i < x1; i++) {
            const INT32 sx = bt.at[which].x + i, sy = bt.at[which].y + j;
            if (sx < 0 || sy < 0 || sx >= (INT32)s->w || sy >= (INT32)s->h) continue;
            const double in = beat_cover(i, x0, x1) * beat_cover(j, y0, y1);
            const double x = left + fmod(i + 0.5 + go - left + gap, gap), y = j + 0.5;
            double d = 1e9;
            for (int e = 0; e < 5; e++) {                       /* how far the line is */
                const double dx = px[e + 1] - px[e], dy = py[e + 1] - py[e];
                double q = ((x - px[e]) * dx + (y - py[e]) * dy) / (dx * dx + dy * dy);
                q = q < 0 ? 0 : q > 1 ? 1 : q;
                const double r = hypot(x - px[e] - q * dx, y - py[e] - q * dy);
                if (r < d) d = r;
            }
            double l = w / 2 + 0.5 - d;
            l = (l < 0 ? 0 : l > 1 ? 1 : l) * in;
            s->pixels[(size_t)sy * s->stride + (size_t)sx] = bt.at[which].under[j * n + i];
            ui_gfx_blend_rect(s, sx, sy, 1, 1, 0x080E16u, (UINT32)(140 * in));      /* a dark screen, on the selection bar too */
            if (l > 0) ui_gfx_blend_rect(s, sx, sy, 1, 1, bt.rgb, (UINT32)(255 * l + 0.5));
        }
    surface_dirty_mark_rect(s, (UINT32)(bt.at[which].x < 0 ? 0 : bt.at[which].x), (UINT32)(bt.at[which].y < 0 ? 0 : bt.at[which].y), (UINT32)n, (UINT32)n);
}

/* the icon at (x, y) was just drawn on s: keep what is under its screen, and the first picture */
static void beat_add(const ui_vmenu_theme_t *t, surface_t *s, INT32 x, INT32 y)
{
    const INT32 n = 16 * (INT32)t->k;
    if (bt.n >= BEAT_MAX) return;
    if (bt.box != n) { for (int i = 0; i < BEAT_MAX; i++) { free(bt.at[i].under); bt.at[i].under = NULL; } bt.box = n; bt.n = 0; }
    if (!bt.at[bt.n].under && !(bt.at[bt.n].under = malloc((size_t)n * (size_t)n * 4))) return;
    if (!bt.n) bt.ms = beat_now();                              /* one page's all beat together */
    bt.s = s; bt.rgb = t->pal.title;
    bt.at[bt.n].x = x; bt.at[bt.n].y = y;
    for (INT32 j = 0; j < n; j++)
        for (INT32 i = 0; i < n; i++)
            bt.at[bt.n].under[j * n + i] = x + i >= 0 && y + j >= 0 && x + i < (INT32)s->w && y + j < (INT32)s->h
                                         ? s->pixels[(size_t)(y + j) * s->stride + (size_t)(x + i)] : 0;
    beat_paint(bt.n++, bt.ms);
}

void ui_vmenu_beat(surface_t *s)
{
    if (!bt.n || bt.s != s) return;
    const UINT64 now = beat_now();
    if (now - bt.ms < 16) return;
    bt.ms = now;
    for (int i = 0; i < bt.n; i++) beat_paint(i, now);
}

void ui_vmenu_icon(const ui_vmenu_theme_t *t, surface_t *s, UINT8 icon, INT32 x, INT32 y, UINT32 rgb) { draw_icon(t, s, icon, x, y, rgb, 120); }

/* ---- text that fits (§vmenu-fit, 2026-11-24) ---------------------------------------
 * The box is 64 columns (less on a small screen) and the text inside used to be wrapped by
 * hand with '\n' — one string that was not ran past the frame (New Machine ▶ Hard Disk's
 * note).  So the screen grammar fits everything itself: notes and body lines wrap at word
 * boundaries to the box, a row's label gives way to its right-hand info with «…», and the
 * lines under the box and in the footer are cut with «…» at the screen edge. */
#define FIT_MAX_LINES 24
#define FIT_LINE      256

static UINT32 width_n(const char *str, size_t n, UINT32 k)
{
    char b[FIT_LINE];
    if (n >= sizeof b) n = sizeof b - 1;
    memcpy(b, str, n); b[n] = 0;
    return ui_gfx_text_width(b, k);
}
static size_t utf8_next(const char *s, size_t i)       /* the byte after the character at i */
{
    i++;
    while (s[i] && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return i;
}

/* `str` cut to `maxw` px with «…» at the end (copied whole when it fits). */
static void fit_end(const char *str, UINT32 maxw, UINT32 k, char *out, size_t cap)
{
    snprintf(out, cap, "%s", str ? str : "");
    if (ui_gfx_text_width(out, k) <= maxw) return;
    const UINT32 ell = ui_gfx_text_width("\xE2\x80\xA6", k);
    size_t keep = 0;
    for (size_t i = 0; out[i]; i = utf8_next(out, i)) {
        size_t nx = utf8_next(out, i);
        if (width_n(out, nx, k) + ell > maxw) break;
        keep = nx;
    }
    snprintf(out + keep, cap - keep, "\xE2\x80\xA6");
}

/* '\n'-split, then word-wrapped to `maxw` px.  Returns the line count. */
static int wrap_text(const char *str, UINT32 maxw, UINT32 k, char out[][FIT_LINE], int cap)
{
    int n = 0;
    if (!str || !str[0]) return 0;
    for (const char *q = str; n < cap; ) {
        const char *e = strchr(q, '\n');
        size_t len = e ? (size_t)(e - q) : strlen(q);
        size_t pos = 0;
        /* the indent a continuation keeps: the line's own leading spaces, or — a
         * «Label      value» line (Summary) — the value column after the 2+-space gap */
        size_t ind = 0;
        while (ind < len && q[ind] == ' ') ind++;
        for (size_t i = ind; i + 1 < len; i++)
            if (q[i] != ' ' && q[i + 1] == ' ' && i + 2 < len && q[i + 2] == ' ') {
                size_t v = i + 1;
                while (v < len && q[v] == ' ') v++;
                if (v < len) ind = v;
                break;
            }
        if (width_n(q, ind, k) > maxw / 2) ind = 0;
        do {                                            /* one source line → as many as it needs */
            const BOOLEAN cont = pos > 0;
            while (pos < len && pos && q[pos] == ' ') pos++;
            const UINT32 room = cont ? maxw - (UINT32)(ind * 8 * k) : maxw;
            size_t end = pos, brk = 0;
            while (end < len) {
                size_t nx = utf8_next(q, end);
                if (nx > len) nx = len;
                if (width_n(q + pos, nx - pos, k) > room) break;
                end = nx;
                if (end < len && q[end] == ' ') brk = end;
            }
            if (end < len && brk > pos) end = brk;        /* break at the last space that fits */
            if (end == pos) end = utf8_next(q, pos) > len ? len : utf8_next(q, pos);   /* one char at least */
            snprintf(out[n], FIT_LINE, "%*s%.*s", cont ? (int)ind : 0, "", (int)(end - pos), q + pos);
            n++;
            pos = end;
        } while (pos < len && n < cap);
        if (!e) break;
        q = e + 1;
    }
    return n;
}

/* ---- the screen -------------------------------------------------------------- */

void ui_vmenu_draw(const ui_vmenu_theme_t *t, surface_t *s, const ui_vmenu_screen_t *sc,
                   ui_vmenu_layout_t *lay)
{
    const ui_vmenu_palette_t *p = &t->pal;
    const INT32 W = (INT32)t->w, H = (INT32)t->h, k = (INT32)t->k;
    const INT32 cw = 8 * k, ch = 16 * k;
    ui_vmenu_layout_t dummy;
    if (!lay) lay = &dummy;
    memset(lay, 0, sizeof *lay);
    if (bt.s == s) bt.n = 0;               /* §vm-beat: a new picture of this screen */

    BOOLEAN icons = FALSE;                 /* any row with an icon: every label moves past the column */
    for (int i = 0; i < sc->nrows && i < UI_VMENU_MAX_ROWS; i++) if (sc->rows[i].icon) icons = TRUE;
    /* the box's text width, to wrap to (the box below is 64 columns, narrower on a small screen) */
    INT32 bw = cw * 64;
    if (bw > W - 4 * cw) bw = W - 4 * cw;
    const UINT32 textw = (UINT32)(bw - 4 * cw);
    static char note_l[FIT_MAX_LINES][FIT_LINE], body_l[FIT_MAX_LINES][FIT_LINE];
    int nnote = wrap_text(sc->note, textw, t->k, note_l, FIT_MAX_LINES);
    int hnote = nnote;                     /* the rows kept for it */
    for (int i = 0; i < sc->nnotes; i++) {
        static char tmp[FIT_MAX_LINES][FIT_LINE];
        const int n = wrap_text(sc->notes[i], textw, t->k, tmp, FIT_MAX_LINES);
        if (n > hnote) hnote = n;
    }
    int nbody = 0;
    for (int i = 0; i < sc->nlines && nbody < FIT_MAX_LINES; i++) {
        int got = wrap_text(sc->lines[i] && sc->lines[i][0] ? sc->lines[i] : " ", textw, t->k,
                            body_l + nbody, FIT_MAX_LINES - nbody);
        nbody += got ? got : 0;
    }
    int nrows = sc->nrows > UI_VMENU_MAX_ROWS ? UI_VMENU_MAX_ROWS : sc->nrows;
    INT32 body = (hnote ? hnote + 1 : 0) + (nbody ? nbody + 1 : 0);
    /* Rows that do not fit between the title and the hint · footer scroll: a window
     * [first, last] that holds the selection, ↑ / ↓ at the right where rows are hidden. */
    #define ROW_H(i, top) (1 + ((i) != (top) && (sc->rows[i].gap_before || sc->rows[i].rule_before) ? 1 : 0))
    int first = 0, last = nrows - 1;
    if (sc->field) body += 2;
    else {
        INT32 room = (H - ch * 4 - ch) / ch - 4 - H / 10 / ch - 3 - body;   /* rows the box may hold */
        if (sc->max_rows > 0 && room > sc->max_rows) room = sc->max_rows;
        INT32 all = 0;
        for (int i = 0; i < nrows; i++) all += ROW_H(i, 0);
        if (all > room && room > 2) {
            int sel = sc->sel >= 0 && sc->sel < nrows ? sc->sel : 0;
            for (first = 0; first < sel; first++) {          /* the lowest top that still shows sel */
                INT32 h = 0;
                for (int i = first; i <= sel; i++) h += ROW_H(i, first);
                if (h <= room) break;
            }
            INT32 h = 0;
            for (last = first; last < nrows; last++) {       /* then as many below as fit */
                if (h + ROW_H(last, first) > room) break;
                h += ROW_H(last, first);
            }
            last--;
            if (last > sel && last < nrows - 1 && sc->rows[last].heading) {   /* no subtitle alone at the bottom */
                h -= ROW_H(last, first);
                last--;
            }
            all = h;
        }
        body += all;
    }

    /* wallpaper · the box (64 columns, narrower on a small screen, a tenth of the way
     * down) · title · the rule under it */
    if (t->wall.px) ui_gfx_image(s, 0, 0, &t->wall, 255);
    else            placeholder_wallpaper(t, s);
    INT32 bx = (W - bw) / 2, by = H / 10, bh = ch * (body + 3);
    lay->box = (ui_vmenu_rect_t){ bx, by, bw, bh };
    ui_gfx_blend_rect(s, bx, by, bw, bh, 0x000000u, 110);
    ui_gfx_frame(s, bx, by, bw, bh, (UINT32)k, p->frame, 220);
    text_centered(t, s, bx + bw / 2, by + ch / 2, sc->title ? sc->title : "", p->title);
    ui_gfx_blend_rect(s, bx + cw, by + 2 * ch - ch / 4, bw - 2 * cw, k, p->frame, 120);

    INT32 x = bx + 2 * cw, y = by + 2 * ch + ch / 4;
    for (int i = 0; i < nnote; i++) text(t, s, x, y + i * ch, note_l[i], p->dim);
    if (hnote) y += (hnote + 1) * ch;
    for (int i = 0; i < nbody; i++, y += ch) text(t, s, x, y, body_l[i], p->text);
    if (nbody) y += ch;

    if (sc->field) {
        /* a bar the width of the box, the text, a caret */
        ui_gfx_blend_rect(s, x - cw / 2, y - k, bw - 3 * cw, ch + 2 * k, 0x000000u, 140);
        ui_gfx_frame(s, x - cw / 2, y - k, bw - 3 * cw, ch + 2 * k, (UINT32)k, 0xFFFFFFu, 140);
        const char *fv = sc->field;                    /* longer than the bar: its end, where the caret is */
        const UINT32 fmax = (UINT32)(bw - 3 * cw - cw / 2 - 2 * cw);
        while (*fv && ui_gfx_text_width(fv, t->k) > fmax) fv = sc->field + utf8_next(sc->field, (size_t)(fv - sc->field));
        INT32 tw = (INT32)ui_gfx_text_width(fv, t->k);
        text(t, s, x, y, fv, p->text);
        ui_gfx_blend_rect(s, x + tw, y + ch - 2 * k, cw, 2 * k, p->text, 255);
    } else {
        /* ★§vm-sbar (12-08 사용자) — 줄이 다 안 보이면 오른쪽 끝에 스크롤 막대 (옛 ↑ / ↓ 는 «>» 칸에 그려져 겹쳤다):
         *   막대는 «>» 칸 오른쪽의 반 칸 · 선택 막대는 그 앞에서 끝난다 */
        const BOOLEAN scroll = first > 0 || last < nrows - 1;
        /* (12-08 사용자: 왼쪽엔 여백이 있는데 오른쪽이 꽉 찼다) — 막대가 있으면 오른쪽 내용 (정보 · «>») 을 한 칸 왼쪽으로 · 선택 막대와
         *   스크롤 막대 사이 한 칸 */
        const INT32 rs = scroll ? cw : 0;                                       /* the right-hand content, moved in */
        const INT32 bar_r = scroll ? bx + bw - cw * 5 / 2 : bx + bw - cw / 2;   /* the selection bar's right edge */
        const INT32 y_top = y;
        for (int i = first; i <= last; i++, y += ch) {
            const ui_vmenu_row_t *r = &sc->rows[i];
            if (i != first && (r->gap_before || r->rule_before)) y += ch;
            if (i != first && r->rule_before)      /* a thin line across, in the middle of the gap row */
                ui_gfx_blend_rect(s, bx + cw, y - ch / 2 - k / 2, bw - 2 * cw, k, p->frame, 120);
            lay->row[i] = (ui_vmenu_rect_t){ bx + cw / 2, y, bar_r - (bx + cw / 2), ch };
            if (i == sc->sel) {
                ui_gfx_blend_rect(s, bx + cw / 2, y - k, bar_r - (bx + cw / 2), ch + 2 * k, 0xFFFFFFu, 60);
                ui_gfx_frame(s, bx + cw / 2, y - k, bar_r - (bx + cw / 2), ch + 2 * k, (UINT32)k, 0xFFFFFFu, 140);
            }
            /* a soft row (the Manager's actions under the machines): dim ink, a lighter
             * shadow — full ink only while the bar is on it */
            BOOLEAN soft = r->soft && i != sc->sel;
            UINT32 fg = r->heading ? p->title : r->off ? p->off : soft ? p->dim : p->text;
            INT32 lx = x;
            if (icons) {                           /* the icon column: two cells, the glyph centred */
                if (r->icon) draw_icon(t, s, r->icon, x, y, fg, soft ? 80 : 160);
                if (r->beat && r->icon == UI_VMENU_ICON_MACHINE) beat_add(t, s, x, y);
                lx += 3 * cw;
            }
            /* the info right-aligned, then the label in what is left (cut with «…») */
            INT32 right = bx + bw - rs - cw * (r->more ? 4 : 2);         /* where the label must end */
            if (r->info && r->info[0]) {
                char inf[FIT_LINE];
                fit_end(r->info, (UINT32)(bw * 3 / 5), t->k, inf, sizeof inf);   /* info: at most 3/5 of the row */
                INT32 ix = bx + bw - rs - cw * (r->more ? 6 : 4) - (INT32)ui_gfx_text_width(inf, t->k);
                text(t, s, ix, y, inf, r->off ? p->off : p->dim);
                right = ix - cw;
            }
            char lab[FIT_LINE];
            fit_end(r->label ? r->label : "", right > lx ? (UINT32)(right - lx) : 0, t->k, lab, sizeof lab);
            text_sh(t, s, lx, y, lab, fg, soft ? 80 : 200);
            if (r->more) {
                text(t, s, bx + bw - rs - cw * 3, y, ">", p->text);
                lay->more[i] = (ui_vmenu_rect_t){ bx + bw - rs - cw * 4, y, cw * 4 - cw / 2, ch };
            }
        }
        lay->nrows = nrows;
        if (scroll) {                              /* the track over the shown rows · the thumb = the shown share, where it is */
            const INT32 tx = bx + bw - cw * 3 / 2, tw = cw / 2, ty = y_top - k, th = y - y_top + 2 * k;
            const int vis = last - first + 1;
            INT32 mh = th * vis / nrows; if (mh < ch / 2) mh = ch / 2;
            const INT32 my = ty + (nrows > vis ? (th - mh) * first / (nrows - vis) : 0);
            ui_gfx_blend_rect(s, tx, ty, tw, th, p->frame, 60);
            ui_gfx_blend_rect(s, tx, my, tw, mh, p->frame, 220);
            lay->sbar  = (ui_vmenu_rect_t){ tx - cw / 4, ty, tw + cw / 2, th };   /* a little wider than drawn — easier to hit */
            lay->thumb = (ui_vmenu_rect_t){ tx - cw / 4, my, tw + cw / 2, mh };
        }
    }
    #undef ROW_H

    /* under the box: the key hint, the status line; bottom left: two info lines */
    char fit[FIT_LINE];
    const UINT32 linew = (UINT32)(W - 4 * cw), footw = (UINT32)(W - 6 * cw);
    INT32 used = by + bh + 2 * ch;              /* the bottom of what is drawn under the box */
    if (sc->hint) { fit_end(sc->hint, linew, t->k, fit, sizeof fit); text_centered(t, s, W / 2, by + bh + ch, fit, p->hint); }
    if (sc->status && sc->status[0]) {          /* wrapped to the box, each line centred */
        static char st_l[6][FIT_LINE];
        int ns = wrap_text(sc->status, (UINT32)bw, t->k, st_l, 6);
        for (int i = 0; i < ns; i++)
            text_centered(t, s, W / 2, by + bh + ch * 5 / 2 + i * ch, st_l[i], sc->status_info ? p->text : p->err);
        if (ns > 0) used = by + bh + ch * 5 / 2 + ns * ch;
    }
    /* a tall box on a low screen: an info line the status needs the place of is left out while it is there */
    INT32 fy = H - ch * 4;
    if (sc->foot[0] && fy >= used) { fit_end(sc->foot[0], footw, t->k, fit, sizeof fit); text(t, s, cw * 3, fy, fit, p->text); }
    if (sc->foot[1] && fy + ch >= used) { fit_end(sc->foot[1], footw, t->k, fit, sizeof fit); text(t, s, cw * 3, fy + ch, fit, p->dim); }
}

static BOOLEAN in_rect(const ui_vmenu_rect_t *r, INT32 x, INT32 y)
{
    return r->w > 0 && x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

int ui_vmenu_hit(const ui_vmenu_layout_t *lay, INT32 x, INT32 y, BOOLEAN *on_more)
{
    for (int i = 0; i < lay->nrows; i++)
        if (in_rect(&lay->row[i], x, y)) {
            if (on_more) *on_more = in_rect(&lay->more[i], x, y);
            return i;
        }
    if (on_more) *on_more = FALSE;
    return -1;
}

/* ---- the pointer -------------------------------------------------------------- */

/* The classic arrow: 'X' outline, '.' fill, ' ' clear. */
static const char *const arrow[] = {
    "X",
    "XX",
    "X.X",
    "X..X",
    "X...X",
    "X....X",
    "X.....X",
    "X......X",
    "X.......X",
    "X........X",
    "X.....XXXXX",
    "X..X..X",
    "X.X X..X",
    "XX  X..X",
    "X    X..X",
    "     X..X",
    "      X..X",
    "      X..X",
    "       XX",
};

ui_vmenu_rect_t ui_vmenu_draw_pointer(const ui_vmenu_theme_t *t, surface_t *s, INT32 x, INT32 y)
{
    const INT32 k = (INT32)t->k;
    const int rows = (int)(sizeof arrow / sizeof arrow[0]);
    for (int r = 0; r < rows; r++)
        for (int c = 0; arrow[r][c]; c++) {
            char a = arrow[r][c];
            if (a == ' ') continue;
            ui_gfx_blend_rect(s, x + c * k, y + r * k, k, k, a == 'X' ? 0x000000u : 0xFFFFFFu, 255);
        }
    return (ui_vmenu_rect_t){ x, y, 11 * k, rows * k };
}
