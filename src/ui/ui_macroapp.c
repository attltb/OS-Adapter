/*
 * ui_macroapp.c — Layer 3 «Input & Output Macro»: the Scripts view (DESIGN-MACRO.md §11.2 · §11.3 · step 1 of §11.7).
 *
 * Left: MACRO/ *.LUA (rules · errors per file).  Right: the open file in a text editor — line numbers, Lua colours,
 * selection, cut/copy/paste (the app's own clipboard), undo/redo, find/replace, go to line.  Ctrl+S writes the file
 * and reads the macros again; the lines the engine reported errors on turn red and the caret line's message shows on
 * the bottom border.  One file is open at a time; leaving it with changes asks first.
 *
 * The text is one byte buffer (UTF-8, '\n' lines) with a line-start index rebuilt after each edit — a script is at
 * most 1 MB (the engine's limit), so a memmove per key is nothing.  Every edit is one replace(off, n, text) and that
 * is what undo records.
 */
#include "ui/ui_macroapp.h"
#include "ui/ui_mscreen.h"
#include "ui/ui_macroins.h"
#include "ui/ui_macroimg.h"
#include "driver/hotkey.h"
#include "ui/ui_draw.h"
#include "ui/ui_palette.h"
#include "ui/layer3_chrome.h"
#include "ui/ui_modal.h"
#include "ui/ui_toast.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "driver/kbd_dev.h"
#include "driver/input_router.h"
#include "fs/meta.h"
#include "tools/macro.h"
#include "tools/serial.h"
#include <efilib.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ---- layout (cells) ---- */
#define ROW_TOP      1                      /* the box's top border */
#define ROW_BOT      23                     /* its bottom border */
#define ROW_FIRST    2
#define VIS          (ROW_BOT - ROW_FIRST)  /* 21 text rows */
#define GUT_X        1                      /* line numbers: 4 digits + a space */
#define TXT_X        6
#define TXT_W        73                     /* cols 6..78 — long lines wrap (Host Log's way) */
#define SB_X         79
/* the Scripts list — the first screen; Enter opens a script in the editor, Esc there comes back (12-28 user) */
#define LIST_Y       (ROW_FIRST + 1)        /* under the column heads */
#define LVIS         (ROW_BOT - LIST_Y)

#define MACRO_DIR    "/MACRO"
#define TEXT_MAX     (1u << 20)             /* the engine reads 1 MB of a file at most */
#define MAX_FILES    64
#define MAX_ERRS     64
#define UNDO_MAX     2000
#define TABW         4                      /* a tab shows to the next multiple of 4 */

/* ---- colours ---- */
enum { C_TEXT, C_KW, C_STR, C_COM, C_NUM, C_API, C_BLANK };
static const UINT32 tok_fg[] = { CGA_WHITE, CGA_YELLOW, CGA_LIGHT_CYAN, CGA_LIGHT_GRAY, CGA_LIGHT_MAGENTA, CGA_LIGHT_GREEN, CGA_BLACK };
#define BLANK_BG CGA_CYAN                   /* a blank (§11.11): black on cyan */

/* ---- the files ---- */
typedef struct { char name[META_NAME_MAX]; UINT32 rules, errs; char err1[200]; BOOLEAN on; } file_t;
static file_t files[MAX_FILES];
static UINT32 nfiles;

/* ---- the open text ---- */
static char   *buf;                         /* TEXT_MAX + 1 */
static UINT32  len;
static UINT32 *ls;                          /* line starts */
static UINT8  *lst;                         /* the lexer's state at each line start (long comments / strings) */
static UINT32  nlines, ls_cap;
static UINT32  cur, anc;                    /* caret and selection anchor (byte offsets) — anc == cur: none */
static UINT32  want_col;                    /* the display column up/down keep */
static UINT32  top;                         /* the first visual row shown */
/* visual rows — a line longer than TXT_W wraps (after a space when there is one) */
static UINT32 *vr, *vl;                     /* each row's start offset · its line */
static UINT32 *lfv;                         /* each line's first row */
static UINT32  nvr, vr_cap, lfv_cap;
static char    open_name[META_NAME_MAX];    /* "" = nothing open */
static BOOLEAN have_file;

typedef struct { UINT32 off; char *del; UINT32 dlen; char *ins; UINT32 ilen; UINT32 cur0, anc0; BOOLEAN typing;
                 INT32 *gone; UINT32 ngone; } undo_t;       /* gone: lmap entries this change ended — {saved line, where it was} */
static undo_t  undo[UNDO_MAX];
static INT32   nundo, undo_pos, saved_pos;   /* saved_pos = undo_pos at the last save · -1 = never again */

static char   *clip; static UINT32 clip_len;

/* Where the lines of the text as the engine read it (the last load or save) are now — its errors and rules name those
 * (2026-12-30: a red line stays on its text when lines come or go above it).  -1 = deleted; undo brings it back. */
static INT32  *lmap;
static UINT32  nlmap, lmap_cap;

typedef struct { UINT32 sline; INT32 line; char msg[240]; } err_t;   /* sline: as read · line: now (-1 = its line is gone) */
static err_t   errs[MAX_ERRS];
static UINT32  nerrs;
static char    file_msg[240];               /* an error with no line (the file did not load, …) */

/* ---- app state ---- */
static BOOLEAN focus_list;                  /* the Scripts list is showing (else the editor) */
static char    last_name[META_NAME_MAX];    /* the script closed last — reopened where it was */
static UINT32  last_cur, last_top;
static UINT32  list_sel, list_top;
static BOOLEAN dirty_view;
static ui_macroapp_exit_t exit_req;
static char    find_text[64];
static char    repl_from[64];
static BOOLEAN dragging;
/* the views (§11.2 · §11.5): Scripts (the list, then a script's editor) · Rules · Log — F6 / Ctrl+Tab / View */
enum { V_SCRIPTS, V_RULES, V_LOG, V_COUNT };
static int     view;
static UINT32  rule_sel, rule_top;
static UINT32  log_sel, log_top;            /* log_sel = a line's seq · log_top = the first row shown */
static UINT32  pend_line;                   /* N_OPEN: the line to go to (0 = where it was) */

typedef enum { P_NONE, P_NEW, P_RENAME, P_DELETE, P_UNSAVED, P_FIND, P_RFROM, P_RTO, P_GOTO, P_INSERT, P_RECORD, P_IASK, P_IASKERR, P_ICODE } pend_t;
typedef enum { N_NONE, N_EXIT, N_GUEST, N_OPEN, N_RELOAD, N_LIST } next_t;
static pend_t  pend;
static next_t  pend_next;
static UINT32  pend_file;
static BOOLEAN find_back;

/* ---- the menus ---- */
typedef struct { const char *label, *key; void (*fn)(void); } mi_t;
typedef struct { const char *hot, *rest; UINT32 col; const mi_t *items; UINT32 n; } menu_t;
static INT32   dd_open = -1;                /* the open menu · -1 = none */
static UINT32  dd_item;

static BOOLEAN modified(void) { return have_file && undo_pos != saved_pos; }

/* ================================================================================================ */
/* Text helpers                                                                                     */
/* ================================================================================================ */

static UINT32 line_of(UINT32 off)
{
    UINT32 lo = 0, hi = nlines;
    while (hi - lo > 1) { const UINT32 m = (lo + hi) / 2; if (ls[m] <= off) lo = m; else hi = m; }
    return lo;
}
static UINT32 line_end(UINT32 l) { return l + 1 < nlines ? ls[l + 1] - 1 : len; }

static UINT32 next_off(UINT32 o) { if (o >= len) return len; o++; while (o < len && ((UINT8)buf[o] & 0xC0) == 0x80) o++; return o; }
static UINT32 prev_off(UINT32 o) { if (!o) return 0; o--; while (o && ((UINT8)buf[o] & 0xC0) == 0x80) o--; return o; }

/* cells of the character at o (a tab: to the next stop from column c) */
static UINT32 cell_w(UINT32 o, UINT32 c)
{
    const UINT8 b = (UINT8)buf[o];
    if (b == '\t') return TABW - c % TABW;
    if (b < 0x80) return 1;
    UINT32 cp = 0; ui_decode_utf8((const unsigned char *)buf + o, &cp);
    const UINT32 w = ui_cp_cells(cp);
    return w ? w : 1;
}

static UINT32 dcol(UINT32 l, UINT32 off)
{
    UINT32 c = 0;
    for (UINT32 o = ls[l]; o < off && o < line_end(l); o = next_off(o)) c += cell_w(o, c);
    return c;
}

/* ---- the Lua lexer: colours one line, given the long-bracket state at its start; returns the state at its end.
 * State: 0 = code · 0x40|n = in a long string [=*[ · 0x80|n = in a long comment --[=*[  (n = the '=' count). */
static BOOLEAN long_open(const char *p, UINT32 n, UINT32 i, UINT32 *lvl, UINT32 *olen)
{
    if (i >= n || p[i] != '[') return FALSE;
    UINT32 k = 0;
    while (i + 1 + k < n && p[i + 1 + k] == '=') k++;
    if (i + 1 + k >= n || p[i + 1 + k] != '[' || k > 63) return FALSE;
    *lvl = k; *olen = k + 2;
    return TRUE;
}
static INT32 long_close(const char *p, UINT32 n, UINT32 i, UINT32 lvl)   /* the offset after the close · -1 */
{
    for (; i < n; i++) {
        if (p[i] != ']') continue;
        UINT32 k = 0;
        while (i + 1 + k < n && p[i + 1 + k] == '=') k++;
        if (k == lvl && i + 1 + k < n && p[i + 1 + k] == ']') return (INT32)(i + 2 + k);
    }
    return -1;
}

static const char *const kw[] = { "and", "break", "do", "else", "elseif", "end", "false", "for", "function", "goto", "if",
                                  "in", "local", "nil", "not", "or", "repeat", "return", "then", "true", "until", "while" };

static int word_kind(const char *p, UINT32 n)
{
    char w[40];
    if (n >= sizeof w) return C_TEXT;
    memcpy(w, p, n); w[n] = 0;
    for (UINT32 i = 0; i < sizeof kw / sizeof kw[0]; i++) if (!strcmp(kw[i], w)) return C_KW;
    for (UINT32 i = 0; ; i++) { const char *a = macro_api_name(i); if (!a) break; if (a[0] && !strcmp(a, w)) return C_API; }
    return C_TEXT;
}

static UINT8 lex(const char *p, UINT32 n, UINT8 st, UINT8 *col)
{
#define PAINT(a, b, c) do { if (col) for (UINT32 q_ = (a); q_ < (b); q_++) col[q_] = (UINT8)(c); } while (0)
    UINT32 i = 0;
    if (st) {
        const INT32 e = long_close(p, n, 0, st & 0x3F);
        const int c = (st & 0x80) ? C_COM : C_STR;
        if (e < 0) { PAINT(0, n, c); return st; }
        PAINT(0, (UINT32)e, c); i = (UINT32)e; st = 0;
    }
    while (i < n) {
        const char c = p[i];
        UINT32 lvl, ol;
        if (c == '-' && i + 1 < n && p[i + 1] == '-') {
            if (long_open(p, n, i + 2, &lvl, &ol)) {
                const INT32 e = long_close(p, n, i + 2 + ol, lvl);
                if (e < 0) { PAINT(i, n, C_COM); return (UINT8)(0x80 | lvl); }
                PAINT(i, (UINT32)e, C_COM); i = (UINT32)e; continue;
            }
            PAINT(i, n, C_COM); return 0;
        }
        if (long_open(p, n, i, &lvl, &ol)) {
            const INT32 e = long_close(p, n, i + ol, lvl);
            if (e < 0) { PAINT(i, n, C_STR); return (UINT8)(0x40 | lvl); }
            PAINT(i, (UINT32)e, C_STR); i = (UINT32)e; continue;
        }
        if (c == '"' || c == '\'') {
            UINT32 j = i + 1;
            while (j < n && p[j] != c) j += (p[j] == '\\') ? 2 : 1;
            if (j > n) j = n;
            PAINT(i, j < n ? j + 1 : n, C_STR); i = j < n ? j + 1 : n; continue;
        }
        if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < n && p[i + 1] >= '0' && p[i + 1] <= '9')) {
            UINT32 j = i;
            while (j < n && ((p[j] >= '0' && p[j] <= '9') || (p[j] >= 'a' && p[j] <= 'f') || (p[j] >= 'A' && p[j] <= 'F') ||
                             p[j] == 'x' || p[j] == 'X' || p[j] == '.' || p[j] == 'p' || p[j] == 'P')) j++;
            PAINT(i, j, C_NUM); i = j; continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            UINT32 j = i;
            while (j < n && ((p[j] >= 'a' && p[j] <= 'z') || (p[j] >= 'A' && p[j] <= 'Z') || (p[j] >= '0' && p[j] <= '9') || p[j] == '_')) j++;
            const BOOLEAN field = i > 0 && p[i - 1] == '.' && !(i > 1 && p[i - 2] == '.');     /* t.press is not ours */
            PAINT(i, j, field ? C_TEXT : word_kind(p + i, j - i)); i = j; continue;
        }
        PAINT(i, i + 1, C_TEXT); i++;
    }
    return 0;
#undef PAINT
}

/* ---- blanks (§11.11): <trigger> <condition> <action> <image> <event> <key> outside strings and comments ---- */
static UINT8   colbuf[TEXT_MAX + 1];
static UINT32  nblanks;

/* the blanks of a line whose colours are in col: calls f(a, b, kind) for each · returns how many */
static UINT32 line_blanks(UINT32 l, const UINT8 *col, void (*f)(UINT32 a, UINT32 b, mins_kind_t k, void *c), void *ctx)
{
    const UINT32 a = ls[l], e = line_end(l);
    UINT32 n = 0;
    for (UINT32 o = a; o < e; o++) {
        if (buf[o] != '<' || col[o - a] != C_TEXT) continue;
        UINT32 j = o + 1;
        while (j < e && buf[j] >= 'a' && buf[j] <= 'z') j++;
        if (j >= e || buf[j] != '>' || j == o + 1) continue;
        const mins_kind_t k = ui_macroins_blank_kind(buf + o + 1, j - o - 1);
        if (k >= MI_KINDS) continue;
        if (f) f(o, j + 1, k, ctx);
        n++; o = j;
    }
    return n;
}

static BOOLEAN line_has_lt(UINT32 l) { return memchr(buf + ls[l], '<', line_end(l) - ls[l]) != NULL; }

static void reindex(void)
{
    UINT32 n = 1;
    for (UINT32 i = 0; i < len; i++) if (buf[i] == '\n') n++;
    if (n > ls_cap) {
        ls_cap = n + 1024;
        ls  = realloc(ls, ls_cap * sizeof *ls);
        lst = realloc(lst, ls_cap);
    }
    nlines = 0; ls[nlines++] = 0;
    for (UINT32 i = 0; i < len; i++) if (buf[i] == '\n') ls[nlines++] = i + 1;
    UINT8 st = 0;
    nblanks = 0;
    for (UINT32 l = 0; l < nlines; l++) {
        lst[l] = st;
        const BOOLEAN lt = line_has_lt(l);
        st = lex(buf + ls[l], line_end(l) - ls[l], st, lt ? colbuf : NULL);
        if (lt) nblanks += line_blanks(l, colbuf, NULL, NULL);
    }
    /* the visual rows */
    if (nlines > lfv_cap) { lfv_cap = nlines + 1024; lfv = realloc(lfv, lfv_cap * sizeof *lfv); }
    nvr = 0;
#define PUSH(o_, l_) do { if (nvr == vr_cap) { vr_cap = vr_cap * 2 + 1024; vr = realloc(vr, vr_cap * sizeof *vr); vl = realloc(vl, vr_cap * sizeof *vl); } \
                          vr[nvr] = (o_); vl[nvr] = (l_); nvr++; } while (0)
    for (UINT32 l = 0; l < nlines; l++) {
        lfv[l] = nvr;
        UINT32 rs = ls[l], o = ls[l], c = 0, brk = 0;
        const UINT32 e = line_end(l);
        PUSH(rs, l);
        while (o < e) {
            const UINT32 w = cell_w(o, c);
            if (c + w > TXT_W && o > rs) {
                rs = (brk > rs && brk <= o) ? brk : o;
                PUSH(rs, l);
                c = 0; for (UINT32 q = rs; q < o; q = next_off(q)) c += cell_w(q, c);
                brk = 0;
                continue;
            }
            c += w;
            if (buf[o] == ' ') brk = o + 1;
            o = next_off(o);
        }
    }
#undef PUSH
}

static UINT32 row_end(UINT32 r) { return (r + 1 < nvr && vl[r + 1] == vl[r]) ? vr[r + 1] : line_end(vl[r]); }
static BOOLEAN row_last(UINT32 r) { return !(r + 1 < nvr && vl[r + 1] == vl[r]); }

static UINT32 row_of(UINT32 off)
{
    const UINT32 l = line_of(off);
    UINT32 r = lfv[l];
    while (r + 1 < nvr && vl[r + 1] == l && vr[r + 1] <= off) r++;
    return r;
}

static UINT32 rcol(UINT32 r, UINT32 off)
{
    UINT32 c = 0;
    const UINT32 e = row_end(r);
    for (UINT32 o = vr[r]; o < off && o < e; o = next_off(o)) c += cell_w(o, c);
    return c;
}

/* the offset at a column of a row — not past its end (a wrapped row's end is the next row's start) */
static UINT32 off_at_rcol(UINT32 r, UINT32 col)
{
    UINT32 c = 0, o = vr[r];
    UINT32 e = row_end(r);
    if (!row_last(r) && e > vr[r]) e = prev_off(e);
    while (o < e) { const UINT32 w = cell_w(o, c); if (c + w > col) break; c += w; o = next_off(o); }
    return o;
}

/* ================================================================================================ */
/* Editing — every change is one replace(), and undo keeps it                                       */
/* ================================================================================================ */

static void undo_free(undo_t *u) { free(u->del); free(u->ins); free(u->gone); u->del = u->ins = NULL; u->gone = NULL; u->ngone = 0; }

static INT32 line_now(UINT32 sline) { return sline < nlmap ? lmap[sline] : (INT32)sline; }
static void errs_place(void) { for (UINT32 i = 0; i < nerrs; i++) errs[i].line = line_now(errs[i].sline); }

/* the text is as the engine reads it: every line where it is */
static void lmap_reset(void)
{
    if (nlines > lmap_cap) {
        INT32 *n = realloc(lmap, (nlines + 1024) * sizeof *n);
        if (!n) { nlmap = 0; return; }
        lmap = n; lmap_cap = nlines + 1024;
    }
    nlmap = nlines;
    for (UINT32 i = 0; i < nlmap; i++) lmap[i] = (INT32)i;
    for (INT32 i = 0; i < nundo; i++) { free(undo[i].gone); undo[i].gone = NULL; undo[i].ngone = 0; }   /* of the older text */
}

static UINT32 count_nl(const char *p, UINT32 n) { UINT32 k = 0; for (UINT32 i = 0; i < n; i++) if (p[i] == '\n') k++; return k; }

/* before [off, off + dlen) becomes ins (buf · ls still the old): the lines move; the ones that end go in u->gone */
static void lmap_change(undo_t *u, UINT32 off, UINT32 dlen, const char *ins, UINT32 ilen)
{
    const INT32 k = (INT32)count_nl(buf + off, dlen), m = (INT32)count_nl(ins, ilen);
    if (k == m) return;                                              /* line for line (an indent · Replace All) */
    const INT32 l0 = (INT32)line_of(off), l1 = l0 + k;
    UINT32 b = ls[l0];
    while (b < off && (buf[b] == ' ' || buf[b] == '\t')) b++;
    const BOOLEAN bol = b == off;                                    /* at the line's start: what is on it goes along */
    const BOOLEAN whole1 = off + dlen == line_end((UINT32)l1) && off + dlen > ls[l1];   /* nothing of the last line is left */
    INT32 *g = NULL; UINT32 ng = 0;
    for (UINT32 i = 0; i < nlmap; i++) {
        const INT32 v = lmap[i];
        if (v < l0) continue;                                        /* -1 too */
        if (v > l1) { lmap[i] = v + m - k; continue; }
        if (k ? v == l1 && !whole1 : bol) { lmap[i] = l0 + m; continue; }
        if (v == l0 && !bol) continue;
        if (!k) continue;
        if (!g) g = malloc((size_t)(k + 1) * 2 * sizeof *g);
        if (g && ng <= (UINT32)k) { g[2 * ng] = (INT32)i; g[2 * ng + 1] = v; ng++; }
        lmap[i] = -1;
    }
    if (g) { free(u->gone); u->gone = g; u->ngone = ng; }
}

/* undo · redo: the change backwards, and the lines the change had ended are where they were */
static void lmap_back(undo_t *u, UINT32 off, UINT32 dlen, const char *ins, UINT32 ilen)
{
    INT32 *g = u->gone; const UINT32 n = u->ngone;
    u->gone = NULL; u->ngone = 0;
    lmap_change(u, off, dlen, ins, ilen);
    for (UINT32 i = 0; i < n; i++) if ((UINT32)g[2 * i] < nlmap) lmap[g[2 * i]] = g[2 * i + 1];
    free(g);
}

static void undo_clear(void)
{
    for (INT32 i = 0; i < nundo; i++) undo_free(&undo[i]);
    nundo = undo_pos = saved_pos = 0;
}

static char *dup_n(const char *p, UINT32 n) { char *d = malloc(n + 1); if (d) { memcpy(d, p, n); d[n] = 0; } return d; }

static void raw_replace(UINT32 off, UINT32 dlen, const char *ins, UINT32 ilen)
{
    memmove(buf + off + ilen, buf + off + dlen, len - off - dlen);
    memcpy(buf + off, ins, ilen);
    len = len - dlen + ilen;
    buf[len] = 0;
}

static void keep_caret_visible(void);

static BOOLEAN replace(UINT32 off, UINT32 dlen, const char *ins, UINT32 ilen, BOOLEAN typing)
{
    if (!have_file) return FALSE;
    if (len - dlen + ilen > TEXT_MAX) { ui_toast_show("A script is 1 MB at most"); return FALSE; }
    /* typing on: one undo for a run of characters (not across a save, a newline or a jump) */
    undo_t *last = undo_pos ? &undo[undo_pos - 1] : NULL;
    if (typing && last && last->typing && undo_pos == nundo && undo_pos != saved_pos && !dlen && !last->dlen &&
        off == last->off + last->ilen && !(ilen == 1 && ins[0] == '\n')) {
        char *n = realloc(last->ins, last->ilen + ilen + 1);
        if (n) { memcpy(n + last->ilen, ins, ilen); last->ilen += ilen; n[last->ilen] = 0; last->ins = n; goto apply; }
    }
    for (INT32 i = undo_pos; i < nundo; i++) undo_free(&undo[i]);
    nundo = undo_pos;
    if (saved_pos > nundo) saved_pos = -1;
    if (nundo == UNDO_MAX) {                                   /* the oldest goes */
        undo_free(&undo[0]);
        memmove(&undo[0], &undo[1], (UNDO_MAX - 1) * sizeof undo[0]);
        nundo--; undo_pos--; if (saved_pos >= 0) saved_pos--;
    }
    undo_t *u = &undo[nundo++]; undo_pos = nundo;
    u->off = off; u->del = dup_n(buf + off, dlen); u->dlen = dlen; u->ins = dup_n(ins, ilen); u->ilen = ilen;
    u->cur0 = cur; u->anc0 = anc; u->typing = typing; u->gone = NULL; u->ngone = 0;
apply:
    lmap_change(&undo[undo_pos - 1], off, dlen, ins, ilen);
    raw_replace(off, dlen, ins, ilen);
    reindex(); errs_place();
    cur = anc = off + ilen;
    want_col = rcol(row_of(cur), cur);
    keep_caret_visible();
    dirty_view = TRUE;
    return TRUE;
}

static void do_undo(void)
{
    if (!undo_pos) return;
    undo_t *u = &undo[--undo_pos];
    lmap_back(u, u->off, u->ilen, u->del, u->dlen);
    raw_replace(u->off, u->ilen, u->del, u->dlen);
    reindex(); errs_place();
    cur = u->cur0; anc = u->anc0;
    if (cur > len) cur = len;
    if (anc > len) anc = len;
    want_col = rcol(row_of(cur), cur); keep_caret_visible(); dirty_view = TRUE;
}

static void do_redo(void)
{
    if (undo_pos >= nundo) return;
    undo_t *u = &undo[undo_pos++];
    lmap_back(u, u->off, u->dlen, u->ins, u->ilen);
    raw_replace(u->off, u->dlen, u->ins, u->ilen);
    reindex(); errs_place();
    cur = anc = u->off + u->ilen;
    want_col = rcol(row_of(cur), cur); keep_caret_visible(); dirty_view = TRUE;
}

static BOOLEAN sel(UINT32 *a, UINT32 *b)
{
    if (cur == anc) return FALSE;
    *a = cur < anc ? cur : anc; *b = cur < anc ? anc : cur;
    return TRUE;
}

static void insert_text(const char *t, UINT32 n, BOOLEAN typing)
{
    UINT32 a, b;
    if (sel(&a, &b)) replace(a, b - a, t, n, FALSE);
    else replace(cur, 0, t, n, typing);
}

static void copy_sel(void)
{
    UINT32 a, b;
    if (!sel(&a, &b)) return;
    free(clip); clip = dup_n(buf + a, b - a); clip_len = clip ? b - a : 0;
}

/* Tab / Shift+Tab on a selection: indent / unindent its lines by 2 — one undo */
static void indent_lines(BOOLEAN out)
{
    UINT32 a, b;
    sel(&a, &b);
    const UINT32 l0 = line_of(a), l1 = line_of(b > a && b == ls[line_of(b)] ? b - 1 : b);
    const UINT32 s0 = ls[l0], s1 = line_end(l1);
    char *t = malloc((s1 - s0) + 2 * (l1 - l0 + 1) + 1);
    if (!t) return;
    UINT32 n = 0;
    for (UINT32 l = l0; l <= l1; l++) {
        UINT32 o = ls[l];
        const UINT32 e = line_end(l);
        if (out) { for (int k = 0; k < 2 && o < e && buf[o] == ' '; k++) o++; }
        else if (e > o) { t[n++] = ' '; t[n++] = ' '; }
        memcpy(t + n, buf + o, e - o); n += e - o;
        if (l < l1) t[n++] = '\n';
    }
    if (replace(s0, s1 - s0, t, n, FALSE)) { anc = s0; cur = s0 + n; }
    free(t);
}

/* ================================================================================================ */
/* Caret                                                                                            */
/* ================================================================================================ */

static void keep_caret_visible(void)
{
    if (!have_file) return;
    const UINT32 r = row_of(cur);
    if (r < top) top = r;
    if (r >= top + VIS) top = r - VIS + 1;
}

static BOOLEAN is_word(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

typedef enum { M_LEFT, M_RIGHT, M_UP, M_DOWN, M_PGUP, M_PGDN, M_HOME, M_END, M_DOC_HOME, M_DOC_END, M_WLEFT, M_WRIGHT } move_t;

static void move(move_t m, BOOLEAN shift)
{
    if (!have_file) return;
    UINT32 a = cur, b = cur;
    const BOOLEAN had = sel(&a, &b);
    UINT32 l = line_of(cur), vrow = row_of(cur);
    BOOLEAN keep_col = FALSE;
    switch (m) {
    case M_LEFT:  cur = (had && !shift) ? a : prev_off(cur); break;
    case M_RIGHT: cur = (had && !shift) ? b : next_off(cur); break;
    case M_UP:    if (vrow) cur = off_at_rcol(vrow - 1, want_col); else cur = 0; keep_col = TRUE; break;
    case M_DOWN:  if (vrow + 1 < nvr) cur = off_at_rcol(vrow + 1, want_col); else cur = len; keep_col = TRUE; break;
    case M_PGUP:  vrow = vrow > VIS - 1 ? vrow - (VIS - 1) : 0; top = top > VIS - 1 ? top - (VIS - 1) : 0;
                  cur = off_at_rcol(vrow, want_col); keep_col = TRUE; break;
    case M_PGDN:  vrow = vrow + VIS - 1 < nvr ? vrow + VIS - 1 : nvr - 1; top = top + VIS - 1 < nvr ? top + VIS - 1 : top;
                  cur = off_at_rcol(vrow, want_col); keep_col = TRUE; break;
    case M_HOME: {                                     /* the first non-blank, then the column 0 */
        UINT32 o = ls[l];
        while (o < line_end(l) && (buf[o] == ' ' || buf[o] == '\t')) o++;
        cur = (cur == o) ? ls[l] : o; break; }
    case M_END:      cur = line_end(l); break;
    case M_DOC_HOME: cur = 0; break;
    case M_DOC_END:  cur = len; break;
    case M_WLEFT:
        while (cur && !is_word(buf[cur - 1])) cur--;
        while (cur && is_word(buf[cur - 1])) cur--;
        break;
    case M_WRIGHT:
        while (cur < len && is_word(buf[cur])) cur++;
        while (cur < len && !is_word(buf[cur])) cur++;
        break;
    }
    if (!shift) anc = cur;
    if (!keep_col) want_col = rcol(row_of(cur), cur);
    keep_caret_visible();
    dirty_view = TRUE;
}

/* ================================================================================================ */
/* Files                                                                                            */
/* ================================================================================================ */

static BOOLEAN ieq(const char *a, const char *b) { while (*a && *b) { if ((*a | 0x20) != (*b | 0x20)) return FALSE; a++; b++; } return !*a && !*b; }

static BOOLEAN has_lua(const char *n)
{
    const size_t l = strlen(n);
    return l > 4 && ieq(n + l - 4, ".lua");
}

static int name_cmp(const void *a, const void *b) { return strcmp(((const file_t *)a)->name, ((const file_t *)b)->name); }

static void path_of(char *out, size_t cap, const char *name) { snprintf(out, cap, MACRO_DIR "/%s", name); }

static void one_line(char *t) { for (; *t; t++) if (*t == '\n' || *t == '\t' || *t == '\r') *t = ' '; }   /* a traceback */

/* the engine's errors for the open file: "NAME.LUA:12: …" → line 12 */
static void collect_errors(void)
{
    nerrs = 0; file_msg[0] = 0;
    for (UINT32 f = 0; f < nfiles; f++) { files[f].rules = files[f].errs = 0; files[f].err1[0] = 0; }
    const UINT32 n = macro_rule_count();
    for (UINT32 i = 0; i < n; i++) {
        macro_rule_info_t ri;
        if (!macro_rule_info(i, &ri)) continue;
        for (UINT32 f = 0; f < nfiles; f++) if (ieq(files[f].name, ri.file)) {
            if (!ri.file_error) files[f].rules++;
            if (ri.error[0] && !files[f].errs++) {            /* the first one, without "NAME.LUA:" */
                const char *m = ri.error; const size_t fl = strlen(files[f].name);
                for (const char *q = m; *q; q++) {
                    size_t k = 0;
                    while (k < fl && q[k] && (q[k] | 0x20) == (files[f].name[k] | 0x20)) k++;
                    if (k == fl && q[k] == ':') { m = q + k + 1; break; }
                }
                if (*m >= '0' && *m <= '9') snprintf(files[f].err1, sizeof files[f].err1, "line %s", m);
                else snprintf(files[f].err1, sizeof files[f].err1, "%s", m);
                one_line(files[f].err1);
            }
        }
        if (!have_file || !ri.error[0] || !ieq(ri.file, open_name)) continue;
        /* find "<name>:<digits>:" in the message */
        const size_t fl = strlen(open_name);
        const char *m = ri.error, *hit = NULL; UINT32 line = 0;
        for (const char *p = m; *p; p++) {
            size_t k = 0;
            while (k < fl && p[k] && (p[k] | 0x20) == (open_name[k] | 0x20)) k++;
            if (k == fl && p[k] == ':' && p[k + 1] >= '0' && p[k + 1] <= '9') {
                const char *q = p + k + 1; UINT32 v = 0;
                while (*q >= '0' && *q <= '9') v = v * 10 + (UINT32)(*q++ - '0');
                if (*q == ':') { line = v; hit = q + 1; while (*hit == ' ') hit++; break; }
            }
        }
        if (line && nerrs < MAX_ERRS) {
            errs[nerrs].sline = line - 1; errs[nerrs].line = line_now(line - 1);
            snprintf(errs[nerrs].msg, sizeof errs[nerrs].msg, "%s%s%s", ri.file_error ? "" : ri.name, ri.file_error ? "" : ": ", hit);
            one_line(errs[nerrs].msg);
            nerrs++;
        } else if (!file_msg[0]) snprintf(file_msg, sizeof file_msg, "%s", m);
        one_line(file_msg);
    }
}

static void list_dir(void)
{
    nfiles = 0;
    meta_dir_t *d = NULL;
    if (meta_is_mounted() && !EFI_ERROR(meta_opendir(MACRO_DIR, &d)) && d) {
        meta_dirent_t e; BOOLEAN eof = FALSE;
        while (nfiles < MAX_FILES && !EFI_ERROR(meta_readdir(d, &e, &eof)) && !eof)
            if (!e.is_dir && has_lua(e.name)) { snprintf(files[nfiles].name, sizeof files[nfiles].name, "%s", e.name); nfiles++; }
        meta_closedir(d);
    }
    qsort(files, nfiles, sizeof files[0], name_cmp);
    for (UINT32 i = 0; i < nfiles; i++) files[i].on = macro_file_on(files[i].name);
    if (list_sel >= nfiles) list_sel = nfiles ? nfiles - 1 : 0;
    collect_errors();
    dirty_view = TRUE;
}

static INT32 file_index(const char *name) { for (UINT32 i = 0; i < nfiles; i++) if (ieq(files[i].name, name)) return (INT32)i; return -1; }

static BOOLEAN load_file(const char *name)
{
    char path[META_NAME_MAX + 16]; UINTN got = 0;
    path_of(path, sizeof path, name);
    if (EFI_ERROR(meta_read_file(path, buf, TEXT_MAX, &got))) { ui_modal_info("Open Script", "The file cannot be read (1 MB at most)."); return FALSE; }
    /* CR LF → LF (a file written on another OS) */
    UINT32 n = 0;
    for (UINTN i = 0; i < got; i++) if (!(buf[i] == '\r' && i + 1 < got && buf[i + 1] == '\n')) buf[n++] = buf[i];
    len = n; buf[len] = 0;
    snprintf(open_name, sizeof open_name, "%s", name);
    have_file = TRUE;
    undo_clear();
    cur = anc = 0; want_col = 0; top = 0;
    reindex(); lmap_reset();
    collect_errors();
    const INT32 i = file_index(name);
    if (i >= 0) list_sel = (UINT32)i;
    dirty_view = TRUE;
    return TRUE;
}

static BOOLEAN save_file(void)
{
    if (!have_file) return TRUE;
    char path[META_NAME_MAX + 16];
    path_of(path, sizeof path, open_name);
    meta_mkdir(MACRO_DIR);
    if (EFI_ERROR(meta_write_file(path, buf, len))) { ui_modal_info("Save", "The file could not be written."); return FALSE; }
    saved_pos = undo_pos; lmap_reset();
    const BOOLEAN ok = macro_reload();              /* the engine reads them again (running actions end) */
    list_dir();
    if (!ok) ui_toast_show("Saved - the macro engine did not answer");
    else if (nerrs || file_msg[0]) ui_toast_show("Saved - see the red lines");
    else ui_toast_show("Saved and read again");
    serial_printf("[ui-macro] saved %s (%u bytes)\n", open_name, len);
    dirty_view = TRUE;
    return TRUE;
}

/* A name typed for a new / renamed file: up to 8 of A-Z 0-9 _ - (uppercased) · ".LUA" may be typed or not */
static BOOLEAN norm_name(const char *in, char *out, size_t cap)
{
    char b[16]; UINT32 n = 0;
    for (const char *p = in; *p; p++) {
        char c = *p;
        if (c == '.') { if (ieq(p, ".lua")) break; return FALSE; }
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return FALSE;
        if (n >= 8) return FALSE;
        b[n++] = c;
    }
    if (!n) return FALSE;
    b[n] = 0;
    snprintf(out, cap, "%s.LUA", b);
    return TRUE;
}

static void new_file(const char *name)
{
    char path[META_NAME_MAX + 16];
    path_of(path, sizeof path, name);
    if (meta_file_exists(path)) { ui_modal_info("New Script", "A script of that name is there already."); return; }
    char base[16]; snprintf(base, sizeof base, "%s", name); base[strlen(base) - 4] = 0;
    for (char *p = base; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
    char t[512];
    const int n = snprintf(t, sizeof t,
        "-- %s - rules for this machine (Tools > Input & Output Macro)\n"
        "\n"
        "rule{ name = \"%s\",              -- no trigger yet: Run Now or invoke(\"%s\") runs it\n"
        "  run = function(ev)\n"
        "    toast(\"%s\")\n"
        "  end }\n", name, base, base, base);
    meta_mkdir(MACRO_DIR);
    if (EFI_ERROR(meta_write_file(path, t, (UINTN)n))) { ui_modal_info("New Script", "The file could not be written."); return; }
    macro_reload();
    list_dir();
    load_file(name);
    focus_list = FALSE;
}

/* ================================================================================================ */
/* Insert ▶ Image from Screen (§11.4) — what the caret is on says what to pick: image("NAME") = that   */
/* file again · inside image{…} = those areas again (the table is written anew) · else a new one.    */
/* What it makes is shown in the Insert Code box first: Insert · Back (to the picture) · Cancel.     */
/* ================================================================================================ */

static BOOLEAN pick_on;                     /* a pick is out: its code comes to pick_done */
static UINT32  pick_a, pick_b;              /* image{…} picked again: the text it replaces */
static BOOLEAN pick_inline;

static BOOLEAN is_id(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

/* image("NAME") around the caret → its name */
static BOOLEAN caret_on_file_image(char *name, UINTN cap)
{
    const UINT32 l = line_of(cur), a = ls[l], e = line_end(l);
    for (UINT32 p = a; p + 7 <= e; p++) {
        if (memcmp(buf + p, "image(", 6) || (p > a && is_id(buf[p - 1]))) continue;
        UINT32 q = p + 6;
        while (q < e && buf[q] == ' ') q++;
        if (q >= e || (buf[q] != '"' && buf[q] != '\'')) continue;
        const char quote = buf[q]; const UINT32 n0 = ++q;
        while (q < e && buf[q] != quote) q++;
        if (q >= e) continue;
        const UINT32 n1 = q++;
        while (q < e && buf[q] == ' ') q++;
        if (q >= e || buf[q] != ')') continue;
        if (cur < p || cur > q + 1) continue;
        if (n1 - n0 >= cap) return FALSE;
        memcpy(name, buf + n0, n1 - n0); name[n1 - n0] = 0;
        return TRUE;
    }
    return FALSE;
}

/* the image{…} the caret is in → its text [*a, *b) and the areas written in it (x = , y = , w = , h = ) */
static BOOLEAN caret_in_inline(UINT32 *ra, UINT32 *rb, mscr_area_t *area, UINT32 *narea)
{
    const UINT32 lim = cur > 65536 ? cur - 65536 : 0;
    for (UINT32 p = cur + 1 > len ? len : cur + 1; p-- > lim; ) {
        if (p + 6 > len || memcmp(buf + p, "image", 5) || (p && is_id(buf[p - 1]))) continue;
        UINT32 q = p + 5;
        while (q < len && buf[q] == ' ') q++;
        if (q >= len || buf[q] != '{') continue;
        int depth = 0; UINT32 e = q; char inq = 0;
        for (; e < len; e++) {                                /* its closing brace — strings skipped */
            const char c = buf[e];
            if (inq) { if (c == '\\') e++; else if (c == inq) inq = 0; continue; }
            if (c == '"' || c == '\'') inq = c;
            else if (c == '{') depth++;
            else if (c == '}' && --depth == 0) break;
        }
        if (e >= len || cur > e + 1) return FALSE;            /* the nearest one before the caret ends before it */
        *ra = p; *rb = e + 1; *narea = 0;
        int v[4] = { -1, -1, -1, -1 };
        inq = 0;
        for (UINT32 k = q; k < e && *narea < MSCR_MAX_AREAS; k++) {
            const char c = buf[k];
            if (inq) { if (c == '\\') k++; else if (c == inq) inq = 0; continue; }
            if (c == '"' || c == '\'') { inq = c; continue; }
            const int which = c == 'x' ? 0 : c == 'y' ? 1 : c == 'w' ? 2 : c == 'h' ? 3 : -1;
            if (which < 0 || is_id(buf[k - 1]) || (k + 1 < e && is_id(buf[k + 1]))) continue;
            UINT32 t = k + 1;
            while (t < e && buf[t] == ' ') t++;
            if (t >= e || buf[t] != '=') continue;
            t++;
            while (t < e && buf[t] == ' ') t++;
            int n = 0, dig = 0;
            while (t < e && buf[t] >= '0' && buf[t] <= '9' && n < 100000) { n = n * 10 + (buf[t++] - '0'); dig++; }
            if (!dig) continue;
            v[which] = n;
            if (v[0] >= 0 && v[1] >= 0 && v[2] > 0 && v[3] > 0) {
                area[(*narea)++] = (mscr_area_t){ (UINT16)v[0], (UINT16)v[1], (UINT16)v[2], (UINT16)v[3] };
                v[0] = v[1] = v[2] = v[3] = -1;
            }
        }
        return TRUE;
    }
    return FALSE;
}

static void a_pick(void)
{
    if (focus_list || !have_file) { ui_toast_show("Open a script first - the code goes in at its caret"); return; }
    char name[64]; mscr_area_t area[MSCR_MAX_AREAS]; UINT32 narea = 0;
    pick_inline = FALSE;
    if (caret_on_file_image(name, sizeof name)) {
        if (!mscr_exists(name)) { char t[96]; snprintf(t, sizeof t, "No image %.20s yet - a new pick makes it", name); ui_toast_show(t); }
        ui_mscreen_request(mscr_exists(name) ? name : NULL, NULL, 0);
    } else if (caret_in_inline(&pick_a, &pick_b, area, &narea)) {
        pick_inline = TRUE;
        ui_mscreen_request(NULL, area, narea);
    } else ui_mscreen_request(NULL, NULL, 0);
    pick_on = TRUE;
    exit_req = UI_MACROAPP_EXIT_PICK;
}

/* the Insert Code box — the code as it will go in (wrapped at the box's width; a long one is cut short) */
static char ins_code[8192];

/* the box: a head line, the code (its own lines, each wrapped at the box's width · cut short when long), what it writes */
static void show_code_box(const char *head, const char *code, const char *writes, const char *b0, const char *b1, pend_t p)
{
    enum { W = 54, NL = 16 };
    static char ln[NL][W + 1];
    static const char *lines[NL];
    UINT32 n = 0;
    snprintf(ln[n++], W + 1, "%s", head);
    ln[n++][0] = 0;
    const UINT32 room = NL - 1 - 2 - (writes[0] ? 1 : 0);    /* the code's lines: what is left after the others */
    const char *c = code; UINT32 used = 0;
    while (*c && used < room) {
        const char *nl = strchr(c, '\n');
        UINTN k = nl ? (UINTN)(nl - c) : strlen(c), rest = strlen(c);
        if (k > W - 2) {                                       /* break at a space, else at the width */
            k = W - 2;
            for (UINTN j = k; j > W / 2; j--) if (c[j] == ' ') { k = j; break; }
        }
        if (used + 1 == room && k < rest && !(k + 1 == rest && c[k] == '\n')) {
            snprintf(ln[n++], W + 1, "  %.*s...", (int)(k > W - 5 ? W - 5 : k), c); used++; break;
        }
        snprintf(ln[n++], W + 1, "  %.*s", (int)k, c);
        used++;
        c += k;
        if (*c == '\n') c++; else while (*c == ' ') c++;
    }
    if (code[0]) ln[n++][0] = 0;
    if (writes[0]) snprintf(ln[n++], W + 1, "Writes: %s", writes);
    for (UINT32 i = 0; i < n; i++) lines[i] = ln[i];
    ui_modal_3way_lines("Insert Code", lines, n, b0, b1, "Cancel");
    ui_modal_3way_focus(0);
    pend = p;
}

static void show_insert_box(const char *writes)
{
    const BOOLEAN same = !ins_code[0];
    show_code_box(same ? "Code unchanged - it names the image already."
                       : pick_inline ? "This replaces the image{...} at the caret:" : "This goes in at the caret:",
                  ins_code, writes, same ? "Save" : "Insert", "Back", P_INSERT);
}

/* ---- Insert ▶ Record Input (§11.14): the guest runs and what the user gives it is recorded, until the menu hotkey;
 *      then back here with the lines in the box — Insert · Again · Cancel (Esc: Cancel — Back would run the guest) ---- */
static BOOLEAN         rec_wait;            /* we left for a recording: the next enter takes it */
static volatile BOOLEAN rec_ended;          /* the menu hotkey ended it (ui.c, the input thread) */
static char           *rec_code;            /* the lines, for the box */

void ui_macroapp_record_ended(void) { rec_ended = TRUE; }

static void a_record(void)
{
    if (view != V_SCRIPTS || focus_list || !have_file) { ui_toast_show("Open a script first - the recording goes in at its caret"); return; }
    if (!macro_engine_up()) { ui_toast_show("The macros are not running in this machine"); return; }
    rec_wait = TRUE; rec_ended = FALSE;
    exit_req = UI_MACROAPP_EXIT_RECORD;
}

/* ---- where the code goes: a blank F2 was pressed on (its place) · else the caret ---- */
static UINT32      blank_a, blank_b;                 /* blank_b == 0: none */
static mins_kind_t blank_k = MI_KINDS;

typedef struct { UINT32 off, a, b; mins_kind_t k; BOOLEAN hit; } bhit_t;
static void bhit(UINT32 a, UINT32 b, mins_kind_t k, void *x)
{
    bhit_t *q = x;
    if (!q->hit && q->off >= a && q->off <= b) { q->a = a; q->b = b; q->k = k; q->hit = TRUE; }
}

static BOOLEAN blank_at(UINT32 off, UINT32 *a, UINT32 *b, mins_kind_t *k)
{
    const UINT32 l = line_of(off);
    if (!line_has_lt(l)) return FALSE;
    lex(buf + ls[l], line_end(l) - ls[l], lst[l], colbuf);
    bhit_t c = { off, 0, 0, MI_KINDS, FALSE };
    line_blanks(l, colbuf, bhit, &c);
    if (!c.hit) return FALSE;
    *a = c.a; *b = c.b; *k = c.k;
    return TRUE;
}

/* the blank is still there (the text may have changed while a helper ran) */
static BOOLEAN blank_valid(void)
{
    if (!blank_b || blank_b > len) return FALSE;
    UINT32 a, b; mins_kind_t k;
    return blank_at(blank_a, &a, &b, &k) && a == blank_a && b == blank_b && k == blank_k;
}

/* code (lines with '\n') → in the blank, or at the caret · the lines after the first take the caret line's indent ·
 * strip2: the recorder's two leading spaces go · then the caret on the first blank it brought, else after it */
static void put_code(const char *code, BOOLEAN strip2)
{
    const BOOLEAN inb = blank_valid();
    const UINT32 at = inb ? blank_a : cur;
    const UINT32 l = line_of(at), a = ls[l];
    UINT32 ind = 0; while (a + ind < len && (buf[a + ind] == ' ' || buf[a + ind] == '\t')) ind++;
    if (a + ind > at) ind = at - a;
    size_t cap = strlen(code) * 2 + 64 + 64 * (size_t)ind, n = 0;
    char *t = malloc(cap);
    if (!t) return;
    const char *c = code; BOOLEAN first = TRUE;
    while (*c) {
        const char *e = strchr(c, '\n'); const size_t k = e ? (size_t)(e - c) : strlen(c);
        const char *q = c; size_t qk = k;
        if (strip2 && qk >= 2 && q[0] == ' ' && q[1] == ' ') { q += 2; qk -= 2; }
        if (!first) { if (n + 1 + ind + qk + 1 >= cap) break; t[n++] = '\n'; memcpy(t + n, buf + a, ind); n += ind; }
        if (n + qk + 1 >= cap) break;
        memcpy(t + n, q, qk); n += qk;
        first = FALSE;
        c += k; if (*c == '\n') c++;
    }
    t[n] = 0;
    if (inb) { replace(blank_a, blank_b - blank_a, t, (UINT32)n, FALSE); cur = anc = blank_a + (UINT32)n; }
    else insert_text(t, (UINT32)n, FALSE);
    const UINT32 end = cur, start = end - (UINT32)n;
    free(t);
    blank_b = 0; blank_k = MI_KINDS;
    /* the caret on the first blank it brought, else the next one after it: F2 there next */
    (void)start;
    for (UINT32 o = start; o < len && nblanks; o++) {
        UINT32 ba, bb; mins_kind_t bk;
        if (buf[o] == '<' && blank_at(o, &ba, &bb, &bk) && ba == o) { cur = anc = o; break; }
    }
    (void)end;
    want_col = rcol(row_of(cur), cur);
    keep_caret_visible();
}

/* the box said Insert: the recorded lines */
static void insert_recording(void)
{
    if (rec_code) put_code(rec_code, TRUE);
}

static void record_took(void)                /* the enter after a recording */
{
    char why[160] = "";
    free(rec_code);
    rec_code = macro_rec_finish(why, sizeof why);
    if (!rec_code) { ui_modal_info("Record Input", why); return; }
    char head[80]; snprintf(head, sizeof head, "Recorded (%s) - goes in at the caret:", why);
    show_code_box(head, rec_code, "", "Insert", "Again", P_RECORD);
}

void ui_macroapp_pick_done(void)
{
    char writes[160];
    const BOOLEAN on = pick_on;
    pick_on = FALSE;
    dirty_view = TRUE;
    if (!on || !have_file || !ui_mscreen_result(ins_code, sizeof ins_code, writes, sizeof writes)) { ui_mscreen_drop(); return; }
    show_insert_box(writes);
}

/* the box said Insert */
static void insert_picked(void)
{
    if (!ui_mscreen_commit()) return;
    if (!ins_code[0]) { list_dir(); collect_errors(); return; }  /* a file picked again: the code stays */
    if (pick_inline && pick_a < pick_b && pick_b <= len) {
        replace(pick_a, pick_b - pick_a, ins_code, (UINT32)strlen(ins_code), FALSE);
        cur = anc = pick_a + (UINT32)strlen(ins_code);
        want_col = rcol(row_of(cur), cur);
        keep_caret_visible();
    } else put_code(ins_code, FALSE);                        /* at the caret, or in the <image> blank */
}

/* ================================================================================================ */
/* The Insert window's items (§11.11 · ui_macroins.c): the values they ask, then the Insert Code box  */
/* ================================================================================================ */

static const mins_item_t *iq_item;          /* the item being asked about */
static UINT32  iq_n;                        /* the values asked so far */
static char    iq_val[2][256];
static char   *iq_code;                     /* the code for the box */

static void insert_open(void)               /* F2 · the Insert menu: on a blank, its items */
{
    if (view != V_SCRIPTS || focus_list || !have_file) { ui_toast_show("Open a script first - Insert puts code in at its caret"); return; }
    UINT32 a, b; mins_kind_t k;
    if (blank_at(cur, &a, &b, &k)) { blank_a = a; blank_b = b; blank_k = k; }
    else { blank_b = 0; blank_k = MI_KINDS; }
    char nm[64]; UINT32 ra, rb, na; mscr_area_t ar[MSCR_MAX_AREAS];
    ui_macroins_pick_label(blank_k == MI_KINDS && ((caret_on_file_image(nm, sizeof nm) && mscr_exists(nm)) || caret_in_inline(&ra, &rb, ar, &na)));
    ui_macroins_open(blank_k);
    dd_open = -1; dirty_view = TRUE;
}

/* ---- the Press a Key box (MA_KEY · §11.22): the key or chord pressed, by its name as press() takes it ----
 * The key pressed is the answer at once (Enter and Esc too) — the Insert Code box after it is the check (Back · Cancel
 * there · 12-28 user).  A modifier let go with no other key: that modifier alone.  Right click: gives up. */
static BOOLEAN kc_on;
static char    kc_buf[40];
static UINT16  kc_cand;                     /* a modifier down with no other key since */
static const char *kc_title;
static void iq_ask(void);

static BOOLEAN held(UINT16 k) { return kbd_dev_is_pressed(k); }

static BOOLEAN kc_is_mod(UINT16 k)
{
    return k == 0x1D || k == KBD_KEY_E0(0x1D) || k == 0x38 || k == KBD_KEY_E0(0x38) || k == 0x2A || k == 0x36 ||
           k == KBD_KEY_E0(0x5B) || k == KBD_KEY_E0(0x5C);
}

static BOOLEAN key_name_of(UINT16 k, char *out, size_t cap)
{
    const char *n = macro_key_name(k);
    if (n) { snprintf(out, cap, "%s", n); return TRUE; }
    static const char lo[] = "\0\0" "1234567890" "\0\0\0\0" "qwertyuiop" "\0\0\0\0" "asdfghjkl" "\0\0\0\0\0" "zxcvbnm";
    const UINT8 sc = (UINT8)KBD_KEY_CODE(k);
    if (KBD_KEY_IS_E0(k) || sc >= sizeof lo - 1 || !lo[sc]) return FALSE;
    snprintf(out, cap, "%c", lo[sc]);
    return TRUE;
}

static void kc_open(const char *title) { kc_on = TRUE; kc_buf[0] = 0; kc_cand = 0; kc_title = title; dirty_view = TRUE; }

static void kc_use(void)
{
    kc_on = FALSE;
    snprintf(iq_val[iq_n], sizeof iq_val[iq_n], "%s", kc_buf);
    iq_n++; iq_ask();
}

static void kc_key(UINT16 key, BOOLEAN down)
{
    dirty_view = TRUE;
    if (!down) {
        const BOOLEAN alone = kc_cand && key == kc_cand;
        kc_cand = 0;
        if (alone && key_name_of(key, kc_buf, sizeof kc_buf)) kc_use();   /* a modifier on its own */
        return;
    }
    if (kc_is_mod(key)) { kc_cand = key; return; }
    kc_cand = 0;
    const BOOLEAN c = held(0x1D) || held(KBD_KEY_E0(0x1D)), a = held(0x38) || held(KBD_KEY_E0(0x38));
    const BOOLEAN sh = held(0x2A) || held(0x36), w = held(KBD_KEY_E0(0x5B)) || held(KBD_KEY_E0(0x5C));
    char n[24];
    if (!key_name_of(key, n, sizeof n)) return;
    snprintf(kc_buf, sizeof kc_buf, "%s%s%s%s%s", c ? "ctrl+" : "", a ? "alt+" : "", sh ? "shift+" : "", w ? "win+" : "", n);
    kc_use();
}

static void put(surface_t *s, UINT32 col, UINT32 row, const char *t, UINT32 fg, UINT32 bg, UINT32 maxc);
static void kc_draw(surface_t *s)
{
    const UINT32 bw = 60, bh = 8, bx = (UI_COLS - bw) / 2, by = 7;
    ui_fill_rect(s, (bx + 1) * UI_CELL_W, (by + bh) * UI_CELL_H, bw * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, (bx + bw) * UI_CELL_W, (by + 1) * UI_CELL_H, UI_CELL_W, bh * UI_CELL_H, CGA_DARK_GRAY);
    layer3_inner_body_box(s, bx, by, bw, bh);
    char t[64]; snprintf(t, sizeof t, " %s ", kc_title ? kc_title : "Press a Key");
    put(s, bx + (bw - (UINT32)strlen(t)) / 2, by, t, UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG, bw);
    put(s, bx + 3, by + 2, "Press the key - or hold Ctrl, Alt, Shift or Win and", UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, bw - 4);
    put(s, bx + 3, by + 3, "press one for a chord.  Enter and Esc count as keys.", UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, bw - 4);
    put(s, bx + 3, by + 5, "The code comes next: Back or Cancel there if it is not", CGA_DARK_GRAY, UI_PAL_BODY_BG, bw - 4);
    put(s, bx + 3, by + 6, "the one.  Right click: cancel.", CGA_DARK_GRAY, UI_PAL_BODY_BG, bw - 4);
}

static void iq_ask(void)
{
    if (iq_n < 2 && iq_item->ask[iq_n] && iq_item->how[iq_n] == MA_KEY) { kc_open(iq_item->ask[iq_n]); return; }
    if (iq_n < 2 && iq_item->ask[iq_n]) { ui_modal_input(iq_item->ask[iq_n], iq_item->def[iq_n] ? iq_item->def[iq_n] : "", 200); pend = P_IASK; return; }
    /* all asked: the code */
    const char *c = iq_item->code;
    size_t cap = strlen(c) + 2 * 2 * sizeof iq_val[0] + 256, n = 0;
    free(iq_code); iq_code = malloc(cap);
    if (!iq_code) return;
    if (ui_macroins_comment() && (iq_item->kind == MI_RULE || iq_item->kind == MI_ACTION))
        n += (size_t)snprintf(iq_code, cap, "-- %s\n", iq_item->label);
    for (; *c && n + 1 < cap; c++) {
        if (c[0] == '{' && (c[1] == '1' || c[1] == '2') && c[2] == '}') {
            const char *v = iq_val[c[1] - '1'];
            const UINT8 how = iq_item->how[c[1] - '1'];
            for (; *v && n + 3 < cap; v++) {                  /* a Lua string: its quote and backslash escaped */
                if (how == MA_STR && (*v == '"' || *v == '\\')) iq_code[n++] = '\\';
                else if (how == MA_TEXT && *v == '"') iq_code[n++] = '\\';
                iq_code[n++] = *v;
            }
            c += 2; continue;
        }
        iq_code[n++] = *c;
    }
    iq_code[n] = 0;
    char head[96];
    if (blank_valid()) snprintf(head, sizeof head, "This fills the <%s> at the caret:", ui_macroins_blank_name(blank_k));
    else snprintf(head, sizeof head, "This goes in at the caret:");
    show_code_box(head, iq_code, "", "Insert", "Back", P_ICODE);
}

/* the answer to a question: TRUE = taken · FALSE = it said why (asked again) */
static BOOLEAN iq_take(const char *v)
{
    const UINT8 how = iq_item->how[iq_n];
    const char *why = NULL;
    while (*v == ' ') v++;
    if (how == MA_NUM) { char *e; (void)strtod(v, &e); while (*e == ' ') e++; if (!*v || *e) why = "A number, as 5, 0.5 or 0x400."; }
    else if (how == MA_NAME) {
        BOOLEAN ok = (*v >= 'a' && *v <= 'z') || (*v >= 'A' && *v <= 'Z') || *v == '_';
        for (const char *p = v; *p && ok; p++) ok = is_id(*p);
        if (!ok) why = "A name: letters, digits and _, not starting with a digit.";
    } else if (how == MA_RAW && !*v) why = "Give a value.";
    else if (how == MA_HOTKEY) {
        hotkey_binding_t hb;
        if (!hotkey_parse(v, &hb) || !hb.key || hotkey_is_auto(&hb) || !(hb.mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT)))
            why = "A chord with Ctrl or Alt, as Ctrl+Alt+F1 or Alt+Shift+M.";
    } else if (how == MA_STR && !*v && iq_item->def[iq_n] && !iq_item->def[iq_n][0]) why = "Give the text.";
    if (why) { ui_modal_info(iq_item->ask[iq_n], why); pend = P_IASKERR; return FALSE; }   /* then asked again */
    snprintf(iq_val[iq_n], sizeof iq_val[iq_n], "%s", how == MA_TEXT || how == MA_STR ? ui_modal_input_text() : v);
    return TRUE;
}

static void insert_item(const mins_item_t *it)
{
    if (it->special == MS_PICK)   { a_pick(); return; }      /* the <image> blank stays chosen: insert_picked fills it */
    if (it->special == MS_RECORD) { a_record(); return; }
    iq_item = it; iq_n = 0;
    iq_ask();
}

/* ================================================================================================ */
/* Asking first                                                                                     */
/* ================================================================================================ */

static void run_next(next_t n);
static void goto_line(UINT32 l);
static void set_view(int v);
static char tgt_name[META_NAME_MAX];        /* the script a Rename / Delete acts on */

/* back to the Scripts list — the script is put away (where the caret was is kept for the next open) */
static void close_file(void)
{
    if (have_file) { snprintf(last_name, sizeof last_name, "%s", open_name); last_cur = cur; last_top = top; }
    have_file = FALSE; open_name[0] = 0; undo_clear(); len = 0; nerrs = 0; file_msg[0] = 0;
    focus_list = TRUE;
    list_dir();
    const INT32 i = file_index(last_name);
    if (i >= 0) list_sel = (UINT32)i;
}

static void open_file(UINT32 i)
{
    if (i >= nfiles || !load_file(files[i].name)) return;
    if (ieq(files[i].name, last_name)) {                      /* where it was */
        cur = anc = last_cur <= len ? last_cur : len;
        top = last_top < nvr ? last_top : 0;
        want_col = rcol(row_of(cur), cur);
        keep_caret_visible();
    }
    focus_list = FALSE;
    dirty_view = TRUE;
}

static void ask_unsaved(next_t then)
{
    if (!modified()) { run_next(then); return; }
    char b[300]; snprintf(b, sizeof b, "%s has changes that are not saved.", open_name);
    ui_modal_3way("Save Changes", b, "Save", "Don't Save", "Cancel");
    pend = P_UNSAVED; pend_next = then;
}

static void run_next(next_t n)
{
    switch (n) {
    case N_EXIT:   exit_req = UI_MACROAPP_EXIT_BACK; break;
    case N_GUEST:  exit_req = UI_MACROAPP_EXIT_GUEST; break;
    case N_OPEN:   open_file(pend_file);
                   if (have_file && pend_line) goto_line(pend_line);
                   pend_line = 0; view = V_SCRIPTS; break;
    case N_LIST:   close_file(); break;
    case N_RELOAD: { char n_[META_NAME_MAX]; snprintf(n_, sizeof n_, "%s", open_name);
                     macro_reload(); list_dir();
                     if (file_index(n_) >= 0) load_file(n_); else { have_file = FALSE; open_name[0] = 0; }
                     ui_toast_show("Read again from the folder"); break; }
    default: break;
    }
}

/* ================================================================================================ */
/* Find · replace · go to                                                                           */
/* ================================================================================================ */

static INT32 find_from(const char *t, UINT32 from, BOOLEAN back)
{
    const UINT32 n = (UINT32)strlen(t);
    if (!n || n > len) return -1;
    for (UINT32 k = 0; k <= len; k++) {
        UINT32 o;
        if (back) o = (from + len * 2 - 1 - k) % (len + 1);
        else      o = (from + k) % (len + 1);
        if (o + n > len) continue;
        UINT32 j = 0;
        while (j < n) { char x = buf[o + j], y = t[j]; if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; if (x != y) break; j++; }
        if (j == n) return (INT32)o;
    }
    return -1;
}

static void log_find(BOOLEAN back);
static void goto_line(UINT32 l)             /* 1-based · the caret at its start, the line in the middle */
{
    if (!have_file || !l) return;
    const UINT32 t = (l - 1 < nlines ? l - 1 : nlines - 1);
    cur = anc = ls[t]; want_col = 0;
    top = lfv[t] > VIS / 2 ? lfv[t] - VIS / 2 : 0;
    keep_caret_visible();
    dirty_view = TRUE;
}

static void find_go(BOOLEAN back)
{
    if (view == V_LOG) { log_find(back); return; }
    if (!have_file) return;
    if (!find_text[0]) { find_back = back; ui_modal_input("Find", "", sizeof find_text - 1); pend = P_FIND; return; }
    UINT32 a, b;
    const UINT32 from = back ? (sel(&a, &b) ? a : cur) : (sel(&a, &b) ? b : cur);
    const INT32 o = find_from(find_text, from, back);
    if (o < 0) { ui_toast_show("Not found"); return; }
    anc = (UINT32)o; cur = (UINT32)o + (UINT32)strlen(find_text);
    want_col = rcol(row_of(cur), cur);
    { const UINT32 rw = row_of(cur); if (rw < top || rw >= top + VIS) top = rw > VIS / 2 ? rw - VIS / 2 : 0; }
    keep_caret_visible();
    dirty_view = TRUE;
}

static void replace_all(const char *from, const char *to)
{
    const UINT32 fn = (UINT32)strlen(from), tn = (UINT32)strlen(to);
    if (!fn) return;
    UINT32 hits = 0;
    for (INT32 o = 0; (o = find_from(from, (UINT32)o, FALSE)) >= 0 && (UINT32)o + fn <= len; o += (INT32)fn) {
        hits++;
        if ((UINT32)o + fn >= len) break;
        if (hits > len) break;
    }
    /* build the new text in one pass (case-insensitive like Find) */
    UINT64 cap = (UINT64)len + (UINT64)hits * (tn > fn ? tn - fn : 0) + 1;
    if (!hits) { ui_toast_show("Not found"); return; }
    if (cap > TEXT_MAX) { ui_toast_show("A script is 1 MB at most"); return; }
    char *t = malloc((size_t)cap);
    if (!t) return;
    UINT32 n = 0, i = 0, done = 0;
    while (i < len) {
        UINT32 j = 0;
        if (i + fn <= len) { while (j < fn) { char x = buf[i + j], y = from[j]; if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; if (x != y) break; j++; } }
        if (j == fn && i + fn <= len) { memcpy(t + n, to, tn); n += tn; i += fn; done++; }
        else t[n++] = buf[i++];
    }
    const UINT32 keep = cur;
    replace(0, len, t, n, FALSE);
    free(t);
    cur = anc = keep < len ? keep : len;
    keep_caret_visible();
    char m[64]; snprintf(m, sizeof m, "Replaced %u", done); ui_toast_show(m);
}

/* ================================================================================================ */
/* Menu actions                                                                                     */
/* ================================================================================================ */

static void a_new(void)    { ui_modal_input_upper("New Script", "", 8); pend = P_NEW; }
static void a_save(void)   { save_file(); }
static BOOLEAN pick_target(void)           /* the list's selected script, or the one in the editor */
{
    if (focus_list) { if (!nfiles) return FALSE; snprintf(tgt_name, sizeof tgt_name, "%s", files[list_sel].name); }
    else { if (!have_file) return FALSE; snprintf(tgt_name, sizeof tgt_name, "%s", open_name); }
    return TRUE;
}
static void a_toggle(void)                  /* the list's On/Off — an Off script is not read */
{
    if (!focus_list || !nfiles) return;
    file_t *f = &files[list_sel];
    const BOOLEAN on = !f->on;
    if (!macro_file_set_on(f->name, on)) ui_toast_show("The macro engine did not answer");
    list_dir();
    char m[80]; snprintf(m, sizeof m, "%s %s", f->name, on ? "on" : "off - its rules do not run"); ui_toast_show(m);
}
static void a_close(void)  { if (!focus_list) ask_unsaved(N_LIST); }
static void a_rename(void) { if (!pick_target()) return;
                             if (!focus_list && modified()) { ui_modal_info("Rename", "Save the changes first (Ctrl+S)."); return; }
                             char b[16]; snprintf(b, sizeof b, "%s", tgt_name); if (strlen(b) > 4) b[strlen(b) - 4] = 0;
                             ui_modal_input_upper("Rename Script", b, 8); pend = P_RENAME; }
static void a_delete(void) { if (!pick_target()) return; char b[300]; snprintf(b, sizeof b, "Delete %s?  Its rules go away.", tgt_name);
                             ui_modal_confirm("Delete Script", b); pend = P_DELETE; }
static void a_reload(void) { ask_unsaved(N_RELOAD); }
static void a_guest(void)  { if (modified() && !save_file()) return; exit_req = UI_MACROAPP_EXIT_GUEST; }
static void a_exit(void)   { ask_unsaved(N_EXIT); }
static void a_images(void) { ui_macroimg_open(have_file ? open_name : NULL, buf, have_file ? len : 0); dirty_view = TRUE; }   /* §11.16 */
static void a_undo(void)   { do_undo(); }
static void a_redo(void)   { do_redo(); }
static void a_cut(void)    { UINT32 a, b; if (sel(&a, &b)) { copy_sel(); replace(a, b - a, "", 0, FALSE); } }
static void a_copy(void)   { copy_sel(); }
static void a_paste(void)  { if (clip && clip_len) insert_text(clip, clip_len, FALSE); }
static void a_all(void)    { if (!have_file) return; anc = 0; cur = len; dirty_view = TRUE; }
static void a_find(void)   { find_back = FALSE; ui_modal_input("Find", find_text, sizeof find_text - 1); pend = P_FIND; }
static void a_next(void)   { find_go(FALSE); }
static void a_prev(void)   { find_go(TRUE); }
static void a_repl(void)   { if (!have_file) return; ui_modal_input("Replace - Find", find_text, sizeof repl_from - 1); pend = P_RFROM; }
static void a_goto(void)   { if (!have_file) return; ui_modal_input("Go to Line", "", 6); pend = P_GOTO; }
static void a_stop(void)   { macro_stop_actions(); ui_toast_show("Running actions stopped"); }
static void show_help(void);

static const mi_t m_file[] = {
    { "New...",                "Ins",     a_new },
    { "Save",                  "Ctrl+S",  a_save },
    { "Rename...",             "",        a_rename },
    { "Delete...",             "Del",     a_delete },
    { "On / Off",              "Space",   a_toggle },
    { "Close (to the list)",   "Esc",     a_close },
    { "Read Folder Again",     "F5",      a_reload },
    { "Images...",             "",        a_images },
    { "Exit",                  "",        a_exit },
};
static const mi_t m_edit[] = {
    { "Insert...",             "F2",      insert_open },      /* the Insert window (ui_macroins) */
    { "Undo",                  "Ctrl+Z",  a_undo },
    { "Redo",                  "Ctrl+Y",  a_redo },
    { "Cut",                   "Ctrl+X",  a_cut },
    { "Copy",                  "Ctrl+C",  a_copy },
    { "Paste",                 "Ctrl+V",  a_paste },
    { "Select All",            "Ctrl+A",  a_all },
};
static const mi_t m_search[] = {
    { "Find...",               "Ctrl+F",  a_find },
    { "Find Next",             "F3",      a_next },
    { "Find Previous",         "Shift+F3", a_prev },
    { "Replace...",            "Ctrl+H",  a_repl },
    { "Go to Line...",         "Ctrl+G",  a_goto },
};
static const mi_t m_run[] = {
    { "Save & Return to Guest", "F9",     a_guest },
    { "Stop Running Actions",  "",        a_stop },
    { "Keys & Reference",      "F1",      show_help },
};
static void a_v_scripts(void) { set_view(V_SCRIPTS); }
static void a_v_rules(void)   { set_view(V_RULES); }
static void a_v_log(void)     { set_view(V_LOG); }
static const mi_t m_view[] = {
    { "Scripts",               "",        a_v_scripts },
    { "Rules",                 "",        a_v_rules },
    { "Log",                   "",        a_v_log },
    { "Next View",             "F6",      NULL },
};
static const menu_t menus[] = {
    { "F", "ile",   1,  m_file,   sizeof m_file / sizeof m_file[0] },
    { "E", "dit",   7,  m_edit,   sizeof m_edit / sizeof m_edit[0] },
    { "S", "earch", 13, m_search, sizeof m_search / sizeof m_search[0] },
    { "R", "un",    21, m_run,    sizeof m_run / sizeof m_run[0] },
    { "V", "iew",   26, m_view,   sizeof m_view / sizeof m_view[0] },
};
#define MENU_EDIT   1
#define MENU_SEARCH 2
#define NMENUS ((INT32)(sizeof menus / sizeof menus[0]))

static UINT32 menu_w(const menu_t *m)
{
    UINT32 a = 0, b = 0;
    for (UINT32 i = 0; i < m->n; i++) { const UINT32 x = (UINT32)strlen(m->items[i].label), y = (UINT32)strlen(m->items[i].key); if (x > a) a = x; if (y > b) b = y; }
    return a + (b ? b + 2 : 0) + 4;
}

static void menu_run(INT32 m, UINT32 i)
{
    dd_open = -1; dirty_view = TRUE;
    if (m < 0 || m >= NMENUS || i >= menus[m].n) return;
    if (view != V_SCRIPTS && (m == MENU_EDIT || (m == MENU_SEARCH && i >= 3))) {
        ui_toast_show("That is for a script - F6 to the Scripts view"); return;
    }
    if (menus[m].items[i].fn) menus[m].items[i].fn(); else set_view(view + 1);
}

/* F1 — Keys & Script Reference (§11.19): a page over the view, scrolled; Esc / F1 back.  '#' = a heading. */
static const char *const ref_lines[] = {
    "#Keys",
    "Ctrl+S save (the macros are read again)    F9 save & back to the guest",
    "Esc back to the Scripts list    F5 read the folder again",
    "Ctrl+Z / Ctrl+Y undo / redo    Ctrl+X C V cut copy paste    Ctrl+A all",
    "Ctrl+F find    F3 / Shift+F3 next / previous    Ctrl+H replace",
    "Ctrl+G go to line    Ctrl+Left / Right a word",
    "Tab / Shift+Tab on a selection: indent / unindent",
    "F2 Insert: rules, triggers, conditions, actions and data as code - what",
    "   one needs from another stays a blank (<action> ...); F2 on it fills it.",
    "F6 / Ctrl+Tab: the next view - Scripts, Rules, Log",
    "Alt+F E S R V or F10: the menus",
    "Saving reads every script again: running actions end.  Red lines: what",
    "the engine reported (the caret's line shows it on the bottom border).",
    "",
    "#A rule",
    "rule{ name = \"x\", on = <trigger> or { <trigger>, ... },",
    "      when = function(ev) return <condition> end,   -- optional",
    "      mode = \"single\" | \"restart\" | \"queued\" | \"parallel\",",
    "      off = true,                                    -- optional",
    "      run = function(ev) ... end }",
    "single (the default): a start while it runs is dropped.",
    "",
    "#Triggers (on =) and what ev has",
    "Every one: ev.kind = the trigger's name (\"invoke\" for Run Now, invoke()).",
    "hotkey(\"ctrl+alt+f1\")     the chord; the guest does not get it",
    "key(\"a\" | \"ctrl+s\" [, { take = true, up = true }])",
    "                          ev.name, ev.down - take: the guest does not",
    "                          get the key - up: starts on letting go too",
    "mouse_btn(1|2|3 [, opts]) ev.button, ev.down - opts as key()",
    "wheel([opts])             ev.n = notches, more than 0 = up",
    "appears(img [, opts])     ev.name, ev.dx, ev.dy - once each time it comes",
    "changes(img [, opts])     ev.name, ev.dx, ev.dy - when it is no longer so",
    "text(\"s\" [, {row, col, nocase}])  ev.name - on a text-mode screen",
    "every(s) · after(s)       guest seconds (0.1 is fine; about 10 ms steps)",
    "machine(\"start\" | \"snapshot_loaded\")   ev.name",
    "event(\"disk.write\" ...)   the PC's events: ev.<its values>, ev.time",
    "event(\"mine\")             emit(\"mine\", a, b) elsewhere: ev[1], ev[2]",
    "mem(addr, n)              ev.addr, ev.value, ev.bytes, ev.old",
    "io(port [, \"out\"|\"in\"])   ev.port, ev.value, ev.size",
    "The macro's own keys and mouse never start key / mouse_btn / wheel.",
    "",
    "dx, dy (ev.dx, wait_appears, find, matches): how far the image is from",
    "where it was picked - 0, 0 there.  opts: anywhere = true (any place, the",
    "last one first; find does it always) · tolerance = 0 to 5 (% may differ).",
    "",
    "#Checks (if, while, until)",
    "matches(img) · has_text(\"s\") · find(img) -> dx, dy or nil",
    "screen_text(row) -> the row's text · vars.NAME == value",
    "",
    "#Actions",
    "press(\"ctrl+c\" [, hold])   type_text(\"s\" [, gap])   key_down(k) key_up(k)",
    "click([b, hold, n])   mouse_button(b, down)   mouse_move(dx, dy)",
    "mouse_to(x, y [, t]) - the pointer to that pixel: true, or false, why.",
    "   Not in text mode.  If the video card is not told where the pointer is",
    "   (XP's pointer shadow), the first one runs it into the corners: 3-4 s.",
    "mouse_glide(dx, dy [, t])   mouse_wheel(n)   mouse_path{dx, dy, ms, ...}",
    "sleep(s)   wait_appears(img, t)   wait_changes(img, t)   wait_text(s, t)",
    "wait_event(name, t)   toast(s)   log(...)   beep()   play(\"F.WAV\")",
    "screenshot()   invoke(\"rule\", ...) - starts it   emit(\"name\", ...)",
    "call(\"rule\", ...) - starts it and waits: true + its run's returns, or",
    "   false + why (it did not start - its when, or it runs already - or failed)",
    "vars.NAME = v (while the PC runs)   persist.NAME = v (kept on disk)",
    "",
    "#More",
    "guest_time()   screen_size()   screen_pixel(x, y)   events() - their names",
    "pointer() -> x, y, w, h: the pointer and the picture's size, or nil",
    "mem_byte(a)  mem_word(a)  mem_dword(a)  mem_read(a, n)   wait_mem(a, n [, t])",
    "wait_io(port [, t])   host_sleep(s) - seconds of host time",
    "",
    "#Data",
    "image(\"NAME\") - a file from Image from Screen; image{ x =, y =, w =, h =,",
    "\"rrggbb ...\" } - a small one in the script.  F2 > Data has both.",
};
#define NREF ((UINT32)(sizeof ref_lines / sizeof ref_lines[0]))
static BOOLEAN ref_open;
static UINT32  ref_top;

static void show_help(void) { ref_open = TRUE; ref_top = 0; dd_open = -1; dirty_view = TRUE; }

static void ref_scroll(INT32 d)
{
    const UINT32 maxtop = NREF > VIS ? NREF - VIS : 0;
    const INT32 t = (INT32)ref_top + d;
    ref_top = t < 0 ? 0 : (UINT32)t > maxtop ? maxtop : (UINT32)t;
    dirty_view = TRUE;
}

static void ref_key(UINT16 key)
{
    if (!KBD_KEY_IS_E0(key)) { if (KBD_KEY_CODE(key) == 0x3B || KBD_KEY_CODE(key) == 0x01) { ref_open = FALSE; dirty_view = TRUE; } return; }
    switch (KBD_KEY_CODE(key)) {
    case 0x48: ref_scroll(-1); break;
    case 0x50: ref_scroll(1); break;
    case 0x49: ref_scroll(-(INT32)VIS + 1); break;
    case 0x51: ref_scroll((INT32)VIS - 1); break;
    case 0x47: ref_scroll(-(INT32)NREF); break;
    case 0x4F: ref_scroll((INT32)NREF); break;
    default: break;
    }
}

static void put(surface_t *s, UINT32 col, UINT32 row, const char *t, UINT32 fg, UINT32 bg, UINT32 maxc);
static void draw_ref(surface_t *s)
{
    put(s, 2, ROW_TOP, " Keys & Script Reference ", UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG, 40);
    for (UINT32 r = 0; r < VIS && ref_top + r < NREF; r++) {
        const char *l = ref_lines[ref_top + r];
        if (l[0] == '#') put(s, 2, ROW_FIRST + r, l + 1, CGA_YELLOW, UI_PAL_BODY_BG, UI_COLS - 4);
        else put(s, 3, ROW_FIRST + r, l, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, UI_COLS - 5);
    }
    if (ref_top) ui_draw_char(s, (UI_COLS - 3) * UI_CELL_W, ROW_FIRST * UI_CELL_H, 0x1E, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    if (ref_top + VIS < NREF) ui_draw_char(s, (UI_COLS - 3) * UI_CELL_W, (ROW_FIRST + VIS - 1) * UI_CELL_H, 0x1F, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
}

/* ================================================================================================ */
/* Drawing                                                                                          */
/* ================================================================================================ */

static void put(surface_t *s, UINT32 col, UINT32 row, const char *t, UINT32 fg, UINT32 bg, UINT32 maxc)
{
    UINT32 cells = 0;
    const UINTN n = ui_utf8_fit(t, maxc, &cells);
    char b[512];
    const UINTN m = n < sizeof b - 1 ? n : sizeof b - 1;
    memcpy(b, t, m); b[m] = 0;
    ui_draw_string(s, col, row, b, fg, bg);
}

static const err_t *err_on(UINT32 l) { for (UINT32 i = 0; i < nerrs; i++) if (errs[i].line == (INT32)l) return &errs[i]; return NULL; }

static void draw_frame(surface_t *s)
{
    if (have_file) {
        char t[96];
        const INT32 fi = file_index(open_name);
        snprintf(t, sizeof t, " %s%s%s ", open_name, (fi >= 0 && !files[fi].on) ? " (off)" : "", modified() ? " - modified" : "");
        put(s, 2, ROW_TOP, t, modified() ? CGA_YELLOW : UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG, 40);
        const UINT32 l = line_of(cur);
        snprintf(t, sizeof t, " %u:%u ", l + 1, dcol(l, cur) + 1);
        put(s, SB_X - 1 - (UINT32)strlen(t), ROW_TOP, t, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 16);
        /* the bottom border: the caret line's error, else the first one, else a file-level one */
        const err_t *e = err_on(l), *e1 = NULL; UINT32 ne = 0;         /* the ones whose line is still here · the topmost */
        for (UINT32 i = 0; i < nerrs; i++) if (errs[i].line >= 0) { ne++; if (!e1 || errs[i].line < e1->line) e1 = &errs[i]; }
        char m[300] = "";
        if (nblanks) {                                                  /* §11.11 — before the Lua error it causes */
            snprintf(m, sizeof m, " %u blank%s left - F2 on one fills it ", nblanks, nblanks == 1 ? "" : "s");
            put(s, 2, ROW_BOT, m, CGA_BLACK, BLANK_BG, SB_X - 3);
            m[0] = 0;
        }
        else if (e) snprintf(m, sizeof m, " %d: %s ", e->line + 1, e->msg);
        else if (ne) snprintf(m, sizeof m, " %u error%s - line %d: %s ", ne, ne == 1 ? "" : "s", e1->line + 1, e1->msg);
        else if (file_msg[0]) snprintf(m, sizeof m, " %s ", file_msg);
        if (m[0]) put(s, 2, ROW_BOT, m, CGA_YELLOW, CGA_RED, SB_X - 3);
    }
}

/* the Scripts list — the first screen */
static void draw_list(surface_t *s)
{
    char t[64];
    put(s, 2, ROW_TOP, " Scripts ", UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG, 12);
    snprintf(t, sizeof t, " MACRO/ - %u script%s ", nfiles, nfiles == 1 ? "" : "s");
    put(s, SB_X - 1 - (UINT32)strlen(t), ROW_TOP, t, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 30);
    put(s, 3,  ROW_FIRST, "Name",   UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    put(s, 17, ROW_FIRST, "On/Off", UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    put(s, 26, ROW_FIRST, "Rules",  UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    put(s, 34, ROW_FIRST, "Status", UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    if (!nfiles) {
        put(s, 3, LIST_Y + 1, "No scripts in this machine's MACRO folder yet.", UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 70);
        put(s, 3, LIST_Y + 2, "Ins (or File > New...) makes one.", UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 70);
        return;
    }
    if (list_sel < list_top) list_top = list_sel;
    if (list_sel >= list_top + LVIS) list_top = list_sel - LVIS + 1;
    for (UINT32 r = 0; r < LVIS && list_top + r < nfiles; r++) {
        const file_t *f = &files[list_top + r];
        const BOOLEAN hi = (list_top + r == list_sel);
        const UINT32 bg = hi ? UI_PAL_SELECT_BG : UI_PAL_BODY_BG;
        const UINT32 fg = hi ? UI_PAL_SELECT_TEXT : UI_PAL_BODY_TEXT;
        ui_fill_rect(s, 1 * UI_CELL_W, (LIST_Y + r) * UI_CELL_H, (SB_X - 1) * UI_CELL_W, UI_CELL_H, bg);
        put(s, 3, LIST_Y + r, f->name, f->on ? fg : (hi ? fg : UI_PAL_BODY_DIM), bg, 13);
        put(s, 17, LIST_Y + r, f->on ? "[On]" : "[Off]", f->on ? fg : (hi ? CGA_DARK_GRAY : UI_PAL_BODY_DIM), bg, 6);
        if (!f->on) { put(s, 26, LIST_Y + r, "-", hi ? fg : UI_PAL_BODY_DIM, bg, 2);
                      put(s, 34, LIST_Y + r, "Off - not read, its rules do not run", hi ? CGA_DARK_GRAY : UI_PAL_BODY_DIM, bg, SB_X - 35);
                      continue; }
        snprintf(t, sizeof t, "%u", f->rules);
        put(s, 26, LIST_Y + r, t, fg, bg, 6);
        if (f->errs) put(s, 34, LIST_Y + r, f->err1[0] ? f->err1 : "error", hi ? CGA_RED : CGA_LIGHT_RED, bg, SB_X - 35);
        else put(s, 34, LIST_Y + r, "OK", hi ? fg : CGA_LIGHT_GREEN, bg, 4);
    }
}

/* ================================================================================================ */
/* Rules · Log (§11.5)                                                                              */
/* ================================================================================================ */

#define RL_Y      (ROW_FIRST + 1)                 /* under the column heads */
#define RVIS      (ROW_BOT - 4 - RL_Y)            /* rule rows · then a rule line and three rows about the picked one */
#define LOG_X     2
#define LOG_W     (SB_X - LOG_X)                  /* a log line wraps at this width */
#define LOG_IND   9                               /* continuation rows start under the text */

/* a script's line (1-based · 0 = none) as the engine names it → where it is in the open, changed text */
static UINT32 line_here(const char *file, UINT32 line)
{
    if (!line || !have_file || !ieq(open_name, file)) return line;
    const INT32 l = line_now(line - 1);
    return l < 0 ? 0 : (UINT32)l + 1;
}

/* a script's line in the editor — asks first when another one has changes */
static void go_to_script(const char *file, UINT32 line)
{
    list_dir();
    const INT32 i = file_index(file);
    if (i < 0) { ui_toast_show("That script is not in the folder now"); return; }
    if (have_file && ieq(open_name, file)) { view = V_SCRIPTS; focus_list = FALSE; if ((line = line_here(file, line))) goto_line(line); dirty_view = TRUE; return; }
    pend_file = (UINT32)i; pend_line = line;
    ask_unsaved(N_OPEN);
}

static const char *rule_state(const macro_rule_info_t *ri, UINT32 *fg)
{
    if (ri->file_error || ri->error[0]) { *fg = CGA_LIGHT_RED; return "Error"; }
    if (!ri->on) { *fg = UI_PAL_BODY_DIM; return "Off"; }
    if (ri->running) { *fg = CGA_YELLOW; return "Running"; }
    *fg = CGA_LIGHT_GREEN; return "On";
}

/* "NAME.LUA:12:" in an error → that line (0 = none) */
static UINT32 line_in(const char *msg, const char *file)
{
    const size_t fl = strlen(file);
    for (const char *p = msg; fl && *p; p++) {
        size_t k = 0;
        while (k < fl && p[k] && (p[k] | 0x20) == (file[k] | 0x20)) k++;
        if (k == fl && p[k] == ':' && p[k + 1] >= '0' && p[k + 1] <= '9') return (UINT32)strtoul(p + k + 1, NULL, 10);
    }
    return 0;
}

static void draw_rules(surface_t *s)
{
    const UINT32 n = macro_rule_count();
    char t[300];
    put(s, 2, ROW_TOP, " Rules ", UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG, 12);
    snprintf(t, sizeof t, " %u rule%s read ", n, n == 1 ? "" : "s");
    put(s, SB_X - 1 - (UINT32)strlen(t), ROW_TOP, t, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 30);
    put(s, 3,  ROW_FIRST, "Name",      UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    put(s, 20, ROW_FIRST, "Script",    UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    put(s, 36, ROW_FIRST, "Starts on", UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    put(s, 59, ROW_FIRST, "State",     UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    put(s, 68, ROW_FIRST, "Started",   UI_PAL_BODY_DIM, UI_PAL_BODY_BG, 10);
    if (!n) {
        put(s, 3, RL_Y + 1, macro_engine_up() ? "No rules read.  Scripts in the MACRO folder hold rule{...} entries."
                                              : "The rules are read when the PC starts.", UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 74);
        return;
    }
    if (rule_sel >= n) rule_sel = n - 1;
    if (rule_sel < rule_top) rule_top = rule_sel;
    if (rule_sel >= rule_top + RVIS) rule_top = rule_sel - RVIS + 1;
    for (UINT32 r = 0; r < RVIS && rule_top + r < n; r++) {
        macro_rule_info_t ri;
        if (!macro_rule_info(rule_top + r, &ri)) break;
        const BOOLEAN hi = (rule_top + r == rule_sel);
        const UINT32 bg = hi ? UI_PAL_SELECT_BG : UI_PAL_BODY_BG, fg = hi ? UI_PAL_SELECT_TEXT : UI_PAL_BODY_TEXT;
        const UINT32 y = RL_Y + r;
        ui_fill_rect(s, 1 * UI_CELL_W, y * UI_CELL_H, (SB_X - 1) * UI_CELL_W, UI_CELL_H, bg);
        UINT32 sfg; const char *st = rule_state(&ri, &sfg);
        if (hi) sfg = st[0] == 'E' ? CGA_RED : fg;
        put(s, 3, y, ri.file_error ? "(the file)" : ri.name, fg, bg, 16);
        const UINT32 rl = line_here(ri.file, ri.line);
        if (rl) snprintf(t, sizeof t, "%s:%u", ri.file, rl); else snprintf(t, sizeof t, "%s", ri.file);
        put(s, 20, y, t, fg, bg, 15);
        put(s, 36, y, ri.file_error ? "-" : ri.trigger, fg, bg, 22);
        put(s, 59, y, st, sfg, bg, 8);
        if (ri.fires) snprintf(t, sizeof t, "%ux %u.%01us", ri.fires, (ri.last_ms - 1) / 1000, ((ri.last_ms - 1) % 1000) / 100);
        else snprintf(t, sizeof t, "-");
        put(s, 68, y, t, fg, bg, 11);
    }
    /* about the picked one */
    macro_rule_info_t ri;
    if (!macro_rule_info(rule_sel, &ri)) return;
    const UINT32 y0 = ROW_BOT - 3;
    ui_fill_rect(s, 1 * UI_CELL_W, (y0 - 1) * UI_CELL_H + UI_CELL_H / 2, (SB_X - 1) * UI_CELL_W, 1, UI_PAL_BODY_DIM);
    if (ri.file_error) snprintf(t, sizeof t, "%s did not load.", ri.file);
    else if (ri.fires) snprintf(t, sizeof t, "%s - starts on %s - started %u time%s, last at %u.%01u s (guest time)", ri.name, ri.trigger,
                                ri.fires, ri.fires == 1 ? "" : "s", (ri.last_ms - 1) / 1000, ((ri.last_ms - 1) % 1000) / 100);
    else snprintf(t, sizeof t, "%s - starts on %s - not started yet", ri.name, ri.trigger);
    put(s, 2, y0, t, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, SB_X - 3);
    one_line(ri.error);
    if (ri.error[0]) {                                        /* the error in full, on two rows */
        const char *e = ri.error; const UINT32 w = SB_X - 3;
        for (UINT32 k = 0; k < 2 && *e; k++) {
            UINT32 cells = 0; UINTN m = ui_utf8_fit(e, w, &cells);
            if (e[m] && k == 0) { UINTN j = m; while (j > w / 2 && e[j] != ' ') j--; if (e[j] == ' ') m = j; }
            char b[200]; snprintf(b, sizeof b, "%.*s", (int)m, e);
            put(s, 2, y0 + 1 + k, b, CGA_YELLOW, CGA_RED, w);
            e += m; while (*e == ' ') e++;
        }
    } else if (!ri.on) put(s, 2, y0 + 1, "Off (off = true): it does not start by itself - R or invoke() runs it.", UI_PAL_BODY_DIM, UI_PAL_BODY_BG, SB_X - 3);
}

static void rules_key(UINT16 key)
{
    const UINT32 n = macro_rule_count();
    const UINT8 sc = (UINT8)KBD_KEY_CODE(key);
    if (KBD_KEY_IS_E0(key)) {
        switch (sc) {
        case 0x48: if (rule_sel) rule_sel--; break;
        case 0x50: if (rule_sel + 1 < n) rule_sel++; break;
        case 0x47: rule_sel = 0; break;
        case 0x4F: rule_sel = n ? n - 1 : 0; break;
        case 0x49: rule_sel = rule_sel > RVIS - 1 ? rule_sel - (RVIS - 1) : 0; break;
        case 0x51: rule_sel = rule_sel + RVIS - 1 < n ? rule_sel + RVIS - 1 : (n ? n - 1 : 0); break;
        case 0x1C: goto enter;
        default: break;
        }
        dirty_view = TRUE;
        return;
    }
    macro_rule_info_t ri;
    if (!macro_rule_info(rule_sel, &ri)) return;
    if (sc == 0x1C) {
enter:
        if (!macro_rule_info(rule_sel, &ri)) return;
        go_to_script(ri.file, ri.line ? ri.line : line_in(ri.error, ri.file));
    } else if (sc == 0x13) {                                  /* R: Run Now */
        if (ri.file_error) return;
        macro_rule_run(rule_sel);
        char m[120]; snprintf(m, sizeof m, "%s runs when the guest runs again", ri.name); ui_toast_show(m);
    }
    dirty_view = TRUE;
}

/* ---- Log: every line kept, wrapped at LOG_W ---- */

static void log_fmt(const macro_log_t *e, char *out, size_t cap)
{
    snprintf(out, cap, "%6u.%01u  %s%s%s", e->ms / 1000, (e->ms % 1000) / 100, e->who, e->who[0] ? ": " : "", e->text);
}

/* rows a line takes, and where each row starts in its text */
static UINT32 log_rows(const char *t, UINT32 *starts, UINT32 cap)
{
    UINT32 n = 0, o = 0; const UINT32 L = (UINT32)strlen(t);
    while (n < cap) {
        const UINT32 w = n ? LOG_W - LOG_IND : LOG_W;
        starts[n++] = o;
        if (L - o <= w) break;
        UINT32 e = o + w;
        for (UINT32 j = e; j > o + w / 2; j--) if (t[j] == ' ') { e = j; break; }
        o = e; while (o < L && t[o] == ' ') o++;
        if (o >= L) break;
    }
    return n;
}

static UINT32 log_first(void) { const UINT32 q = macro_log_seq(); return q > MACRO_LOG_N ? q - MACRO_LOG_N : 0; }

/* the row the line seq begins on (rows counted from log_first) */
static UINT32 log_row_of(UINT32 seq, UINT32 *total)
{
    const UINT32 q = macro_log_seq();
    UINT32 r = 0, at = 0;
    for (UINT32 i = log_first(); i < q; i++) {
        macro_log_t e; char t[320]; UINT32 st[8];
        if (i == seq) at = r;
        if (!macro_log_get(i, &e)) continue;
        log_fmt(&e, t, sizeof t);
        r += log_rows(t, st, 8);
    }
    if (total) *total = r;
    return at;
}

static void log_show_sel(void)
{
    UINT32 total; const UINT32 r = log_row_of(log_sel, &total);
    macro_log_t e; char t[320]; UINT32 st[8], h = 1;
    if (macro_log_get(log_sel, &e)) { log_fmt(&e, t, sizeof t); h = log_rows(t, st, 8); }
    if (r < log_top) log_top = r;
    if (r + h > log_top + VIS) log_top = r + h - VIS;
    (void)total;
}

static void draw_log(surface_t *s)
{
    const UINT32 q = macro_log_seq(), f0 = log_first();
    char t[320];
    put(s, 2, ROW_TOP, " Log ", UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG, 12);
    snprintf(t, sizeof t, " %u line%s - guest seconds ", q - f0, q - f0 == 1 ? "" : "s");
    put(s, SB_X - 1 - (UINT32)strlen(t), ROW_TOP, t, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 40);
    if (q == f0) {
        put(s, 3, ROW_FIRST + 1, "Nothing logged yet.  log(...) and print(...) in a script write here, and so do", UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 76);
        put(s, 3, ROW_FIRST + 2, "the rules starting, their errors and recording.", UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 76);
        return;
    }
    UINT32 r = 0;
    for (UINT32 i = f0; i < q; i++) {
        macro_log_t e;
        if (!macro_log_get(i, &e)) continue;
        log_fmt(&e, t, sizeof t);
        UINT32 st[8]; const UINT32 h = log_rows(t, st, 8);
        if (r + h <= log_top) { r += h; continue; }
        const BOOLEAN hi = (i == log_sel);
        const UINT32 bg = hi ? UI_PAL_SELECT_BG : UI_PAL_BODY_BG;
        UINT32 fg = e.kind == MACRO_LOG_ERROR ? CGA_LIGHT_RED : e.kind == MACRO_LOG_FIRE ? UI_PAL_BODY_DIM
                  : e.kind == MACRO_LOG_MSG ? CGA_WHITE : CGA_LIGHT_CYAN;
        if (hi) fg = e.kind == MACRO_LOG_ERROR ? CGA_RED : UI_PAL_SELECT_TEXT;
        for (UINT32 k = 0; k < h; k++, r++) {
            if (r < log_top) continue;
            if (r >= log_top + VIS) return;
            const UINT32 y = ROW_FIRST + (r - log_top);
            ui_fill_rect(s, 1 * UI_CELL_W, y * UI_CELL_H, (SB_X - 1) * UI_CELL_W, UI_CELL_H, bg);
            const UINT32 e1 = k + 1 < h ? st[k + 1] : (UINT32)strlen(t);
            char b[200]; snprintf(b, sizeof b, "%.*s", (int)(e1 - st[k]), t + st[k]);
            put(s, k ? LOG_X + LOG_IND : LOG_X, y, b, fg, bg, k ? LOG_W - LOG_IND : LOG_W);
        }
    }
}

static void log_key(UINT16 key)
{
    const UINT32 q = macro_log_seq(), f0 = log_first();
    if (q == f0) return;
    if (log_sel < f0 || log_sel >= q) log_sel = q - 1;
    const UINT8 sc = (UINT8)KBD_KEY_CODE(key);
    if (KBD_KEY_IS_E0(key)) {
        switch (sc) {
        case 0x48: if (log_sel > f0) log_sel--; break;
        case 0x50: if (log_sel + 1 < q) log_sel++; break;
        case 0x47: log_sel = f0; break;
        case 0x4F: log_sel = q - 1; break;
        case 0x49: log_sel = log_sel > f0 + VIS - 1 ? log_sel - (VIS - 1) : f0; break;
        case 0x51: log_sel = log_sel + VIS - 1 < q ? log_sel + VIS - 1 : q - 1; break;
        case 0x1C: goto enter;
        default: return;
        }
        log_show_sel(); dirty_view = TRUE;
        return;
    }
    if (sc != 0x1C) return;
enter: {
        /* Enter: the script and line the line is about — "NAME.LUA:12:" in it · else its rule's rule{ · else its file */
        macro_log_t e;
        if (!macro_log_get(log_sel, &e)) return;
        for (UINT32 f = 0; f < nfiles; f++) {
            const UINT32 l = line_in(e.text, files[f].name);
            if (l) { go_to_script(files[f].name, l); return; }
        }
        const UINT32 n = macro_rule_count();
        for (UINT32 i = 0; i < n && e.who[0]; i++) {
            macro_rule_info_t ri;
            if (macro_rule_info(i, &ri) && !ri.file_error && !strcmp(ri.name, e.who)) { go_to_script(ri.file, ri.line); return; }
        }
        if (file_index(e.who) >= 0) { go_to_script(e.who, 0); return; }
        ui_toast_show("This line is not about a script's line");
    }
}

static void log_find(BOOLEAN back)
{
    if (!find_text[0]) { find_back = back; ui_modal_input("Find", "", sizeof find_text - 1); pend = P_FIND; return; }
    const UINT32 q = macro_log_seq(), f0 = log_first();
    if (q == f0) return;
    if (log_sel < f0 || log_sel >= q) log_sel = q - 1;
    const UINT32 n = q - f0;
    for (UINT32 k = 1; k <= n; k++) {
        const UINT32 i = f0 + (back ? (log_sel - f0 + n - k) % n : (log_sel - f0 + k) % n);
        macro_log_t e; char t[320];
        if (!macro_log_get(i, &e)) continue;
        log_fmt(&e, t, sizeof t);
        const size_t fl = strlen(find_text);
        for (const char *p = t; *p; p++) {
            size_t j = 0;
            while (j < fl && p[j] && ((p[j] | 0x20) == (find_text[j] | 0x20))) j++;
            if (j == fl) { log_sel = i; log_show_sel(); dirty_view = TRUE; return; }
        }
    }
    ui_toast_show("Not found");
}

static void set_view(int v)
{
    view = (v + V_COUNT) % V_COUNT;
    dd_open = -1;
    if (view == V_SCRIPTS) { list_dir(); collect_errors(); }
    if (view == V_LOG) { log_sel = macro_log_seq() ? macro_log_seq() - 1 : 0; UINT32 total; log_row_of(0, &total); log_top = total > VIS ? total - VIS : 0; }
    dirty_view = TRUE;
}

static void paint_blank(UINT32 a, UINT32 b, mins_kind_t k, void *c)
{
    (void)k; (void)c;
    const UINT32 l0 = ls[line_of(a)];
    for (UINT32 o = a; o < b; o++) colbuf[o - l0] = C_BLANK;
}

static void draw_text(surface_t *s)
{
    if (!have_file) return;
    UINT32 sa = 0, sb = 0, lexed = (UINT32)-1;
    const BOOLEAN has_sel = sel(&sa, &sb);
    for (UINT32 r = 0; r < VIS; r++) {
        const UINT32 vrow = top + r;
        const UINT32 py = (ROW_FIRST + r) * UI_CELL_H;
        if (vrow >= nvr) continue;
        const UINT32 l = vl[vrow];
        const BOOLEAN bad = err_on(l) != NULL;
        const UINT32 rowbg = bad ? CGA_RED : UI_PAL_BODY_BG;
        const UINT32 gfg = bad ? CGA_YELLOW : CGA_LIGHT_GRAY, gbg = bad ? CGA_RED : UI_PAL_BODY_BG;
        if (vr[vrow] == ls[l]) { char num[8]; snprintf(num, sizeof num, "%4u", (l + 1) % 10000); ui_draw_string(s, GUT_X, ROW_FIRST + r, num, gfg, gbg); }
        else { ui_fill_rect(s, GUT_X * UI_CELL_W, py, 4 * UI_CELL_W, UI_CELL_H, gbg);
               ui_draw_char(s, (GUT_X + 3) * UI_CELL_W, py, 0xFA, gfg, gbg); }          /* · — the line goes on */
        ui_fill_rect(s, TXT_X * UI_CELL_W, py, TXT_W * UI_CELL_W, UI_CELL_H, rowbg);
        if (lexed != l) { lex(buf + ls[l], line_end(l) - ls[l], lst[l], colbuf); if (line_has_lt(l)) line_blanks(l, colbuf, paint_blank, NULL); lexed = l; }
        const UINT32 e = row_end(vrow);
        UINT32 c = 0;
        for (UINT32 o = vr[vrow]; o < e; o = next_off(o)) {
            const UINT32 w = cell_w(o, c);
            if (c + w > TXT_W) break;
            const BOOLEAN in_sel = has_sel && o >= sa && o < sb;
            const UINT32 fg = in_sel ? UI_PAL_SELECT_TEXT : tok_fg[colbuf[o - ls[l]]];
            const UINT32 bg = in_sel ? UI_PAL_SELECT_BG : colbuf[o - ls[l]] == C_BLANK ? BLANK_BG : rowbg;
            const UINT32 px = (TXT_X + c) * UI_CELL_W;
            if (buf[o] == '\t') ui_fill_rect(s, px, py, w * UI_CELL_W, UI_CELL_H, bg);
            else if ((UINT8)buf[o] < 0x80) ui_draw_char(s, px, py, (UINT8)buf[o] < 0x20 ? '?' : (UINT8)buf[o], fg, bg);
            else { UINT32 cp = 0; ui_decode_utf8((const unsigned char *)buf + o, &cp); ui_draw_cp(s, px, py, cp, fg, bg); }
            c += w;
        }
        if (row_last(vrow) && has_sel && sb > e && sa <= e && c < TXT_W)          /* the newline inside a selection */
            ui_fill_rect(s, (TXT_X + c) * UI_CELL_W, py, UI_CELL_W, UI_CELL_H, UI_PAL_SELECT_BG);
    }
    /* the caret — a block over its cell */
    if (!focus_list) {
        const UINT32 vrow = row_of(cur);
        UINT32 c = rcol(vrow, cur);
        if (c >= TXT_W) c = TXT_W - 1;
        if (vrow >= top && vrow < top + VIS) {
            const UINT32 px = (TXT_X + c) * UI_CELL_W, py = (ROW_FIRST + vrow - top) * UI_CELL_H;
            char ch = (cur < len && buf[cur] != '\n' && buf[cur] != '\t' && (UINT8)buf[cur] >= 0x20 && (UINT8)buf[cur] < 0x80) ? buf[cur] : ' ';
            ui_draw_char(s, px, py, (UINT8)ch, CGA_BLACK, CGA_YELLOW);
        }
    }
    /* the scroll bar (rows) */
    ui_draw_char(s, SB_X * UI_CELL_W, ROW_FIRST * UI_CELL_H, 0x1E, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    ui_draw_char(s, SB_X * UI_CELL_W, (ROW_BOT - 1) * UI_CELL_H, 0x1F, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    const UINT32 tr = VIS - 2;
    UINT32 th = nvr > VIS ? tr * VIS / nvr : tr; if (!th) th = 1;
    const UINT32 maxtop = nvr > VIS ? nvr - VIS : 0;
    const UINT32 to = maxtop ? (tr - th) * (top > maxtop ? maxtop : top) / maxtop : 0;
    for (UINT32 i = 0; i < tr; i++)
        ui_draw_char(s, SB_X * UI_CELL_W, (ROW_FIRST + 1 + i) * UI_CELL_H, (i >= to && i < to + th) ? 0xDB : 0xB1, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
}

static void draw_menus(surface_t *s)
{
    layer3_topbar_begin(s);
    for (INT32 m = 0; m < NMENUS; m++) layer3_topbar_slot(s, menus[m].col, menus[m].hot, menus[m].rest);
    layer3_topbar_title(s, "Input & Output Macro");
    if (dd_open < 0) return;
    const menu_t *m = &menus[dd_open];
    const UINT32 w = menu_w(m), h = m->n + 2, x = m->col, y = 1;
    ui_fill_rect(s, (x + 1) * UI_CELL_W, (y + h) * UI_CELL_H, w * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);
    ui_fill_rect(s, (x + w) * UI_CELL_W, (y + 1) * UI_CELL_H, UI_CELL_W, h * UI_CELL_H, CGA_DARK_GRAY);
    layer3_inner_body_box(s, x, y, w, h);
    for (UINT32 i = 0; i < m->n; i++) {
        const BOOLEAN on = (i == dd_item);
        const UINT32 bg = on ? UI_PAL_SELECT_BG : UI_PAL_BODY_BG, fg = on ? UI_PAL_SELECT_TEXT : UI_PAL_BODY_TEXT;
        ui_fill_rect(s, (x + 1) * UI_CELL_W, (y + 1 + i) * UI_CELL_H, (w - 2) * UI_CELL_W, UI_CELL_H, bg);
        put(s, x + 2, y + 1 + i, m->items[i].label, fg, bg, w - 3);
        if (m->items[i].key[0]) put(s, x + w - 2 - (UINT32)strlen(m->items[i].key), y + 1 + i, m->items[i].key, fg, bg, 12);
    }
}

static void render(void)
{
    surface_t *s = &hypervisor_surface;
    if (!s->pixels) return;
    ui_fill_rect(s, 0, 0, UI_COLS * UI_CELL_W, UI_ROWS * UI_CELL_H, UI_PAL_BODY_BG);
    layer3_body_box_full(s, ROW_TOP, ROW_BOT);
    layer3_botbar_begin(s);
    if (ref_open) {
        draw_ref(s);
        layer3_botbar_slot(s, 1,  "Up/Down", "Scroll");
        layer3_botbar_slot(s, 18, "PgUp/PgDn", "Page");
        layer3_botbar_slot(s, 34, "F1", "Back");
        layer3_botbar_slot(s, 43, "Esc", "Back");
    } else if (view == V_RULES) {
        draw_rules(s);
        layer3_botbar_slot(s, 1,  "Enter", "Go to Line");
        layer3_botbar_slot(s, 19, "R", "Run Now");
        layer3_botbar_slot(s, 30, "F6", "View");
        layer3_botbar_slot(s, 39, "F9", "Guest");
        layer3_botbar_esc_exit(s);
    } else if (view == V_LOG) {
        draw_log(s);
        layer3_botbar_slot(s, 1,  "Enter", "Go to Line");
        layer3_botbar_slot(s, 19, "Ctrl+F", "Find");
        layer3_botbar_slot(s, 33, "F6", "View");
        layer3_botbar_slot(s, 42, "F9", "Guest");
        layer3_botbar_esc_exit(s);
    } else if (focus_list) {
        draw_list(s);
        layer3_botbar_slot(s, 1,  "Enter", "Open");
        layer3_botbar_slot(s, 13, "Space", "On/Off");
        layer3_botbar_slot(s, 27, "Ins", "New");
        layer3_botbar_slot(s, 36, "Del", "Delete");
        layer3_botbar_slot(s, 48, "F6", "View");
        layer3_botbar_slot(s, 57, "F9", "Guest");
        layer3_botbar_esc_exit(s);
    } else {
        draw_frame(s);
        draw_text(s);
        layer3_botbar_slot(s, 1,  "F1", "Help");
        layer3_botbar_slot(s, 10, "F2", "Insert");
        layer3_botbar_slot(s, 21, "Ctrl+S", "Save");
        layer3_botbar_slot(s, 34, "Ctrl+F", "Find");
        layer3_botbar_slot(s, 47, "F9", "Save & Guest");
        layer3_botbar_slot(s, 64, "Esc", "Scripts");
    }
    draw_menus(s);
    if (ui_macroins_is_open()) { layer3_botbar_begin(s); ui_macroins_botbar(s); ui_macroins_draw(s); }
    if (ui_macroimg_is_open()) { layer3_botbar_begin(s); ui_macroimg_botbar(s); ui_macroimg_draw(s); }
    if (kc_on) kc_draw(s);
    s->used.x = 0; s->used.y = 0;
    s->used.w = UI_COLS * UI_CELL_W; s->used.h = UI_ROWS * UI_CELL_H;
    s->dirty = s->used;
}

/* ================================================================================================ */
/* Keys                                                                                             */
/* ================================================================================================ */

static char key_char(UINT8 sc, BOOLEAN shift)
{
    static const char lo[] = "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0" "asdfghjkl;'`" "\0" "\\zxcvbnm,./";
    static const char up[] = "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0" "ASDFGHJKL:\"~" "\0" "|ZXCVBNM<>?";
    if (sc == 0x39) return ' ';
    if (sc >= sizeof lo - 1) return 0;
    return shift ? up[sc] : lo[sc];
}


static void list_key(UINT16 key, BOOLEAN shift)
{
    (void)shift;
    if (KBD_KEY_IS_E0(key)) {
        switch (KBD_KEY_CODE(key)) {
        case 0x48: if (list_sel) list_sel--; break;
        case 0x50: if (list_sel + 1 < nfiles) list_sel++; break;
        case 0x47: list_sel = 0; break;
        case 0x4F: list_sel = nfiles ? nfiles - 1 : 0; break;
        case 0x49: list_sel = list_sel > LVIS - 1 ? list_sel - (LVIS - 1) : 0; break;
        case 0x51: list_sel = list_sel + LVIS - 1 < nfiles ? list_sel + LVIS - 1 : (nfiles ? nfiles - 1 : 0); break;
        case 0x53: a_delete(); break;
        case 0x52: a_new(); break;
        case 0x1C: goto enter;
        default: break;
        }
        dirty_view = TRUE;
        return;
    }
    if ((UINT8)key == 0x1C) {
enter:
        if (!nfiles) return;
        open_file(list_sel);
    } else if ((UINT8)key == 0x39) {
        a_toggle();
    }
}

void ui_macroapp_handle_key(UINT16 key, BOOLEAN down, BOOLEAN shift)
{
    if (kc_on) { kc_key(key, down); return; }                   /* the Press a Key box takes every key */
    if (!down) return;
    const BOOLEAN ctrl  = held(0x1D) || held(KBD_KEY_E0(0x1D));
    const BOOLEAN alt   = held(0x38) || held(KBD_KEY_E0(0x38));
    const UINT8 sc = (UINT8)KBD_KEY_CODE(key);
    const BOOLEAN e0 = KBD_KEY_IS_E0(key) != 0;

    if (ui_macroins_is_open()) { ui_macroins_key(key, shift); dirty_view = TRUE; return; }   /* the Insert window */
    if (ui_macroimg_is_open()) { ui_macroimg_key(key, shift); dirty_view = TRUE; return; }   /* File ▶ Images */
    if (ref_open) { ref_key(key); return; }                                                  /* F1's page */
    /* an open menu takes the keys */
    if (dd_open >= 0) {
        const menu_t *m = &menus[dd_open];
        if (e0 && sc == 0x48) dd_item = dd_item ? dd_item - 1 : m->n - 1;
        else if (e0 && sc == 0x50) dd_item = (dd_item + 1) % m->n;
        else if (e0 && sc == 0x4B) { dd_open = (dd_open + NMENUS - 1) % NMENUS; dd_item = 0; }
        else if (e0 && sc == 0x4D) { dd_open = (dd_open + 1) % NMENUS; dd_item = 0; }
        else if (sc == 0x1C) { menu_run(dd_open, dd_item); return; }
        else if (!e0 && sc == 0x44) dd_open = -1;
        dirty_view = TRUE;
        return;
    }
    if (!e0 && sc == 0x44) { dd_open = 0; dd_item = 0; dirty_view = TRUE; return; }            /* F10 */
    if (alt && !e0) {
        static const UINT8 hot[] = { 0x21, 0x12, 0x1F, 0x13, 0x2F };                           /* F E S R V */
        for (INT32 m = 0; m < NMENUS; m++) if (sc == hot[m]) {
            dd_open = m; dd_item = 0; dirty_view = TRUE; return;
        }
        return;
    }
    if (!e0) switch (sc) {                                   /* function keys, either pane */
    case 0x3B: show_help(); return;                          /* F1 */
    case 0x40: set_view(view + (shift ? -1 : 1)); return;    /* F6: the next view */
    case 0x3C: insert_open(); return;                        /* F2: the Insert window (the editor's) · on a blank: its items */
    case 0x3D: find_go(shift); return;                       /* F3 */
    case 0x3F: a_reload(); return;                           /* F5 */
    case 0x43: a_guest(); return;                            /* F9 */
    default: break;
    }
    if (ctrl && !e0) switch (sc) {
    case 0x0F: set_view(view + (shift ? -1 : 1)); return;    /* Ctrl+Tab */
    case 0x1F: a_save(); return;                             /* S */
    case 0x21: a_find(); return;                             /* F */
    case 0x23: if (view == V_SCRIPTS) a_repl(); return;      /* H */
    case 0x22: if (view == V_SCRIPTS) a_goto(); return;      /* G */
    default: break;
    }
    if (view == V_RULES) { rules_key(key); return; }
    if (view == V_LOG) { log_key(key); return; }
    if (focus_list) { list_key(key, shift); return; }
    if (!have_file) return;

    if (e0) {
        switch (sc) {
        case 0x48: move(M_UP, shift); return;
        case 0x50: move(M_DOWN, shift); return;
        case 0x4B: move(ctrl ? M_WLEFT : M_LEFT, shift); return;
        case 0x4D: move(ctrl ? M_WRIGHT : M_RIGHT, shift); return;
        case 0x47: move(ctrl ? M_DOC_HOME : M_HOME, shift); return;
        case 0x4F: move(ctrl ? M_DOC_END : M_END, shift); return;
        case 0x49: move(M_PGUP, shift); return;
        case 0x51: move(M_PGDN, shift); return;
        case 0x53: { UINT32 a, b;                                                           /* Delete */
                     if (sel(&a, &b)) replace(a, b - a, "", 0, FALSE);
                     else if (cur < len) replace(cur, next_off(cur) - cur, "", 0, FALSE);
                     return; }
        case 0x1C: break;                                                                   /* keypad Enter → Enter */
        default: return;
        }
    }
    if (ctrl) {
        switch (sc) {
        case 0x2C: a_undo(); return;   /* Z */
        case 0x15: a_redo(); return;   /* Y */
        case 0x2D: a_cut(); return;    /* X */
        case 0x2E: a_copy(); return;   /* C */
        case 0x2F: a_paste(); return;  /* V */
        case 0x1E: a_all(); return;    /* A */
        default: return;
        }
    }
    switch (sc) {
    case 0x1C: {                                             /* Enter — keeps the line's indent */
        const UINT32 l = line_of(cur);
        char t[130]; UINT32 n = 0; t[n++] = '\n';
        for (UINT32 o = ls[l]; o < cur && n < sizeof t - 1 && (buf[o] == ' ' || buf[o] == '\t'); o++) t[n++] = buf[o];
        insert_text(t, n, FALSE);
        return; }
    case 0x0E: { UINT32 a, b;                                /* Backspace */
                 if (sel(&a, &b)) replace(a, b - a, "", 0, FALSE);
                 else if (cur) { const UINT32 p = prev_off(cur); replace(p, cur - p, "", 0, FALSE); }
                 return; }
    case 0x0F: {                                             /* Tab */
        UINT32 a, b;
        if (sel(&a, &b) && line_of(a) != line_of(b)) { indent_lines(shift); return; }
        if (shift) return;
        const UINT32 c = dcol(line_of(cur), cur);
        insert_text("  ", 2 - c % 2, FALSE);
        return; }
    default: break;
    }
    const char ch = key_char(sc, shift);
    if (ch) insert_text(&ch, 1, TRUE);
}

BOOLEAN ui_macroapp_handle_escape(void)
{
    if (kc_on) { kc_key(0x01, TRUE); return TRUE; }
    if (ui_macroins_is_open()) { ui_macroins_close(); blank_b = 0; dirty_view = TRUE; return TRUE; }
    if (ui_macroimg_is_open()) { ui_macroimg_close(); dirty_view = TRUE; return TRUE; }
    if (ref_open) { ref_open = FALSE; dirty_view = TRUE; return TRUE; }
    if (dd_open >= 0) { dd_open = -1; dirty_view = TRUE; return TRUE; }
    if (view != V_SCRIPTS) { if (!modified()) return FALSE; ask_unsaved(N_EXIT); return TRUE; }   /* Rules · Log: the app closes */
    if (focus_list) return FALSE;                                                   /* the list: the app closes */
    if (cur != anc) { anc = cur; dirty_view = TRUE; return TRUE; }
    ask_unsaved(N_LIST);                                                            /* the editor: back to the list */
    return TRUE;
}

/* ================================================================================================ */
/* Mouse                                                                                            */
/* ================================================================================================ */

static BOOLEAN text_pos(INT32 px, INT32 py, UINT32 *off)
{
    if (!have_file) return FALSE;
    INT32 r = py / (INT32)UI_CELL_H - ROW_FIRST, c = px / (INT32)UI_CELL_W - TXT_X;
    if (r < 0) r = 0;
    if (r >= VIS) r = VIS - 1;
    if (c < 0) c = 0;
    const UINT32 vrow = top + (UINT32)r;
    if (vrow >= nvr) { *off = len; return TRUE; }
    *off = off_at_rcol(vrow, (UINT32)c);
    return TRUE;
}

BOOLEAN ui_macroapp_handle_click(INT32 px, INT32 py, UINT8 button)
{
    const INT32 col = px / (INT32)UI_CELL_W, row = py / (INT32)UI_CELL_H;
    if (ui_macroins_is_open()) { if (button == 0) ui_macroins_click(col, row); else ui_macroins_close(); dirty_view = TRUE; return TRUE; }
    if (ui_macroimg_is_open()) { if (button == 0) ui_macroimg_click(col, row); else ui_macroimg_close(); dirty_view = TRUE; return TRUE; }
    if (ref_open) { if (button != 0) { ref_open = FALSE; dirty_view = TRUE; } return TRUE; }   /* F1's page: right = back */
    if (kc_on) { if (button != 0) { kc_on = FALSE; blank_b = 0; dirty_view = TRUE; } return TRUE; }   /* right = cancel */
    if (button != 0) { if (dd_open >= 0) { dd_open = -1; dirty_view = TRUE; } return TRUE; }
    if (dd_open >= 0) {                                       /* on the open menu: its item · elsewhere: closes */
        const menu_t *m = &menus[dd_open];
        const INT32 x = (INT32)m->col, w = (INT32)menu_w(m);
        if (col > x && col < x + w - 1 && row >= 2 && row < 2 + (INT32)m->n) { menu_run(dd_open, (UINT32)(row - 2)); return TRUE; }
        dd_open = -1; dirty_view = TRUE;
        if (row != 0) return TRUE;
    }
    if (row == 0) {
        for (INT32 m = 0; m < NMENUS; m++) {
            const INT32 x = (INT32)menus[m].col, w = (INT32)(strlen(menus[m].hot) + strlen(menus[m].rest));
            if (col >= x && col < x + w) {
                dd_open = m; dd_item = 0; dirty_view = TRUE; return TRUE;
            }
        }
        return TRUE;
    }
    if (view == V_RULES) {                                    /* a click picks · on the picked one: its line */
        if (row >= RL_Y && row < RL_Y + RVIS && col >= 1 && col < SB_X) {
            const UINT32 i = rule_top + (UINT32)(row - RL_Y);
            if (i < macro_rule_count()) { if (i == rule_sel) rules_key(0x1C); else rule_sel = i; }
            dirty_view = TRUE;
        }
        return TRUE;
    }
    if (view == V_LOG) {
        if (row >= ROW_FIRST && row < ROW_BOT && col >= 1 && col < SB_X) {
            const UINT32 want = log_top + (UINT32)(row - ROW_FIRST), q = macro_log_seq();
            UINT32 r = 0;
            for (UINT32 i = log_first(); i < q; i++) {
                macro_log_t e; char t[320]; UINT32 st[8];
                if (!macro_log_get(i, &e)) continue;
                log_fmt(&e, t, sizeof t);
                const UINT32 h = log_rows(t, st, 8);
                if (want < r + h) { if (i == log_sel) log_key(0x1C); else log_sel = i; break; }
                r += h;
            }
            dirty_view = TRUE;
        }
        return TRUE;
    }
    if (focus_list) {                                         /* the list: a click picks · on the picked one: opens */
        if (row >= LIST_Y && row < ROW_BOT && col >= 1 && col < SB_X) {
            const UINT32 i = list_top + (UINT32)(row - LIST_Y);
            if (i < nfiles) {
                if (col >= 17 && col < 23) { list_sel = i; a_toggle(); }          /* the On/Off column */
                else if (i == list_sel) open_file(i); else list_sel = i;
            }
            dirty_view = TRUE;
        }
        return TRUE;
    }
    if (row >= ROW_FIRST && row < ROW_BOT && col == SB_X) {
        if (row == ROW_FIRST) ui_macroapp_handle_wheel(1);
        else if (row == ROW_BOT - 1) ui_macroapp_handle_wheel(-1);
        else { const UINT32 maxtop = nvr > VIS ? nvr - VIS : 0;
               top = maxtop * (UINT32)(row - ROW_FIRST - 1) / (VIS - 3 ? VIS - 3 : 1); if (top > maxtop) top = maxtop; dirty_view = TRUE; }
        return TRUE;
    }
    if (row >= ROW_FIRST && row < ROW_BOT && col >= GUT_X && col < SB_X) {
        UINT32 o;
        if (text_pos(px, py, &o)) {
            const BOOLEAN shift = held(0x2A) || held(0x36);
            focus_list = FALSE;
            cur = o; if (!shift) anc = o;
            want_col = rcol(row_of(cur), cur);
            dragging = TRUE; dirty_view = TRUE;
        }
    }
    return TRUE;
}

void ui_macroapp_handle_hover(INT32 px, INT32 py)
{
    if (dd_open >= 0) {
        const INT32 col = px / (INT32)UI_CELL_W, row = py / (INT32)UI_CELL_H;
        const menu_t *m = &menus[dd_open];
        if (col > (INT32)m->col && col < (INT32)(m->col + menu_w(m)) - 1 && row >= 2 && row < 2 + (INT32)m->n && dd_item != (UINT32)(row - 2)) {
            dd_item = (UINT32)(row - 2); dirty_view = TRUE;
        }
        return;
    }
    if (!dragging) return;
    if (!input_router_button_held(0)) { dragging = FALSE; return; }
    UINT32 o;
    if (text_pos(px, py, &o) && o != cur) {
        cur = o; want_col = rcol(row_of(cur), cur);
        keep_caret_visible(); dirty_view = TRUE;
    }
}

void ui_macroapp_handle_wheel(INT32 notches)
{
    if (ui_macroins_is_open()) { ui_macroins_wheel(notches); dirty_view = TRUE; return; }
    if (ui_macroimg_is_open()) { ui_macroimg_wheel(notches); dirty_view = TRUE; return; }
    if (ref_open) { ref_scroll(-notches * 3); return; }
    if (view == V_RULES) {
        const INT32 t = (INT32)rule_sel - notches * 3; const UINT32 n = macro_rule_count();
        rule_sel = t < 0 ? 0 : (UINT32)t >= n ? (n ? n - 1 : 0) : (UINT32)t;
        dirty_view = TRUE; return;
    }
    if (view == V_LOG) {
        UINT32 total; log_row_of(0, &total);
        const UINT32 maxtop = total > VIS ? total - VIS : 0;
        const INT32 t = (INT32)log_top - notches * 3;
        log_top = t < 0 ? 0 : (UINT32)t > maxtop ? maxtop : (UINT32)t;
        dirty_view = TRUE; return;
    }
    if (focus_list) {
        const INT32 t = (INT32)list_sel - notches * 3;
        list_sel = t < 0 ? 0 : (UINT32)t >= nfiles ? (nfiles ? nfiles - 1 : 0) : (UINT32)t;
        dirty_view = TRUE; return;
    }
    const UINT32 maxtop = nvr > VIS ? nvr - VIS : 0;
    const INT32 t = (INT32)top - notches * 3;
    top = t < 0 ? 0 : (UINT32)t > maxtop ? maxtop : (UINT32)t;
    dirty_view = TRUE;
}

/* ================================================================================================ */
/* Life                                                                                             */
/* ================================================================================================ */

void ui_macroapp_enter(void)
{
    if (!buf) buf = malloc(TEXT_MAX + 1);
    exit_req = UI_MACROAPP_EXIT_NONE;
    dd_open = -1; pend = P_NONE; dragging = FALSE;
    ui_macroins_close(); ui_macroimg_close();
    view = V_SCRIPTS;
    list_dir();
    if (have_file && file_index(open_name) < 0) { have_file = FALSE; open_name[0] = 0; }
    const BOOLEAN rec = rec_wait && have_file;            /* back from Record Input: that editor, the box */
    rec_wait = FALSE;
    if (rec || (have_file && modified())) focus_list = FALSE;   /* left with changes (the menu hotkey): back in that editor */
    else close_file();                                    /* else the Scripts list first */
    collect_errors();
    if (rec) record_took();
    render();
    dirty_view = FALSE;
    serial_printf("[ui-macro] enter (%u scripts)\n", nfiles);
}

void ui_macroapp_leave(void)
{
    if (pend == P_INSERT) { ui_mscreen_drop(); pend = P_NONE; }   /* left with the Insert Code box up: nothing made */
    if (pend == P_RECORD) { free(rec_code); rec_code = NULL; pend = P_NONE; }
    if (pend == P_ICODE || pend == P_IASK || pend == P_IASKERR) { free(iq_code); iq_code = NULL; pend = P_NONE; }
    ui_macroins_close(); ui_macroimg_close();
    dd_open = -1; dragging = FALSE;
    exit_req = UI_MACROAPP_EXIT_NONE;
    serial_print("[ui-macro] leave\n");
}

void ui_macroapp_tick(void)
{
    if (pend != P_NONE && !ui_modal_is_visible()) {
        const pend_t p = pend; pend = P_NONE;
        const BOOLEAN cancel = ui_modal_was_cancelled();
        char nm[META_NAME_MAX];
        switch (p) {
        case P_NEW:
            if (cancel) break;
            if (!norm_name(ui_modal_input_text(), nm, sizeof nm)) { ui_modal_info("New Script", "1 to 8 of A-Z, 0-9, _ and - (.LUA is added)."); break; }
            if (modified()) { ui_modal_info("New Script", "Save the changes first (Ctrl+S)."); break; }
            new_file(nm);
            break;
        case P_RENAME: {
            if (cancel) break;
            if (!norm_name(ui_modal_input_text(), nm, sizeof nm)) { ui_modal_info("Rename Script", "1 to 8 of A-Z, 0-9, _ and - (.LUA is added)."); break; }
            char from[META_NAME_MAX + 16], to[META_NAME_MAX + 16];
            path_of(from, sizeof from, tgt_name); path_of(to, sizeof to, nm);
            if (ieq(nm, tgt_name)) break;
            if (EFI_ERROR(meta_rename(from, to))) { ui_modal_info("Rename Script", "Not renamed (a script of that name is there?)."); break; }
            if (have_file && ieq(open_name, tgt_name)) snprintf(open_name, sizeof open_name, "%s", nm);
            if (ieq(last_name, tgt_name)) snprintf(last_name, sizeof last_name, "%s", nm);
            macro_reload(); list_dir();
            { const INT32 i = file_index(nm); if (i >= 0) list_sel = (UINT32)i; }
            break; }
        case P_DELETE: {
            if (cancel) break;
            char path[META_NAME_MAX + 16]; path_of(path, sizeof path, tgt_name);
            meta_unlink(path);
            if (have_file && ieq(open_name, tgt_name)) { have_file = FALSE; open_name[0] = 0; undo_clear(); len = 0; }
            focus_list = TRUE;
            macro_reload(); list_dir();
            ui_toast_show("Deleted");
            break; }
        case P_UNSAVED:
            if (cancel || ui_modal_button_idx() == 2) break;                      /* Cancel */
            if (ui_modal_button_idx() == 0 && !save_file()) break;                /* Save */
            if (ui_modal_button_idx() == 1) saved_pos = undo_pos;   /* Don't Save — dropped: the next open reads the file */
            run_next(pend_next);
            break;
        case P_FIND:
            if (cancel) break;
            snprintf(find_text, sizeof find_text, "%s", ui_modal_input_text());
            find_go(find_back);
            break;
        case P_RFROM:
            if (cancel || !ui_modal_input_text()[0]) break;
            snprintf(repl_from, sizeof repl_from, "%s", ui_modal_input_text());
            snprintf(find_text, sizeof find_text, "%s", repl_from);
            ui_modal_input("Replace All With", "", 63); pend = P_RTO;
            break;
        case P_RTO:
            if (cancel) break;
            replace_all(repl_from, ui_modal_input_text());
            break;
        case P_RECORD:                                                  /* the box after a recording */
            if (!cancel && ui_modal_button_idx() == 0) insert_recording();
            else if (!cancel && ui_modal_button_idx() == 1) { rec_wait = TRUE; rec_ended = FALSE; exit_req = UI_MACROAPP_EXIT_RECORD; }
            free(rec_code); rec_code = NULL;
            break;
        case P_IASK:                                                    /* a value an Insert item asks */
            if (cancel) { blank_b = 0; break; }
            if (iq_take(ui_modal_input_text())) { iq_n++; iq_ask(); }
            break;
        case P_IASKERR: iq_ask(); break;                                /* the same question again */
        case P_ICODE:                                                   /* its Insert Code box */
            if (!cancel && ui_modal_button_idx() == 0) put_code(iq_code, FALSE);
            else if (!cancel && ui_modal_button_idx() == 1) ui_macroins_open(blank_valid() ? blank_k : MI_KINDS);   /* Back */
            else blank_b = 0;
            free(iq_code); iq_code = NULL;
            break;
        case P_INSERT:                                                  /* the Insert Code box */
            if (!cancel && ui_modal_button_idx() == 0) insert_picked();
            else if (!cancel && ui_modal_button_idx() == 2) ui_mscreen_drop();
            else { ui_mscreen_back(); pick_on = TRUE; exit_req = UI_MACROAPP_EXIT_PICK; }   /* Back · Esc */
            break;
        case P_GOTO: {
            if (cancel) break;
            const UINT32 l = (UINT32)strtoul(ui_modal_input_text(), NULL, 10);
            if (l) goto_line(l);
            break; }
        default: break;
        }
        dirty_view = TRUE;
    }
    { const mins_item_t *it = ui_macroins_take(); if (it) { insert_item(it); dirty_view = TRUE; } }
    if (!ui_modal_is_visible() && ui_macroimg_is_open()) {
        const UINT32 r = ui_macroimg_tick();
        if (r == 2) { macro_reload(); collect_errors(); }                /* a used one went: its rules report it */
        if (r) dirty_view = TRUE;
    }
    { char f[META_NAME_MAX]; UINT32 l; if (ui_macroimg_take_goto(f, sizeof f, &l)) { go_to_script(f, l); dirty_view = TRUE; } }
    if (dragging && !input_router_button_held(0)) dragging = FALSE;
    if (dirty_view) { render(); dirty_view = FALSE; }
}

ui_macroapp_exit_t ui_macroapp_consume_exit_request(void)
{
    const ui_macroapp_exit_t r = exit_req;
    exit_req = UI_MACROAPP_EXIT_NONE;
    return r;
}
