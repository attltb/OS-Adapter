/* logcon.c — the Host Log as a scrolling text console (logcon.h). */
#include <stdio.h>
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

#define UF_CACHE 512

#define CELL_WIDE_TAIL 0xFFFFFFFFu   /* right half of a two-cell glyph */

/* A cell = code point | ink << 24.  Inks 0..LOG_SRC_KERNEL are the log's own source tags (tools/serial.h), the colours
 * the Host Log app gives them; the rest are the prompt row's. */
#define CELL_CP(v)  ((v) & 0x001FFFFFu)
#define CELL_INK(v) ((v) >> 24)
enum { INK_DIM = 16, INK_PROMPT, INK_CURSOR };
static UINT32 ink_rgb(UINT32 ink)
{
    switch (ink) {
    case LOG_SRC_E9:      return 0x0055FFFFu;
    case LOG_SRC_402:     return 0x0055FF55u;
    case LOG_SRC_CON_IN:  return 0x00FFFF55u;
    case LOG_SRC_CON_OUT: return 0x00FF55FFu;
    case LOG_SRC_KERNEL:  return 0x00FFA050u;             /* UI_LOG_KERNEL */
    case INK_DIM:         return 0x00606060u;
    case INK_PROMPT:      return 0x00FFFFFFu;
    default:              return LC_FG;
    }
}

/* ---- the prompt row (every log screen shows the same one) --------------- */

static struct { volatile int lock; volatile UINT32 gen; BOOLEAN focus; char text[LOGCON_PROMPT_MAX + 1]; } g_prompt;

static void prompt_lock(void)   { while (__sync_lock_test_and_set(&g_prompt.lock, 1)) __asm__ volatile("pause"); }
static void prompt_unlock(void) { __sync_lock_release(&g_prompt.lock); }

void logcon_prompt_set(BOOLEAN focus, const char *text)
{
    prompt_lock();
    if (focus != g_prompt.focus || strncmp(g_prompt.text, text, LOGCON_PROMPT_MAX)) {
        g_prompt.focus = focus;
        strncpy(g_prompt.text, text, LOGCON_PROMPT_MAX);
        g_prompt.text[LOGCON_PROMPT_MAX] = 0;
        __atomic_fetch_add(&g_prompt.gen, 1, __ATOMIC_ACQ_REL);
    }
    prompt_unlock();
}
UINT32 logcon_prompt_gen(void) { return __atomic_load_n(&g_prompt.gen, __ATOMIC_ACQUIRE); }

struct logcon {
    UINT32 w, h;                  /* screen, pixels */
    UINT32 cw, ch;                /* cell, pixels */
    UINT32 cols, rows;            /* the last row is the prompt's */
    const UINT8  *t_bits;         /* the Terminus size in use */
    const UINT32 *t_cp;
    const UINT16 *t_glyph;
    UINT32 t_count;
    UINT32 t_bpr;                 /* bytes per glyph row */
    UINT32 stroke_w, stroke_h;    /* its strokes, pixels */
    struct ufg *uf;               /* Unifont glyphs in this cell size, by code point */
    UINT32 *grid, *prev;          /* rows*cols code points (0 = blank) */
    UINT32 *vis;                  /* layout ring: rows*cols */
    char   *win;                  /* linear copy of the ring's tail */
    UINT8  *win_src;              /* … and of its source tags */
    UINT32 win_cap;
    UINT32 *line;                 /* one pixel row */
    UINT32 last_head, last_used, last_prompt;
    /* scrolled back: a copy of the whole ring from the moment it began, so new lines do not move the view */
    char   *hist; UINT8 *hist_src;
    UINT32 hist_n, hist_rows;     /* bytes · visual rows */
    UINT32 back;                  /* rows between the view's last row and the newest; 0 = live */
    BOOLEAN moved;
    BOOLEAN drawn;                /* the first frame went out */
};

/* The font size: the one whose line comes out closest to LC_LINE_UM tall on this
 * monitor (2026-11-18 user: 5.5 mm), from the monitor's physical width — a pixel
 * count alone said nothing (1600x900 on a 20" monitor took 16x32 = 8.8 mm lines).
 * Without a size from the monitor, assume 96 dpi.  Ties go to the smaller font. */
#define LC_LINE_UM   5500u            /* µm */
#define LC_PITCH_96  265u             /* µm per pixel at 96 dpi */

static void measure_strokes(logcon_t *c);
static struct ufg *uf_cache_new(void);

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
    /* A small window (the box runner's, a text mode's size): 80 columns before the size of the letters. */
    while (f > &terminus_fonts[0] && w / f->w < 80) f--;
    c->w = w; c->h = h;
    c->cw = f->w; c->ch = f->h;
    c->t_bits = f->bits; c->t_cp = f->cp; c->t_glyph = f->glyph; c->t_count = f->count;
    c->t_bpr   = (c->cw + 7) / 8;
    c->cols = w / c->cw; c->rows = h / c->ch;
    if (!c->cols || c->rows < 2) { free(c); return NULL; }
    UINTN cells = (UINTN)c->cols * c->rows;
    c->win_cap = (UINT32)(cells * 4 + 4096);            /* the most bytes that can be on screen */
    if (c->win_cap > SERIAL_LOG_SIZE) c->win_cap = SERIAL_LOG_SIZE;
    c->grid = calloc(cells, sizeof(UINT32));
    c->prev = calloc(cells, sizeof(UINT32));
    c->vis  = calloc(cells, sizeof(UINT32));
    c->win  = malloc(c->win_cap);
    c->win_src = malloc(c->win_cap);
    c->line = malloc((size_t)w * sizeof(UINT32));
    c->uf   = uf_cache_new();
    if (!c->grid || !c->prev || !c->vis || !c->win || !c->win_src || !c->line || !c->uf) { logcon_free(c); return NULL; }
    measure_strokes(c);
    return c;
}

void logcon_free(logcon_t *c)
{
    if (!c) return;
    free(c->grid); free(c->prev); free(c->vis); free(c->win); free(c->win_src); free(c->line);
    free(c->hist); free(c->hist_src); free(c->uf);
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

/* A Unifont glyph in this console's cell (2026-12-30 user: Hangul looked broken at 10x20).  Unifont has one size, 16
 * tall.  Twice that is each pixel doubled; between, columns and rows are inserted, and copying a neighbour into them
 * drew some strokes two pixels wide and others one.  An inserted line only carries on what crosses it — a stroke that
 * runs along it is not drawn twice — so every stroke stays one pixel, as Terminus has them at 20 and 24; where its own
 * are two (28) the strokes are widened after, unless that would close a gap. */
#define UF_MAX 32
typedef struct ufg { UINT32 cp; UINT32 row[UF_MAX]; } ufg_t;       /* row bit 31 = the left column */

static ufg_t *uf_cache_new(void) { return calloc(UF_CACHE, sizeof(ufg_t)); }      /* cp 0 is never drawn */
static UINT32 uf_cut(UINT32 i, UINT32 from, UINT32 add) { return (2 * (i + 1) * from + add + 1) / (2 * (add + 1)); }

/* g[y][x], h rows of w columns -> `to` columns; tr = the same on rows */
#define G(y, x) (tr ? g[x][y] : g[y][x])
static void uf_stretch(UINT8 g[UF_MAX][UF_MAX], UINT32 h, UINT32 w, UINT32 to, BOOLEAN tr)
{
    UINT8 out[UF_MAX];
    UINT8 src[UF_MAX][UF_MAX];
    const UINT32 add = to - w;
    for (UINT32 y = 0; y < h; y++) for (UINT32 x = 0; x < w; x++) src[y][x] = G(y, x);
    for (UINT32 y = 0; y < h; y++) {
        UINT32 n = 0, c = 0;
        for (UINT32 x = 0; x < w; x++) {
            const UINT8 a = src[y][x], b = x + 1 < w ? src[y][x + 1] : 0;
            out[n++] = a;
            for (; c < add && uf_cut(c, w, add) == x + 1; c++) {
                UINT8 v = a && b;
                if (a && !b && x + 1 < w)                          /* a slanted stroke's step: keep it joined */
                    v = (y > 0     && src[y - 1][x + 1] && !src[y - 1][x]) ||
                        (y + 1 < h && src[y + 1][x + 1] && !src[y + 1][x]);
                out[n++] = v;
            }
        }
        for (UINT32 x = 0; x < to; x++) { if (tr) g[x][y] = out[x]; else g[y][x] = out[x]; }
    }
}
#undef G

static void uf_build(const logcon_t *c, const UINT8 *u, BOOLEAN wide, UINT32 *row)
{
    const UINT32 uw = wide ? 16 : 8, pw = wide ? 2 * c->cw : c->cw, ph = c->ch;
    UINT8 g[UF_MAX][UF_MAX]; memset(g, 0, sizeof g);
    const BOOLEAN whole = pw % uw == 0 && ph % 16 == 0;
    if (whole) {
        for (UINT32 y = 0; y < ph; y++) for (UINT32 x = 0; x < pw; x++) {
            UINT32 ur = y * 16 / ph, ux = x * uw / pw;
            g[y][x] = (u[wide ? ur * 2 + ux / 8 : ur] >> (7 - (ux & 7))) & 1;
        }
    } else {
        for (UINT32 y = 0; y < 16; y++) for (UINT32 x = 0; x < uw; x++)
            g[y][x] = (u[wide ? y * 2 + x / 8 : y] >> (7 - (x & 7))) & 1;
        uf_stretch(g, 16, uw, pw, FALSE);
        uf_stretch(g, pw, 16, ph, TRUE);
        for (UINT32 k = 1; k < c->stroke_w; k++)
            for (UINT32 y = 0; y < ph; y++) for (UINT32 x = pw - 1; x > 0; x--)
                if (!g[y][x] && g[y][x - 1] && !(x + 1 < pw && g[y][x + 1])) g[y][x] = 1;
        for (UINT32 k = 1; k < c->stroke_h; k++)
            for (UINT32 x = 0; x < pw; x++) for (UINT32 y = ph - 1; y > 0; y--)
                if (!g[y][x] && g[y - 1][x] && !(y + 1 < ph && g[y + 1][x])) g[y][x] = 1;
    }
    for (UINT32 y = 0; y < ph; y++) {
        row[y] = 0;
        for (UINT32 x = 0; x < pw; x++) row[y] |= (UINT32)g[y][x] << (31 - x);
    }
}

static const UINT32 *uf_cell(logcon_t *c, UINT32 cp, const UINT8 *u, BOOLEAN wide)
{
    ufg_t *e = &c->uf[cp % UF_CACHE];
    if (e->cp != cp) { uf_build(c, u, wide, e->row); e->cp = cp; }
    return e->row;
}

/* How wide Terminus draws an upright and a level stroke at this size: across '|', down '-'. */
static void measure_strokes(logcon_t *c)
{
    INT32 bar = t_lookup(c, '|'), dash = t_lookup(c, '-');
    c->stroke_w = c->stroke_h = 1;
    if (bar < 0 || dash < 0) return;
    const UINT8 *b = c->t_bits + (size_t)bar * c->ch * c->t_bpr + (size_t)(c->ch / 2) * c->t_bpr;
    const UINT8 *d = c->t_bits + (size_t)dash * c->ch * c->t_bpr;
    UINT32 w = 0, h = 0;
    for (UINT32 x = 0; x < c->cw; x++) w += (b[x >> 3] >> (7 - (x & 7))) & 1;
    for (UINT32 y = 0; y < c->ch; y++) h += (d[(size_t)y * c->t_bpr + (c->cw / 2 >> 3)] >> (7 - (c->cw / 2 & 7))) & 1;
    if (w) c->stroke_w = w;
    if (h) c->stroke_h = h;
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
 * fills from the top and scrolls once full, like fbcon.  stop = end after that many
 * visual rows (0 = all of them).  Returns the visual rows laid out. */
static UINT32 layout(logcon_t *c, const UINT8 *p, const UINT8 *src, UINT32 n, UINT32 stop)
{
    const UINT32 cols = c->cols, rows = c->rows - 1;      /* the prompt has the last one */
    UINT32 nvis = 0;                 /* visual rows produced */
    UINT32 col = 0;
    UINT32 *row = c->vis;            /* the row being filled = slot nvis % rows */
    memset(row, 0, cols * sizeof(UINT32));

#define NEW_ROW() do { if (stop && nvis + 1 >= stop) goto done; nvis++; row = c->vis + (size_t)(nvis % rows) * cols; \
                       memset(row, 0, cols * sizeof(UINT32)); col = 0; } while (0)

    for (UINT32 i = 0; i < n; ) {
        UINT32 cp, k = utf8_next(p + i, n - i, &cp), ink = (UINT32)src[i] << 24;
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
        row[col] = CELL_CP(cp) | ink;
        if (w == 2) row[col + 1] = CELL_WIDE_TAIL;
        col += w;
    }
#undef NEW_ROW
done:;

    UINT32 total = nvis + 1;                         /* the row in progress counts — it holds the cursor */
    UINT32 shown = total < rows ? total : rows;
    UINT32 first = total - shown;
    memset(c->grid, 0, (size_t)c->rows * cols * sizeof(UINT32));
    for (UINT32 r = 0; r < shown; r++)
        memcpy(c->grid + (size_t)r * cols, c->vis + (size_t)((first + r) % rows) * cols,
               cols * sizeof(UINT32));
    return total;
}

static UINT32 put(logcon_t *c, UINT32 col, const char *s, UINT32 ink)
{
    UINT32 *g = c->grid + (size_t)(c->rows - 1) * c->cols;
    for (; *s && col < c->cols; s++) g[col++] = (UINT8)*s | (ink << 24);
    return col;
}

/* «> » and what is being typed (its tail when it is longer than the row) with a block cursor; without the keyboard —
 * the debug console is closed — the text says how to open it, dim and without a cursor. */
static void layout_prompt(logcon_t *c)
{
    char t[LOGCON_PROMPT_MAX + 1], pos[48] = "";
    prompt_lock();
    BOOLEAN focus = g_prompt.focus;
    memcpy(t, g_prompt.text, sizeof t);
    prompt_unlock();
    if (c->back) snprintf(pos, sizeof pos, " %u lines back  (End = newest) ", c->back);
    UINT32 plen = (UINT32)strlen(pos), n = (UINT32)strlen(t);
    if (plen + 24 > c->cols) plen = 0;
    UINT32 room = c->cols - plen > 3 ? c->cols - plen - 3 : 0;
    UINT32 col = put(c, 0, "> ", focus ? INK_PROMPT : INK_DIM);
    col = put(c, col, t + (n > room ? n - room : 0), focus ? INK_PROMPT : INK_DIM);
    if (focus) put(c, col, " ", INK_CURSOR);
    if (plen) put(c, c->cols - plen, pos, INK_DIM);
}

/* The view `pages` back into the log (< 0 = towards the newest line); 0 = the newest. */
void logcon_scroll(logcon_t *c, INT32 pages)
{
    const UINT32 rows = c->rows - 1;
    INT64 back = pages ? (INT64)c->back + (INT64)pages * (INT64)(rows > 2 ? rows - 2 : 1) : 0;
    if (back > 0 && !c->hist) {
        const char *buf; const UINT8 *src; UINT32 head, used;
        serial_log_get(&buf, &src, &head, &used);
        c->hist = malloc(used + 1); c->hist_src = malloc(used + 1);
        if (!c->hist || !c->hist_src) back = 0;
        else {
            for (UINT32 i = 0; i < used; i++) {
                UINT32 k = (head - used + i) & (SERIAL_LOG_SIZE - 1);
                c->hist[i] = buf[k]; c->hist_src[i] = src[k];
            }
            c->hist_n = used;
            c->hist_rows = layout(c, (const UINT8 *)c->hist, c->hist_src, used, 0);
        }
    }
    INT64 most = c->hist && c->hist_rows > rows ? (INT64)(c->hist_rows - rows) : 0;
    if (back > most) back = most;
    if (back <= 0) {
        back = 0;
        free(c->hist); free(c->hist_src);
        c->hist = NULL; c->hist_src = NULL;
    }
    c->back = (UINT32)back;
    c->moved = TRUE;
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
        if (g[x] == CELL_WIDE_TAIL) continue;        /* drawn with its left half */
        UINT32 cp = CELL_CP(g[x]);
        if (CELL_INK(g[x]) == INK_CURSOR) { fill(d, cw, LC_FG); continue; }
        const UINT32 fg = ink_rgb(CELL_INK(g[x]));
        if (cp == 0 || cp == ' ') { fill(d, cw, LC_BG); continue; }
        INT32 gi = t_lookup(c, cp);
        if (gi < 0) {
            BOOLEAN wide = FALSE;
            const UINT8 *u = uf_lookup(cp, &wide);
            if (u) {                                 /* Unifont 8x16 / 16x16, in this cell */
                const UINT32 bits = uf_cell(c, cp, u, wide)[py], px = wide ? 2 * cw : cw;
                for (UINT32 i = 0; i < px; i++) d[i] = (bits >> (31 - i)) & 1 ? fg : LC_BG;
                continue;
            }
            gi = t_lookup(c, '?');
            if (gi < 0) { fill(d, cw, LC_BG); continue; }
        }
        const UINT8 *rowp = c->t_bits + ((size_t)gi * ch + py) * c->t_bpr;
        for (UINT32 i = 0; i < cw; i++)
            d[i] = (rowp[i >> 3] >> (7 - (i & 7))) & 1 ? fg : LC_BG;
    }
    fill(c->line + (size_t)c->cols * cw, c->w - c->cols * cw, LC_BG);
}

UINT32 logcon_update(logcon_t *c, logcon_row_fn row_out, void *ctx)
{
    const char *buf; const UINT8 *src; UINT32 head, used;
    serial_log_get(&buf, &src, &head, &used);
    const UINT32 pgen = logcon_prompt_gen();
    if (c->drawn && !c->moved && pgen == c->last_prompt &&
        (c->back || (head == c->last_head && used == c->last_used))) return 0;
    c->last_head = head; c->last_used = used; c->last_prompt = pgen; c->moved = FALSE;
    if (c->back) {                                   /* scrolled back: out of the frozen copy */
        layout(c, (const UINT8 *)c->hist, c->hist_src, c->hist_n, c->hist_rows - c->back);
        goto paint;
    }

    /* The tail that can reach the screen, copied out of the ring.  Writers keep
     * going while we copy; a line torn here is redrawn whole on the next pass. */
    UINT32 n = used < c->win_cap ? used : c->win_cap;
    UINT32 start = (head - n) & (SERIAL_LOG_SIZE - 1);
    for (UINT32 i = 0; i < n; i++) {
        c->win[i]     = buf[(start + i) & (SERIAL_LOG_SIZE - 1)];
        c->win_src[i] = src[(start + i) & (SERIAL_LOG_SIZE - 1)];
    }
    UINT32 skip = 0;
    if (n < used) {                                  /* begin at a whole line */
        while (skip < n && c->win[skip] != '\n') skip++;
        if (skip < n) skip++;
    }
    layout(c, (const UINT8 *)c->win + skip, c->win_src + skip, n - skip, 0);

paint:
    layout_prompt(c);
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
