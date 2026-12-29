/* logcon.c — the Host Log as a scrolling text console (logcon.h). */
#include <stdlib.h>
#include <string.h>
#include "render/logcon.h"
#include "tools/serial.h"

#include "render/terminus.h"
/* build/unifont_gen.c (tools/gen-unifont.py) — the fallback past Terminus */
extern const UINT8  unifont_page[256];
extern const UINT32 unifont_off[][256];
extern const UINT8  unifont_bits[];

/* The Linux console's default colours (vt.c default_grn/red/blu: 0xaa grey on black). */
#define LC_FG 0x00AAAAAAu
#define LC_BG 0x00000000u

#define CELL_WIDE_TAIL 0xFFFFFFFFu   /* right half of a two-cell glyph */

struct logcon {
    UINT32 w, h;                  /* screen, pixels */
    UINT32 cw, ch;                /* cell, pixels */
    UINT32 cols, rows;
    const UINT8  *t_bits;         /* the Terminus size in use */
    const UINT32 *t_cp;
    const UINT16 *t_glyph;
    UINT32 t_count;
    UINT32 t_bpr;                 /* bytes per glyph row */
    UINT32 *grid, *prev;          /* rows*cols code points (0 = blank) */
    UINT32 *vis;                  /* layout ring: rows*cols */
    char   *win;                  /* linear copy of the ring's tail */
    UINT32 win_cap;
    UINT32 *line;                 /* one pixel row */
    UINT32 last_head, last_used;
    BOOLEAN drawn;                /* the first frame went out */
};

/* The font size: the one whose line comes out closest to LC_LINE_UM tall on this
 * monitor (2026-11-18 user: 5.5 mm), from the monitor's physical width — a pixel
 * count alone said nothing (1600x900 on a 20" monitor took 16x32 = 8.8 mm lines).
 * Without a size from the monitor, assume 96 dpi.  Ties go to the smaller font. */
#define LC_LINE_UM   5500u            /* µm */
#define LC_PITCH_96  265u             /* µm per pixel at 96 dpi */

logcon_t *logcon_new(UINT32 w, UINT32 h, UINT32 mm_w)
{
    logcon_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    UINT32 pitch = (mm_w >= 100 && w) ? (mm_w * 1000u + w / 2) / w : LC_PITCH_96;   /* µm/px */
    const terminus_font_t *f = &terminus_fonts[0];
    UINT32 best = 0xFFFFFFFFu;
    for (UINT32 i = 0; i < terminus_font_count; i++) {
        UINT32 line = terminus_fonts[i].h * pitch;
        UINT32 d = line > LC_LINE_UM ? line - LC_LINE_UM : LC_LINE_UM - line;
        if (d < best) { best = d; f = &terminus_fonts[i]; }
    }
    c->w = w; c->h = h;
    c->cw = f->w; c->ch = f->h;
    c->t_bits = f->bits; c->t_cp = f->cp; c->t_glyph = f->glyph; c->t_count = f->count;
    c->t_bpr   = (c->cw + 7) / 8;
    c->cols = w / c->cw; c->rows = h / c->ch;
    if (!c->cols || !c->rows) { free(c); return NULL; }
    UINTN cells = (UINTN)c->cols * c->rows;
    c->win_cap = (UINT32)(cells * 4 + 4096);            /* the most bytes that can be on screen */
    if (c->win_cap > SERIAL_LOG_SIZE) c->win_cap = SERIAL_LOG_SIZE;
    c->grid = calloc(cells, sizeof(UINT32));
    c->prev = calloc(cells, sizeof(UINT32));
    c->vis  = calloc(cells, sizeof(UINT32));
    c->win  = malloc(c->win_cap);
    c->line = malloc((size_t)w * sizeof(UINT32));
    if (!c->grid || !c->prev || !c->vis || !c->win || !c->line) { logcon_free(c); return NULL; }
    return c;
}

void logcon_free(logcon_t *c)
{
    if (!c) return;
    free(c->grid); free(c->prev); free(c->vis); free(c->win); free(c->line);
    free(c);
}

void logcon_geometry(const logcon_t *c, UINT32 *cols, UINT32 *rows, UINT32 *cell_w, UINT32 *cell_h)
{
    *cols = c->cols; *rows = c->rows; *cell_w = c->cw; *cell_h = c->ch;
}

/* ---- glyphs ------------------------------------------------------------ */

static INT32 t_lookup(const logcon_t *c, UINT32 cp)
{
    UINT32 lo = 0, hi = c->t_count;
    while (lo < hi) {
        UINT32 mid = (lo + hi) / 2;
        if (c->t_cp[mid] < cp) lo = mid + 1; else hi = mid;
    }
    return (lo < c->t_count && c->t_cp[lo] == cp) ? (INT32)c->t_glyph[lo] : -1;
}

static const UINT8 *uf_lookup(UINT32 cp, BOOLEAN *wide)
{
    if (cp == 0 || cp > 0xFFFF) return NULL;
    UINT8 pg = unifont_page[cp >> 8];
    if (!pg) return NULL;
    UINT32 o = unifont_off[pg - 1][cp & 0xFF];
    if (!o) return NULL;
    *wide = (BOOLEAN)(o >> 31);
    return &unifont_bits[o & 0x7FFFFFFFu];
}

static BOOLEAN cp_combining(UINT32 cp)
{
    return (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
           (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
           (cp >= 0xFE20 && cp <= 0xFE2F) || cp == 0x200B || cp == 0xFEFF;
}

/* Cells a code point takes: 0 (dropped), 1 or 2. */
static UINT32 cp_cells(const logcon_t *c, UINT32 cp)
{
    if (cp_combining(cp)) return 0;
    if (t_lookup(c, cp) >= 0) return 1;
    BOOLEAN wide = FALSE;
    if (uf_lookup(cp, &wide)) return wide ? 2 : 1;
    return 1;                                            /* drawn as '?' */
}

static UINT32 utf8_next(const UINT8 *p, UINT32 n, UINT32 *cp)
{
    UINT32 c0 = p[0];
    if (c0 < 0x80) { *cp = c0; return 1; }
    UINT32 len = c0 >= 0xF0 ? 4 : c0 >= 0xE0 ? 3 : c0 >= 0xC0 ? 2 : 0;
    if (!len || len > n) { *cp = 0xFFFD; return 1; }
    UINT32 v = c0 & (0x7F >> len);
    for (UINT32 i = 1; i < len; i++) {
        if ((p[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        v = (v << 6) | (p[i] & 0x3F);
    }
    *cp = v;
    return len;
}

/* ---- layout ------------------------------------------------------------ */

/* Lay the window out into visual rows (wrapping at cols), keeping the last `rows` of
 * them in c->vis as a ring; then copy them top-aligned into c->grid — the console
 * fills from the top and scrolls once full, like fbcon. */
static void layout(logcon_t *c, const UINT8 *p, UINT32 n)
{
    const UINT32 cols = c->cols, rows = c->rows;
    UINT32 nvis = 0;                 /* visual rows produced */
    UINT32 col = 0;
    UINT32 *row = c->vis;            /* the row being filled = slot nvis % rows */
    memset(row, 0, cols * sizeof(UINT32));

#define NEW_ROW() do { nvis++; row = c->vis + (size_t)(nvis % rows) * cols; \
                       memset(row, 0, cols * sizeof(UINT32)); col = 0; } while (0)

    for (UINT32 i = 0; i < n; ) {
        UINT32 cp, k = utf8_next(p + i, n - i, &cp);
        i += k;
        if (cp == '\n') { NEW_ROW(); continue; }
        if (cp == '\r') continue;
        if (cp == '\t') {
            UINT32 to = (col / 8 + 1) * 8;
            if (to > cols) to = cols;
            col = to;
            if (col >= cols) NEW_ROW();
            continue;
        }
        if (cp < 0x20 || cp == 0x7F) continue;
        UINT32 w = cp_cells(c, cp);
        if (!w) continue;
        if (col + w > cols) NEW_ROW();
        row[col] = cp;
        if (w == 2) row[col + 1] = CELL_WIDE_TAIL;
        col += w;
    }
#undef NEW_ROW

    UINT32 total = nvis + 1;                         /* the row in progress counts — it holds the cursor */
    UINT32 shown = total < rows ? total : rows;
    UINT32 first = total - shown;
    memset(c->grid, 0, (size_t)rows * cols * sizeof(UINT32));
    for (UINT32 r = 0; r < shown; r++)
        memcpy(c->grid + (size_t)r * cols, c->vis + (size_t)((first + r) % rows) * cols,
               cols * sizeof(UINT32));
}

/* ---- drawing ----------------------------------------------------------- */

static void fill(UINT32 *d, UINT32 n, UINT32 v) { for (UINT32 i = 0; i < n; i++) d[i] = v; }

/* Pixel row py (0..ch-1) of text row r into c->line. */
static void draw_line(logcon_t *c, UINT32 r, UINT32 py)
{
    const UINT32 *g = c->grid + (size_t)r * c->cols;
    const UINT32 cw = c->cw, ch = c->ch;
    for (UINT32 x = 0; x < c->cols; x++) {
        UINT32 *d = c->line + (size_t)x * cw;
        UINT32 cp = g[x];
        if (cp == CELL_WIDE_TAIL) continue;          /* drawn with its left half */
        if (cp == 0 || cp == ' ') { fill(d, cw, LC_BG); continue; }
        INT32 gi = t_lookup(c, cp);
        if (gi < 0) {
            BOOLEAN wide = FALSE;
            const UINT8 *u = uf_lookup(cp, &wide);
            if (u) {                                 /* Unifont 8x16 / 16x16, scaled to the cell */
                UINT32 uw = wide ? 16 : 8, ur = py * 16 / ch;
                UINT32 bits = wide ? ((UINT32)u[ur * 2] << 8) | u[ur * 2 + 1] : u[ur];
                UINT32 px = wide ? 2 * cw : cw;
                for (UINT32 i = 0; i < px; i++)
                    d[i] = (bits >> (uw - 1 - i * uw / px)) & 1 ? LC_FG : LC_BG;
                continue;
            }
            gi = t_lookup(c, '?');
            if (gi < 0) { fill(d, cw, LC_BG); continue; }
        }
        const UINT8 *rowp = c->t_bits + ((size_t)gi * ch + py) * c->t_bpr;
        for (UINT32 i = 0; i < cw; i++)
            d[i] = (rowp[i >> 3] >> (7 - (i & 7))) & 1 ? LC_FG : LC_BG;
    }
    fill(c->line + (size_t)c->cols * cw, c->w - c->cols * cw, LC_BG);
}

UINT32 logcon_update(logcon_t *c, logcon_row_fn row_out, void *ctx)
{
    const char *buf; const UINT8 *src; UINT32 head, used;
    serial_log_get(&buf, &src, &head, &used);
    if (c->drawn && head == c->last_head && used == c->last_used) return 0;
    c->last_head = head; c->last_used = used;

    /* The tail that can reach the screen, copied out of the ring.  Writers keep
     * going while we copy; a line torn here is redrawn whole on the next pass. */
    UINT32 n = used < c->win_cap ? used : c->win_cap;
    UINT32 start = (head - n) & (SERIAL_LOG_SIZE - 1);
    for (UINT32 i = 0; i < n; i++) c->win[i] = buf[(start + i) & (SERIAL_LOG_SIZE - 1)];
    UINT32 skip = 0;
    if (n < used) {                                  /* begin at a whole line */
        while (skip < n && c->win[skip] != '\n') skip++;
        if (skip < n) skip++;
    }
    layout(c, (const UINT8 *)c->win + skip, n - skip);

    UINT32 emitted = 0;
    for (UINT32 r = 0; r < c->rows; r++) {
        UINT32 *g = c->grid + (size_t)r * c->cols, *p = c->prev + (size_t)r * c->cols;
        if (c->drawn && memcmp(g, p, c->cols * sizeof(UINT32)) == 0) continue;
        memcpy(p, g, c->cols * sizeof(UINT32));
        for (UINT32 py = 0; py < c->ch; py++) {
            draw_line(c, r, py);
            row_out(ctx, r * c->ch + py, c->line, c->w);
            emitted++;
        }
    }
    if (!c->drawn) {                                 /* the strip below the last text row */
        fill(c->line, c->w, LC_BG);
        for (UINT32 y = c->rows * c->ch; y < c->h; y++) { row_out(ctx, y, c->line, c->w); emitted++; }
        c->drawn = TRUE;
    }
    return emitted;
}
