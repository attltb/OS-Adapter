/*
 * macro.c — Tools ▶ Input & Output Macro: the rule engine (docs/host/DESIGN-MACRO.md · phase 1 §9).
 *
 *   MACRO/<name>.LUA ──load──▶ one Lua state ──rule{}──▶ rules[]        (engine thread only)
 *   hotkeys · machine events ──post──▶ g_q (mutex) ──▶ engine loop ──▶ tasks (one coroutine each)
 *   engine loop ──publish──▶ g_info[] (mutex) ──▶ Setup
 *
 * ★Everything Lua runs on the engine thread.  Other threads post (macro_post_machine, macro_hotkey_poll) or read
 *  the published table — never the Lua state.
 * ★Time is guest time (guest_now, §mac-gtime): a task waits while the guest is paused (any mode but RUNNING) or a
 *  snapshot holds the keyboard, and its sleeps do not run out meanwhile.
 * ★No thread, no Lua and no audio source until there is a rule (§absent-dev).
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include "tools/macro.h"
#include "tools/macro_screen.h"
#include "tools/evpoint.h"
#include "vm.h"
#include "guest/command.h"   /* mem_read8 — guest RAM (§mac-mem) */
#include "render/render_ctx.h"
#include "tools/gtime.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "fs/meta.h"
#include "config/setup_cfg.h"
#include "driver/hotkey.h"
#include "driver/kbd_dev.h"
#include "driver/mouse_dev.h"
#include "guest/vga/render.h"
#include "guest/sound/audio.h"
#include "ui/ui.h"
#include "ui/ui_toast.h"

#define MACRO_DIR        "/MACRO"
#define MACRO_OFF_FILE   "/MACRO/OFF.TXT"        /* "file X.LUA" lines = the scripts switched off (a rule is switched off in its script: off = true) */
#define MACRO_PERSIST    "/MACRO/PERSIST.TXT"    /* `persist` — a Lua table literal */
#define MACRO_FILE_MAX   (1u << 20)
#define LUA_MEM_CAP      (64u << 20)
#define MAX_TASKS        64
#define MAX_TRIG         4
#define MEM_MAX  64           /* bytes a mem() trigger / wait_mem watches (sampled — §mac-mem) */
#define TEXT_MAX         128
#define SCAN_US          100000u                 /* text triggers look every 0.1 s of guest time */
#define BUDGET_STEP      100000                  /* instructions between budget checks … */
#define BUDGET_STEPS     100                     /* … 10 M per resume: a loop that never waits is stopped */
#define KEY_GAP_US       30000u                  /* between key events (guest time) */
#define KEY_CUT_US       20000u                  /* up between a press cut short and the next: more than one 60 Hz frame, for a game that polls */
#define SCR_CAP          (256u * 128u)

/* ================================================================================================ */
/* Logging                                                                                          */
/* ================================================================================================ */

static size_t cat(char *dst, size_t cap, size_t n, const char *s)
{
    while (s && *s && n + 1 < cap) dst[n++] = *s++;
    if (cap) dst[n < cap ? n : cap - 1] = 0;
    return n;
}

/* the macro log (the app's Log view · §11.5): the last MACRO_LOG_N lines, for as long as the machine runs */
static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;
static macro_log_t     g_log[MACRO_LOG_N];
static UINT32          g_log_seq;                /* lines ever added */
static UINT32 log_ms(void);

static void log_add(UINT8 kind, const char *who, const char *text)
{
    const UINT32 ms = log_ms();
    pthread_mutex_lock(&g_log_mtx);
    macro_log_t *e = &g_log[g_log_seq % MACRO_LOG_N];
    e->ms = ms; e->kind = kind;
    snprintf(e->who, sizeof e->who, "%s", who ? who : "");
    snprintf(e->text, sizeof e->text, "%s", text);
    size_t l = strlen(e->text);
    while (l && (e->text[l - 1] == '\n' || e->text[l - 1] == '\r')) e->text[--l] = 0;
    for (char *c = e->text; *c; c++) if (*c == '\n' || *c == '\t' || *c == '\r') *c = ' ';   /* a traceback: one line */
    g_log_seq++;
    pthread_mutex_unlock(&g_log_mtx);
}

void macro_log_add(UINT8 kind, const char *who, const char *text) { log_add(kind, who, text); }

UINT32 macro_log_seq(void)
{
    pthread_mutex_lock(&g_log_mtx);
    const UINT32 n = g_log_seq;
    pthread_mutex_unlock(&g_log_mtx);
    return n;
}

BOOLEAN macro_log_get(UINT32 seq, macro_log_t *out)
{
    pthread_mutex_lock(&g_log_mtx);
    const BOOLEAN ok = seq < g_log_seq && g_log_seq - seq <= MACRO_LOG_N;
    if (ok) *out = g_log[seq % MACRO_LOG_N];
    pthread_mutex_unlock(&g_log_mtx);
    return ok;
}

static void vmlog(UINT8 kind, const char *who, const char *fmt, va_list ap)
{
    char t[600];
    vsnprintf(t, sizeof t, fmt, ap);
    log_add(kind, who, t);
    char b[700];
    size_t n = cat(b, sizeof b, 0, "[macro] ");
    if (who) { n = cat(b, sizeof b, n, who); n = cat(b, sizeof b, n, ": "); }
    n = cat(b, sizeof b, n, t);
    size_t l = strlen(b);
    if (l + 1 < sizeof b && (l == 0 || b[l - 1] != '\n')) { b[l] = '\n'; b[l + 1] = 0; }
    serial_print_src(LOG_SRC_MACRO, b);
}

static void mlog(const char *who, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vmlog(MACRO_LOG_INFO, who, fmt, ap); va_end(ap);
}
static void mlogk(UINT8 kind, const char *who, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vmlog(kind, who, fmt, ap); va_end(ap);
}

/* ================================================================================================ */
/* Rules · tasks                                                                                    */
/* ================================================================================================ */

enum { T_HOTKEY, T_TEXT, T_EVERY, T_AFTER, T_MACHINE, T_EVENT, T_SCREEN, T_MEM, T_KEY, T_MBTN, T_WHEEL };
enum { M_SINGLE, M_RESTART, M_QUEUED, M_PARALLEL };
enum { W_RUN, W_SLEEP, W_HOSTSLEEP, W_TEXT, W_EVENT, W_KEYS, W_SCREEN, W_MEM, W_CALL };

typedef struct {
    int              kind;
    char             str[TEXT_MAX];      /* text · machine · event name */
    hotkey_binding_t hk;
    int              row, col;           /* text: 1-based, 0 = anywhere */
    BOOLEAN          nocase;
    UINT64           period, next;       /* every / after (guest ticks) */
    struct mimg     *img;                /* screen: the image (§5.1) · how to look · changes (else appears) */
    mscr_opt_t       opt;
    BOOLEAN          chg, now;           /* now: matched at the last look */
    UINT32           fx, fy;             /* where, then */
    int              pt;                 /* event: the VMM event point (evpoint.h) · -1 = a script's own event */
    int              ioport;             /* io(): the port (io.out · io.in) · -1 = not one */
    UINT32           maddr;              /* mem: guest physical address · length · the bytes as last seen */
    UINT16           mlen;
    UINT8            mbuf[MEM_MAX];
    BOOLEAN          mseen;
    BOOLEAN          prev;               /* text · screen: held at the last look (edge) */
    BOOLEAN          done;               /* after: fired */
    UINT16           ikey;               /* key(): the key · the ones that must be held with it (§11.19) */
    UINT16           ireq[3];
    UINT8            nreq;
    UINT8            ibtn;               /* mouse_btn(): 1 left · 2 right · 3 middle */
    BOOLEAN          take, up;           /* key · mouse_btn · wheel: kept from the guest · starts on letting go too */
} trig_t;

typedef struct {
    char    name[48], file[48];
    int     fn_ref, when_ref;
    int     mode;
    trig_t  trig[MAX_TRIG];
    int     ntrig;
    BOOLEAN on;
    char    error[240];
    UINT32  line;                        /* where its rule{ is */
    UINT32  fires;
    UINT64  last_g;
    int     running, queued;
} rule_t;

typedef struct {
    BOOLEAN    used;
    lua_State *co;
    int        co_ref;
    int        rule;
    int        wait;
    UINT64     until;                    /* W_SLEEP (guest) · W_HOSTSLEEP (host) · W_TEXT / W_EVENT deadline */
    BOOLEAN    timed;
    UINT32     run;                      /* W_KEYS: the run it waits for (0 = none) */
    char       wtext[TEXT_MAX];
    int        wrow, wcol;
    BOOLEAN    wnocase;
    struct mimg *wimg;                   /* W_SCREEN: the image · how to look · wait_changes · the last look */
    int        wimg_ref;
    mscr_opt_t wopt;
    BOOLEAN    wchg, wnow;
    UINT32     wx, wy;
    int        wpt;                      /* W_EVENT: the VMM event point · -1 = a script's own event */
    int        wport;                    /* W_EVENT from wait_io: the port · -1 = any */
    UINT32     watch;                    /* watch_event: the points this action collects (bit = evp_t) */
    UINT32     maddr; UINT16 mlen;       /* W_MEM: the bytes it waits to change from */
    UINT8      mbuf[MEM_MAX];
    struct { UINT8 p; int ref; } wq[16]; /* collected, oldest first, for its next wait_event of that point */
    int        wqn;
    int        nargs;                    /* values on co's stack for the next resume */
    BOOLEAN    killed;                   /* ended while its C call was on the stack — let go when it yields */
    BOOLEAN    on_stack;                 /* being resumed (an invoke() / call() inside it resumes another, nested) */
    UINT32     id;                       /* unique while the engine runs (a slot is used again) */
    /* call() (§11.24): the task that waits for this one · this one's end (ok · its run's returns · why not) */
    UINT32     waiter;
    BOOLEAN    end_ok;
    int        res_ref;
    const char *why;
    /* … and the caller's side: waiting for one · done · what came back */
    BOOLEAN    wait_call;
    BOOLEAN    call_done, call_ok;
    int        call_ref;
    const char *call_why;
} task_t;

static lua_State *L;
static rule_t     rules[MACRO_MAX_RULES];
static int        nrules;
static task_t     tasks[MAX_TASKS];
static task_t    *g_cur;                 /* the task being resumed (NULL = a file loading) */
static UINT32     g_task_id;             /* the last task id given */
static UINT32     g_call_from;           /* call(): the caller's id for the task start_rule makes now (0 = none) */
static const char *g_cur_file;
static int        g_budget;
static UINT64     g_g0;                  /* guest time at engine start */
static size_t     g_lua_mem;
static BOOLEAN    g_persist_dirty;

/* file errors, shown in Setup as rows of their own */
typedef struct { char file[48]; char error[240]; } ferr_t;
static ferr_t     ferrs[8];
static int        nferrs;

static UINT64 sec_to_ticks(double s) { return s <= 0 ? 0 : (UINT64)(s * 1e6) * tsc_per_us; }
static double ticks_to_sec(UINT64 t) { return tsc_per_us ? (double)t / ((double)tsc_per_us * 1e6) : 0; }
static UINT32 log_ms(void) { return g_g0 ? (UINT32)(ticks_to_sec(guest_now() - g_g0) * 1000) : 0; }

/* ================================================================================================ */
/* Cross-thread state                                                                               */
/* ================================================================================================ */

static pthread_mutex_t g_mtx  = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv   = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_done = PTHREAD_COND_INITIALIZER;
static BOOLEAN g_thread_up, g_engine_up;
static volatile BOOLEAN g_enabled = TRUE;
static BOOLEAN g_req_reload, g_req_stop, g_req_conds;
static volatile BOOLEAN g_frame_watch;   /* a trigger or a wait looks at the screen: a new frame wakes the engine (§11.31) */
static BOOLEAN g_frame_new;              /* under g_mtx */
static UINT32  g_reload_seq, g_reload_done;
static BOOLEAN g_loaded_snap;

#define QMAX 64
typedef struct { int kind; int rule; char name[48]; UINT8 down; INT8 n; } qev_t;   /* kind: 0 machine · 1 hotkey · 2 Run Now (Setup) · 3 key · 4 mouse button · 5 wheel */
static qev_t   g_q[QMAX];
/* VMM event points (evpoint.h) fired and not yet taken */
#define PQMAX 256
typedef struct { UINT8 p; INT64 v[EVP_MAX_FIELDS]; char text[128]; UINT64 g; } pev_t;
static pev_t   pq[PQMAX];
static UINT32  pq_head, pq_tail, pq_dropped;          /* under g_mtx */
static int     g_qn;

/* hotkey chords, published for the input thread */
typedef struct { hotkey_binding_t hk; int rule; BOOLEAN prev; } hkpub_t;
static hkpub_t g_hk[MACRO_MAX_RULES];
static int     g_nhk;

/* key() · mouse_btn() · wheel(), published for the input threads (§11.19) — kbd_dev · mouse_dev ask before the guest */
typedef struct { int rule; UINT8 kind; UINT16 key; UINT16 req[3]; UINT8 nreq; UINT8 btn; BOOLEAN take, up; char name[24]; } inpub_t;
#define MAX_IN 64
static inpub_t g_in[MAX_IN];
volatile int   g_macro_in_n;

static macro_rule_info_t g_info[MACRO_MAX_RULES];
static UINT32  g_ninfo;

static void wake(void) { pthread_cond_signal(&g_cv); }

/* ================================================================================================ */
/* Keys                                                                                             */
/* ================================================================================================ */

typedef struct { const char *name; UINT16 key; } kname_t;
static const kname_t knames[] = {
    { "esc", 0x01 }, { "escape", 0x01 }, { "backspace", 0x0E }, { "bksp", 0x0E }, { "tab", 0x0F },
    { "enter", 0x1C }, { "return", 0x1C }, { "space", 0x39 }, { "capslock", 0x3A }, { "numlock", 0x45 },
    { "scrolllock", 0x46 },
    { "ctrl", 0x1D }, { "lctrl", 0x1D }, { "rctrl", KBD_KEY_E0(0x1D) },
    { "alt", 0x38 }, { "lalt", 0x38 }, { "ralt", KBD_KEY_E0(0x38) }, { "altgr", KBD_KEY_E0(0x38) },
    { "hangul", KBD_KEY_HANGUL }, { "hanja", KBD_KEY_HANJA },
    { "shift", 0x2A }, { "lshift", 0x2A }, { "rshift", 0x36 },
    { "win", KBD_KEY_E0(0x5B) }, { "lwin", KBD_KEY_E0(0x5B) }, { "rwin", KBD_KEY_E0(0x5C) }, { "menu", KBD_KEY_E0(0x5D) },
    { "f1", 0x3B }, { "f2", 0x3C }, { "f3", 0x3D }, { "f4", 0x3E }, { "f5", 0x3F }, { "f6", 0x40 },
    { "f7", 0x41 }, { "f8", 0x42 }, { "f9", 0x43 }, { "f10", 0x44 }, { "f11", 0x57 }, { "f12", 0x58 },
    { "ins", KBD_KEY_E0(0x52) }, { "insert", KBD_KEY_E0(0x52) }, { "del", KBD_KEY_E0(0x53) },
    { "delete", KBD_KEY_E0(0x53) }, { "home", KBD_KEY_E0(0x47) }, { "end", KBD_KEY_E0(0x4F) },
    { "pgup", KBD_KEY_E0(0x49) }, { "pageup", KBD_KEY_E0(0x49) }, { "pgdn", KBD_KEY_E0(0x51) },
    { "pagedown", KBD_KEY_E0(0x51) }, { "up", KBD_KEY_E0(0x48) }, { "down", KBD_KEY_E0(0x50) },
    { "left", KBD_KEY_E0(0x4B) }, { "right", KBD_KEY_E0(0x4D) }, { "pause", KBD_KEY_PAUSE },
    { "kp0", 0x52 }, { "kp1", 0x4F }, { "kp2", 0x50 }, { "kp3", 0x51 }, { "kp4", 0x4B }, { "kp5", 0x4C },
    { "kp6", 0x4D }, { "kp7", 0x47 }, { "kp8", 0x48 }, { "kp9", 0x49 }, { "kp.", 0x53 }, { "kp+", 0x4E },
    { "kp-", 0x4A }, { "kp*", 0x37 }, { "kp/", KBD_KEY_E0(0x35) }, { "kpenter", KBD_KEY_E0(0x1C) },
    { "minus", 0x0C }, { "equal", 0x0D }, { "comma", 0x33 }, { "period", 0x34 }, { "slash", 0x35 },
    { "backslash", 0x2B }, { "semicolon", 0x27 }, { "quote", 0x28 }, { "backquote", 0x29 },
    { "lbracket", 0x1A }, { "rbracket", 0x1B },
};

/* US layout: the key for an ASCII character and whether Shift goes with it.  0 = none. */
static UINT16 char_key(unsigned char c, BOOLEAN *shift)
{
    static const char row_q[] = "qwertyuiop", row_a[] = "asdfghjkl", row_z[] = "zxcvbnm";
    static const char unsh[]  = "1234567890-=[];'`\\,./";
    static const char sh[]    = "!@#$%^&*()_+{}:\"~|<>?";
    static const UINT8 punk[] = { 0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x1A,0x1B,0x27,0x28,
                                  0x29,0x2B,0x33,0x34,0x35 };
    *shift = FALSE;
    if (c >= 'A' && c <= 'Z') { *shift = TRUE; c = (unsigned char)(c + 32); }
    const char *p;
    if (c && (p = strchr(row_q, c))) return (UINT16)(0x10 + (p - row_q));
    if (c && (p = strchr(row_a, c))) return (UINT16)(0x1E + (p - row_a));
    if (c && (p = strchr(row_z, c))) return (UINT16)(0x2C + (p - row_z));
    if (c && (p = strchr(unsh, c)))  return punk[p - unsh];
    if (c && (p = strchr(sh, c)))    { *shift = TRUE; return punk[p - sh]; }
    if (c == ' ')  return 0x39;
    if (c == '\n' || c == '\r') return 0x1C;
    if (c == '\t') return 0x0F;
    if (c == '\b') return 0x0E;
    return 0;
}

static UINT16 key_by_name(const char *s)
{
    for (size_t i = 0; i < sizeof knames / sizeof knames[0]; i++)
        if (!strcasecmp(knames[i].name, s)) return knames[i].key;
    if (s[0] && !s[1]) { BOOLEAN sh; UINT16 k = char_key((unsigned char)(s[0] >= 'A' && s[0] <= 'Z' ? s[0] + 32 : s[0]), &sh); return k; }
    return 0;
}

/* What the macros type: a run per press() · type_text() · key_down() · mouse_path() …, each with its own guest-time gaps
 * (§11.28).  Runs of different rules go on side by side — a rhythm game's two notes at once are two keys at once — except
 * where the guest would read something nobody asked for, and then the later one waits for the earlier:
 *   alone — a chord with a modifier, a text: no other keys meanwhile (one rule's Ctrl+C and another's S is not Ctrl+S)
 *   the same key — it has to come up before it goes down again
 *   mouse — one path at a time; keys do not mind it
 * A rule started over (mode = "restart") cuts its run short: what is down comes up now, and after KEY_CUT_US the new one
 * goes — a note that comes while the last is still held.  A run outlives its task otherwise (an error): it ends as written. */
typedef struct { UINT16 key; UINT8 down; UINT32 after_us; INT16 dx, dy; INT8 dz; } kev_t;
#define KQ_MOUSE 0xFFFFu                         /* a mouse report (mouse_path · mouse_wheel) in the same timed queue */
typedef struct krun {
    struct krun *next;                           /* oldest first */
    UINT32  id;
    kev_t  *ev;
    size_t  n, head, cap;
    UINT64  due;
    BOOLEAN on, alone, mouse;                    /* on: it has begun */
    UINT8   keys[512 / 8];                       /* the ones it touches */
} krun_t;
static krun_t *g_runs;
static krun_t *g_new;                            /* being filled — a Lua error half way leaves it for run_new to drop */
static UINT32  g_run_id;
static UINT8   g_held[512 / 8];         /* keys the macro holds down (released when it stops) */
static UINT8   g_mbuttons;              /* mouse buttons the macro holds */

static UINT16 key_index(UINT16 k) { return k == KBD_KEY_PAUSE ? 0 : (UINT16)((KBD_KEY_IS_E0(k) ? 256 : 0) + KBD_KEY_CODE(k)); }

static void run_free(krun_t *r) { if (r) { free(r->ev); free(r); } }

static void run_new(BOOLEAN alone)
{
    run_free(g_new);
    g_new = calloc(1, sizeof *g_new);
    if (g_new) g_new->alone = alone;
}

static void kq_push(UINT16 key, BOOLEAN down, UINT32 after_us)
{
    krun_t *r = g_new;
    if (!r) return;
    if (r->n == r->cap) {
        size_t nc = r->cap ? r->cap * 2 : 16;
        kev_t *n = realloc(r->ev, nc * sizeof *n);
        if (!n) return;
        r->ev = n; r->cap = nc;
    }
    r->ev[r->n++] = (kev_t){ key, (UINT8)down, after_us, 0, 0, 0 };
    if (key == KQ_MOUSE) r->mouse = TRUE;
    else { const UINT16 i = key_index(key); r->keys[i / 8] |= (UINT8)(1u << (i % 8)); }
}

static void kq_push_mouse(INT16 dx, INT16 dy, INT8 dz, UINT32 after_us)
{
    kq_push(KQ_MOUSE, FALSE, after_us);
    if (g_new && g_new->n && g_new->ev[g_new->n - 1].key == KQ_MOUSE) {
        kev_t *e = &g_new->ev[g_new->n - 1];
        e->dx = dx; e->dy = dy; e->dz = dz;
    }
}

/* the filled run joins the others; its id (0 = nothing in it) */
static UINT32 run_go(void)
{
    krun_t *r = g_new; g_new = NULL;
    if (!r || !r->n) { run_free(r); return 0; }
    if (!++g_run_id) ++g_run_id;
    r->id = g_run_id;
    krun_t **p = &g_runs;
    while (*p) p = &(*p)->next;
    *p = r;
    return r->id;
}

static BOOLEAN run_alive(UINT32 id)
{
    for (const krun_t *r = g_runs; r; r = r->next) if (r->id == id) return TRUE;
    return FALSE;
}

/* cut a run short (§11.29): only what lifts the keys it holds is left */
static void run_cut(UINT32 id)
{
    krun_t **p = &g_runs;
    while (*p && (*p)->id != id) p = &(*p)->next;
    krun_t *r = *p;
    if (!r) return;
    if (!r->on) { *p = r->next; run_free(r); return; }                 /* it has not begun */
    if (r->head == r->n) {                                             /* all out — only its last gap is on */
        const UINT32 gap = r->ev[r->n - 1].after_us;
        if (!r->mouse && gap > KEY_CUT_US) r->due -= (UINT64)(gap - KEY_CUT_US) * tsc_per_us;
        return;
    }
    UINT8 held[512 / 8] = { 0 };
    for (size_t i = 0; i < r->head; i++) {
        if (r->ev[i].key == KQ_MOUSE) continue;
        const UINT16 k = key_index(r->ev[i].key);
        if (r->ev[i].down) held[k / 8] |= (UINT8)(1u << (k % 8)); else held[k / 8] &= (UINT8)~(1u << (k % 8));
    }
    size_t n = r->head;
    for (size_t i = r->head; i < r->n; i++) {
        const kev_t e = r->ev[i];
        if (e.key == KQ_MOUSE || e.down) continue;
        const UINT16 k = key_index(e.key);
        if (!(held[k / 8] & (1u << (k % 8)))) continue;
        held[k / 8] &= (UINT8)~(1u << (k % 8));
        r->ev[n] = e; r->ev[n++].after_us = 0;
    }
    if (n > r->head) r->ev[n - 1].after_us = KEY_CUT_US;
    r->n = n;
    r->due = 0;
}

/* may b not go on beside the older a? */
static BOOLEAN run_clash(const krun_t *a, const krun_t *b)
{
    if (a->mouse || b->mouse) return a->mouse && b->mouse;
    if (a->alone || b->alone) return TRUE;
    for (size_t i = 0; i < sizeof a->keys; i++) if (a->keys[i] & b->keys[i]) return TRUE;
    return FALSE;
}

/* The recorder's names (macro_rec.c): a key's name as press() reads it · the character it types. */
const char *macro_key_name(UINT16 key)
{
    for (size_t i = 0; i < sizeof knames / sizeof knames[0]; i++) if (knames[i].key == key) return knames[i].name;
    return NULL;
}

int macro_key_char(UINT16 key, BOOLEAN shift)
{
    for (int c = 1; c < 127; c++) {
        if (c == '\r') continue;
        BOOLEAN sh; const UINT16 k = char_key((unsigned char)c, &sh);
        if (k == key && (sh == shift || c == '\n' || c == '\t' || c == '\b' || c == ' ')) return c;
    }
    return 0;
}

static void key_out(UINT16 key, BOOLEAN down)
{
    UINT16 i = key_index(key);
    if (down) g_held[i / 8] |= (UINT8)(1u << (i % 8)); else g_held[i / 8] &= (UINT8)~(1u << (i % 8));
    kbd_dev_inject(key, down);
}

static void release_all_input(void)
{
    while (g_runs) { krun_t *r = g_runs; g_runs = r->next; run_free(r); }
    for (UINT16 i = 1; i < 512; i++)
        if (g_held[i / 8] & (1u << (i % 8))) key_out(i >= 256 ? KBD_KEY_E0(i - 256) : i, FALSE);
    if (g_mbuttons) { g_mbuttons = 0; mouse_dev_report(0, 0, 0, 0); }
}

/* ================================================================================================ */
/* Text screen                                                                                      */
/* ================================================================================================ */

static UINT8   g_scr[SCR_CAP];
static UINT32  g_scr_cols, g_scr_rows;
static BOOLEAN g_scr_ok;
static UINT64  g_scan_due;

static void scr_read(void) { g_scr_ok = vga_text_read(g_scr, NULL, SCR_CAP, &g_scr_cols, &g_scr_rows); }

static int lc(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static BOOLEAN text_find(const char *pat, int row, int col, BOOLEAN nocase)
{
    if (!g_scr_ok || !pat[0]) return FALSE;
    const UINT32 pl = (UINT32)strlen(pat);
    if (pl > g_scr_cols) return FALSE;
    UINT32 r0 = 0, r1 = g_scr_rows;
    if (row > 0) { if ((UINT32)row > g_scr_rows) return FALSE; r0 = (UINT32)row - 1; r1 = r0 + 1; }
    for (UINT32 r = r0; r < r1; r++) {
        const UINT8 *line = g_scr + r * g_scr_cols;
        UINT32 c0 = 0, c1 = g_scr_cols - pl + 1;
        if (col > 0) { if ((UINT32)col > c1) continue; c0 = (UINT32)col - 1; c1 = c0 + 1; }
        for (UINT32 c = c0; c < c1; c++) {
            UINT32 k = 0;
            if (nocase) while (k < pl && lc(line[c + k]) == lc((unsigned char)pat[k])) k++;
            else        while (k < pl && line[c + k] == (unsigned char)pat[k]) k++;
            if (k == pl) return TRUE;
        }
    }
    return FALSE;
}

/* ================================================================================================ */
/* Screen conditions (§mac-needle) — compared with each new published guest frame while one is watched      */
/* ================================================================================================ */

/* An image (§5.1) is a Lua full userdata: image("NAME") reads MACRO/SCREEN/NAME.REF (one value per name — kept in
 * _IMAGES, and read again in place when Pick Image saves) · image{…} is the pixels written in the script. */
typedef struct mimg {
    mscr_t  m;
    BOOLEAN file;
    char    err[200];                     /* the file could not be read ("" = it was): it never matches meanwhile */
} mimg_t;
#define IMG_MT    "osa.image"
#define MAX_FIMGS 64
static mimg_t *g_fimg[MAX_FIMGS];         /* the file ones (anchored in _IMAGES till the state closes) */
static int     g_nfimg;
static UINT32  g_frame_seq;               /* the frame last looked at (0 = look again) */

static void conds_free(void) { g_nfimg = 0; g_frame_seq = 0; }

static void rules_clear_cond_error(const char *name);
static void rules_set_cond_error(const mimg_t *im);

/* Pick Image saved (or a file went away): the file images read again in place — what holds them keeps them. */
static void conds_reread(void)
{
    for (int i = 0; i < g_nfimg; i++) {
        mimg_t *im = g_fimg[i];
        mscr_t m; char why[200];
        if (!mscr_load(im->m.name, &m, why, sizeof why)) {
            if (!im->err[0]) {
                char name[MSCR_NAME_LEN]; memcpy(name, im->m.name, sizeof name);
                mscr_free(&im->m); memset(&im->m, 0, sizeof im->m); memcpy(im->m.name, name, sizeof name);
                snprintf(im->err, sizeof im->err, "image %s: %s", name, why);
                mlog(NULL, "%s", im->err);
                rules_set_cond_error(im);
            }
            continue;
        }
        mscr_free(&im->m);
        im->m = m;
        if (im->err[0]) { im->err[0] = 0; mlog(NULL, "image %s is there now", m.name); rules_clear_cond_error(m.name); }
    }
    g_frame_seq = 0;
}

static int img_gc(lua_State *s) { mimg_t *im = luaL_checkudata(s, 1, IMG_MT); mscr_free(&im->m); return 0; }
static int img_tostring(lua_State *s)
{
    const mimg_t *im = luaL_checkudata(s, 1, IMG_MT);
    if (im->file) lua_pushfstring(s, "image(\"%s\")", im->m.name);
    else lua_pushfstring(s, "image{%d area%s}", (int)im->m.narea, im->m.narea == 1 ? "" : "s");
    return 1;
}

static mimg_t *img_new(lua_State *s)
{
    mimg_t *im = lua_newuserdatauv(s, sizeof *im, 0);
    memset(im, 0, sizeof *im);
    if (luaL_newmetatable(s, IMG_MT)) {
        lua_pushcfunction(s, img_gc); lua_setfield(s, -2, "__gc");
        lua_pushcfunction(s, img_tostring); lua_setfield(s, -2, "__tostring");
    }
    lua_setmetatable(s, -2);
    return im;
}

static int field_int(lua_State *s, int t, const char *k, int lo, int hi, const char *what)
{
    lua_getfield(s, t, k);
    if (!lua_isinteger(s, -1)) luaL_error(s, "image{}: %s needs %s = a whole number", what, k);
    const lua_Integer v = lua_tointeger(s, -1);
    lua_pop(s, 1);
    if (v < lo || v > hi) luaL_error(s, "image{}: %s %s = %d is out of %d..%d", what, k, (int)v, lo, hi);
    return (int)v;
}

/* one area of image{…}: x, y, w, h and its pixels — "rrggbb rrggbb …", w × h of them */
static void inline_area(lua_State *s, int t, mimg_t *im, UINT32 *cap)
{
    if (im->m.narea >= MSCR_MAX_AREAS) luaL_error(s, "image{}: %d areas at most", MSCR_MAX_AREAS);
    char what[16]; snprintf(what, sizeof what, "area %d", (int)im->m.narea + 1);
    mscr_area_t a;
    a.x = (UINT16)field_int(s, t, "x", 0, 4095, what); a.y = (UINT16)field_int(s, t, "y", 0, 4095, what);
    a.w = (UINT16)field_int(s, t, "w", 1, 4096, what); a.h = (UINT16)field_int(s, t, "h", 1, 4096, what);
    const UINT32 n = (UINT32)a.w * a.h;
    if (im->m.npx + n > 1u << 20) luaL_error(s, "image{}: more than a million pixels - keep it in a file (Pick Image)");
    if (im->m.npx + n > *cap) {                       /* the userdata owns the pixels all along: its __gc frees them */
        UINT32 nc = *cap ? *cap : 64;
        while (nc < im->m.npx + n) nc *= 2;
        UINT32 *g = realloc(im->m.px, (size_t)nc * 4);
        if (!g) luaL_error(s, "image{}: out of memory");
        im->m.px = g; *cap = nc;
    }
    lua_rawgeti(s, t, 1);
    const char *p = lua_tostring(s, -1);
    if (!p) luaL_error(s, "image{}: %s needs its pixels, \"rrggbb rrggbb ...\"", what);
    UINT32 got = 0;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',') p++;
        if (!*p) break;
        UINT32 v = 0; int k = 0;
        for (; k < 6; k++) {
            const char c = p[k];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) break;
            v = v << 4 | (UINT32)d;
        }
        if (k != 6 || (p[6] && p[6] != ' ' && p[6] != '\t' && p[6] != '\n' && p[6] != '\r' && p[6] != ','))
            luaL_error(s, "image{}: %s - a pixel is rrggbb (six hex digits)", what);
        if (got >= n) luaL_error(s, "image{}: %s is %dx%d = %d pixels, and more are written", what, (int)a.w, (int)a.h, (int)n);
        im->m.px[im->m.npx + got++] = v;
        p += 6;
    }
    lua_pop(s, 1);
    if (got != n) luaL_error(s, "image{}: %s is %dx%d = %d pixels, and %d are written", what, (int)a.w, (int)a.h, (int)n, (int)got);
    im->m.area[im->m.narea++] = a;
    im->m.npx += n;
}

/* image("NAME") → the image in MACRO/SCREEN/NAME.REF (one that is not there yet is still a value: it never matches,
 * and the rule that watches it shows why) · image{ x =, y =, w =, h =, "pixels" } · image{ frame = {w, h}, {…}, {…} } */
static int f_image(lua_State *s)
{
    if (lua_type(s, 1) == LUA_TSTRING) {
        char n[MSCR_NAME_LEN];
        if (!mscr_name_norm(lua_tostring(s, 1), n)) luaL_error(s, "image(\"%s\"): a name is 1 to 16 of A-Z 0-9 _ -", lua_tostring(s, 1));
        lua_getfield(s, LUA_REGISTRYINDEX, "_IMAGES");
        if (lua_isnil(s, -1)) { lua_pop(s, 1); lua_newtable(s); lua_pushvalue(s, -1); lua_setfield(s, LUA_REGISTRYINDEX, "_IMAGES"); }
        lua_getfield(s, -1, n);
        if (!lua_isnil(s, -1)) return 1;
        lua_pop(s, 1);
        if (g_nfimg >= MAX_FIMGS) luaL_error(s, "more than %d image files in use", MAX_FIMGS);
        mimg_t *im = img_new(s);
        im->file = TRUE;
        char why[200];
        if (!mscr_load(n, &im->m, why, sizeof why)) {
            memset(&im->m, 0, sizeof im->m);
            snprintf(im->err, sizeof im->err, "image %s: %s", n, why);
        }
        memcpy(im->m.name, n, sizeof n);
        lua_pushvalue(s, -1); lua_setfield(s, -3, n);
        g_fimg[g_nfimg++] = im;
        g_frame_seq = 0;
        return 1;
    }
    luaL_checktype(s, 1, LUA_TTABLE);
    mimg_t *im = img_new(s);
    UINT32 cap = 0;
    lua_getfield(s, 1, "frame");
    if (lua_istable(s, -1)) {
        lua_rawgeti(s, -1, 1); lua_rawgeti(s, -2, 2);
        const lua_Integer fw = lua_tointeger(s, -2), fh = lua_tointeger(s, -1);
        lua_pop(s, 2);
        if (fw < 1 || fw > 4096 || fh < 1 || fh > 4096) luaL_error(s, "image{}: frame = {width, height}");
        im->m.fw = (UINT32)fw; im->m.fh = (UINT32)fh;
    }
    lua_pop(s, 1);
    lua_getfield(s, 1, "x");
    const BOOLEAN one = !lua_isnil(s, -1);
    lua_pop(s, 1);
    if (one) inline_area(s, 1, im, &cap);
    else for (int k = 1; ; k++) {
        lua_rawgeti(s, 1, k);
        if (lua_isnil(s, -1)) { lua_pop(s, 1); break; }
        if (!lua_istable(s, -1)) luaL_error(s, "image{}: an area is { x =, y =, w =, h =, \"pixels\" }");
        inline_area(s, lua_gettop(s), im, &cap);
        lua_pop(s, 1);
    }
    if (!im->m.narea) luaL_error(s, "image{}: no area - { x =, y =, w =, h =, \"rrggbb ...\" }");
    for (UINT32 i = 0; i < im->m.narea && im->m.fw; i++)
        if ((UINT32)im->m.area[i].x + im->m.area[i].w > im->m.fw || (UINT32)im->m.area[i].y + im->m.area[i].h > im->m.fh)
            luaL_error(s, "image{}: area %d is outside its frame %dx%d", (int)i + 1, (int)im->m.fw, (int)im->m.fh);
    return 1;
}

static mimg_t *img_arg(lua_State *s, int i, const char *fn)
{
    mimg_t *im = luaL_testudata(s, i, IMG_MT);
    if (!im) luaL_error(s, "%s: argument %d must be an image - image(\"NAME\") or image{...}", fn, i);
    return im;
}

/* { tolerance = %, anywhere = true } (§11.21) */
static void opt_arg(lua_State *s, int i, mscr_opt_t *o, const char *fn, BOOLEAN anywhere_default)
{
    memset(o, 0, sizeof *o);
    o->anywhere = anywhere_default;
    if (lua_isnoneornil(s, i)) return;
    if (!lua_istable(s, i)) luaL_error(s, "%s: the options are a table { anywhere = true, tolerance = % }", fn);
    lua_getfield(s, i, "tolerance");
    if (!lua_isnil(s, -1)) {
        const lua_Number t = lua_tonumber(s, -1);
        /* at most 5 %: a look must compare more than that many pixels before a place is told apart, so a big one
         * slows every look (720×400, 768 px, anywhere: 0 % 2.6 ms · 5 % 58 · 20 % 165 — §11.21) */
        if (!lua_isnumber(s, -1) || t < 0 || t > MSCR_TOL_MAX) luaL_error(s, "%s: tolerance is 0 to %d (%%)", fn, MSCR_TOL_MAX);
        o->tol = (UINT8)t;
    }
    lua_pop(s, 1);
    lua_getfield(s, i, "anywhere");
    if (!lua_isnil(s, -1)) o->anywhere = lua_toboolean(s, -1);
    lua_pop(s, 1);
    lua_getfield(s, i, "search"); lua_getfield(s, i, "at");
    if (!lua_isnil(s, -1) || !lua_isnil(s, -2))
        luaL_error(s, "%s: search and at are gone - { anywhere = true } looks everywhere (where it was found last first)", fn);
    lua_pop(s, 2);
}

/* Run `fn` over the published guest frame — whole: the publisher never draws into the published slot, so a look that
 * ends with the same seq it began with saw one frame.  FALSE = no frame (or it kept changing). */
typedef void (*frame_fn_t)(const UINT32 *px, UINT32 stride, UINT32 w, UINT32 h, void *ctx);
static BOOLEAN frame_look(frame_fn_t fn, void *ctx, UINT32 *seq_out)
{
    for (int tries = 0; tries < 2; tries++) {
        UINT32 s0 = 0, s1 = 0;
        surface_t f = guest_present_peek(&s0);
        if (!f.pixels || !f.used.w || !f.used.h) return FALSE;
        fn(f.pixels + (size_t)f.used.y * f.stride + f.used.x, f.stride, f.used.w, f.used.h, ctx);
        (void)guest_present_peek(&s1);
        if (s1 == s0) { if (seq_out) *seq_out = s0; return TRUE; }
    }
    /* a long look (find over a big range) outlasts a frame: a copy, taken whole, and the look on it (12-28) */
    static UINT32 *cp; static size_t cap;
    for (int tries = 0; tries < 4; tries++) {
        UINT32 s0 = 0, s1 = 0;
        surface_t f = guest_present_peek(&s0);
        if (!f.pixels || !f.used.w || !f.used.h) return FALSE;
        const size_t need = (size_t)f.used.w * f.used.h;
        if (need > cap) { UINT32 *n = realloc(cp, need * 4); if (!n) return FALSE; cp = n; cap = need; }
        for (UINT32 y = 0; y < f.used.h; y++)
            memcpy(cp + (size_t)y * f.used.w, f.pixels + (size_t)(f.used.y + y) * f.stride + f.used.x, (size_t)f.used.w * 4);
        (void)guest_present_peek(&s1);
        if (s1 != s0) continue;
        fn(cp, f.used.w, f.used.w, f.used.h, ctx);
        if (seq_out) *seq_out = s0;
        return TRUE;
    }
    return FALSE;
}

typedef struct { int x, y; UINT32 v; BOOLEAN ok; } pix_t;
static void look_pixel(const UINT32 *px, UINT32 stride, UINT32 w, UINT32 h, void *ctx)
{
    pix_t *p = ctx;
    p->ok = p->x >= 0 && p->y >= 0 && (UINT32)p->x < w && (UINT32)p->y < h;
    if (p->ok) p->v = px[(size_t)p->y * stride + (UINT32)p->x];
}

typedef struct { const mimg_t *im; const mscr_opt_t *o; BOOLEAN r; UINT32 x, y; } one_t;
static void look_one(const UINT32 *px, UINT32 stride, UINT32 w, UINT32 h, void *ctx)
{
    one_t *o = ctx;
    o->r = mscr_match(&o->im->m, o->o, px, stride, w, h, &o->x, &o->y);
}

/* every image a trigger or a wait watches, in one frame */
static void look_images(const UINT32 *px, UINT32 stride, UINT32 w, UINT32 h, void *ctx)
{
    (void)ctx;
    for (int r = 0; r < nrules; r++)
        for (int k = 0; k < rules[r].ntrig; k++) {
            trig_t *t = &rules[r].trig[k];
            if (t->kind != T_SCREEN || !rules[r].on || t->img->err[0]) continue;
            UINT32 x = t->fx, y = t->fy;
            t->now = mscr_match(&t->img->m, &t->opt, px, stride, w, h, &x, &y);
            if (t->now) { t->fx = x; t->fy = y; }
        }
    for (int i = 0; i < MAX_TASKS; i++) {
        task_t *t = &tasks[i];
        if (t->used && t->wait == W_SCREEN) t->wnow = mscr_match(&t->wimg->m, &t->wopt, px, stride, w, h, &t->wx, &t->wy);
    }
}

/* ================================================================================================ */
/* Sound — a tone or one WAV at a time, mixed into the host output (registered at the first use)    */
/* ================================================================================================ */

static pthread_mutex_t g_snd_mtx = PTHREAD_MUTEX_INITIALIZER;
static int     g_snd_src = -1;
static UINT32  g_tone_hz, g_tone_left, g_tone_pos;
static INT16  *g_clip;                  /* stereo frames at g_clip_rate */
static UINT32  g_clip_n, g_clip_rate;
static UINT64  g_clip_pos;              /* 32.32 frames */

static void snd_render(void *ctx, INT16 *buf, UINT32 frames)
{
    (void)ctx;
    memset(buf, 0, (size_t)frames * 4);
    pthread_mutex_lock(&g_snd_mtx);
    for (UINT32 i = 0; i < frames; i++) {
        INT32 l = 0, r = 0;
        if (g_tone_left) {
            g_tone_left--;
            const INT32 v = ((UINT64)g_tone_pos * g_tone_hz * 2 / AUDIO_RATE) & 1 ? 6000 : -6000;
            g_tone_pos++;
            l += v; r += v;
        }
        if (g_clip) {
            const UINT32 f = (UINT32)(g_clip_pos >> 32);
            if (f >= g_clip_n) { free(g_clip); g_clip = NULL; }
            else {
                l += g_clip[f * 2]; r += g_clip[f * 2 + 1];
                g_clip_pos += ((UINT64)g_clip_rate << 32) / AUDIO_RATE;
            }
        }
        buf[i * 2]     = (INT16)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
        buf[i * 2 + 1] = (INT16)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
    pthread_mutex_unlock(&g_snd_mtx);
}

static BOOLEAN snd_ready(void)
{
    if (g_snd_src < 0) g_snd_src = audio_register_source(snd_render, NULL, AUDIO_GAIN_UNITY);
    return g_snd_src >= 0;
}

static UINT32 rd16(const UINT8 *p) { return (UINT32)p[0] | ((UINT32)p[1] << 8); }
static UINT32 rd32(const UINT8 *p) { return rd16(p) | (rd16(p + 2) << 16); }

/* A PCM WAV (8 / 16-bit · mono / stereo · any rate) → stereo 16-bit.  NULL + why on failure. */
static INT16 *wav_decode(const UINT8 *b, size_t n, UINT32 *frames, UINT32 *rate, const char **why)
{
    if (n < 12 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) { *why = "not a WAV file"; return NULL; }
    UINT32 ch = 0, bits = 0, fmt = 0; const UINT8 *data = NULL; UINT32 dlen = 0;
    for (size_t o = 12; o + 8 <= n; ) {
        UINT32 len = rd32(b + o + 4);
        if (!memcmp(b + o, "fmt ", 4) && len >= 16 && o + 8 + 16 <= n) {
            fmt = rd16(b + o + 8); ch = rd16(b + o + 10); *rate = rd32(b + o + 12); bits = rd16(b + o + 22);
        } else if (!memcmp(b + o, "data", 4)) {
            data = b + o + 8; dlen = (UINT32)((o + 8 + len <= n) ? len : n - o - 8);
        }
        o += 8 + (size_t)len + (len & 1);
    }
    if (fmt != 1 || (ch != 1 && ch != 2) || (bits != 8 && bits != 16) || !data || !*rate || *rate > 192000) {
        *why = "only PCM WAV (8 or 16-bit, mono or stereo) plays"; return NULL;
    }
    const UINT32 fsz = ch * bits / 8, nf = dlen / fsz;
    INT16 *out = malloc((size_t)nf * 4 + 4);
    if (!out) { *why = "out of memory"; return NULL; }
    for (UINT32 i = 0; i < nf; i++)
        for (UINT32 c = 0; c < 2; c++) {
            const UINT8 *s = data + (size_t)i * fsz + (ch == 2 ? c : 0) * (bits / 8);
            out[i * 2 + c] = bits == 16 ? (INT16)rd16(s) : (INT16)(((INT32)s[0] - 128) << 8);
        }
    *frames = nf;
    return out;
}

/* ================================================================================================ */
/* Lua helpers                                                                                      */
/* ================================================================================================ */

static void *l_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    (void)ud;
    if (!ptr) osize = 0;
    if (nsize == 0) { free(ptr); g_lua_mem -= osize; return NULL; }
    if (g_lua_mem - osize + nsize > LUA_MEM_CAP) return NULL;
    void *p = realloc(ptr, nsize);
    if (p) g_lua_mem = g_lua_mem - osize + nsize;
    return p;
}

static void budget_hook(lua_State *s, lua_Debug *ar)
{
    (void)ar;
    if (++g_budget > BUDGET_STEPS)
        luaL_error(s, "ran %d million instructions without waiting (a loop needs sleep or a wait)",
                   BUDGET_STEP * BUDGET_STEPS / 1000000);
}

static const char *who(void) { return g_cur ? rules[g_cur->rule].name : g_cur_file ? g_cur_file : "macro"; }

static task_t *need_task(lua_State *s, const char *fn)
{
    if (!g_cur) luaL_error(s, "%s() only works inside a rule's run function", fn);
    return g_cur;
}

static int find_rule(const char *name)
{
    for (int i = 0; i < nrules; i++) if (!strcmp(rules[i].name, name)) return i;
    return -1;
}

static void cut(char *dst, size_t cap, const char *s)
{
    size_t n = 0;
    if (s) while (s[n] && n + 1 < cap) { dst[n] = s[n]; n++; }
    dst[n] = 0;
}

/* ================================================================================================ */
/* The Lua API (DESIGN-MACRO §6)                                                                    */
/* ================================================================================================ */

static int f_log(lua_State *s)
{
    const int n = lua_gettop(s);                      /* before buffinit — it pushes a placeholder */
    luaL_Buffer b; luaL_buffinit(s, &b);
    for (int i = 1; i <= n; i++) {
        if (i > 1) luaL_addchar(&b, ' ');
        luaL_tolstring(s, i, NULL);
        luaL_addvalue(&b);
    }
    luaL_pushresult(&b);
    mlogk(MACRO_LOG_MSG, who(), "%s", lua_tostring(s, -1));
    return 0;
}

static int f_toast(lua_State *s) { ui_toast_show(luaL_checkstring(s, 1)); return 0; }
static int f_screenshot(lua_State *s) { (void)s; ui_request_screenshot_capture(); return 0; }
static int f_guest_time(lua_State *s) { lua_pushnumber(s, ticks_to_sec(guest_now() - g_g0)); return 1; }

static int f_beep(lua_State *s)
{
    const lua_Integer hz = luaL_optinteger(s, 1, 880), ms = luaL_optinteger(s, 2, 150);
    if (!snd_ready()) return 0;
    pthread_mutex_lock(&g_snd_mtx);
    g_tone_hz = (UINT32)(hz < 20 ? 20 : hz > 20000 ? 20000 : hz);
    g_tone_left = (UINT32)((ms < 0 ? 0 : ms > 10000 ? 10000 : ms) * AUDIO_RATE / 1000);
    g_tone_pos = 0;
    pthread_mutex_unlock(&g_snd_mtx);
    return 0;
}

static int f_play(lua_State *s)
{
    const char *name = luaL_checkstring(s, 1);
    if (strstr(name, "..") || name[0] == '/') luaL_error(s, "play: give a file in the MACRO folder");
    char path[300]; cat(path, sizeof path, cat(path, sizeof path, 0, MACRO_DIR "/"), name);
    UINT8 *buf = malloc(16u << 20); UINTN got = 0;
    if (!buf) luaL_error(s, "play: out of memory");
    if (EFI_ERROR(meta_read_file(path, buf, 16u << 20, &got))) { free(buf); luaL_error(s, "play: cannot read %s", name); }
    const char *why = NULL; UINT32 nf = 0, rate = 0;
    INT16 *pcm = wav_decode(buf, got, &nf, &rate, &why);
    free(buf);
    if (!pcm) luaL_error(s, "play: %s: %s", name, why);
    if (!snd_ready()) { free(pcm); return 0; }
    pthread_mutex_lock(&g_snd_mtx);
    free(g_clip);
    g_clip = pcm; g_clip_n = nf; g_clip_rate = rate; g_clip_pos = 0;
    pthread_mutex_unlock(&g_snd_mtx);
    return 0;
}

/* a chord "Ctrl+Alt+Del" → its keys, in order (modifiers first as written) */
static int parse_chord(lua_State *s, const char *chord, UINT16 *keys, int cap)
{
    int n = 0; char tok[24]; size_t tn = 0;
    for (const char *p = chord; ; p++) {
        if (*p == '+' && tn == 0 && p[1] == 0) { tok[tn++] = '+'; continue; }   /* a lone "+" key */
        if (*p == '+' || *p == 0) {
            tok[tn] = 0;
            if (tn) {
                UINT16 k = key_by_name(tok);
                if (!k) luaL_error(s, "unknown key '%s' in \"%s\"", tok, chord);
                if (n < cap) keys[n++] = k;
            }
            tn = 0;
            if (!*p) break;
            continue;
        }
        if (tn + 1 < sizeof tok) tok[tn++] = *p;
    }
    if (!n) luaL_error(s, "no key in \"%s\"", chord);
    return n;
}

static int keys_wait(lua_State *s, task_t *t) { t->run = run_go(); t->wait = W_KEYS; t->nargs = 0; return lua_yield(s, 0); }

static BOOLEAN is_modifier(UINT16 k)
{
    const UINT16 c = KBD_KEY_CODE(k);
    return k != KBD_KEY_PAUSE && (c == 0x1D || c == 0x38 || (!KBD_KEY_IS_E0(k) && (c == 0x2A || c == 0x36)) || (KBD_KEY_IS_E0(k) && (c == 0x5B || c == 0x5C)));
}

static int f_press(lua_State *s)
{
    task_t *t = need_task(s, "press");
    const char *chord = luaL_checkstring(s, 1);
    const UINT32 hold = (UINT32)(luaL_optnumber(s, 2, 0.03) * 1e6);
    UINT16 k[8]; int n = parse_chord(s, chord, k, 8);
    BOOLEAN alone = FALSE;                                /* ctrl+c — but a lone Shift is a key like any other (games) */
    for (int i = 0; i < n; i++) if (n > 1 && is_modifier(k[i])) alone = TRUE;
    run_new(alone);
    for (int i = 0; i < n; i++) kq_push(k[i], TRUE, i == n - 1 ? hold : KEY_GAP_US / 3);
    for (int i = n - 1; i >= 0; i--) kq_push(k[i], FALSE, KEY_GAP_US);
    return keys_wait(s, t);
}

static int f_type_text(lua_State *s)
{
    task_t *t = need_task(s, "type_text");
    size_t len; const char *str = luaL_checklstring(s, 1, &len);
    const UINT32 gap = (UINT32)(luaL_optnumber(s, 2, KEY_GAP_US / 1e6) * 1e6);
    run_new(TRUE);
    for (size_t i = 0; i < len; i++) {
        BOOLEAN sh; UINT16 k = char_key((unsigned char)str[i], &sh);
        if (!k) luaL_error(s, "type_text: no key types '%c' (byte %d) — US layout ASCII only", str[i] >= 32 && str[i] < 127 ? str[i] : '?', (unsigned char)str[i]);
        if (sh) kq_push(0x2A, TRUE, gap / 3);
        kq_push(k, TRUE, gap);
        kq_push(k, FALSE, sh ? gap / 3 : gap);
        if (sh) kq_push(0x2A, FALSE, gap);
    }
    return keys_wait(s, t);
}

static int f_key(lua_State *s, BOOLEAN down)
{
    task_t *t = need_task(s, down ? "key_down" : "key_up");
    UINT16 k[8]; int n = parse_chord(s, luaL_checkstring(s, 1), k, 8);
    run_new(FALSE);
    for (int i = 0; i < n; i++) kq_push(k[i], down, KEY_GAP_US / 3);
    return keys_wait(s, t);
}
static int f_key_down(lua_State *s) { return f_key(s, TRUE); }
static int f_key_up(lua_State *s)   { return f_key(s, FALSE); }

static int f_mouse_move(lua_State *s)
{
    lua_Integer dx = luaL_checkinteger(s, 1), dy = luaL_checkinteger(s, 2);
    dx = dx < -2000 ? -2000 : dx > 2000 ? 2000 : dx;
    dy = dy < -2000 ? -2000 : dy > 2000 ? 2000 : dy;
    /* a PS/2 packet carries 255: past it the overflow bits are set, and XP throws such a packet away (12-29) — 200 at a time */
    const lua_Integer big = llabs(dx) > llabs(dy) ? llabs(dx) : llabs(dy), n = (big + 199) / 200;
    if (n > 1) {
        task_t *t = need_task(s, "mouse_move");
        run_new(FALSE);
        for (lua_Integer i = 1; i <= n; i++)
            kq_push_mouse((INT16)(dx * i / n - dx * (i - 1) / n), (INT16)(dy * i / n - dy * (i - 1) / n), 0, 12000);
        return keys_wait(s, t);
    }
    mouse_dev_report((INT16)dx, (INT16)dy, 0, g_mbuttons);
    return 0;
}

static BOOLEAN gmem_ok(UINT32 a, UINT32 n);
static void    scr_read(void);
static BOOLEAN g_scr_ok;
/* §mac-ptr2 — a guest that draws the pointer itself (XP with the pointer's shadow on · a 16-colour driver) keeps the place in its own
 * memory (DESIGN-MACRO §11.26).  Where: pushed against the bottom right corner it is exactly w-1, h-1 and against the top left 0, 0 — what holds both,
 * back and forth, follows the pointer (the prelude's _find_pointer moves it; here the guest's RAM is looked through).  Two 32-bit
 * numbers (NT · Win32) or two 16-bit ones (Win16 · DOS drivers).  The places are good until the guest stops using them: mouse_to
 * notices (the pointer does not follow) and looks again. */
typedef struct { UINT32 a; UINT8 w; INT16 x, y; } pcand_t;      /* x, y: what it held last time (_ptr_pick) */
#define PCAND_MAX (1u << 18)
static pcand_t *g_pc;
static UINT32   g_pcn;
static pcand_t  g_ptr_at[32];                         /* the places that kept following · they vote (one may be a stack, used again) */
static UINT32   g_ptr_n;                              /* 0: not known */

static BOOLEAN pc_read(const pcand_t *c, INT32 *x, INT32 *y)
{
    if (!gmem_ok(c->a, c->w * 2u)) return FALSE;
    if (c->w == 4) { const UINT64 v = mem_read64(c->a); *x = (INT32)(UINT32)v; *y = (INT32)(v >> 32); }
    else           { const UINT32 v = mem_read32(c->a); *x = (INT16)v; *y = (INT16)(v >> 16); }
    return TRUE;
}

/* _ptr_scan(x, y, first) → how many places hold x, y: first = in all of the RAM · else of those found before */
static int f_ptr_scan(lua_State *s)
{
    const UINT32 x = (UINT32)luaL_checkinteger(s, 1), y = (UINT32)luaL_checkinteger(s, 2);
    if (lua_toboolean(s, 3)) {
        g_ptr_n = 0; g_pcn = 0;
        if (!g_pc && !(g_pc = malloc(PCAND_MAX * sizeof *g_pc))) { lua_pushinteger(s, 0); return 1; }
        const UINT64 v8 = (UINT64)y << 32 | x; const UINT32 v4 = (y & 0xFFFF) << 16 | (x & 0xFFFF);
        for (UINT32 a = 0; (UINT64)a + 4096 <= g_guest_ram_size && g_pcn + 4096 < PCAND_MAX; a += 4096) {
            if ((a >= 0xA0000 && a < 0xC0000) || !gpa_in_ram(a, 4096)) continue;
            UINT32 b[1024]; mem_read_block(a, (UINT8 *)b, sizeof b);
            for (UINT32 i = 0; i < 1024; i++) {
                if (b[i] == x && i < 1023 && b[i + 1] == (UINT32)(v8 >> 32)) g_pc[g_pcn++] = (pcand_t){ a + i * 4, 4, 0, 0 };
                if (b[i] == v4) g_pc[g_pcn++] = (pcand_t){ a + i * 4, 2, 0, 0 };
                else if (i < 1023 && (b[i] >> 16 | b[i + 1] << 16) == v4) g_pc[g_pcn++] = (pcand_t){ a + i * 4 + 2, 2, 0, 0 };
            }
        }
    } else {
        UINT32 n = 0;
        for (UINT32 i = 0; i < g_pcn; i++) { INT32 px, py; if (pc_read(&g_pc[i], &px, &py) && px == (INT32)x && py == (INT32)y) g_pc[n++] = g_pc[i]; }
        g_pcn = n;
    }
    lua_pushinteger(s, g_pcn);
    return 1;
}

/* what most of c[0..n) hold, inside a w × h picture → how many do (0: none) */
static UINT32 pc_vote(const pcand_t *c, UINT32 n, INT32 w, INT32 h, INT32 *bx, INT32 *by)
{
    UINT32 nb = 0;
    if (n > 512) n = 512;
    for (UINT32 i = 0; i < n; i++) {
        INT32 x, y, u, v; UINT32 k = 0;
        if (!pc_read(&c[i], &x, &y) || x < 0 || y < 0 || x >= w || y >= h) continue;
        for (UINT32 m = 0; m < n; m++) k += pc_read(&c[m], &u, &v) && u == x && v == y;
        if (k > nb) { nb = k; *bx = x; *by = y; }
    }
    return nb;
}

/* _ptr_pick(w, h, last) — the pointer has gone right and down since the last time: keep the places where both grew → how many */
static int f_ptr_pick(lua_State *s)
{
    const INT32 w = (INT32)luaL_checkinteger(s, 1), h = (INT32)luaL_checkinteger(s, 2);
    INT32 x, y; UINT32 n = 0;
    for (UINT32 i = 0; i < g_pcn; i++)
        if (pc_read(&g_pc[i], &x, &y) && x > g_pc[i].x && y > g_pc[i].y && x < w && y < h) {
            g_pc[n] = g_pc[i]; g_pc[n].x = (INT16)x; g_pc[n].y = (INT16)y; n++;
        }
    g_pcn = n;
    if (lua_toboolean(s, 3)) {
        g_ptr_n = n > 32 ? 32 : n;
        if (n) memcpy(g_ptr_at, g_pc, g_ptr_n * sizeof *g_pc);
        if (n) serial_printf("[macro] §mac-ptr2: the pointer is at guest %x (%u-bit) and %u more\n", (UINT64)g_ptr_at[0].a, (UINT64)g_ptr_at[0].w * 8, (UINT64)n - 1);
        free(g_pc); g_pc = NULL; g_pcn = 0;
    }
    lua_pushinteger(s, n);
    return 1;
}
/* the card's cursor, unless it is one that did not follow the mouse (a game draws its own and left the card's where it was): out until it moves */
static BOOLEAN g_card_dead; static INT32 g_card_x, g_card_y;
static BOOLEAN card_pointer(INT32 *x, INT32 *y)
{
    if (!vga_pointer(x, y)) return FALSE;
    if (g_card_dead && *x == g_card_x && *y == g_card_y) return FALSE;
    g_card_dead = FALSE;
    return TRUE;
}
static int f_ptr_lost(lua_State *s) { (void)s; g_ptr_n = 0; if (vga_pointer(&g_card_x, &g_card_y)) g_card_dead = TRUE; return 0; }

/* _ptr_agree() → do the places found in memory hold the same?  (the system's and the game's own: the game's comes later) */
static int f_ptr_agree(lua_State *s)
{
    INT32 x = 0, y = 0, u, v; BOOLEAN ok = TRUE;
    for (UINT32 i = 0; i < g_ptr_n; i++)
        if (!pc_read(&g_ptr_at[i], &u, &v)) ok = FALSE;
        else if (!i) { x = u; y = v; }
        else ok = ok && u == x && v == y;
    lua_pushboolean(s, ok);
    return 1;
}

/* _picture() → w, h of the guest's graphics picture · nil in a text mode */
static int f_picture(lua_State *s)
{
    const surface_t f = guest_present_peek(NULL);
    scr_read();
    if (g_scr_ok || !f.pixels || !f.used.w) { lua_pushnil(s); return 1; }
    lua_pushinteger(s, f.used.w); lua_pushinteger(s, f.used.h);
    return 2;
}

/* pointer() → x, y, w, h: the guest's pointer in its picture, and that picture's size · nil — not known: text, or a guest that
 * draws the pointer into the picture (the card's is then off, or parked off the screen) and no mouse_to has found it yet */
static int f_pointer(lua_State *s)
{
    INT32 x, y;
    const surface_t f = guest_present_peek(NULL);
    const INT32 w = (INT32)f.used.w, h = (INT32)f.used.h;
    if (!f.pixels || ((!card_pointer(&x, &y) || x >= w || y >= h || x <= -32 || y <= -32) && !pc_vote(g_ptr_at, g_ptr_n, w, h, &x, &y))) { lua_pushnil(s); return 1; }
    lua_pushinteger(s, x); lua_pushinteger(s, y); lua_pushinteger(s, f.used.w); lua_pushinteger(s, f.used.h);
    return 4;
}

/* mouse_path{ dx, dy, ms, … } — moves, each followed by ms of guest time (what Record Input writes) */
static int f_mouse_path(lua_State *s)
{
    task_t *t = need_task(s, "mouse_path");
    luaL_checktype(s, 1, LUA_TTABLE);
    const lua_Integer n = (lua_Integer)lua_rawlen(s, 1);
    if (n % 3) luaL_error(s, "mouse_path: give dx, dy, ms for each move (%d numbers)", (int)n);
    run_new(FALSE);
    for (lua_Integer i = 1; i + 2 <= n; i += 3) {
        lua_rawgeti(s, 1, i); lua_rawgeti(s, 1, i + 1); lua_rawgeti(s, 1, i + 2);
        lua_Integer dx = luaL_checkinteger(s, -3), dy = luaL_checkinteger(s, -2), ms = luaL_checkinteger(s, -1);
        lua_pop(s, 3);
        dx = dx < -2000 ? -2000 : dx > 2000 ? 2000 : dx;
        dy = dy < -2000 ? -2000 : dy > 2000 ? 2000 : dy;
        ms = ms < 0 ? 0 : ms > 60000 ? 60000 : ms;
        kq_push_mouse((INT16)dx, (INT16)dy, 0, (UINT32)ms * 1000u);
    }
    return keys_wait(s, t);
}

/* mouse_wheel(n) — n notches (+ = up) */
static int f_mouse_wheel(lua_State *s)
{
    task_t *t = need_task(s, "mouse_wheel");
    lua_Integer n = luaL_checkinteger(s, 1);
    n = n < -100 ? -100 : n > 100 ? 100 : n;
    run_new(FALSE);
    kq_push_mouse(0, 0, (INT8)n, KEY_GAP_US);
    return keys_wait(s, t);
}

static int f_mouse_button(lua_State *s)
{
    const lua_Integer b = luaL_optinteger(s, 1, 1);
    luaL_argcheck(s, b >= 1 && b <= 3, 1, "1 = left · 2 = right · 3 = middle");
    const UINT8 bit = b == 1 ? 1 : b == 2 ? 2 : 4;
    if (lua_toboolean(s, 2)) g_mbuttons |= bit; else g_mbuttons &= (UINT8)~bit;
    mouse_dev_report(0, 0, 0, g_mbuttons);
    return 0;
}

static int f_sleep(lua_State *s)
{
    task_t *t = need_task(s, "sleep");
    t->wait = W_SLEEP; t->until = guest_now() + sec_to_ticks(luaL_checknumber(s, 1)); t->nargs = 0;
    return lua_yield(s, 0);
}

static int f_host_sleep(lua_State *s)
{
    task_t *t = need_task(s, "host_sleep");
    t->wait = W_HOSTSLEEP; t->until = tsc_rdtsc() + sec_to_ticks(luaL_checknumber(s, 1)); t->nargs = 0;
    return lua_yield(s, 0);
}

static void text_opts(lua_State *s, int idx, int *row, int *col, BOOLEAN *nocase)
{
    *row = *col = 0; *nocase = FALSE;
    if (lua_istable(s, idx)) {
        lua_getfield(s, idx, "row");    *row = (int)luaL_optinteger(s, -1, 0); lua_pop(s, 1);
        lua_getfield(s, idx, "col");    *col = (int)luaL_optinteger(s, -1, 0); lua_pop(s, 1);
        lua_getfield(s, idx, "nocase"); *nocase = lua_toboolean(s, -1);       lua_pop(s, 1);
    }
}

/* wait_text(text [, timeout] [, {row=, col=, nocase=}]) → true, or false at the timeout */
static int f_wait_text(lua_State *s)
{
    task_t *t = need_task(s, "wait_text");
    size_t len; const char *str = luaL_checklstring(s, 1, &len);
    luaL_argcheck(s, len > 0 && len < TEXT_MAX, 1, "1 to 127 characters");
    int oi = lua_istable(s, 2) ? 2 : 3;
    t->timed = lua_isnumber(s, 2);
    t->until = t->timed ? guest_now() + sec_to_ticks(lua_tonumber(s, 2)) : 0;
    text_opts(s, oi, &t->wrow, &t->wcol, &t->wnocase);
    cut(t->wtext, sizeof t->wtext, str);
    t->wait = W_TEXT; t->nargs = 0;
    g_scan_due = 0;                                   /* look at once */
    return lua_yield(s, 0);
}

static int f_events(lua_State *s);

/* An event name: a VMM event point (it has a dot — evpoint.h) or a script's own (no dot).  The point's index or -1. */
static int event_name(lua_State *s, const char *name, const char *where)
{
    if (!name || !name[0]) luaL_error(s, "%s needs an event name", where);
    if (!strchr(name, '.')) return -1;
    const int p = evp_find(name);
    if (p == EVP_IO_OUT || p == EVP_IO_IN)
        return luaL_error(s, "%s: '%s' names no port — io(port [, \"in\"]) as a trigger · wait_io(port, …)", where, name);
    if (p >= 0) return p;
    char list[400] = "";
    for (int i = 0; evp_desc(i); i++) { strncat(list, i ? ", " : "", sizeof list - strlen(list) - 1); strncat(list, evp_desc(i)->name, sizeof list - strlen(list) - 1); }
    return luaL_error(s, "%s: no event point '%s' (there are: %s)", where, name, list);
}

/* wait_event(name [, timeout]) → true, args… — nil at the timeout */
static int f_wait_event(lua_State *s)
{
    task_t *t = need_task(s, "wait_event");
    t->wpt = event_name(s, luaL_checkstring(s, 1), "wait_event");
    t->wport = -1;
    if (t->wpt >= 0)                                  /* collected since watch_event: the oldest, at once */
        for (int i = 0; i < t->wqn; i++) {
            if (t->wq[i].p != t->wpt) continue;
            const int ref = t->wq[i].ref;
            memmove(&t->wq[i], &t->wq[i + 1], sizeof t->wq[0] * (size_t)(t->wqn - i - 1));
            t->wqn--;
            lua_pushboolean(s, 1);
            lua_rawgeti(s, LUA_REGISTRYINDEX, ref);
            const int tbl = lua_gettop(s);
            const lua_Integer an = (lua_Integer)lua_rawlen(s, tbl);
            int n = 1;
            for (lua_Integer k = 1; k <= an && n < 16; k++) { lua_rawgeti(s, tbl, k); n++; }
            lua_remove(s, tbl);
            luaL_unref(s, LUA_REGISTRYINDEX, ref);
            return n;
        }
    cut(t->wtext, sizeof t->wtext, luaL_checkstring(s, 1));
    t->timed = lua_isnumber(s, 2);
    t->until = t->timed ? guest_now() + sec_to_ticks(lua_tonumber(s, 2)) : 0;
    t->wait = W_EVENT; t->nargs = 0;
    return lua_yield(s, 0);
}

/* ---- guest memory (§mac-mem) — guest PHYSICAL addresses: a number, or "SSSS:OOOO" (real mode: seg*16 + off).
 * RAM and the mapped ROM / frame-buffer ranges only — never a device's registers (a read there could change it). */
static UINT32 mem_addr(lua_State *s, int i)
{
    if (lua_type(s, i) == LUA_TSTRING) {
        unsigned seg, off;
        if (sscanf(lua_tostring(s, i), "%x:%x", &seg, &off) != 2 || seg > 0xFFFF || off > 0xFFFF)
            luaL_argerror(s, i, "an address: a number or \"SSSS:OOOO\" (hex)");
        return (seg << 4) + off;
    }
    const lua_Integer a = luaL_checkinteger(s, i);
    luaL_argcheck(s, a >= 0 && a <= 0xFFFFFFFFLL, i, "a 32-bit guest physical address");
    return (UINT32)a;
}

static BOOLEAN gmem_ok(UINT32 a, UINT32 n)
{
    if (!n) return FALSE;
    if ((UINT64)a + n > 0xA0000 && a < 0xC0000) return FALSE;     /* the VGA window is the card's memory, not RAM */
    if (gpa_in_ram(a, n)) return TRUE;
    return guest_himap_host(a, n, 0) != NULL;                  /* a mapped range above RAM (ROM · LFB) */
}

static void gmem_read(UINT32 a, UINT32 n, UINT8 *out) { for (UINT32 i = 0; i < n; i++) out[i] = mem_read8(a + i); }

/* mem_read(addr, n) → the bytes as a string (n ≤ 4096) · mem_byte / mem_word / mem_dword(addr) → a number */
static int f_mem_read(lua_State *s)
{
    const UINT32 a = mem_addr(s, 1);
    const lua_Integer n = luaL_checkinteger(s, 2);
    luaL_argcheck(s, n >= 1 && n <= 4096, 2, "1 to 4096 bytes");
    if (!gmem_ok(a, (UINT32)n)) { char e_[200]; snprintf(e_, sizeof e_, "mem_read: 0x%x..+%d is not guest memory (A0000-BFFFF is the video card's: screen_text, screen_pixel)", a, (int)n); luaL_error(s, "%s", e_); }
    UINT8 b[4096]; gmem_read(a, (UINT32)n, b);
    lua_pushlstring(s, (const char *)b, (size_t)n);
    return 1;
}

static int mem_n(lua_State *s, UINT32 w)
{
    const UINT32 a = mem_addr(s, 1);
    if (!gmem_ok(a, w)) { char e_[200]; snprintf(e_, sizeof e_, "0x%x is not guest memory", a); luaL_error(s, "%s", e_); }
    UINT8 b[4]; gmem_read(a, w, b);
    UINT32 v = 0; for (UINT32 i = 0; i < w; i++) v |= (UINT32)b[i] << (8 * i);
    lua_pushinteger(s, v);
    return 1;
}
static int f_mem_byte(lua_State *s)  { return mem_n(s, 1); }
static int f_mem_word(lua_State *s)  { return mem_n(s, 2); }
static int f_mem_dword(lua_State *s) { return mem_n(s, 4); }

/* wait_mem(addr, n [, timeout]) → true, the new bytes — when they differ from what they are now · nil at the timeout */
static int f_wait_mem(lua_State *s)
{
    task_t *t = need_task(s, "wait_mem");
    t->maddr = mem_addr(s, 1);
    const lua_Integer n = luaL_checkinteger(s, 2);
    luaL_argcheck(s, n >= 1 && n <= MEM_MAX, 2, "1 to 64 bytes");
    if (!gmem_ok(t->maddr, (UINT32)n)) { char e_[200]; snprintf(e_, sizeof e_, "wait_mem: 0x%x..+%d is not guest memory", t->maddr, (int)n); luaL_error(s, "%s", e_); }
    t->mlen = (UINT16)n;
    gmem_read(t->maddr, t->mlen, t->mbuf);
    t->timed = lua_isnumber(s, 3);
    t->until = t->timed ? guest_now() + sec_to_ticks(lua_tonumber(s, 3)) : 0;
    t->wait = W_MEM; t->nargs = 0;
    return lua_yield(s, 0);
}

/* io port / direction from Lua: "in" · "out" (default) */
static int io_point(lua_State *s, int i)
{
    const char *d = luaL_optstring(s, i, "out");
    if (!strcmp(d, "out")) return EVP_IO_OUT;
    if (!strcmp(d, "in"))  return EVP_IO_IN;
    return luaL_argerror(s, i, "\"out\" (the guest writes it) or \"in\" (reads it)");
}

/* wait_io(port [, "out"|"in"] [, timeout]) → true, value, size — the next time the guest writes (reads) that port ·
 * nil at the timeout */
static int f_wait_io(lua_State *s)
{
    task_t *t = need_task(s, "wait_io");
    const lua_Integer port = luaL_checkinteger(s, 1);
    luaL_argcheck(s, port >= 0 && port <= 0xFFFF, 1, "a port 0 to 0xFFFF");
    const int ti = lua_isnumber(s, 2) ? 2 : 3;
    t->wpt = io_point(s, lua_isnumber(s, 2) ? 99 : 2);
    t->wport = (int)port;
    cut(t->wtext, sizeof t->wtext, evp_desc(t->wpt)->name);
    t->timed = lua_isnumber(s, ti);
    t->until = t->timed ? guest_now() + sec_to_ticks(lua_tonumber(s, ti)) : 0;
    t->wait = W_EVENT; t->nargs = 0;
    g_evp_io_port[port >> 3] |= (UINT8)(1u << (port & 7));          /* seen from this moment */
    __atomic_store_n(&g_evp_on[t->wpt], 1, __ATOMIC_RELAXED);
    return lua_yield(s, 0);
}

static int f_screen_size(lua_State *s)
{
    scr_read();
    if (!g_scr_ok) { lua_pushnil(s); return 1; }
    lua_pushinteger(s, g_scr_cols); lua_pushinteger(s, g_scr_rows);
    return 2;
}

/* screen_text(row [, col [, n]]) — the characters there (row / col 1-based), nil outside a text mode */
static int f_screen_text(lua_State *s)
{
    const lua_Integer row = luaL_checkinteger(s, 1), col = luaL_optinteger(s, 2, 1);
    scr_read();
    if (!g_scr_ok || row < 1 || (UINT32)row > g_scr_rows || col < 1 || (UINT32)col > g_scr_cols) { lua_pushnil(s); return 1; }
    lua_Integer n = luaL_optinteger(s, 3, (lua_Integer)g_scr_cols - col + 1);
    if (n > (lua_Integer)g_scr_cols - col + 1) n = (lua_Integer)g_scr_cols - col + 1;
    if (n < 0) n = 0;
    lua_pushlstring(s, (const char *)g_scr + (row - 1) * g_scr_cols + (col - 1), (size_t)n);
    return 1;
}

/* the image of a wait / matches / find: one whose file is not there is the action's error */
static mimg_t *img_ready(lua_State *s, int i, const char *fn)
{
    mimg_t *im = img_arg(s, i, fn);
    if (im->err[0]) luaL_error(s, "%s", im->err);
    return im;
}

/* wait_appears(img [, timeout] [, opts]) → true, x, y · false at the timeout — level, not edge: at once if it is there
 * now · wait_changes(img [, timeout] [, opts]) → true · false — it no longer looks so (at once if it does not now) */
static int wait_img(lua_State *s, BOOLEAN chg)
{
    const char *fn = chg ? "wait_changes" : "wait_appears";
    task_t *t = need_task(s, fn);
    mimg_t *im = img_ready(s, 1, fn);
    int oi = 2;
    t->timed = lua_isnumber(s, 2);
    if (t->timed) { t->until = guest_now() + sec_to_ticks(lua_tonumber(s, 2)); oi = 3; }
    else if (!lua_isnoneornil(s, 2) && !lua_istable(s, 2)) luaL_error(s, "%s(image [, seconds] [, options])", fn);
    else t->until = 0;
    opt_arg(s, oi, &t->wopt, fn, FALSE);
    if (t->wimg_ref != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, t->wimg_ref);
    lua_pushvalue(s, 1); t->wimg_ref = luaL_ref(s, LUA_REGISTRYINDEX);
    t->wimg = im; t->wchg = chg; t->wnow = FALSE;
    t->wait = W_SCREEN; t->nargs = 0;
    g_frame_seq = 0;                                  /* look at once */
    return lua_yield(s, 0);
}
static int f_wait_appears(lua_State *s) { return wait_img(s, FALSE); }
static int f_wait_changes(lua_State *s) { return wait_img(s, TRUE); }

/* dx, dy = how far it is from where it was picked (§11.20 · 12-28 user) — 0, 0 where it was; one meaning whatever the
 * shape (the found place is the picked areas' box, moved) */
static void push_d(lua_State *s, const mimg_t *im, UINT32 x, UINT32 y)
{
    UINT32 bx, by; mscr_origin(&im->m, &bx, &by);
    lua_pushinteger(s, (lua_Integer)x - bx); lua_pushinteger(s, (lua_Integer)y - by);
}

/* matches(img [, opts]) → true, dx, dy · false — does it look so in the guest's picture now */
static int f_matches(lua_State *s)
{
    mscr_opt_t o; mimg_t *im = img_ready(s, 1, "matches");
    opt_arg(s, 2, &o, "matches", FALSE);
    one_t r = { im, &o, FALSE, 0, 0 };
    if (!frame_look(look_one, &r, NULL) || !r.r) { lua_pushboolean(s, 0); return 1; }
    lua_pushboolean(s, 1); push_d(s, im, r.x, r.y);
    return 3;
}

/* find(img [, opts]) → dx, dy (how far from where it was picked) · nil — anywhere in opts.search (the whole picture when not given), from
 * where it was taken (or `at`) first */
static int f_find(lua_State *s)
{
    mscr_opt_t o; mimg_t *im = img_ready(s, 1, "find");
    opt_arg(s, 2, &o, "find", TRUE);
    one_t r = { im, &o, FALSE, 0, 0 };
    if (!frame_look(look_one, &r, NULL) || !r.r) { lua_pushnil(s); return 1; }
    push_d(s, im, r.x, r.y);
    return 2;
}

/* screen_pixel(x, y) → r, g, b of the guest's picture (0-based pixels) · nil outside it */
static int f_screen_pixel(lua_State *s)
{
    pix_t p = { (int)luaL_checkinteger(s, 1), (int)luaL_checkinteger(s, 2), 0, FALSE };
    if (!frame_look(look_pixel, &p, NULL) || !p.ok) { lua_pushnil(s); return 1; }
    lua_pushinteger(s, (p.v >> 16) & 0xFF); lua_pushinteger(s, (p.v >> 8) & 0xFF); lua_pushinteger(s, p.v & 0xFF);
    return 3;
}

static BOOLEAN start_rule(int r, int ev_ref, BOOLEAN from_invoke);
static void post_event_local(const char *name, int args_ref);

static int f_invoke(lua_State *s)
{
    const char *name = luaL_checkstring(s, 1);
    int r = find_rule(name);
    if (r < 0) luaL_error(s, "invoke: no rule named '%s'", name);
    lua_createtable(s, lua_gettop(s) - 1, 1);
    for (int i = 2; i <= lua_gettop(s) - 1; i++) { lua_pushvalue(s, i); lua_rawseti(s, -2, i - 1); }
    lua_pushstring(s, "invoke"); lua_setfield(s, -2, "kind");
    start_rule(r, luaL_ref(s, LUA_REGISTRYINDEX), TRUE);
    return 0;
}

/* call(name, …) (§11.24) — invoke() that waits: true + what its run returned, or false + why it did not run to its end */
static int f_call(lua_State *s)
{
    task_t *me = need_task(s, "call");
    const char *name = luaL_checkstring(s, 1);
    int r = find_rule(name);
    if (r < 0) luaL_error(s, "call: no rule named '%s'", name);
    const int n = lua_gettop(s);
    lua_createtable(s, n - 1, 1);
    for (int i = 2; i <= n; i++) { lua_pushvalue(s, i); lua_rawseti(s, -2, i - 1); }
    lua_pushstring(s, "invoke"); lua_setfield(s, -2, "kind");
    me->call_done = FALSE; me->call_ok = FALSE; me->call_why = NULL;
    if (me->call_ref != LUA_NOREF) { luaL_unref(L, LUA_REGISTRYINDEX, me->call_ref); me->call_ref = LUA_NOREF; }
    me->wait_call = TRUE;                             /* from here its callee's end is its answer (it may end at once) */
    g_call_from = me->id;
    const BOOLEAN started = start_rule(r, luaL_ref(s, LUA_REGISTRYINDEX), TRUE);
    g_call_from = 0;
    if (!started) {               /* not started: when · a single one running · no room */
        me->wait_call = FALSE;
        lua_pushboolean(s, 0); lua_pushstring(s, "it did not start (its when, or it runs already)");
        return 2;
    }
    me->wait = W_CALL; me->nargs = 0;
    return lua_yield(s, 0);                           /* the loop resumes it when the callee has ended */
}

/* watch_event(point, …) — from now on this action collects those VMM events, so a wait_event that comes later
 * still gets one that happened in between ("type the command, then wait for the disk"): a VMM event is a moment,
 * not a state, and wait_event alone sees only what comes while it waits.  The collecting ends with the action. */
static int f_watch_event(lua_State *s)
{
    task_t *t = need_task(s, "watch_event");
    for (int i = 1; i <= lua_gettop(s); i++) {
        const int p = event_name(s, luaL_checkstring(s, i), "watch_event");
        if (p < 0) luaL_error(s, "watch_event: '%s' is a script's event — watch_event is for the VMM's (with a dot)", lua_tostring(s, i));
        t->watch |= 1u << p;
        __atomic_store_n(&g_evp_on[p], 1, __ATOMIC_RELAXED);   /* from this moment, not from the loop's next turn */
    }
    return 0;
}

static int f_emit(lua_State *s)
{
    const char *name = luaL_checkstring(s, 1);
    if (event_name(s, name, "emit") >= 0) luaL_error(s, "emit: '%s' is the VMM's own event point — a script's events have no dot", name);
    const int n = lua_gettop(s);
    lua_createtable(s, n - 1, 0);
    for (int i = 2; i <= n; i++) { lua_pushvalue(s, i); lua_rawseti(s, -2, i - 1); }
    post_event_local(name, luaL_ref(s, LUA_REGISTRYINDEX));
    return 0;
}

static int f_persist_dirty(lua_State *s) { (void)s; g_persist_dirty = TRUE; return 0; }

/* rule{ name = , on = trigger | {triggers}, when = fn, mode = , run = fn } — at load time */
static void parse_trigger(lua_State *s, int idx, rule_t *r)
{
    if (r->ntrig >= MAX_TRIG) luaL_error(s, "rule '%s': at most %d triggers", r->name, MAX_TRIG);
    trig_t *t = &r->trig[r->ntrig];
    memset(t, 0, sizeof *t);
    t->ioport = -1;
    lua_getfield(s, idx, "kind");
    const char *k = lua_tostring(s, -1);
    lua_pop(s, 1);
    lua_rawgeti(s, idx, 1);
    const char *a = lua_tostring(s, -1);
    double num = lua_tonumber(s, -1);
    if      (k && !strcmp(k, "hotkey")) {
        t->kind = T_HOTKEY;
        if (!a || !hotkey_parse(a, &t->hk) || !t->hk.key || hotkey_is_auto(&t->hk))
            luaL_error(s, "rule '%s': hotkey \"%s\" — a chord with Ctrl or Alt, as in \"Ctrl+Alt+F1\"", r->name, a ? a : "");
    } else if (k && !strcmp(k, "text")) {
        t->kind = T_TEXT;
        if (!a || !a[0] || strlen(a) >= TEXT_MAX) luaL_error(s, "rule '%s': text needs 1 to 127 characters", r->name);
        cut(t->str, sizeof t->str, a);
        lua_rawgeti(s, idx, 2); text_opts(s, lua_gettop(s), &t->row, &t->col, &t->nocase); lua_pop(s, 1);
    } else if (k && (!strcmp(k, "every") || !strcmp(k, "after"))) {
        t->kind = !strcmp(k, "every") ? T_EVERY : T_AFTER;
        if (!(num >= 0.01)) luaL_error(s, "rule '%s': %s needs seconds (at least 0.01)", r->name, k);
        t->period = sec_to_ticks(num);
        t->next = guest_now() + t->period;
    } else if (k && !strcmp(k, "machine")) {
        t->kind = T_MACHINE;
        if (!a || (strcmp(a, "start") && strcmp(a, "snapshot_loaded")))
            luaL_error(s, "rule '%s': machine(\"start\") or machine(\"snapshot_loaded\")", r->name);
        cut(t->str, sizeof t->str, a);
    } else if (k && !strcmp(k, "event")) {
        t->kind = T_EVENT;
        if (!a || !a[0]) luaL_error(s, "rule '%s': event needs a name", r->name);
        t->pt = event_name(s, a, "event");
        cut(t->str, sizeof t->str, a);
    } else if (k && !strcmp(k, "io")) {
        t->kind = T_EVENT;
        if (!a || !(num >= 0 && num <= 0xFFFF) || num != (double)(int)num) luaL_error(s, "rule '%s': io(port [, \"out\"|\"in\"]) needs a port 0 to 0xFFFF", r->name);
        t->ioport = (int)num;
        lua_rawgeti(s, idx, 2); t->pt = io_point(s, lua_gettop(s)); lua_pop(s, 1);
        snprintf(t->str, sizeof t->str, "%s", evp_desc(t->pt)->name);
    } else if (k && !strcmp(k, "mem")) {
        t->kind = T_MEM;
        lua_rawgeti(s, idx, 1); t->maddr = mem_addr(s, lua_gettop(s)); lua_pop(s, 1);
        lua_rawgeti(s, idx, 2);
        const lua_Integer n = lua_isnil(s, -1) ? 1 : luaL_checkinteger(s, -1);
        lua_pop(s, 1);
        if (n < 1 || n > MEM_MAX) luaL_error(s, "rule '%s': mem(addr, n) watches 1 to %d bytes", r->name, MEM_MAX);
        if (!gmem_ok(t->maddr, (UINT32)n)) { char e_[200]; snprintf(e_, sizeof e_, "rule '%s': mem 0x%x..+%d is not guest memory", r->name, t->maddr, (int)n); luaL_error(s, "%s", e_); }
        t->mlen = (UINT16)n;
        snprintf(t->str, sizeof t->str, "0x%X+%d", t->maddr, (int)n);
    } else if (k && (!strcmp(k, "appears") || !strcmp(k, "changes"))) {
        t->kind = T_SCREEN;
        t->chg = k[0] == 'c';
        lua_rawgeti(s, idx, 1);
        mimg_t *im = luaL_testudata(s, -1, IMG_MT);
        if (!im) luaL_error(s, "rule '%s': %s(image [, options]) - image(\"NAME\") or image{...}", r->name, k);
        luaL_ref(s, LUA_REGISTRYINDEX);                   /* kept while the rules are (the state closes with them) */
        t->img = im;
        lua_rawgeti(s, idx, 2);
        opt_arg(s, lua_gettop(s), &t->opt, k, FALSE);
        lua_pop(s, 1);
        if (im->file) snprintf(t->str, sizeof t->str, "%s", im->m.name); else cut(t->str, sizeof t->str, "image{}");
        if (im->err[0]) {                                 /* the rule loads, with the error shown, until it is made */
            cut(r->error, sizeof r->error, im->err);
            mlogk(MACRO_LOG_ERROR, r->name, "%s", im->err);
        }
    } else if (k && (!strcmp(k, "key") || !strcmp(k, "mouse_btn") || !strcmp(k, "wheel"))) {
        int oi = 2;                                       /* where the options are */
        if (k[0] == 'k') {
            t->kind = T_KEY;
            if (!a || !a[0]) luaL_error(s, "rule '%s': key(\"a\") · key(\"ctrl+s\") - a key's name, as press() takes it", r->name);
            UINT16 ks[4]; const int n = parse_chord(s, a, ks, 4);
            t->ikey = ks[n - 1]; t->nreq = (UINT8)(n - 1);
            for (int i = 0; i + 1 < n; i++) t->ireq[i] = ks[i];
            cut(t->str, sizeof t->str, a);
        } else if (k[0] == 'm') {
            t->kind = T_MBTN;
            if (!(num >= 1 && num <= 3) || num != (double)(int)num) luaL_error(s, "rule '%s': mouse_btn(b) - 1 left, 2 right, 3 middle", r->name);
            t->ibtn = (UINT8)num;
            snprintf(t->str, sizeof t->str, "%d", (int)num);
        } else { t->kind = T_WHEEL; oi = 1; cut(t->str, sizeof t->str, "wheel"); }
        lua_rawgeti(s, idx, oi);
        if (lua_istable(s, -1)) {
            lua_getfield(s, -1, "take"); t->take = lua_toboolean(s, -1); lua_pop(s, 1);
            lua_getfield(s, -1, "up");   t->up   = lua_toboolean(s, -1); lua_pop(s, 1);
        } else if (!lua_isnil(s, -1)) luaL_error(s, "rule '%s': %s(...) options are a table: { take = true, up = true }", r->name, k);
        lua_pop(s, 1);
    } else luaL_error(s, "rule '%s': 'on' takes hotkey() · key() · mouse_btn() · wheel() · text() · appears() · changes() · every() · after() · machine() · event() · mem() · io()", r->name);
    lua_pop(s, 1);
    r->ntrig++;
}

static int f_rule(lua_State *s)
{
    luaL_checktype(s, 1, LUA_TTABLE);
    if (g_cur) luaL_error(s, "rule{} belongs at the top of a file, not inside a rule");
    if (nrules >= MACRO_MAX_RULES) luaL_error(s, "more than %d rules", MACRO_MAX_RULES);
    rule_t *r = &rules[nrules];
    memset(r, 0, sizeof *r);
    r->fn_ref = r->when_ref = LUA_NOREF;
    lua_getfield(s, 1, "name");
    const char *name = lua_tostring(s, -1);
    if (!name || !name[0] || strlen(name) >= sizeof r->name) luaL_error(s, "rule{} needs a name (1 to 47 characters)");
    if (find_rule(name) >= 0) luaL_error(s, "two rules are named '%s'", name);
    cut(r->name, sizeof r->name, name);
    lua_pop(s, 1);
    cut(r->file, sizeof r->file, g_cur_file);
    { lua_Debug ar; if (lua_getstack(s, 1, &ar) && lua_getinfo(s, "l", &ar) && ar.currentline > 0) r->line = (UINT32)ar.currentline; }
    lua_getfield(s, 1, "mode");
    const char *m = lua_tostring(s, -1);
    r->mode = !m || !strcmp(m, "single") ? M_SINGLE : !strcmp(m, "restart") ? M_RESTART
            : !strcmp(m, "queued") ? M_QUEUED : !strcmp(m, "parallel") ? M_PARALLEL : -1;
    if (r->mode < 0) luaL_error(s, "rule '%s': mode is single · restart · queued · parallel", r->name);
    lua_pop(s, 1);
    lua_getfield(s, 1, "on");
    if (lua_istable(s, -1)) {
        lua_getfield(s, -1, "kind");
        BOOLEAN one = !lua_isnil(s, -1);
        lua_pop(s, 1);
        if (one) parse_trigger(s, lua_gettop(s), r);
        else for (lua_Integer i = 1; ; i++) {
            lua_rawgeti(s, -1, i);
            if (lua_isnil(s, -1)) { lua_pop(s, 1); break; }
            if (!lua_istable(s, -1)) luaL_error(s, "rule '%s': 'on' lists triggers", r->name);
            parse_trigger(s, lua_gettop(s), r);
            lua_pop(s, 1);
        }
    } else if (!lua_isnil(s, -1)) luaL_error(s, "rule '%s': 'on' takes a trigger", r->name);
    lua_pop(s, 1);
    lua_getfield(s, 1, "when");
    if (lua_isfunction(s, -1)) r->when_ref = luaL_ref(s, LUA_REGISTRYINDEX);
    else { if (!lua_isnil(s, -1)) luaL_error(s, "rule '%s': 'when' takes a function", r->name); lua_pop(s, 1); }
    lua_getfield(s, 1, "run");
    if (!lua_isfunction(s, -1)) luaL_error(s, "rule '%s': 'run' takes a function", r->name);
    r->fn_ref = luaL_ref(s, LUA_REGISTRYINDEX);
    lua_getfield(s, 1, "off");                       /* off = true: read, but it does not start by itself (12-28 user) */
    if (!lua_isnil(s, -1) && !lua_isboolean(s, -1)) luaL_error(s, "rule '%s': off is true or false", r->name);
    r->on = !lua_toboolean(s, -1);
    lua_pop(s, 1);
    nrules++;
    return 0;
}

/* trigger constructors, the persist table, click — plain Lua over the C above */
static const char prelude[] =
    "local function trig(kind, ...) return { kind = kind, ... } end\n"
    "function hotkey(s) return trig('hotkey', s) end\n"
    "function key(s, o) return trig('key', s, o) end\n"
    "function mouse_btn(b, o) return trig('mouse_btn', b, o) end\n"
    "function wheel(o) return trig('wheel', o) end\n"
    "function text(s, o) return trig('text', s, o) end\n"
    "function appears(i, o) return trig('appears', i, o) end\n"
    "function changes(i, o) return trig('changes', i, o) end\n"
    "function mem(a, n) return trig('mem', a, n) end\n"
    "function io(p, d) return trig('io', p, d) end\n"
    "function every(t) return trig('every', t) end\n"
    "function after(t) return trig('after', t) end\n"
    "function machine(w) return trig('machine', w) end\n"
    "function event(n) return trig('event', n) end\n"
    "function click(b, hold, n) for i = 1, n or 1 do\n"                       /* n: a double click is 2 */
    "  if i > 1 then sleep(0.1) end; mouse_button(b or 1, true); sleep(hold or 0.05); mouse_button(b or 1, false) end end\n"
    "function mouse_glide(dx, dy, t)\n"                                       /* dx, dy in steps of 10 ms over t s */
    "  local n = math.max(1, math.floor((t or 0.5) * 100 + 0.5)); local p, x, y = {}, 0, 0\n"
    "  for i = 1, n do local nx, ny = math.floor(dx * i / n + 0.5), math.floor(dy * i / n + 0.5)\n"
    "    p[#p + 1] = nx - x; p[#p + 1] = ny - y; p[#p + 1] = 10; x, y = nx, ny end\n"
    "  mouse_path(p) end\n"
    /* mouse_to(x, y [, timeout]) → true · false, why.  The guest scales what the mouse sends (speed · acceleration), so it goes
     * there by looking: send some of what is left, wait for the pointer to come to rest, look again. */
    "_ptr_seen = false\n"
    "_ptr_lag = nil\n"                                                       /* the longest the pointer took to show a move (s) · nil: not seen yet */
    "function _find_pointer(rest)\n"                                             /* §mac-ptr2: into the corners and back, twice */
    "  local w, h = _picture(); if not w then return false, 'text mode' end\n"
    "  local n = math.ceil(math.max(w, h) / 1000)\n"
    "  local function push(d) for i = 1, n do mouse_move(d, d) end; sleep(rest) end\n"
    "  push(2000); if _ptr_scan(w - 1, h - 1, true) == 0 then return false end\n"
    "  push(-2000); _ptr_scan(0, 0); push(2000); _ptr_scan(w - 1, h - 1); push(-2000)\n"
    "  if _ptr_scan(0, 0) == 0 then return false end\n"
    "  for k = 1, 6 do for i = 1, 6 do mouse_move(4 + k, 9 - k); sleep(0.01) end; sleep(rest)\n"
    "    if _ptr_pick(w, h, k == 6) == 0 then return false end end\n"
    "  return true end\n"
    "function _mouse_to(x, y, t)\n"
    "  local t1, looked = guest_time() + (t or 3), 0\n"
    "  local function look()\n"                                              /* its time is not the caller's */
    "    if looked >= 2 then return nil end; looked = looked + 1\n"
    "    local a = guest_time(); local ok = _find_pointer(looked == 1 and 0.3 or 0.7); t1 = t1 + guest_time() - a\n"
    "    if ok then return pointer() end end\n"
    "  local px, py, w, h = pointer(); if not px then _ptr_lost(); px, py, w, h = look() end\n"
    "  if not px then return false, 'the guest\\'s pointer was not found' end\n"
    "  if x < 0 or y < 0 or x >= w or y >= h then return false, 'outside the picture' end\n"
    "  local still, close = 0, 0\n"
    /* A game may take in the mouse once a frame, and late: wait for the move to show, then until nothing has changed for longer than
     * the longest wait seen — what is still on its way would be sent twice. */
    "  local function quiet() return math.min(0.5, math.max(0.02, (_ptr_lag or 0.1) * 1.5)) end\n"
    "  local function rest(wait)\n"                                         /* → x, y, moved, gone */
    "    local nx, ny, moved, seen, a = px, py, false, false, guest_time(); local last = a\n"
    "    while true do sleep(0.005); local now, ax, ay = guest_time(), pointer()\n"
    "      if ax then seen = true\n"                                          /* (nil: Win 3.1 drivers turn it off for a moment as they move it) */
    "        if ax ~= nx or ay ~= ny then\n"
    "          _ptr_lag = math.max(now - last, moved and _ptr_lag or (_ptr_lag or 0) * 0.7)\n"
    "          nx, ny, moved, last = ax, ay, true, now end end\n"
    "      if now - last >= (moved and quiet() or wait) then return nx, ny, moved, not seen end end end\n"
    "  local function part(e) if math.abs(e) <= 4 then return e end\n"
    "    return e > 0 and math.min(e // 2, 200) or -math.min(-e // 2, 200) end\n"
    "  while guest_time() < t1 do\n"
    "    local ex, ey = x - px, y - py\n"
    "    if (ex == 0 and ey == 0 and _ptr_seen) or close > 4 then\n"          /* there — and it stays, in every place that holds it */
    "      local nx, ny, moved = rest(math.max(0.03, quiet()))\n"
    "      if not moved then for i = 1, 60 do if _ptr_agree() then break end; sleep(0.005) end; return true end\n"
    "      px, py = nx, ny; ex, ey = x - px, y - py end\n"
    "    if math.abs(ex) <= 1 and math.abs(ey) <= 1 then close = close + 1 end\n"
    "    if ex == 0 and ey == 0 and not _ptr_seen then ex, ey = x > 9 and -4 or 4, y > 9 and -4 or 4 end\n"   /* there already, says a pointer never seen to move: see it move */
    "    if ex ~= 0 or ey ~= 0 then\n"
    "    mouse_move(part(ex), part(ey))\n"
    "    local small = math.abs(ex) <= 4 and math.abs(ey) <= 4\n"             /* the guest may make nothing of so little */
    "    local nx, ny, moved, gone = rest(small and _ptr_lag and math.max(0.125, _ptr_lag * 3) or 0.5)\n"
    "    if not t then t1 = t1 + math.max(0, (_ptr_lag or 0) - 0.03) * 2.5 end\n"   /* a slow guest gets the time it takes */
    "    still = moved and 0 or still + 1; _ptr_seen = _ptr_seen or moved\n"
    "    if gone or still >= 4 then _ptr_lost(); _ptr_lag = nil; nx, ny = look(); still = 0\n"
    "      if not nx then return false, 'the pointer does not follow' end end\n"
    "    px, py = nx, ny end end\n"
    "  return false, 'timeout' end\n"
    "function mouse_to(x, y, t)\n"                                           /* a macro that clicks next: why it is not there goes in the Log */
    "  local ok, why = _mouse_to(x, y, t); if not ok then log('mouse_to(' .. x .. ', ' .. y .. '): ' .. why) end\n"
    "  return ok, why end\n"
    "function has_text(s) for r = 1, 100 do local t = screen_text(r) if not t then return false end\n"   /* §11.11 a check */
    "  if t:find(s, 1, true) then return true end end return false end\n"
    "vars = {}\n"
    "_PERSIST = {}\n"
    "persist = setmetatable({}, { __index = function(_, k) return _PERSIST[k] end,\n"
    "  __newindex = function(_, k, v) _PERSIST[k] = v; _persist_dirty() end,\n"
    "  __pairs = function() return next, _PERSIST, nil end })\n"
    "function _persist_dump()\n"
    "  local o = { 'return {' }\n"
    "  for k, v in pairs(_PERSIST) do\n"
    "    local tk, tv = type(k), type(v)\n"
    "    if (tk == 'string' or tk == 'number') and (tv == 'string' or tv == 'number' or tv == 'boolean') then\n"
    "      o[#o + 1] = string.format('[%s] = %s,', string.format('%q', k), tv == 'boolean' and tostring(v) or string.format('%q', v))\n"
    "    end\n"
    "  end\n"
    "  o[#o + 1] = '}'\n"
    "  return table.concat(o, '\\n')\n"
    "end\n";

static const luaL_Reg api[] = {
    { "rule", f_rule }, { "log", f_log }, { "print", f_log }, { "toast", f_toast }, { "beep", f_beep },
    { "play", f_play }, { "screenshot", f_screenshot }, { "guest_time", f_guest_time },
    { "press", f_press }, { "type_text", f_type_text }, { "key_down", f_key_down }, { "key_up", f_key_up },
    { "mouse_move", f_mouse_move }, { "pointer", f_pointer }, { "_ptr_scan", f_ptr_scan }, { "_ptr_pick", f_ptr_pick }, { "_ptr_lost", f_ptr_lost }, { "_picture", f_picture }, { "mouse_button", f_mouse_button },
    { "_ptr_agree", f_ptr_agree },
    { "sleep", f_sleep }, { "host_sleep", f_host_sleep }, { "wait_text", f_wait_text }, { "wait_event", f_wait_event },
    { "screen_size", f_screen_size }, { "screen_text", f_screen_text },
    { "image", f_image }, { "wait_appears", f_wait_appears }, { "wait_changes", f_wait_changes }, { "matches", f_matches }, { "find", f_find },
    { "mem_read", f_mem_read }, { "mem_byte", f_mem_byte }, { "mem_word", f_mem_word }, { "mem_dword", f_mem_dword },
    { "wait_mem", f_wait_mem }, { "wait_io", f_wait_io }, { "screen_pixel", f_screen_pixel },
    { "mouse_path", f_mouse_path }, { "mouse_wheel", f_mouse_wheel }, { "invoke", f_invoke }, { "call", f_call }, { "emit", f_emit }, { "events", f_events }, { "watch_event", f_watch_event }, { "_persist_dirty", f_persist_dirty },
    { NULL, NULL },
};

/* The names a script can call (the editor colours them · §mac-app): the C functions and the prelude's. */
const char *macro_api_name(UINT32 i)
{
    static const char *const prelude_names[] = { "hotkey", "key", "mouse_btn", "wheel", "text", "appears", "changes", "mem", "io", "every", "after", "machine",
                                                 "event", "click", "mouse_to", "mouse_glide", "has_text", "vars", "persist" };
    const UINT32 nc = (UINT32)(sizeof api / sizeof api[0]) - 1;
    if (i < nc) return api[i].name[0] == '_' ? "" : api[i].name;      /* "" = an internal one (not offered) */
    i -= nc;
    return i < sizeof prelude_names / sizeof prelude_names[0] ? prelude_names[i] : NULL;
}

/* ================================================================================================ */
/* Persist · OFF.TXT                                                                                */
/* ================================================================================================ */

static void persist_load(void)
{
    char *buf = malloc(MACRO_FILE_MAX); UINTN got = 0;
    if (!buf) return;
    if (!EFI_ERROR(meta_read_file(MACRO_PERSIST, buf, MACRO_FILE_MAX, &got)) && got
        && luaL_loadbufferx(L, buf, got, "@PERSIST.TXT", "t") == LUA_OK) {
        lua_newtable(L);                              /* an empty _ENV — the file is data */
        lua_setupvalue(L, -2, 1);
        if (lua_pcall(L, 0, 1, 0) == LUA_OK && lua_istable(L, -1)) lua_setglobal(L, "_PERSIST");
        else { mlog(NULL, "PERSIST.TXT: %s — starting empty", lua_tostring(L, -1)); lua_pop(L, 1); }
    }
    free(buf);
}

static void persist_save(void)
{
    if (!g_persist_dirty || !L) return;
    g_persist_dirty = FALSE;
    lua_getglobal(L, "_persist_dump");
    if (lua_pcall(L, 0, 1, 0) == LUA_OK) {
        size_t n; const char *s = lua_tolstring(L, -1, &n);
        if (s) meta_write_file(MACRO_PERSIST, s, n);
    }
    lua_pop(L, 1);
}

/* OFF.TXT has two writers — the engine (rule lines) and the macro app (the "file …" lines): each keeps the other's. */
static pthread_mutex_t g_off_mtx = PTHREAD_MUTEX_INITIALIZER;
#define OFF_MAX 8192
static BOOLEAN is_file_line(const char *l) { return !strncmp(l, "file ", 5); }

/* a script switched off (§mac-app — the app's On/Off column): the engine does not read it */
static BOOLEAN file_is_off(const char *offtxt, const char *name)
{
    const size_t n = strlen(name);
    for (const char *p = offtxt; *p; ) {
        const char *e = p; while (*e && *e != '\n' && *e != '\r') e++;
        if (e - p == (long)(5 + n) && is_file_line(p) && !strncasecmp(p + 5, name, n)) return TRUE;
        p = *e ? e + 1 : e;
    }
    return FALSE;
}

static void off_read(char *buf, size_t cap)
{
    UINTN got = 0;
    if (EFI_ERROR(meta_read_file(MACRO_OFF_FILE, buf, cap - 1, &got))) got = 0;
    buf[got] = 0;
}

/* rewrite OFF.TXT: the lines `keep` says to keep, then `extra` */
static void off_write(BOOLEAN (*keep)(const char *line, void *ctx), void *ctx, const char *extra)
{
    static char in[OFF_MAX], out[OFF_MAX];
    off_read(in, sizeof in);
    size_t n = 0;
    char *sv = NULL;
    for (char *line = strtok_r(in, "\r\n", &sv); line; line = strtok_r(NULL, "\r\n", &sv))
        if (keep(line, ctx) && n + strlen(line) + 2 < sizeof out) { memcpy(out + n, line, strlen(line)); n += strlen(line); out[n++] = '\n'; }
    if (extra && n + strlen(extra) < sizeof out) { memcpy(out + n, extra, strlen(extra)); n += strlen(extra); }
    if (n) meta_write_file(MACRO_OFF_FILE, out, n);
    else if (meta_file_exists(MACRO_OFF_FILE)) meta_unlink(MACRO_OFF_FILE);
}

static BOOLEAN keep_file_lines(const char *line, void *ctx) { (void)ctx; return is_file_line(line); }

/* OFF.TXT once held rule names too (a rule's switch, before off = true): those lines go */
static void off_drop_rule_lines(const char *offtxt)
{
    BOOLEAN any = FALSE;
    for (const char *p = offtxt; *p && !any; ) {
        const char *e = p; while (*e && *e != '\n' && *e != '\r') e++;
        if (e > p && !is_file_line(p)) any = TRUE;
        p = *e ? e + 1 : e;
    }
    if (any) off_write(keep_file_lines, NULL, NULL);
}

typedef struct { const char *name; } offf_ctx_t;
static BOOLEAN keep_but_file(const char *line, void *ctx)
{
    const char *name = ((offf_ctx_t *)ctx)->name;
    return !(is_file_line(line) && !strcasecmp(line + 5, name));
}

BOOLEAN macro_file_on(const char *name)
{
    static char b[OFF_MAX];
    pthread_mutex_lock(&g_off_mtx);
    off_read(b, sizeof b);
    const BOOLEAN off = file_is_off(b, name);
    pthread_mutex_unlock(&g_off_mtx);
    return !off;
}

BOOLEAN macro_file_set_on(const char *name, BOOLEAN on)
{
    char extra[META_NAME_MAX + 8];
    snprintf(extra, sizeof extra, "file %s\n", name);
    offf_ctx_t c = { name };
    pthread_mutex_lock(&g_off_mtx);
    off_write(keep_but_file, &c, on ? NULL : extra);
    pthread_mutex_unlock(&g_off_mtx);
    return macro_reload();
}

/* ================================================================================================ */
/* Tasks                                                                                            */
/* ================================================================================================ */

static void task_end(task_t *t)
{
    if (!t->used) return;
    if (t->waiter) {                                  /* call(): the caller gets how it ended */
        task_t *w = NULL;
        for (int i = 0; i < MAX_TASKS && !w; i++) if (tasks[i].used && tasks[i].id == t->waiter && tasks[i].wait_call) w = &tasks[i];
        if (!t->end_ok && !t->why) t->why = "it was stopped";
        if (w) { w->call_done = TRUE; w->call_ok = t->end_ok; w->call_ref = t->res_ref; w->call_why = t->why; t->res_ref = LUA_NOREF; }
    }
    if (t->res_ref != LUA_NOREF) { luaL_unref(L, LUA_REGISTRYINDEX, t->res_ref); t->res_ref = LUA_NOREF; }
    if (t->call_ref != LUA_NOREF) { luaL_unref(L, LUA_REGISTRYINDEX, t->call_ref); t->call_ref = LUA_NOREF; }
    rule_t *r = &rules[t->rule];
    if (r->running > 0) r->running--;
    luaL_unref(L, LUA_REGISTRYINDEX, t->co_ref);
    if (t->wimg_ref != LUA_NOREF) { luaL_unref(L, LUA_REGISTRYINDEX, t->wimg_ref); t->wimg_ref = LUA_NOREF; }
    t->wimg = NULL;
    for (int i = 0; i < t->wqn; i++) luaL_unref(L, LUA_REGISTRYINDEX, t->wq[i].ref);
    t->wqn = 0; t->watch = 0;
    t->used = FALSE;
    t->co = NULL;
    if (r->queued > 0 && r->on && g_enabled) { r->queued--; start_rule(t->rule, LUA_NOREF, TRUE); }
}

static void kill_tasks(int rule)   /* -1 = all */
{
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].used && (rule < 0 || tasks[i].rule == rule)) {
            if (rule < 0) rules[tasks[i].rule].queued = 0;
            if (tasks[i].on_stack) { tasks[i].killed = TRUE; tasks[i].why = "it was stopped"; continue; }   /* its C call is on the stack */
            if (tasks[i].wait == W_KEYS) run_cut(tasks[i].run);
            task_end(&tasks[i]);
        }
    if (rule < 0) release_all_input();
}

static void rules_clear_cond_error(const char *name)
{
    char pre[MSCR_NAME_LEN + 24]; snprintf(pre, sizeof pre, "image %s:", name);
    for (int r = 0; r < nrules; r++)
        if (!strncmp(rules[r].error, pre, strlen(pre))) rules[r].error[0] = 0;
}

static void rules_set_cond_error(const mimg_t *im)
{
    for (int r = 0; r < nrules; r++)
        for (int k = 0; k < rules[r].ntrig; k++)
            if (rules[r].trig[k].kind == T_SCREEN && rules[r].trig[k].img == im && !rules[r].error[0])
                cut(rules[r].error, sizeof rules[r].error, im->err);
}

static void rule_error(int r, const char *msg)
{
    const BOOLEAN first = !rules[r].error[0];         /* one toast per error, not one per firing */
    cut(rules[r].error, sizeof rules[r].error, msg);
    mlogk(MACRO_LOG_ERROR, rules[r].name, "error: %s", msg);
    if (!first) return;
    char t[96]; snprintf(t, sizeof t, "Macro '%.40s' failed - see Tools > Input & Output Macro", rules[r].name);
    ui_toast_show(t);
}

static void resume(task_t *t)
{
    task_t *const prev = g_cur;                       /* an invoke() / call() resumes one inside another's C call */
    const int prev_budget = g_budget;
    g_cur = t; g_budget = 0; t->on_stack = TRUE;
    int nres = 0;
    const int st = lua_resume(t->co, L, t->nargs, &nres);
    t->on_stack = FALSE;
    g_cur = prev; g_budget = prev_budget;
    t->nargs = 0;
    if (st == LUA_YIELD && !t->killed) { lua_pop(t->co, nres); return; }
    if (st == LUA_OK && !t->killed) {                 /* its run's returns, for a call() */
        if (t->waiter) {                              /* { r1, …, rn, n = n } */
            lua_createtable(t->co, nres, 1);
            for (int i = 1; i <= nres; i++) { lua_pushvalue(t->co, -(nres - i + 2)); lua_rawseti(t->co, -2, i); }
            lua_pushinteger(t->co, nres); lua_setfield(t->co, -2, "n");
            lua_xmove(t->co, L, 1);
            t->res_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        }
        lua_pop(t->co, nres);
        t->end_ok = TRUE;
    } else if (st != LUA_OK && st != LUA_YIELD) {    /* a stopped one that yielded is not an error */
        luaL_traceback(L, t->co, lua_tostring(t->co, -1), 0);
        rule_error(t->rule, lua_tostring(L, -1));
        lua_pop(L, 1);
        t->why = "it failed (see the Log)";
    }
    task_end(t);
}

/* ev_ref: a registry table handed to run(ev) (taken over · LUA_NOREF = none) */
static BOOLEAN start_rule(int r, int ev_ref, BOOLEAN from_invoke)   /* TRUE = it started (it may have ended already) */
{
    rule_t *ru = &rules[r];
    if ((!ru->on && !from_invoke) || !g_enabled || g_macro_rec_on) {   /* recording input: no rule starts (§11.14) */          /* off = true: only invoke() · Run Now start it */ luaL_unref(L, LUA_REGISTRYINDEX, ev_ref); return FALSE; }
    if (ru->when_ref != LUA_NOREF) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, ru->when_ref);
        g_budget = 0;
        if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
            rule_error(r, lua_tostring(L, -1)); lua_pop(L, 1);
            luaL_unref(L, LUA_REGISTRYINDEX, ev_ref); return FALSE; }
        const BOOLEAN ok = lua_toboolean(L, -1);
        lua_pop(L, 1);
        if (!ok) { luaL_unref(L, LUA_REGISTRYINDEX, ev_ref); return FALSE; }
    }
    if (ru->running) {
        if (ru->mode == M_SINGLE) { luaL_unref(L, LUA_REGISTRYINDEX, ev_ref); return FALSE; }
        if (ru->mode == M_QUEUED) { if (ru->queued < 16) ru->queued++; luaL_unref(L, LUA_REGISTRYINDEX, ev_ref); return FALSE; }
        if (ru->mode == M_RESTART) { const int q = ru->queued; kill_tasks(r); ru->queued = q; }
    }
    task_t *t = NULL;
    for (int i = 0; i < MAX_TASKS; i++) if (!tasks[i].used) { t = &tasks[i]; break; }
    if (!t) { mlog(ru->name, "not started — %d actions are running already", MAX_TASKS); luaL_unref(L, LUA_REGISTRYINDEX, ev_ref); return FALSE; }
    memset(t, 0, sizeof *t);
    t->used = TRUE; t->rule = r; t->wait = W_RUN; t->wimg_ref = LUA_NOREF;
    t->id = ++g_task_id; if (!t->id) t->id = ++g_task_id;
    t->res_ref = t->call_ref = LUA_NOREF;
    t->waiter = g_call_from; g_call_from = 0;
    t->co = lua_newthread(L);
    t->co_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_sethook(t->co, budget_hook, LUA_MASKCOUNT, BUDGET_STEP);
    lua_rawgeti(t->co, LUA_REGISTRYINDEX, ru->fn_ref);
    if (ev_ref != LUA_NOREF) { lua_rawgeti(t->co, LUA_REGISTRYINDEX, ev_ref); luaL_unref(L, LUA_REGISTRYINDEX, ev_ref); }
    else lua_newtable(t->co);
    t->nargs = 1;
    ru->running++; ru->fires++; ru->last_g = guest_now();
    log_add(MACRO_LOG_FIRE, ru->name, "started");               /* the Log view only — not the host log */
    resume(t);
    return TRUE;
}

/* an ev table for a trigger: { kind = , name = } */
static int ev_table(const char *kind, const char *name)
{
    lua_createtable(L, 0, 2);
    lua_pushstring(L, kind); lua_setfield(L, -2, "kind");
    if (name) { lua_pushstring(L, name); lua_setfield(L, -2, "name"); }
    return luaL_ref(L, LUA_REGISTRYINDEX);
}

/* events from emit() — handled by the loop, in order */
#define LQMAX 64
static struct { char name[48]; int ref; } lq[LQMAX];
static int lq_n;
static void post_event_local(const char *name, int args_ref)
{
    if (lq_n >= LQMAX) { mlog(who(), "emit('%s') dropped — %d events wait already", name, LQMAX); luaL_unref(L, LUA_REGISTRYINDEX, args_ref); return; }
    cut(lq[lq_n].name, sizeof lq[lq_n].name, name);
    lq[lq_n++].ref = args_ref;
}

static int args_port(int args_ref)              /* io.out · io.in: their first value is the port */
{
    if (args_ref == LUA_NOREF) return -1;
    lua_rawgeti(L, LUA_REGISTRYINDEX, args_ref);
    lua_rawgeti(L, -1, 1);
    const int p = lua_isinteger(L, -1) ? (int)lua_tointeger(L, -1) : -1;
    lua_pop(L, 2);
    return p;
}

static void deliver_event(const char *name, int args_ref)
{
    const BOOLEAN is_io = !strcmp(name, "io.out") || !strcmp(name, "io.in");
    const int port = is_io ? args_port(args_ref) : -1;
    /* actions that watch this VMM point and are not waiting for it now keep it for later (watch_event) */
    const int pt = strchr(name, '.') ? evp_find(name) : -1;
    if (pt >= 0 && args_ref != LUA_NOREF)
        for (int i = 0; i < MAX_TASKS; i++) {
            task_t *t = &tasks[i];
            if (!t->used || !(t->watch & (1u << pt)) || (t->wait == W_EVENT && t->wpt == pt)) continue;
            if (t->wqn == (int)(sizeof t->wq / sizeof t->wq[0])) {     /* full: the oldest goes */
                luaL_unref(L, LUA_REGISTRYINDEX, t->wq[0].ref);
                memmove(&t->wq[0], &t->wq[1], sizeof t->wq[0] * (size_t)(t->wqn - 1));
                t->wqn--;
            }
            lua_rawgeti(L, LUA_REGISTRYINDEX, args_ref);
            t->wq[t->wqn].p = (UINT8)pt; t->wq[t->wqn].ref = luaL_ref(L, LUA_REGISTRYINDEX); t->wqn++;
        }
    /* waiting tasks get (true, args…) */
    for (int i = 0; i < MAX_TASKS; i++) {
        task_t *t = &tasks[i];
        if (!t->used || t->wait != W_EVENT || strcmp(t->wtext, name)) continue;
        if (is_io && t->wport >= 0 && t->wport != port) continue;        /* wait_io: its port only */
        lua_pushboolean(t->co, 1);
        int n = 1;
        if (args_ref != LUA_NOREF) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, args_ref);
            const lua_Integer an = (lua_Integer)lua_rawlen(L, -1);
            for (lua_Integer k = is_io && t->wport >= 0 ? 2 : 1; k <= an && n < 16; k++) { lua_rawgeti(L, -1, k); lua_xmove(L, t->co, 1); n++; }
            lua_pop(L, 1);
        }
        t->wait = W_RUN; t->nargs = n;
        resume(t);
    }
    /* rules with event(name) get run({kind="event", name=, args…}) */
    for (int r = 0; r < nrules; r++)
        for (int k = 0; k < rules[r].ntrig; k++)
            if (rules[r].trig[k].kind == T_EVENT && !strcmp(rules[r].trig[k].str, name) &&
                (!is_io || rules[r].trig[k].ioport < 0 || rules[r].trig[k].ioport == port)) {
                const int ev = ev_table("event", name);
                if (args_ref != LUA_NOREF) {                  /* the values (ev[1]…) and a point's named fields */
                    lua_rawgeti(L, LUA_REGISTRYINDEX, ev);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, args_ref);
                    lua_pushnil(L);
                    while (lua_next(L, -2)) { lua_pushvalue(L, -2); lua_insert(L, -2); lua_rawset(L, -5); }
                    lua_pop(L, 2);
                }
                start_rule(r, ev, FALSE);
                break;
            }
    luaL_unref(L, LUA_REGISTRYINDEX, args_ref);
}

static void machine_event(const char *what)
{
    for (int r = 0; r < nrules; r++)
        for (int k = 0; k < rules[r].ntrig; k++)
            if (rules[r].trig[k].kind == T_MACHINE && !strcmp(rules[r].trig[k].str, what)) {
                start_rule(r, ev_table("machine", what), FALSE);
                break;
            }
}

/* ================================================================================================ */
/* Load                                                                                             */
/* ================================================================================================ */

static void lua_close_all(void)
{
    if (!L) return;
    persist_save();
    for (int i = 0; i < MAX_TASKS; i++) tasks[i].used = FALSE;
    release_all_input();
    lua_close(L);
    L = NULL;
    conds_free();
    nrules = 0; nferrs = 0; lq_n = 0;
    pthread_mutex_lock(&g_mtx); pq_head = pq_tail; pthread_mutex_unlock(&g_mtx);   /* VMM events from before do not carry over */
}

static int name_cmp(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }

static BOOLEAN has_lua_ext(const char *n)
{
    size_t l = strlen(n);
    return l > 4 && !strcasecmp(n + l - 4, ".lua");
}

/* The .LUA names in MACRO/, sorted.  Returns how many (≤ cap). */
static int list_files(char (*names)[META_NAME_MAX], int cap)
{
    meta_dir_t *d = NULL;
    if (!meta_is_mounted() || EFI_ERROR(meta_opendir(MACRO_DIR, &d)) || !d) return 0;
    int n = 0;
    meta_dirent_t e; BOOLEAN eof = FALSE;
    while (n < cap && !EFI_ERROR(meta_readdir(d, &e, &eof)) && !eof)
        if (!e.is_dir && has_lua_ext(e.name)) cut(names[n++], META_NAME_MAX, e.name);
    meta_closedir(d);
    qsort(names, (size_t)n, META_NAME_MAX, name_cmp);
    return n;
}

static void file_error(const char *file, const char *msg)
{
    mlogk(MACRO_LOG_ERROR, file, "%s", msg);
    if (nferrs < (int)(sizeof ferrs / sizeof ferrs[0])) {
        cut(ferrs[nferrs].file, sizeof ferrs[nferrs].file, file);
        cut(ferrs[nferrs].error, sizeof ferrs[nferrs].error, msg);
        nferrs++;
    }
}

static void load_all(void)
{
    lua_close_all();
    g_lua_mem = 0;
    L = lua_newstate(l_alloc, NULL);
    if (!L) { mlog(NULL, "no memory for Lua"); return; }
    static const luaL_Reg libs[] = {
        { LUA_GNAME, luaopen_base }, { LUA_TABLIBNAME, luaopen_table }, { LUA_STRLIBNAME, luaopen_string },
        { LUA_MATHLIBNAME, luaopen_math }, { LUA_UTF8LIBNAME, luaopen_utf8 }, { NULL, NULL },
    };
    for (const luaL_Reg *l = libs; l->func; l++) { luaL_requiref(L, l->name, l->func, 1); lua_pop(L, 1); }
    /* §mac-lua sandbox — nothing that reads files or runs other code */
    static const char *const drop[] = { "dofile", "loadfile", "load", "require", "collectgarbage", NULL };
    for (int i = 0; drop[i]; i++) { lua_pushnil(L); lua_setglobal(L, drop[i]); }
    lua_pushglobaltable(L);
    luaL_setfuncs(L, api, 0);
    lua_pop(L, 1);
    if (luaL_loadbufferx(L, prelude, sizeof prelude - 1, "=prelude", "t") != LUA_OK || lua_pcall(L, 0, 0, 0) != LUA_OK) {
        mlog(NULL, "prelude: %s", lua_tostring(L, -1)); lua_pop(L, 1);
    }
    persist_load();
    lua_sethook(L, budget_hook, LUA_MASKCOUNT, BUDGET_STEP);

    static char names[32][META_NAME_MAX];
    const int nf = list_files(names, 32);
    char *buf = malloc(MACRO_FILE_MAX);
    static char offtxt[OFF_MAX];
    pthread_mutex_lock(&g_off_mtx); off_read(offtxt, sizeof offtxt); off_drop_rule_lines(offtxt); pthread_mutex_unlock(&g_off_mtx);
    for (int i = 0; i < nf && buf; i++) {
        if (file_is_off(offtxt, names[i])) { mlog(names[i], "off - not read"); continue; }
        char path[META_NAME_MAX + 16]; UINTN got = 0;
        cat(path, sizeof path, cat(path, sizeof path, 0, MACRO_DIR "/"), names[i]);
        if (EFI_ERROR(meta_read_file(path, buf, MACRO_FILE_MAX, &got))) { file_error(names[i], "cannot read the file (1 MB at most)"); continue; }
        char chunk[META_NAME_MAX + 2]; cat(chunk, sizeof chunk, cat(chunk, sizeof chunk, 0, "@"), names[i]);
        g_cur_file = names[i];
        const int before = nrules;
        g_budget = 0;
        if (luaL_loadbufferx(L, buf, got, chunk, "t") != LUA_OK || lua_pcall(L, 0, 0, 0) != LUA_OK) {
            file_error(names[i], lua_tostring(L, -1));
            lua_pop(L, 1);
        }
        mlog(names[i], "%d rule%s", nrules - before, nrules - before == 1 ? "" : "s");
        g_cur_file = NULL;
    }
    free(buf);
    g_scan_due = 0;
}

/* ================================================================================================ */
/* The loop                                                                                         */
/* ================================================================================================ */

static void publish(void)
{
    macro_rule_info_t info[MACRO_MAX_RULES];
    hkpub_t hk[MACRO_MAX_RULES];
    inpub_t in[MAX_IN];
    UINT32 n = 0; int nh = 0, nin = 0;
    for (int i = 0; i < nferrs && n < MACRO_MAX_RULES; i++, n++) {
        memset(&info[n], 0, sizeof info[n]);
        cut(info[n].name, sizeof info[n].name, ferrs[i].file);
        cut(info[n].file, sizeof info[n].file, ferrs[i].file);
        cut(info[n].error, sizeof info[n].error, ferrs[i].error);
        info[n].file_error = TRUE;
    }
    for (int r = 0; r < nrules && n < MACRO_MAX_RULES; r++, n++) {
        const rule_t *ru = &rules[r];
        macro_rule_info_t *o = &info[n];
        memset(o, 0, sizeof *o);
        cut(o->name, sizeof o->name, ru->name); cut(o->file, sizeof o->file, ru->file); cut(o->error, sizeof o->error, ru->error);
        o->fires = ru->fires; o->on = ru->on; o->running = ru->running > 0; o->line = ru->line;
        o->last_ms = ru->fires ? (UINT32)(ticks_to_sec(ru->last_g - g_g0) * 1000) + 1 : 0;
        size_t tl = 0;
        for (int k = 0; k < ru->ntrig && tl + 2 < sizeof o->trigger; k++) {
            const trig_t *t = &ru->trig[k];
            char one[64];
            switch (t->kind) {
            case T_HOTKEY:  hotkey_format_display(&t->hk, one, sizeof one); break;
            case T_TEXT:    snprintf(one, sizeof one, "text \"%.40s\"", t->str); break;
            case T_EVERY:   snprintf(one, sizeof one, "every %.3g s", ticks_to_sec(t->period)); break;
            case T_AFTER:   snprintf(one, sizeof one, "after %.3g s", ticks_to_sec(t->period)); break;
            case T_MACHINE: snprintf(one, sizeof one, "machine %s", t->str); break;
            case T_MEM:     snprintf(one, sizeof one, "mem %s", t->str); break;
            case T_KEY: case T_MBTN: case T_WHEEL:
                snprintf(one, sizeof one, "%s%s%s%s", t->kind == T_KEY ? "key " : t->kind == T_MBTN ? "mouse button " : "",
                         t->str, t->take ? " (kept)" : "", t->up ? " (down/up)" : "");
                if (ru->on && nin < MAX_IN) {
                    inpub_t *e = &in[nin++];
                    memset(e, 0, sizeof *e);
                    e->rule = r; e->kind = (UINT8)(t->kind - T_KEY); e->key = t->ikey; e->nreq = t->nreq;
                    memcpy(e->req, t->ireq, sizeof e->req); e->btn = t->ibtn; e->take = t->take; e->up = t->up;
                    cut(e->name, sizeof e->name, t->str);
                }
                break;
            case T_SCREEN:  snprintf(one, sizeof one, "%s %s", t->chg ? "changes" : "appears", t->str); break;
            default:        snprintf(one, sizeof one, "event %.40s", t->str); break;
            }
            tl += (size_t)snprintf(o->trigger + tl, sizeof o->trigger - tl, "%s%s", k ? " / " : "", one);
            if (t->kind == T_HOTKEY && ru->on) hk[nh++] = (hkpub_t){ t->hk, r, FALSE };
        }
        if (!ru->ntrig) cut(o->trigger, sizeof o->trigger, "Run Now or invoke() only");
    }
    pthread_mutex_lock(&g_mtx);
    memcpy(g_in, in, sizeof in[0] * (size_t)nin);
    __atomic_store_n(&g_macro_in_n, nin, __ATOMIC_RELEASE);
    for (int i = 0; i < nh; i++)                      /* keep the edge state of a chord still held */
        for (int j = 0; j < g_nhk; j++)
            if (g_hk[j].rule == hk[i].rule && hotkey_same(&g_hk[j].hk, &hk[i].hk)) hk[i].prev = g_hk[j].prev;
    memcpy(g_hk, hk, sizeof hk[0] * (size_t)nh); g_nhk = nh;
    memcpy(g_info, info, sizeof info[0] * n); g_ninfo = n;
    pthread_mutex_unlock(&g_mtx);
}

/* ---- VMM event points (evpoint.h) ---------------------------------------------------------------------------- */


void evp_fire(evp_t p, INT64 a, INT64 b, INT64 c, const char *text)
{
    if ((unsigned)p >= EVP_N || !__atomic_load_n(&g_evp_on[p], __ATOMIC_RELAXED)) return;
    const UINT64 g = guest_now();
    pthread_mutex_lock(&g_mtx);
    if (pq_tail - pq_head >= PQMAX) pq_dropped++;
    else {
        pev_t *e = &pq[pq_tail++ % PQMAX];
        e->p = (UINT8)p; e->v[0] = a; e->v[1] = b; e->v[2] = c; e->g = g;
        cut(e->text, sizeof e->text, text ? text : "");
    }
    pthread_mutex_unlock(&g_mtx);                     /* no wake: the engine looks every few ms */
}

/* Which points someone watches now: a rule that is on, with the point as a trigger, or an action waiting for it.
 * The rest cost their sources nothing. */
static void points_watch(BOOLEAN any)
{
    UINT8 want[EVP_N] = { 0 };
    static UINT8 ports[65536 / 8];
    memset(ports, 0, sizeof ports);
    if (any && L) {
        for (int r = 0; r < nrules; r++) {
            if (!rules[r].on) continue;
            for (int k = 0; k < rules[r].ntrig; k++)
                if (rules[r].trig[k].kind == T_EVENT && rules[r].trig[k].pt >= 0) {
                    want[rules[r].trig[k].pt] = 1;
                    const int p = rules[r].trig[k].ioport;
                    if (p >= 0) ports[p >> 3] |= (UINT8)(1u << (p & 7));
                }
        }
        for (int i = 0; i < MAX_TASKS; i++) {
            if (!tasks[i].used) continue;
            if (tasks[i].wait == W_EVENT && tasks[i].wpt >= 0) {
                want[tasks[i].wpt] = 1;
                const int p = tasks[i].wport;
                if (p >= 0 && (tasks[i].wpt == EVP_IO_OUT || tasks[i].wpt == EVP_IO_IN)) ports[p >> 3] |= (UINT8)(1u << (p & 7));
            }
            for (int p = 0; p < EVP_N; p++) if (tasks[i].watch & (1u << p)) want[p] = 1;
        }
    }
    for (UINT32 i = 0; i < sizeof ports; i++) if (g_evp_io_port[i] != ports[i]) g_evp_io_port[i] = ports[i];
    for (int p = 0; p < EVP_N; p++)
        if (__atomic_load_n(&g_evp_on[p], __ATOMIC_RELAXED) != want[p]) __atomic_store_n(&g_evp_on[p], want[p], __ATOMIC_RELAXED);
}

static void points_deliver(void)
{
    static pev_t got[PQMAX];
    UINT32 n = 0, dropped;
    pthread_mutex_lock(&g_mtx);
    while (pq_head != pq_tail) got[n++] = pq[pq_head++ % PQMAX];
    dropped = pq_dropped; pq_dropped = 0;
    pthread_mutex_unlock(&g_mtx);
    if (dropped) mlog(NULL, "%u VMM events dropped — more came than the rules took (%d wait at most)", dropped, PQMAX);
    for (UINT32 i = 0; i < n; i++) {
        const evp_desc_t *d = evp_desc(got[i].p);
        lua_createtable(L, EVP_MAX_FIELDS + 1, EVP_MAX_FIELDS + 2);
        int k = 0;
        for (; k < EVP_MAX_FIELDS && d->field[k]; k++) {
            lua_pushinteger(L, got[i].v[k]); lua_rawseti(L, -2, k + 1);
            lua_pushinteger(L, got[i].v[k]); lua_setfield(L, -2, d->field[k]);
        }
        if (d->text) {
            lua_pushstring(L, got[i].text); lua_rawseti(L, -2, k + 1);
            lua_pushstring(L, got[i].text); lua_setfield(L, -2, d->text);
        }
        lua_pushnumber(L, ticks_to_sec(got[i].g - g_g0)); lua_setfield(L, -2, "time");
        deliver_event(d->name, luaL_ref(L, LUA_REGISTRYINDEX));
    }
}

/* events() — the VMM event points, as "disk.read(drive, lba, count)" */
static int f_events(lua_State *s)
{
    lua_newtable(s);
    for (int p = 0; evp_desc(p); p++) {
        const evp_desc_t *d = evp_desc(p);
        char line[160]; int o = snprintf(line, sizeof line, "%s(", d->name);
        for (int k = 0; k < EVP_MAX_FIELDS && d->field[k]; k++) o += snprintf(line + o, sizeof line - (size_t)o, "%s%s", k ? ", " : "", d->field[k]);
        if (d->text) o += snprintf(line + o, sizeof line - (size_t)o, "%s%s", d->field[0] ? ", " : "", d->text);
        snprintf(line + o, sizeof line - (size_t)o, ") - %s", d->what);
        lua_pushstring(s, line); lua_rawseti(s, -2, p + 1);
    }
    return 1;
}

static void tick(void)
{
    const UINT64 g = guest_now();

    /* timers */
    for (int r = 0; r < nrules; r++)
        for (int k = 0; k < rules[r].ntrig; k++) {
            trig_t *t = &rules[r].trig[k];
            if ((t->kind != T_EVERY && t->kind != T_AFTER) || t->done || g < t->next) continue;
            if (t->kind == T_AFTER) t->done = TRUE;
            else { t->next += t->period; if (t->next <= g) t->next = g + t->period; }   /* no burst after a stall */
            start_rule(r, ev_table(t->kind == T_EVERY ? "every" : "after", NULL), FALSE);
        }

    /* text — only while some trigger or wait looks at the screen */
    BOOLEAN want = FALSE;
    for (int r = 0; r < nrules && !want; r++)
        for (int k = 0; k < rules[r].ntrig; k++) if (rules[r].trig[k].kind == T_TEXT && rules[r].on) want = TRUE;
    for (int i = 0; i < MAX_TASKS && !want; i++) if (tasks[i].used && tasks[i].wait == W_TEXT) want = TRUE;
    if (want && g >= g_scan_due) {
        g_scan_due = g + (UINT64)SCAN_US * tsc_per_us;
        scr_read();
        for (int r = 0; r < nrules; r++)
            for (int k = 0; k < rules[r].ntrig; k++) {
                trig_t *t = &rules[r].trig[k];
                if (t->kind != T_TEXT) continue;
                const BOOLEAN m = text_find(t->str, t->row, t->col, t->nocase);
                if (m && !t->prev) start_rule(r, ev_table("text", t->str), FALSE);
                t->prev = m;
            }
        for (int i = 0; i < MAX_TASKS; i++) {
            task_t *t = &tasks[i];
            if (t->used && t->wait == W_TEXT && text_find(t->wtext, t->wrow, t->wcol, t->wnocase)) {
                lua_pushboolean(t->co, 1); t->nargs = 1; t->wait = W_RUN; resume(t);
            }
        }
    }

    /* images (§5.1) — each new guest frame, while a trigger or a wait watches one */
    BOOLEAN cany = FALSE;
    for (int r = 0; r < nrules && !cany; r++)
        for (int k = 0; k < rules[r].ntrig; k++)
            if (rules[r].trig[k].kind == T_SCREEN && rules[r].on && !rules[r].trig[k].img->err[0]) cany = TRUE;
    for (int i = 0; i < MAX_TASKS && !cany; i++) if (tasks[i].used && tasks[i].wait == W_SCREEN) cany = TRUE;
    g_frame_watch = cany;
    UINT32 fseq = 0;
    if (cany && guest_present_seq() != g_frame_seq && frame_look(look_images, NULL, &fseq)) {
        g_frame_seq = fseq;
        for (int r = 0; r < nrules; r++)
            for (int k = 0; k < rules[r].ntrig; k++) {
                trig_t *t = &rules[r].trig[k];
                if (t->kind != T_SCREEN || !rules[r].on || t->img->err[0]) continue;
                /* appears: it becomes so (already so at the start counts) · changes: it was so, and is no longer */
                if (t->now != t->prev && (t->chg ? t->prev : t->now)) {
                    const int ev = ev_table(t->chg ? "changes" : "appears", t->str);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, ev);
                    push_d(L, t->img, t->fx, t->fy);          /* ev.dx · ev.dy */
                    lua_setfield(L, -3, "dy"); lua_setfield(L, -2, "dx");
                    lua_pop(L, 1);
                    start_rule(r, ev, FALSE);
                }
                t->prev = t->now;
            }
        for (int i = 0; i < MAX_TASKS; i++) {
            task_t *t = &tasks[i];
            if (!t->used || t->wait != W_SCREEN || t->wnow == t->wchg) continue;
            lua_pushboolean(t->co, 1); t->nargs = 1;
            if (!t->wchg) { push_d(t->co, t->wimg, t->wx, t->wy); t->nargs = 3; }   /* true, dx, dy */
            t->wait = W_RUN; resume(t);
        }
    }

    /* guest memory (§mac-mem) — sampled each turn (a few ms of guest time): a change that is undone within one turn
     * is not seen.  Triggers fire on each change; waits end at the first. */
    for (int r = 0; r < nrules; r++) {
        if (!rules[r].on) continue;
        for (int k = 0; k < rules[r].ntrig; k++) {
            trig_t *t = &rules[r].trig[k];
            if (t->kind != T_MEM) continue;
            UINT8 now[MEM_MAX]; gmem_read(t->maddr, t->mlen, now);
            if (!t->mseen) { memcpy(t->mbuf, now, t->mlen); t->mseen = TRUE; continue; }
            if (!memcmp(now, t->mbuf, t->mlen)) continue;
            const int ev = ev_table("mem", t->str);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ev);
            lua_pushinteger(L, t->maddr);                              lua_setfield(L, -2, "addr");
            lua_pushlstring(L, (const char *)t->mbuf, t->mlen);        lua_setfield(L, -2, "old");
            lua_pushlstring(L, (const char *)now, t->mlen);            lua_setfield(L, -2, "bytes");
            UINT32 v = 0; for (UINT32 i = 0; i < t->mlen && i < 4; i++) v |= (UINT32)now[i] << (8 * i);
            lua_pushinteger(L, v);                                     lua_setfield(L, -2, "value");
            lua_pop(L, 1);
            memcpy(t->mbuf, now, t->mlen);
            start_rule(r, ev, FALSE);
        }
    }
    for (int i = 0; i < MAX_TASKS; i++) {
        task_t *t = &tasks[i];
        if (!t->used || t->wait != W_MEM) continue;
        UINT8 now[MEM_MAX]; gmem_read(t->maddr, t->mlen, now);
        if (!memcmp(now, t->mbuf, t->mlen)) continue;
        lua_pushboolean(t->co, 1); lua_pushlstring(t->co, (const char *)now, t->mlen); t->nargs = 2;
        t->wait = W_RUN; resume(t);
    }

    /* keys — one event per due time of each run.  Not while the user still holds a modifier on the host keyboard (the chord
     * that started this rule, typically): the guest would read our «e» as their Ctrl+Alt+E.  2 s at most. */
    static UINT64 s_mod_since;
    BOOLEAN user_mods = kbd_dev_is_pressed(0x1D) || kbd_dev_is_pressed(KBD_KEY_E0(0x1D)) || kbd_dev_is_pressed(0x38)
                     || kbd_dev_is_pressed(KBD_KEY_E0(0x38)) || kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);
    if (!user_mods || !g_runs) s_mod_since = 0;
    else if (!s_mod_since) s_mod_since = tsc_rdtsc();
    else if (tsc_to_us(tsc_rdtsc() - s_mod_since) > 2000000) user_mods = FALSE;
    const BOOLEAN keys_go = !user_mods && !kbd_dev_guest_blocked();
    for (krun_t **p = &g_runs; *p; ) {
        krun_t *r = *p;
        if (!r->on && keys_go) {
            r->on = TRUE;
            for (const krun_t *a = g_runs; a != r; a = a->next) if (run_clash(a, r)) { r->on = FALSE; break; }
        }
        if (r->on && g >= r->due) {
            if (r->head == r->n) { *p = r->next; run_free(r); continue; }     /* its last gap is over */
            if (keys_go) {
                const kev_t e = r->ev[r->head++];
                if (e.key == KQ_MOUSE) mouse_dev_report(e.dx, e.dy, e.dz, g_mbuttons);
                else key_out(e.key, e.down);
                r->due = g + (UINT64)e.after_us * tsc_per_us;
            }
        }
        p = &r->next;
    }

    /* sleeps · timeouts · finished key runs */
    const UINT64 h = tsc_rdtsc();
    for (int i = 0; i < MAX_TASKS; i++) {
        task_t *t = &tasks[i];
        if (!t->used) continue;
        BOOLEAN go = FALSE;
        switch (t->wait) {
        case W_SLEEP:     go = g >= t->until; break;
        case W_HOSTSLEEP: go = h >= t->until; break;
        case W_KEYS:      go = !run_alive(t->run); break;
        case W_MEM:       if (t->timed && g >= t->until) { lua_pushnil(t->co); t->nargs = 1; go = TRUE; } break;
        case W_TEXT:
        case W_SCREEN:    if (t->timed && g >= t->until) { lua_pushboolean(t->co, 0); t->nargs = 1; go = TRUE; } break;
        case W_EVENT:     if (t->timed && g >= t->until) { lua_pushnil(t->co); t->nargs = 1; go = TRUE; } break;
        case W_CALL:                                  /* call(): its callee ended */
            if (!t->call_done) break;
            t->wait_call = FALSE; go = TRUE;
            if (t->call_ok) {
                lua_pushboolean(t->co, 1); t->nargs = 1;
                if (t->call_ref != LUA_NOREF) {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, t->call_ref);
                    lua_getfield(L, -1, "n"); const int k = (int)lua_tointeger(L, -1); lua_pop(L, 1);
                    for (int j = 1; j <= k && lua_checkstack(t->co, 2); j++) { lua_rawgeti(L, -1, j); lua_xmove(L, t->co, 1); t->nargs++; }
                    lua_pop(L, 1);
                    luaL_unref(L, LUA_REGISTRYINDEX, t->call_ref); t->call_ref = LUA_NOREF;
                }
            } else { lua_pushboolean(t->co, 0); lua_pushstring(t->co, t->call_why ? t->call_why : "it was stopped"); t->nargs = 2; }
            break;
        default: break;
        }
        if (go) { t->wait = W_RUN; resume(t); }
    }

    points_deliver();

    /* emit() */
    for (int i = 0; i < lq_n; i++) {
        char name[48]; cut(name, sizeof name, lq[i].name);
        const int ref = lq[i].ref;
        memmove(&lq[i], &lq[i + 1], sizeof lq[0] * (size_t)(lq_n - i - 1));
        lq_n--; i--;
        deliver_event(name, ref);
    }
}

static BOOLEAN anything_running(void)
{
    if (g_runs) return TRUE;
    for (int i = 0; i < MAX_TASKS; i++) if (tasks[i].used) return TRUE;
    return FALSE;
}

static void *engine(void *arg)
{
    (void)arg;
    g_macro_rec_self = TRUE;                          /* our mouse reports are not the user's (Record Input) */
    pthread_mutex_lock(&g_mtx);
    for (;;) {
        /* 3 ms while keys go out, else 10 ms — the guest-time granularity of every wait */
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += (g_runs ? 3 : 10) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        if (!g_req_reload && !g_req_stop && !g_req_conds && !g_qn && !g_frame_new) pthread_cond_timedwait(&g_cv, &g_mtx, &ts);
        g_frame_new = FALSE;

        const BOOLEAN reload = g_req_reload, stop = g_req_stop, conds = g_req_conds;
        g_req_conds = FALSE;
        const UINT32 seq = g_reload_seq;
        g_req_reload = g_req_stop = FALSE;
        qev_t q[QMAX]; const int qn = g_qn; memcpy(q, g_q, sizeof q[0] * (size_t)qn); g_qn = 0;
        pthread_mutex_unlock(&g_mtx);

        BOOLEAN changed = FALSE;   /* publish now (a reload · a switch) — else the counts go out ten times a second */
        static UINT64 s_pub;
        if (tsc_to_us(tsc_rdtsc() - s_pub) >= 100000) changed = TRUE;
        if (reload) { load_all(); changed = TRUE; }
        else if (conds && L) { conds_reread(); changed = TRUE; }
        if (L) {
            if (stop || !g_enabled) { if (anything_running()) { kill_tasks(-1); changed = TRUE; } }
            if (g_enabled && !ui_is_guest_paused()) {
                for (int i = 0; i < qn; i++) {
                    if (q[i].kind == 0) machine_event(q[i].name);
                    else if (q[i].kind == 2) {             /* Setup's Run Now — an info row index */
                        const int r = q[i].rule - nferrs;
                        if (r >= 0 && r < nrules) start_rule(r, ev_table("invoke", NULL), TRUE);
                    }
                    else if (q[i].kind >= 3) {             /* key · mouse button · wheel (§11.19) */
                        if (q[i].rule >= nrules) continue;
                        const int ev = ev_table(q[i].kind == 3 ? "key" : q[i].kind == 4 ? "mouse_btn" : "wheel",
                                                q[i].kind == 5 ? NULL : q[i].name);
                        lua_rawgeti(L, LUA_REGISTRYINDEX, ev);
                        if (q[i].kind == 5) { lua_pushinteger(L, q[i].n); lua_setfield(L, -2, "n"); }
                        else { lua_pushboolean(L, q[i].down); lua_setfield(L, -2, "down"); }
                        if (q[i].kind == 4) { lua_pushinteger(L, q[i].n); lua_setfield(L, -2, "button"); }
                        lua_pop(L, 1);
                        start_rule(q[i].rule, ev, FALSE);
                    }
                    else if (q[i].rule < nrules) start_rule(q[i].rule, ev_table("hotkey", NULL), FALSE);
                }
                tick();
            } else if (qn) {                           /* paused: keep the machine events for later */
                pthread_mutex_lock(&g_mtx);
                for (int i = 0; i < qn && g_qn < QMAX; i++) if (q[i].kind == 0 || q[i].kind == 2) g_q[g_qn++] = q[i];
                pthread_mutex_unlock(&g_mtx);
            }
            persist_save();
        }
        points_watch(g_enabled && L != NULL);
        if (!g_enabled || !L) g_frame_watch = FALSE;
        if (changed) { publish(); s_pub = tsc_rdtsc(); }

        pthread_mutex_lock(&g_mtx);
        if (reload) { g_reload_done = seq; pthread_cond_broadcast(&g_done); }
    }
    return NULL;
}

static BOOLEAN start_thread_locked(void)
{
    if (g_thread_up) return TRUE;
    pthread_t th;
    if (pthread_create(&th, NULL, engine, NULL) != 0) { mlog(NULL, "cannot start the engine thread"); return FALSE; }
    pthread_detach(th);
    g_thread_up = TRUE;
    return TRUE;
}

/* ================================================================================================ */
/* Public                                                                                           */
/* ================================================================================================ */

void macro_init(BOOLEAN loaded_from_snapshot)
{
    g_engine_up = TRUE;
    g_loaded_snap = loaded_from_snapshot;
    g_g0 = guest_now();
    const setup_cfg_t *cfg = setup_cfg_get();
    g_enabled = cfg ? cfg->macro_enabled : TRUE;
    static char names[1][META_NAME_MAX];
    if (list_files(names, 1) == 0) return;           /* §absent-dev — no rule, no thread */
    pthread_mutex_lock(&g_mtx);
    g_req_reload = TRUE; g_reload_seq++;
    if (g_qn < QMAX) { g_q[g_qn].kind = 0; cut(g_q[g_qn].name, sizeof g_q[g_qn].name, "start"); g_qn++; }
    /* the PC came up by resuming a snapshot: the rules that re-sync after a load get their event too */
    if (g_loaded_snap && g_qn < QMAX) {
        g_q[g_qn].kind = 0; cut(g_q[g_qn].name, sizeof g_q[g_qn].name, "snapshot_loaded"); g_qn++;
    }
    start_thread_locked();
    pthread_mutex_unlock(&g_mtx);
    mlog(NULL, "engine started (%s)%s", g_enabled ? "running" : "Run Macros is off", loaded_from_snapshot ? " — resuming a snapshot" : "");
}

void macro_post_machine(const char *what)
{
    if (!g_thread_up) return;
    pthread_mutex_lock(&g_mtx);
    if (g_qn < QMAX) { g_q[g_qn].kind = 0; cut(g_q[g_qn].name, sizeof g_q[g_qn].name, what); g_qn++; wake(); }
    pthread_mutex_unlock(&g_mtx);
}

BOOLEAN macro_hotkey_poll(UINT8 mods, BOOLEAN taken, BOOLEAN (*pressed)(UINT16 key), UINT16 *release)
{
    if (!__atomic_load_n(&g_nhk, __ATOMIC_RELAXED)) return FALSE;
    BOOLEAN fired = FALSE;
    pthread_mutex_lock(&g_mtx);
    for (int i = 0; i < g_nhk; i++) {
        const BOOLEAN chord = pressed(g_hk[i].hk.key) && g_hk[i].hk.mods == mods;
        if (chord && !g_hk[i].prev && !taken && g_enabled && !g_macro_rec_on && g_qn < QMAX) {   /* recording: the guest's keys */
            g_q[g_qn].kind = 1; g_q[g_qn].rule = g_hk[i].rule; g_q[g_qn].name[0] = 0; g_qn++;
            *release = g_hk[i].hk.key;
            fired = TRUE;
        }
        g_hk[i].prev = chord;
    }
    if (fired) wake();
    pthread_mutex_unlock(&g_mtx);
    return fired;
}

/* §11.19 — the user's keys and mouse, on the input threads, before the guest gets them.  A trigger that matches queues
 * its rule; take = true keeps the input from the guest (the host's hotkeys look at the held-key map, which still has it). */
static BOOLEAN in_live(void) { return g_enabled && !g_macro_rec_on && g_engine_up; }

static BOOLEAN same_key(UINT16 spec, UINT16 k)        /* ctrl · alt · shift · win: either side */
{
    if (spec == k) return TRUE;
    switch (spec) {
    case 0x1D: return k == KBD_KEY_E0(0x1D);
    case 0x38: return k == KBD_KEY_E0(0x38);
    case 0x2A: return k == 0x36;
    case KBD_KEY_E0(0x5B): return k == KBD_KEY_E0(0x5C);
    default: return FALSE;
    }
}

static BOOLEAN req_held(UINT16 spec, BOOLEAN (*pressed)(UINT16))
{
    if (pressed(spec)) return TRUE;
    switch (spec) {
    case 0x1D: return pressed(KBD_KEY_E0(0x1D));
    case 0x38: return pressed(KBD_KEY_E0(0x38));
    case 0x2A: return pressed(0x36);
    case KBD_KEY_E0(0x5B): return pressed(KBD_KEY_E0(0x5C));
    default: return FALSE;
    }
}

static void in_queue(int kind, const inpub_t *e, BOOLEAN down, INT8 n)
{
    if (g_qn >= QMAX) return;
    qev_t *q = &g_q[g_qn++];
    q->kind = kind; q->rule = e->rule; q->down = (UINT8)down; q->n = n;
    cut(q->name, sizeof q->name, e->name);
}

BOOLEAN macro_in_key(UINT16 key, BOOLEAN down, BOOLEAN (*pressed)(UINT16 key))
{
    BOOLEAN take = FALSE, fired = FALSE;
    pthread_mutex_lock(&g_mtx);
    if (in_live())
        for (int i = 0; i < g_macro_in_n; i++) {
            const inpub_t *e = &g_in[i];
            if (e->kind != 0 || !same_key(e->key, key)) continue;
            BOOLEAN ok = TRUE;
            for (int j = 0; j < e->nreq && ok; j++) ok = req_held(e->req[j], pressed);
            if (!ok) continue;
            if (e->take) take = TRUE;
            if (down || e->up) { in_queue(3, e, down, 0); fired = TRUE; }
        }
    if (fired) wake();
    pthread_mutex_unlock(&g_mtx);
    return take;
}

UINT8 macro_in_mouse(UINT8 buttons, INT8 *dz)
{
    static UINT8 prev;
    UINT8 keep = 0xFF;
    BOOLEAN fired = FALSE;
    pthread_mutex_lock(&g_mtx);
    const UINT8 edge = (UINT8)(buttons ^ prev);
    prev = buttons;
    if (in_live())
        for (int i = 0; i < g_macro_in_n; i++) {
            const inpub_t *e = &g_in[i];
            if (e->kind == 1) {
                const UINT8 bit = e->btn == 1 ? 1 : e->btn == 2 ? 2 : 4;
                if (e->take) keep &= (UINT8)~bit;
                if (edge & bit) {
                    const BOOLEAN down = (buttons & bit) != 0;
                    if (down || e->up) { in_queue(4, e, down, (INT8)e->btn); fired = TRUE; }
                }
            } else if (e->kind == 2 && *dz) {
                in_queue(5, e, TRUE, *dz); fired = TRUE;
                if (e->take) *dz = 0;
            }
        }
    if (fired) wake();
    pthread_mutex_unlock(&g_mtx);
    return (UINT8)(buttons & keep);
}

void macro_kill_toggle(void)
{
    macro_set_enabled(!g_enabled);
    ui_toast_show(g_enabled ? "Macros run again" : "Macros stopped");
}

BOOLEAN macro_engine_up(void) { return g_engine_up; }
BOOLEAN macro_enabled(void)   { return g_enabled; }

void macro_set_enabled(BOOLEAN on)
{
    g_enabled = on;
    mlog(NULL, on ? "Run Macros: on" : "Run Macros: off — what was running ended");
    pthread_mutex_lock(&g_mtx);
    if (!on) g_req_stop = TRUE;
    wake();
    pthread_mutex_unlock(&g_mtx);
}

BOOLEAN macro_reload(void)
{
    if (!g_engine_up) return FALSE;
    pthread_mutex_lock(&g_mtx);
    const UINT32 seq = ++g_reload_seq;
    g_req_reload = TRUE;
    if (!start_thread_locked()) { pthread_mutex_unlock(&g_mtx); return FALSE; }
    wake();
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 1;
    while ((INT32)(g_reload_done - seq) < 0)
        if (pthread_cond_timedwait(&g_done, &g_mtx, &ts) != 0) break;
    const BOOLEAN ok = (INT32)(g_reload_done - seq) >= 0;
    pthread_mutex_unlock(&g_mtx);
    return ok;
}

/* The guest's next picture is out (render_ctx publish · its thread): the engine looks at it now, not at its next turn up to
 * 10 ms later.  Nobody watching = one load. */
void macro_frame_published(void)
{
    if (!g_frame_watch) return;
    pthread_mutex_lock(&g_mtx);                       /* held for copies only — never while Lua runs */
    g_frame_new = TRUE;
    wake();
    pthread_mutex_unlock(&g_mtx);
}

void macro_screen_changed(void)
{
    if (!g_thread_up) return;
    pthread_mutex_lock(&g_mtx);
    g_req_conds = TRUE; wake();
    pthread_mutex_unlock(&g_mtx);
}

void macro_stop_actions(void)
{
    pthread_mutex_lock(&g_mtx);
    g_req_stop = TRUE; wake();
    pthread_mutex_unlock(&g_mtx);
}

UINT32 macro_rule_count(void)
{
    pthread_mutex_lock(&g_mtx);
    const UINT32 n = g_ninfo;
    pthread_mutex_unlock(&g_mtx);
    return n;
}

BOOLEAN macro_rule_info(UINT32 i, macro_rule_info_t *out)
{
    pthread_mutex_lock(&g_mtx);
    const BOOLEAN ok = i < g_ninfo;
    if (ok) *out = g_info[i];
    pthread_mutex_unlock(&g_mtx);
    return ok;
}

void macro_rule_run(UINT32 i)
{
    pthread_mutex_lock(&g_mtx);
    if (i < MACRO_MAX_RULES && i < g_ninfo && !g_info[i].file_error && g_qn < QMAX) {
        g_q[g_qn].kind = 2; g_q[g_qn].rule = (int)i; g_q[g_qn].name[0] = 0; g_qn++;
        wake();
    }
    pthread_mutex_unlock(&g_mtx);
}

