/*
 * macro_rec.c — the macro editor's Insert ▶ Record Input (DESIGN-MACRO.md §9.4 · §mac-rec · §11.14).
 *
 * What the user gives the GUEST — keys as the guest keyboard gets them (kbd_dev_key_down/up while they go to a guest
 * sink), mouse reports while the guest has the mouse — is noted with its guest time.  The host UI's keys are not
 * (the guest does not get them), nor the macros' own input (kbd_dev_inject, and the engine thread's mouse reports).
 * The editor starts it (the guest runs; ui.c's recording mode), the menu hotkey ends it, and the notes become lines a
 * person can read and change, for the editor's Insert Code box — they go in at its caret.  A guest hotkey pressed
 * meanwhile does nothing and is left out (macro_rec_hotkey_taken), with the Ctrl / Alt held for it.
 *
 *   letters typed with no Ctrl/Alt/Win held  → type_text("…")      (a pause over 0.6 s splits it)
 *   a key tapped with modifiers / alone       → press("Ctrl+S") · press("F1")
 *   a key held over other input               → key_down("…") … key_up("…")
 *   mouse motion                              → mouse_path{ dx, dy, ms, … }  (10 ms buckets — the guest's mouse
 *                                               reads no finer) · mouse_button(b, down) · mouse_wheel(n)
 *   time between                              → sleep(s)  (guest time, as the macros' own)
 *
 * The chord that started and the one that stopped the recording are taken out: a key let go that was never pressed
 * in the recording, a key pressed that was never let go.  Auto-repeat makes (a held key's) are dropped: the replay
 * holds the key, and a guest that wants repeats from the keyboard gets them as a typematic keyboard gives them.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "driver/mouse_dev.h"
#include "tools/macro.h"
#include "tools/gtime.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "fs/meta.h"
#include "driver/kbd_dev.h"
#include "ui/ui.h"
#include "ui/ui_toast.h"

volatile BOOLEAN g_macro_rec_on;
__thread BOOLEAN g_macro_rec_self;          /* the macro engine's thread: its mouse is not the user's */

typedef struct { UINT64 g; UINT8 mouse; UINT8 down; UINT16 key; INT16 dx, dy; INT8 dz; UINT8 btn; UINT8 skip; } rev_t;
#define EV_HOTKEY 2                          /* .mouse: a hotkey was taken here — the modifiers held for it are its */

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static rev_t  *ev;
static size_t  nev, cap;
static UINT64  g_start, g_end;
static UINT8   g_btn0;                       /* the buttons as the recording began */
static UINT8   g_skip_up[512];               /* a taken hotkey's key: its up is left out too */
#define REC_MAX (1u << 20)                   /* a million inputs — hours of play; past it the recording stops growing */

static void add(const rev_t *e)
{
    pthread_mutex_lock(&g_mtx);
    if (g_macro_rec_on && nev < REC_MAX) {
        if (nev == cap) {
            size_t nc = cap ? cap * 2 : 4096;
            rev_t *n = realloc(ev, nc * sizeof *ev);
            if (n) { ev = n; cap = nc; }
        }
        if (nev < cap) ev[nev++] = *e;
    }
    pthread_mutex_unlock(&g_mtx);
}

static UINT16 kix(UINT16 k) { return (UINT16)(k == KBD_KEY_PAUSE ? 0 : (KBD_KEY_IS_E0(k) ? 256 : 0) + KBD_KEY_CODE(k)); }

void macro_rec_key(UINT16 key, BOOLEAN down)
{
    if (ui_consumes_input()) return;
    rev_t e = { .g = guest_now(), .down = (UINT8)down, .key = key };
    if (!down) { pthread_mutex_lock(&g_mtx); e.skip = g_skip_up[kix(key)]; g_skip_up[kix(key)] = 0; pthread_mutex_unlock(&g_mtx); }
    add(&e);
}

void macro_rec_hotkey_taken(UINT16 key)
{
    if (!g_macro_rec_on) return;
    pthread_mutex_lock(&g_mtx);
    for (size_t i = nev; i-- > 0; )                           /* its down — it came just before */
        if (!ev[i].mouse && ev[i].key == key && ev[i].down) { ev[i].skip = 1; break; }
    g_skip_up[kix(key)] = 1;
    pthread_mutex_unlock(&g_mtx);
    rev_t m = { .g = guest_now(), .mouse = EV_HOTKEY };
    add(&m);
}

static UINT8 g_btn_last;
void macro_rec_mouse(INT16 dx, INT16 dy, INT8 dz, UINT8 buttons)
{
    if (g_macro_rec_self || ui_consumes_input()) return;
    if (!dx && !dy && !dz && buttons == g_btn_last) return;   /* a move the host mouse's dpi made less than one count */
    g_btn_last = buttons;
    rev_t e = { .g = guest_now(), .mouse = 1, .dx = dx, .dy = dy, .dz = dz, .btn = buttons };
    add(&e);
}

BOOLEAN macro_rec_active(void) { return g_macro_rec_on; }

void macro_rec_start(void)
{
    macro_stop_actions();                                     /* nothing of the macros' own runs into it (§11.14) */
    pthread_mutex_lock(&g_mtx);
    nev = 0; g_start = guest_now(); g_end = 0;
    g_btn0 = g_btn_last = mouse_dev_buttons();                             /* (not the first report's: that can be the first press) */
    memset(g_skip_up, 0, sizeof g_skip_up);
    g_macro_rec_on = TRUE;
    pthread_mutex_unlock(&g_mtx);
    serial_printf("[macro] recording input\n");
    macro_log_add(MACRO_LOG_INFO, "", "recording input");
}

/* ---- turning the notes into Lua ----------------------------------------------------------------------------- */

typedef struct { char *b; size_t n, cap; UINT64 tl; int lines; } out_t;

static void put(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(out_t *o, const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int w = vsnprintf(o->b + o->n, o->cap - o->n, fmt, ap);
        va_end(ap);
        if (w < 0) return;
        if (o->n + (size_t)w + 1 < o->cap) { o->n += (size_t)w; return; }
        size_t nc = o->cap * 2 + (size_t)w + 64;
        char *nb = realloc(o->b, nc);
        if (!nb) return;
        o->b = nb; o->cap = nc;
    }
}

static double sec(UINT64 t) { return tsc_per_us ? (double)t / ((double)tsc_per_us * 1e6) : 0; }

/* the time up to t, as a sleep (under 20 ms is in the noise of how often the engine looks) */
static void wait_to(out_t *o, UINT64 t)
{
    if (t > o->tl) {
        const double s = sec(t - o->tl);
        if (s >= 0.02) { put(o, "  sleep(%.2f)\n", s); o->tl = t; }
    }
}

static BOOLEAN is_mod(UINT16 k)
{
    return k == 0x1D || k == KBD_KEY_E0(0x1D) || k == 0x38 || k == KBD_KEY_E0(0x38) || k == 0x2A || k == 0x36 ||
           k == KBD_KEY_E0(0x5B) || k == KBD_KEY_E0(0x5C);
}
static BOOLEAN is_shift(UINT16 k) { return k == 0x2A || k == 0x36; }

/* a key's name for press / key_down: the engine's own names (macro.c), else its character */
static const char *kname(UINT16 k, char *tmp)
{
    const char *n = macro_key_name(k);
    if (n) return n;
    const int c = macro_key_char(k, FALSE);
    if (c > ' ' && c < 127) { tmp[0] = (char)c; tmp[1] = 0; return tmp; }
    snprintf(tmp, 12, "sc%03X", k);
    return tmp;
}

enum { MS_NONE, MS_PENDING, MS_USED, MS_SENT };   /* a modifier: down, not yet written · taken by a press / type · key_down written */

typedef struct {
    out_t  *o;
    char    typ[4096]; size_t tn; UINT64 t0, tlast;
    int     pathn; UINT64 pt_last; INT32 pdx, pdy;   /* the open mouse_path entry */
    BOOLEAN path_open;
} conv_t;

static void lua_str(out_t *o, const char *s, size_t n)
{
    put(o, "\"");
    for (size_t i = 0; i < n; i++) {
        const char c = s[i];
        if (c == '\n') put(o, "\\n"); else if (c == '\t') put(o, "\\t"); else if (c == '\b') put(o, "\\b");
        else if (c == '"' || c == '\\') put(o, "\\%c", c); else put(o, "%c", c);
    }
    put(o, "\"");
}

static void flush_typing(conv_t *c)
{
    if (!c->tn) return;
    wait_to(c->o, c->t0);
    put(c->o, "  type_text("); lua_str(c->o, c->typ, c->tn); put(c->o, ")\n");
    c->o->tl = c->tlast;
    c->tn = 0;
}

static void flush_path(conv_t *c)
{
    if (!c->path_open) return;
    if (c->pdx || c->pdy) put(c->o, "%s%d,%d,0", c->pathn++ ? ", " : "", (int)c->pdx, (int)c->pdy);
    put(c->o, " }\n");
    c->o->tl = c->pt_last;
    c->path_open = FALSE; c->pathn = 0; c->pdx = c->pdy = 0;
}

static BOOLEAN convert(rev_t *e, size_t n, out_t *o)
{
    /* the chords around the recording: ups with no down before · downs with no up after */
    static UINT8 seen[512];
    UINT8 *keep = calloc(n ? n : 1, 1);
    if (!keep) return FALSE;
    memset(seen, 0, sizeof seen);
    for (size_t i = 0; i < n; i++) {
        if (e[i].skip) { keep[i] = 0; continue; }
        if (e[i].mouse) { keep[i] = 1; continue; }
        const UINT16 ix = (UINT16)(e[i].key & 0x1FF);
        if (e[i].down) { keep[i] = 1; seen[ix] = 1; }
        else { keep[i] = seen[ix]; seen[ix] = 0; }
    }
    memset(seen, 0, sizeof seen);
    for (size_t i = n; i-- > 0; ) {
        if (e[i].mouse || !keep[i]) continue;
        const UINT16 ix = (UINT16)(e[i].key & 0x1FF);
        if (!e[i].down) seen[ix] = 1;
        else if (!seen[ix]) keep[i] = 0;
    }

    conv_t c = { .o = o };
    UINT8 mod[512] = { 0 };          /* MS_* per modifier key */
    UINT8 held[512] = { 0 };         /* non-modifier keys down (for auto-repeat) */
    UINT8 *used_up = calloc(n ? n : 1, 1);
    UINT8 btn = g_btn0;
    if (!used_up) { free(keep); return FALSE; }

    for (size_t i = 0; i < n; i++) {
        if (!keep[i] || used_up[i]) continue;
        const rev_t *x = &e[i];
        char t1[16], t2[16];
        if (x->mouse == EV_HOTKEY) {                                       /* the Ctrl / Alt held were the hotkey's */
            for (int k = 0; k < 512; k++) if (mod[k] == MS_PENDING) mod[k] = MS_USED;
            continue;
        }
        if (x->mouse) {
            flush_typing(&c);
            for (int k = 0; k < 512; k++) if (mod[k] == MS_PENDING) {      /* Shift+click: the modifier goes down first */
                flush_path(&c);
                wait_to(o, x->g);
                put(o, "  key_down(\"%s\")\n", kname(k >= 256 ? KBD_KEY_E0(k - 256) : (UINT16)k, t1));
                mod[k] = MS_SENT;
            }
            if (x->dx || x->dy) {
                if (!c.path_open) {
                    wait_to(o, x->g);
                    put(o, "  mouse_path{ ");
                    c.path_open = TRUE; c.pathn = 0; c.pt_last = x->g; c.pdx = c.pdy = 0;
                }
                const UINT64 gap = x->g > c.pt_last ? x->g - c.pt_last : 0;
                if (sec(gap) >= 0.010 && (c.pdx || c.pdy)) {             /* a new 10 ms bucket */
                    put(o, "%s%d,%d,", c.pathn++ ? ", " : "", (int)c.pdx, (int)c.pdy);
                    put(o, "%d", (int)(sec(gap) * 1000 + 0.5));
                    if (c.pathn % 8 == 0) put(o, "\n    ");
                    c.pdx = c.pdy = 0;
                    c.pt_last = x->g;
                } else if (!c.pdx && !c.pdy && c.pathn == 0) c.pt_last = x->g;
                c.pdx += x->dx; c.pdy += x->dy;
            }
            if (x->btn != btn) {
                flush_path(&c);
                wait_to(o, x->g);
                for (int b = 0; b < 3; b++) {
                    const UINT8 bit = (UINT8)(1u << b);
                    if ((x->btn ^ btn) & bit)
                        put(o, "  mouse_button(%d, %s)\n", b == 0 ? 1 : b == 1 ? 2 : 3, (x->btn & bit) ? "true" : "false");
                }
                btn = x->btn;
            }
            if (x->dz) { flush_path(&c); wait_to(o, x->g); put(o, "  mouse_wheel(%d)\n", (int)x->dz); }
            continue;
        }
        flush_path(&c);
        const UINT16 k = x->key, ix = (UINT16)(k == KBD_KEY_PAUSE ? 0 : (KBD_KEY_IS_E0(k) ? 256 : 0) + KBD_KEY_CODE(k));
        if (is_mod(k)) {
            if (x->down) { if (mod[ix] == MS_NONE) mod[ix] = MS_PENDING; continue; }
            if (mod[ix] == MS_PENDING) { flush_typing(&c); wait_to(o, x->g); put(o, "  press(\"%s\")\n", kname(k, t1)); }
            else if (mod[ix] == MS_SENT) { flush_typing(&c); wait_to(o, x->g); put(o, "  key_up(\"%s\")\n", kname(k, t1)); }
            mod[ix] = MS_NONE;
            continue;
        }
        if (!x->down) {                                                    /* the up of a held key */
            held[ix] = 0;
            flush_typing(&c); wait_to(o, x->g); put(o, "  key_up(\"%s\")\n", kname(k, t1));
            continue;
        }
        if (held[ix]) continue;                                            /* auto-repeat */
        /* a tap: the next key input is its own up, with no mouse input between */
        size_t j = i + 1;
        while (j < n && !keep[j]) j++;
        const BOOLEAN tap = j < n && !e[j].mouse && !e[j].down && e[j].key == k;
        BOOLEAN shift = FALSE, other = FALSE, sent = FALSE;
        for (int m = 0; m < 512; m++) {
            if (mod[m] == MS_NONE) continue;
            if (mod[m] == MS_SENT) sent = TRUE;
            if (is_shift((UINT16)m)) shift = TRUE; else other = TRUE;
        }
        if (tap && !sent) {
            const double hold = sec(e[j].g - x->g);              /* a key held long is a press with its hold, not typing */
            const int ch = other || hold >= 0.25 ? 0 : macro_key_char(k, shift);
            if (ch) {
                if (c.tn && sec(x->g - c.tlast) > 0.6) flush_typing(&c);
                if (!c.tn) c.t0 = x->g;
                if (c.tn < sizeof c.typ) c.typ[c.tn++] = (char)ch;
                c.tlast = e[j].g;
            } else {
                flush_typing(&c);
                wait_to(o, x->g);
                put(o, "  press(\"");
                for (int m = 0; m < 512; m++)
                    if (mod[m] != MS_NONE) put(o, "%s+", kname(m >= 256 ? KBD_KEY_E0(m - 256) : (UINT16)m, t2));
                if (hold >= 0.25) put(o, "%s\", %.2f)\n", kname(k, t1), hold);
                else              put(o, "%s\")\n", kname(k, t1));
                o->tl = e[j].g;
            }
            for (int m = 0; m < 512; m++) if (mod[m] == MS_PENDING) mod[m] = MS_USED;
            used_up[j] = 1;
            continue;
        }
        /* held over other input */
        flush_typing(&c);
        wait_to(o, x->g);
        for (int m = 0; m < 512; m++) if (mod[m] == MS_PENDING) {
            put(o, "  key_down(\"%s\")\n", kname(m >= 256 ? KBD_KEY_E0(m - 256) : (UINT16)m, t2));
            mod[m] = MS_SENT;
        }
        put(o, "  key_down(\"%s\")\n", kname(k, t1));
        held[ix] = 1;
    }
    flush_typing(&c);
    flush_path(&c);
    free(keep); free(used_up);
    return TRUE;
}

/* Stop: the rule file.  out = what happened, for a modal or toast.  FALSE = nothing was recorded or it could not be
 * written (out says which). */
/* the menu hotkey: no more notes (the chord that ended it is a down with no up — left out) */
void macro_rec_end(void)
{
    pthread_mutex_lock(&g_mtx);
    g_macro_rec_on = FALSE;
    g_end = guest_now();
    const size_t n = nev;
    pthread_mutex_unlock(&g_mtx);
    serial_printf("[macro] recording ended — %lu inputs\n", (UINT64)n);
}

char *macro_rec_finish(char *why, size_t wcap)
{
    pthread_mutex_lock(&g_mtx);
    g_macro_rec_on = FALSE;
    rev_t *e = ev; size_t n = nev;
    ev = NULL; nev = cap = 0;
    const UINT64 g0 = g_start, g1 = g_end ? g_end : guest_now();
    pthread_mutex_unlock(&g_mtx);

    out_t o = { .b = malloc(65536), .cap = 65536, .tl = g0 };
    for (size_t i = 0; i < n; i++)                            /* it plays from the first input: no wait before */
        if (!e[i].skip && e[i].mouse != EV_HOTKEY && (e[i].mouse || e[i].down)) { o.tl = e[i].g; break; }
    if (!o.b) { free(e); snprintf(why, wcap, "Out of memory."); return NULL; }
    o.b[0] = 0;
    if (!convert(e, n, &o)) { free(e); free(o.b); snprintf(why, wcap, "Out of memory."); return NULL; }
    free(e);
    if (!o.n) {
        free(o.b);
        snprintf(why, wcap, "Nothing was recorded: no key or mouse input reached the guest.");
        macro_log_add(MACRO_LOG_INFO, "", "recording ended - nothing recorded");
        return NULL;
    }
    char t[120]; snprintf(t, sizeof t, "recording ended - %.1f s of guest time", sec(g1 - g0));
    macro_log_add(MACRO_LOG_INFO, "", t);
    snprintf(why, wcap, "%.1f s of guest time", sec(g1 - g0));
    return o.b;
}
