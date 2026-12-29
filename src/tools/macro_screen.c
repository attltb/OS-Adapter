/*
 * macro_screen.c — images a script compares with the guest picture: files and comparison (macro_screen.h · §5.1).
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "tools/macro_screen.h"
#include "tools/png.h"
#include "fs/meta.h"

#define REF_MAGIC "OSAMSCR1"

static void path_of(char *out, size_t cap, const char *name, const char *ext)
{
    snprintf(out, cap, MSCR_DIR "/%s.%s", name, ext);
}

BOOLEAN mscr_name_norm(const char *in, char out[MSCR_NAME_LEN])
{
    size_t n = 0;
    if (!in) return FALSE;
    for (; in[n]; n++) {
        char c = in[n];
        if (n + 1 >= MSCR_NAME_LEN) return FALSE;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return FALSE;
        out[n] = c;
    }
    out[n] = 0;
    return n > 0;
}

/* ---------------------------------------------------------------------------------------------- */
/* NAME.REF                                                                                       */
/* ---------------------------------------------------------------------------------------------- */

typedef struct { char magic[8]; UINT32 fw, fh, narea, npx; } ref_head_t;

static UINT32 area_pixels(const mscr_area_t *a, UINT32 n)
{
    UINT32 s = 0;
    for (UINT32 i = 0; i < n; i++) s += (UINT32)a[i].w * a[i].h;
    return s;
}

static EFI_STATUS write_ref(const char *name, const UINT32 *frame, UINT32 stride, UINT32 fw, UINT32 fh,
                            const mscr_area_t *area, UINT32 narea)
{
    const UINT32 npx = area_pixels(area, narea);
    const size_t sz = sizeof(ref_head_t) + narea * sizeof(mscr_area_t) + (size_t)npx * 4;
    UINT8 *b = malloc(sz);
    if (!b) return EFI_OUT_OF_RESOURCES;
    ref_head_t h; memcpy(h.magic, REF_MAGIC, 8); h.fw = fw; h.fh = fh; h.narea = narea; h.npx = npx;
    memcpy(b, &h, sizeof h);
    memcpy(b + sizeof h, area, narea * sizeof(mscr_area_t));
    UINT32 *o = (UINT32 *)(b + sizeof h + narea * sizeof(mscr_area_t));
    for (UINT32 i = 0; i < narea; i++)
        for (UINT32 y = 0; y < area[i].h; y++)
            for (UINT32 x = 0; x < area[i].w; x++)
                *o++ = frame[(size_t)(area[i].y + y) * stride + area[i].x + x] & 0x00FFFFFFu;
    char p[64]; path_of(p, sizeof p, name, "REF");
    EFI_STATUS st = meta_write_file(p, b, sz);
    free(b);
    return st;
}

static BOOLEAN read_ref(const char *name, mscr_t *m, char *why, UINTN why_cap)
{
    char p[64]; path_of(p, sizeof p, name, "REF");
    char hp[600];
    FILE *f = meta_host_path(p, hp, sizeof hp) ? fopen(hp, "rb") : NULL;
    if (!f) { snprintf(why, why_cap, "no image %s (MACRO/SCREEN/%s.REF) - Ctrl+P in the editor makes one", name, name); return FALSE; }
    ref_head_t h;
    BOOLEAN ok = fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, REF_MAGIC, 8)
              && h.narea >= 1 && h.narea <= MSCR_MAX_AREAS && h.fw && h.fh && h.fw <= 4096 && h.fh <= 4096;
    if (ok) {
        m->fw = h.fw; m->fh = h.fh; m->narea = h.narea;
        ok = fread(m->area, sizeof(mscr_area_t), h.narea, f) == h.narea;
    }
    if (ok) {
        for (UINT32 i = 0; i < h.narea && ok; i++)
            ok = m->area[i].w && m->area[i].h && (UINT32)m->area[i].x + m->area[i].w <= h.fw
              && (UINT32)m->area[i].y + m->area[i].h <= h.fh;
        ok = ok && area_pixels(m->area, h.narea) == h.npx;
    }
    if (ok) {
        m->px = malloc((size_t)h.npx * 4 + 4);
        m->npx = h.npx;
        ok = m->px && fread(m->px, 4, h.npx, f) == h.npx;
    }
    fclose(f);
    if (!ok) { mscr_free(m); snprintf(why, why_cap, "%s.REF is damaged - pick it again (Ctrl+P on it)", name); }
    return ok;
}

/* ---------------------------------------------------------------------------------------------- */
/* Public                                                                                         */
/* ---------------------------------------------------------------------------------------------- */

EFI_STATUS mscr_save(const char *name_in, const UINT32 *frame, UINT32 stride, UINT32 fw, UINT32 fh,
                     const mscr_area_t *area, UINT32 narea)
{
    char name[MSCR_NAME_LEN];
    if (!mscr_name_norm(name_in, name) || !frame || !fw || !fh || !narea || narea > MSCR_MAX_AREAS) return EFI_INVALID_PARAMETER;
    if (!meta_is_mounted()) return EFI_NOT_READY;
    meta_mkdir("/MACRO");
    meta_mkdir(MSCR_DIR);
    EFI_STATUS st = write_ref(name, frame, stride, fw, fh, area, narea);
    if (EFI_ERROR(st)) return st;

    /* the picture — best effort (the condition works without it) */
    png_release();
    UINT8 *rgb = png_arena_alloc((UINTN)fw * fh * 3);
    if (rgb) {
        for (UINT32 y = 0; y < fh; y++)
            for (UINT32 x = 0; x < fw; x++) {
                const UINT32 v = frame[(size_t)y * stride + x];
                UINT8 *o = rgb + ((size_t)y * fw + x) * 3;
                o[0] = (UINT8)(v >> 16); o[1] = (UINT8)(v >> 8); o[2] = (UINT8)v;
            }
        void *png = NULL; UINTN len = 0;
        png_text_t t = { "Software", "OS Adapter screen condition" };
        if (!EFI_ERROR(png_encode_rgb(rgb, fw, fh, &t, 1, &png, &len))) {
            char p[64]; path_of(p, sizeof p, name, "PNG");
            meta_write_file(p, png, len);
        }
    }
    png_release();
    return EFI_SUCCESS;
}

BOOLEAN mscr_load(const char *name_in, mscr_t *out, char *why, UINTN why_cap)
{
    char name[MSCR_NAME_LEN];
    memset(out, 0, sizeof *out);
    if (!mscr_name_norm(name_in, name)) { snprintf(why, why_cap, "'%s' is not an image name (A-Z 0-9 _ -, 16 at most)", name_in ? name_in : ""); return FALSE; }
    if (!read_ref(name, out, why, why_cap)) return FALSE;
    memcpy(out->name, name, sizeof name);
    return TRUE;
}

BOOLEAN mscr_exists(const char *name_in)
{
    char name[MSCR_NAME_LEN], p[64];
    if (!mscr_name_norm(name_in, name)) return FALSE;
    path_of(p, sizeof p, name, "REF");
    return meta_file_exists(p);
}

void mscr_free(mscr_t *m)
{
    free(m->px); free(m->pos);
    m->px = NULL; m->npx = 0; m->pos = NULL; m->first = 0; m->lhave = FALSE;
}

EFI_STATUS mscr_delete(const char *name_in)
{
    char name[MSCR_NAME_LEN], p[64];
    if (!mscr_name_norm(name_in, name)) return EFI_INVALID_PARAMETER;
    static const char *const ext[] = { "REF", "PNG", "INI" };   /* INI: the phase-2 form, if one is left */
    EFI_STATUS st = EFI_NOT_FOUND;
    for (int i = 0; i < 3; i++) {
        path_of(p, sizeof p, name, ext[i]);
        if (meta_file_exists(p) && !EFI_ERROR(meta_unlink(p))) st = EFI_SUCCESS;
    }
    return st;
}

static int ncmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

/* POSIX directly, not meta_opendir: that is one slot for the whole program, and this runs on the UI thread
 * while the engine may list MACRO/. */
UINT32 mscr_list(char (*names)[MSCR_NAME_LEN], UINT32 cap)
{
    char hp[600];
    if (!meta_host_path(MSCR_DIR, hp, sizeof hp)) return 0;
    DIR *d = opendir(hp);
    if (!d) return 0;
    UINT32 n = 0;
    for (struct dirent *e; n < cap && (e = readdir(d)); ) {
        const size_t l = strlen(e->d_name);
        if (l < 5 || strcasecmp(e->d_name + l - 4, ".ref")) continue;
        char base[MSCR_NAME_LEN + 4];
        if (l - 4 >= sizeof base) continue;
        memcpy(base, e->d_name, l - 4); base[l - 4] = 0;
        if (mscr_name_norm(base, names[n])) n++;
    }
    closedir(d);
    qsort(names, n, MSCR_NAME_LEN, ncmp);
    return n;
}

void mscr_origin(const mscr_t *m, UINT32 *x, UINT32 *y)
{
    UINT32 bx = 0xFFFF, by = 0xFFFF;
    for (UINT32 i = 0; i < m->narea; i++) { if (m->area[i].x < bx) bx = m->area[i].x; if (m->area[i].y < by) by = m->area[i].y; }
    *x = m->narea ? bx : 0; *y = m->narea ? by : 0;
}

/* ---- the order of a look (§11.21 · 12-28 user) ----
 * Row by row as the areas are, from a chosen pixel on and round to the start again.  The pixel = one where the colour
 * changes to the next (a pair of colours side by side is rarer on a screen than one colour) and, of those, the pair
 * rarest in the image itself — so on a wide plain screen most places are told apart in one or two compares. */
static int ucmp(const void *a, const void *b) { const UINT32 x = *(const UINT32 *)a, y = *(const UINT32 *)b; return x < y ? -1 : x > y; }

static UINT32 count_of(const UINT32 *sorted, UINT32 n, UINT32 v)
{
    UINT32 lo = 0, hi = n;                                  /* the first ≥ v */
    while (lo < hi) { const UINT32 mid = (lo + hi) / 2; if (sorted[mid] < v) lo = mid + 1; else hi = mid; }
    UINT32 a = lo; hi = n;                                  /* the first > v */
    while (lo < hi) { const UINT32 mid = (lo + hi) / 2; if (sorted[mid] <= v) lo = mid + 1; else hi = mid; }
    return lo - a;
}

static BOOLEAN prepare(mscr_t *m)
{
    if (m->pos) return TRUE;
    UINT32 *pos = malloc((size_t)m->npx * 4), *c = malloc((size_t)m->npx * 4);
    if (!pos || !c) { free(pos); free(c); return FALSE; }
    UINT32 k = 0;
    for (UINT32 i = 0; i < m->narea; i++)
        for (UINT32 y = 0; y < m->area[i].h; y++)
            for (UINT32 x = 0; x < m->area[i].w; x++, k++) pos[k] = (UINT32)(m->area[i].x + x) | (UINT32)(m->area[i].y + y) << 16;
    for (UINT32 i = 0; i < m->npx; i++) c[i] = m->px[i] & 0x00FFFFFFu;
    qsort(c, m->npx, 4, ucmp);
    UINT32 best = 0, score = 0xFFFFFFFFu;
    for (UINT32 i = 0; i + 1 < m->npx; i++) {
        const UINT32 a = m->px[i] & 0x00FFFFFFu, b = m->px[i + 1] & 0x00FFFFFFu;
        if (a == b || pos[i + 1] != pos[i] + 1) continue;  /* not a change of colour side by side */
        const UINT32 sc = count_of(c, m->npx, a) + count_of(c, m->npx, b);
        if (sc < score) { score = sc; best = i; }
    }
    free(c);
    m->pos = pos; m->first = best;                           /* none (one colour): from the start */
    return TRUE;
}

/* moved by (dx, dy) — inside the frame (the caller checked): how many pixels differ, past `limit` no more counted */
static UINT32 diff_at(const mscr_t *m, const UINT32 *frame, UINT32 stride, INT32 dx, INT32 dy, UINT32 limit)
{
    UINT32 d = 0;
    for (int part = 0; part < 2; part++) {
        const UINT32 i0 = part ? 0 : m->first, i1 = part ? m->first : m->npx;
        for (UINT32 i = i0; i < i1; i++) {
            const UINT32 p = m->pos[i];
            const UINT32 v = frame[(size_t)((INT32)(p >> 16) + dy) * stride + (INT32)(p & 0xFFFF) + dx];
            if (((v ^ m->px[i]) & 0x00FFFFFFu) && ++d > limit) return d;
        }
    }
    return d;
}

BOOLEAN mscr_match(const mscr_t *mc, const mscr_opt_t *o, const UINT32 *frame, UINT32 stride, UINT32 fw, UINT32 fh,
                   UINT32 *x, UINT32 *y)
{
    mscr_t *m = (mscr_t *)mc;                                /* the look's order and the last place are kept in it */
    if (!m->px || !m->narea) return FALSE;
    if (m->fw && (fw != m->fw || fh != m->fh)) return FALSE;
    if (!prepare(m)) return FALSE;
    UINT32 bx = 0xFFFF, by = 0xFFFF, ex = 0, ey = 0;                 /* the bounding box */
    for (UINT32 i = 0; i < m->narea; i++) {
        const mscr_area_t *a = &m->area[i];
        if (a->x < bx) bx = a->x;
        if (a->y < by) by = a->y;
        if ((UINT32)a->x + a->w > ex) ex = a->x + a->w;
        if ((UINT32)a->y + a->h > ey) ey = a->y + a->h;
    }
    const UINT32 limit = (UINT32)((UINT64)m->npx * o->tol / 100);
    /* the places it may be: dx from -bx to fw - ex */
    const INT64 dx0 = -(INT64)bx, dx1 = (INT64)fw - ex, dy0 = -(INT64)by, dy1 = (INT64)fh - ey;
#define FITS(dx, dy) ((dx) >= dx0 && (dx) <= dx1 && (dy) >= dy0 && (dy) <= dy1)
#define AT(dx, dy) (FITS(dx, dy) && diff_at(m, frame, stride, (INT32)(dx), (INT32)(dy), limit) <= limit)
    if (!o->anywhere) {
        if (!AT(0, 0)) return FALSE;
        *x = bx; *y = by; return TRUE;
    }
    BOOLEAN hit = FALSE; INT64 hx = 0, hy = 0;
    if (m->lhave && AT(m->ldx, m->ldy)) { hit = TRUE; hx = m->ldx; hy = m->ldy; }
    else if (AT(0, 0)) hit = TRUE;
    else
        for (INT64 dy = dy0; dy <= dy1 && !hit; dy++)
            for (INT64 dx = dx0; dx <= dx1; dx++)
                if (diff_at(m, frame, stride, (INT32)dx, (INT32)dy, limit) <= limit) { hit = TRUE; hx = dx; hy = dy; break; }
#undef AT
#undef FITS
    if (!hit) return FALSE;
    m->ldx = (INT32)hx; m->ldy = (INT32)hy; m->lhave = TRUE;
    *x = (UINT32)(bx + hx); *y = (UINT32)(by + hy);
    return TRUE;
}
