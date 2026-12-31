/*
 * ui_mscreen.c — Image from Screen (ui_mscreen.h · DESIGN-MACRO §11.4).
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui/ui_mscreen.h"
#include "ui/ui_draw.h"
#include "ui/ui_modal.h"
#include "ui/ui_toast.h"
#include "render/render_ctx.h"
#include "driver/input_router.h"
#include "driver/kbd_dev.h"
#include "tools/macro.h"
#include "tools/macro_screen.h"
#include "tools/png.h"
#include "tools/serial.h"
#include "fs/meta.h"

enum { ST_PICK, ST_HOW, ST_NAME, ST_NAME_BAD, ST_REPLACE, ST_DONE };

#define INLINE_MAX  64                /* pixels — up to this many may be written in the script */

#define LOUPE_SRC   15                /* pixels around the pointer … */
#define LOUPE_ZOOM  6                 /* … each drawn 6 × 6 */
#define LOUPE_PX    (LOUPE_SRC * LOUPE_ZOOM)

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;   /* the picture: the presenter draws it while we free it */

static struct {
    BOOLEAN     on;
    UINT32     *px;                   /* the picture, w × h, 0x00RRGGBB */
    UINT32      w, h;
    mscr_area_t area[MSCR_MAX_AREAS];
    UINT32      narea;
    BOOLEAN     down;                 /* a press is on: anchor → pointer is the area being drawn */
    BOOLEAN     cut;                  /* … and it cuts (the right button · Shift+Space) instead of adding */
    INT32       ax, ay;
    int         st;
    char        edit[MSCR_NAME_LEN];  /* picking a saved image again ("" = not a file) */
    char        name[MSCR_NAME_LEN];  /* the name being saved */
    UINT32      gen;                  /* bumps on every change the picture shows */
} ed;

typedef struct { UINT32 n; mscr_area_t a[MSCR_MAX_AREAS]; } pick_t;     /* a step's picked areas, for undo */
#define UNDO_N 64
static pick_t g_undo[UNDO_N], g_redo[UNDO_N];
static UINT32 g_nundo, g_nredo;
static INT32       g_lastx, g_lasty;       /* the pointer on the picture, last seen */
static char        g_req[MSCR_NAME_LEN];
static BOOLEAN     g_req_edit;
static mscr_area_t g_req_area[MSCR_MAX_AREAS];
static UINT32      g_req_narea;
static BOOLEAN     g_done;                 /* the last session made something: g_code — the picture is kept for it */
static char        g_code[8192];
static BOOLEAN     g_write;                /* … and a file to write when the Insert Code box says so: ed.name */
static BOOLEAN     g_resume;               /* the next enter: the kept session again, as it was (Back) */

void ui_mscreen_request(const char *file, const mscr_area_t *area, UINT32 narea)
{
    g_req_edit = file && file[0];
    g_req[0] = 0;
    if (g_req_edit) mscr_name_norm(file, g_req);
    g_req_narea = !g_req_edit && area && narea <= MSCR_MAX_AREAS ? narea : 0;
    if (g_req_narea) memcpy(g_req_area, area, sizeof g_req_area[0] * g_req_narea);
}

BOOLEAN ui_mscreen_result(char *code, UINTN cap, char *writes, UINTN wcap)
{
    if (!g_done) return FALSE;
    if (code && cap) snprintf(code, cap, "%s", g_code);
    if (writes && wcap) {
        if (g_write) snprintf(writes, wcap, "%s/%s.REF + .PNG (%s)", &MSCR_DIR[MSCR_DIR[0] == '/'], ed.name, mscr_exists(ed.name) ? "replaces it" : "new");
        else writes[0] = 0;
    }
    return TRUE;
}

static void drop_picture(void)
{
    pthread_mutex_lock(&g_mtx);
    ed.on = FALSE;
    free(ed.px); ed.px = NULL;
    pthread_mutex_unlock(&g_mtx);
}

BOOLEAN ui_mscreen_commit(void)
{
    BOOLEAN ok = TRUE;
    if (g_done && g_write && ed.px) {
        pthread_mutex_lock(&g_mtx);
        const EFI_STATUS st = mscr_save(ed.name, ed.px, ed.w, ed.w, ed.h, ed.area, ed.narea);
        pthread_mutex_unlock(&g_mtx);
        ok = !EFI_ERROR(st);
        if (ok) {
            macro_screen_changed();
            char t[80]; snprintf(t, sizeof t, "Image %s saved", ed.name);
            ui_toast_show(t);
            serial_printf("[mscreen] saved %s — %u area(s)\n", ed.name, ed.narea);
        } else ui_toast_show("The image could not be saved");
    }
    g_done = g_write = g_resume = FALSE;
    drop_picture();
    return ok;
}

void ui_mscreen_back(void) { if (g_done && ed.px) g_resume = TRUE; }

void ui_mscreen_drop(void) { g_done = g_write = g_resume = FALSE; drop_picture(); }

void ui_mscreen_abandon(void) { g_done = g_write = g_resume = FALSE; }

/* ------------------------------------------------------------------------------------------------ */
/* Entering                                                                                         */
/* ------------------------------------------------------------------------------------------------ */

static BOOLEAN take_guest_picture(void)
{
    for (int tries = 0; tries < 8; tries++) {
        UINT32 s0 = 0, s1 = 0;
        surface_t f = guest_present_peek(&s0);
        if (!f.pixels || !f.used.w || !f.used.h) return FALSE;
        UINT32 *px = malloc((size_t)f.used.w * f.used.h * 4);
        if (!px) return FALSE;
        for (UINT32 y = 0; y < f.used.h; y++)
            memcpy(px + (size_t)y * f.used.w, f.pixels + (size_t)(f.used.y + y) * f.stride + f.used.x, (size_t)f.used.w * 4);
        (void)guest_present_peek(&s1);
        if (s1 != s0 && tries < 7) { free(px); continue; }
        ed.px = px; ed.w = f.used.w; ed.h = f.used.h;
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN take_saved_picture(const char *name)
{
    char why[200];
    mscr_t m;
    if (!mscr_load(name, &m, why, sizeof why)) { ui_toast_show(why); return FALSE; }
    char path[64]; snprintf(path, sizeof path, MSCR_DIR "/%s.PNG", m.name);
    UINT8 *file = malloc(32u << 20); UINTN got = 0;
    if (!file || EFI_ERROR(meta_read_file(path, file, 32u << 20, &got))) {
        free(file); ui_toast_show("Its picture (the .PNG) cannot be read"); return FALSE;
    }
    png_release();
    void *rgb = NULL; UINT32 w = 0, h = 0;
    BOOLEAN ok = !EFI_ERROR(png_decode_rgb(file, got, &rgb, &w, &h, NULL, NULL)) && w && h;
    free(file);
    if (ok && (w != m.fw || h != m.fh)) ok = FALSE;
    if (ok && (ed.px = malloc((size_t)w * h * 4)) != NULL) {
        const UINT8 *s = rgb;
        for (size_t i = 0; i < (size_t)w * h; i++, s += 3) ed.px[i] = ((UINT32)s[0] << 16) | ((UINT32)s[1] << 8) | s[2];
        ed.w = w; ed.h = h;
    } else ok = FALSE;
    png_release();
    mscr_free(&m);
    if (!ok) { ui_toast_show("Its picture (the .PNG) cannot be read"); return FALSE; }
    memcpy(ed.area, m.area, sizeof m.area); ed.narea = m.narea;
    memcpy(ed.edit, m.name, sizeof ed.edit);
    return TRUE;
}

BOOLEAN ui_mscreen_enter(void)
{
    if (g_resume && ed.px) {                                  /* Back from the Insert Code box: as it was */
        g_resume = FALSE; g_done = g_write = FALSE;
        pthread_mutex_lock(&g_mtx);
        ed.st = ST_PICK; ed.down = FALSE; ed.on = TRUE; ed.gen++;
        pthread_mutex_unlock(&g_mtx);
        input_router_set_cursor_bounds(ed.w, ed.h);
        input_router_set_cursor(g_lastx, g_lasty);
        serial_print("[mscreen] back to the picture\n");
        return TRUE;
    }
    g_resume = FALSE;
    pthread_mutex_lock(&g_mtx);
    free(ed.px);
    memset(&ed, 0, sizeof ed);
    g_nundo = g_nredo = 0;                                    /* a new picture: no steps to undo */
    g_done = g_write = FALSE; g_code[0] = 0;
    const BOOLEAN ok = g_req_edit ? take_saved_picture(g_req) : take_guest_picture();
    if (!ok && !g_req_edit) ui_toast_show("No guest picture to pick from yet");
    if (ok && !g_req_edit)                                    /* an image{…} picked again: its areas, where they fit */
        for (UINT32 i = 0; i < g_req_narea && ed.narea < MSCR_MAX_AREAS; i++)
            if ((UINT32)g_req_area[i].x + g_req_area[i].w <= ed.w && (UINT32)g_req_area[i].y + g_req_area[i].h <= ed.h)
                ed.area[ed.narea++] = g_req_area[i];
    g_req_edit = FALSE; g_req_narea = 0;
    if (ok) ed.on = TRUE;
    pthread_mutex_unlock(&g_mtx);
    if (!ok) return FALSE;
    input_router_set_cursor_bounds(ed.w, ed.h);
    input_router_set_cursor((INT32)ed.w / 2, (INT32)ed.h / 2);
    serial_printf("[mscreen] editor on a %ux%u picture%s%s\n", ed.w, ed.h, ed.edit[0] ? " — " : "", ed.edit);
    return TRUE;
}

void ui_mscreen_leave(void)
{
    if (!g_done) { drop_picture(); return; }                  /* given up */
    pthread_mutex_lock(&g_mtx);
    ed.on = FALSE;                                            /* something made: the picture stays for the box */
    pthread_mutex_unlock(&g_mtx);
}

void ui_mscreen_size(UINT32 *w, UINT32 *h) { *w = ed.w; *h = ed.h; }


/* ------------------------------------------------------------------------------------------------ */
/* Picking                                                                                          */
/* ------------------------------------------------------------------------------------------------ */

/* The pointer on the picture.  While a modal is up the cursor is the modal's (its own bounds): the picture keeps the
 * last place it had. */
static void pointer(INT32 *x, INT32 *y)
{
    if (ui_modal_is_visible()) { *x = g_lastx; *y = g_lasty; return; }
    input_router_get_cursor(x, y);
    g_lastx = *x; g_lasty = *y;
    if (*x < 0) *x = 0;
    if (*y < 0) *y = 0;
    if (*x >= (INT32)ed.w) *x = (INT32)ed.w - 1;
    if (*y >= (INT32)ed.h) *y = (INT32)ed.h - 1;
}

static int area_at(INT32 x, INT32 y)
{
    for (int i = (int)ed.narea - 1; i >= 0; i--) {
        const mscr_area_t *a = &ed.area[i];
        if (x >= a->x && x < a->x + a->w && y >= a->y && y < a->y + a->h) return i;
    }
    return -1;
}

static mscr_area_t drag_rect(INT32 x, INT32 y)
{
    const INT32 x0 = x < ed.ax ? x : ed.ax, x1 = x < ed.ax ? ed.ax : x;
    const INT32 y0 = y < ed.ay ? y : ed.ay, y1 = y < ed.ay ? ed.ay : y;
    return (mscr_area_t){ (UINT16)x0, (UINT16)y0, (UINT16)(x1 - x0 + 1), (UINT16)(y1 - y0 + 1) };
}

/* ---- what is picked = a set of pixels, kept as rectangles that do not overlap (§11.18 · 12-28 user) ----
 * A drag adds what is not picked yet (inside what is: nothing) · a right drag cuts.  The result must fit in
 * MSCR_MAX_AREAS rectangles, else the step is refused.  Every step can be undone (Ctrl+Z · Backspace) and redone. */

#define RMAX 96                                   /* working room while splitting */
typedef struct { UINT32 n; mscr_area_t a[RMAX]; } rset_t;

static void rpush(rset_t *s, UINT32 x0, UINT32 y0, UINT32 x1, UINT32 y1)   /* [x0, x1) × [y0, y1) */
{
    if (x1 > x0 && y1 > y0 && s->n < RMAX) s->a[s->n++] = (mscr_area_t){ (UINT16)x0, (UINT16)y0, (UINT16)(x1 - x0), (UINT16)(y1 - y0) };
}

/* a − b into out: at most 4 pieces (the rows above · below b, and the parts left · right of it between them) */
static BOOLEAN rminus(const mscr_area_t *a, const mscr_area_t *b, rset_t *out)
{
    const UINT32 ax0 = a->x, ay0 = a->y, ax1 = a->x + a->w, ay1 = a->y + a->h;
    const UINT32 bx0 = b->x, by0 = b->y, bx1 = b->x + b->w, by1 = b->y + b->h;
    if (bx0 >= ax1 || bx1 <= ax0 || by0 >= ay1 || by1 <= ay0) { rpush(out, ax0, ay0, ax1, ay1); return FALSE; }   /* apart */
    const UINT32 iy0 = by0 > ay0 ? by0 : ay0, iy1 = by1 < ay1 ? by1 : ay1;
    rpush(out, ax0, ay0, ax1, iy0);
    rpush(out, ax0, iy1, ax1, ay1);
    rpush(out, ax0, iy0, bx0 > ax0 ? bx0 : ax0, iy1);
    rpush(out, bx1 < ax1 ? bx1 : ax1, iy0, ax1, iy1);
    return TRUE;
}

/* neighbours that make one rectangle become one */
static void rmerge(rset_t *s)
{
    for (BOOLEAN again = TRUE; again; ) {
        again = FALSE;
        for (UINT32 i = 0; i < s->n && !again; i++)
            for (UINT32 j = i + 1; j < s->n && !again; j++) {
                mscr_area_t *p = &s->a[i], *q = &s->a[j];
                BOOLEAN m = FALSE;
                if (p->x == q->x && p->w == q->w && (p->y + p->h == q->y || q->y + q->h == p->y)) {
                    const UINT16 y = p->y < q->y ? p->y : q->y; p->h = (UINT16)(p->h + q->h); p->y = y; m = TRUE;
                } else if (p->y == q->y && p->h == q->h && (p->x + p->w == q->x || q->x + q->w == p->x)) {
                    const UINT16 x = p->x < q->x ? p->x : q->x; p->w = (UINT16)(p->w + q->w); p->x = x; m = TRUE;
                }
                if (m) { s->a[j] = s->a[--s->n]; again = TRUE; }
            }
    }
}

static void snap(pick_t *p) { p->n = ed.narea; memcpy(p->a, ed.area, sizeof p->a); }
static void restore(const pick_t *p) { ed.narea = p->n; memcpy(ed.area, p->a, sizeof ed.area); }

static void apply(const rset_t *r)                 /* a step that changed something: undo keeps the one before */
{
    if (g_nundo == UNDO_N) { memmove(g_undo, g_undo + 1, sizeof g_undo[0] * (UNDO_N - 1)); g_nundo--; }
    snap(&g_undo[g_nundo++]);
    g_nredo = 0;
    ed.narea = r->n; memcpy(ed.area, r->a, sizeof ed.area[0] * r->n);
}

static void add_rect(const mscr_area_t *r)
{
    rset_t now = { 0 }, nw = { 0 };
    nw.a[0] = *r; nw.n = 1;
    for (UINT32 i = 0; i < ed.narea; i++) {               /* the new rectangle less what is picked */
        rset_t t = { 0 };
        for (UINT32 k = 0; k < nw.n; k++) rminus(&nw.a[k], &ed.area[i], &t);
        nw = t;
    }
    if (!nw.n) { ui_toast_show("Already picked - a right drag cuts"); return; }
    now.n = ed.narea; memcpy(now.a, ed.area, sizeof ed.area[0] * ed.narea);
    for (UINT32 k = 0; k < nw.n && now.n < RMAX; k++) now.a[now.n++] = nw.a[k];
    rmerge(&now);
    if (now.n > MSCR_MAX_AREAS) { ui_toast_show("That would make more than 16 areas - not added"); return; }
    apply(&now);
}

static void cut_rect(const mscr_area_t *r)
{
    rset_t now = { 0 }; BOOLEAN hit = FALSE;
    for (UINT32 i = 0; i < ed.narea; i++) hit |= rminus(&ed.area[i], r, &now);
    if (!hit) { ui_toast_show("Nothing picked there to cut"); return; }
    rmerge(&now);
    if (now.n > MSCR_MAX_AREAS) { ui_toast_show("That cut would leave more than 16 areas - not cut"); return; }
    apply(&now);
}

static void undo(void)
{
    if (!g_nundo) { ui_toast_show("Nothing to undo"); return; }
    snap(&g_redo[g_nredo++]);
    restore(&g_undo[--g_nundo]);
    serial_printf("[mscreen] undo: %u areas\n", ed.narea);
}

static void redo(void)
{
    if (!g_nredo) { ui_toast_show("Nothing to redo"); return; }
    snap(&g_undo[g_nundo++]);
    restore(&g_redo[--g_nredo]);
    serial_printf("[mscreen] redo: %u areas\n", ed.narea);
}

static void press(BOOLEAN cut)
{
    INT32 x, y; pointer(&x, &y);
    ed.down = TRUE; ed.cut = cut; ed.ax = x; ed.ay = y;
    ed.gen++;
}

static void release(void)
{
    if (!ed.down) return;
    INT32 x, y; pointer(&x, &y);
    ed.down = FALSE;
    ed.gen++;
    const mscr_area_t r = drag_rect(x, y);
    const UINT32 n0 = ed.narea;
    if (ed.cut) cut_rect(&r); else add_rect(&r);
    serial_printf("[mscreen] %s %u,%u %ux%u: %u → %u areas\n", ed.cut ? "cut" : "add", r.x, r.y, r.w, r.h, n0, ed.narea);
}

static void save_file(void);

static void next_free_name(char *out)
{
    static char names[256][MSCR_NAME_LEN];
    const UINT32 n = mscr_list(names, 256);
    for (int k = 1; k < 1000; k++) {
        snprintf(out, MSCR_NAME_LEN, "IMAGE%d", k);
        BOOLEAN used = FALSE;
        for (UINT32 i = 0; i < n && !used; i++) used = !strcmp(names[i], out);
        if (!used) return;
    }
}

static void ask_name(const char *initial)
{
    ed.st = ST_NAME;
    ui_modal_input_upper("Image Name", initial, MSCR_NAME_LEN - 1);
}

static UINT32 picked_pixels(void)
{
    UINT32 n = 0;
    for (UINT32 i = 0; i < ed.narea; i++) n += (UINT32)ed.area[i].w * ed.area[i].h;
    return n;
}

static void ask_how(void)
{
    static char l0[80];
    snprintf(l0, sizeof l0, "%u area%s, %u pixel%s picked.", ed.narea, ed.narea == 1 ? "" : "s",
             picked_pixels(), picked_pixels() == 1 ? "" : "s");
    const char *lines[] = {
        l0, "",
        "File   - MACRO/SCREEN/NAME.REF: image(\"NAME\")",
        "Inline - the pixels written in the script: image{...}",
        "         (Esc: back to the picture)",
    };
    ed.st = ST_HOW;
    ui_modal_3way_lines("Image from Screen", lines, 5, "File", "Inline", "Back");
    ui_modal_3way_focus(1);
}

void ui_mscreen_key(UINT16 key, BOOLEAN shift)
{
    if (!ed.on || ed.st != ST_PICK) return;
    const BOOLEAN ctrl = kbd_dev_is_pressed(0x1D) || kbd_dev_is_pressed(KBD_KEY_E0(0x1D));
    const INT32 step = shift ? 10 : 1;
    INT32 x, y; input_router_get_cursor(&x, &y);
    switch (key) {
    case KBD_KEY_E0(0x48): input_router_set_cursor(x, y - step); break;
    case KBD_KEY_E0(0x50): input_router_set_cursor(x, y + step); break;
    case KBD_KEY_E0(0x4B): input_router_set_cursor(x - step, y); break;
    case KBD_KEY_E0(0x4D): input_router_set_cursor(x + step, y); break;
    case 0x39:                                                    /* Space = the left button · Shift+Space = the right */
        if (ed.down) release(); else press(shift);
        break;
    case 0x0E: case KBD_KEY_E0(0x53):                             /* Backspace · Delete: undo (a drag on: drops it) */
        if (ed.down) { ed.down = FALSE; ed.gen++; } else undo();
        break;
    case 0x2C: if (ctrl) { if (ed.down) ed.down = FALSE; else undo(); } break;   /* Ctrl+Z */
    case 0x15: if (ctrl && !ed.down) redo(); break;                              /* Ctrl+Y */
    case 0x1C: case KBD_KEY_E0(0x1C):
        if (ed.down) release();
        if (!ed.narea) { ui_toast_show("Pick an area first: drag, or click a pixel"); break; }
        if (ed.edit[0]) { memcpy(ed.name, ed.edit, sizeof ed.name); save_file(); }   /* picked again: under its name */
        else if (picked_pixels() <= INLINE_MAX) ask_how();
        else { char n[MSCR_NAME_LEN]; next_free_name(n); ask_name(n); }
        break;
    case 0x01:
        if (ed.down) { ed.down = FALSE; ed.gen++; }
        else ed.st = ST_DONE;
        break;
    default: break;
    }
    ed.gen++;
}

void ui_mscreen_button(UINT8 button, BOOLEAN down)
{
    if (!ed.on || ed.st != ST_PICK) return;
    if (button > 1) return;
    const BOOLEAN cut = button == 1;                              /* left adds · right cuts */
    if (down) {
        if (ed.down && ed.cut != cut) { ed.down = FALSE; ed.gen++; return; }   /* the other button: drops the drag */
        if (!ed.down) press(cut);
    } else if (ed.down && ed.cut == cut) release();
}

/* a file: written only when the Insert Code box says Insert (ui_mscreen_commit) */
static void save_file(void)
{
    g_done = g_write = TRUE;
    if (ed.edit[0]) g_code[0] = 0;                                /* the code already names it */
    else snprintf(g_code, sizeof g_code, "image(\"%s\")", ed.name);
    serial_printf("[mscreen] file %s — %u area(s), for the box\n", ed.name, ed.narea);
    ed.st = ST_DONE;
}

/* image{ x = …, y = …, w = …, h = …, "rrggbb …" } — or { {…}, {…} } for more than one area */
static void make_inline(void)
{
    size_t n = 0;
    const size_t cap = sizeof g_code;
    n += (size_t)snprintf(g_code + n, cap - n, "image{ ");
    for (UINT32 i = 0; i < ed.narea && n < cap; i++) {
        const mscr_area_t *a = &ed.area[i];
        n += (size_t)snprintf(g_code + n, cap - n, "%sx = %u, y = %u, w = %u, h = %u, \"",
                              ed.narea > 1 ? (i ? ", { " : "{ ") : "", a->x, a->y, a->w, a->h);
        for (UINT32 y = 0; y < a->h; y++)
            for (UINT32 x = 0; x < a->w && n + 8 < cap; x++)
                n += (size_t)snprintf(g_code + n, cap - n, "%s%06x", (x || y) ? " " : "",
                                      ed.px[(size_t)(a->y + y) * ed.w + a->x + x] & 0x00FFFFFFu);
        n += (size_t)snprintf(g_code + n, cap - n, "\"%s", ed.narea > 1 ? " }" : "");
    }
    if (n < cap) snprintf(g_code + n, cap - n, " }");
    g_done = TRUE; g_write = FALSE;
    serial_printf("[mscreen] inline — %u area(s), %u pixel(s)\n", ed.narea, picked_pixels());
    ed.st = ST_DONE;
}

BOOLEAN ui_mscreen_tick(void)
{
    if (!ed.on) return FALSE;
    if (ui_modal_is_visible()) return TRUE;
    switch (ed.st) {
    case ST_NAME: {
        if (ui_modal_was_cancelled()) { ed.st = ST_PICK; ed.gen++; break; }
        char n[MSCR_NAME_LEN];
        if (!mscr_name_norm(ui_modal_input_text(), n)) {
            ed.st = ST_NAME_BAD;
            ui_modal_info("Image Name", "1 to 16 of A-Z, 0-9, _ and - (no spaces).");
            break;
        }
        memcpy(ed.name, n, sizeof ed.name);
        if (mscr_exists(n)) {
            char b[80]; snprintf(b, sizeof b, "%s exists.  Replace it?", n);
            ed.st = ST_REPLACE;
            ui_modal_confirm("Image Name", b);
        } else save_file();
        break;
    }
    case ST_NAME_BAD: ask_name(ed.name[0] ? ed.name : ""); break;
    case ST_REPLACE:  if (ui_modal_was_cancelled()) ask_name(ed.name); else save_file(); break;
    case ST_HOW:
        if (ui_modal_was_cancelled() || ui_modal_button_idx() == 2) { ed.st = ST_PICK; ed.gen++; }
        else if (ui_modal_button_idx() == 1) make_inline();
        else { char n[MSCR_NAME_LEN]; next_free_name(n); ask_name(n); }
        break;
    default: break;
    }
    return ed.st != ST_DONE;
}

/* ------------------------------------------------------------------------------------------------ */
/* Drawing                                                                                          */
/* ------------------------------------------------------------------------------------------------ */

static inline UINT32 dim(UINT32 v) { return (v >> 2) & 0x003F3F3Fu; }     /* a quarter: what is not picked */

static void put(surface_t *o, INT32 x, INT32 y, UINT32 c)
{
    if (x >= 0 && y >= 0 && (UINT32)x < ed.w && (UINT32)y < ed.h) o->pixels[(size_t)y * o->stride + (UINT32)x] = c;
}

/* the area at full brightness, and a frame just outside it */
static void show_area(surface_t *o, const mscr_area_t *a, UINT32 frame)
{
    for (UINT32 y = a->y; y < (UINT32)a->y + a->h && y < ed.h; y++)
        memcpy(o->pixels + (size_t)y * o->stride + a->x, ed.px + (size_t)y * ed.w + a->x, (size_t)a->w * 4);
    const INT32 x0 = (INT32)a->x - 1, y0 = (INT32)a->y - 1, x1 = (INT32)a->x + a->w, y1 = (INT32)a->y + a->h;
    /* the frame goes round what is picked, not between its pieces: none on a picked pixel */
    for (INT32 x = x0; x <= x1; x++) { if (area_at(x, y0) < 0) put(o, x, y0, frame); if (area_at(x, y1) < 0) put(o, x, y1, frame); }
    for (INT32 y = y0; y <= y1; y++) { if (area_at(x0, y) < 0) put(o, x0, y, frame); if (area_at(x1, y) < 0) put(o, x1, y, frame); }
}

static void text(surface_t *o, UINT32 col, UINT32 row, const char *s, UINT32 fg, UINT32 bg)
{
    const UINT32 cols = ed.w / UI_CELL_W;
    if (col >= cols) return;
    char b[128]; snprintf(b, sizeof b, "%s", s);
    if (strlen(b) > cols - col) b[cols - col] = 0;
    ui_draw_string(o, col, row, b, fg, bg);
}

rect_t ui_mscreen_draw_onto(surface_t *out)
{
    rect_t r = { 0, 0, 0, 0 };
    pthread_mutex_lock(&g_mtx);
    if (!ed.on || !ed.px || !out || !out->pixels || ed.w > out->w || ed.h > out->h) { pthread_mutex_unlock(&g_mtx); return r; }

    out->used.x = 0; out->used.y = 0; out->used.w = ed.w; out->used.h = ed.h;   /* the picture's size, not the guest's now */
    for (UINT32 y = 0; y < ed.h; y++) {
        UINT32 *d = out->pixels + (size_t)y * out->stride;
        const UINT32 *s = ed.px + (size_t)y * ed.w;
        for (UINT32 x = 0; x < ed.w; x++) d[x] = dim(s[x]);
    }
    for (UINT32 i = 0; i < ed.narea; i++) show_area(out, &ed.area[i], 0x00FFFF55u);

    INT32 px, py; pointer(&px, &py);
    if (ed.down && !ed.cut) { mscr_area_t a = drag_rect(px, py); show_area(out, &a, 0x0055FFFFu); }
    if (ed.down && ed.cut) {                                      /* a cut: a red frame, the inside dimmed again */
        const mscr_area_t a = drag_rect(px, py);
        for (UINT32 y = a.y; y < (UINT32)a.y + a.h && y < ed.h; y++)
            for (UINT32 x = a.x; x < (UINT32)a.x + a.w && x < ed.w; x++) out->pixels[(size_t)y * out->stride + x] = dim(ed.px[(size_t)y * ed.w + x]);
        const INT32 x0 = (INT32)a.x - 1, y0 = (INT32)a.y - 1, x1 = (INT32)a.x + a.w, y1 = (INT32)a.y + a.h;
        for (INT32 x = x0; x <= x1; x++) { put(out, x, y0, 0x00FF5555u); put(out, x, y1, 0x00FF5555u); }
        for (INT32 y = y0; y <= y1; y++) { put(out, x0, y, 0x00FF5555u); put(out, x1, y, 0x00FF5555u); }
    }

    /* the pointer: a cross with a gap, so the pixel under it stays visible */
    for (INT32 k = 2; k <= 6; k++) {
        const UINT32 c = (k & 1) ? 0x00FFFFFFu : 0x00000000u;
        put(out, px - k, py, c); put(out, px + k, py, c); put(out, px, py - k, c); put(out, px, py + k, c);
    }

    /* the loupe — opposite corner from the pointer, when the picture has room for it */
    const BOOLEAN bar_bottom = py < (INT32)(UI_CELL_H * 3);
    if (ed.w >= LOUPE_PX * 3 && ed.h >= LOUPE_PX * 2) {
        const INT32 lx = px < (INT32)ed.w / 2 ? (INT32)ed.w - LOUPE_PX - 6 : 6;
        const INT32 ly = bar_bottom ? 6 : UI_CELL_H + 6;
            const mscr_area_t dr = ed.down ? drag_rect(px, py) : (mscr_area_t){ 0, 0, 0, 0 };
        for (INT32 sy = 0; sy < LOUPE_SRC; sy++)
            for (INT32 sx = 0; sx < LOUPE_SRC; sx++) {
                const INT32 gx = px - LOUPE_SRC / 2 + sx, gy = py - LOUPE_SRC / 2 + sy;
                UINT32 c = 0x00202020u;
                if (gx >= 0 && gy >= 0 && gx < (INT32)ed.w && gy < (INT32)ed.h) {
                    c = ed.px[(size_t)gy * ed.w + gx];
                    const BOOLEAN in_dr = gx >= dr.x && gx < dr.x + dr.w && gy >= dr.y && gy < dr.y + dr.h;
                    if (ed.cut ? (area_at(gx, gy) < 0 || in_dr) : (area_at(gx, gy) < 0 && !in_dr))
                        c = dim(c) + 0x00202020u;
                }
                for (INT32 zy = 0; zy < LOUPE_ZOOM; zy++)
                    for (INT32 zx = 0; zx < LOUPE_ZOOM; zx++)
                        put(out, lx + sx * LOUPE_ZOOM + zx, ly + sy * LOUPE_ZOOM + zy, c);
            }
        const INT32 c0 = lx + (LOUPE_SRC / 2) * LOUPE_ZOOM - 1, c1 = c0 + LOUPE_ZOOM + 1;   /* the pointer's pixel */
        const INT32 r0 = ly + (LOUPE_SRC / 2) * LOUPE_ZOOM - 1, r1 = r0 + LOUPE_ZOOM + 1;
        for (INT32 x = c0; x <= c1; x++) { put(out, x, r0, 0x00FFFFFFu); put(out, x, r1, 0x00FFFFFFu); }
        for (INT32 y = r0; y <= r1; y++) { put(out, c0, y, 0x00FFFFFFu); put(out, c1, y, 0x00FFFFFFu); }
        for (INT32 x = lx - 1; x <= lx + LOUPE_PX; x++) { put(out, x, ly - 1, 0x00FFFF55u); put(out, x, ly + LOUPE_PX, 0x00FFFF55u); }
        for (INT32 y = ly - 1; y <= ly + LOUPE_PX; y++) { put(out, lx - 1, y, 0x00FFFF55u); put(out, lx + LOUPE_PX, y, 0x00FFFF55u); }
    }

    /* the bar — at the top, or the bottom while the pointer is up there */
    if (ed.h >= UI_CELL_H * 4) {
        const UINT32 cols = ed.w / UI_CELL_W, row = bar_bottom ? ed.h / UI_CELL_H - 1 : 0;
        ui_fill_rect(out, 0, row * UI_CELL_H, ed.w, UI_CELL_H, CGA_BLUE);
        char b[128];
        if (ed.down) { const mscr_area_t a = drag_rect(px, py); snprintf(b, sizeof b, " %d,%d  %ux%u", ed.ax, ed.ay, a.w, a.h); }
        else snprintf(b, sizeof b, " %d,%d", px, py);
        text(out, 0, row, b, 0x00FFFFFFu, CGA_BLUE);
        snprintf(b, sizeof b, "%u area%s", ed.narea, ed.narea == 1 ? "" : "s");
        text(out, 16, row, b, 0x00FFFF55u, CGA_BLUE);
        const char *help = cols >= 80 ? "L-drag: add  R-drag: cut  Ctrl+Z: undo  Enter: done  Esc"
                         : cols >= 60 ? "L: add  R: cut  Ctrl+Z  Enter  Esc"
                         : "Enter  Esc";
        const UINT32 hc = (UINT32)strlen(help);
        if (cols >= hc + 27) text(out, cols - hc - 1, row, help, 0x00AAAAAAu, CGA_BLUE);
    }

    r.w = ed.w; r.h = ed.h;
    pthread_mutex_unlock(&g_mtx);
    return r;
}

UINT64 ui_mscreen_state_token(void)
{
    if (!ed.on) return 0;
    INT32 x, y; pointer(&x, &y);
    UINT64 t = 7;
    t = t * 1000003u + (UINT32)x;
    t = t * 1000003u + (UINT32)y;
    t = t * 1000003u + ed.gen;
    return t | 1;
}
